/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

// Nothing in here may write to the log, the report goes to the profiler and the raw crash dump to a file
#include "d3d12_aftermath.hpp"

#if defined(TRACY_ENABLE) && defined(RESHADE_TRACY_AFTERMATH)

#include "d3d12_crash_report.hpp"
#include <GFSDK_Aftermath.h> // Has to be included after 'd3d12.h'
#include <GFSDK_Aftermath_GpuCrashDump.h>
#include <GFSDK_Aftermath_GpuCrashDumpDecoding.h>
#include <array>
#include <atomic>
#include <cwchar> // swprintf_s, swscanf_s
#include <filesystem>
#include <iterator> // std::size
#include <mutex>
#include <vector>

extern std::filesystem::path g_reshade_dll_path;
extern std::filesystem::path g_reshade_base_path;

#ifdef _WIN64
static constexpr const wchar_t *aftermath_library_name = L"GFSDK_Aftermath_Lib.x64.dll";
static constexpr const wchar_t *aftermath_library_architecture = L"x64";
#else
static constexpr const wchar_t *aftermath_library_name = L"GFSDK_Aftermath_Lib.x86.dll";
static constexpr const wchar_t *aftermath_library_architecture = L"x86";
#endif

// Bounds on the size of a report
static constexpr uint32_t aftermath_max_resources = 16;
static constexpr uint32_t aftermath_max_shaders = 32;
static constexpr uint32_t aftermath_max_markers = 32;
static constexpr uint32_t aftermath_max_marker_text = 128;

#define AFTERMATH_FUNCTIONS(function) \
	function(EnableGpuCrashDumps) \
	function(GetCrashDumpStatus) \
	function(DX12_Initialize) \
	function(GpuCrashDump_CreateDecoder) \
	function(GpuCrashDump_DestroyDecoder) \
	function(GpuCrashDump_GetDeviceInfo) \
	function(GpuCrashDump_GetSystemInfo) \
	function(GpuCrashDump_GetPageFaultInfo) \
	function(GpuCrashDump_GetPageFaultResourceInfo) \
	function(GpuCrashDump_GetActiveShadersInfoCount) \
	function(GpuCrashDump_GetActiveShadersInfo) \
	function(GpuCrashDump_GetEventMarkersInfoCount) \
	function(GpuCrashDump_GetEventMarkersInfo)

static struct
{
#define AFTERMATH_DECLARE(name) PFN_GFSDK_Aftermath_##name name;
	AFTERMATH_FUNCTIONS(AFTERMATH_DECLARE)
#undef AFTERMATH_DECLARE
} s_aftermath = {};

// Optional, without it the reported shader hashes do not match the ones Nsight Graphics shows
static PFN_GFSDK_Aftermath_GetShaderHashForShaderInfo s_get_shader_hash = nullptr;

static std::atomic<bool> s_aftermath_enabled = false;
// Result of 'EnableGpuCrashDumps', zero when the library could not be loaded
static std::atomic<uint32_t> s_aftermath_enable_result = 0;
// The devices 'DX12_Initialize' succeeded for, identified by private data
static constexpr GUID aftermath_device_guid = { 0x6e1f8a52, 0x1c3d, 0x4b0e, { 0x9a, 0x57, 0x2f, 0x83, 0x6d, 0x14, 0xc7, 0x9b } };

