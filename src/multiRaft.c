/* Kraft Multi-Raft Groups Implementation
 *
 * Manages multiple independent Raft consensus groups within a single process.
 * Provides centralized group registry, message routing, and load balancing.
 */

#include "multiRaft.h"
#include "../deps/datakit/src/datakit.h"
#include "kraft.h"
#include "leadershipTransfer.h"
#include "rpc.h"
#include "rpcLeader.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* =========================================================================
 * Internal Helpers
 * ========================================================================= */

/* Simple hash function for group ID lookup */
static uint32_t groupIdHash(kraftGroupId groupId) {
    /* FNV-1a hash */
    uint32_t hash = 2166136261u;
    for (int i = 0; i < 8; i++) {
        hash ^= (groupId >> (i * 8)) & 0xFF;
        hash *= 16777619u;
    }
    return hash;
}

/* Simple hash table entry for group lookup.
 *
 * CONCURRENCY CONTRACT: inserts run on the embedder's boot thread
 * while transport/inter-node threads call groupIndexLookup LOCK-FREE
 * on inbound RPC dispatch (a 7-node formation delivers peer RPCs
 * mid-creation-pass).  Publication is therefore release/acquire on
 * the bucket HEAD: a new entry's fields (groupId / group / next) are
 * fully written BEFORE the head store publishes it, and lookups take
 * ONE acquire load of the head, then chase `next` through entries
 * that were each published the same way.  Insert-at-head only —
 * interior mutation would break the chase — and an insert is as safe
 * at runtime as at boot, so an embedder that starts hosting a group
 * after boot inserts here under the same proof.  No entry is removed
 * before the manager is freed: unhosting is a state swap that keeps the
 * entry. */
typedef struct groupIndexEntry {
    kraftGroupId groupId;
    _Atomic(kraftGroup *) group; /* update-in-place on re-register */
    struct groupIndexEntry *next;
} groupIndexEntry;

typedef struct groupIndex {
    _Atomic(groupIndexEntry *) *buckets;
    uint32_t bucketCount;
    uint32_t entryCount;
} groupIndex;

/* Initialize group index */
static bool groupIndexInit(groupIndex *idx, uint32_t initialBuckets) {
    idx->bucketCount = initialBuckets > 0 ? initialBuckets : 16;
    idx->buckets = zcalloc(idx->bucketCount, sizeof(*idx->buckets));
    if (!idx->buckets) {
        return false;
    }
    idx->entryCount = 0;
    return true;
}

/* Free group index (teardown: no concurrent readers by contract) */
static void groupIndexFree(groupIndex *idx) {
    if (!idx || !idx->buckets) {
        return;
    }

    for (uint32_t i = 0; i < idx->bucketCount; i++) {
        groupIndexEntry *entry =
            atomic_load_explicit(&idx->buckets[i], memory_order_relaxed);
        while (entry) {
            groupIndexEntry *next = entry->next;
            zfree(entry);
            entry = next;
        }
    }
    zfree((void *)idx->buckets);
    idx->buckets = NULL;
    idx->bucketCount = 0;
    idx->entryCount = 0;
}

/* Insert into group index */
static bool groupIndexInsert(groupIndex *idx, kraftGroupId groupId,
                             kraftGroup *group) {
    uint32_t bucket = groupIdHash(groupId) % idx->bucketCount;

    /* Check for existing entry */
    groupIndexEntry *entry =
        atomic_load_explicit(&idx->buckets[bucket], memory_order_acquire);
    while (entry) {
        if (entry->groupId == groupId) {
            /* Update existing — atomic store so a concurrent lock-free
             * lookup reads either the old or the new group pointer,
             * never a torn one. */
            atomic_store_explicit(&entry->group, group, memory_order_release);
            return true;
        }
        entry = entry->next;
    }

    /* Create new entry.  ALL fields are written before the head store
     * below publishes the entry: lock-free lookups on the transport
     * threads acquire the head and then read these fields, so a plain
     * (reorderable) head store would let a reader chase an
     * uninitialised `next` into a wild dereference — the boot-window
     * crash class this release/acquire pair exists to close. */
    entry = zmalloc(sizeof(groupIndexEntry));
    if (!entry) {
        return false;
    }

    entry->groupId = groupId;
    atomic_store_explicit(&entry->group, group, memory_order_relaxed);
    entry->next =
        atomic_load_explicit(&idx->buckets[bucket], memory_order_relaxed);
    atomic_store_explicit(&idx->buckets[bucket], entry, memory_order_release);
    idx->entryCount++;

    return true;
}

/* Lookup in group index.  LOCK-FREE: safe against concurrent inserts
 * (acquire head + fields-before-publish, see groupIndexInsert). */
static kraftGroup *groupIndexLookup(groupIndex *idx, kraftGroupId groupId) {
    uint32_t bucket = groupIdHash(groupId) % idx->bucketCount;

    groupIndexEntry *entry =
        atomic_load_explicit(&idx->buckets[bucket], memory_order_acquire);
    while (entry) {
        if (entry->groupId == groupId) {
            return atomic_load_explicit(&entry->group, memory_order_acquire);
        }
        entry = entry->next;
    }
    return NULL;
}

/* =========================================================================
 * Configuration Functions
 * ========================================================================= */

kraftMultiRaftConfig kraftMultiRaftConfigDefault(void) {
    kraftMultiRaftConfig config = {
        .maxGroups = KRAFT_MULTI_DEFAULT_MAX_GROUPS,
        .initialCapacity = KRAFT_MULTI_DEFAULT_INITIAL_CAPACITY,
        .enableLoadBalancing = true,
        .targetLeadersPerNode = 0 /* Equal distribution */};
    return config;
}

