/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#include "d3d12_async_pipeline.hpp"
#include "d3d12_async_pipeline_shaders.hpp"
#include "d3d12_aftermath.hpp"
#include "d3d12_dred.hpp"
#include "d3d12_device.hpp"
#include "d3d12_impl_type_convert.hpp"
#include "com_ptr.hpp"
#include "com_utils.hpp"
#include "dll_log.hpp"
#include "ini_file.hpp"
#include <concurrentqueue.h>
#include <lightweightsemaphore.h>
#include <parallel_hashmap/phmap.h>
#include <tracy/Tracy.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <memory>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

// ReShade.ini [ASYNC] settings:
//   Sentinel=1				Use a shared sentinel fallback PSO; set to 0 for keyed fallback PSOs (Unique fallbacks based on root signature, slower but could be more stable).
//   FallbackMode=0			Pending fallback command behavior: 0 = skip all, 1 = allow all, 2 = skip non-dispatches, 3 = skip dispatches only. FallbackMode=1 (allow all) should only be used with Sentinel=0.
//   CompileWorkerPercent=0	Percentage of hardware threads used for background PSO compilation (1-100); set to 0 (default) to use automatic 50%.


// e.g:
// [ASYNC]
// Sentinel=1
// FallbackMode=0
// CompileWorkerPercent=0
//*/

enum class AsyncPipelineFallbackMode : unsigned int
{
	skip_all = 0,
	allow_all = 1,
	skip_non_dispatches = 2,
	skip_dispatches = 3,
};

enum class AsyncPipelineSentinelState : uint8_t
{
	not_started,
	creating,
	ready
};

static AsyncPipelineFallbackMode async_pipeline_fallback_mode = AsyncPipelineFallbackMode::skip_all;
static bool use_global_sentinel_fallback_pso = true;
static std::once_flag async_pipeline_config_once;
static constexpr bool publish_fallback_pipelines_to_addons = true;
static constexpr bool allow_addons_to_modify_fallback_pipelines = false;
static constexpr bool async_graphics_fallback_enabled = true;
static constexpr bool async_compute_fallback_enabled = true;
static constexpr unsigned int default_async_pipeline_compile_worker_thread_percentage = 50;
static unsigned int async_pipeline_compile_worker_thread_percentage = default_async_pipeline_compile_worker_thread_percentage;
static constexpr size_t async_pipeline_unordered_map_reserve = 20'000;
static constexpr size_t async_pipeline_keyed_fallback_reserve = async_pipeline_unordered_map_reserve / 4;
static constexpr size_t async_pipeline_parallel_hash_map_submap_power = 6;
static constexpr size_t async_pipeline_fallback_hash_map_submap_power = async_pipeline_parallel_hash_map_submap_power - 2;

template <typename Key, typename Value, typename Hash = phmap::Hash<Key>, typename Equal = phmap::EqualTo<Key>>
using AsyncPipelineParallelNodeMap = phmap::parallel_node_hash_map<Key, Value, Hash, Equal, std::allocator<std::pair<const Key, Value>>, async_pipeline_parallel_hash_map_submap_power, std::shared_mutex>;

template <typename Key, typename Value, typename Hash = phmap::Hash<Key>, typename Equal = phmap::EqualTo<Key>>
using AsyncPipelineFallbackNodeMap = phmap::parallel_node_hash_map<Key, Value, Hash, Equal, std::allocator<std::pair<const Key, Value>>, async_pipeline_fallback_hash_map_submap_power, std::shared_mutex>;

static constexpr bool async_pipeline_enabled = async_graphics_fallback_enabled || async_compute_fallback_enabled;

static const char *get_async_pipeline_fallback_mode_name()
{
	switch (async_pipeline_fallback_mode)
	{
	case AsyncPipelineFallbackMode::skip_all:
		return "skip_all";
	case AsyncPipelineFallbackMode::allow_all:
		return "allow_all";
	case AsyncPipelineFallbackMode::skip_non_dispatches:
		return "skip_non_dispatches";
	case AsyncPipelineFallbackMode::skip_dispatches:
		return "skip_dispatches";
	default:
		return "unknown";
	}
}

static void load_async_pipeline_config()
{
	std::call_once(async_pipeline_config_once, []() {
		unsigned int fallback_mode = static_cast<unsigned int>(AsyncPipelineFallbackMode::skip_all);
		reshade::global_config().get("ASYNC", "FallbackMode", fallback_mode);
		async_pipeline_fallback_mode = fallback_mode <= static_cast<unsigned int>(AsyncPipelineFallbackMode::skip_dispatches) ? static_cast<AsyncPipelineFallbackMode>(fallback_mode) : AsyncPipelineFallbackMode::skip_all;

		reshade::global_config().get("ASYNC", "Sentinel", use_global_sentinel_fallback_pso);

		unsigned int compile_worker_percent = default_async_pipeline_compile_worker_thread_percentage;
		if (reshade::global_config().get("ASYNC", "CompileWorkerPercent", compile_worker_percent))
		{
			if (compile_worker_percent == 0)
				compile_worker_percent = default_async_pipeline_compile_worker_thread_percentage;
			else if (compile_worker_percent > 100)
				compile_worker_percent = 100;
		}
		async_pipeline_compile_worker_thread_percentage = compile_worker_percent;
	});
}

// Plot names are identified by pointer, so every update has to use the same one
[[maybe_unused]] static constexpr const char *tracy_plot_pending_psos = "PSO pending (queued + compiling)";
[[maybe_unused]] static constexpr const char *tracy_plot_active_workers = "PSO active workers";

#ifdef TRACY_ENABLE
// Started when the first D3D12 device is created and never shut down (Tracy does not support a restart while instrumented threads are alive).
// Must not be called from 'DllMain', since it spawns threads and may start an ETW session.
// Returns whether the profiler is running, no instrumented code may execute otherwise.
static bool start_async_pipeline_profiler()
{
	static bool started = false;
	static std::once_flag once;
	std::call_once(once, []() {
		// The profiler threads run code in this module until process exit, so it can no longer be unloaded
		HMODULE module = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&start_async_pipeline_profiler), &module))
		{
			reshade::log::message(reshade::log::level::warning, "[ASYNC] Tracy profiler not started, async pipeline creation disabled: failed to pin the module with error code %lu.", GetLastError());
			return;
		}

		tracy::StartupProfiler();
		TracyPlotConfig(tracy_plot_pending_psos, tracy::PlotFormatType::Number, true, true, 0);
		TracyPlotConfig(tracy_plot_active_workers, tracy::PlotFormatType::Number, true, true, 0);
		reshade::log::message(reshade::log::level::info, "[ASYNC] Tracy profiler started (localhost only).");
		started = true;
	});
	return started;
}
#endif

// Red message in the Tracy log, arguments are not evaluated at all when profiling is disabled
#ifdef TRACY_ENABLE
static void trace_async_pipeline_failure(const char *format, ...)
{
	char message[256];
	va_list args;
	va_start(args, format);
	const int length = std::vsnprintf(message, sizeof(message), format, args);
	va_end(args);

	if (length > 0)
		TracyMessageC(message, std::min<size_t>(length, sizeof(message) - 1), 0xFF3333);
}
// Only usable inside 'D3D12AsyncPipelineManager', which decides whether 'hr' is worth reporting
#define TRACE_ASYNC_PIPELINE_FAILURE(hr, ...) do { if (should_report_tracy_pipeline_failure(hr)) trace_async_pipeline_failure(__VA_ARGS__); } while (false)
#else
#define TRACE_ASYNC_PIPELINE_FAILURE(hr, ...) ((void)0)
#endif

static uint32_t get_async_pipeline_hardware_thread_count()
{
	const unsigned int hardware_threads = std::thread::hardware_concurrency();
	return hardware_threads != 0 ? hardware_threads : 1;
}

static uint32_t get_async_pipeline_compile_worker_count(uint32_t hardware_thread_count, unsigned int percentage)
{
	return std::max<uint32_t>(1, (hardware_thread_count * percentage) / 100);
}

class D3D12AsyncPipelineProxy;
class D3D12AsyncPipelineManager;
static void register_async_pipeline_proxy(ID3D12PipelineState *pipeline_state, D3D12AsyncPipelineProxy *proxy);
static void unregister_async_pipeline_proxy(ID3D12PipelineState *pipeline_state);
static D3D12AsyncPipelineProxy *try_addref_async_pipeline_proxy(ID3D12PipelineState *pipeline_state);
static void enqueue_async_residency_make_resident(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, ID3D12Pageable *pageable);
static void enqueue_async_residency_priority(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, ID3D12Pageable *pageable, D3D12_RESIDENCY_PRIORITY priority);
static bool prioritize_async_compile_job(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, uint64_t id);
static void steal_async_compile_job(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, uint64_t id);
static AsyncPipelineParallelNodeMap<ID3D12PipelineState *, D3D12AsyncPipelineProxy *> g_async_pipeline_proxy_registry = []() {
	AsyncPipelineParallelNodeMap<ID3D12PipelineState *, D3D12AsyncPipelineProxy *> registry;
	registry.reserve(async_pipeline_unordered_map_reserve);
	return registry;
}();
struct AsyncPrivateDataGuidEqual
{
	bool operator()(REFGUID lhs, REFGUID rhs) const
	{
		return std::memcmp(&lhs, &rhs, sizeof(GUID)) == 0;
	}
};

struct AsyncPrivateDataValue
{
	std::vector<uint8_t> data;
	com_ptr<IUnknown> object;
	bool is_object = false;
};
using AsyncPrivateDataEntries = std::vector<std::pair<GUID, AsyncPrivateDataValue>>;

struct AsyncPipelineMetadataSnapshot
{
	std::wstring name;
	bool has_name = false;
	AsyncPrivateDataEntries private_data;
	uint64_t version = 0;
};

struct AsyncDeferredPipelineStore
{
	com_ptr<ID3D12PipelineLibrary> library;
	std::wstring name;
	bool has_name = false;
};

