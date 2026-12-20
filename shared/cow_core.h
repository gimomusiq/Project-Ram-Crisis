// cow_core.h - platform-independent copy-on-write state machine.
//
// This header is shared by the Windows kernel driver (driver/deduper.cpp)
// and the user-mode test harness (user/test_cow_core.cpp). It therefore
// uses no STL, no exceptions, no allocation and no OS headers: fixed-size
// arrays only, so it compiles unchanged in kernel mode (WDK, C++17) and
// in user mode (Linux/Windows, C++17).
//
// Thread safety: CowCore performs NO internal locking. Every call must be
// made under an external lock that serializes access to the instance:
//   - driver:    gDedupeMutex (FAST_MUTEX) in driver/deduper.cpp
//   - user mode: a std::mutex owned by the caller (see test_cow_core.cpp)
// The copy operation itself (allocating/copying the private page) happens
// OUTSIDE the core, between beginWriteFault() and completeWriteFault();
// the CopyPending/Copying states make that window safe: a re-entrant or
// concurrent fault on the same page is rejected deterministically with
// CowResult::RecursionRejected instead of corrupting group state.
//
// State machine per owner page:
//   Private --promote--> SharedProtected
//   SharedProtected --beginWriteFault(write)--> CopyPending
//   CopyPending --markCopying--> Copying
//   CopyPending/Copying --completeWriteFault--> DemotedPrivate
//   CopyPending/Copying --abortWriteFault--> SharedProtected (copy failed)
//   SharedProtected --(last other owner demoted/released)--> Private
//        (writable promotion: a sole remaining owner needs no COW)
//   any state --releaseOwner/releasePage/drain--> (record removed)
//
// A "group" is the set of owner pages with identical content (keyed by
// GroupKey, normally the page signature). The group reference count is
// the number of owners still in SharedProtected/CopyPending/Copying.

#pragma once

namespace ram_dedupe {
namespace cow {

using UInt64 = unsigned long long;
using UInt32 = unsigned int;

static_assert(sizeof(UInt64) == 8, "cow_core requires 64-bit UInt64");
static_assert(sizeof(UInt32) == 4, "cow_core requires 32-bit UInt32");

struct GroupKey {
    UInt64 hash;
    UInt32 fingerprint;
};

inline bool operator==(const GroupKey& a, const GroupKey& b) {
    return a.hash == b.hash && a.fingerprint == b.fingerprint;
}
inline bool operator!=(const GroupKey& a, const GroupKey& b) { return !(a == b); }

enum class PageState : UInt32 {
    Private = 0,        // writable, not shared
    SharedProtected = 1,// shared, write-protected, COW armed
    CopyPending = 2,    // write fault accepted, private copy not started
    Copying = 3,        // private copy in progress
    DemotedPrivate = 4, // was shared, now has a private copy
};

enum class CowResult : UInt32 {
    Ok = 0,
    AlreadyShared,      // promote() on an already-protected page (idempotent)
    AlreadyDemoted,     // fault on a page that already got its private copy
    NotFound,           // unknown page/owner
    NotShared,          // page is Private (already writable, no COW needed)
    ReadFaultIgnored,   // read faults never trigger COW
    RecursionRejected,  // fault while a copy for this page is in flight
    InvalidArgument,
    CapacityExceeded,   // fixed-size tables full; caller keeps legacy state
};

struct FaultOutcome {
    CowResult result;
    bool needsPrivateCopy;   // caller must allocate+copy, then complete/abort
    bool lastOwnerPromoted;  // sole remaining owner became writable Private
    UInt64 promotedOwnerId;  // valid when lastOwnerPromoted
    UInt64 promotedPageId;   // valid when lastOwnerPromoted
    GroupKey groupKey;       // group the faulting page belongs to
    UInt32 remainingOwners;  // shared owners left in the group after the op
};

inline FaultOutcome MakeOutcome(CowResult result) {
    FaultOutcome outcome{};
    outcome.result = result;
    outcome.needsPrivateCopy = false;
    outcome.lastOwnerPromoted = false;
    outcome.promotedOwnerId = 0;
    outcome.promotedPageId = 0;
    outcome.groupKey = GroupKey{0, 0};
    outcome.remainingOwners = 0;
    return outcome;
}

template <UInt32 MaxGroups = 64, UInt32 MaxOwnersPerGroup = 64>
class CowCore {
public:
    CowCore() { Reset(); }