/* =========================================================================
 * Initialization & Lifecycle
 * ========================================================================= */

bool kraftMultiRaftInit(kraftMultiRaft *mr, const kraftMultiRaftConfig *config,
                        uint64_t localNodeId) {
    if (!mr) {
        return false;
    }

    memset(mr, 0, sizeof(*mr));

    /* Apply configuration */
    if (config) {
        mr->config = *config;
    } else {
        mr->config = kraftMultiRaftConfigDefault();
    }

    mr->localNodeId = localNodeId;

    /* Allocate the group slot array ONCE at full config.maxGroups and
     * never relocate it: lock-free walkers on other threads (STATS
     * group snapshots, transport dispatch during a boot creation pass)
     * hold the base pointer, and a freeing regrow under them is the
     * boot-window UAF class.  An atomic element count is not a
     * publication protocol for a relocatable base — so the base is
     * immutable after Init (pointer+count co-publication, see the
     * struct contract in multiRaft.h).  Cost: maxGroups pointers
     * (default 1024 -> 8KB), bought once per manager. */
    mr->groupCapacity = mr->config.maxGroups > 0 ? mr->config.maxGroups
                                                 : mr->config.initialCapacity;
    if (mr->groupCapacity == 0) {
        mr->groupCapacity = KRAFT_MULTI_DEFAULT_INITIAL_CAPACITY;
    }
    mr->groups = zcalloc(mr->groupCapacity, sizeof(*mr->groups));
    if (!mr->groups) {
        return false;
    }

    /* Initialize group index */
    groupIndex *idx = zmalloc(sizeof(groupIndex));
    if (!idx) {
        zfree(mr->groups);
        mr->groups = NULL;
        return false;
    }

    if (!groupIndexInit(idx, mr->groupCapacity * 2)) {
        zfree(idx);
        zfree(mr->groups);
        mr->groups = NULL;
        return false;
    }

    mr->groupIndex = idx;

    return true;
}

void kraftMultiRaftFree(kraftMultiRaft *mr) {
    if (!mr) {
        return;
    }

    /* Free all groups */
    for (uint32_t i = 0; i < mr->groupCount; i++) {
        kraftGroup *group = mr->groups[i];
        if (group) {
            /* Free group descriptor resources */
            zfree(group->descriptor.replicas);

            /* Raft state lifetime is the EMBEDDER's responsibility —
             * `kraftMultiRaftSetGroupRaft` documents that kraft does
             * NOT take ownership of the attached state.  Embedders
             * that allocate per-group state on the heap must
             * `kraftStateFree` + `zfree` it themselves AFTER
             * `kraftMultiRaftFree` returns (or before, by swapping it
             * out first).  Freeing it here would double-free
             * embedders that follow the documented ownership
             * contract — e.g. an embedder that allocates its
             * per-shard states itself. */
            atomic_store_explicit(&group->raft, NULL, memory_order_release);

            zfree(group);
        }
    }

    /* Free group array */
    zfree((void *)mr->groups);
    mr->groups = NULL;

    /* Free group index */
    if (mr->groupIndex) {
        groupIndexFree((groupIndex *)mr->groupIndex);
        zfree(mr->groupIndex);
        mr->groupIndex = NULL;
    }

    mr->groupCount = 0;
    mr->groupCapacity = 0;
}

/* =========================================================================
 * Group Management
 * ========================================================================= */

/* Capacity check ONLY — the slot array is allocated at full
 * config.maxGroups in Init and is IMMUTABLE afterwards.  The old
 * freeing-regrow arm relocated the base pointer under the lock-free
 * off-thread walkers (STATS group snapshots, transport dispatch during
 * a boot creation pass) — the boot-window UAF class.  A group count
 * beyond maxGroups is a configuration refusal, not a grow. */
static bool ensureGroupCapacity(kraftMultiRaft *mr) {
    return atomic_load_explicit(&mr->groupCount, memory_order_relaxed) <
           mr->groupCapacity;
}