class DECLSPEC_UUID("8F4A52A3-B932-4FE2-9F6F-18D62D98D6D4") D3D12AsyncPipelineProxy final : public ID3D12PipelineState
{
public:
	D3D12AsyncPipelineProxy(std::weak_ptr<D3D12AsyncPipelineManager> manager, ID3D12Device *device, ID3D12PipelineState *fallback, uint64_t id, D3D12AsyncPipelineFallbackKind fallback_kind) :
		_manager(std::move(manager)), _device(device), _fallback(fallback), _current(fallback), _id(id), _fallback_kind(fallback_kind)
	{
		assert(_device != nullptr && _fallback != nullptr);
		_device->AddRef();
		register_async_pipeline_proxy(static_cast<ID3D12PipelineState *>(this), this);
	}
	~D3D12AsyncPipelineProxy()
	{
		unregister_async_pipeline_proxy(static_cast<ID3D12PipelineState *>(this));
		_device->Release();
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override
	{
		if (ppvObj == nullptr)
			return E_POINTER;

		if (riid == __uuidof(D3D12AsyncPipelineProxy) ||
			riid == __uuidof(IUnknown) ||
			riid == __uuidof(ID3D12Object) ||
			riid == __uuidof(ID3D12DeviceChild) ||
			riid == __uuidof(ID3D12Pageable) ||
			riid == __uuidof(ID3D12PipelineState))
		{
			*ppvObj = static_cast<ID3D12PipelineState *>(this);
			AddRef();
			return S_OK;
		}
		if (riid == IID_UnwrappedObject)
		{
			ID3D12PipelineState *const current = current_native();
			current->AddRef();
			*ppvObj = current;
			return S_OK;
		}

		*ppvObj = nullptr;
		return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&_ref); }
	ULONG TryAddRef()
	{
		LONG ref = InterlockedCompareExchange(&_ref, 0, 0);
		while (ref != 0)
		{
			const LONG observed = InterlockedCompareExchange(&_ref, ref + 1, ref);
			if (observed == ref)
				return static_cast<ULONG>(ref + 1);
			ref = observed;
		}
		return 0;
	}
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG ref = InterlockedDecrement(&_ref);
		if (ref == 0)
			delete this;
		return ref;
	}

	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
	{
		if (pDataSize == nullptr)
			return E_INVALIDARG;

		std::lock_guard<std::mutex> lock(_metadata_mutex);
		const auto it = find_private_data(guid);
		if (it == _private_data.end())
		{
			*pDataSize = 0;
			return DXGI_ERROR_NOT_FOUND;
		}

		const AsyncPrivateDataValue &value = it->second;
		const UINT required_size = value.is_object ? static_cast<UINT>(sizeof(IUnknown *)) : static_cast<UINT>(value.data.size());
		if (pData == nullptr || *pDataSize < required_size)
		{
			*pDataSize = required_size;
			return DXGI_ERROR_MORE_DATA;
		}

		*pDataSize = required_size;
		if (value.is_object)
		{
			IUnknown *object = value.object.get();
			if (object != nullptr)
				object->AddRef();
			std::memcpy(pData, &object, sizeof(IUnknown *));
		}
		else if (required_size != 0)
		{
			std::memcpy(pData, value.data.data(), required_size);
		}
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
	{
		if (DataSize != 0 && pData == nullptr)
			return E_INVALIDARG;

		std::lock_guard<std::mutex> lock(_metadata_mutex);
		if (DataSize == 0)
		{
			if (const auto it = find_private_data(guid); it != _private_data.end())
			{
				_private_data.erase(it);
				++_metadata_version;
			}
			if (ID3D12PipelineState *const published = _published_real.load(std::memory_order_acquire))
				published->SetPrivateData(guid, 0, nullptr);
			return S_OK;
		}

		auto it = find_private_data(guid);
		if (it == _private_data.end())
			it = _private_data.emplace(_private_data.end(), guid, AsyncPrivateDataValue {});
		AsyncPrivateDataValue &value = it->second;
		value.is_object = false;
		value.object.reset();
		value.data.resize(DataSize);
		std::memcpy(value.data.data(), pData, DataSize);
		++_metadata_version;
		if (ID3D12PipelineState *const published = _published_real.load(std::memory_order_acquire))
			published->SetPrivateData(guid, DataSize, pData);
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
	{
		std::lock_guard<std::mutex> lock(_metadata_mutex);
		if (pData == nullptr)
		{
			if (const auto it = find_private_data(guid); it != _private_data.end())
			{
				_private_data.erase(it);
				++_metadata_version;
			}
			if (ID3D12PipelineState *const published = _published_real.load(std::memory_order_acquire))
				published->SetPrivateDataInterface(guid, nullptr);
			return S_OK;
		}

		auto it = find_private_data(guid);
		if (it == _private_data.end())
			it = _private_data.emplace(_private_data.end(), guid, AsyncPrivateDataValue {});
		AsyncPrivateDataValue &value = it->second;
		value.is_object = true;
		value.data.clear();
		value.object.reset(const_cast<IUnknown *>(pData));
		++_metadata_version;
		if (ID3D12PipelineState *const published = _published_real.load(std::memory_order_acquire))
			published->SetPrivateDataInterface(guid, pData);
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
	{
		std::lock_guard<std::mutex> lock(_metadata_mutex);
		_name = Name != nullptr ? Name : L"";
		_has_name = Name != nullptr;
		++_metadata_version;
		if (ID3D12PipelineState *const published = _published_real.load(std::memory_order_acquire))
			published->SetName(Name != nullptr ? Name : L"");
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppvDevice) override { return _device->QueryInterface(riid, ppvDevice); }
	HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob **ppBlob) override
	{
		if (_published_real.load(std::memory_order_acquire) == nullptr)
			request_compile_priority();

		ID3D12PipelineState *real = nullptr;
		HRESULT compile_result = E_FAIL;
		{
			std::unique_lock<std::mutex> lock(_real_mutex);
			ZoneNamedNC(wait_zone, "PSO GetCachedBlob wait", 0xCC3333, !_compile_finished);
			real = wait_for_compile_locked(lock);
			compile_result = real != nullptr ? S_OK : FAILED(_compile_result) ? _compile_result : E_FAIL;
		}

		if (FAILED(compile_result))
		{
			if (ppBlob != nullptr)
				*ppBlob = nullptr;
			return compile_result;
		}
		return real->GetCachedBlob(ppBlob);
	}

	ID3D12PipelineState *current_native() const { return _current.load(std::memory_order_acquire); }
	HRESULT store_or_defer(ID3D12PipelineLibrary *library, LPCWSTR name)
	{
		if (library == nullptr)
			return E_INVALIDARG;
		if (ID3D12PipelineState *const real = real_addref())
		{
			const HRESULT hr = library->StorePipeline(name, real);
			real->Release();
			return hr;
		}

		{
			std::lock_guard<std::mutex> lock(_deferred_store_mutex);
			if (ID3D12PipelineState *const real = real_addref())
			{
				const HRESULT hr = library->StorePipeline(name, real);
				real->Release();
				return hr;
			}

			AsyncDeferredPipelineStore store;
			store.library = library;
			store.has_name = name != nullptr;
			if (store.has_name)
				store.name = name;
			_deferred_stores.push_back(std::move(store));
		}

		return E_INVALIDARG;
	}
	// 'wait_for_real' is for bundles: they are replayed as recorded and may not mix pipeline states with different render target properties, so must never record a fallback
	ID3D12PipelineState *current_native_for_bind(D3D12AsyncPipelineFallbackKind *fallback_kind = nullptr, bool wait_for_real = false)
	{
		if (fallback_kind != nullptr)
			*fallback_kind = D3D12AsyncPipelineFallbackKind::none;

		if (wait_for_real && _published_real.load(std::memory_order_acquire) == nullptr)
		{
			request_compile_priority();

			std::unique_lock<std::mutex> lock(_real_mutex);
			ZoneNamedNC(wait_zone, "PSO bundle wait", 0xCC3333, !_compile_finished);
			if (ID3D12PipelineState *const real = wait_for_compile_locked(lock))
				return real;
			// Compilation failed or was cancelled, so there is nothing but the fallback to record
		}

		ID3D12PipelineState *const native = current_native();
		if (native == _fallback.get())
		{
			if (fallback_kind != nullptr)
				*fallback_kind = _fallback_kind;
			request_compile_priority();
		}
		return native;
	}
	// For a dispatch which may not be skipped: compiles on this thread when no worker started yet, otherwise waits for the one that did
	// Returns the real pipeline state (which this proxy keeps alive), or null if compilation failed or was cancelled
	ID3D12PipelineState *steal_or_wait_for_real()
	{
		if (ID3D12PipelineState *const real = _published_real.load(std::memory_order_acquire))
			return real;

		steal_async_compile_job(_manager, _id);

		std::unique_lock<std::mutex> lock(_real_mutex);
		ZoneNamedNC(wait_zone, "PSO compute wait", 0xCC3333, !_compile_finished);
		return wait_for_compile_locked(lock);
	}
	void set_real(ID3D12PipelineState *real)
	{
		assert(real != nullptr);
		ZoneScopedN("PSO publish");
		{
			std::lock_guard<std::mutex> lock(_real_mutex);
			_pending_real = real;
			_compile_result = S_OK;
			_compile_finished = true;
		}
		replay_deferred_stores(real);
		replay_residency_to_real(real);
		publish_pending_real();
		_real_cv.notify_all();
	}
	void set_compile_failed(HRESULT result = E_FAIL)
	{
		{
			std::lock_guard<std::mutex> lock(_real_mutex);
			_compile_result = FAILED(result) ? result : E_FAIL;
			_compile_finished = true;
		}
		{
			std::lock_guard<std::mutex> lock(_deferred_store_mutex);
			_deferred_stores.clear();
		}
		_real_cv.notify_all();
	}
	void note_make_resident_requested()
	{
		{
			std::lock_guard<std::mutex> lock(_residency_mutex);
			_make_resident_requested = true;
		}

		if (ID3D12PipelineState *const real = real_addref())
		{
			enqueue_async_residency_make_resident(_manager, real);
			real->Release();
		}
	}
	void note_evicted()
	{
		std::lock_guard<std::mutex> lock(_residency_mutex);
		_make_resident_requested = false;
	}
	void note_residency_priority(D3D12_RESIDENCY_PRIORITY priority)
	{
		{
			std::lock_guard<std::mutex> lock(_residency_mutex);
			_residency_priority = priority;
			_has_residency_priority = true;
		}

		if (ID3D12PipelineState *const real = real_addref())
		{
			enqueue_async_residency_priority(_manager, real, priority);
			real->Release();
		}
	}
private:
	void request_compile_priority()
	{
		if (!_compile_priority_requested.exchange(true, std::memory_order_relaxed) && !prioritize_async_compile_job(_manager, _id))
			_compile_priority_requested.store(false, std::memory_order_relaxed);
	}

	// Blocks until the compile job finished, failed or was cancelled, with '_real_mutex' held by the caller
	// Returns the real pipeline state (which this proxy keeps alive), or null if there is none
	ID3D12PipelineState *wait_for_compile_locked(std::unique_lock<std::mutex> &lock)
	{
		_real_cv.wait(lock, [this]() { return _compile_finished; });
		if (FAILED(_compile_result))
			return nullptr;
		ID3D12PipelineState *const published = _published_real.load(std::memory_order_relaxed);
		return published != nullptr ? published : _pending_real.get();
	}

	AsyncPrivateDataEntries::iterator find_private_data(REFGUID guid)
	{
		return std::find_if(_private_data.begin(), _private_data.end(), [&guid](const auto &entry) { return AsyncPrivateDataGuidEqual {}(entry.first, guid); });
	}
	AsyncPrivateDataEntries::const_iterator find_private_data(REFGUID guid) const
	{
		return std::find_if(_private_data.cbegin(), _private_data.cend(), [&guid](const auto &entry) { return AsyncPrivateDataGuidEqual {}(entry.first, guid); });
	}

	ID3D12PipelineState *real_addref() const
	{
		std::lock_guard<std::mutex> lock(_real_mutex);
		ID3D12PipelineState *real = _published_real.load(std::memory_order_relaxed);
		if (real == nullptr)
			real = _pending_real.get();
		if (real != nullptr)
			real->AddRef();
		return real;
	}

	void publish_pending_real()
	{
		if (_published_real.load(std::memory_order_acquire) != nullptr)
			return;

		com_ptr<ID3D12PipelineState> pending_real;
		{
			std::lock_guard<std::mutex> lock(_real_mutex);
			if (_published_real.load(std::memory_order_relaxed) != nullptr || _pending_real.get() == nullptr)
				return;
			pending_real = _pending_real;
		}

		for (;;)
		{
			const AsyncPipelineMetadataSnapshot metadata = snapshot_metadata();
			replay_metadata(pending_real.get(), metadata);

			std::unique_lock<std::mutex> metadata_lock(_metadata_mutex);
			if (_metadata_version != metadata.version)
				continue;

			std::lock_guard<std::mutex> real_lock(_real_mutex);
			if (_published_real.load(std::memory_order_relaxed) != nullptr || _pending_real.get() != pending_real.get())
				return;
			_real = std::move(pending_real);
			_pending_real.reset();
			_published_real.store(_real.get(), std::memory_order_release);
			_current.store(_real.get(), std::memory_order_release);
			return;
		}
	}
	void replay_deferred_stores(ID3D12PipelineState *real)
	{
		assert(real != nullptr);

		std::vector<AsyncDeferredPipelineStore> stores;
		{
			std::lock_guard<std::mutex> lock(_deferred_store_mutex);
			stores.swap(_deferred_stores);
		}

		for (const AsyncDeferredPipelineStore &store : stores)
			store.library->StorePipeline(store.has_name ? store.name.c_str() : nullptr, real);
	}
	void replay_residency_to_real(ID3D12PipelineState *real)
	{
		assert(real != nullptr);

		bool make_resident_requested = false;
		bool has_residency_priority = false;
		D3D12_RESIDENCY_PRIORITY residency_priority = D3D12_RESIDENCY_PRIORITY_NORMAL;
		{
			std::lock_guard<std::mutex> lock(_residency_mutex);
			make_resident_requested = _make_resident_requested;
			has_residency_priority = _has_residency_priority;
			residency_priority = _residency_priority;
		}

		if (make_resident_requested)
			enqueue_async_residency_make_resident(_manager, real);
		if (has_residency_priority)
			enqueue_async_residency_priority(_manager, real, residency_priority);
	}
	AsyncPipelineMetadataSnapshot snapshot_metadata() const
	{
		std::lock_guard<std::mutex> lock(_metadata_mutex);
		return AsyncPipelineMetadataSnapshot { _name, _has_name, _private_data, _metadata_version };
	}
	void replay_metadata(ID3D12PipelineState *target, const AsyncPipelineMetadataSnapshot &metadata)
	{
		assert(target != nullptr);

		if (metadata.has_name)
			target->SetName(metadata.name.c_str());

		for (const auto &entry : metadata.private_data)
		{
			const AsyncPrivateDataValue &value = entry.second;
			if (value.is_object)
				target->SetPrivateDataInterface(entry.first, value.object.get());
			else
				target->SetPrivateData(entry.first, static_cast<UINT>(value.data.size()), value.data.data());
		}
	}

	std::weak_ptr<D3D12AsyncPipelineManager> _manager;
	LONG _ref = 1;
	ID3D12Device *_device = nullptr;
	com_ptr<ID3D12PipelineState> _fallback;
	com_ptr<ID3D12PipelineState> _real;
	com_ptr<ID3D12PipelineState> _pending_real;
	std::atomic<ID3D12PipelineState *> _current;
	std::atomic<ID3D12PipelineState *> _published_real = nullptr;
	std::atomic_bool _compile_priority_requested = false;
	uint64_t _id = 0;
	D3D12AsyncPipelineFallbackKind _fallback_kind = D3D12AsyncPipelineFallbackKind::graphics;
	mutable std::mutex _real_mutex;
	std::condition_variable _real_cv;
	HRESULT _compile_result = E_PENDING;
	bool _compile_finished = false;
	mutable std::mutex _metadata_mutex;
	std::wstring _name;
	bool _has_name = false;
	AsyncPrivateDataEntries _private_data;
	uint64_t _metadata_version = 0;
	std::mutex _deferred_store_mutex;
	std::vector<AsyncDeferredPipelineStore> _deferred_stores;
	std::mutex _residency_mutex;
	bool _make_resident_requested = false;
	bool _has_residency_priority = false;
	D3D12_RESIDENCY_PRIORITY _residency_priority = D3D12_RESIDENCY_PRIORITY_NORMAL;
};

static void register_async_pipeline_proxy(ID3D12PipelineState *pipeline_state, D3D12AsyncPipelineProxy *proxy)
{
	const bool inserted = g_async_pipeline_proxy_registry.try_emplace(pipeline_state, proxy).second;
	assert(inserted);
}

static void unregister_async_pipeline_proxy(ID3D12PipelineState *pipeline_state)
{
	g_async_pipeline_proxy_registry.erase(pipeline_state);
}

static D3D12AsyncPipelineProxy *try_addref_async_pipeline_proxy(ID3D12PipelineState *pipeline_state)
{
	D3D12AsyncPipelineProxy *proxy = nullptr;
	g_async_pipeline_proxy_registry.if_contains(pipeline_state, [&proxy](const auto &entry) {
		// The submap lock delays unregister and destruction until this callback exits,
		// while TryAddRef prevents resurrecting a proxy whose final Release reached zero.
		if (entry.second->TryAddRef() != 0)
			proxy = entry.second;
	});
	return proxy;
}

struct GraphicsFallbackKey
{
	ID3D12RootSignature *root_signature = nullptr;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE primitive_topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
	UINT num_render_targets = 0;
	DXGI_FORMAT rtv_formats[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	DXGI_FORMAT dsv_format = DXGI_FORMAT_UNKNOWN;
	bool depth_enabled = false;
	bool stencil_enabled = false;
	DXGI_SAMPLE_DESC sample_desc = { 1, 0 };

	bool operator==(const GraphicsFallbackKey &other) const
	{
		return root_signature == other.root_signature &&
			primitive_topology_type == other.primitive_topology_type &&
			num_render_targets == other.num_render_targets &&
			dsv_format == other.dsv_format &&
			depth_enabled == other.depth_enabled &&
			stencil_enabled == other.stencil_enabled &&
			sample_desc.Count == other.sample_desc.Count &&
			sample_desc.Quality == other.sample_desc.Quality &&
			std::memcmp(rtv_formats, other.rtv_formats, sizeof(rtv_formats)) == 0;
	}
};

struct GraphicsFallbackKeyHash
{
	size_t operator()(const GraphicsFallbackKey &key) const
	{
		size_t hash = reinterpret_cast<size_t>(key.root_signature);
		hash ^= static_cast<size_t>(key.primitive_topology_type) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.num_render_targets) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.dsv_format) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.depth_enabled) + (static_cast<size_t>(key.stencil_enabled) << 1);
		hash ^= static_cast<size_t>(key.sample_desc.Count) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.sample_desc.Quality) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		for (DXGI_FORMAT format : key.rtv_formats)
			hash ^= static_cast<size_t>(format) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		return hash;
	}
};

struct ComputeFallbackKey
{
	ID3D12RootSignature *root_signature = nullptr;

	bool operator==(const ComputeFallbackKey &other) const
	{
		return root_signature == other.root_signature;
	}
};

struct ComputeFallbackKeyHash
{
	size_t operator()(const ComputeFallbackKey &key) const
	{
		return reinterpret_cast<size_t>(key.root_signature);
	}
};

enum class AsyncPipelineShaderStage : uint8_t
{
	vertex,
	pixel,
	domain,
	hull,
	geometry,
	compute,
	amplification,
	mesh,
	count,
};

enum class AsyncPipelineShaderIdentityKind : uint8_t
{
	container_digest,
	full_hash,
};

struct AsyncPipelineShaderKey
{
	uint64_t identity_low = 0;
	uint64_t identity_high = 0;
	uint64_t size = 0;
	AsyncPipelineShaderStage stage = AsyncPipelineShaderStage::vertex;
	AsyncPipelineShaderIdentityKind identity_kind = AsyncPipelineShaderIdentityKind::container_digest;

	bool operator==(const AsyncPipelineShaderKey &other) const
	{
		return identity_low == other.identity_low &&
			identity_high == other.identity_high &&
			size == other.size &&
			stage == other.stage &&
			identity_kind == other.identity_kind;
	}
};

struct AsyncPipelineShaderKeyHash
{
	size_t operator()(const AsyncPipelineShaderKey &key) const
	{
		size_t hash = static_cast<size_t>(key.identity_low);
		hash ^= static_cast<size_t>(key.identity_low >> 32) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.identity_high) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.identity_high >> 32) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.size) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.stage) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		hash ^= static_cast<size_t>(key.identity_kind) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		return hash;
	}
};

struct AsyncPipelineShaderHashes
{
	std::array<AsyncPipelineShaderKey, static_cast<size_t>(AsyncPipelineShaderStage::count)> keys = {};
	size_t count = 0;
	bool available = false;
};

