# D3D12 asynchronous pipeline plan

This document describes the current architecture, compatibility contract, and
remaining validation goals for asynchronous D3D12 pipeline creation. Detailed
scheduler control flow is documented in [flow.md](flow.md).

## Goal

Reduce application-thread pipeline creation stalls by immediately returning a
unique `ID3D12PipelineState` proxy, compiling the requested native PSO in the
background, and promoting command lists from a temporary native fallback to the
real pipeline as soon as compilation finishes.

This remains an experimental compatibility layer. Returning success before
native creation completes cannot exactly preserve D3D12's synchronous failure
contract, so failures are recorded as explicit terminal proxy states.

## Current scope

- Classic graphics and compute descriptors.
- Graphics, compute, and mesh/amplification pipeline-state streams, including
  deep copies of caller-owned stream state.
- Unique COM identity and proxy-owned metadata for every application request.
- Deferred pipeline-library stores and residency-intent replay against the real
  pipeline.
- Synchronous fallback for cached input PSOs, unsupported interfaces, MSAA, and
  descriptors that cannot safely be copied or represented.
- Ray-tracing state objects remain out of scope.

## Creation and promotion architecture

1. Intercept classic or stream pipeline creation.
2. Validate async eligibility and deep-copy all pointer-bearing descriptor data.
3. Create or retrieve an appropriate native fallback PSO.
4. Return a unique proxy whose current native pointer initially targets that fallback.
5. Publish a shared compile job to the parallel job registry and lock-free normal
   queue, with one lightweight-semaphore token per physical queue entry.
6. Compile workers check the urgent queue before the normal queue and use atomic
   job-state transitions as the sole authority to claim work.
7. A first pending bind promotes `queued → promoting → priority_queued` and
   publishes the same job to the urgent queue. The original normal entry becomes
   harmless stale work; no backlog scan or arbitrary queue removal occurs.
8. Publish the real native PSO atomically after successful creation, add-on
   initialization, metadata replay, deferred store replay, and residency replay.
9. Resolve proxies at command-list creation, `Reset`, `ClearState`, and
  `SetPipelineState`. A command list that recorded a fallback keeps it until the
  application binds the pipeline again; draw and dispatch do not rebind it.

The scheduler uses separate normal and urgent
`moodycamel::ConcurrentQueue<CompileJobPtr>` instances, per-worker consumer
tokens, a 64-submap parallel node map for job lookup, and atomic states
`queued`, `promoting`, `priority_queued`, `claimed`, and `finished`. A shared
lifecycle mutex gates enqueue and promotion against exclusive shutdown; it is not
a queue lock.

## Ownership and shutdown contract

- The map, physical queue entries, workers, and stale entries share stable jobs
  through `shared_ptr` ownership.
- The scheduler holds one COM reference on each proxy until completion or
  cancellation. `TryAddRef` cannot resurrect a proxy whose count reached zero.
- Every successful physical publication has one work-semaphore token, including
  stale normal entries left by promotion.
- Identity-checked map erasure prevents one completion from removing a different job.
- Shutdown closes lifecycle admission, wakes and joins workers, drains physical
  queues, cancels all remaining logical jobs, and only then unregisters debug
  callbacks or destroys scheduler state.

## Fallback modes and native command safety

Two fallback strategies exist:

- **Sentinel fallback:** shared classic-graphics, mesh-graphics, and compute
  placeholders use dummy state. This minimizes fallback creation but is not
  structurally compatible with arbitrary application state.
- **Keyed fallback:** selected compatibility fields and the application root
  signature are retained. This creates more PSOs and is still not complete
  emulation of the requested pipeline.

`FallbackMode=0` is the safe default. The policies are:

- `0`: skip all draws, dispatches, mesh dispatches, and indirect execution;
- `1`: allow all fallback commands;
- `2`: skip non-dispatch commands, while allowing dispatch and mesh dispatch;
- `3`: skip dispatch and mesh dispatch, while allowing draws and indirect execution.