kraftGroup *kraftMultiRaftCreateGroup(kraftMultiRaft *mr, kraftGroupId groupId,
                                      const kraftReplicaId *replicas,
                                      uint32_t replicaCount) {
    if (!mr || replicaCount == 0) {
        return NULL;
    }

    /* Check if group already exists */
    if (kraftMultiRaftGetGroup(mr, groupId)) {
        return NULL; /* Already exists */
    }

    /* Ensure capacity */
    if (!ensureGroupCapacity(mr)) {
        return NULL;
    }

    /* Allocate group */
    kraftGroup *group = zcalloc(1, sizeof(kraftGroup));
    if (!group) {
        return NULL;
    }

    /* Initialize descriptor */
    group->descriptor.groupId = groupId;
    group->descriptor.state = KRAFT_GROUP_CREATING;
    group->descriptor.epoch = 1;

    /* Copy replicas */
    group->descriptor.replicas = zmalloc(replicaCount * sizeof(kraftReplicaId));
    if (!group->descriptor.replicas) {
        zfree(group);
        return NULL;
    }
    memcpy(group->descriptor.replicas, replicas,
           replicaCount * sizeof(kraftReplicaId));
    group->descriptor.replicaCount = replicaCount;

    /* Note: Raft state is NOT initialized here - it's set externally via
     * kraftMultiRaftSetGroupRaft() or during integration with testCluster.
     * This allows the group registry to work standalone for unit testing.
     * Relaxed: the index head's release store below publishes the group
     * first (then the slot's, then the count's). */
    atomic_store_explicit(&group->raft, NULL, memory_order_relaxed);

    group->active = true;
    group->descriptor.state = KRAFT_GROUP_ACTIVE;

    /* Add to registry.  PUBLICATION ORDER (off-thread lock-free readers,
     * see the struct contract in multiRaft.h), one writer, three
     * release stores in this order:
     *
     *   1. the INDEX entry (groupIndexInsert: every field, then the
     *      bucket head with release) — the group is findable by id;
     *   2. the SLOT, release-stored;
     *   3. the COUNT, bumped by a release RMW.
     *
     * Why this order and why release suffices.  A lookup acquires the
     * bucket head and the entry's group pointer, so it sees a fully
     * initialised group (every write above precedes step 1).  A walker
     * acquires the count or a non-NULL slot (its plain reads of the
     * `_Atomic` fields are seq_cst loads); that load reads a store made
     * AFTER step 1 in this thread, so step 1 happens-before every later
     * load the walker makes — a lookup of an id the walk returned reads
     * that head store or a newer one, whose chain still reaches the
     * entry (entries are inserted at the head and never removed at
     * runtime).  So every id a walk names is findable by lookup.  The
     * reverse order (slot and count first, index after) let a walker
     * read an id whose lookup still answered "no such group" — the
     * window this order closes.  A lookup may find a group a walk does not
     * name yet; no reader requires the converse.  Nothing here orders
     * two variables for a reader beyond this one chain; the forget
     * ticket's pair is the embedder's and stays seq_cst
     * (kraftMultiRaftSwapGroupRaft).  An index insert that cannot
     * allocate publishes nothing. */
    if (!groupIndexInsert((groupIndex *)mr->groupIndex, groupId, group)) {
        zfree(group->descriptor.replicas);
        zfree(group);
        return NULL;
    }
    {
        const uint32_t slot =
            atomic_load_explicit(&mr->groupCount, memory_order_relaxed);
        atomic_store_explicit(&mr->groups[slot], group, memory_order_release);
        atomic_fetch_add_explicit(&mr->groupCount, 1, memory_order_release);
    }

    mr->totalGroups++;
    mr->activeGroups++;

    D("Created group %" PRIu64 ", active=true, activeGroups=%" PRIu64, groupId,
      mr->activeGroups);

    return group;
}

kraftGroup *kraftMultiRaftGetGroup(kraftMultiRaft *mr, kraftGroupId groupId) {
    if (!mr || !mr->groupIndex) {
        return NULL;
    }
    return groupIndexLookup((groupIndex *)mr->groupIndex, groupId);
}

bool kraftMultiRaftSetGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                struct kraftState *raft) {
    if (!mr || !raft) {
        return false;
    }
    kraftGroup *group = kraftMultiRaftGetGroup(mr, groupId);
    if (!group) {
        return false;
    }
    /* Single-attach semantics: refuse to overwrite an existing
     * state to avoid orphaning the prior pointer (the embedder
     * owns lifetime).  A caller that must replace the state swaps
     * through `kraftMultiRaftSwapGroupRaft`.  ONE compare-exchange, so
     * the check and the attach are the same instant. */
    struct kraftState *expected = NULL;
    return atomic_compare_exchange_strong_explicit(&group->raft, &expected,
                                                   raft, memory_order_acq_rel,
                                                   memory_order_acquire);
}

bool kraftMultiRaftSwapGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                 struct kraftState *next,
                                 struct kraftState **prev) {
    if (!mr) {
        return false;
    }
    kraftGroup *group = kraftMultiRaftGetGroup(mr, groupId);
    if (!group) {
        return false;
    }
    /* The ONE runtime-safe change of a group's state (contract in
     * multiRaft.h): no slot moves, no index entry is freed, so a reader
     * that loaded either pointer keeps a valid one. */
    struct kraftState *const was =
        atomic_exchange_explicit(&group->raft, next, memory_order_seq_cst);
    if (prev) {
        *prev = was;
    }
    return true;
}

/* =========================================================================
 * Leadership Level
 * ========================================================================= */

/* "THIS NODE LEADS THAT GROUP" — ONE PREDICATE, read from the live
 * role and from nothing cached.
 *
 * Two readers must agree on it exactly: the rebalance pass's admission
 * arithmetic and the pass's own transfer walk.  A budget derived from a
 * wider set than the walk touches is a promise over groups the walk
 * will skip, and one derived from a narrower set stops the walk short —
 * so both go through here.  A retired group (`active == false`) is led
 * by nobody: its slot is on its way out, and a transfer armed on it
 * would outlive the group. */
static bool multiRaftGroupLedBySelf(kraftGroup *group) {
    if (!group || !group->active) {
        return false;
    }
    kraftState *const raft = kraftGroupRaft(group);
    return raft && raft->self && IS_LEADER(raft->self);
}

/* The count of those groups, THE ONLY PRODUCER of mr->groupsAsLeader
 * for the descriptor pass.  Cheap enough to run per pass —
 * it is the same role read the transfer walk below performs on the same
 * states from the same thread.  The hooked pass publishes the same
 * predicate's count, taken inside its own walk so that its partition and
 * its total are one reading (multiRaftRebalanceAsHook); every value the
 * field ever holds is a count of multiRaftGroupLedBySelf. */
static uint32_t multiRaftCountGroupsLed(kraftMultiRaft *mr) {
    uint32_t led = 0;
    for (uint32_t i = 0; i < mr->groupCount; i++) {
        if (multiRaftGroupLedBySelf(mr->groups[i])) {
            led++;
        }
    }

    return led;
}

/* =========================================================================
 * Command Submission
 * ========================================================================= */

/* Per-call adapter that hands a range of commands to the
 * `persistCustomEntry`-shaped callback contract that
 * `kraftRpcLeaderPersistCustomV2Ex` expects: the bridge from the
 * multi-raft submission API to the single-group log-append + broadcast
 * machinery.  Stack-only; the caller's commands must outlive the call. */