static const char *get_device_status_name(GFSDK_Aftermath_Device_Status status)
{
	static constexpr const char *names[] = { "Active", "Timeout", "OutOfMemory", "PageFault", "Stopped", "Reset", "Unknown", "DmaFault", "DeviceRemovedNoGpuFault" };
	return static_cast<size_t>(status) < std::size(names) ? names[status] : "?";
}
static const char *get_fault_type_name(GFSDK_Aftermath_FaultType type)
{
	static constexpr const char *names[] = { "Unknown", "AddressTranslationError", "IllegalAccessError" };
	return static_cast<size_t>(type) < std::size(names) ? names[type] : "?";
}
static const char *get_access_type_name(GFSDK_Aftermath_AccessType type)
{
	static constexpr const char *names[] = { "Unknown", "Read", "Write", "Atomic" };
	return static_cast<size_t>(type) < std::size(names) ? names[type] : "?";
}
static const char *get_engine_name(GFSDK_Aftermath_Engine engine)
{
	static constexpr const char *names[] = { "Unknown", "Graphics", "GraphicsCompute", "Display", "CopyEngine", "VideoDecoder", "VideoEncoder", "Other" };
	return static_cast<size_t>(engine) < std::size(names) ? names[engine] : "?";
}
static const char *get_client_name(GFSDK_Aftermath_Client client)
{
	static constexpr const char *names[] = { "Unknown", "HostInterface", "FrontEnd", "PrimitiveDistributor", "GraphicsProcessingCluster", "PolymorphEngine", "RasterEngine", "Rasterizer2D", "RenderOutputUnit", "TextureProcessingCluster", "CopyEngine", "VideoDecoder", "VideoEncoder", "Other" };
	return static_cast<size_t>(client) < std::size(names) ? names[client] : "?";
}
static const char *get_residency_name(GFSDK_Aftermath_ResourceResidency residency)
{
	static constexpr const char *names[] = { "unknown", "resident", "evicted", "memory freed", "memory unbound" };
	return static_cast<size_t>(residency) < std::size(names) ? names[residency] : "?";
}
static const char *get_shader_type_name(GFSDK_Aftermath_ShaderType type)
{
	static constexpr const char *names[] = { "Unknown", "Vertex", "Hull", "Domain", "Geometry", "Pixel", "Compute", "RayGeneration", "Miss", "Intersection", "AnyHit", "ClosestHit", "Callable", "RayTracingInternal", "Mesh", "Amplification" };
	return static_cast<size_t>(type) < std::size(names) ? names[type] : "?";
}
static const char *get_context_status_name(GFSDK_Aftermath_Context_Status status)
{
	static constexpr const char *names[] = { "NotStarted", "Executing", "Finished", "Invalid" };
	return static_cast<size_t>(status) < std::size(names) ? names[status] : "?";
}

// Every section is its own message, sent as soon as it is decoded, so that as much as possible arrives when the process exits meanwhile
static void report_device(const GFSDK_Aftermath_GpuCrashDump_Decoder decoder)
{
	D3D12CrashReport out("Aftermath device:");

	if (GFSDK_Aftermath_GpuCrashDump_DeviceInfo info = {};
		s_aftermath.GpuCrashDump_GetDeviceInfo(decoder, &info) == GFSDK_Aftermath_Result_Success)
		out.line("Device status %s (adapter reset %d, engine reset %d)", get_device_status_name(info.status), info.adapterReset, info.engineReset);

	if (GFSDK_Aftermath_GpuCrashDump_SystemInfo info = {};
		s_aftermath.GpuCrashDump_GetSystemInfo(decoder, &info) == GFSDK_Aftermath_Result_Success)
		out.line("Driver %u.%02u, %s", info.displayDriver.major, info.displayDriver.minor, info.osVersion);
}

static void report_page_fault(const GFSDK_Aftermath_GpuCrashDump_Decoder decoder)
{
	D3D12CrashReport out("Aftermath page fault:");

	if (GFSDK_Aftermath_GpuCrashDump_PageFaultInfo fault = {};
		s_aftermath.GpuCrashDump_GetPageFaultInfo(decoder, &fault) == GFSDK_Aftermath_Result_Success)
	{
		out.line("Page fault at GPU virtual address 0x%llx: %s on %s by %s (%s)", static_cast<unsigned long long>(fault.faultingGpuVA),
			get_fault_type_name(fault.faultType), get_access_type_name(fault.accessType), get_client_name(fault.client), get_engine_name(fault.engine));

		std::vector<GFSDK_Aftermath_GpuCrashDump_ResourceInfo> resources(fault.resourceInfoCount);
		if (!resources.empty() &&
			s_aftermath.GpuCrashDump_GetPageFaultResourceInfo(decoder, fault.resourceInfoCount, resources.data()) == GFSDK_Aftermath_Result_Success)
		{
			for (uint32_t i = 0; i < std::min(fault.resourceInfoCount, aftermath_max_resources); ++i)
			{
				const GFSDK_Aftermath_GpuCrashDump_ResourceInfo &resource = resources[i];
				out.line("  resource '%.*s' at 0x%llx, %llu bytes, %ux%ux%u, %u mips, DXGI format %u, %s%s%s",
					GFSDK_Aftermath_MAX_STRING_LENGTH, resource.debugName,
					static_cast<unsigned long long>(resource.gpuVa), static_cast<unsigned long long>(resource.size),
					resource.width, resource.height, resource.depth, resource.mipLevels, resource.format,
					get_residency_name(resource.residency), resource.bPlacedResource ? ", placed" : "", resource.bWasDestroyed ? ", DESTROYED" : "");
			}
			if (fault.resourceInfoCount > aftermath_max_resources)
				out.line("  %u more resources omitted", fault.resourceInfoCount - aftermath_max_resources);
		}
	}
	else
	{
		out.line("No page fault");
	}
}

