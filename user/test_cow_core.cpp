// Unit tests for the platform-independent COW core (shared/cow_core.h),
// the same state machine the kernel driver wires into CowFaultCallback().
// Same harness style as test_engine.cpp: expect() + bool test functions.

#include "../shared/cow_core.h"

#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace ram_dedupe::cow;

static bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "Test failed: " << message << std::endl;
        return false;
    }
    return true;
}

static GroupKey key(uint64_t hash) { return GroupKey{hash, static_cast<UInt32>(hash >> 32)}; }

// Full fault cycle helper: begin -> mark copying -> complete.
static FaultOutcome faultAndComplete(CowCore<>& core, uint64_t pageId) {
    FaultOutcome begin = core.BeginWriteFaultByPage(pageId, true);
    if (begin.result != CowResult::Ok) {
        return begin;
    }
    core.MarkCopying(pageId);
    return core.CompleteWriteFault(pageId);
}

static bool testBasicWriteFaultDemotion() {
    CowCore<> core;
    core.Promote(key(1), /*owner*/ 10, /*page*/ 100);
    core.Promote(key(1), 20, 200);
    core.Promote(key(1), 30, 300);

    FaultOutcome begin = core.BeginWriteFault(10, 100, true);
    PageState state = PageState::Private;
    bool ok = expect(begin.result == CowResult::Ok, "write fault accepted") &&
              expect(begin.needsPrivateCopy, "private copy requested") &&
              expect(core.StateOf(100, state) && state == PageState::CopyPending,
                     "faulting page is CopyPending") &&
              expect(core.GroupRefCount(key(1)) == 3,
                     "refcount not decremented before copy completes");
    ok &= expect(core.MarkCopying(100) == CowResult::Ok, "mark copying");
    FaultOutcome done = core.CompleteWriteFault(100);
    ok &= expect(done.result == CowResult::Ok, "complete ok") &&
          expect(core.StateOf(100, state) && state == PageState::DemotedPrivate,
                 "faulting page demoted to private") &&
          expect(core.IsProtected(200) && core.IsProtected(300),
                 "other owners stay protected") &&
          expect(done.remainingOwners == 2, "two owners remain");
    return ok;
}

static bool testRefcountDecrement() {
    CowCore<> core;
    for (uint64_t i = 0; i < 4; ++i) {
        core.Promote(key(2), 10 + i, 100 + i);
    }
    bool ok = expect(core.GroupRefCount(key(2)) == 4, "initial refcount 4") &&
              expect(core.ProtectedPageCount() == 4, "4 protected pages");
    faultAndComplete(core, 100);
    ok &= expect(core.GroupRefCount(key(2)) == 3, "refcount 3 after one fault") &&
          expect(core.ProtectedPageCount() == 3, "3 protected after one fault");
    return ok;
}

static bool testLastOwnerPromotion() {
    CowCore<> core;
    core.Promote(key(3), 10, 100);
    core.Promote(key(3), 20, 200);

    FaultOutcome done = faultAndComplete(core, 100);
    PageState state = PageState::SharedProtected;
    bool ok = expect(done.lastOwnerPromoted, "last owner promotion reported") &&
              expect(done.promotedPageId == 200, "promoted page is the survivor") &&
              expect(done.promotedOwnerId == 20, "promoted owner reported") &&
              expect(core.StateOf(200, state) && state == PageState::Private,
                     "survivor is writable Private, no COW needed") &&
              expect(core.GroupRefCount(key(3)) == 0, "group refcount 0") &&
              expect(core.ProtectedPageCount() == 0, "nothing protected");
    // Faulting the promoted (now writable) page needs no COW.
    FaultOutcome again = core.BeginWriteFaultByPage(200, true);
    ok &= expect(again.result == CowResult::NotShared,
                 "promoted page fault is NotShared");
    return ok;
}

static bool testRecursionGuard() {
    CowCore<> core;
    core.Promote(key(4), 10, 100);
    core.Promote(key(4), 20, 200);
    core.Promote(key(4), 30, 300);

    FaultOutcome begin = core.BeginWriteFaultByPage(100, true);
    bool ok = expect(begin.result == CowResult::Ok, "first fault accepted");
    // Re-entrant fault on the same page while its copy is in flight.
    FaultOutcome reentrant = core.BeginWriteFaultByPage(100, true);
    ok &= expect(reentrant.result == CowResult::RecursionRejected,
                 "fault during CopyPending rejected");
    core.MarkCopying(100);
    FaultOutcome duringCopy = core.BeginWriteFaultByPage(100, true);
    ok &= expect(duringCopy.result == CowResult::RecursionRejected,
                 "fault during Copying rejected");
    // A different owner faulting concurrently is fine.
    FaultOutcome other = core.BeginWriteFaultByPage(200, true);
    ok &= expect(other.result == CowResult::Ok,
                 "concurrent fault on other owner accepted");
    core.CompleteWriteFault(100);
    core.CompleteWriteFault(200);
    PageState state = PageState::SharedProtected;
    ok &= expect(core.StateOf(300, state) && state == PageState::Private,
                 "last owner promoted after both copies complete");
    return ok;
}