typedef struct kraftMrSubmitSource {
    const kraftMultiRaftCommand *commands;
    size_t count;
} kraftMrSubmitSource;

static bool kraftMrSubmitGetEntry(void *src_, size_t i, void **out_data,
                                  size_t *out_len) {
    const kraftMrSubmitSource *const s = src_;
    if (!s || i >= s->count || !out_data || !out_len) {
        return false;
    }
    *out_data = (void *)s->commands[i].command;
    *out_len = s->commands[i].commandLen;
    return true;
}

static void kraftMrSubmitFreeEntry(void *entry) {
    /* Caller owns the command buffers; nothing to free. */
    (void)entry;
}

/* ONE BODY for every submit form, so the routing and leadership gates
 * can never differ between them. */
bool kraftMultiRaftSubmitCommands(kraftMultiRaft *mr, kraftGroupId groupId,
                                  const kraftMultiRaftCommand *commands,
                                  size_t count, struct kraftState **out_state,
                                  uint64_t *out_first_index,
                                  uint64_t *out_last_index,
                                  uint64_t *out_minted_term,
                                  uint64_t expected_term,
                                  kraftSubmitRefusal *out_why) {
    if (out_why) {
        *out_why = KRAFT_SUBMIT_REFUSAL_OTHER;
    }
    if (!mr || !commands || count == 0) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (!commands[i].command || commands[i].commandLen == 0) {
            return false;
        }
    }
    kraftGroup *group = kraftMultiRaftGetGroup(mr, groupId);
    if (!group || !group->active) {
        return false;
    }
    kraftState *const raft = kraftGroupRaft(group);
    if (!raft) {
        return false;
    }
    if (!raft->self || !IS_LEADER(raft->self)) {
        if (out_why) {
            *out_why = KRAFT_SUBMIT_REFUSAL_NOT_LEADER;
        }
        return false;
    }
    kraftMrSubmitSource src = {
        .commands = commands,
        .count = count,
    };
    kraftRpcUniqueIndex first_idx = 0;
    kraftRpcUniqueIndex last_idx = 0;
    kraftTerm minted_term = 0;
    const bool ok = kraftRpcLeaderPersistCustomV2Ex(
        raft, &src, count, kraftMrSubmitGetEntry, kraftMrSubmitFreeEntry, NULL,
        &first_idx, &last_idx, &minted_term, (kraftTerm)expected_term, out_why,
        /*out_origin=*/NULL);
    if (!ok) {
        return false;
    }
    if (out_state) {
        *out_state = raft;
    }
    if (out_first_index) {
        *out_first_index = (uint64_t)first_idx;
    }
    if (out_last_index) {
        *out_last_index = (uint64_t)last_idx;
    }
    if (out_minted_term) {
        *out_minted_term = (uint64_t)minted_term;
    }
    return true;
}

bool kraftMultiRaftSubmitCommandV2(kraftMultiRaft *mr, kraftGroupId groupId,
                                   const void *command, size_t commandLen,
                                   struct kraftState **out_state,
                                   uint64_t *out_first_index,
                                   uint64_t *out_last_index) {
    return kraftMultiRaftSubmitCommandV2Ex(
        mr, groupId, command, commandLen, out_state, out_first_index,
        out_last_index, /*out_minted_term=*/NULL, /*expected_term=*/0,
        /*out_why=*/NULL);
}

bool kraftMultiRaftSubmitCommandV2Ex(
    kraftMultiRaft *mr, kraftGroupId groupId, const void *command,
    size_t commandLen, struct kraftState **out_state, uint64_t *out_first_index,
    uint64_t *out_last_index, uint64_t *out_minted_term, uint64_t expected_term,
    kraftSubmitRefusal *out_why) {
    const kraftMultiRaftCommand one = {
        .command = command,
        .commandLen = commandLen,
    };
    return kraftMultiRaftSubmitCommands(
        mr, groupId, &one, 1, out_state, out_first_index, out_last_index,
        out_minted_term, expected_term, out_why);
}

/* =========================================================================
 * Leadership
 * ========================================================================= */

bool kraftMultiRaftIsLeader(kraftMultiRaft *mr, kraftGroupId groupId) {
    kraftState *const raft =
        kraftGroupRaft(kraftMultiRaftGetGroup(mr, groupId));
    if (!raft || !raft->self) {
        return false;
    }

    return IS_LEADER(raft->self);
}

kraftReplicaId kraftMultiRaftGetLeader(kraftMultiRaft *mr,
                                       kraftGroupId groupId) {
    kraftGroup *group = kraftMultiRaftGetGroup(mr, groupId);
    if (!group) {
        return 0;
    }
    /* THE LEADER IS THE POINTER'S VALUE, AND NOTHING ELSE.  The live
     * per-group raft's leader pointer is set by AppendEntries reception
     * when a foreign node leads and by the promotion when self does (the
     * same owner act that stores the LEADER role, rpcCandidate.c), and
     * is NULLed on every term adoption.  0 means "no leader known" —
     * the leaderless window a step-down or an election produces — and
     * every reader handles 0; no second tier (the role read alone, a
     * mirrored descriptor field) may name a leader the pointer does
     * not, because such a tier names a deposed leader until it is
     * refreshed.
     *
     * SNAPSHOT ONCE: this oracle is called off the kraft processing
     * thread (STATS repliers, shard-dispatch workers, an inter-node
     * transfer-request recv callback); a re-load between check and
     * dereference was a live SIGSEGV (NULL->nodeId) under 7-node
     * boot-window election churn. */
    kraftState *const raft = kraftGroupRaft(group);
    kraftNodeId leaderId = 0;
    if (raft && kraftLeaderIdSnapshot(raft, &leaderId)) {
        return (kraftReplicaId)leaderId;
    }
    return 0;
}