struct CopiedGraphicsPipelineDesc
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	com_ptr<ID3D12RootSignature> root_signature;
	std::vector<uint8_t> vs, ps, ds, hs, gs;
	std::vector<D3D12_INPUT_ELEMENT_DESC> input_elements;
	std::vector<std::string> semantic_names;
	std::vector<D3D12_SO_DECLARATION_ENTRY> stream_output_entries;
	std::vector<std::string> stream_output_semantic_names;
	std::vector<UINT> stream_output_strides;
	std::string copy_error;

	void report_copy_error(const char *error)
	{
		if (copy_error.empty())
			copy_error = error;
	}

	static void copy_bytecode(const D3D12_SHADER_BYTECODE &src, std::vector<uint8_t> &storage, D3D12_SHADER_BYTECODE &dst)
	{
		if (src.pShaderBytecode == nullptr || src.BytecodeLength == 0)
		{
			dst = {};
			return;
		}
		storage.resize(src.BytecodeLength);
		std::memcpy(storage.data(), src.pShaderBytecode, src.BytecodeLength);
		dst = { storage.data(), storage.size() };
	}

	explicit CopiedGraphicsPipelineDesc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &source)
	{
		if ((source.InputLayout.pInputElementDescs == nullptr) != (source.InputLayout.NumElements == 0))
			report_copy_error("input-layout pointer/count mismatch in source descriptor");
		else if ((source.StreamOutput.pSODeclaration == nullptr) != (source.StreamOutput.NumEntries == 0))
			report_copy_error("stream-output declaration pointer/count mismatch in source descriptor");
		else if ((source.StreamOutput.pBufferStrides == nullptr) != (source.StreamOutput.NumStrides == 0))
			report_copy_error("stream-output stride pointer/count mismatch in source descriptor");

		desc = source;
		root_signature = source.pRootSignature;
		desc.pRootSignature = root_signature.get();
		copy_bytecode(source.VS, vs, desc.VS);
		copy_bytecode(source.PS, ps, desc.PS);
		copy_bytecode(source.DS, ds, desc.DS);
		copy_bytecode(source.HS, hs, desc.HS);
		copy_bytecode(source.GS, gs, desc.GS);

		// Classic CreateGraphicsPipelineState cannot reliably consume stream/library cached blobs.
		desc.CachedPSO = {};

		if (source.InputLayout.pInputElementDescs != nullptr && source.InputLayout.NumElements != 0)
			input_elements.assign(source.InputLayout.pInputElementDescs, source.InputLayout.pInputElementDescs + source.InputLayout.NumElements);
		semantic_names.reserve(input_elements.size());
		for (D3D12_INPUT_ELEMENT_DESC &element : input_elements)
		{
			semantic_names.emplace_back(element.SemanticName != nullptr ? element.SemanticName : "");
			element.SemanticName = semantic_names.back().c_str();
		}
		desc.InputLayout = { input_elements.data(), static_cast<UINT>(input_elements.size()) };

		if (source.StreamOutput.pSODeclaration != nullptr && source.StreamOutput.NumEntries != 0)
			stream_output_entries.assign(source.StreamOutput.pSODeclaration, source.StreamOutput.pSODeclaration + source.StreamOutput.NumEntries);
		stream_output_semantic_names.reserve(stream_output_entries.size());
		for (D3D12_SO_DECLARATION_ENTRY &entry : stream_output_entries)
		{
			stream_output_semantic_names.emplace_back(entry.SemanticName != nullptr ? entry.SemanticName : "");
			entry.SemanticName = stream_output_semantic_names.back().c_str();
		}
		if (source.StreamOutput.pBufferStrides != nullptr && source.StreamOutput.NumStrides != 0)
			stream_output_strides.assign(source.StreamOutput.pBufferStrides, source.StreamOutput.pBufferStrides + source.StreamOutput.NumStrides);
		desc.StreamOutput = {
			stream_output_entries.empty() ? nullptr : stream_output_entries.data(),
			static_cast<UINT>(stream_output_entries.size()),
			stream_output_strides.empty() ? nullptr : stream_output_strides.data(),
			static_cast<UINT>(stream_output_strides.size()),
			source.StreamOutput.RasterizedStream
		};

		if (desc.InputLayout.NumElements != source.InputLayout.NumElements ||
			desc.StreamOutput.NumEntries != source.StreamOutput.NumEntries ||
			desc.StreamOutput.NumStrides != source.StreamOutput.NumStrides)
			report_copy_error("pointer-bearing array count changed while copying descriptor");
	}
};

struct CopiedComputePipelineDesc
{
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
	com_ptr<ID3D12RootSignature> root_signature;
	std::vector<uint8_t> cs;
	std::string copy_error;

	explicit CopiedComputePipelineDesc(const D3D12_COMPUTE_PIPELINE_STATE_DESC &source)
	{
		if ((source.CS.pShaderBytecode == nullptr) != (source.CS.BytecodeLength == 0))
		{
			copy_error = "compute shader pointer/length mismatch in source descriptor";
		}
		desc = source;
		root_signature = source.pRootSignature;
		desc.pRootSignature = root_signature.get();
		CopiedGraphicsPipelineDesc::copy_bytecode(source.CS, cs, desc.CS);

		// Classic CreateComputePipelineState cannot reliably consume stream/library cached blobs.
		desc.CachedPSO = {};
	}
};

struct CopiedPipelineStateStream
{
	D3D12_PIPELINE_STATE_STREAM_DESC desc = {};
	std::vector<uint8_t> stream;
	std::vector<std::vector<uint8_t>> byte_storage;
	std::vector<std::vector<char>> string_storage;
	std::vector<std::vector<D3D12_INPUT_ELEMENT_DESC>> input_layout_storage;
	std::vector<std::vector<D3D12_SO_DECLARATION_ENTRY>> stream_output_storage;
	std::vector<std::vector<UINT>> stream_output_stride_storage;
	std::vector<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> view_instance_storage;
	std::vector<com_ptr<ID3D12RootSignature>> root_signature_storage;
	bool valid = false;
	std::string copy_error;

	static size_t subobject_size(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
	{
		switch (type)
		{
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: return sizeof(D3D12_PIPELINE_STATE_STREAM_VS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: return sizeof(D3D12_PIPELINE_STATE_STREAM_PS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: return sizeof(D3D12_PIPELINE_STATE_STREAM_DS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: return sizeof(D3D12_PIPELINE_STATE_STREAM_HS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: return sizeof(D3D12_PIPELINE_STATE_STREAM_GS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: return sizeof(D3D12_PIPELINE_STATE_STREAM_CS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(D3D12_PIPELINE_STATE_STREAM_STREAM_OUTPUT);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(D3D12_PIPELINE_STATE_STREAM_BLEND_DESC);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_MASK);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(D3D12_PIPELINE_STATE_STREAM_INPUT_LAYOUT);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return sizeof(D3D12_PIPELINE_STATE_STREAM_IB_STRIP_CUT_VALUE);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return sizeof(D3D12_PIPELINE_STATE_STREAM_PRIMITIVE_TOPOLOGY);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(D3D12_PIPELINE_STATE_STREAM_RENDER_TARGET_FORMATS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL_FORMAT);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_DESC);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return sizeof(D3D12_PIPELINE_STATE_STREAM_NODE_MASK);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(D3D12_PIPELINE_STATE_STREAM_CACHED_PSO);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(D3D12_PIPELINE_STATE_STREAM_FLAGS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL1);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(D3D12_PIPELINE_STATE_STREAM_VIEW_INSTANCING);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: return sizeof(D3D12_PIPELINE_STATE_STREAM_AS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(D3D12_PIPELINE_STATE_STREAM_MS);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL2);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER1);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER2);
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE: return sizeof(D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE);
		default: return 0;
		}
	}

	static void copy_byte_span(const void *source, size_t size, const void *&dest, std::vector<std::vector<uint8_t>> &storage)
	{
		if (source == nullptr || size == 0)
		{
			dest = nullptr;
			return;
		}

		std::vector<uint8_t> copy(size);
		std::memcpy(copy.data(), source, size);
		storage.push_back(std::move(copy));
		dest = storage.back().data();
	}

	static void copy_shader_bytecode(D3D12_SHADER_BYTECODE &bytecode, std::vector<std::vector<uint8_t>> &storage)
	{
		copy_byte_span(bytecode.pShaderBytecode, bytecode.BytecodeLength, bytecode.pShaderBytecode, storage);
	}

	static void copy_cached_pso(D3D12_CACHED_PIPELINE_STATE &cached_pso, std::vector<std::vector<uint8_t>> &storage)
	{
		copy_byte_span(cached_pso.pCachedBlob, cached_pso.CachedBlobSizeInBytes, cached_pso.pCachedBlob, storage);
	}

	static void copy_serialized_root_signature(D3D12_SERIALIZED_ROOT_SIGNATURE_DESC &root_signature, std::vector<std::vector<uint8_t>> &storage)
	{
		copy_byte_span(root_signature.pSerializedBlob, root_signature.SerializedBlobSizeInBytes, root_signature.pSerializedBlob, storage);
	}

	const char *copy_string(const char *source)
	{
		if (source == nullptr)
			return nullptr;

		const size_t size = std::strlen(source) + 1;
		std::vector<char> copy(size);
		std::memcpy(copy.data(), source, size);
		string_storage.push_back(std::move(copy));
		return string_storage.back().data();
	}

	explicit CopiedPipelineStateStream(const D3D12_PIPELINE_STATE_STREAM_DESC &source)
	{
		if (source.pPipelineStateSubobjectStream == nullptr || source.SizeInBytes == 0)
			return;

		stream.resize(source.SizeInBytes);
		std::memcpy(stream.data(), source.pPipelineStateSubobjectStream, source.SizeInBytes);
		desc = { stream.size(), stream.data() };
		if ((reinterpret_cast<uintptr_t>(stream.data()) % alignof(void *)) != 0)
		{
			copy_error = "copied pipeline-state stream storage is not pointer-aligned";
		}

		const uintptr_t original_base = reinterpret_cast<uintptr_t>(source.pPipelineStateSubobjectStream);
		const uintptr_t original_end = original_base + source.SizeInBytes;
		for (uintptr_t original_p = original_base, copied_p = reinterpret_cast<uintptr_t>(stream.data()); original_p < original_end;)
		{
			if (original_p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) > original_end)
				return;

			const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(original_p);
			const size_t size = subobject_size(type);
			if (size == 0 || original_p + size > original_end)
				return;

			switch (type)
			{
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
			{
				ID3D12RootSignature *&root_signature = reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE *>(copied_p)->data;
				if (root_signature != nullptr)
				{
					root_signature_storage.emplace_back(root_signature);
					root_signature = root_signature_storage.back().get();
				}
				break;
			}
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_VS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_PS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_DS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_HS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_GS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_CS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_AS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
				copy_shader_bytecode(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_MS *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE:
				copy_serialized_root_signature(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
				copy_cached_pso(reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_CACHED_PSO *>(copied_p)->data, byte_storage);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
			{
				D3D12_INPUT_LAYOUT_DESC &layout = reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_INPUT_LAYOUT *>(copied_p)->data;
				if (layout.pInputElementDescs != nullptr && layout.NumElements != 0)
				{
					input_layout_storage.emplace_back(layout.pInputElementDescs, layout.pInputElementDescs + layout.NumElements);
					for (D3D12_INPUT_ELEMENT_DESC &element : input_layout_storage.back())
						element.SemanticName = copy_string(element.SemanticName);
					layout.pInputElementDescs = input_layout_storage.back().data();
				}
				break;
			}
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
			{
				D3D12_STREAM_OUTPUT_DESC &stream_output = reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_STREAM_OUTPUT *>(copied_p)->data;
				if (stream_output.pSODeclaration != nullptr && stream_output.NumEntries != 0)
				{
					stream_output_storage.emplace_back(stream_output.pSODeclaration, stream_output.pSODeclaration + stream_output.NumEntries);
					for (D3D12_SO_DECLARATION_ENTRY &entry : stream_output_storage.back())
						entry.SemanticName = copy_string(entry.SemanticName);
					stream_output.pSODeclaration = stream_output_storage.back().data();
				}
				if (stream_output.pBufferStrides != nullptr && stream_output.NumStrides != 0)
				{
					stream_output_stride_storage.emplace_back(stream_output.pBufferStrides, stream_output.pBufferStrides + stream_output.NumStrides);
					stream_output.pBufferStrides = stream_output_stride_storage.back().data();
				}
				break;
			}
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
			{
				D3D12_VIEW_INSTANCING_DESC &view_instancing = reinterpret_cast<D3D12_PIPELINE_STATE_STREAM_VIEW_INSTANCING *>(copied_p)->data;
				if (view_instancing.pViewInstanceLocations != nullptr && view_instancing.ViewInstanceCount != 0)
				{
					view_instance_storage.emplace_back(view_instancing.pViewInstanceLocations, view_instancing.pViewInstanceLocations + view_instancing.ViewInstanceCount);
					view_instancing.pViewInstanceLocations = view_instance_storage.back().data();
				}
				break;
			}
			default:
				break;
			}

			original_p += size;
			copied_p += size;
		}

		valid = true;
	}
};

static D3D12_BLEND_DESC make_default_blend_desc()
{
	D3D12_BLEND_DESC desc = {};
	desc.AlphaToCoverageEnable = FALSE;
	desc.IndependentBlendEnable = FALSE;
	for (D3D12_RENDER_TARGET_BLEND_DESC &render_target : desc.RenderTarget)
	{
		render_target.BlendEnable = FALSE;
		render_target.LogicOpEnable = FALSE;
		render_target.SrcBlend = D3D12_BLEND_ONE;
		render_target.DestBlend = D3D12_BLEND_ZERO;
		render_target.BlendOp = D3D12_BLEND_OP_ADD;
		render_target.SrcBlendAlpha = D3D12_BLEND_ONE;
		render_target.DestBlendAlpha = D3D12_BLEND_ZERO;
		render_target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		render_target.LogicOp = D3D12_LOGIC_OP_NOOP;
		render_target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	return desc;
}

static D3D12_RASTERIZER_DESC make_default_rasterizer_desc()
{
	D3D12_RASTERIZER_DESC desc = {};
	desc.FillMode = D3D12_FILL_MODE_SOLID;
	desc.CullMode = D3D12_CULL_MODE_BACK;
	desc.FrontCounterClockwise = FALSE;
	desc.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
	desc.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
	desc.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
	desc.DepthClipEnable = TRUE;
	desc.MultisampleEnable = FALSE;
	desc.AntialiasedLineEnable = FALSE;
	desc.ForcedSampleCount = 0;
	desc.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
	return desc;
}

static D3D12_DEPTH_STENCIL_DESC make_default_depth_stencil_desc()
{
	D3D12_DEPTH_STENCIL_DESC desc = {};
	desc.DepthEnable = FALSE;
	desc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	desc.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	desc.StencilEnable = FALSE;
	desc.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
	desc.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
	desc.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
	desc.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
	desc.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
	desc.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	desc.BackFace = desc.FrontFace;
	return desc;
}

static bool convert_depth_stencil_desc1(const D3D12_DEPTH_STENCIL_DESC1 &source, D3D12_DEPTH_STENCIL_DESC &dest)
{
	dest.DepthEnable = source.DepthEnable;
	dest.DepthWriteMask = source.DepthWriteMask;
	dest.DepthFunc = source.DepthFunc;
	dest.StencilEnable = source.StencilEnable;
	dest.StencilReadMask = source.StencilReadMask;
	dest.StencilWriteMask = source.StencilWriteMask;
	dest.FrontFace = source.FrontFace;
	dest.BackFace = source.BackFace;
	return true;
}

static bool convert_depth_stencil_desc2(const D3D12_DEPTH_STENCIL_DESC2 &source, D3D12_DEPTH_STENCIL_DESC &dest)
{
	dest.DepthEnable = source.DepthEnable;
	dest.DepthWriteMask = source.DepthWriteMask;
	dest.DepthFunc = source.DepthFunc;
	dest.StencilEnable = source.StencilEnable;
	dest.StencilReadMask = source.FrontFace.StencilReadMask;
	dest.StencilWriteMask = source.FrontFace.StencilWriteMask;
	dest.FrontFace.StencilFailOp = source.FrontFace.StencilFailOp;
	dest.FrontFace.StencilDepthFailOp = source.FrontFace.StencilDepthFailOp;
	dest.FrontFace.StencilPassOp = source.FrontFace.StencilPassOp;
	dest.FrontFace.StencilFunc = source.FrontFace.StencilFunc;
	dest.BackFace.StencilFailOp = source.BackFace.StencilFailOp;
	dest.BackFace.StencilDepthFailOp = source.BackFace.StencilDepthFailOp;
	dest.BackFace.StencilPassOp = source.BackFace.StencilPassOp;
	dest.BackFace.StencilFunc = source.BackFace.StencilFunc;
	return true;
}

static D3D12_RASTERIZER_DESC convert_rasterizer_desc1(const D3D12_RASTERIZER_DESC1 &source)
{
	D3D12_RASTERIZER_DESC dest = {};
	dest.FillMode = source.FillMode;
	dest.CullMode = source.CullMode;
	dest.FrontCounterClockwise = source.FrontCounterClockwise;
	dest.DepthBias = static_cast<INT>(source.DepthBias);
	dest.DepthBiasClamp = source.DepthBiasClamp;
	dest.SlopeScaledDepthBias = source.SlopeScaledDepthBias;
	dest.DepthClipEnable = source.DepthClipEnable;
	dest.MultisampleEnable = source.MultisampleEnable;
	dest.AntialiasedLineEnable = source.AntialiasedLineEnable;
	dest.ForcedSampleCount = source.ForcedSampleCount;
	dest.ConservativeRaster = source.ConservativeRaster;
	return dest;
}

static D3D12_RASTERIZER_DESC convert_rasterizer_desc2(const D3D12_RASTERIZER_DESC2 &source)
{
	D3D12_RASTERIZER_DESC dest = {};
	dest.FillMode = source.FillMode;
	dest.CullMode = source.CullMode;
	dest.FrontCounterClockwise = source.FrontCounterClockwise;
	dest.DepthBias = static_cast<INT>(source.DepthBias);
	dest.DepthBiasClamp = source.DepthBiasClamp;
	dest.SlopeScaledDepthBias = source.SlopeScaledDepthBias;
	dest.DepthClipEnable = source.DepthClipEnable;
	dest.MultisampleEnable = FALSE;
	dest.AntialiasedLineEnable = source.LineRasterizationMode != D3D12_LINE_RASTERIZATION_MODE_ALIASED;
	dest.ForcedSampleCount = source.ForcedSampleCount;
	dest.ConservativeRaster = source.ConservativeRaster;
	return dest;
}

static bool convert_pipeline_state_stream_to_graphics_desc(const D3D12_PIPELINE_STATE_STREAM_DESC &stream_desc, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, const char *&unsupported_reason, bool &has_cached_pso, bool &has_mesh_shader)
{
	unsupported_reason = "none";
	has_cached_pso = false;
	has_mesh_shader = false;
	if (stream_desc.pPipelineStateSubobjectStream == nullptr)
	{
		unsupported_reason = "stream has null subobject pointer";
		return false;
	}

	desc = {};
	desc.BlendState = make_default_blend_desc();
	desc.SampleMask = UINT_MAX;
	desc.RasterizerState = make_default_rasterizer_desc();
	desc.DepthStencilState = make_default_depth_stencil_desc();
	desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
	desc.SampleDesc = { 1, 0 };
	desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

	bool has_graphics_shader = false;
	const uintptr_t end = reinterpret_cast<uintptr_t>(stream_desc.pPipelineStateSubobjectStream) + stream_desc.SizeInBytes;
	for (uintptr_t p = reinterpret_cast<uintptr_t>(stream_desc.pPipelineStateSubobjectStream); p < end;)
	{
		if (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) > end)
		{
			unsupported_reason = "stream truncated before subobject type";
			return false;
		}

		switch (*reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(p))
		{
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE) > end) { unsupported_reason = "stream truncated in ROOT_SIGNATURE"; return false; }
			desc.pRootSignature = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_VS) > end) { unsupported_reason = "stream truncated in VS"; return false; }
			desc.VS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_VS *>(p)->data;
			has_graphics_shader = has_graphics_shader || desc.VS.pShaderBytecode != nullptr;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_VS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_PS) > end) { unsupported_reason = "stream truncated in PS"; return false; }
			desc.PS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_PS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_PS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_DS) > end) { unsupported_reason = "stream truncated in DS"; return false; }
			desc.DS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_DS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_HS) > end) { unsupported_reason = "stream truncated in HS"; return false; }
			desc.HS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_HS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_HS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_GS) > end) { unsupported_reason = "stream truncated in GS"; return false; }
			desc.GS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_GS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_GS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_STREAM_OUTPUT) > end) { unsupported_reason = "stream truncated in STREAM_OUTPUT"; return false; }
			desc.StreamOutput = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_STREAM_OUTPUT *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_STREAM_OUTPUT);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_BLEND_DESC) > end) { unsupported_reason = "stream truncated in BLEND"; return false; }
			desc.BlendState = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_BLEND_DESC *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_BLEND_DESC);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_MASK) > end) { unsupported_reason = "stream truncated in SAMPLE_MASK"; return false; }
			desc.SampleMask = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_SAMPLE_MASK *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_MASK);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER) > end) { unsupported_reason = "stream truncated in RASTERIZER"; return false; }
			desc.RasterizerState = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_RASTERIZER *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL) > end) { unsupported_reason = "stream truncated in DEPTH_STENCIL"; return false; }
			desc.DepthStencilState = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_INPUT_LAYOUT) > end) { unsupported_reason = "stream truncated in INPUT_LAYOUT"; return false; }
			desc.InputLayout = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_INPUT_LAYOUT *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_INPUT_LAYOUT);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_IB_STRIP_CUT_VALUE) > end) { unsupported_reason = "stream truncated in IB_STRIP_CUT_VALUE"; return false; }
			desc.IBStripCutValue = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_IB_STRIP_CUT_VALUE *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_IB_STRIP_CUT_VALUE);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_PRIMITIVE_TOPOLOGY) > end) { unsupported_reason = "stream truncated in PRIMITIVE_TOPOLOGY"; return false; }
			desc.PrimitiveTopologyType = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_PRIMITIVE_TOPOLOGY *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_PRIMITIVE_TOPOLOGY);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_RENDER_TARGET_FORMATS) > end) { unsupported_reason = "stream truncated in RENDER_TARGET_FORMATS"; return false; }
			desc.NumRenderTargets = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_RENDER_TARGET_FORMATS *>(p)->data.NumRenderTargets;
			if (desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) { unsupported_reason = "stream has too many render targets"; return false; }
			std::memcpy(desc.RTVFormats, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_RENDER_TARGET_FORMATS *>(p)->data.RTFormats, sizeof(desc.RTVFormats));
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_RENDER_TARGET_FORMATS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL_FORMAT) > end) { unsupported_reason = "stream truncated in DEPTH_STENCIL_FORMAT"; return false; }
			desc.DSVFormat = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL_FORMAT *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL_FORMAT);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_DESC) > end) { unsupported_reason = "stream truncated in SAMPLE_DESC"; return false; }
			desc.SampleDesc = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_SAMPLE_DESC *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_SAMPLE_DESC);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_NODE_MASK) > end) { unsupported_reason = "stream truncated in NODE_MASK"; return false; }
			desc.NodeMask = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_NODE_MASK *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_NODE_MASK);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_CACHED_PSO) > end) { unsupported_reason = "stream truncated in CACHED_PSO"; return false; }
			desc.CachedPSO = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_CACHED_PSO *>(p)->data;
			has_cached_pso = desc.CachedPSO.pCachedBlob != nullptr && desc.CachedPSO.CachedBlobSizeInBytes != 0;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_CACHED_PSO);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_FLAGS) > end) { unsupported_reason = "stream truncated in FLAGS"; return false; }
			desc.Flags = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_FLAGS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_FLAGS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL1) > end) { unsupported_reason = "stream truncated in DEPTH_STENCIL1"; return false; }
			if (!convert_depth_stencil_desc1(reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL1 *>(p)->data, desc.DepthStencilState)) { unsupported_reason = "DEPTH_STENCIL1 uses depth bounds"; return false; }
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL1);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_VIEW_INSTANCING) > end) { unsupported_reason = "stream truncated in VIEW_INSTANCING"; return false; }
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_VIEW_INSTANCING);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL2) > end) { unsupported_reason = "stream truncated in DEPTH_STENCIL2"; return false; }
			if (!convert_depth_stencil_desc2(reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL2 *>(p)->data, desc.DepthStencilState)) { unsupported_reason = "DEPTH_STENCIL2 conversion failed"; return false; }
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_DEPTH_STENCIL2);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER1) > end) { unsupported_reason = "stream truncated in RASTERIZER1"; return false; }
			desc.RasterizerState = convert_rasterizer_desc1(reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_RASTERIZER1 *>(p)->data);
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER1);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER2) > end) { unsupported_reason = "stream truncated in RASTERIZER2"; return false; }
			desc.RasterizerState = convert_rasterizer_desc2(reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_RASTERIZER2 *>(p)->data);
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_RASTERIZER2);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE) > end) { unsupported_reason = "stream truncated in SERIALIZED_ROOT_SIGNATURE"; return false; }
			if (!use_global_sentinel_fallback_pso) { unsupported_reason = "stream uses serialized root signature without sentinel fallback"; return false; }
			desc.pRootSignature = nullptr;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
			unsupported_reason = "stream is compute (CS)";
			return false;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_AS) > end) { unsupported_reason = "stream truncated in AS"; return false; }
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_AS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_MS) > end) { unsupported_reason = "stream truncated in MS"; return false; }
			has_mesh_shader = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_MS *>(p)->data.pShaderBytecode != nullptr;
			has_graphics_shader = has_graphics_shader || has_mesh_shader;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_MS);
			continue;
		default:
			unsupported_reason = "stream uses unknown subobject";
			return false;
		}
	}

	if (has_mesh_shader && desc.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED)
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;

	if (!has_graphics_shader)
	{
		unsupported_reason = "stream has no graphics shader";
		return false;
	}

	return true;
}

