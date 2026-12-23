/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

// Nothing in here may write to the log, the report only goes to the profiler
#include "d3d12_dred.hpp"
#include "d3d12_aftermath.hpp"
#include "d3d12_crash_report.hpp"

#ifdef TRACY_ENABLE

#include "dll_log.hpp" // Only for the 'hr_to_string' helper function
#include <algorithm> // std::min
#include <iterator> // std::back_inserter, std::size
#include <mutex>
#include <string>
#include <type_traits>
#include <utf8/unchecked.h>

// Indexed by 'D3D12_AUTO_BREADCRUMB_OP'
static constexpr const char *dred_op_names[] = {
		"SETMARKER",
		"BEGINEVENT",
		"ENDEVENT",
		"DRAWINSTANCED",
		"DRAWINDEXEDINSTANCED",
		"EXECUTEINDIRECT",
		"DISPATCH",
		"COPYBUFFERREGION",
		"COPYTEXTUREREGION",
		"COPYRESOURCE",
		"COPYTILES",
		"RESOLVESUBRESOURCE",
		"CLEARRENDERTARGETVIEW",
		"CLEARUNORDEREDACCESSVIEW",
		"CLEARDEPTHSTENCILVIEW",
		"RESOURCEBARRIER",
		"EXECUTEBUNDLE",
		"PRESENT",
		"RESOLVEQUERYDATA",
		"BEGINSUBMISSION",
		"ENDSUBMISSION",
		"DECODEFRAME",
		"PROCESSFRAMES",
		"ATOMICCOPYBUFFERUINT",
		"ATOMICCOPYBUFFERUINT64",
		"RESOLVESUBRESOURCEREGION",
		"WRITEBUFFERIMMEDIATE",
		"DECODEFRAME1",
		"SETPROTECTEDRESOURCESESSION",
		"DECODEFRAME2",
		"PROCESSFRAMES1",
		"BUILDRAYTRACINGACCELERATIONSTRUCTURE",
		"EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO",
		"COPYRAYTRACINGACCELERATIONSTRUCTURE",
		"DISPATCHRAYS",
		"INITIALIZEMETACOMMAND",
		"EXECUTEMETACOMMAND",
		"ESTIMATEMOTION",
		"RESOLVEMOTIONVECTORHEAP",
		"SETPIPELINESTATE1",
		"INITIALIZEEXTENSIONCOMMAND",
		"EXECUTEEXTENSIONCOMMAND",
		"DISPATCHMESH",
		"ENCODEFRAME",
		"RESOLVEENCODEROUTPUTMETADATA",
		"BARRIER",
		"BEGIN_COMMAND_LIST",
		"DISPATCHGRAPH",
		"SETPROGRAM",
		nullptr,
		nullptr,
		nullptr,
		"PROCESSFRAMES2",
};
// Indexed by 'D3D12_DRED_ALLOCATION_TYPE' minus 'D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE'
static constexpr const char *dred_allocation_names[] = {
		"COMMAND_QUEUE",
		"COMMAND_ALLOCATOR",
		"PIPELINE_STATE",
		"COMMAND_LIST",
		"FENCE",
		"DESCRIPTOR_HEAP",
		"HEAP",
		nullptr,
		"QUERY_HEAP",
		"COMMAND_SIGNATURE",
		"PIPELINE_LIBRARY",
		"VIDEO_DECODER",
		nullptr,
		"VIDEO_PROCESSOR",
		nullptr,
		"RESOURCE",
		"PASS",
		"CRYPTOSESSION",
		"CRYPTOSESSIONPOLICY",
		"PROTECTEDRESOURCESESSION",
		"VIDEO_DECODER_HEAP",
		"COMMAND_POOL",
		"COMMAND_RECORDER",
		"STATE_OBJECT",
		"METACOMMAND",
		"SCHEDULINGGROUP",
		"VIDEO_MOTION_ESTIMATOR",
		"VIDEO_MOTION_VECTOR_HEAP",
		"VIDEO_EXTENSION_COMMAND",
		"VIDEO_ENCODER",
		"VIDEO_ENCODER_HEAP",
};