/* THE ONE TARGET WALK, shared verbatim by the handle-less transfer form
 * and the form with a handle.
 *
 * Two walks would be two answers to "which pre-Begin gate refused this
 * transfer", and that vocabulary — NO_GROUP against TARGET_NOT_IN_GROUP
 * against TARGET_UNRESOLVABLE — is the whole reason the group-scoped
 * call returns a cause instead of a boolean.  So there is one walk, and
 * the forms differ only in whether Begin hands back the handle.
 *
 * Answers true with `*out_target` filled; on false `*out_refusal` names
 * the gate.  A BOOL rather than a status return because
 * KRAFT_TRANSFER_STATUS_OK already means "a transfer was armed", and a
 * resolve step must not borrow that word for "nothing has happened
 * yet".
 *
 * CALLED INSIDE THE CALLER'S KRAFT_NODE_READERS_HOLD, and that is this
 * walk's whole lifetime argument: the `kraftNode *` it hands back is
 * DEREFERENCED by the Begin the caller passes it to, so the hold has to
 * span the resolve AND the hand-off — a pointer loaded under a hold and
 * used after it is discharged by nothing the hold did
 * (INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD, kraft.h).  The GROUP
 * resolve therefore stays at each caller, where the state to bracket is
 * the thing being named.
 *
 * WHAT THAT REPLACES, because it did not hold: this walk used to
 * justify itself by "the handle discipline one level up — an episode
 * handle stores the target's IDENTITY, never this pointer".  True OF
 * THE HANDLE, and silent about the pointer THIS function returns, which
 * is a different object with a different lifetime and is dereferenced
 * before any handle exists.  The walk is still UNLOCKED against joint
 * consensus, deliberately: a member added or removed under it costs at
 * most a stale refusal, or a target that leaves immediately afterwards
 * — which Begin's own id-resolved gates catch.  What the hold closes is
 * the LIFETIME half. */
static bool transferResolveGroupTarget(kraftGroup *group, kraftState *raft,
                                       kraftReplicaId targetReplica,
                                       kraftNode **out_target,
                                       kraftTransferStatus *out_refusal) {
    *out_target = NULL;

    /* Resolve the target against the LIVE voter set FIRST: the group
     * state's NODES_OLD / NODES_NEW vecs are what the published view
     * elections and commit quorums read is built from, and
     * joint-consensus membership changes mutate them WITHOUT touching
     * the static creation-time descriptor.  A node present in the live
     * voter set is always a legitimate transfer target even when the
     * descriptor predates its membership.  Same iteration shape as
     * rpc.c::eventLoopSendOneNode caller path. */
    kraftNode *target = NULL;
    kraftNodes *nodes_lists[2] = {
        _NODES_OLD(raft),
        _NODES_NEW(raft),
    };
    for (size_t j = 0; j < 2 && !target; j++) {
        if (!nodes_lists[j] || !nodes_lists[j]->nodes) {
            continue;
        }
        const size_t n = vecPtrCount(nodes_lists[j]->nodes);
        for (size_t i = 0; i < n; i++) {
            kraftNode *cand = NULL;
            if (vecPtrGet(nodes_lists[j]->nodes, i, (void **)&cand) != VEC_OK ||
                !cand) {
                continue;
            }
            if (cand->nodeId == (kraftNodeId)targetReplica) {
                target = cand;
                break;
            }
        }
    }
    if (!target) {
        /* Not a live voter.  Distinguish the two remediations: an id
         * also absent from the creation-time descriptor was never a
         * member of this group (operator supplied a wrong id / wrong
         * shard); an id present in the descriptor but missing from the
         * live vecs is a registration asymmetry on THIS node. */
        bool in_descriptor = false;
        for (uint32_t i = 0; i < group->descriptor.replicaCount; i++) {
            if (group->descriptor.replicas[i] == targetReplica) {
                in_descriptor = true;
                break;
            }
        }
        *out_refusal = in_descriptor
                           ? KRAFT_TRANSFER_STATUS_TARGET_UNRESOLVABLE
                           : KRAFT_TRANSFER_STATUS_TARGET_NOT_IN_GROUP;
        return false;
    }

    *out_target = target;
    return true;
}

/* THE GROUP HALF OF THE RESOLVE, at the callers because the hold is:
 * the group's state is the one whose arena governs the node the walk
 * returns, so it has to be named before the bracket opens.  ONE load of
 * it, handed out with the group, so the bracket and the walk name the
 * same state. */
static kraftGroup *transferResolveGroup_(kraftMultiRaft *mr,
                                         kraftGroupId groupId,
                                         kraftState **out_raft,
                                         kraftTransferStatus *out_refusal) {
    kraftGroup *group = kraftMultiRaftGetGroup(mr, groupId);
    kraftState *const raft = kraftGroupRaft(group);
    if (!raft) {
        *out_refusal = KRAFT_TRANSFER_STATUS_NO_GROUP;
        return NULL;
    }
    *out_raft = raft;
    return group;
}

kraftTransferStatus
kraftMultiRaftTransferLeadership(kraftMultiRaft *mr, kraftGroupId groupId,
                                 kraftReplicaId targetReplica) {
    kraftTransferStatus refusal = KRAFT_TRANSFER_STATUS_NO_GROUP;
    kraftState *raft = NULL;
    kraftGroup *group = transferResolveGroup_(mr, groupId, &raft, &refusal);
    if (!group) {
        return refusal;
    }

    /* THE HOLD SPANS THE RESOLVE AND THE HAND-OFF: the Begin below runs
     * with the resolved `kraftNode *` still in hand.  Inside the bracket
     * the node is HELD rather than freed. */
    KRAFT_NODE_READERS_HOLD(raft);

    kraftNode *target = NULL;
    if (!transferResolveGroupTarget(group, raft, targetReplica, &target,
                                    &refusal)) {
        return refusal;
    }

    /* Invoke the base transfer-leadership API.  The state machine
     * (kraftTransferLeadershipBegin → CATCHING_UP → TimeoutNow →
     * step-down) lives in leadershipTransfer.c and runs on subsequent
     * heartbeat ticks.  Begin's status passes through verbatim:
     * _OK = initiated; _ALREADY_IN_PROGRESS = a transfer (possibly for
     * a different target) is already in motion; _NOT_LEADER /
     * _TARGET_NOT_FOUND = refused. */
    return kraftTransferLeadershipBegin(raft, target, NULL);
}