static bool convert_pipeline_state_stream_to_compute_desc(const D3D12_PIPELINE_STATE_STREAM_DESC &stream_desc, D3D12_COMPUTE_PIPELINE_STATE_DESC &desc, const char *&unsupported_reason, bool &has_cached_pso)
{
	unsupported_reason = "none";
	has_cached_pso = false;
	if (stream_desc.pPipelineStateSubobjectStream == nullptr)
	{
		unsupported_reason = "stream has null subobject pointer";
		return false;
	}

	desc = {};
	bool has_compute_shader = false;
	const uintptr_t end = reinterpret_cast<uintptr_t>(stream_desc.pPipelineStateSubobjectStream) + stream_desc.SizeInBytes;
	for (uintptr_t p = reinterpret_cast<uintptr_t>(stream_desc.pPipelineStateSubobjectStream); p < end;)
	{
		if (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) > end)
		{
			unsupported_reason = "stream truncated before subobject type";
			return false;
		}

		switch (*reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(p))
		{
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE) > end) { unsupported_reason = "stream truncated in ROOT_SIGNATURE"; return false; }
			desc.pRootSignature = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_ROOT_SIGNATURE);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_CS) > end) { unsupported_reason = "stream truncated in CS"; return false; }
			desc.CS = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_CS *>(p)->data;
			has_compute_shader = desc.CS.pShaderBytecode != nullptr;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_CS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_NODE_MASK) > end) { unsupported_reason = "stream truncated in NODE_MASK"; return false; }
			desc.NodeMask = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_NODE_MASK *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_NODE_MASK);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_CACHED_PSO) > end) { unsupported_reason = "stream truncated in CACHED_PSO"; return false; }
			desc.CachedPSO = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_CACHED_PSO *>(p)->data;
			has_cached_pso = desc.CachedPSO.pCachedBlob != nullptr && desc.CachedPSO.CachedBlobSizeInBytes != 0;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_CACHED_PSO);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_FLAGS) > end) { unsupported_reason = "stream truncated in FLAGS"; return false; }
			desc.Flags = reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_FLAGS *>(p)->data;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_FLAGS);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE:
			if (p + sizeof(D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE) > end) { unsupported_reason = "stream truncated in SERIALIZED_ROOT_SIGNATURE"; return false; }
			if (!use_global_sentinel_fallback_pso) { unsupported_reason = "stream uses serialized root signature without sentinel fallback"; return false; }
			desc.pRootSignature = nullptr;
			p += sizeof(D3D12_PIPELINE_STATE_STREAM_SERIALIZED_ROOT_SIGNATURE);
			continue;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
			unsupported_reason = "stream is graphics/mesh, not compute";
			return false;
		default:
			unsupported_reason = "stream uses non-compute subobject";
			return false;
		}
	}

	if (!has_compute_shader)
	{
		unsupported_reason = "stream has no compute shader";
		return false;
	}

	return true;
}

class D3D12AsyncPipelineManager final : public std::enable_shared_from_this<D3D12AsyncPipelineManager>
{
public:
	struct ResidencyJob
	{
		enum class Type
		{
			MakeResident,
			SetPriority
		};

		Type type = Type::MakeResident;
		com_ptr<ID3D12Pageable> object;
		D3D12_RESIDENCY_PRIORITY priority = D3D12_RESIDENCY_PRIORITY_NORMAL;
	};

	D3D12AsyncPipelineManager(D3D12Device *device_proxy, ID3D12Device *device) :
		_device_proxy(device_proxy), _device(device),
		_normal_compile_queue(async_pipeline_unordered_map_reserve),
		_urgent_compile_queue(async_pipeline_unordered_map_reserve)
	{
		assert(_device_proxy != nullptr);
		assert(_device != nullptr);
		_compile_jobs.reserve(async_pipeline_unordered_map_reserve);
		_compiled_shader_hashes.reserve(async_pipeline_unordered_map_reserve);
		if (!use_global_sentinel_fallback_pso)
		{
			_fallback_cache.reserve(async_pipeline_keyed_fallback_reserve);
			_compute_fallback_cache.reserve(async_pipeline_keyed_fallback_reserve);
		}

		// Cache these instead of querying once per compiled PSO.
		_device->QueryInterface(&_device1);
		_device->QueryInterface(&_device2);
		_device->AddRef();
		reshade::log::message(reshade::log::level::info, "[ASYNC] Async D3D12 PSO enabled: sentinel=%u, fallback_mode=%s, compile_workers=%u (%u%% of %u hardware threads).", use_global_sentinel_fallback_pso, get_async_pipeline_fallback_mode_name(), _compile_worker_count, async_pipeline_compile_worker_thread_percentage, _hardware_thread_count);
		for (uint32_t i = 0; i < _compile_worker_count; ++i)
			_workers.emplace_back([this]() { worker_loop(); });
		_residency_worker = std::thread([this]() { residency_worker_loop(); });
#ifdef TRACY_ENABLE
		// The profiler was started before this manager was created
#ifdef RESHADE_TRACY_AFTERMATH
		initialize_d3d12_aftermath(_device);
#endif
		_dred_monitor = std::make_unique<D3D12DredMonitor>(_device);
#endif
	}
	~D3D12AsyncPipelineManager()
	{
		shutdown();
		_device->Release();
	}

	// Set once by create_d3d12_async_pipeline_manager; proxies only hold weak references.
	std::shared_ptr<D3D12AsyncPipelineManager> _self;

	// Idempotent; stops and joins all worker threads.
	void shutdown()
	{
		if (_shutdown_done.exchange(true))
			return;

#ifdef TRACY_ENABLE
		// Waits for a report that is in progress, while the device still is alive
		_dred_monitor.reset();
#endif

		{
			std::unique_lock<std::shared_mutex> lock(_compile_lifecycle_mutex);
			_stop = true;
		}
		_compile_work_semaphore.signal(static_cast<int>(_compile_worker_count));
		for (std::thread &worker : _workers)
			if (worker.joinable())
				worker.join();
		// Wait for jobs being compiled on recording threads, no new ones start once '_stop' is set
		while (_active_steals.load() != 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));

