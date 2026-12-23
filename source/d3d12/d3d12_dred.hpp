/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#pragma once

// Device Removed Extended Data (DRED) reports for the profiler, only compiled into "Release Tracy"
#ifdef TRACY_ENABLE

#include "com_ptr.hpp"
#include <d3d12.h>
#include <atomic>

// Has to be called before a device is created for it to record breadcrumbs and allocations
void enable_d3d12_dred();

// Sends the DRED data of a device to the profiler when it is removed
class D3D12DredMonitor
{
public:
	explicit D3D12DredMonitor(ID3D12Device *device);
	// Waits for a report that is in progress, so has to run before the device is released
	~D3D12DredMonitor();

	D3D12DredMonitor(const D3D12DredMonitor &) = delete;
	D3D12DredMonitor &operator=(const D3D12DredMonitor &) = delete;

private:
	static void CALLBACK on_fence_signaled(PVOID context, BOOLEAN timed_out);
	void report();

	ID3D12Device *const _device;
	com_ptr<ID3D12Fence> _fence;
	HANDLE _event = nullptr;
	HANDLE _wait = nullptr;
	std::atomic<bool> _reported = false;
};

#endif