kraftTransferStatus
kraftMultiRaftTransferLeadershipTry(kraftMultiRaft *mr, kraftGroupId groupId,
                                    kraftReplicaId targetReplica,
                                    kraftMultiRaftTransferHandle *out) {
    if (out) {
        *out = (kraftMultiRaftTransferHandle){0};
    }

    kraftTransferStatus refusal = KRAFT_TRANSFER_STATUS_NO_GROUP;
    kraftState *raft = NULL;
    kraftGroup *group = transferResolveGroup_(mr, groupId, &raft, &refusal);
    if (!group) {
        return refusal;
    }

    /* The same bracket the handle-less form takes, and for the same
     * reason: the resolved node is dereferenced inside the Begin
     * below, so the hold spans the resolve and the hand-off. */
    KRAFT_NODE_READERS_HOLD(raft);

    kraftNode *target = NULL;
    if (!transferResolveGroupTarget(group, raft, targetReplica, &target,
                                    &refusal)) {
        return refusal;
    }

    /* THE ONE STATEMENT THIS FORM DIFFERS IN.  Every pre-Begin gate
     * above ran identically; what changes is that the Begin hands back
     * the episode handle.  Begin mints no index, opens no log
     * transaction and reads no frontier, so a refused Begin leaves the
     * group exactly as it found it. */
    const kraftTransferStatus status =
        kraftTransferLeadershipBegin(raft, target, out ? &out->transfer : NULL);

    if (out && out->transfer.active) {
        /* The episode is real, so name the route back to it.  Written
         * only on the arming statuses, because kraft leaves the handle
         * inactive everywhere else and a group id on a dead handle
         * would be a route to nothing. */
        out->groupId = groupId;
        out->targetReplica = targetReplica;
    }

    return status;
}

kraftTransferStatus
kraftMultiRaftTransferLeadershipPoll(kraftMultiRaft *mr,
                                     kraftMultiRaftTransferHandle *h) {
    if (!h || !h->transfer.active) {
        /* A handle naming no episode.  Delegated rather than answered
         * here so the inactive-handle rail keeps exactly ONE producer —
         * a second one would make "how many callers misused the handle
         * discipline" two numbers that have to be added up. */
        return kraftTransferLeadershipPoll(h ? &h->transfer : NULL);
    }

    /* ROUTE BY THE GROUP, then ask.  The manager is the only thing that
     * knows whether the state this episode was armed on is still the
     * one that group answers for. */
    kraftGroup *group = kraftMultiRaftGetGroup(mr, h->groupId);
    kraftState *const raft = kraftGroupRaft(group);
    if (!raft || raft != h->transfer.state) {
        /* The route is gone: the group was removed, its raft detached,
         * or a different state re-attached under the same id.  Released
         * rather than reported IN_PROGRESS — no later poll through this
         * manager can reach the episode, so a caller told "still going"
         * would park on an outcome nobody will ever deliver.  Kept OFF
         * the superseded rail: that rail means "a caller held a handle
         * across an EPISODE boundary", which a group re-attach is
         * not. */
        *h = (kraftMultiRaftTransferHandle){0};
        return KRAFT_TRANSFER_STATUS_NO_GROUP;
    }

    const kraftTransferStatus answer =
        kraftTransferLeadershipPoll(&h->transfer);

    if (!h->transfer.active) {
        /* kraft consumed the handle (a terminal, or a superseded
         * episode), so the route goes with it: "inactive" and "names no
         * route" are ONE state here, and a stale group id left on a
         * consumed handle is the kind of half-cleared value a later
         * reader mistakes for a live one. */
        h->groupId = 0;
        h->targetReplica = 0;
    }

    return answer;
}

void kraftMultiRaftTransferLeadershipAbandon(kraftMultiRaftTransferHandle *h) {
    if (!h) {
        return;
    }

    /* The episode half is cleared by its own owner; only the route is
     * this file's to drop. */
    kraftTransferLeadershipAbandon(&h->transfer);
    h->groupId = 0;
    h->targetReplica = 0;
}

/* =========================================================================
 * Load Balancing
 * ========================================================================= */

/* THE HOOKED PASS: the embedder's leadership target hook is the decision
 * for every group this node leads, and nothing else is.
 *
 * NO SHARE ARITHMETIC.  The descriptor pass below decides HOW MANY to
 * shed from a share it derives from `descriptor.replicas[]` — a boot
 * roster the embedder's placement never reads — and WHICH from the same
 * roster.  With a hook installed the embedder answers WHICH per group,
 * and a count taken beside it would be a second answer to the one
 * decision that can disagree with the first: a shut gate starves groups
 * the embedder would move, a budget stops the walk at an order-dependent
 * point.  So the pass walks every group, asks the hook once for each one
 * this node leads, and does what the answer says:
 *
 *   false                  -> groupsNoTarget  (the embedder named nobody)
 *   true, target == self   -> groupsPlaced    (this node is the group's
 *                                              placed leader; nothing to
 *                                              do, and NOT "no target")
 *   true, another replica  -> the Begin, through the embedder's begin leg
 *                             when installed (else the inline Try):
 *                             OK -> transfersInitiated, NOT_ASKED ->
 *                             groupsNotAsked
 *
 * `groupsLed` is the number of groups the walk found led — counted in
 * the walk, through the one predicate, so every group in it is charged
 * exactly once above whenever the Begin can only answer OK or NOT_ASKED
 * (an embedder's leg); the inline Try's other statuses (REDRIVEN,
 * ALREADY_IN_PROGRESS, a named refusal) are charged to no bucket.  It is
 * published to mr->groupsAsLeader exactly as the descriptor pass
 * publishes its count.  `uniqueNodes` and `targetPerNode` stay zero: no
 * share exists on this path, and a zero there is not a reading. */