Skipped commands still emit add-on events. `ExecuteIndirect` is classified as
non-dispatch because command-signature contents are not tracked here. Allowing
fallback commands is intended for keyed pipeline classes that have been proven
compatible; a mesh pipeline cannot execute through a classic VS/PS substitute.

When safe mode is enabled, compute pipelines are asynchronous only when their
compute shader bytecode exceeds the configured `ComputeShaderBytecodeThreshold`.
Smaller classic and stream compute pipelines compile synchronously to avoid
queueing inexpensive shaders. Disabling safe mode disables this threshold while
leaving all other async eligibility checks intact.

Each manager maintains a device-local registry keyed by shader stage, bytecode
size, and shader identity. Normal DXBC/DXIL containers use the nonzero 128-bit
digest from their validated fixed header, so identity extraction does not scale
with shader size. Missing, malformed, or zero-digest containers fall back to a
full-byte hash. Successful native synchronous creation calls and successful
native compile-worker calls publish their shader identities only after the driver
call returns. An otherwise asynchronous PSO whose every shader identity is
already present is created synchronously. The identity check precedes safe-mode
heuristics; unknown and in-flight shaders continue through normal eligibility
checks. This mechanism does not relax any structural compatibility gate, and
add-on-replaced creation does not publish identities when no exact native driver
call can be identified.

## Add-on compatibility contract

- Every fallback PSO receives a complete create/init/destroy add-on lifecycle.
- Fallback bind events are hidden from add-ons. A later application bind publishes
  the real native pipeline handle after compilation completes.
- Add-ons currently observe but cannot modify fallback descriptors.
- Real pipeline `create_pipeline` and `init_pipeline` callbacks run on compile
  workers and may therefore be delayed and concurrent.
- Suppressing a native command does not suppress its draw/dispatch add-on event;
  callback return values are ignored when execution is already skipped.

Fallback lifecycle events remain available for add-ons that track pipeline objects,
but fallback handles are never exposed as command-list bindings.

## Cached pipelines and pipeline libraries

- With `[ASYNC] WaitForCachedBlob=1` (default), `GetCachedBlob` waits for the real
  PSO and returns its driver-generated blob. If the real PSO is not yet published, it
  first promotes the job to the urgent queue (before taking `_real_mutex`) so the wait is short.
- Terminal creation failure or shutdown cancellation wakes waiters with the
  recorded failure.
- With `WaitForCachedBlob=0`, legacy experimental behavior may forward to the
  current fallback and expose fallback cached data.
- `StorePipeline` is deferred until the real PSO exists. Pipeline-library names
  are immutable bindings: an occupied name cannot be overwritten with an
  incompatible descriptor, so replay failure is reported rather than retried as
  replacement.

## Compile workers

The worker pool defaults to `[ASYNC] CompileWorkerPercent=0` (automatic 50% of available hardware threads, configurable 1-100%, running at `THREAD_PRIORITY_BELOW_NORMAL`), rounded by the
worker-count helper. Every worker that claims a job may immediately invoke native
pipeline creation. There is no frame-time controller, Present integration,
compile-slot limiter, or runtime concurrency adjustment.

## Diagnostics policy

Detailed counters and hot-path timing are enabled only by `[ASYNC] Debug=1`.
Periodic tables and repetitive event summaries use a 512-event cadence without
an initial burst. Deferred `StorePipeline` failures follow the same policy, while
rare native creation failures remain visible.

With `[ASYNC] Debug=1`, each DXBC/DXIL container-digest lookup logs its measured
duration in nanoseconds, and full-byte identity fallback is logged when the fixed
header digest is unavailable. Completed-shader identity hits do not emit log
lines. Pipeline creation timing is currently disabled, and the null timing path
invokes the native callback directly without reading the clock. Shader identity
reuse does not change queue ordering or worker count.

Queue diagnostics time only direct concurrent-queue enqueue/dequeue calls and
warn at 10 ms. Queue age is expected backlog and is not treated as queue
contention. Debug-off queue operations avoid diagnostic clock reads.