static bool testAbortRestoresSharedState() {
    CowCore<> core;
    core.Promote(key(5), 10, 100);
    core.Promote(key(5), 20, 200);
    core.BeginWriteFaultByPage(100, true);
    core.MarkCopying(100);
    bool ok = expect(core.AbortWriteFault(100) == CowResult::Ok, "abort ok") &&
              expect(core.IsProtected(100), "page protected again after abort") &&
              expect(core.GroupRefCount(key(5)) == 2, "refcount intact after abort");
    // And the fault can be retried successfully.
    FaultOutcome retry = faultAndComplete(core, 100);
    ok &= expect(retry.result == CowResult::Ok, "retry after abort succeeds");
    return ok;
}

static bool testDrainCleanup() {
    CowCore<> core;
    core.Promote(key(6), 10, 100);
    core.Promote(key(6), 20, 200);
    core.Promote(key(7), 10, 300);
    core.Promote(key(7), 30, 400);
    core.BeginWriteFaultByPage(100, true); // one copy in flight at drain

    uint32_t released = core.Drain();
    PageState state = PageState::Private;
    bool ok = expect(released == 4, "drain reports 4 protected pages") &&
              expect(core.ProtectedPageCount() == 0, "zero protected after drain") &&
              expect(core.GroupCount() == 0, "zero groups after drain") &&
              expect(!core.StateOf(100, state), "no stale page records") &&
              expect(core.BeginWriteFaultByPage(200, true).result == CowResult::NotFound,
                     "fault after drain is NotFound");
    // Core is reusable after drain.
    ok &= expect(core.Promote(key(6), 10, 100) == CowResult::Ok,
                 "promote works after drain");
    return ok;
}

static bool testOptOutReleaseOwner() {
    CowCore<> core;
    core.Promote(key(8), 10, 100);
    core.Promote(key(8), 20, 200);
    core.Promote(key(9), 10, 300);
    core.Promote(key(9), 20, 400);
    core.Promote(key(9), 30, 500);

    uint32_t removed = core.ReleaseOwner(10);
    PageState state = PageState::SharedProtected;
    bool ok = expect(removed == 2, "both pages of owner released") &&
              expect(core.StateOf(200, state) && state == PageState::Private,
                 "sole survivor of group 8 promoted on opt-out") &&
              expect(core.GroupRefCount(key(9)) == 2,
                 "group 9 refcount decremented to 2") &&
              expect(core.ReleaseOwner(999) == 0, "unknown owner releases nothing");
    return ok;
}

static bool testDoubleFaultIdempotent() {
    CowCore<> core;
    core.Promote(key(10), 10, 100);
    core.Promote(key(10), 20, 200);
    core.Promote(key(10), 30, 300);
    faultAndComplete(core, 100);

    FaultOutcome second = core.BeginWriteFaultByPage(100, true);
    bool ok = expect(second.result == CowResult::AlreadyDemoted,
                     "second fault on demoted page is AlreadyDemoted") &&
              expect(core.GroupRefCount(key(10)) == 2,
                     "double fault does not decrement refcount again") &&
              expect(core.CompleteWriteFault(100).result == CowResult::AlreadyDemoted,
                     "double complete is idempotent");
    return ok;
}

static bool testUnknownAndPrivatePageFaults() {
    CowCore<> core;
    bool ok = expect(core.BeginWriteFaultByPage(424242, true).result == CowResult::NotFound,
                     "unknown page fault is NotFound") &&
              expect(core.CompleteWriteFault(424242).result == CowResult::NotFound,
                     "complete on unknown page is NotFound") &&
              expect(core.AbortWriteFault(424242) == CowResult::NotFound,
                     "abort on unknown page is NotFound");
    // Promote then release leaves a Private survivor; faulting it is NotShared.
    core.Promote(key(11), 10, 100);
    core.Promote(key(11), 20, 200);
    core.ReleasePage(100);
    ok &= expect(core.BeginWriteFaultByPage(200, true).result == CowResult::NotShared,
                 "private page fault is NotShared");
    // Read faults never trigger COW.
    core.Promote(key(12), 10, 300);
    core.Promote(key(12), 20, 400);
    FaultOutcome read = core.BeginWriteFaultByPage(300, false);
    ok &= expect(read.result == CowResult::ReadFaultIgnored,
                 "read fault ignored") &&
          expect(core.IsProtected(300), "page still protected after read fault");
    return ok;
}

