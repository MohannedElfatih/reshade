# Decisions

## 2026-07-18 — `GetCachedBlob` waits for the real PSO

If a proxy receives `GetCachedBlob` before native creation completes, the job is promoted to the urgent queue and the calling thread sleeps. Successful completion forwards to the real PSO; compilation failure or manager shutdown wakes the caller with the terminal failure. There is no option to return fallback data instead, since that does not represent the requested pipeline.

## Mesh, geometry, tessellation and stream-output pipelines are synchronous

They are rare and have no safe fallback, so there is no mesh sentinel and no option to create them asynchronously.