## Validation gates

1. Build or syntax-check all touched D3D12, DXGI, dependency, and project-file configurations.
2. Run with the D3D12 debug layer and treat root-signature, pipeline-type, or
   descriptor-lifetime errors as failures.
3. Exercise classic graphics/compute, graphics/compute streams, mesh streams,
   command-list creation/reset/clear, bundles, indirect commands, and mesh dispatch.
4. Verify urgent promotion never duplicates native creation or add-on lifecycle
   events, including promotion/dequeue/shutdown races and stale entries.
5. Verify fallback handles always receive lifecycle events before bind events,
   and promotion publishes the real handle afterward.
6. Verify skip mode emits add-on command events while recording no native work.
7. Force native creation failures and shutdown cancellation; verify terminal
   state, waiter wakeup, descriptor cleanup, and scheduler-reference release.
8. Confirm cached fallback data cannot enter normal application caches or
   pipeline libraries with the default configuration.
9. Measure frame-time behavior during large startup bursts with the fixed worker
  count; do not infer contention from backlog age alone.
10. Test add-ons with lifecycle, bind, command, and creation-mutating callbacks,
    including add-ons that retain pipeline metadata.

## Current priorities

1. Validate the fallback lifecycle and bind-handle contract across all classic,
   stream, mesh, keyed, and sentinel creation paths.
2. Stress native-skip/add-on-event behavior for draw, indexed draw, dispatch,
   indirect, and mesh dispatch.
3. Stress promotion and shutdown races under very large startup backlogs.
4. Measure the fixed 75% worker pool across multiple games and hardware thread counts.
5. Investigate add-ons that are not safe under concurrent worker-side creation
   callbacks; keep add-on-specific races separate from scheduler correctness.

## Relevant files

- `d3d12_async_pipeline.cpp` / `.hpp` — proxy, descriptor copies, fallbacks,
  scheduler, residency, and diagnostics.
- `d3d12_device.cpp` / `.hpp` — creation interception, stream handling,
  residency, and command-list initialization.
- `d3d12_command_list.cpp` / `.hpp` — proxy resolution, fallback tracking,
  promotion, command suppression, and add-on command events.
- `../../deps/concurrentqueue` — lock-free queues and lightweight semaphores.
- `../../deps/parallel-hashmap` — synchronized sharded registries and caches.
## Fallback kind, sentinel desc, and compute heuristics

- **Fallback kind:** each proxy stores a 1-byte `D3D12AsyncPipelineFallbackKind`
  (`graphics`, `compute`, `mesh`). `resolve_async_pipeline_state*` reports `none`
  for real or non-proxy PSOs, so `ExecuteIndirect` and other consumers can
  classify the fallback bound without extra locks.
- **Canonical sentinel graphics fallback:** with `Sentinel=1` the shared graphics
  fallback uses a fixed minimal desc (no depth, triangle topology, zero render
  targets, unknown RTV/DSV formats, `NodeMask=0`) instead of inheriting from the
  first source desc. Keyed mode (`Sentinel=0`) still copies from the key.
  `FallbackMode=1` should only be used with `Sentinel=0`.
- **DXBC/DXIL compute heuristic:** `inspect_shader_container` does a bounds-checked,
  allocation-free single pass over the chunk directory (`DXIL`/`SHEX`/`SHDR` code
  size, `SFI0` feature flags, `STAT` counters). Compute shaders are compiled
  synchronously when true code size is within the threshold or `STAT` shows a
  trivial shader (<=128 instructions, no dynamic flow); inline ray tracing
  (`SFI0` tier 1.1) always stays async.
- **Debug=1 timing log:** with `Debug=1`, sync and async compute PSO creation emit
  an `[ASYNC]` line (path, sizes, dxil, sfi0, inst, dyn_flow, duration_ms,
  addon_override) to calibrate the threshold. With `Debug=0` no timing struct is
  passed, so no clock is read and nothing is formatted.