static bool testGroupOfThreeSequentialFaults() {
    CowCore<> core;
    core.Promote(key(13), 10, 100);
    core.Promote(key(13), 20, 200);
    core.Promote(key(13), 30, 300);

    FaultOutcome first = faultAndComplete(core, 100);
    bool ok = expect(first.remainingOwners == 2 && !first.lastOwnerPromoted,
                     "after 1st fault: 2 remain, no promotion");
    FaultOutcome second = faultAndComplete(core, 200);
    PageState state = PageState::SharedProtected;
    ok &= expect(second.lastOwnerPromoted && second.promotedPageId == 300,
                 "after 2nd fault: last owner promoted") &&
          expect(core.StateOf(300, state) && state == PageState::Private,
                 "third owner writable without ever faulting") &&
          expect(core.ProtectedPageCount() == 0, "group fully resolved");
    return ok;
}

static bool testPromoteIdempotentAndCapacity() {
    CowCore<2, 2> core;
    bool ok = expect(core.Promote(key(14), 10, 100) == CowResult::Ok, "promote ok") &&
              expect(core.Promote(key(14), 10, 100) == CowResult::AlreadyShared,
                     "re-promote is AlreadyShared") &&
              expect(core.GroupRefCount(key(14)) == 1,
                     "idempotent promote does not inflate refcount") &&
              expect(core.Promote(key(14), 20, 200) == CowResult::Ok, "second owner ok") &&
              expect(core.Promote(key(14), 30, 300) == CowResult::CapacityExceeded,
                     "owner capacity enforced") &&
              expect(core.Promote(key(15), 10, 400) == CowResult::Ok, "second group ok") &&
              expect(core.Promote(key(16), 10, 500) == CowResult::CapacityExceeded,
                     "group capacity enforced") &&
              expect(core.Promote(key(14), 10, 0) == CowResult::InvalidArgument,
                     "page id 0 rejected");
    return ok;
}

// The core has no internal lock by design; callers serialize with an
// external mutex (driver: gDedupeMutex). This exercises that pattern:
// concurrent faults on distinct owners of one group.
static bool testConcurrentFaultsExternalLock() {
    CowCore<> core;
    std::mutex mutex;
    const int owners = 8;
    for (int i = 0; i < owners; ++i) {
        core.Promote(key(17), 10 + i, 100 + i);
    }
    std::vector<std::thread> threads;
    std::vector<int> results(owners, 0);
    for (int i = 0; i < owners; ++i) {
        threads.emplace_back([&, i]() {
            std::lock_guard<std::mutex> lock(mutex);
            FaultOutcome outcome = faultAndComplete(core, 100 + i);
            results[i] = (outcome.result == CowResult::Ok ||
                          outcome.result == CowResult::NotShared)
                             ? 1
                             : 0;
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    bool ok = true;
    for (int r : results) {
        ok &= expect(r == 1, "concurrent fault resolved ok/promoted");
    }
    ok &= expect(core.ProtectedPageCount() == 0,
                 "no protected pages after all owners faulted") &&
          expect(core.GroupRefCount(key(17)) == 0, "group refcount drained to 0");
    return ok;
}

int main() {
    std::cout << "Running COW core tests...\n";
    bool passed = true;
    passed &= testBasicWriteFaultDemotion();
    passed &= testRefcountDecrement();
    passed &= testLastOwnerPromotion();
    passed &= testRecursionGuard();
    passed &= testAbortRestoresSharedState();
    passed &= testDrainCleanup();
    passed &= testOptOutReleaseOwner();
    passed &= testDoubleFaultIdempotent();
    passed &= testUnknownAndPrivatePageFaults();
    passed &= testGroupOfThreeSequentialFaults();
    passed &= testPromoteIdempotentAndCapacity();
    passed &= testConcurrentFaultsExternalLock();
    if (!passed) {
        std::cout << "Some COW core tests failed.\n";
        return 1;
    }
    std::cout << "All COW core tests passed.\n";
    return 0;
}