    void Reset() {
        groupCount_ = 0;
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            groups_[g].inUse = false;
            groups_[g].ownerCount = 0;
        }
    }

    // Promote an owner page into shared/protected state. Idempotent for a
    // page that is already SharedProtected in the same group. A demoted or
    // private page can be re-promoted (e.g. re-scanned after a write).
    CowResult Promote(GroupKey key, UInt64 ownerId, UInt64 pageId) {
        if (pageId == 0) {
            return CowResult::InvalidArgument;
        }
        Group* group = FindGroup(key);
        if (group == nullptr) {
            group = AllocateGroup(key);
            if (group == nullptr) {
                return CowResult::CapacityExceeded;
            }
        }
        Owner* owner = FindOwner(*group, ownerId, pageId);
        if (owner != nullptr) {
            if (owner->state == PageState::SharedProtected) {
                return CowResult::AlreadyShared;
            }
            if (owner->state == PageState::CopyPending ||
                owner->state == PageState::Copying) {
                return CowResult::RecursionRejected;
            }
            owner->state = PageState::SharedProtected;
            return CowResult::Ok;
        }
        if (group->ownerCount >= MaxOwnersPerGroup) {
            return CowResult::CapacityExceeded;
        }
        Owner& slot = group->owners[group->ownerCount++];
        slot.ownerId = ownerId;
        slot.pageId = pageId;
        slot.state = PageState::SharedProtected;
        return CowResult::Ok;
    }

    // Begin handling a fault on (ownerId, pageId). On Ok the caller must
    // prepare the private copy and then call CompleteWriteFault() or
    // AbortWriteFault(). The group refcount is decremented at completion,
    // not here, so an aborted copy leaves the group untouched.
    FaultOutcome BeginWriteFault(UInt64 ownerId, UInt64 pageId, bool writeAccess) {
        Group* group = nullptr;
        Owner* owner = FindOwnerAnywhere(ownerId, pageId, &group);
        if (owner == nullptr) {
            return MakeOutcome(CowResult::NotFound);
        }
        return BeginWriteFaultOn(*group, *owner, writeAccess);
    }

    // Variant for callers that only know the page (the driver fault path
    // resolves a PFN, not an owner process). Page ids must be unique
    // across groups for this to be unambiguous; PFNs are.
    FaultOutcome BeginWriteFaultByPage(UInt64 pageId, bool writeAccess) {
        Group* group = nullptr;
        Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return MakeOutcome(CowResult::NotFound);
        }
        return BeginWriteFaultOn(*group, *owner, writeAccess);
    }