static void multiRaftRebalanceAsHook(kraftMultiRaft *mr,
                                     kraftRebalanceVerdict *out_verdict) {
    uint32_t led = 0;
    for (uint32_t i = 0; i < mr->groupCount; i++) {
        kraftGroup *group = mr->groups[i];
        if (!multiRaftGroupLedBySelf(group)) {
            continue;
        }
        led++;
        /* A REFUSAL IS A READING, not silence, and it arrives as `false`,
         * NEVER as a reserved id — 0 is a legal replica id here (the
         * simulator numbers nodes from 0), so `target` is meaningful
         * only when the hook returned true. */
        kraftReplicaId target = 0;
        const bool answered = mr->leadershipTargetCb(
            mr->leadershipTargetCtx, group->descriptor.groupId, &target);
        if (!answered) {
            if (out_verdict) {
                out_verdict->groupsNoTarget++;
            }
            continue;
        }
        if (target == mr->localNodeId) {
            /* PLACED: the embedder says this node should lead the group,
             * and it does.  Kraft would refuse it as a self-transfer
             * anyway; it is counted as what it is. */
            if (out_verdict) {
                out_verdict->groupsPlaced++;
            }
            continue;
        }
        /* THE BEGIN IS THE STATE'S, NOT THIS PASS'S.  The pass runs on
         * its CALLER's thread (an embedder's verb worker), which is not
         * the thread that owns the group's state, so when the embedder
         * installed a begin leg the Begin is handed to it — the leg
         * carries it to the state's owner and answers whether the
         * hand-off was taken.  The inline Try is the no-leg shape,
         * correct only where the caller owns every state. */
        const kraftTransferStatus ts =
            mr->leadershipBeginCb
                ? mr->leadershipBeginCb(mr->leadershipTargetCtx,
                                        group->descriptor.groupId, target)
                : kraftMultiRaftTransferLeadershipTry(
                      mr, group->descriptor.groupId, target, NULL);
        if (mr->leadershipTargetResultCb) {
            /* THE RESULT LEG, so this funnel reaches the embedder's one
             * handoff accounting site like every other one.  Called for
             * EVERY status — the embedder classifies; this loop does
             * not. */
            mr->leadershipTargetResultCb(mr->leadershipTargetCtx,
                                         group->descriptor.groupId, target, ts);
        }
        if (ts == KRAFT_TRANSFER_STATUS_OK) {
            mr->rebalanceTransfersInitiated++;
            if (out_verdict) {
                out_verdict->transfersInitiated++;
            }
        } else if (ts == KRAFT_TRANSFER_STATUS_NOT_ASKED) {
            /* CHARGE THE GROUP: the Begin was never asked of its state,
             * so the decline is a fact about the group, never about the
             * candidate. */
            if (out_verdict) {
                out_verdict->groupsNotAsked++;
            }
        }
    }
    mr->groupsAsLeader = led;
    if (out_verdict) {
        out_verdict->groupsLed = led;
    }
}