static void report_shaders(const GFSDK_Aftermath_GpuCrashDump_Decoder decoder)
{
	D3D12CrashReport out("Aftermath shaders:");

	if (uint32_t count = 0;
		s_aftermath.GpuCrashDump_GetActiveShadersInfoCount(decoder, &count) == GFSDK_Aftermath_Result_Success && count != 0)
	{
		std::vector<GFSDK_Aftermath_GpuCrashDump_ShaderInfo> shaders(count);
		if (s_aftermath.GpuCrashDump_GetActiveShadersInfo(decoder, count, shaders.data()) == GFSDK_Aftermath_Result_Success)
		{
			for (uint32_t i = 0; i < std::min(count, aftermath_max_shaders); ++i)
			{
				// The hash in the shader information is not the hash of the shader binary, which driver internal shaders do not have
				GFSDK_Aftermath_ShaderBinaryHash binary = {};
				const bool has_binary_hash = s_get_shader_hash != nullptr && s_get_shader_hash(decoder, &shaders[i], &binary) == GFSDK_Aftermath_Result_Success;
				out.line("Active %s shader, %s 0x%016llx%s", get_shader_type_name(shaders[i].shaderType), has_binary_hash ? "hash" : "internal hash",
					static_cast<unsigned long long>(has_binary_hash ? binary.hash : shaders[i].shaderHash), shaders[i].isInternal ? " (driver internal)" : "");
			}
			if (count > aftermath_max_shaders)
				out.line("%u more active shaders omitted", count - aftermath_max_shaders);
		}
	}
	else
	{
		out.line("No active shaders");
	}
}

static void report_markers(const GFSDK_Aftermath_GpuCrashDump_Decoder decoder)
{
	// Only present when the application sets markers itself
	if (uint32_t count = 0;
		s_aftermath.GpuCrashDump_GetEventMarkersInfoCount(decoder, &count) == GFSDK_Aftermath_Result_Success && count != 0)
	{
		D3D12CrashReport out("Aftermath markers:");
		std::vector<GFSDK_Aftermath_GpuCrashDump_EventMarkerInfo> markers(count);
		if (s_aftermath.GpuCrashDump_GetEventMarkersInfo(decoder, count, markers.data()) == GFSDK_Aftermath_Result_Success)
		{
			for (uint32_t i = 0; i < std::min(count, aftermath_max_markers); ++i)
			{
				const GFSDK_Aftermath_GpuCrashDump_EventMarkerInfo &marker = markers[i];
				// Marker data is opaque, show it when it looks like text
				const char *const data = static_cast<const char *>(marker.markerData);
				uint32_t length = 0;
				while (data != nullptr && length < std::min(marker.markerDataSize, aftermath_max_marker_text) && data[length] >= ' ' && data[length] <= '~')
					length++;
				out.line("Marker in context %llu (%s): '%.*s' (%u bytes)", static_cast<unsigned long long>(marker.contextId),
					get_context_status_name(marker.contextStatus), static_cast<int>(length), data != nullptr ? data : "", marker.markerDataSize);
			}
			if (count > aftermath_max_markers)
				out.line("%u more markers omitted", count - aftermath_max_markers);
		}
	}
}

