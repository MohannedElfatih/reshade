/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#pragma once

// NVIDIA Nsight Aftermath GPU crash dumps, decoded in-process and sent to the profiler.
// Only compiled into "Release Tracy" when the Aftermath SDK is installed (see 'deps\aftermath.props'), the library is loaded at runtime.
#if defined(TRACY_ENABLE) && defined(RESHADE_TRACY_AFTERMATH)

#include <d3d12.h>

// Has to be called before a device is created for crash dumps to be generated for it
void enable_d3d12_aftermath();
// Enables the per-device features, the profiler has to be running
void initialize_d3d12_aftermath(ID3D12Device *device);
// Waits a few seconds for the report of a crash dump to be sent after a device was removed
void wait_for_d3d12_aftermath_crash_dump(ID3D12Device *device);

#endif