    CowResult MarkCopying(UInt64 pageId) {
        Group* group = nullptr;
        Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return CowResult::NotFound;
        }
        if (owner->state == PageState::CopyPending) {
            owner->state = PageState::Copying;
            return CowResult::Ok;
        }
        if (owner->state == PageState::Copying) {
            return CowResult::Ok; // idempotent
        }
        return CowResult::NotShared;
    }

    // Private copy prepared: demote the faulting owner, decrement the
    // group refcount, and promote a sole remaining owner to writable.
    FaultOutcome CompleteWriteFault(UInt64 pageId) {
        Group* group = nullptr;
        Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return MakeOutcome(CowResult::NotFound);
        }
        FaultOutcome outcome = MakeOutcome(CowResult::Ok);
        outcome.groupKey = group->key;
        if (owner->state == PageState::DemotedPrivate) {
            outcome.result = CowResult::AlreadyDemoted; // idempotent
            outcome.remainingOwners = SharedOwnerCount(*group);
            return outcome;
        }
        if (owner->state != PageState::CopyPending &&
            owner->state != PageState::Copying) {
            outcome.result = CowResult::NotShared;
            outcome.remainingOwners = SharedOwnerCount(*group);
            return outcome;
        }
        owner->state = PageState::DemotedPrivate;
        ApplyLastOwnerPromotion(*group, outcome);
        outcome.remainingOwners = SharedOwnerCount(*group);
        return outcome;
    }

    // Copy preparation failed: page stays shared/protected, group intact.
    CowResult AbortWriteFault(UInt64 pageId) {
        Group* group = nullptr;
        Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return CowResult::NotFound;
        }
        if (owner->state == PageState::CopyPending ||
            owner->state == PageState::Copying) {
            owner->state = PageState::SharedProtected;
            return CowResult::Ok;
        }
        return CowResult::NotShared;
    }

    // Opt-out cleanup for one owner (all its pages, all groups). Returns
    // the number of owner records removed. Last-owner promotion applies
    // per affected group; promoted pages are reported via the optional
    // callback-free query: callers that must unprotect the promoted page
    // in external tables should check StateOf() afterwards, or use
    // ReleasePage() which reports the promotion in its outcome.
    UInt32 ReleaseOwner(UInt64 ownerId) {
        UInt32 removed = 0;
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            Group& group = groups_[g];
            if (!group.inUse) {
                continue;
            }
            UInt32 i = 0;
            while (i < group.ownerCount) {
                if (group.owners[i].ownerId == ownerId) {
                    RemoveOwnerAt(group, i);
                    ++removed;
                } else {
                    ++i;
                }
            }
            FaultOutcome ignored = MakeOutcome(CowResult::Ok);
            ApplyLastOwnerPromotion(group, ignored);
            RetireGroupIfEmpty(group);
        }
        return removed;
    }

    // Remove one page record (unmark/demote path). Reports last-owner
    // promotion so the caller can unprotect the promoted page externally.
    FaultOutcome ReleasePage(UInt64 pageId) {
        Group* group = nullptr;
        Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return MakeOutcome(CowResult::NotFound);
        }
        FaultOutcome outcome = MakeOutcome(CowResult::Ok);
        outcome.groupKey = group->key;
        RemoveOwnerAt(*group, static_cast<UInt32>(owner - group->owners));
        ApplyLastOwnerPromotion(*group, outcome);
        outcome.remainingOwners = SharedOwnerCount(*group);
        RetireGroupIfEmpty(*group);
        return outcome;
    }

    // Full drain: every group/owner record released. Returns how many
    // pages were COW-protected (SharedProtected/CopyPending/Copying) at
    // drain time. Afterwards ProtectedPageCount()==0 and GroupCount()==0:
    // no stale entries.
    UInt32 Drain() {
        UInt32 protectedPages = ProtectedPageCount();
        Reset();
        return protectedPages;
    }

    // Queries -------------------------------------------------------------
    bool StateOf(UInt64 pageId, PageState& stateOut) const {
        const Group* group = nullptr;
        const Owner* owner = FindPageAnywhere(pageId, &group);
        if (owner == nullptr) {
            return false;
        }
        stateOut = owner->state;
        return true;
    }

    bool IsProtected(UInt64 pageId) const {
        PageState state = PageState::Private;
        return StateOf(pageId, state) && state == PageState::SharedProtected;
    }

    UInt32 GroupRefCount(GroupKey key) const {
        const Group* group = FindGroup(key);
        return group == nullptr ? 0 : SharedOwnerCount(*group);
    }

    UInt32 ProtectedPageCount() const {
        UInt32 total = 0;
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (groups_[g].inUse) {
                total += SharedOwnerCount(groups_[g]);
            }
        }
        return total;
    }

    UInt32 GroupCount() const { return groupCount_; }