// Writes the dump to a new file, which can be opened with Nsight Graphics, and returns zero or the error code
static DWORD save_crash_dump(const void *dump, const uint32_t size, std::filesystem::path &path)
{
	SYSTEMTIME time;
	GetLocalTime(&time);

	static std::atomic<unsigned int> s_sequence = 0;
	HANDLE file;
	do
	{
		WCHAR name[64];
		swprintf_s(name, L"ReShade-aftermath-%04u%02u%02u-%02u%02u%02u-%u.nv-gpudmp",
			time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, s_sequence++);
		path = g_reshade_base_path / name;
		// Another process may have written a dump in the same second
		file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	} while (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS);

	if (file == INVALID_HANDLE_VALUE)
		return GetLastError();

	DWORD written = 0;
	DWORD error = ERROR_SUCCESS;
	if (!WriteFile(file, dump, size, &written, nullptr))
		error = GetLastError();
	else if (written != size)
		error = ERROR_WRITE_FAULT;

	CloseHandle(file);
	return error;
}

// Called on a driver thread
static void GFSDK_AFTERMATH_CALL on_gpu_crash_dump(const void *dump, const uint32_t size, void *)
{
	// Save before decoding, so that the dump survives a failure there
	std::filesystem::path path;
	const DWORD error = save_crash_dump(dump, size, path);

	if (!TracyIsStarted)
		return;

	// The location goes out before decoding, which the process may not survive
	if (error == ERROR_SUCCESS)
		D3D12CrashReport("").line("Aftermath: saved to %s", path.u8string().c_str());
	else
		D3D12CrashReport("").line("Aftermath: could not save to %s, error %lu", path.u8string().c_str(), error);

	GFSDK_Aftermath_GpuCrashDump_Decoder decoder = {};
	if (const GFSDK_Aftermath_Result result = s_aftermath.GpuCrashDump_CreateDecoder(GFSDK_Aftermath_Version_API, dump, size, &decoder);
		result != GFSDK_Aftermath_Result_Success)
	{
		D3D12CrashReport("").line("Aftermath: failed to decode %u bytes with error 0x%08X", size, static_cast<unsigned int>(result));
		return;
	}

	report_device(decoder);
	report_page_fault(decoder);
	report_shaders(decoder);
	report_markers(decoder);
	s_aftermath.GpuCrashDump_DestroyDecoder(decoder);
}

// The library of the newest SDK installed with any Nsight Graphics version, or an empty path
static std::filesystem::path find_installed_aftermath_library()
{
	// 'ProgramFiles' points elsewhere in 32-bit processes
	WCHAR program_files[MAX_PATH];
	if (const DWORD length = GetEnvironmentVariableW(L"ProgramW6432", program_files, MAX_PATH);
		length == 0 || length >= MAX_PATH)
		return {};

	const auto for_each_directory = [](const std::filesystem::path &pattern, const auto &callback) {
		WIN32_FIND_DATAW data;
		const HANDLE find = FindFirstFileW(pattern.c_str(), &data);
		if (find == INVALID_HANDLE_VALUE)
			return;
		do
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && data.cFileName[0] != L'.')
				callback(pattern.parent_path() / data.cFileName, data.cFileName);
		while (FindNextFileW(find, &data));
		FindClose(find);
	};

	std::filesystem::path newest_path;
	std::array<unsigned int, 4> newest_version = {};

	for_each_directory(std::filesystem::path(program_files) / L"NVIDIA Corporation" / L"Nsight Graphics *", [&](const std::filesystem::path &nsight, const wchar_t *) {
		for_each_directory(nsight / L"SDKs" / L"NsightAftermathSDK" / L"*", [&](const std::filesystem::path &sdk, const wchar_t *name) {
			// The SDK directories are named after their version
			std::array<unsigned int, 4> version = {};
			if (swscanf_s(name, L"%u.%u.%u.%u", &version[0], &version[1], &version[2], &version[3]) < 1 || version <= newest_version)
				return;

			std::filesystem::path path = sdk / L"lib" / aftermath_library_architecture / aftermath_library_name;
			if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
				return;

			newest_path = std::move(path);
			newest_version = version;
		});
	});

	return newest_path;
}

static HMODULE load_aftermath_module()
{
	// A library next to ReShade takes precedence
	if (const HMODULE module = LoadLibraryW((g_reshade_dll_path.parent_path() / aftermath_library_name).c_str()))
		return module;

	WCHAR sdk_path[MAX_PATH];
	if (const DWORD length = GetEnvironmentVariableW(L"AFTERMATH_SDK_DIR", sdk_path, MAX_PATH);
		length != 0 && length < MAX_PATH)
		if (const HMODULE module = LoadLibraryW((std::filesystem::path(sdk_path) / L"lib" / aftermath_library_architecture / aftermath_library_name).c_str()))
			return module;

	const std::filesystem::path installed_path = find_installed_aftermath_library();
	return installed_path.empty() ? nullptr : LoadLibraryW(installed_path.c_str());
}