// Bounds on the size of a report
static constexpr uint32_t dred_max_nodes = 32;
static constexpr uint32_t dred_max_allocations = 16;
static constexpr uint32_t dred_ops_around_fault = 5;

static std::string to_utf8(const wchar_t *wide, const char *ansi)
{
	std::string result;
	if (wide != nullptr)
		utf8::unchecked::utf16to8(wide, wide + std::wcslen(wide), std::back_inserter(result));
	else if (ansi != nullptr)
		result = ansi;
	return result;
}

template <typename T>
static void report_breadcrumbs(D3D12CrashReport &out, const T *head)
{
	constexpr bool has_contexts = std::is_same_v<T, D3D12_AUTO_BREADCRUMB_NODE1>;

	uint32_t reported = 0, omitted = 0;
	// Lists the GPU was in the middle of come first, those it had not started yet are less likely to matter
	for (const bool started : { true, false })
	{
		for (const T *node = head; node != nullptr; node = node->pNext)
		{
			const uint32_t count = node->BreadcrumbCount;
			const uint32_t completed = node->pLastBreadcrumbValue != nullptr ? *node->pLastBreadcrumbValue : 0;
			if (completed >= count || (completed != 0) != started || node->pCommandHistory == nullptr)
				continue;
			if (reported == dred_max_nodes)
			{
				omitted++;
				continue;
			}
			reported++;

			out.line("Unfinished command list %p '%s' on queue %p '%s': completed %u of %u operations",
				node->pCommandList, to_utf8(node->pCommandListDebugNameW, node->pCommandListDebugNameA).c_str(),
				node->pCommandQueue, to_utf8(node->pCommandQueueDebugNameW, node->pCommandQueueDebugNameA).c_str(), completed, count);

			const uint32_t first = completed - std::min(completed, dred_ops_around_fault);
			const uint32_t last = completed + std::min(count - completed, dred_ops_around_fault + 1);
			for (uint32_t i = first; i < last; ++i)
			{
				// The history is a ring buffer of the last 65536 operations
				const uint32_t op = static_cast<uint32_t>(node->pCommandHistory[i % 65536]);
				out.line("  %s [%u] %s", i == completed ? "->" : "  ", i,
					op < std::size(dred_op_names) && dred_op_names[op] != nullptr ? dred_op_names[op] : "unknown operation");
			}

			if constexpr (has_contexts)
			{
				// Includes the closest marker before the printed operations, which names the pass they are in
				const D3D12_DRED_BREADCRUMB_CONTEXT *const contexts = node->pBreadcrumbContexts;
				const uint32_t num_contexts = contexts != nullptr ? node->BreadcrumbContextsCount : 0;
				uint32_t index = 0;
				while (index + 1 < num_contexts && contexts[index + 1].BreadcrumbIndex < first)
					index++;
				for (; index < num_contexts && contexts[index].BreadcrumbIndex < last; ++index)
					out.line("  marker at [%u]: %s", contexts[index].BreadcrumbIndex, to_utf8(contexts[index].pContextString, nullptr).c_str());
			}
		}
	}

	if (reported == 0)
		out.line("No unfinished command lists recorded");
	else if (omitted != 0)
		out.line("%u more unfinished command lists omitted", omitted);
}

template <typename T>
static void report_allocations(D3D12CrashReport &out, const char *label, const T *node)
{
	uint32_t count = 0;
	for (; node != nullptr && count < dred_max_allocations; node = node->pNext, ++count)
	{
		const int type = node->AllocationType - D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE;
		out.line("  %s: %s '%s'", label,
			type >= 0 && type < static_cast<int>(std::size(dred_allocation_names)) && dred_allocation_names[type] != nullptr ? dred_allocation_names[type] : "unknown type",
			to_utf8(node->ObjectNameW, node->ObjectNameA).c_str());
	}
	if (node != nullptr)
		out.line("  more %s allocations omitted", label);
}