private:
    struct Owner {
        UInt64 ownerId;
        UInt64 pageId;
        PageState state;
    };
    struct Group {
        bool inUse;
        GroupKey key;
        UInt32 ownerCount;
        Owner owners[MaxOwnersPerGroup];
    };

    FaultOutcome BeginWriteFaultOn(Group& group, Owner& owner, bool writeAccess) {
        FaultOutcome outcome = MakeOutcome(CowResult::Ok);
        outcome.groupKey = group.key;
        outcome.remainingOwners = SharedOwnerCount(group);
        if (!writeAccess) {
            outcome.result = CowResult::ReadFaultIgnored;
            return outcome;
        }
        switch (owner.state) {
        case PageState::SharedProtected:
            owner.state = PageState::CopyPending;
            outcome.needsPrivateCopy = true;
            return outcome;
        case PageState::CopyPending:
        case PageState::Copying:
            // Re-entrant fault while our own copy is in flight (or a
            // concurrent fault on the same page): reject deterministically;
            // the in-flight copy resolves the page.
            outcome.result = CowResult::RecursionRejected;
            return outcome;
        case PageState::DemotedPrivate:
            outcome.result = CowResult::AlreadyDemoted;
            return outcome;
        case PageState::Private:
        default:
            outcome.result = CowResult::NotShared;
            return outcome;
        }
    }

    // If exactly one shared owner remains, it no longer needs COW:
    // promote it to writable Private and report it.
    void ApplyLastOwnerPromotion(Group& group, FaultOutcome& outcome) {
        if (SharedOwnerCount(group) != 1) {
            return;
        }
        for (UInt32 i = 0; i < group.ownerCount; ++i) {
            Owner& owner = group.owners[i];
            if (owner.state == PageState::SharedProtected) {
                owner.state = PageState::Private;
                outcome.lastOwnerPromoted = true;
                outcome.promotedOwnerId = owner.ownerId;
                outcome.promotedPageId = owner.pageId;
                return;
            }
        }
        // The sole shared owner is mid-copy (CopyPending/Copying): leave
        // it; its completion resolves the group.
    }

    static UInt32 SharedOwnerCount(const Group& group) {
        UInt32 count = 0;
        for (UInt32 i = 0; i < group.ownerCount; ++i) {
            PageState state = group.owners[i].state;
            if (state == PageState::SharedProtected ||
                state == PageState::CopyPending ||
                state == PageState::Copying) {
                ++count;
            }
        }
        return count;
    }

    Group* FindGroup(GroupKey key) {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (groups_[g].inUse && groups_[g].key == key) {
                return &groups_[g];
            }
        }
        return nullptr;
    }
    const Group* FindGroup(GroupKey key) const {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (groups_[g].inUse && groups_[g].key == key) {
                return &groups_[g];
            }
        }
        return nullptr;
    }

    Group* AllocateGroup(GroupKey key) {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (!groups_[g].inUse) {
                groups_[g].inUse = true;
                groups_[g].key = key;
                groups_[g].ownerCount = 0;
                ++groupCount_;
                return &groups_[g];
            }
        }
        return nullptr;
    }

    void RetireGroupIfEmpty(Group& group) {
        if (group.inUse && group.ownerCount == 0) {
            group.inUse = false;
            if (groupCount_ > 0) {
                --groupCount_;
            }
        }
    }

    static Owner* FindOwner(Group& group, UInt64 ownerId, UInt64 pageId) {
        for (UInt32 i = 0; i < group.ownerCount; ++i) {
            if (group.owners[i].ownerId == ownerId &&
                group.owners[i].pageId == pageId) {
                return &group.owners[i];
            }
        }
        return nullptr;
    }

    Owner* FindOwnerAnywhere(UInt64 ownerId, UInt64 pageId, Group** groupOut) {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (!groups_[g].inUse) {
                continue;
            }
            Owner* owner = FindOwner(groups_[g], ownerId, pageId);
            if (owner != nullptr) {
                *groupOut = &groups_[g];
                return owner;
            }
        }
        *groupOut = nullptr;
        return nullptr;
    }

    Owner* FindPageAnywhere(UInt64 pageId, Group** groupOut) {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (!groups_[g].inUse) {
                continue;
            }
            for (UInt32 i = 0; i < groups_[g].ownerCount; ++i) {
                if (groups_[g].owners[i].pageId == pageId) {
                    *groupOut = &groups_[g];
                    return &groups_[g].owners[i];
                }
            }
        }
        *groupOut = nullptr;
        return nullptr;
    }
    const Owner* FindPageAnywhere(UInt64 pageId, const Group** groupOut) const {
        for (UInt32 g = 0; g < MaxGroups; ++g) {
            if (!groups_[g].inUse) {
                continue;
            }
            for (UInt32 i = 0; i < groups_[g].ownerCount; ++i) {
                if (groups_[g].owners[i].pageId == pageId) {
                    *groupOut = &groups_[g];
                    return &groups_[g].owners[i];
                }
            }
        }
        *groupOut = nullptr;
        return nullptr;
    }

    static void RemoveOwnerAt(Group& group, UInt32 index) {
        for (UInt32 i = index; i + 1 < group.ownerCount; ++i) {
            group.owners[i] = group.owners[i + 1];
        }
        if (group.ownerCount > 0) {
            --group.ownerCount;
        }
    }

    Group groups_[MaxGroups];
    UInt32 groupCount_;
};

} // namespace cow
} // namespace ram_dedupe