static bool load_aftermath_library()
{
	const HMODULE module = load_aftermath_module();
	if (module == nullptr)
		return false;

#define AFTERMATH_LOAD(name) \
	s_aftermath.name = reinterpret_cast<PFN_GFSDK_Aftermath_##name>(GetProcAddress(module, "GFSDK_Aftermath_" #name)); \
	if (s_aftermath.name == nullptr) \
		return false;
	AFTERMATH_FUNCTIONS(AFTERMATH_LOAD)
#undef AFTERMATH_LOAD
	s_get_shader_hash = reinterpret_cast<PFN_GFSDK_Aftermath_GetShaderHashForShaderInfo>(GetProcAddress(module, "GFSDK_Aftermath_GetShaderHashForShaderInfo"));

	return true;
}

void enable_d3d12_aftermath()
{
	static std::once_flag once;
	std::call_once(once, []() {
		// The driver calls back into this module, so it must not be unloaded anymore
		HMODULE pinned = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&enable_d3d12_aftermath), &pinned) ||
			!load_aftermath_library())
			return;

		const GFSDK_Aftermath_Result result = s_aftermath.EnableGpuCrashDumps(GFSDK_Aftermath_Version_API,
			GFSDK_Aftermath_GpuCrashDumpWatchedApiFlags_DX, GFSDK_Aftermath_GpuCrashDumpFeatureFlags_Default,
			&on_gpu_crash_dump, nullptr, nullptr, nullptr, nullptr);
		s_aftermath_enable_result = result;
		s_aftermath_enabled = result == GFSDK_Aftermath_Result_Success;
	});
}

void initialize_d3d12_aftermath(ID3D12Device *device)
{
	static std::once_flag once;
	std::call_once(once, []() {
		if (s_aftermath_enabled)
			TracyMessageL("Aftermath GPU crash dumps enabled");
		else if (s_aftermath_enable_result != 0)
			D3D12CrashReport("Aftermath").line("could not enable GPU crash dumps, error 0x%08X", s_aftermath_enable_result.load());
		else
			TracyMessageL("Aftermath library not found, no GPU crash dumps");
	});

	if (!s_aftermath_enabled)
		return;

	// Resource tracking adds the resources at a faulting address. Markers and call stacks need instrumented command lists and are expensive,
	// shader error reporting can turn undefined behavior which currently is harmless into a crash.
	const GFSDK_Aftermath_Result result = s_aftermath.DX12_Initialize(GFSDK_Aftermath_Version_API, GFSDK_Aftermath_FeatureFlags_EnableResourceTracking, device);
	if (result == GFSDK_Aftermath_Result_Success)
	{
		const bool initialized = true;
		device->SetPrivateData(aftermath_device_guid, sizeof(initialized), &initialized);
	}
	else
	{
		// Expected for devices of other vendors
		D3D12CrashReport("Aftermath").line("not initialized for device %p, error 0x%08X", device, static_cast<unsigned int>(result));
	}
}

void wait_for_d3d12_aftermath_crash_dump(ID3D12Device *device)
{
	bool initialized = false;
	UINT size = sizeof(initialized);
	if (FAILED(device->GetPrivateData(aftermath_device_guid, &size, &initialized)) || !initialized)
		return;

	// The driver may take a moment to detect the crash, so also wait while the dump was not started yet
	GFSDK_Aftermath_CrashDump_Status status = GFSDK_Aftermath_CrashDump_Status_NotStarted;
	for (const ULONGLONG start = GetTickCount64(); GetTickCount64() - start < 3000; Sleep(50))
		if (s_aftermath.GetCrashDumpStatus(&status) != GFSDK_Aftermath_Result_Success ||
			status == GFSDK_Aftermath_CrashDump_Status_Finished ||
			status == GFSDK_Aftermath_CrashDump_Status_CollectingDataFailed)
			break;

	if (status != GFSDK_Aftermath_CrashDump_Status_Finished)
		D3D12CrashReport("Aftermath").line("no crash dump was completed (status %u)", static_cast<unsigned int>(status));
}

#endif
