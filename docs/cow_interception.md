# Copy-On-Write Interception Design

This document describes the planned kernel-mode page-fault interception path for RAM deduplication.

## Goals

- Detect write attempts against pages that have been promoted into shared dedupe state.
- Preserve page isolation by allocating a private copy of the page on write.
- Update the process page tables and shared-page metadata atomically.
- Maintain the dedupe manager's reference counts and shared-page group state.

## Current implementation status

Shared page groups, the COW-protected page registry, and health diagnostics (shared group / COW-protected counts) are implemented in `driver/deduper.cpp`. Since 2026-12-20 the COW decision logic itself is also implemented and unit-tested: `shared/cow_core.h` is a platform-independent state machine (Private / SharedProtected / CopyPending / Copying / DemotedPrivate) shared by the driver and the user-mode tests (`user/test_cow_core.cpp`, 12 tests). What does **not** exist yet is fault *interception* — a mechanism that delivers real page faults to `CowFaultCallback()`. Details under "Current status" below; canonical limitation list is in the root `README.md`.

## Required kernel hooks

The next implementation step is to register a kernel memory manager callback that can intercept write faults on shared pages. The callback should:

1. Verify the faulting PFN is in the COW-protected page registry.
2. Allocate a private physical page and copy the original page contents.
3. Update the faulting process's page table entry to point to the new private page with write permissions.
4. Decrement the shared page group's reference count if the page is no longer shared.
5. Preserve read-only shared mappings for other processes.
6. Ensure the original page remains read-only for other processes until COW completion.

## Implementation approach

1. Track every promoted shared page in a runtime COW-protected registry keyed by PFN.
2. For each write fault, resolve the faulting virtual address to the underlying PFN and consult the registry.
3. Allocate a new page with `MmAllocatePagesForMdl` or equivalent, copy the original contents, and map the new page into the faulting process with write access.
4. Atomically update the shared group reference count and demote pages from shared state when only one owner remains.
5. Use explicit synchronization around the page registry and shared group tables to avoid races during fault processing.

## Failure handling

- If page allocation fails, the callback should safely forward the fault so the process receives a memory access error rather than corrupting shared state.
- If the PFN is no longer in the registry, the callback should complete normally and allow the memory manager to handle the fault.
- Recursive faults must be detected by limiting callback invocation to a single active per-process fault path.

## Current status

- The COW core (`shared/cow_core.h`, added 2026-12-20) implements the full
  transition logic with no STL/allocation/OS headers, so the identical code
  compiles in kernel and user mode: promote-to-shared, write-fault
  begin/mark-copying/complete/abort, recursion guard (re-entrant fault on a
  page whose copy is in flight is rejected deterministically), group
  refcount decrement at copy completion, last-owner writable promotion,
  opt-out release, and drain leaving zero protected pages. It has no
  internal lock; callers serialize (driver: `gDedupeMutex`; user mode:
  `std::mutex`). Covered by 12 unit tests in `user/test_cow_core.cpp`
  (demotion, refcount, last-owner promotion, recursion, abort, drain,
  opt-out, double fault, unknown/private/read faults, 3-owner sequential
  faults, capacity limits, concurrent faults under an external lock).
- `CowFaultCallback()` in `driver/deduper.cpp` drives that core: it
  resolves the faulting PFN, begins the fault, prepares a private copy
  (`AllocatePrivateCopyForCowFault()`, MDL-backed, tracked in
  `CowPrivateTable`, freed on drain/shutdown) outside the lock, then
  completes or aborts, demotes the shared group, and unprotects a sole
  remaining owner. `MarkPageShared`/`UnmarkPageShared`/`DrainDedupeState`
  keep the core, registry, and group tables in sync.
- Fault *delivery* is still missing, deliberately not faked:
  `RegisterCowFaultCallback()` registers nothing and
  `CowInterceptionActive` in health diagnostics now honestly reports
  `false` (it previously reported `true` for a stub). Faults currently
  reach `CowFaultCallback()` only via the
  `IOCTL_RAM_DEDUPE_INVOKE_COW_FAULT` test path. Remapping the faulting
  process PTE to the prepared private copy is part of the interception
  route below, since without a real fault hook there is no faulting PTE
  context to rewrite.
- Known driver-side limitation: `MarkPageShared` promotes only the
  representative PFN of a duplicate set, and owner identity in the core
  is the PFN itself (the driver does not track which process owns a
  promoted page), so per-process opt-out cleanup in the core is exercised
  by the user-mode tests but not yet by the driver.
- The driver cannot be compiled on the Linux development machine (no
  WDK); the new driver code was syntax-checked against a mock `ntddk.h`
  and needs a real WDK build + test-signed VM validation.

## Interception route: design decision still open

Windows documents no general page-fault callback for arbitrary user
pages, so delivering real write faults to `CowFaultCallback()` requires
choosing one of:

1. **Undocumented memory-manager internals** — hook/patch MM fault
   handling. Most direct, but fragile across Windows versions and in
   PatchGuard territory; high BSOD/security-review risk.
2. **Hypervisor / EPT** — run under a type-1/2 hypervisor and trap
   writes via EPT permissions. Clean fault semantics, but a completely
   different deployment model and a large amount of new code.
3. **Documented APIs only** — pivot away from true page sharing toward
   memory compression, working-set trimming, or section-based sharing.
   Supported and shippable, but no longer transparent cross-process
   page deduplication.

Until this decision is made, the COW core + callback are a tested
prototype of the handling logic, not a working interception path.

## Verification strategy

- Validate the design in a test-signed Windows WDK environment.
- Confirm the callback only handles write faults and does not intercept normal read accesses.
- Use health diagnostics to verify shared page group counts remain correct after COW transitions.

## Design considerations

- Only processes that have opted in should be eligible to share pages.
- System and protected OS processes must remain excluded from dedupe participation.
- Page protection updates must be synchronized with the shared page manager.
- Any write fault handler must be robust against recursive faults and low-memory conditions.

## Deployment notes

This design should be validated in a test-signed Windows WDK environment.
The actual callback registration API depends on the target Windows version and WDK support.

## Implementation plan (remaining)

1. Decide the interception route above (undocumented MM internals vs
   hypervisor/EPT vs documented APIs); validate feasibility on the
   target Windows version/WDK before writing hook code.
2. Bind the chosen mechanism to `CowFaultCallback()`, including PTE
   remap to the prepared private copy and TLB shootdown; only then set
   `gCowInterceptionActive = TRUE` in `RegisterCowFaultCallback()`.
3. Track per-process page ownership in the driver so opt-out releases
   that process's pages through the core (`ReleaseOwner`).
4. Regression-test in a test-signed VM: write-after-merge isolation,
   refcount correctness under concurrent faults, opt-out cleanup,
   low-memory failure path. Never on a production host.