		cancel_queued_compile_jobs();
		{
			std::lock_guard<std::mutex> lock(_residency_queue_mutex);
			_residency_stop = true;
		}
		_residency_cv.notify_all();
		if (_residency_worker.joinable())
			_residency_worker.join();
	}

	std::shared_ptr<D3D12AsyncPipelineManager> shutdown_and_detach()
	{
		shutdown();
		_device_proxy = nullptr;
		return std::move(_self);
	}

	HRESULT create_graphics_pipeline_state(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
	{
		ZoneScopedN("PSO create Graphics");

		if (pipeline_state == nullptr)
			return E_POINTER;
		*pipeline_state = nullptr;

		if (riid != __uuidof(ID3D12PipelineState))
		{
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, riid == __uuidof(ID3D12PipelineState1) ? "ID3D12PipelineState1 requested" : "unsupported riid");
		}

		if constexpr (!async_graphics_fallback_enabled)
		{
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, "graphics async fallback disabled");
		}

		const char *unsupported_reason = "none";
		D3D12_GRAPHICS_PIPELINE_STATE_DESC working_desc = *desc;
		const AsyncPipelineShaderHashes shader_hashes = get_shader_hashes(working_desc);
		if (are_all_shader_hashes_compiled(shader_hashes))
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, "digest hit", &shader_hashes);

		if (requires_synchronous_creation(working_desc, false, unsupported_reason))
		{
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, unsupported_reason, &shader_hashes);
		}
		if (!is_supported(working_desc, unsupported_reason, use_global_sentinel_fallback_pso))
		{
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, unsupported_reason, &shader_hashes);
		}

		com_ptr<ID3D12PipelineState> fallback;
		const HRESULT fallback_hr = get_or_create_fallback(working_desc, fallback);
		if (FAILED(fallback_hr))
		{
			TRACE_ASYNC_PIPELINE_FAILURE(fallback_hr, "PSO fallback failed (Graphics): hr=0x%08lX", static_cast<unsigned long>(fallback_hr));
			return create_graphics_pipeline_state_synchronously(desc, riid, pipeline_state, "fallback creation failed", &shader_hashes);
		}

		const uint64_t id = _next_proxy_id.fetch_add(1, std::memory_order_relaxed);
		D3D12AsyncPipelineProxy *const proxy = new D3D12AsyncPipelineProxy(weak_from_this(), _device, fallback.get(), id, D3D12AsyncPipelineFallbackKind::graphics);

		CompileJob job = {};
		job.proxy = proxy;
		job.graphics_desc = std::make_unique<CopiedGraphicsPipelineDesc>(working_desc);
		job.shader_hashes = shader_hashes;
		job.id = id;
		enqueue_compile_job(std::move(job));
		*pipeline_state = proxy;
		return S_OK;
	}

	HRESULT create_compute_pipeline_state(const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
	{
		ZoneScopedN("PSO create Compute");

		if (pipeline_state == nullptr)
			return E_POINTER;
		*pipeline_state = nullptr;

		if (riid != __uuidof(ID3D12PipelineState))
		{
			return create_compute_pipeline_state_synchronously(desc, riid, pipeline_state, riid == __uuidof(ID3D12PipelineState1) ? "ID3D12PipelineState1 requested" : "unsupported riid");
		}

		if constexpr (!async_compute_fallback_enabled)
		{
			return create_compute_pipeline_state_synchronously(desc, riid, pipeline_state, "compute async fallback disabled");
		}

		const AsyncPipelineShaderHashes shader_hashes = get_shader_hashes(*desc);
		if (are_all_shader_hashes_compiled(shader_hashes))
			return create_compute_pipeline_state_synchronously(desc, riid, pipeline_state, "digest hit", &shader_hashes);

		const char *unsupported_reason = "none";
		D3D12_COMPUTE_PIPELINE_STATE_DESC working_desc = *desc;
		if (!is_supported(working_desc, unsupported_reason, use_global_sentinel_fallback_pso))
		{
			return create_compute_pipeline_state_synchronously(desc, riid, pipeline_state, unsupported_reason, &shader_hashes);
		}

		com_ptr<ID3D12PipelineState> fallback;
		const HRESULT fallback_hr = get_or_create_compute_fallback(working_desc, fallback);
		if (FAILED(fallback_hr))
		{
			TRACE_ASYNC_PIPELINE_FAILURE(fallback_hr, "PSO fallback failed (Compute): hr=0x%08lX", static_cast<unsigned long>(fallback_hr));
			return create_compute_pipeline_state_synchronously(desc, riid, pipeline_state, "compute fallback creation failed", &shader_hashes);
		}

		const uint64_t id = _next_proxy_id.fetch_add(1, std::memory_order_relaxed);
		D3D12AsyncPipelineProxy *const proxy = new D3D12AsyncPipelineProxy(weak_from_this(), _device, fallback.get(), id, D3D12AsyncPipelineFallbackKind::compute);

		CompileJob job = {};
		job.proxy = proxy;
		job.compute_desc = std::make_unique<CopiedComputePipelineDesc>(working_desc);
		job.shader_hashes = shader_hashes;
		job.is_compute_job = true;
		job.id = id;
		enqueue_compile_job(std::move(job));
		*pipeline_state = proxy;
		return S_OK;
	}

	HRESULT create_pipeline_state_stream(const D3D12_PIPELINE_STATE_STREAM_DESC *stream_desc, REFIID riid, void **pipeline_state)
	{
		ZoneScopedN("PSO create Stream");

		if (pipeline_state == nullptr)
			return E_POINTER;
		*pipeline_state = nullptr;

		if (stream_desc == nullptr)
			return E_INVALIDARG;

		if (_device2 == nullptr)
			return E_NOINTERFACE;

		if (riid != __uuidof(ID3D12PipelineState) && riid != __uuidof(ID3D12PipelineState1))
		{
			ZoneScopedN("PSO sync Stream");
			ZoneText("unsupported riid", 16);
			return _device2->CreatePipelineState(stream_desc, riid, pipeline_state);
		}

		const AsyncPipelineShaderHashes stream_shader_hashes = get_shader_hashes(*stream_desc);

		if (riid == __uuidof(ID3D12PipelineState1))
			return create_pipeline_state_stream_with_events(*stream_desc, riid, pipeline_state, "ID3D12PipelineState1 requested", &stream_shader_hashes);
		if (are_all_shader_hashes_compiled(stream_shader_hashes))
			return create_pipeline_state_stream_with_events(*stream_desc, riid, pipeline_state, "digest hit", &stream_shader_hashes);

		D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics_desc = {};
		bool graphics_has_cached_pso = false;
		bool graphics_has_mesh_shader = false;
		const char *graphics_unsupported_reason = "none";
		D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc = {};
		bool compute_has_cached_pso = false;
		const char *compute_unsupported_reason = "none";
		const char *stream_sync_reason = nullptr; // Set before every 'goto sync_with_events'
		if (convert_pipeline_state_stream_to_graphics_desc(*stream_desc, graphics_desc, graphics_unsupported_reason, graphics_has_cached_pso, graphics_has_mesh_shader))
		{
			if constexpr (!async_graphics_fallback_enabled)
			{
				stream_sync_reason = "graphics stream async fallback disabled";
				goto sync_with_events;
			}
			if (requires_synchronous_creation(graphics_desc, graphics_has_mesh_shader, graphics_unsupported_reason))
			{
				stream_sync_reason = graphics_unsupported_reason;
				goto sync_with_events;
			}
			if (graphics_has_cached_pso)
			{
				stream_sync_reason = "graphics stream uses cached PSO / pipeline library";
				goto sync_with_events;
			}
			if (!is_supported(graphics_desc, graphics_unsupported_reason, use_global_sentinel_fallback_pso))
			{
				stream_sync_reason = graphics_unsupported_reason;
				goto sync_with_events;
			}
			com_ptr<ID3D12PipelineState> fallback;
			const HRESULT fallback_hr = get_or_create_fallback(graphics_desc, fallback);
			if (FAILED(fallback_hr))
			{
				TRACE_ASYNC_PIPELINE_FAILURE(fallback_hr, "PSO fallback failed (Stream Graphics): hr=0x%08lX", static_cast<unsigned long>(fallback_hr));
				stream_sync_reason = "graphics fallback creation failed";
				goto sync_with_events;
			}

			const uint64_t id = _next_proxy_id.fetch_add(1, std::memory_order_relaxed);
			D3D12AsyncPipelineProxy *const proxy = new D3D12AsyncPipelineProxy(weak_from_this(), _device, fallback.get(), id, D3D12AsyncPipelineFallbackKind::graphics);
			std::unique_ptr<CopiedPipelineStateStream> copied_stream_desc = std::make_unique<CopiedPipelineStateStream>(*stream_desc);
			if (!copied_stream_desc->valid)
			{
				proxy->Release();
				stream_sync_reason = "graphics stream copy failed";
				goto sync_with_events;
			}

			CompileJob job = {};
			job.proxy = proxy;
			job.stream_desc = std::move(copied_stream_desc);
			job.shader_hashes = stream_shader_hashes;
			job.id = id;
			enqueue_compile_job(std::move(job));
			*pipeline_state = proxy;
			return S_OK;
		}

		if (convert_pipeline_state_stream_to_compute_desc(*stream_desc, compute_desc, compute_unsupported_reason, compute_has_cached_pso))
		{
			if constexpr (!async_compute_fallback_enabled)
			{
				stream_sync_reason = "compute stream async fallback disabled";
				goto sync_with_events;
			}
			if (compute_has_cached_pso)
			{
				stream_sync_reason = "compute stream uses cached PSO / pipeline library";
				goto sync_with_events;
			}
			if (!is_supported(compute_desc, compute_unsupported_reason, use_global_sentinel_fallback_pso))
			{
				stream_sync_reason = compute_unsupported_reason;
				goto sync_with_events;
			}
			com_ptr<ID3D12PipelineState> fallback;
			const HRESULT fallback_hr = get_or_create_compute_fallback(compute_desc, fallback);
			if (FAILED(fallback_hr))
			{
				TRACE_ASYNC_PIPELINE_FAILURE(fallback_hr, "PSO fallback failed (Stream Compute): hr=0x%08lX", static_cast<unsigned long>(fallback_hr));
				stream_sync_reason = "compute fallback creation failed";
				goto sync_with_events;
			}

			const uint64_t id = _next_proxy_id.fetch_add(1, std::memory_order_relaxed);
			D3D12AsyncPipelineProxy *const proxy = new D3D12AsyncPipelineProxy(weak_from_this(), _device, fallback.get(), id, D3D12AsyncPipelineFallbackKind::compute);
			std::unique_ptr<CopiedPipelineStateStream> copied_stream_desc = std::make_unique<CopiedPipelineStateStream>(*stream_desc);
			if (!copied_stream_desc->valid)
			{
				proxy->Release();
				stream_sync_reason = "compute stream copy failed";
				goto sync_with_events;
			}

			CompileJob job = {};
			job.proxy = proxy;
			job.stream_desc = std::move(copied_stream_desc);
			job.shader_hashes = stream_shader_hashes;
			job.is_compute_job = true;
			job.id = id;
			enqueue_compile_job(std::move(job));
			*pipeline_state = proxy;
			return S_OK;
		}

		// The graphics conversion gives up on compute streams right away, so the compute conversion knows why those are unsupported
		stream_sync_reason = std::strcmp(graphics_unsupported_reason, "stream is compute (CS)") == 0 ? compute_unsupported_reason : graphics_unsupported_reason;

sync_with_events:
		return create_pipeline_state_stream_with_events(*stream_desc, riid, pipeline_state, stream_sync_reason, &stream_shader_hashes);
	}

private:
	// Total bytecode size of all shader stages, only used for profiling
	static uint64_t get_total_shader_bytes(const AsyncPipelineShaderHashes &hashes)
	{
		uint64_t total = 0;
		for (size_t i = 0; i < hashes.count; ++i)
			total += hashes.keys[i].size;
		return total;
	}

	template <typename Desc, typename CreateFn>
	HRESULT create_pipeline_state_synchronously_impl(const Desc *desc, REFIID riid, void **pipeline_state, const AsyncPipelineShaderHashes *shader_hashes, CreateFn &&create)
	{
#if RESHADE_ADDON >= 2
		if (riid == __uuidof(ID3D12PipelineState) || riid == __uuidof(ID3D12PipelineState1))
		{
			HRESULT event_hr = S_OK;
			ID3D12PipelineState *event_pipeline = nullptr;
			bool addon_override = false;
			if (_device_proxy->invoke_create_and_init_pipeline_event(*desc, event_pipeline, event_hr, true, &addon_override, _device2.get()))
			{
				if (SUCCEEDED(event_hr))
				{
					if (riid == __uuidof(ID3D12PipelineState))
					{
						*pipeline_state = event_pipeline;
					}
					else
					{
						event_hr = event_pipeline->QueryInterface(riid, pipeline_state);
						event_pipeline->Release();
					}
					// Add-on replacement may compile modified shaders.
					if (SUCCEEDED(event_hr) && !addon_override)
						mark_shader_hashes_compiled(shader_hashes != nullptr ? *shader_hashes : get_shader_hashes(*desc));
				}
				return event_hr;
			}
		}
#endif
		const HRESULT hr = create(desc, riid, pipeline_state);
		if (SUCCEEDED(hr))
			mark_shader_hashes_compiled(shader_hashes != nullptr ? *shader_hashes : get_shader_hashes(*desc));
		return hr;
	}

	HRESULT create_graphics_pipeline_state_synchronously(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state, [[maybe_unused]] const char *sync_reason, const AsyncPipelineShaderHashes *shader_hashes = nullptr)
	{
#ifdef TRACY_ENABLE
		// Digest hits get their own zone, so that they do not skew the statistics of the other synchronous paths
		// Only they carry the shader size, a value would break grouping the sync zones by their reason text
		const bool is_digest_hit = sync_reason != nullptr && std::strcmp(sync_reason, "digest hit") == 0;
		ZoneNamedN(digest_zone, "PSO digest hit Graphics", is_digest_hit);
		ZoneNamedN(sync_zone, "PSO sync Graphics", !is_digest_hit);
		if (is_digest_hit && shader_hashes != nullptr)
		{
			ZoneValueV(digest_zone, get_total_shader_bytes(*shader_hashes));
		}
		else if (sync_reason != nullptr)
		{
			ZoneTextV(sync_zone, sync_reason, std::strlen(sync_reason));
		}
#endif
		return create_pipeline_state_synchronously_impl(desc, riid, pipeline_state, shader_hashes,
			[this](const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, REFIID r, void **p) { return _device->CreateGraphicsPipelineState(d, r, p); });
	}

	HRESULT create_compute_pipeline_state_synchronously(const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state, [[maybe_unused]] const char *sync_reason, const AsyncPipelineShaderHashes *shader_hashes = nullptr)
	{
#ifdef TRACY_ENABLE
		const bool is_digest_hit = sync_reason != nullptr && std::strcmp(sync_reason, "digest hit") == 0;
		ZoneNamedN(digest_zone, "PSO digest hit Compute", is_digest_hit);
		ZoneNamedN(sync_zone, "PSO sync Compute", !is_digest_hit);
		if (is_digest_hit && shader_hashes != nullptr)
		{
			ZoneValueV(digest_zone, get_total_shader_bytes(*shader_hashes));
		}
		else if (sync_reason != nullptr)
		{
			ZoneTextV(sync_zone, sync_reason, std::strlen(sync_reason));
		}
#endif
		return create_pipeline_state_synchronously_impl(desc, riid, pipeline_state, shader_hashes,
			[this](const D3D12_COMPUTE_PIPELINE_STATE_DESC *d, REFIID r, void **p) { return _device->CreateComputePipelineState(d, r, p); });
	}

	HRESULT create_pipeline_state_stream_with_events(const D3D12_PIPELINE_STATE_STREAM_DESC &stream_desc, REFIID riid, void **pipeline_state, [[maybe_unused]] const char *sync_reason, const AsyncPipelineShaderHashes *shader_hashes = nullptr)
	{
#ifdef TRACY_ENABLE
		const bool is_digest_hit = sync_reason != nullptr && std::strcmp(sync_reason, "digest hit") == 0;
		ZoneNamedN(digest_zone, "PSO digest hit Stream", is_digest_hit);
		ZoneNamedN(sync_zone, "PSO sync Stream", !is_digest_hit);
		if (is_digest_hit && shader_hashes != nullptr)
		{
			ZoneValueV(digest_zone, get_total_shader_bytes(*shader_hashes));
		}
		else if (sync_reason != nullptr)
		{
			ZoneTextV(sync_zone, sync_reason, std::strlen(sync_reason));
		}
#endif
		HRESULT hr = S_OK;
#if RESHADE_ADDON >= 2
		ID3D12PipelineState *event_pipeline = nullptr;
		bool addon_override = false;
		if (_device_proxy->invoke_create_and_init_pipeline_event(stream_desc, event_pipeline, hr, true, &addon_override, _device2.get()))
		{
			if (SUCCEEDED(hr))
			{
				if (riid == __uuidof(ID3D12PipelineState))
				{
					*pipeline_state = event_pipeline;
				}
				else
				{
					hr = event_pipeline->QueryInterface(riid, pipeline_state);
					event_pipeline->Release();
				}
				// Add-on replacement may compile modified shaders.
				if (SUCCEEDED(hr) && !addon_override)
					mark_shader_hashes_compiled(shader_hashes != nullptr ? *shader_hashes : get_shader_hashes(stream_desc));
			}
			return hr;
		}
#endif
		if (_device2 == nullptr)
			return E_NOINTERFACE;
		hr = _device2->CreatePipelineState(&stream_desc, riid, pipeline_state);
		if (SUCCEEDED(hr))
			mark_shader_hashes_compiled(shader_hashes != nullptr ? *shader_hashes : get_shader_hashes(stream_desc));
		return hr;
	}

#ifdef TRACY_ENABLE
	// Failures caused by shutdown or a removed device are expected, the latter being reported by DRED and Aftermath already
	bool should_report_tracy_pipeline_failure(HRESULT hr) const
	{
		if (_stop.load(std::memory_order_relaxed))
			return false;

		switch (hr)
		{
		case DXGI_ERROR_DEVICE_REMOVED:
		case DXGI_ERROR_DEVICE_HUNG:
		case DXGI_ERROR_DEVICE_RESET:
		case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
			return false;
		}

		return _device == nullptr || SUCCEEDED(_device->GetDeviceRemovedReason());
	}
#endif

	struct CompileJob
	{
		enum class State : uint8_t
		{
			queued,
			promoting,
			priority_queued,
			claimed,
			finished,
		};

		D3D12AsyncPipelineProxy *proxy = nullptr;
		std::unique_ptr<CopiedGraphicsPipelineDesc> graphics_desc;
		std::unique_ptr<CopiedComputePipelineDesc> compute_desc;
		std::unique_ptr<CopiedPipelineStateStream> stream_desc;
		AsyncPipelineShaderHashes shader_hashes;
		bool is_compute_job = false;
		uint64_t id = 0;
		std::atomic<State> state { State::queued };
	};
	using CompileJobPtr = std::shared_ptr<CompileJob>;
	static bool is_supported(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, const char *&unsupported_reason, bool allow_null_root_signature = false)
	{
		unsupported_reason = "none";
		if (!allow_null_root_signature && desc.pRootSignature == nullptr)
		{
			unsupported_reason = "graphics desc has null root signature";
			return false;
		}
		if (desc.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED)
		{
			unsupported_reason = "graphics desc has undefined topology";
			return false;
		}
		if (desc.CachedPSO.pCachedBlob != nullptr && desc.CachedPSO.CachedBlobSizeInBytes != 0)
		{
			unsupported_reason = "graphics desc uses cached PSO";
			return false;
		}
		if (desc.NodeMask != 0 && desc.NodeMask != 1)
		{
			unsupported_reason = "graphics desc uses multi-adapter node mask";
			return false;
		}
		return true;
	}

	// Mesh, geometry, tessellation and stream-output pipelines are rare and have no safe fallback, so are never compiled asynchronously
	static bool requires_synchronous_creation(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, bool has_mesh_shader, const char *&reason)
	{
		if (has_mesh_shader)
		{
			reason = "synchronous mesh pipeline";
			return true;
		}
		if (desc.GS.pShaderBytecode != nullptr && desc.GS.BytecodeLength != 0)
		{
			reason = "synchronous geometry-shader pipeline";
			return true;
		}
		if ((desc.HS.pShaderBytecode != nullptr && desc.HS.BytecodeLength != 0) ||
			(desc.DS.pShaderBytecode != nullptr && desc.DS.BytecodeLength != 0))
		{
			reason = "synchronous tessellation pipeline";
			return true;
		}
		if (desc.StreamOutput.NumEntries != 0 || desc.StreamOutput.NumStrides != 0)
		{
			reason = "synchronous stream-output pipeline";
			return true;
		}
		return false;
	}

	static bool is_supported(const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc, const char *&unsupported_reason, bool allow_null_root_signature = false)
	{
		unsupported_reason = "none";
		if (!allow_null_root_signature && desc.pRootSignature == nullptr)
		{
			unsupported_reason = "compute desc has null root signature";
			return false;
		}
		if (desc.CS.pShaderBytecode == nullptr || desc.CS.BytecodeLength == 0)
		{
			unsupported_reason = "compute desc has no compute shader";
			return false;
		}
		if (desc.CachedPSO.pCachedBlob != nullptr && desc.CachedPSO.CachedBlobSizeInBytes != 0)
		{
			unsupported_reason = "compute desc uses cached PSO";
			return false;
		}
		if (desc.NodeMask != 0 && desc.NodeMask != 1)
		{
			unsupported_reason = "compute desc uses multi-adapter node mask";
			return false;
		}
		return true;
	}

	static GraphicsFallbackKey make_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc)
	{
		GraphicsFallbackKey key = {};
		key.root_signature = desc.pRootSignature;
		key.primitive_topology_type = desc.PrimitiveTopologyType;
		key.num_render_targets = desc.NumRenderTargets;
		std::memcpy(key.rtv_formats, desc.RTVFormats, sizeof(key.rtv_formats));
		key.dsv_format = desc.DSVFormat;
		key.depth_enabled = desc.DepthStencilState.DepthEnable != FALSE;
		key.stencil_enabled = desc.DepthStencilState.StencilEnable != FALSE;
		key.sample_desc = desc.SampleDesc;
		return key;
	}

	static ComputeFallbackKey make_key(const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc)
	{
		ComputeFallbackKey key = {};
		key.root_signature = desc.pRootSignature;
		return key;
	}

	HRESULT get_or_create_dummy_root_signature(com_ptr<ID3D12RootSignature> &root_signature)
	{
		{
			std::lock_guard<std::mutex> lock(_dummy_root_signature_mutex);
			if (_dummy_root_signature != nullptr)
			{
				root_signature = _dummy_root_signature;
				return S_OK;
			}
		}

		D3D12_ROOT_SIGNATURE_DESC desc = {};
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

		com_ptr<ID3DBlob> blob, error_blob;
		HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error_blob);
		if (FAILED(hr))
			return hr;

		com_ptr<ID3D12RootSignature> created;
		hr = _device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&created));
		if (FAILED(hr))
			return hr;

		std::lock_guard<std::mutex> lock(_dummy_root_signature_mutex);
		if (_dummy_root_signature == nullptr)
			_dummy_root_signature = created;
		root_signature = _dummy_root_signature;
		return S_OK;
	}

	HRESULT get_or_create_fallback(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &source_desc, com_ptr<ID3D12PipelineState> &fallback)
	{
		ZoneScopedN("PSO fallback Graphics");
		GraphicsFallbackKey key = make_key(source_desc);
		if (use_global_sentinel_fallback_pso)
		{
			std::unique_lock<std::mutex> lock(_fallback_mutex);
			ZoneNamedN(wait_zone, "PSO sentinel wait", _global_fallback_state == AsyncPipelineSentinelState::creating);
			_fallback_cv.wait(lock, [this]() { return _global_fallback_state != AsyncPipelineSentinelState::creating; });
			if (_global_fallback_state == AsyncPipelineSentinelState::ready)
			{
				fallback = _global_fallback;
				return S_OK;
			}
			_global_fallback_state = AsyncPipelineSentinelState::creating;
		}
		else
		{
			std::lock_guard<std::mutex> lock(_fallback_mutex);
			if (_fallback_cache.if_contains(key, [&fallback](const auto &entry) { fallback = entry.second; }))
				return S_OK;
		}

		D3D12_SHADER_BYTECODE vs = {}, ps = {};
		ensure_fallback_shaders(vs, ps);
		com_ptr<ID3D12RootSignature> dummy_root_signature;
		if (use_global_sentinel_fallback_pso)
		{
			const HRESULT root_signature_hr = get_or_create_dummy_root_signature(dummy_root_signature);
			if (FAILED(root_signature_hr))
			{
				{
					std::lock_guard<std::mutex> lock(_fallback_mutex);
					_global_fallback_state = AsyncPipelineSentinelState::not_started;
				}
				_fallback_cv.notify_all();
				return root_signature_hr;
			}
		}

		D3D12_GRAPHICS_PIPELINE_STATE_DESC fallback_desc = {};
		fallback_desc.pRootSignature = use_global_sentinel_fallback_pso ? dummy_root_signature.get() : source_desc.pRootSignature;
		fallback_desc.VS = vs;
		fallback_desc.PS = ps;
		fallback_desc.BlendState.AlphaToCoverageEnable = FALSE;
		fallback_desc.BlendState.IndependentBlendEnable = FALSE;
		for (D3D12_RENDER_TARGET_BLEND_DESC &render_target : fallback_desc.BlendState.RenderTarget)
		{
			render_target.BlendEnable = FALSE;
			render_target.LogicOpEnable = FALSE;
			render_target.SrcBlend = D3D12_BLEND_ONE;
			render_target.DestBlend = D3D12_BLEND_ZERO;
			render_target.BlendOp = D3D12_BLEND_OP_ADD;
			render_target.SrcBlendAlpha = D3D12_BLEND_ONE;
			render_target.DestBlendAlpha = D3D12_BLEND_ZERO;
			render_target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
			render_target.LogicOp = D3D12_LOGIC_OP_NOOP;
			render_target.RenderTargetWriteMask = 0;
		}
		fallback_desc.SampleMask = UINT_MAX;
		fallback_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		fallback_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		fallback_desc.RasterizerState.FrontCounterClockwise = FALSE;
		fallback_desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
		fallback_desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
		fallback_desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
		fallback_desc.RasterizerState.DepthClipEnable = TRUE;
		fallback_desc.RasterizerState.MultisampleEnable = FALSE;
		fallback_desc.RasterizerState.AntialiasedLineEnable = FALSE;
		fallback_desc.RasterizerState.ForcedSampleCount = 0;
		fallback_desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
		fallback_desc.DepthStencilState.DepthEnable = use_global_sentinel_fallback_pso ? FALSE : key.depth_enabled;
		fallback_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		fallback_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		fallback_desc.DepthStencilState.StencilEnable = FALSE;
		fallback_desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
		fallback_desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
		fallback_desc.InputLayout = {};
		fallback_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
		if (use_global_sentinel_fallback_pso)
		{
			// Canonical minimal always-valid desc; RTVFormats are zero-initialized (DXGI_FORMAT_UNKNOWN).
			// Without any render target or depth-stencil format, the debug layer accepts it on multisampled targets too.
			fallback_desc.SampleDesc = { 1, 0 };
			fallback_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			fallback_desc.NumRenderTargets = 0;
			fallback_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
			fallback_desc.NodeMask = 0;
		}
		else
		{
			fallback_desc.PrimitiveTopologyType = key.primitive_topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH ? key.primitive_topology_type : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			fallback_desc.NumRenderTargets = key.num_render_targets;
			std::memcpy(fallback_desc.RTVFormats, key.rtv_formats, sizeof(fallback_desc.RTVFormats));
			fallback_desc.DSVFormat = key.dsv_format;
			fallback_desc.NodeMask = source_desc.NodeMask;
			fallback_desc.SampleDesc = key.sample_desc;
		}
		fallback_desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

		com_ptr<ID3D12PipelineState> created;
		HRESULT hr = E_FAIL;
		bool handled_by_addon_events = false;
#if RESHADE_ADDON >= 2
		if constexpr (publish_fallback_pipelines_to_addons && allow_addons_to_modify_fallback_pipelines)
		{
			ID3D12PipelineState *event_pipeline = nullptr;
			handled_by_addon_events = _device_proxy->invoke_create_and_init_pipeline_event(fallback_desc, event_pipeline, hr, true, nullptr, _device2.get());
			if (handled_by_addon_events && SUCCEEDED(hr))
				created = com_ptr<ID3D12PipelineState>(event_pipeline, true);
		}
#endif
		if (!handled_by_addon_events)
		{
			hr = _device->CreateGraphicsPipelineState(&fallback_desc, IID_PPV_ARGS(&created));
#if RESHADE_ADDON >= 2
			if constexpr (publish_fallback_pipelines_to_addons && !allow_addons_to_modify_fallback_pipelines)
			{
				if (SUCCEEDED(hr))
				{
					ID3D12PipelineState *event_pipeline = created.get();
					_device_proxy->invoke_create_and_init_pipeline_event(fallback_desc, event_pipeline, hr, false);
				}
			}
#endif
		}
		if (FAILED(hr))
		{
			if (use_global_sentinel_fallback_pso)
			{
				{
					std::lock_guard<std::mutex> lock(_fallback_mutex);
					_global_fallback_state = AsyncPipelineSentinelState::not_started;
				}
				_fallback_cv.notify_all();
			}
			return hr;
		}

		if (use_global_sentinel_fallback_pso)
		{
			{
				std::lock_guard<std::mutex> lock(_fallback_mutex);
				_global_fallback = created;
				_global_fallback_state = AsyncPipelineSentinelState::ready;
				fallback = _global_fallback;
			}
			_fallback_cv.notify_all();
			return S_OK;
		}
		std::lock_guard<std::mutex> lock(_fallback_mutex);
		// The returned iterator remains valid here because the outer fallback mutex
		// serializes every operation that may mutate this parallel map.
		fallback = _fallback_cache.emplace(key, created).first->second;
		return S_OK;
	}

	HRESULT get_or_create_compute_fallback(const D3D12_COMPUTE_PIPELINE_STATE_DESC &source_desc, com_ptr<ID3D12PipelineState> &fallback)
	{
		ZoneScopedN("PSO fallback Compute");
		ComputeFallbackKey key = make_key(source_desc);
		if (use_global_sentinel_fallback_pso)
		{
			std::unique_lock<std::mutex> lock(_compute_fallback_mutex);
			ZoneNamedN(wait_zone, "PSO sentinel wait", _global_compute_fallback_state == AsyncPipelineSentinelState::creating);
			_compute_fallback_cv.wait(lock, [this]() { return _global_compute_fallback_state != AsyncPipelineSentinelState::creating; });
			if (_global_compute_fallback_state == AsyncPipelineSentinelState::ready)
			{
				fallback = _global_compute_fallback;
				return S_OK;
			}
			_global_compute_fallback_state = AsyncPipelineSentinelState::creating;
		}
		else
		{
			std::lock_guard<std::mutex> lock(_compute_fallback_mutex);
			if (_compute_fallback_cache.if_contains(key, [&fallback](const auto &entry) { fallback = entry.second; }))
				return S_OK;
		}

		D3D12_SHADER_BYTECODE cs = {};
		ensure_compute_fallback_shader(cs);
		com_ptr<ID3D12RootSignature> dummy_root_signature;
		if (use_global_sentinel_fallback_pso)
		{
			const HRESULT root_signature_hr = get_or_create_dummy_root_signature(dummy_root_signature);
			if (FAILED(root_signature_hr))
			{
				{
					std::lock_guard<std::mutex> lock(_compute_fallback_mutex);
					_global_compute_fallback_state = AsyncPipelineSentinelState::not_started;
				}
				_compute_fallback_cv.notify_all();
				return root_signature_hr;
			}
		}

		D3D12_COMPUTE_PIPELINE_STATE_DESC fallback_desc = {};
		fallback_desc.pRootSignature = use_global_sentinel_fallback_pso ? dummy_root_signature.get() : source_desc.pRootSignature;
		fallback_desc.CS = cs;
		fallback_desc.NodeMask = source_desc.NodeMask;
		fallback_desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

		com_ptr<ID3D12PipelineState> created;
		HRESULT hr = E_FAIL;
		bool handled_by_addon_events = false;
#if RESHADE_ADDON >= 2
		if constexpr (publish_fallback_pipelines_to_addons && allow_addons_to_modify_fallback_pipelines)
		{
			ID3D12PipelineState *event_pipeline = nullptr;
			handled_by_addon_events = _device_proxy->invoke_create_and_init_pipeline_event(fallback_desc, event_pipeline, hr, true, nullptr, _device2.get());
			if (handled_by_addon_events && SUCCEEDED(hr))
				created = com_ptr<ID3D12PipelineState>(event_pipeline, true);
		}
#endif
		if (!handled_by_addon_events)
		{
			hr = _device->CreateComputePipelineState(&fallback_desc, IID_PPV_ARGS(&created));
#if RESHADE_ADDON >= 2
			if constexpr (publish_fallback_pipelines_to_addons && !allow_addons_to_modify_fallback_pipelines)
			{
				if (SUCCEEDED(hr))
				{
					ID3D12PipelineState *event_pipeline = created.get();
					_device_proxy->invoke_create_and_init_pipeline_event(fallback_desc, event_pipeline, hr, false);
				}
			}
#endif
		}
		if (FAILED(hr))
		{
			if (use_global_sentinel_fallback_pso)
			{
				{
					std::lock_guard<std::mutex> lock(_compute_fallback_mutex);
					_global_compute_fallback_state = AsyncPipelineSentinelState::not_started;
				}
				_compute_fallback_cv.notify_all();
			}
			return hr;
		}

		if (use_global_sentinel_fallback_pso)
		{
			{
				std::lock_guard<std::mutex> lock(_compute_fallback_mutex);
				_global_compute_fallback = created;
				_global_compute_fallback_state = AsyncPipelineSentinelState::ready;
				fallback = _global_compute_fallback;
			}
			_compute_fallback_cv.notify_all();
			return S_OK;
		}
		std::lock_guard<std::mutex> lock(_compute_fallback_mutex);
		// The returned iterator remains valid here because the outer fallback mutex
		// serializes every operation that may mutate this parallel map.
		fallback = _compute_fallback_cache.emplace(key, created).first->second;
		return S_OK;
	}

	static void ensure_fallback_shaders(D3D12_SHADER_BYTECODE &vs, D3D12_SHADER_BYTECODE &ps)
	{
		vs = { reshade::d3d12::async_pipeline_shaders::fallback_vs, sizeof(reshade::d3d12::async_pipeline_shaders::fallback_vs) };
		ps = { reshade::d3d12::async_pipeline_shaders::fallback_ps, sizeof(reshade::d3d12::async_pipeline_shaders::fallback_ps) };
	}

	static void ensure_compute_fallback_shader(D3D12_SHADER_BYTECODE &cs)
	{
		cs = { reshade::d3d12::async_pipeline_shaders::fallback_cs, sizeof(reshade::d3d12::async_pipeline_shaders::fallback_cs) };
	}

	static uint64_t hash_bytes(const void *data, size_t size)
	{
		if (data == nullptr || size == 0)
			return 0;

		uint64_t hash = 14695981039346656037ull;
		const uint8_t *const bytes = static_cast<const uint8_t *>(data);
		for (size_t i = 0; i < size; ++i)
		{
			hash ^= bytes[i];
			hash *= 1099511628211ull;
		}
		return hash;
	}

	static bool get_shader_container_digest(const D3D12_SHADER_BYTECODE &bytecode, uint64_t &identity_low, uint64_t &identity_high)
	{
		constexpr uint32_t dxbc_tag = uint32_t('D') | (uint32_t('X') << 8) | (uint32_t('B') << 16) | (uint32_t('C') << 24);
		if (bytecode.pShaderBytecode == nullptr || bytecode.BytecodeLength < sizeof(uint32_t) * 8)
			return false;

		std::array<uint32_t, 8> header;
		std::memcpy(header.data(), bytecode.pShaderBytecode, sizeof(header));
		if (header[0] != dxbc_tag ||
			header[5] != 0x00000001 ||
			static_cast<uint64_t>(header[6]) != static_cast<uint64_t>(bytecode.BytecodeLength))
			return false;

		if (header[1] == 0 && header[2] == 0 && header[3] == 0 && header[4] == 0)
			return false;

		std::memcpy(&identity_low, header.data() + 1, sizeof(identity_low));
		std::memcpy(&identity_high, header.data() + 3, sizeof(identity_high));
		return true;
	}

	static void add_shader_hash(AsyncPipelineShaderHashes &hashes, AsyncPipelineShaderStage stage, const D3D12_SHADER_BYTECODE &bytecode)
	{
		if ((bytecode.pShaderBytecode == nullptr) != (bytecode.BytecodeLength == 0))
		{
			hashes.available = false;
			return;
		}
		if (bytecode.pShaderBytecode == nullptr)
			return;
		if (hashes.count == hashes.keys.size())
		{
			hashes.available = false;
			return;
		}

		AsyncPipelineShaderKey &key = hashes.keys[hashes.count++];
		key.size = static_cast<uint64_t>(bytecode.BytecodeLength);
		key.stage = stage;

		if (get_shader_container_digest(bytecode, key.identity_low, key.identity_high))
		{
			key.identity_kind = AsyncPipelineShaderIdentityKind::container_digest;
		}
		else
		{
			key.identity_low = hash_bytes(bytecode.pShaderBytecode, bytecode.BytecodeLength);
			key.identity_high = 0;
			key.identity_kind = AsyncPipelineShaderIdentityKind::full_hash;
		}
	}

	static AsyncPipelineShaderHashes get_shader_hashes(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc)
	{
		AsyncPipelineShaderHashes hashes;
		hashes.available = true;
		add_shader_hash(hashes, AsyncPipelineShaderStage::vertex, desc.VS);
		add_shader_hash(hashes, AsyncPipelineShaderStage::pixel, desc.PS);
		add_shader_hash(hashes, AsyncPipelineShaderStage::domain, desc.DS);
		add_shader_hash(hashes, AsyncPipelineShaderStage::hull, desc.HS);
		add_shader_hash(hashes, AsyncPipelineShaderStage::geometry, desc.GS);
		return hashes;
	}

	static AsyncPipelineShaderHashes get_shader_hashes(const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc)
	{
		AsyncPipelineShaderHashes hashes;
		hashes.available = true;
		add_shader_hash(hashes, AsyncPipelineShaderStage::compute, desc.CS);
		return hashes;
	}

	static AsyncPipelineShaderHashes get_shader_hashes(const D3D12_PIPELINE_STATE_STREAM_DESC &desc)
	{
		AsyncPipelineShaderHashes hashes;
		hashes.available = true;
		if (desc.pPipelineStateSubobjectStream == nullptr || desc.SizeInBytes == 0)
		{
			hashes.available = false;
			return hashes;
		}

		const uint8_t *const stream = static_cast<const uint8_t *>(desc.pPipelineStateSubobjectStream);
		for (size_t offset = 0; offset < desc.SizeInBytes;)
		{
			if (desc.SizeInBytes - offset < sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE))
			{
				hashes.available = false;
				return hashes;
			}

			D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
			std::memcpy(&type, stream + offset, sizeof(type));
			const size_t size = CopiedPipelineStateStream::subobject_size(type);
			if (size == 0 || size > desc.SizeInBytes - offset)
			{
				hashes.available = false;
				return hashes;
			}

			const uintptr_t p = reinterpret_cast<uintptr_t>(stream + offset);
			switch (type)
			{
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: add_shader_hash(hashes, AsyncPipelineShaderStage::vertex, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_VS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: add_shader_hash(hashes, AsyncPipelineShaderStage::pixel, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_PS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: add_shader_hash(hashes, AsyncPipelineShaderStage::domain, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_DS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: add_shader_hash(hashes, AsyncPipelineShaderStage::hull, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_HS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: add_shader_hash(hashes, AsyncPipelineShaderStage::geometry, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_GS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: add_shader_hash(hashes, AsyncPipelineShaderStage::compute, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_CS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: add_shader_hash(hashes, AsyncPipelineShaderStage::amplification, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_AS *>(p)->data); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: add_shader_hash(hashes, AsyncPipelineShaderStage::mesh, reinterpret_cast<const D3D12_PIPELINE_STATE_STREAM_MS *>(p)->data); break;
			default: break;
			}
			if (!hashes.available)
				return hashes;

			offset += size;
		}

		return hashes;
	}

	bool are_all_shader_hashes_compiled(const AsyncPipelineShaderHashes &hashes)
	{
		if (!hashes.available || hashes.count == 0)
			return false;

		for (size_t i = 0; i < hashes.count; ++i)
			if (!_compiled_shader_hashes.if_contains(hashes.keys[i], [](const auto &) {}))
				return false;
		return true;
	}

	void mark_shader_hashes_compiled(const AsyncPipelineShaderHashes &hashes)
	{
		if (!hashes.available)
			return;

		for (size_t i = 0; i < hashes.count; ++i)
			_compiled_shader_hashes.try_emplace(hashes.keys[i], true);
	}

	void worker_loop()
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#ifdef TRACY_ENABLE
		tracy::SetThreadName("ReShade PSO Worker");
#endif

		moodycamel::ConsumerToken urgent_token(_urgent_compile_queue);
		moodycamel::ConsumerToken normal_token(_normal_compile_queue);
		for (;;)
		{
			_compile_work_semaphore.wait();
			if (_stop.load(std::memory_order_acquire))
				return;

			CompileJobPtr job;
			CompileJobPtr candidate;
			for (;;)
			{
				if (_urgent_compile_queue.try_dequeue(urgent_token, candidate) || _normal_compile_queue.try_dequeue(normal_token, candidate))
					break;
				if (_stop.load(std::memory_order_acquire))
					return;
				std::this_thread::yield();
			}
			while (candidate->state.load(std::memory_order_acquire) == CompileJob::State::promoting)
				std::this_thread::yield();
			CompileJob::State expected = CompileJob::State::priority_queued;
			if (candidate->state.compare_exchange_strong(expected, CompileJob::State::claimed, std::memory_order_acq_rel))
			{
				job = std::move(candidate);
			}
			else
			{
				expected = CompileJob::State::queued;
				if (candidate->state.compare_exchange_strong(expected, CompileJob::State::claimed, std::memory_order_acq_rel))
					job = std::move(candidate);
			}

			// The job was already claimed through its other queue entry
			if (job == nullptr)
				continue;
			compile_job(job);
		}
	}

	// Compiles a job the caller moved into the 'claimed' state and publishes the result
	void compile_job(const CompileJobPtr &job)
	{
		TracyPlot(tracy_plot_active_workers, static_cast<int64_t>(_active_compile_workers.fetch_add(1, std::memory_order_relaxed) + 1));
		// Covers the whole job, the native compile is its self time next to the nested "PSO publish" zone
		ZoneNamedN(graphics_zone, "PSO job Graphics", job->graphics_desc != nullptr);
		ZoneNamedN(compute_zone, "PSO job Compute", job->compute_desc != nullptr);
		ZoneNamedN(stream_graphics_zone, "PSO job Stream Graphics", job->stream_desc != nullptr && !job->is_compute_job);
		ZoneNamedN(stream_compute_zone, "PSO job Stream Compute", job->stream_desc != nullptr && job->is_compute_job);
#ifdef TRACY_ENABLE
		const uint64_t shader_bytes = get_total_shader_bytes(job->shader_hashes);
		ZoneValueV(graphics_zone, shader_bytes);
		ZoneValueV(compute_zone, shader_bytes);
		ZoneValueV(stream_graphics_zone, shader_bytes);
		ZoneValueV(stream_compute_zone, shader_bytes);
#endif
		com_ptr<ID3D12PipelineState> real;
		HRESULT hr = E_FAIL;
		bool handled_by_addon_events = false;
		bool addon_override = false;
#if RESHADE_ADDON >= 2
		ID3D12PipelineState *event_pipeline = nullptr;
		if (job->stream_desc != nullptr)
			handled_by_addon_events = _device_proxy->invoke_create_and_init_pipeline_event(job->stream_desc->desc, event_pipeline, hr, true, &addon_override, _device2.get());
		else if (job->graphics_desc != nullptr)
			handled_by_addon_events = _device_proxy->invoke_create_and_init_pipeline_event(job->graphics_desc->desc, event_pipeline, hr, true, &addon_override, _device2.get());
		else if (job->compute_desc != nullptr)
			handled_by_addon_events = _device_proxy->invoke_create_and_init_pipeline_event(job->compute_desc->desc, event_pipeline, hr, true, &addon_override, _device2.get());

		if (handled_by_addon_events && SUCCEEDED(hr))
			real = com_ptr<ID3D12PipelineState>(event_pipeline, true);
#endif
		if (!handled_by_addon_events && job->stream_desc != nullptr)
		{
			hr = _device2 != nullptr ? _device2->CreatePipelineState(&job->stream_desc->desc, IID_PPV_ARGS(&real)) : E_NOINTERFACE;
		}
		else if (!handled_by_addon_events && job->graphics_desc != nullptr)
		{
			hr = _device->CreateGraphicsPipelineState(&job->graphics_desc->desc, IID_PPV_ARGS(&real));
		}
		else if (!handled_by_addon_events && job->compute_desc != nullptr)
		{
			hr = _device->CreateComputePipelineState(&job->compute_desc->desc, IID_PPV_ARGS(&real));
		}
		if (SUCCEEDED(hr))
		{
			// Add-on replacement may compile modified shaders, so only publish the
			// original identities when this path made the corresponding native call.
			if (!handled_by_addon_events || !addon_override)
				mark_shader_hashes_compiled(job->shader_hashes);
			job->proxy->set_real(real.get());
		}
		else
		{
#ifdef TRACY_ENABLE
			const std::string &copy_error =
				job->stream_desc != nullptr ? job->stream_desc->copy_error :
				job->graphics_desc != nullptr ? job->graphics_desc->copy_error : job->compute_desc->copy_error;
#endif
			TRACE_ASYNC_PIPELINE_FAILURE(hr, "PSO compile failed (%s): hr=0x%08lX bytes=%llu%s%s",
				job->graphics_desc != nullptr ? "Graphics" : job->compute_desc != nullptr ? "Compute" : job->is_compute_job ? "Stream Compute" : "Stream Graphics",
				static_cast<unsigned long>(hr), static_cast<unsigned long long>(shader_bytes),
				copy_error.empty() ? "" : ", descriptor copy error: ", copy_error.c_str());
			job->proxy->set_compile_failed(hr);
		}
		job->state.store(CompileJob::State::finished, std::memory_order_release);
		_compile_jobs.erase_if(job->id, [&job](const auto &entry) { return entry.second.get() == job.get(); });
		job->graphics_desc.reset();
		job->compute_desc.reset();
		job->stream_desc.reset();
		job->proxy->Release();
		finish_pending_compile_jobs(1);
		TracyPlot(tracy_plot_active_workers, static_cast<int64_t>(_active_compile_workers.fetch_sub(1, std::memory_order_relaxed) - 1));
	}

public:
	// Compiles the job on the calling thread when no worker claimed it yet
	// The queue entries it leaves behind are ignored by the workers, which can only claim queued jobs
	void steal_compile_job(uint64_t id)
	{
		// Counted instead of locked, since add-on events raised by the compilation may take the lifecycle lock or steal another job
		// Both this increment and the '_stop' check are sequentially consistent, so 'shutdown' cannot miss a thread that saw '_stop' unset
		_active_steals.fetch_add(1);
		if (!_stop.load())
			claim_and_compile_job(id);
		_active_steals.fetch_sub(1);
	}

private:
	void claim_and_compile_job(uint64_t id)
	{
		CompileJobPtr job;
		if (!_compile_jobs.if_contains(id, [&job](const auto &entry) { job = entry.second; }))
			return;

		CompileJob::State state = job->state.load(std::memory_order_acquire);
		for (;;)
		{
			if (state == CompileJob::State::promoting)
			{
				std::this_thread::yield();
				state = job->state.load(std::memory_order_acquire);
				continue;
			}
			if (state != CompileJob::State::queued && state != CompileJob::State::priority_queued)
				return;
			if (job->state.compare_exchange_weak(state, CompileJob::State::claimed, std::memory_order_acq_rel))
				break;
		}

		ZoneScopedNC("PSO compute steal", 0xEE8822);
		compile_job(job);
	}

public:
	bool prioritize_compile_job(uint64_t id)
	{
		std::shared_lock<std::shared_mutex> lifecycle_lock(_compile_lifecycle_mutex);
		if (_stop.load(std::memory_order_acquire))
			return true;

		CompileJobPtr job;
		if (!_compile_jobs.if_contains(id, [&job](const auto &entry) { job = entry.second; }))
			return true;

		CompileJob::State expected = CompileJob::State::queued;
		if (!job->state.compare_exchange_strong(expected, CompileJob::State::promoting, std::memory_order_acq_rel))
			return true;
		ZoneScopedN("PSO promote");
		// 'is_compute_job' covers both classic and stream compute, and unlike the descriptors never changes after enqueueing
		ZoneNamedN(graphics_promote_zone, "PSO Graphics Promote", !job->is_compute_job);
		ZoneNamedN(compute_promote_zone, "PSO Compute Promote", job->is_compute_job);

		if (!_urgent_compile_queue.enqueue(job))
		{
			job->state.store(CompileJob::State::queued, std::memory_order_release);
			return false;
		}
		job->state.store(CompileJob::State::priority_queued, std::memory_order_release);
		_compile_work_semaphore.signal();
		return true;
	}

	void enqueue_residency_make_resident(ID3D12Pageable *pageable)
	{
		if (pageable == nullptr)
			return;

		ResidencyJob job;
		job.type = ResidencyJob::Type::MakeResident;
		job.object = pageable;
		{
			std::lock_guard<std::mutex> lock(_residency_queue_mutex);
			if (_residency_stop)
				return;
			_residency_queue.push_back(std::move(job));
		}
		_residency_cv.notify_one();
	}

	void enqueue_residency_priority(ID3D12Pageable *pageable, D3D12_RESIDENCY_PRIORITY priority)
	{
		if (pageable == nullptr)
			return;

		ResidencyJob job;
		job.type = ResidencyJob::Type::SetPriority;
		job.object = pageable;
		job.priority = priority;
		{
			std::lock_guard<std::mutex> lock(_residency_queue_mutex);
			if (_residency_stop)
				return;
			_residency_queue.push_back(std::move(job));
		}
		_residency_cv.notify_one();
	}

	void residency_worker_loop()
	{
#ifdef TRACY_ENABLE
		tracy::SetThreadName("ReShade PSO Residency");
#endif
		for (;;)
		{
			ResidencyJob job;
			{
				std::unique_lock<std::mutex> lock(_residency_queue_mutex);
				_residency_cv.wait(lock, [this]() { return _residency_stop || !_residency_queue.empty(); });
				if (_residency_stop && _residency_queue.empty())
					return;

				job = std::move(_residency_queue.front());
				_residency_queue.pop_front();
			}

			ID3D12Pageable *const object = job.object.get();
			if (object == nullptr)
				continue;

			if (job.type == ResidencyJob::Type::MakeResident)
			{
				_device->MakeResident(1, &object);
			}
			else
			{
				const D3D12_RESIDENCY_PRIORITY priority = job.priority;
				if (_device1 != nullptr)
					_device1->SetResidencyPriority(1, &object, &priority);
			}
		}
	}

private:
	void enqueue_compile_job(CompileJob &&job)
	{
		ZoneScopedN("PSO enqueue");
		CompileJobPtr queued_job = std::make_shared<CompileJob>();
		queued_job->proxy = job.proxy;
		queued_job->graphics_desc = std::move(job.graphics_desc);
		queued_job->compute_desc = std::move(job.compute_desc);
		queued_job->stream_desc = std::move(job.stream_desc);
		queued_job->shader_hashes = job.shader_hashes;
		queued_job->is_compute_job = job.is_compute_job;
		queued_job->id = job.id;
		std::shared_lock<std::shared_mutex> lifecycle_lock(_compile_lifecycle_mutex);
		if (_stop.load(std::memory_order_acquire))
		{
			queued_job->proxy->set_compile_failed(E_ABORT);
			return;
		}

		queued_job->proxy->AddRef();
#ifdef TRACY_ENABLE
		TracyPlot(tracy_plot_pending_psos, static_cast<int64_t>(_pending_compile_jobs.fetch_add(1, std::memory_order_relaxed) + 1));
#endif
		const bool inserted = _compile_jobs.try_emplace(queued_job->id, queued_job).second;
		assert(inserted);
		if (!inserted)
		{
			finish_pending_compile_jobs(1);
			queued_job->proxy->Release();
			queued_job->proxy->set_compile_failed(E_FAIL);
			return;
		}

		if (!_normal_compile_queue.enqueue(queued_job))
		{
			_compile_jobs.erase_if(queued_job->id, [&queued_job](const auto &entry) { return entry.second.get() == queued_job.get(); });
			finish_pending_compile_jobs(1);
			queued_job->proxy->Release();
			queued_job->proxy->set_compile_failed(E_OUTOFMEMORY);
			return;
		}

		_compile_work_semaphore.signal();
	}

	void cancel_queued_compile_jobs()
	{
		CompileJobPtr queue_entry;
		while (_urgent_compile_queue.try_dequeue(queue_entry)) {}
		while (_normal_compile_queue.try_dequeue(queue_entry)) {}

		std::vector<CompileJobPtr> cancelled_jobs;
		_compile_jobs.for_each([&cancelled_jobs](const auto &entry) {
			CompileJob::State state = entry.second->state.load(std::memory_order_acquire);
			while ((state == CompileJob::State::queued || state == CompileJob::State::promoting || state == CompileJob::State::priority_queued) &&
				!entry.second->state.compare_exchange_weak(state, CompileJob::State::finished, std::memory_order_acq_rel)) {}
			if (state == CompileJob::State::queued || state == CompileJob::State::promoting || state == CompileJob::State::priority_queued)
				cancelled_jobs.push_back(entry.second);
		});

		for (const CompileJobPtr &cancelled_job : cancelled_jobs)
		{
			_compile_jobs.erase_if(cancelled_job->id, [&cancelled_job](const auto &entry) { return entry.second.get() == cancelled_job.get(); });
			cancelled_job->proxy->set_compile_failed(E_ABORT);
			cancelled_job->graphics_desc.reset();
			cancelled_job->compute_desc.reset();
			cancelled_job->stream_desc.reset();
			cancelled_job->proxy->Release();
		}
		if (!cancelled_jobs.empty())
			finish_pending_compile_jobs(static_cast<uint32_t>(cancelled_jobs.size()));

		assert(_compile_jobs.empty());
	}

	// The pending job count only feeds the profiler plot
	void finish_pending_compile_jobs([[maybe_unused]] uint32_t job_count)
	{
#ifdef TRACY_ENABLE
		const uint32_t previous_count = _pending_compile_jobs.fetch_sub(job_count, std::memory_order_relaxed);
		assert(previous_count >= job_count);
		TracyPlot(tracy_plot_pending_psos, static_cast<int64_t>(previous_count - job_count));
#endif
	}

	D3D12Device *_device_proxy = nullptr;
	ID3D12Device *_device = nullptr;
	std::atomic<uint64_t> _next_proxy_id = 1;
	std::mutex _dummy_root_signature_mutex;
	com_ptr<ID3D12RootSignature> _dummy_root_signature;
	std::mutex _fallback_mutex;
	std::condition_variable _fallback_cv;
	AsyncPipelineSentinelState _global_fallback_state = AsyncPipelineSentinelState::not_started;
	com_ptr<ID3D12PipelineState> _global_fallback;
	AsyncPipelineFallbackNodeMap<GraphicsFallbackKey, com_ptr<ID3D12PipelineState>, GraphicsFallbackKeyHash> _fallback_cache;
	std::atomic_bool _shutdown_done = false;
#ifdef TRACY_ENABLE
	std::unique_ptr<D3D12DredMonitor> _dred_monitor;
#endif
	com_ptr<ID3D12Device1> _device1;
	com_ptr<ID3D12Device2> _device2;
	std::mutex _compute_fallback_mutex;
	std::condition_variable _compute_fallback_cv;
	AsyncPipelineSentinelState _global_compute_fallback_state = AsyncPipelineSentinelState::not_started;
	com_ptr<ID3D12PipelineState> _global_compute_fallback;
	AsyncPipelineFallbackNodeMap<ComputeFallbackKey, com_ptr<ID3D12PipelineState>, ComputeFallbackKeyHash> _compute_fallback_cache;
	AsyncPipelineParallelNodeMap<AsyncPipelineShaderKey, bool, AsyncPipelineShaderKeyHash> _compiled_shader_hashes;
	moodycamel::ConcurrentQueue<CompileJobPtr> _normal_compile_queue;
	moodycamel::ConcurrentQueue<CompileJobPtr> _urgent_compile_queue;
	moodycamel::LightweightSemaphore _compile_work_semaphore { 0 };
	std::shared_mutex _compile_lifecycle_mutex;
	std::atomic<uint32_t> _active_steals = 0;
	AsyncPipelineParallelNodeMap<uint64_t, CompileJobPtr> _compile_jobs;
	std::atomic_bool _stop = false;
#ifdef TRACY_ENABLE
	std::atomic<uint32_t> _pending_compile_jobs = 0;
	std::atomic<int32_t> _active_compile_workers = 0;
#endif
	const uint32_t _hardware_thread_count = get_async_pipeline_hardware_thread_count();
	const uint32_t _compile_worker_count = get_async_pipeline_compile_worker_count(_hardware_thread_count, async_pipeline_compile_worker_thread_percentage);
	std::vector<std::thread> _workers;
	std::mutex _residency_queue_mutex;
	std::condition_variable _residency_cv;
	std::deque<ResidencyJob> _residency_queue;
	bool _residency_stop = false;
	std::thread _residency_worker;
};

static void enqueue_async_residency_make_resident(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, ID3D12Pageable *pageable)
{
	if (const auto manager = weak_manager.lock())
		manager->enqueue_residency_make_resident(pageable);
}

static bool prioritize_async_compile_job(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, uint64_t id)
{
	if (const auto manager = weak_manager.lock())
		return manager->prioritize_compile_job(id);
	return true;
}

static void steal_async_compile_job(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, uint64_t id)
{
	if (const auto manager = weak_manager.lock())
		manager->steal_compile_job(id);
}

static void enqueue_async_residency_priority(const std::weak_ptr<D3D12AsyncPipelineManager> &weak_manager, ID3D12Pageable *pageable, D3D12_RESIDENCY_PRIORITY priority)
{
	if (const auto manager = weak_manager.lock())
		manager->enqueue_residency_priority(pageable, priority);
}

void destroy_d3d12_async_pipeline_manager(D3D12AsyncPipelineManager *manager)
{
	if (manager == nullptr)
		return;
	// Proxies only hold weak references, so the manager is released here unless a proxy is momentarily using it.
	std::shared_ptr<D3D12AsyncPipelineManager> keep_alive = manager->shutdown_and_detach();
}

void enable_async_pipeline_crash_reporting()
{
#ifdef TRACY_ENABLE
	enable_d3d12_dred();
#ifdef RESHADE_TRACY_AFTERMATH
	enable_d3d12_aftermath();
#endif
#endif
}

D3D12AsyncPipelineManager *create_d3d12_async_pipeline_manager(D3D12Device *device_proxy, ID3D12Device *device)
{
	if constexpr (!async_pipeline_enabled)
		return nullptr;

	load_async_pipeline_config();
#ifdef TRACY_ENABLE
	// Before the manager spawns its worker threads, which emit profiler events
	if (!start_async_pipeline_profiler())
		return nullptr;
#endif
	auto manager = std::shared_ptr<D3D12AsyncPipelineManager>(new D3D12AsyncPipelineManager(device_proxy, device));
	manager->_self = manager;
	return manager.get();
}

HRESULT create_async_graphics_pipeline_state(D3D12AsyncPipelineManager *manager, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
{
	if constexpr (!async_pipeline_enabled)
		return E_FAIL;

	return manager != nullptr ? manager->create_graphics_pipeline_state(desc, riid, pipeline_state) : E_FAIL;
}

HRESULT create_async_compute_pipeline_state(D3D12AsyncPipelineManager *manager, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state)
{
	if constexpr (!async_pipeline_enabled)
		return E_FAIL;

	return manager != nullptr ? manager->create_compute_pipeline_state(desc, riid, pipeline_state) : E_FAIL;
}

HRESULT create_async_pipeline_state_stream(D3D12AsyncPipelineManager *manager, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **pipeline_state)
{
	if constexpr (!async_pipeline_enabled)
		return E_FAIL;

	return manager != nullptr ? manager->create_pipeline_state_stream(desc, riid, pipeline_state) : E_FAIL;
}

bool should_skip_async_pipeline_fallback_command(bool dispatch)
{
	switch (async_pipeline_fallback_mode)
	{
	case AsyncPipelineFallbackMode::skip_all:
		return true;
	case AsyncPipelineFallbackMode::allow_all:
		return false;
	case AsyncPipelineFallbackMode::skip_non_dispatches:
		return !dispatch;
	case AsyncPipelineFallbackMode::skip_dispatches:
		return dispatch;
	default:
		return true;
	}
}

D3D12AsyncPipelineProxy *get_async_pipeline_state_proxy(ID3D12PipelineState *pipeline_state)
{
	if constexpr (!async_pipeline_enabled)
		return nullptr;

	return pipeline_state != nullptr ? try_addref_async_pipeline_proxy(pipeline_state) : nullptr;
}

void release_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy)
{
	if (proxy != nullptr)
		proxy->Release();
}

ID3D12PipelineState *resolve_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy, D3D12AsyncPipelineFallbackKind *fallback_kind, bool wait_for_real)
{
	if (fallback_kind != nullptr)
		*fallback_kind = D3D12AsyncPipelineFallbackKind::none;
	if constexpr (!async_pipeline_enabled)
		return nullptr;

	return proxy != nullptr ? proxy->current_native_for_bind(fallback_kind, wait_for_real) : nullptr;
}

ID3D12PipelineState *wait_for_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy)
{
	if constexpr (!async_pipeline_enabled)
		return nullptr;

	return proxy != nullptr ? proxy->steal_or_wait_for_real() : nullptr;
}

bool store_async_pipeline_state(ID3D12PipelineState *pipeline_state, ID3D12PipelineLibrary *library, LPCWSTR name, HRESULT &hr)
{
	D3D12AsyncPipelineProxy *const proxy = get_async_pipeline_state_proxy(pipeline_state);
	if (proxy == nullptr)
		return false;

	hr = proxy->store_or_defer(library, name);
	release_async_pipeline_state_proxy(proxy);
	return true;
}

ID3D12PipelineState *resolve_async_pipeline_state(ID3D12PipelineState *pipeline_state, D3D12AsyncPipelineFallbackKind *fallback_kind, bool wait_for_real)
{
	if (fallback_kind != nullptr)
		*fallback_kind = D3D12AsyncPipelineFallbackKind::none;

	if (pipeline_state == nullptr)
		return nullptr;
	if constexpr (!async_pipeline_enabled)
		return pipeline_state;

	D3D12AsyncPipelineProxy *const proxy = get_async_pipeline_state_proxy(pipeline_state);
	if (proxy != nullptr)
	{
		ID3D12PipelineState *const native = proxy->current_native_for_bind(fallback_kind, wait_for_real);
		release_async_pipeline_state_proxy(proxy);
		return native;
	}

	return pipeline_state;
}

// Forwards the residency request to a proxy and returns the object to pass on to the device
template <typename T>
static ID3D12Pageable *resolve_async_pageable(ID3D12Pageable *pageable, T &&note_request)
{
	if constexpr (!async_pipeline_enabled)
		return pageable;

	D3D12AsyncPipelineProxy *proxy = nullptr;
	if (pageable == nullptr || FAILED(pageable->QueryInterface(__uuidof(D3D12AsyncPipelineProxy), reinterpret_cast<void **>(&proxy))))
		return pageable;

	note_request(*proxy);
	ID3D12Pageable *const native = proxy->current_native();
	release_async_pipeline_state_proxy(proxy);
	return native;
}

ID3D12Pageable *resolve_async_pageable_for_make_resident(ID3D12Pageable *pageable)
{
	return resolve_async_pageable(pageable, [](D3D12AsyncPipelineProxy &proxy) { proxy.note_make_resident_requested(); });
}
ID3D12Pageable *resolve_async_pageable_for_evict(ID3D12Pageable *pageable)
{
	return resolve_async_pageable(pageable, [](D3D12AsyncPipelineProxy &proxy) { proxy.note_evicted(); });
}
ID3D12Pageable *resolve_async_pageable_for_residency_priority(ID3D12Pageable *pageable, D3D12_RESIDENCY_PRIORITY priority)
{
	return resolve_async_pageable(pageable, [priority](D3D12AsyncPipelineProxy &proxy) { proxy.note_residency_priority(priority); });
}