template <typename T>
static void report_page_fault(D3D12CrashReport &out, const T &fault)
{
	if (fault.PageFaultVA == 0)
	{
		out.line("No page fault reported");
		return;
	}

	out.line("Page fault at GPU virtual address 0x%llx", static_cast<unsigned long long>(fault.PageFaultVA));
	report_allocations(out, "existing", fault.pHeadExistingAllocationNode);
	report_allocations(out, "recently freed", fault.pHeadRecentFreedAllocationNode);
}

void enable_d3d12_dred()
{
	static std::once_flag once;
	std::call_once(once, []() {
		const auto enable = [](auto &settings) {
			settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		};

		if (com_ptr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
			SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings))))
		{
			enable(settings);
			settings->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		}
		else if (com_ptr<ID3D12DeviceRemovedExtendedDataSettings> settings_1_1;
			SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings_1_1))))
		{
			enable(settings_1_1);
		}
	});
}

D3D12DredMonitor::D3D12DredMonitor(ID3D12Device *device) : _device(device)
{
	// All fences of a removed device are signaled with 'UINT64_MAX', so this detects removal without waiting for a present
	_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (_event == nullptr ||
		FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence))) ||
		FAILED(_fence->SetEventOnCompletion(UINT64_MAX, _event)) ||
		!RegisterWaitForSingleObject(&_wait, _event, &on_fence_signaled, this, INFINITE, WT_EXECUTEONLYONCE))
		_wait = nullptr;
}
D3D12DredMonitor::~D3D12DredMonitor()
{
	if (_wait != nullptr)
		UnregisterWaitEx(_wait, INVALID_HANDLE_VALUE); // Blocks until a running callback returned
	// The application may release the device before the callback got to run
	report();

	_fence.reset();
	if (_event != nullptr)
		CloseHandle(_event);
}

void CALLBACK D3D12DredMonitor::on_fence_signaled(PVOID context, BOOLEAN)
{
	static_cast<D3D12DredMonitor *>(context)->report();
}

void D3D12DredMonitor::report()
{
	if (!TracyIsStarted)
		return;

	const HRESULT reason = _device->GetDeviceRemovedReason();
	if (SUCCEEDED(reason) || _reported.exchange(true))
		return;

	// Send this before waiting below
	{
		D3D12CrashReport out("DRED:");
		out.line("device %p removed with %s (0x%08lX)", _device, reshade::log::hr_to_string(reason).c_str(), static_cast<unsigned long>(reason));

		if (com_ptr<ID3D12DeviceRemovedExtendedData1> dred;
			SUCCEEDED(_device->QueryInterface(&dred)))
		{
			if (D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs = {};
				SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs)))
				report_breadcrumbs(out, breadcrumbs.pHeadAutoBreadcrumbNode);
			else
				out.line("Breadcrumbs unavailable");

			if (D3D12_DRED_PAGE_FAULT_OUTPUT1 fault = {};
				SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)))
				report_page_fault(out, fault);
			else
				out.line("Page fault data unavailable");
		}
		else if (com_ptr<ID3D12DeviceRemovedExtendedData> dred_1_1;
			SUCCEEDED(_device->QueryInterface(&dred_1_1)))
		{
			if (D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
				SUCCEEDED(dred_1_1->GetAutoBreadcrumbsOutput(&breadcrumbs)))
				report_breadcrumbs(out, breadcrumbs.pHeadAutoBreadcrumbNode);
			else
				out.line("Breadcrumbs unavailable");

			if (D3D12_DRED_PAGE_FAULT_OUTPUT fault = {};
				SUCCEEDED(dred_1_1->GetPageFaultAllocationOutput(&fault)))
				report_page_fault(out, fault);
			else
				out.line("Page fault data unavailable");
		}
		else
		{
			out.line("DRED interfaces unavailable");
		}
	}

#ifdef RESHADE_TRACY_AFTERMATH
	// Keep the device alive until the crash dump callback sent its report
	wait_for_d3d12_aftermath_crash_dump(_device);
#endif
}

#endif
