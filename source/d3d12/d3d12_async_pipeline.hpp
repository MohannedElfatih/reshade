/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#pragma once

#include <d3d12.h>
#include <cstdint>

class D3D12AsyncPipelineManager;
class D3D12AsyncPipelineProxy;
class D3D12Device;

enum class D3D12AsyncPipelineFallbackKind : uint8_t
{
	none = 0,
	graphics = 1,
	compute = 2,
};

// Turns on GPU crash reports for devices created afterwards (only does something in "Release Tracy")
void enable_async_pipeline_crash_reporting();

void destroy_d3d12_async_pipeline_manager(D3D12AsyncPipelineManager *manager);
D3D12AsyncPipelineManager *create_d3d12_async_pipeline_manager(D3D12Device *device_proxy, ID3D12Device *device);

HRESULT create_async_graphics_pipeline_state(D3D12AsyncPipelineManager *manager, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state);
HRESULT create_async_compute_pipeline_state(D3D12AsyncPipelineManager *manager, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **pipeline_state);
HRESULT create_async_pipeline_state_stream(D3D12AsyncPipelineManager *manager, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **pipeline_state);
bool should_skip_async_pipeline_fallback_command(bool dispatch);
D3D12AsyncPipelineProxy *get_async_pipeline_state_proxy(ID3D12PipelineState *pipeline_state);
void release_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy);
// 'wait_for_real' blocks until the real pipeline state is compiled, only returning the fallback if that failed
ID3D12PipelineState *resolve_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy, D3D12AsyncPipelineFallbackKind *fallback_kind, bool wait_for_real = false);
// Compiles the pipeline state on the calling thread if no worker started yet, otherwise waits for it, returning null if that failed
ID3D12PipelineState *wait_for_async_pipeline_state_proxy(D3D12AsyncPipelineProxy *proxy);
// Returns false if 'pipeline_state' is not a proxy, so has to be stored by the caller
bool store_async_pipeline_state(ID3D12PipelineState *pipeline_state, ID3D12PipelineLibrary *library, LPCWSTR name, HRESULT &hr);
ID3D12PipelineState *resolve_async_pipeline_state(ID3D12PipelineState *pipeline_state, D3D12AsyncPipelineFallbackKind *fallback_kind, bool wait_for_real = false);
// Return the object to pass on to the device and remember the request for the pipeline state that is still being compiled
ID3D12Pageable *resolve_async_pageable_for_make_resident(ID3D12Pageable *pageable);
ID3D12Pageable *resolve_async_pageable_for_evict(ID3D12Pageable *pageable);
ID3D12Pageable *resolve_async_pageable_for_residency_priority(ID3D12Pageable *pageable, D3D12_RESIDENCY_PRIORITY priority);