void kraftMultiRaftRebalance(kraftMultiRaft *mr,
                             kraftRebalanceVerdict *out_verdict) {
    if (out_verdict) {
        memset(out_verdict, 0, sizeof(*out_verdict));
    }
    if (!mr) {
        return;
    }
    if (out_verdict) {
        out_verdict->loadBalancingEnabled = mr->config.enableLoadBalancing;
        out_verdict->groupsExamined = mr->groupCount;
    }
    if (!mr->config.enableLoadBalancing) {
        return;
    }

    uint32_t totalGroups = mr->groupCount;
    if (totalGroups == 0) {
        return;
    }

    /* AN EMBEDDER'S HOOK IS THE DECISION: no share is computed. */
    if (mr->leadershipTargetCb) {
        multiRaftRebalanceAsHook(mr, out_verdict);
        return;
    }

    /* THE DESCRIPTOR PASS (no hook): if we lead too many groups by the
     * descriptor roster's share, transfer some away. */

    /* Distinct replica ids across all groups — heap-grown, no cap. */
    uint64_t *uniqueNodes = NULL;
    uint32_t nodeCount = 0;
    uint32_t nodeCap = 0;

    for (uint32_t i = 0; i < mr->groupCount; i++) {
        kraftGroup *group = mr->groups[i];
        if (!group) {
            continue;
        }

        for (uint32_t j = 0; j < group->descriptor.replicaCount; j++) {
            uint64_t nodeId = group->descriptor.replicas[j];
            bool found = false;
            for (uint32_t k = 0; k < nodeCount; k++) {
                if (uniqueNodes[k] == nodeId) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (nodeCount == nodeCap) {
                    const uint32_t newCap = nodeCap ? nodeCap * 2 : 8;
                    uint64_t *fresh =
                        zrealloc(uniqueNodes, newCap * sizeof(*uniqueNodes));
                    if (!fresh) {
                        /* Allocation failure: report what was counted
                         * so far and stop — a partial pass is safe
                         * (the caller's next pass retries). */
                        if (out_verdict) {
                            out_verdict->uniqueNodes = nodeCount;
                        }
                        zfree(uniqueNodes);
                        return;
                    }
                    uniqueNodes = fresh;
                    nodeCap = newCap;
                }
                uniqueNodes[nodeCount++] = nodeId;
            }
        }
    }

    if (out_verdict) {
        out_verdict->uniqueNodes = nodeCount;
    }
    if (nodeCount == 0) {
        zfree(uniqueNodes);
        return;
    }

    /* Target leaders per node */
    uint32_t targetPerNode = mr->config.targetLeadersPerNode;
    if (targetPerNode == 0) {
        targetPerNode = (totalGroups + nodeCount - 1) / nodeCount;
    }

    /* THE LED COUNT, DERIVED HERE, FROM THE ROLES THE WALK BELOW READS.
     *
     * It was once loaded from `mr->groupsAsLeader`, whose only writer was
     * a periodic manager tick (since removed).  An embedder that drives its
     * groups' rafts itself never called that tick, so the field held
     * kraftMultiRaftInit's memset zero for the life of the process and this
     * gate never opened:
     * the pass returned before reaching a single group and answered with
     * the same zeros a balanced node answers with.  A gate must read its
     * level where that level is TRUE, so the pass counts what it is about
     * to walk — and PUBLISHES the count, which is what makes the field a
     * reading of this decision rather than an input to it. */
    const uint32_t groupsLed = multiRaftCountGroupsLed(mr);
    mr->groupsAsLeader = groupsLed;

    /* STATED WHETHER OR NOT THE GATE OPENS.  A pass that sheds nothing
     * because it is within its share and a pass that walked every led
     * group and found none eligible report the same two zeros without
     * this pair. */
    if (out_verdict) {
        out_verdict->groupsLed = groupsLed;
        out_verdict->targetPerNode = targetPerNode;
    }

    /* If we're leading too many, transfer some.
     *
     * The transfer is REAL (kraftMultiRaftTransferLeadership → Begin →
     * catch-up → TimeoutNow), and it completes ASYNCHRONOUSLY — so
     * nothing is decremented at INITIATION.  The inline decrement that
     * used to sit here reported work that had not happened (the transfer
     * call itself was commented out, and even a real initiation can be
     * refused, time out, or land after this pass); a completed transfer
     * is observed the only way it can be, by the NEXT pass's recount
     * above.  The pass is instead bounded by an explicit initiation
     * budget — exactly the excess it is trying to shed — which is what
     * the decrement used to (dishonestly) provide. */
    if (groupsLed > targetPerNode + 1) {
        uint64_t budget = groupsLed - targetPerNode;
        for (uint32_t i = 0; i < mr->groupCount && budget > 0; i++) {
            kraftGroup *group = mr->groups[i];
            if (!multiRaftGroupLedBySelf(group)) {
                continue;
            }

            /* Try each non-self replica until one is accepted.  The
             * group-scoped call validates the target against the LIVE
             * voter set (descriptors can predate membership changes),
             * so a stale descriptor entry fails with its own named
             * status and the next replica is tried, rather than the
             * descriptor being trusted blind.
             *
             * THE FAST PATH, reached only when no embedder hook is
             * installed: unchanged, so this library's own arms and any
             * embedder that delegates nothing behave exactly as
             * before. */
            for (uint32_t j = 0; j < group->descriptor.replicaCount; j++) {
                if (group->descriptor.replicas[j] == mr->localNodeId) {
                    continue;
                }
                const kraftTransferStatus ts =
                    kraftMultiRaftTransferLeadershipTry(
                        mr, group->descriptor.groupId,
                        group->descriptor.replicas[j], NULL);
                if (ts == KRAFT_TRANSFER_STATUS_OK) {
                    mr->rebalanceTransfersInitiated++;
                    if (out_verdict) {
                        out_verdict->transfersInitiated++;
                    }
                    budget--;
                    break; /* one transfer per group */
                }
                /* Named refusal (not caught up / not in group /
                 * unresolvable / already in progress): try the next
                 * replica; the group stays led by us until a later
                 * pass. */
            }
        }
    }
    zfree(uniqueNodes);
}

/* =========================================================================
 * Query Functions
 * ========================================================================= */

uint32_t kraftMultiRaftGroupCount(const kraftMultiRaft *mr) {
    return mr ? mr->groupCount : 0;
}

uint32_t kraftMultiRaftGetGroupIds(const kraftMultiRaft *mr,
                                   kraftGroupId *groupIds, uint32_t maxGroups) {
    if (!mr || !groupIds || maxGroups == 0) {
        return 0;
    }

    uint32_t count = 0;
    for (uint32_t i = 0; i < mr->groupCount && count < maxGroups; i++) {
        if (mr->groups[i]) {
            groupIds[count++] = mr->groups[i]->descriptor.groupId;
        }
    }

    return count;
}

/* =========================================================================
 * Callbacks
 * ========================================================================= */

/* STORED IN THE STRUCT, never in a file static: with two managers alive
 * in one process — which the unit runner builds routinely — one
 * manager's hook would be read by the other's rebalance pass, and a
 * leadership placement function answering about the wrong manager's
 * groups is worse than no function at all. */
void kraftMultiRaftSetLeadershipTargetHook(
    kraftMultiRaft *mr, kraftMultiRaftLeadershipTargetCb target,
    kraftMultiRaftLeadershipTargetResultCb result,
    kraftMultiRaftLeadershipBeginCb begin, void *ctx) {
    if (!mr) {
        return;
    }
    mr->leadershipTargetCb = target;
    mr->leadershipTargetResultCb = result;
    mr->leadershipBeginCb = begin;
    mr->leadershipTargetCtx = ctx;
}
