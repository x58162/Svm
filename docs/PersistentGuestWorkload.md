# Persistent Guest Workload — implementation notes

Branch: `feature/memorylab-npt-integration`

## Source audit

The current implementation is a one-shot Guest smoke-test pipeline in `SvmDriver/Source.cpp`:

- `RunSingleCpuVmrunSmokeTest()` pins the caller to the selected processor, performs preflight, enters VMRUN, validates the resulting VMEXIT, and restores the host SVM MSRs before returning.
- The routine rejects a second run when `context->VmrunExecuted` is already set.
- The current test payload is a finite instruction sequence ending in VMMCALL.
- `DispatchDeviceControl()` invokes the smoke test synchronously while holding `g_VmcbMutex`; there is no independently managed worker object, start/stop protocol, cancellation path, or persistent run state.
- The process-range snapshot and Shadow pages are currently retained for the bounded test lifecycle, not owned by a long-running Guest worker.

Therefore, repeatedly calling the existing IOCTL is not a persistent workload: the one-shot guard, finite payload, synchronous dispatch, and resource lifetime all prevent that design.

## Safe first milestone

Implement a cooperative, explicitly started Guest workload that runs only the project's own bounded Guest payload. It must not silently adopt or redirect an arbitrary Windows thread.

The first milestone is single-vCPU and has these externally visible states:

1. `Stopped`
2. `Starting`
3. `Running`
4. `StopRequested`
5. `Exited`
6. `Failed`

The worker owns its Guest execution resources from successful start until completed stop. Start and stop requests must be serialized; stop must be idempotent; unload must request stop and wait for worker termination before freeing VMCB, HSAVE, NPT, Guest tables, or shadow pages.

## Required implementation work

1. Add a worker context with state, stop event, completion event, status, and ownership flags. Do not reuse `VmrunExecuted` as the worker state.
2. Add explicit start/stop IOCTLs and versioned request/result structures in `include/SvmShared.h`. Validate input/output sizes and caller access.
3. Move the worker's blocking execution out of the device-control dispatch path. Dispatch should validate and queue requests, then return promptly.
4. Define a bounded Guest work quantum and a documented exit protocol. The Guest must return to the host at controlled checkpoints; no unbounded Guest loop and no unbounded kernel wait.
5. Preserve and validate Guest register state across quanta. Do not blindly reset RIP/RSP or VMCB control state on each entry.
6. Handle every VMEXIT class explicitly. Unknown exits fail closed. A stop request is honored at a controlled Guest exit checkpoint.
7. Keep NPT mappings and their backing pages alive until the Guest is stopped and no translation can reference them. Invalidate translations as required before unmapping or freeing backing pages.
8. Add unload ordering and failure recovery so an incomplete stop prevents resource destruction rather than freeing live Guest state.
9. Add a deterministic test workload that increments a Guest-owned counter, reports progress through the explicit exit protocol, and proves that the counter persists across multiple Guest entries. This validates persistence without claiming that a normal Windows thread has been moved into Guest mode.

## Acceptance criteria

- Start transitions `Stopped -> Starting -> Running` exactly once.
- Progress is reported across multiple Guest entries with monotonic counter values and preserved Guest RIP/register state.
- Stop transitions through `StopRequested -> Exited -> Stopped`.
- Repeated stop is harmless; duplicate start returns busy.
- Driver unload cannot free Guest resources before worker completion.
- A failed or unexpected VMEXIT transitions to `Failed` and performs safe, ordered cleanup.
- Existing one-shot VMRUN and NPT tests remain available as regression tests.

## Important distinction

A persistent, cooperative Guest workload proves that the project's Guest execution context survives multiple VM entries. It does not prove that an ordinary Windows scheduler thread has been transparently redirected to that Guest context. Those are different execution models and must not be conflated.
