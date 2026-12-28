#include "kraft.h"
#include "leadershipTransfer.h"
#include "readIndex.h"
#include "rpc.h"
#include "rpcLeader.h"

/* The allocator the objects below are minted from and released to.
 * Named here rather than inherited through kraft.h's flex include,
 * because the pairing is the point: an embedder holds these same
 * pointers (the loopy adapter releases a kraftNode and its kraftClient
 * itself) and reaches them through this configuration, so both ends of
 * every pair must name one allocator.  multiRaft.c states it the same
 * way. */
#include "../deps/datakit/src/datakit.h"
#include "../deps/datakit/src/timeUtil.h"

#include <errno.h> /* EBUSY — the ONLY trylock errno that means "held" */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Per-file debug macro.  Default off; flip to 1 to trace membership-
 * change accept/reject reasons.  Per `feedback_no_scattered_debug_in_deps`
 * — never use ad-hoc fprintf in deps/. */
#ifndef KRAFT_C_DEBUG
#define KRAFT_C_DEBUG 0
#endif
#if KRAFT_C_DEBUG
#define KC_LOG(fmt, ...) fprintf(stderr, "[kraft-c] " fmt "\n", ##__VA_ARGS__)
#else
#define KC_LOG(...) ((void)0)
#endif

/* ONE RULE FOR THE TWO MEMBERSHIP SCALARS EVERY THREAD CLASS READS —
 * the configuration epoch and the joint phase.
 *
 * Both are part of the membership object, so both are written
 * only inside a section (INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION)
 * and republished with it.  Their readers split into exactly two kinds
 * and the accessors below serve both from ONE body rather than from two
 * spellings:
 *
 *   INSIDE THE SECTION — a mutator asking what it is about to change,
 *   or what it changed.  The published view is one mutation behind by
 *   construction there (it is republished at the outermost End), so the
 *   only correct answer is the LIVE field, and this thread is its
 *   writer, so reading it is ordered.  `configUndoRecord`'s
 *   `priorViewEpoch` is this case, and answering it from the view would
 *   record the epoch before the PREVIOUS mutation.
 *
 *   OUTSIDE IT — a walker on any thread.  The live fields are being
 *   written by another thread with no ordering it shares, so it reads
 *   the published view.
 *
 * The predicate is `kraftMembershipSectionHeldBySelf`, i.e. THREAD
 * IDENTITY, so the split is decided by a fact rather than by a class
 * test or by the caller remembering which accessor to spell. */
static bool kraftViewScalarsFromLiveFields_(const kraftState *state) {
    return kraftMembershipSectionHeldBySelf(state);
}

kraftViewConfigEpoch kraftStateViewConfigEpoch(const kraftState *state) {
    if (!state) {
        return (kraftViewConfigEpoch){0};
    }
    if (kraftViewScalarsFromLiveFields_(state)) {
        return (kraftViewConfigEpoch){.term = state->viewConfigEpochTerm,
                                      .index = state->viewConfigEpochIndex};
    }

    KRAFT_MEMBERSHIP_HOLD(hold, (kraftState *)state);
    if (!hold.view) {
        /* No section has completed on this state: nothing else is
         * running against it either, so the live fields are the only
         * answer there is and reading them is ordered by that. */
        return (kraftViewConfigEpoch){.term = state->viewConfigEpochTerm,
                                      .index = state->viewConfigEpochIndex};
    }
    return (kraftViewConfigEpoch){.term = hold.view->viewConfigEpochTerm,
                                  .index = hold.view->viewConfigEpochIndex};
}

uint64_t kraftStateViewConfigEpochDigest(const kraftState *state) {
    return state ? state->viewConfigEpochDigest : 0;
}

uint64_t kraftMembershipGeneration(const kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return 0;
    }
    /* Cast for the atomic accessor, which takes a non-const pointer —
     * the same shape `kraftStateNodeReadersDepth` uses for the same
     * reason.  Nothing is written. */
    return atomic_load_explicit(&((kraftState *)state)->membershipGeneration,
                                memory_order_acquire);
}

bool kraftStateJointOpenPublished(kraftState *state) {
    if (!state) {
        return false;
    }
    if (kraftViewScalarsFromLiveFields_(state)) {
        return kraftOperatingUnderJointConsensusAny(state);
    }

    /* THE PAIR, AS ONE READ.  The END arm writes `startIndex = 0;
     * endIndex = idx;`, so two field loads can observe the first store
     * and not the second and answer FALSE inside an open END phase.
     * Both indices are published together in one view, so one acquire
     * load answers coherently and the tear is gone by construction —
     * the same argument kraftSubmitMembershipChange's admission gate
     * makes, stated once here for every off-thread caller. */
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    if (!hold.view) {
        return kraftOperatingUnderJointConsensusAny(state);
    }
    return hold.view->jointStartIndex != 0 || hold.view->jointEndIndex != 0;
}

/* CALLER MUST HOLD THE MEMBERSHIP SECTION of the state these
 * `kraftNodes` belong to.  This function takes a `kraftNodes *` and not
 * a `kraftState *`, so it cannot open the section itself and cannot
 * name the state it would assert against — the self seed (through
 * kraftNodeForceVerify), the configuration undo's re-seats and the
 * fold's seat of every member a configuration entry names
 * (kraftRpcConfigSeatEntry, rpc.c) all bracket it. */
bool kraftNodeSeat(kraftNodes *nodes, kraftNode *node, kraftMemberRole role) {
    const vecError err = vecPtrPushUnique(nodes->nodes, node);
    if (err != VEC_OK && err != VEC_ERROR_EXISTS) {
        D("CRITICAL: Failed to seat node in run %d: error=%d", (int)nodes->run,
          err);
        return false;
    }
    /* THE ROLE IS THE ENTRY'S, EVERY TIME: a node already in the run
     * (an unchanged member re-listed by a round) takes the role the
     * new entry gives it, which is how a promotion round moves a
     * learner to voter without a second object. */
    node->role[nodes->run] = role;
    return true;
}

bool kraftNodeSeatRecord(kraftNodes *nodes, kraftNode *node,
                         const kraftMemberRecord *record) {
    if (!kraftNodeSeat(nodes, node, record->role)) {
        return false;
    }
    if (record->endpoint[0] != '\0') {
        memcpy(node->endpoint, record->endpoint, sizeof(node->endpoint));
        node->endpoint[sizeof(node->endpoint) - 1] = '\0';
    }
    return true;
}

bool kraftNodeForceVerify(kraftNodes *nodes, kraftNode *node) {
    /* Add node to verified list, as a voter.  The seat's result is the
     * return: a failed push leaves the node in no run, and the caller
     * must be able to see that. */
    if (!kraftNodeSeat(nodes, node, KRAFT_MEMBER_VOTER)) {
        assert(NULL && "Failed to add node to verified list");
        return false;
    }
    node->status = KRAFT_NODE_VERIFIED;
    /* A NEWLY ADMITTED VOTER CARRIES NO BALLOT.  This is THE funnel
     * that seats a voter by construction rather than by a configuration
     * record (the self seed reaches it, and so do the test harnesses'
     * seats), and a peer that left a voter set and came back
     * would otherwise carry a ballot from its earlier stint into a
     * round at the same term — a slot the fold would credit for a round
     * this peer never answered.  Zeroed here rather than at the
     * fold, because "admitted" is the edge the staleness belongs to
     * (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER, kraft.h). */
    kraftNodeBallotStore(node, /*preVote=*/true, 0);
    kraftNodeBallotStore(node, /*preVote=*/false, 0);
    D("After grow to VERIFIED, now we have %" PRIu32 " nodes (added %p)",
      vecPtrCount(nodes->nodes), (void *)node);
    return true;
}

/* Live-object counts, the unit runner's leak baseline (kraft.h). */
static _Atomic uint64_t g_kraft_node_live_total = 0;
static _Atomic uint64_t g_kraft_client_live_total = 0;
static _Atomic uint64_t g_kraft_client_shared_total = 0;

uint64_t kraftNodeLiveTotal(void) {
    return atomic_load_explicit(&g_kraft_node_live_total, memory_order_relaxed);
}

uint64_t kraftClientLiveTotal(void) {
    return atomic_load_explicit(&g_kraft_client_live_total,
                                memory_order_relaxed);
}

uint64_t kraftNodeReleaseClientSharedTotal(void) {
    return atomic_load_explicit(&g_kraft_client_shared_total,
                                memory_order_relaxed);
}

/* THE RECORD STINT'S ONE COUNTER (leaderData.stint): process-wide and
 * monotone, so no two stints of any object in this process share a value
 * and 0 is never minted.  RELAXED: the value is an identity; the minting
 * caller publishes it into the object with release. */
static _Atomic uint64_t g_kraft_peer_stint = 0;

uint64_t kraftPeerStintMint(void) {
    return atomic_fetch_add_explicit(&g_kraft_peer_stint, 1,
                                     memory_order_relaxed) +
           1u;
}

kraftNode *kraftNodeNew(kraftClient *client) {
    kraftNode *node = zcalloc(1, sizeof(*node));
    /* "When servers start up, they begin as followers."  RELAXED: the
     * node is not reachable from any other thread until the caller
     * publishes it into a membership vec, and that publication carries
     * the edge. */
    atomic_store_explicit(&node->consensus.role, KRAFT_FOLLOWER,
                          memory_order_relaxed);
    /* The ballot slots: zero (no ballot), from the allocation above. */
    /* THE OBJECT'S FIRST RECORD STINT (leaderData.stint): RELEASE, though
     * no other thread reaches the node before the caller publishes it. */
    atomic_store_explicit(&node->consensus.leaderData.stint,
                          kraftPeerStintMint(), memory_order_release);
    node->client = client;
    /* THE SINGLE-OWNER CLAIM.  A client constructed
     * into a second node is REFUSED ownership — counted on the
     * client-shared rail and asserted — so it is freed by its first owner
     * only and can never be freed twice.  Product constructors mint a
     * fresh client per node, so the claim always succeeds there. */
    if (client &&
        atomic_exchange_explicit(&client->owned, true, memory_order_acq_rel)) {
        atomic_fetch_add_explicit(&g_kraft_client_shared_total, 1,
                                  memory_order_relaxed);
        assert(!"a kraftClient may be constructed into only ONE node");
        node->ownedClient = NULL;
    } else {
        node->ownedClient = client;
    }
    atomic_fetch_add_explicit(&g_kraft_node_live_total, 1,
                              memory_order_relaxed);
    D("NEW NODE IS: %p", (void *)node);
    return node;
}

kraftNode *kraftNodeAllocateSelf(kraftClusterId clusterId, kraftNodeId nodeId) {
    kraftNode *node = kraftNodeNew(NULL);
    node->clusterId = clusterId;
    node->isOurself = true;
    node->nodeId = nodeId;
    /* runId == nodeId: candidate identity must be STABLE across
     * restarts (standard Raft candidateId semantics — a restarted
     * candidate re-requesting its own vote in the same term must
     * match the voter's persisted votedFor).  EVERY constructor writes
     * runId == nodeId — this seed, an embedder's peer registrations, the
     * harness's seats and adoptions — and every in-tree sender fills the
     * wire runId from self, so a runId IS a node id under another name.
     * A boot-unique runId on
     * self was the deviation: it made a restarted candidate look like
     * a DIFFERENT candidate, refusing legal re-votes, and it was the
     * last identity domain outside the one-node-one-identity model. */
    node->runId = nodeId;
    return node;
}

kraftClient *kraftClientNew(kraftState *state, void *stream) {
    (void)state;
    kraftClient *client = zcalloc(1, sizeof(*client));
    client->stream = stream;
    atomic_fetch_add_explicit(&g_kraft_client_live_total, 1,
                              memory_order_relaxed);
    return client;
}

void kraftClientFree(kraftClient *client) {
    if (!client) {
        return;
    }
    /* The PDU accumulator is released by the module that grows it:
     * protoKitBufferRelease is the only free of that storage, so this file
     * never names its allocator. */
    protoKitBufferRelease(&client->buf);
    zfree(client);
    atomic_fetch_sub_explicit(&g_kraft_client_live_total, 1,
                              memory_order_relaxed);
}

/* dumb foreach callback */
static void zeroClient(void *element, void *client) {
    kraftNode *node = element;

    if (node && node->client == client) {
        node->client = NULL;
    }
}

/* Detach `node` from state->leader and every membership vec.  Shared by
 * kraftNodeFree (immediate free) and kraftStateDeferNodeFree (parked
 * free) so the removal semantics are byte-identical either way.
 *
 * THIS IS THE MEMBERSHIP VEC'S ONE OUT-OF-CONTRACT MUTATION, and it is
 * stated here rather than inherited.  vec.h's threading contract makes
 * APPEND/READ the lock-free pair — a walker that counts an element is
 * guaranteed to see it — and puts every operation that rewrites
 * ALREADY-PUBLISHED slots (remove, insert, set, clear) in the
 * owner-only class: "serialize them against your walkers, or quiesce
 * the walkers first".  The removals below are exactly that class, they
 * run on the thread that drives the shrink (the embedder's tick for the
 * operator recovery verb, the boot thread for the post-reconstruction
 * subtraction), and the membership vecs are walked unlocked from other
 * threads at the same time.
 *
 * THREE PROPERTIES BOUND IT, and all three are load-bearing:
 *
 *   1. vec publishes the SHRINK before the shift that implements it, so
 *      a walker mid-removal reads a STALE IN-BOUNDS slot — never a
 *      duplicate, never past the end.
 *   2. The stale slot it may read is the node being removed, and on
 *      every LIVE removal path that node outlives the walk: the shrink
 *      driver parks it in the graveyard for a grace window instead of
 *      freeing it.  The immediate-free form (kraftNodeFree) is reachable
 *      only for a node that was never published — the two embedder call
 *      sites are failed-push cleanups — and for teardown, where no
 *      walker exists.
 *   3. Every walker in the tree already tolerates a missing or repeated
 *      element: they filter on the identity they are looking for and
 *      treat an absent one as absent.
 *
 * MUTATOR-VERSUS-MUTATOR SERIALIZATION, which this docblock used to
 * name as missing, IS NOW IN FORCE and is not sited here — it is sited
 * at every mutator, this one included.  The section this function opens
 * (kraftMembershipMutateBegin, below) is the same section the
 * config-rollback and reconstruct paths in rpc.c take around their own
 * clears and rebuilds, and the same one the embedder's registration,
 * pre-admission and connect-outbound pushes take: EVERY mutator, and
 * NO walker.  See kraft.h,
 * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION, for why a LEAF lock
 * escapes the threading matrix's option-A rejection and for the
 * declared lock order.  The three properties above still bound what a
 * WALKER may observe, because walkers still do not take the lock: they
 * read the published view, or — where they need the live node — they
 * tolerate a missing or repeated element exactly as before.
 *
 * The zeroClient sweeps below write THROUGH published elements for the
 * same reason and under the same terms: they touch only nodes that
 * share the detached node's client pointer, which no live membership
 * set contains. */
/* Clear the leader field iff it names `node`.  Install and retire are
 * both acts of the state's owner, so nothing installs between the
 * compare and the store; the compare-exchange is kept as the one
 * spelling of "clear exactly `node` or nothing", and its release
 * publishes the clear to the off-owner readers of `leader`. */
static void kraftStateLeaderClearIf_(kraftState *state, kraftNode *node) {
    kraftNode *expected = node;
    (void)atomic_compare_exchange_strong_explicit(&state->leader, &expected,
                                                  NULL, memory_order_acq_rel,
                                                  memory_order_acquire);
}

/* THE STORED REFERENCES TO A NODE OUTSIDE THE MEMBERSHIP VECS, scrubbed
 * at both retire paths (the detach below and the departed-member release,
 * kraftStateRetireDepartedNode) by this ONE function, inside the caller's
 * membership section: `leader`, a standing transfer aimed at the node,
 * the undo journal's copied lists and the known-peers table.  After it a
 * parked node is reachable from no set the frame resolver reads
 * (kraftStateResolvePeerArm: OLD, NEW, the table), so no leader install
 * is ever handed one. */
static void kraftNodeScrubStoredRefs_(kraftState *state, kraftNode *node) {
    /* Iter 130 audit: state->leader may point at this node;
     * NULL it before free to prevent dangling pointer that
     * downstream readers (e.g., kraftMultiRaftGetLeader's
     * iter-126 foreign-leader path) would dereference as a
     * UAF.  state->leader is set on AppendEntries reception
     * (rpcFollower.c:64) and election win/loss
     * (rpcCandidate.c:37/195/465); free of the underlying
     * kraftNode without clearing the pointer would leave a
     * stale value.  Compares against `node` first so we
     * don't accidentally clear an unrelated leader pointer. */
    kraftStateLeaderClearIf_(state, node);
    /* THE TRANSFER RECORD IS THE THIRD STORED REFERENCE TO A NODE, and
     * it is keyed by IDENTITY rather than by address
     * (INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD), so this is a
     * SEMANTIC scrub and not a lifetime one: nothing here can dangle.
     * A transfer aimed at a node leaving the configuration can no
     * longer complete — Begin would refuse the same id
     * TARGET_NOT_FOUND — so it is retired NOW rather than at its
     * deadline, which is up to two election timeouts of a READY write
     * freeze spent on an election that cannot happen.
     *
     * DEFERRED: this runs inside a membership section, mid-mutation,
     * and the cancel is applied at the next drain (E20's deferral).
     *
     * THE READ OF targetId is a single-word comparison whose only
     * consequence is raising
     * an idempotent level, so a stale read can only cause a spurious
     * deferred cancel (harmless — the drain's transferCancelLocked
     * re-tests that a transfer is standing) or a missed one (harmless —
     * the resolve-by-id at every reader is the primary closure, and
     * this is the backstop).
     *
     * IT COUNTS NOTHING HERE.  The tally belongs to the TERMINAL, and
     * the terminal is stamped exactly once per episode at the single
     * freeze-accounting site (transferStampLastLocked), whose resolve
     * is what establishes "the id this episode names is no longer in
     * the configuration".  Counting at both sites would book one
     * episode twice — the same double-booking the expiry funnel exists
     * to prevent — and this backstop does not even decide the outcome:
     * it raises a request whose drain reaches that one stamp. */
    if (node->nodeId != 0 && state->transfer.targetId == node->nodeId) {
        kraftTransferLeadershipCancelDeferred(state);
    }
    /* The pending-config-transition undo journal keeps COPIED pointer
     * lists of pre-transition memberships; a record that outlived this
     * node would hand a freed pointer to the END's commit transition.
     * Scrubbed here so every removal path — immediate free
     * and graveyard-deferred alike — is covered by construction. */
    kraftRpcConfigUndoForgetNode(state, node);
    /* The known-peers table never names a parked or freed node. */
    if (state->knownPeers) {
        vecPtrRemoveValue(state->knownPeers, node);
    }
}

static void kraftNodeDetach(kraftState *state, kraftNode *node) {
    /* ONE SECTION FOR THE WHOLE DETACH.  A nested Begin on a thread
     * already inside its caller's section (a config undo's node release,
     * a joint END's departed-member release) joins it, so the view is
     * published once for the logical act rather than once per node. */
    kraftMembershipMutateBegin(state);
    kraftNodeScrubStoredRefs_(state, node);
    /* THE CLIENT IS ONE-TO-ONE WITH ITS NODE, and this is where that is
     * READ rather than assumed.  Every product constructor mints a fresh
     * client immediately before kraftNodeNew (the embedder's registration,
     * connect-outbound and pre-admission arms), and the only
     * other assignment is the self seed, whose node never passes through
     * here.  So the sweep below finds no OTHER node carrying this client;
     * one that does is counted on the client-shared rail, and the release
     * still frees only the owner's reference (`ownedClient`). */
    {
        vecPtr *sets[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
        for (size_t s = 0; node->client && s < 2; s++) {
            const uint32_t n = sets[s] ? vecPtrCount(sets[s]) : 0;
            for (uint32_t i = 0; i < n; i++) {
                void *raw = NULL;
                if (vecPtrGet(sets[s], i, &raw) != VEC_OK || !raw ||
                    raw == node) {
                    continue;
                }
                if (((kraftNode *)raw)->client == node->client) {
                    atomic_fetch_add_explicit(&g_kraft_client_shared_total, 1,
                                              memory_order_relaxed);
                }
            }
        }
    }
    /* Remove from both runs.  A node absent from a run is a no-op there. */
    D("FREEING NODE %p", (void *)node);
    /* If this node->client matches the client of any element in either
     * run, zero the client. */
    vecPtrForEach(NODES_OLD_NODES(state), zeroClient, node->client);
    vecPtrForEach(NODES_NEW_NODES(state), zeroClient, node->client);
    vecPtrRemoveValue(NODES_OLD_NODES(state), node);
    vecPtrRemoveValue(NODES_NEW_NODES(state), node);
    kraftMembershipMutateEnd(state);
}

/* Release a detached node's heap.  Interior buffer first, then client,
 * then the node.  Caller must have already kraftNodeDetach'd it. */
static void kraftNodeFreeMemory(kraftNode *node) {
    /* ONLY THE OWNER'S REFERENCE IS FREED.  `ownedClient` is set by
     * kraftNodeNew for the ONE node that claimed the client (the claim is
     * an atomic exchange, so two nodes can never both own it); `client`
     * is the routing handle a detach NULLs.  A client carried WITHOUT
     * ownership — the self seed's, a fixture's stack client, a refused
     * second construction — is never freed here: freeing a client this
     * node does not own is a double free, so an unowned client
     * is left to whoever owns it. */
    kraftClient *victim = node->ownedClient;
    if (node->ownedClient && node->client &&
        node->client != node->ownedClient) {
        atomic_fetch_add_explicit(&g_kraft_client_shared_total, 1,
                                  memory_order_relaxed);
    }
    kraftClientFree(victim);
    zfree(node);
    atomic_fetch_sub_explicit(&g_kraft_node_live_total, 1,
                              memory_order_relaxed);
}

/* ── THE ARENA'S PER-CARGO FUNCTIONS ──────────────────────────────────
 *
 * Two cargoes, two pairs, and nothing else about them differs: the
 * release conjunction, the driver, the gate and the HOLD terminal are
 * the substrate's and are shared (ownedState.h,
 * INV-OWNED-STATE-SINGLE-WRITER-GATED-READERS).  The DESCRIBE half is
 * what keeps the HOLD line naming its subject — a rail whose whole value
 * is that the line beside it says WHAT is being held. */
/* THE NODE CARGO'S OWN TALLIES.  The arena's totals count every row it
 * holds, and superseded membership VIEWS are rows too, so a reading
 * taken from them moves on a view generation's release as well as a
 * node's.  `cluster.kraft.node_release.{deferred,freed}_total` name
 * NODES, so they are counted here, at the node cargo's own retire and
 * release, and never read back from the arena. */
static _Atomic uint64_t g_kraft_node_release_deferred_total = 0;
static _Atomic uint64_t g_kraft_node_release_freed_total = 0;

static void kraftArenaNodeRelease_(void *cargo) {
    kraftNodeFreeMemory((kraftNode *)cargo);
    atomic_fetch_add_explicit(&g_kraft_node_release_freed_total, 1,
                              memory_order_relaxed);
}

static void kraftArenaNodeDescribe_(const void *cargo, const char **outLabel,
                                    uint64_t *outId) {
    *outLabel = "node";
    *outId = cargo ? (uint64_t)((const kraftNode *)cargo)->nodeId : 0;
}

static void kraftArenaViewRelease_(void *cargo) {
    zfree(cargo);
}

static void kraftArenaViewDescribe_(const void *cargo, const char **outLabel,
                                    uint64_t *outId) {
    *outLabel = "membership view generation";
    *outId = cargo ? ((const kraftMembershipView *)cargo)->generation : 0;
}

void kraftNodeFree(kraftState *state, kraftNode *node) {
    /* The immediate free is a door too: its ship ends before the object
     * goes. */
    kraftLeaderShipEndNode(state, node);
    kraftNodeDetach(state, node);
    kraftNodeFreeMemory(node);
}

/* THE RELEASE MECHANISM'S READINGS, process-wide.
 *
 * Process-wide rather than per-state because the mechanism is ONE: the
 * singleton and every per-group state retire into their own arena and
 * drain it on the same tick, and an operator asking "is this node
 * holding a released kraftNode" is asking about the node, not about a
 * group.  The embedder renders them under `cluster.kraft.node_release`.
 *
 * THE DEFERRED AND FREED TOTALS ARE KRAFT'S OWN NODE TALLIES, counted
 * at the node cargo's retire and release: the arena also holds
 * superseded membership views, so its totals move on a view release as
 * well as a node's and would make "no node was released inside this
 * window" unanswerable.  The reader-held, grace-held and never-left
 * readings stay the substrate's (they describe the drain, whatever the
 * cargo). */
uint64_t kraftNodeReleaseDeferredTotal(void) {
    return atomic_load_explicit(&g_kraft_node_release_deferred_total,
                                memory_order_relaxed);
}

uint64_t kraftNodeReleaseFreedTotal(void) {
    return atomic_load_explicit(&g_kraft_node_release_freed_total,
                                memory_order_relaxed);
}

uint64_t kraftNodeReleaseReaderHeldPassesTotal(void) {
    /* The substrate's "held past C1" counter; under READERS_ONLY C1 is
     * vacuous, so it counts every pass that declined a row for its
     * readers. */
    return ownedArenaGraceHeldTotal();
}

static _Atomic uint64_t g_kraft_node_lookup_outside_gate_total = 0;
static _Atomic bool g_kraft_node_lookup_outside_gate_named = false;
static _Atomic uint64_t g_kraft_node_double_park_refused_total = 0;

uint64_t kraftNodeReleaseLookupOutsideGateTotal(void) {
    return atomic_load_explicit(&g_kraft_node_lookup_outside_gate_total,
                                memory_order_relaxed);
}

uint64_t kraftNodeReleaseDoubleParkRefusedTotal(void) {
    return atomic_load_explicit(&g_kraft_node_double_park_refused_total,
                                memory_order_relaxed);
}

uint64_t kraftNodeReleaseHeldReadersNeverLeftTotal(void) {
    return ownedArenaHeldReadersNeverLeftTotal();
}

uint64_t kraftNodeReleaseLiveRows(void) {
    return ownedArenaLiveRows();
}

/* THE READER SCOPE — the arena's, addressed by STATE.
 *
 * The three bodies are one arena call each; the stamp-before-depth-load
 * order and the monotone-max publication live once, in the substrate.
 * They keep their own names and signatures because a state-addressed,
 * NULL-SAFE door is something the substrate cannot express: it takes an
 * arena pointer, and `&state->arena` on a NULL state is undefined, while
 * several callers deliberately bracket a state they may not have
 * resolved. */
void kraftStateNodeReadersEnter(kraftState *state) {
    if (!state) {
        return;
    }
    ownedArenaEnter(&state->arena);
}

void kraftStateNodeReadersExit(kraftState *state) {
    if (!state) {
        return;
    }
    ownedArenaExit(&state->arena);
}

uint32_t kraftStateNodeReadersDepth(const kraftState *state) {
    if (!state) {
        return 0;
    }
    return ownedArenaDepth(&((kraftState *)state)->arena);
}

/* THE ARENA'S HOLD REPORTER.  The substrate decides WHEN a row is held
 * and supplies every term of the line — the cargo's own label and
 * identity, the age, the live gate depth; kraft owns the words, the
 * logger and the rail the line names, because a message naming this
 * subsystem and a `cluster.kraft.*` STATS path is policy and cannot live
 * in datakit. */
static void kraftStateArenaNoteHold_(void *ctx, const char *arenaName,
                                     const char *label, uint64_t id,
                                     uint64_t ageUs, uint32_t depth) {
    (void)ctx;
    (void)arenaName;
    kraftLogLine("[KRAFT-NODE-RELEASE] HELD: %s %" PRIu64 " parked %" PRIu64
                 " us ago with its readers still in flight (gate depth %" PRIu32
                 ") — the row is HELD, never freed; "
                 "cluster.kraft.node_release.held_readers_never_left_total\n",
                 label, id, ageUs, depth);
}

/* THIS STATE'S ARENA DECLARATION.  The grace and the HOLD multiple are
 * kraft's own derivations — a bound on a WALK, and one election timeout
 * for the reader C2 exists for — so they are declared here and named
 * once at their definitions in kraft.h rather than living in a substrate
 * that owns no consensus argument.  The clock is kraft's; the reporter
 * is above.  ONE declaration for every state, because it carries no
 * per-state term. */
static const ownedArenaDecl kraftStateArenaDecl_ = {
    .name = "kraft.node_release",
    /* NO GRACE: the node arena opts into the readers-only rule.  Every
     * reader that is not the tick enters the gate before its lookup
     * (the rail below reads it), so the clock C1 used to
     * spend on the ungated readers has nothing left to discharge. */
    .graceUs = 0,
    .holdMultiple = 0,
    /* datakit's monotonic clock, not a state's: this declaration is
     * shared by every state, and under READERS_ONLY its clock only dates
     * rows for the held-readers report (ownedState.h) and decides no
     * release, so a state's installed virtual clock has nothing to move
     * here. */
    .nowUs = timeUtilMonotonicUs,
    .noteHold = kraftStateArenaNoteHold_,
    .noteCtx = NULL,
    .release = OWNED_RELEASE_READERS_ONLY,
    .reportHorizonUs = KRAFT_NODE_RELEASE_REPORT_THRESHOLD_FLOOR_US,
};

/* THE NODE RETIREMENT, shared by both halves of the funnel.  Called with
 * every owner's guard released and the node already unreachable from its
 * owner.
 *
 * OWNED_OOM_FREE, and it is DERIVED rather than chosen: a node the
 * caller has already detached is unreachable, so an immediate release on
 * the arena's growth-failure arm races only a walk that is bounded and
 * almost certainly finished — the pre-arena window, for one row.  A
 * SUPERSEDED VIEW takes the other arm at its own declaration
 * (OWNED_OOM_LEAK), because its readers hold it by pointer with no bound
 * short of the gate. */
/* THE PARK LATCH: true iff THIS call claimed the node's release.
 * IDEMPOTENT by construction — two retire paths can reach one node in
 * sequence (an embedder's retire through kraftStateDeferNodeFree and a
 * joint END's departed-member release, both acts of the state's owner),
 * and a second arena row for one cargo is a double free at the drain.
 * A plain owner field: every retire is an act of the state's owner. */
static bool kraftNodeReleaseClaim_(kraftNode *node) {
    if (node->parked) {
        atomic_fetch_add_explicit(&g_kraft_node_double_park_refused_total, 1,
                                  memory_order_relaxed);
        return false;
    }
    node->parked = true;
    return true;
}

/* The arena row, for a node whose latch THIS caller holds. */
/* A MEMBER'S RECORD LEAVES THE LEADER'S REACH BY ONE OF THREE DOORS: it is
 * retired here (every removal that parks the object: a detach, a joint
 * round's departed member, a release the known-peers table refused), it is
 * adopted by the known-peers table (kraftStateKnownPeerAdopt), or it is
 * freed at once (kraftNodeFree).  Past a door no reply retires its repair
 * slot and no walk of the replication sets reaches it, so AN INSTALL IN
 * ITS SLOT ENDS AT THE DOOR (kraftLeaderShipEndNode), in any of the slot's
 * states: a ship's payload is released there, once, whichever caller
 * removed the member. */
static void kraftStateGraveyardRetire_(kraftState *state, kraftNode *node) {
    kraftLeaderShipEndNode(state, node);
    atomic_fetch_add_explicit(&g_kraft_node_release_deferred_total, 1,
                              memory_order_relaxed);
    ownedArenaRetire(&state->arena, node, kraftArenaNodeRelease_,
                     kraftArenaNodeDescribe_, OWNED_OOM_FREE);
}

/* ====================================================================
 * The known-peers table
 * ==================================================================== */

static kraftNode *knownPeerFindLocked_(const kraftState *state,
                                       kraftNodeId nodeId, uint32_t *at) {
    const uint32_t n = state->knownPeers ? vecPtrCount(state->knownPeers) : 0;
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(state->knownPeers, i, &raw) == VEC_OK && raw &&
            ((kraftNode *)raw)->nodeId == nodeId) {
            if (at) {
                *at = i;
            }
            return (kraftNode *)raw;
        }
    }
    return NULL;
}

kraftNode *kraftStateKnownPeerFind(kraftState *state, kraftNodeId nodeId) {
    if (!state) {
        return NULL;
    }
    /* A lookup reads: it publishes no view and moves no generation. */
    kraftMembershipReadBegin(state);
    kraftNode *node = knownPeerFindLocked_(state, nodeId, NULL);
    kraftMembershipReadEnd(state);
    return node;
}

bool kraftStateKnownPeerAdopt(kraftState *state, kraftNode *node) {
    if (!state || !node || !state->knownPeers || node == state->self) {
        return false;
    }
    kraftMembershipMutateBegin(state);
    bool adopted = false;
    if (!knownPeerFindLocked_(state, node->nodeId, NULL) &&
        !vecPtrContains(NODES_OLD_NODES(state), node) &&
        !vecPtrContains(NODES_NEW_NODES(state), node)) {
        adopted = vecPtrPush(state->knownPeers, node) == VEC_OK;
    }
    kraftMembershipMutateEnd(state);
    if (adopted) {
        /* The table's door (kraftStateGraveyardRetire_): a record that
         * left the replication sets holds no install in its slot. */
        kraftLeaderShipEndNode(state, node);
    }
    return adopted;
}

kraftNode *kraftStateKnownPeerTake(kraftState *state, kraftNodeId nodeId) {
    if (!state || !state->knownPeers) {
        return NULL;
    }
    kraftMembershipMutateBegin(state);
    kraftNode *node = knownPeerFindLocked_(state, nodeId, NULL);
    if (node) {
        vecPtrRemoveValue(state->knownPeers, node);
    }
    kraftMembershipMutateEnd(state);
    return node;
}

uint32_t kraftStateKnownPeerCount(const kraftState *state) {
    return (state && state->knownPeers) ? vecPtrCount(state->knownPeers) : 0;
}

static kraftNode *peerInSetLocked_(vecPtr *set, kraftNodeId nodeId) {
    const uint32_t n = set ? vecPtrCount(set) : 0;
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(set, i, &raw) == VEC_OK && raw &&
            ((kraftNode *)raw)->nodeId == nodeId) {
            return (kraftNode *)raw;
        }
    }
    return NULL;
}

kraftNode *kraftStateResolvePeerArm(kraftState *state, kraftNodeId nodeId,
                                    kraftPeerArm *arm) {
    kraftPeerArm where = KRAFT_PEER_ARM_NONE;
    kraftNode *node = NULL;
    if (!state) {
        goto done;
    }
    if (state->self && state->self->nodeId == nodeId) {
        node = state->self;
        where = KRAFT_PEER_ARM_SELF;
        goto done;
    }
    /* A lookup reads: it publishes no view and moves no generation. */
    kraftMembershipReadBegin(state);
    if ((node = peerInSetLocked_(NODES_OLD_NODES(state), nodeId))) {
        where = KRAFT_PEER_ARM_OLD;
    } else if ((node = peerInSetLocked_(NODES_NEW_NODES(state), nodeId))) {
        where = KRAFT_PEER_ARM_NEW;
    } else if ((node = knownPeerFindLocked_(state, nodeId, NULL))) {
        where = KRAFT_PEER_ARM_KNOWN;
    }
    kraftMembershipReadEnd(state);
done:
    if (arm) {
        *arm = where;
    }
    return node;
}

kraftNode *kraftStateResolvePeer(kraftState *state, kraftNodeId nodeId) {
    return kraftStateResolvePeerArm(state, nodeId, NULL);
}

/* AN OPEN ROUND'S NEW KEEPS A VOTER UNTIL THE LOG CLOSES THE ROUND.
 * True when taking `node` out of NODES_NEW would leave an open round
 * (the joint window or its END phase) with no voter in C_new: `node` is
 * a voter of NEW and no other member of NEW is one.  It is the submit
 * judge's NO_VOTER rule (membershipIdentityJudge) read over the live
 * run: a C_new with no voter decides nothing, so the END's swap would
 * install a baseline that elects and commits nothing, and an emptied
 * NEW is the swap finalize refuses outright.  Only the log moves an
 * open round — its swap, a removal of its START or END, an overriding
 * whole fold — so the two public doors that take a member out of NEW
 * (kraftStateDeferNodeFree, kraftStateSelfUnseat) refuse on this. */
static bool membershipTakeLeavesOpenRoundNoVoter_(const kraftState *state,
                                                  const kraftNode *node) {
    kraftMembershipAssertInSection(state,
                                   "membershipTakeLeavesOpenRoundNoVoter_");
    if (!kraftOperatingUnderJointConsensusAny(state)) {
        return false;
    }
    vecPtr *const newRun = NODES_NEW_NODES(state);
    if (!newRun || !vecPtrContains(newRun, (void *)node) ||
        !kraftNodeIsVoterIn(node, KRAFT_RUN_NEW)) {
        return false;
    }
    const uint32_t count = vecPtrCount(newRun);
    for (uint32_t i = 0; i < count; i++) {
        void *raw = NULL;
        if (vecPtrGet(newRun, i, &raw) != VEC_OK || !raw || raw == node) {
            continue;
        }
        if (kraftNodeIsVoterIn((const kraftNode *)raw, KRAFT_RUN_NEW)) {
            return false;
        }
    }
    return true;
}

bool kraftStateDeferNodeFree(kraftState *state, kraftNode *node) {
    /* Detach immediately so no NEW walk can observe the node; park the
     * memory for a reader-keyed release.  A concurrent walk that
     * grabbed the node pointer BEFORE this detach keeps a VALID
     * pointer — the memory lives until the drain's conjunction is
     * satisfied (kraft.h, INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS). */
    /* THE REFUSAL, THE LATCH AND THE DETACH ARE ONE SECTION, so no state
     * stands between the test and the act it permits.  The test comes
     * first: a refused node is never latched, so it is never left marked
     * parked while it is still a member.
     *
     * THE LATCH BEFORE THE DETACH: the detach takes the node out of every
     * set a frame's sender is resolved from, so it is never installed as
     * leader again.  A node another retire path already latched is that
     * path's. */
    kraftMembershipMutateBegin(state);
    if (membershipTakeLeavesOpenRoundNoVoter_(state, node)) {
        const kraftRpcUniqueIndex start = state->jointConsensusStartIndex;
        const kraftRpcUniqueIndex end = state->jointConsensusEndIndex;
        kraftMembershipMutateEnd(state);
        kraftLogLine("[KRAFT-MEMBERSHIP] retire of node %" PRIu64
                     " REFUSED: it is the last voter of the configuration an "
                     "open round is installing (START %" PRIu64 ", END %" PRIu64
                     "); only the log closes that round — its END's commit, a "
                     "removal of it, or an overriding forced configuration\n",
                     (uint64_t)node->nodeId, (uint64_t)start, (uint64_t)end);
        return false;
    }
    if (!kraftNodeReleaseClaim_(node)) {
        kraftMembershipMutateEnd(state);
        return false;
    }
    kraftNodeDetach(state, node);
    kraftMembershipMutateEnd(state);
    kraftStateGraveyardRetire_(state, node);
    return true;
}

void kraftStateDrainNodeGraveyard(kraftState *state) {
    if (!state) {
        return;
    }
    /* THE DRAIN IS THE SUBSTRATE'S: one conjunction, every cargo, the
     * depth sampled once per pass inside the arena's own lock, and never
     * awaited (ownedState.h, clause 3).  What kraft supplies is the
     * declaration — the grace, the multiple, the clock, the HOLD line —
     * and the per-row release/describe pair the retirement stamped. */
    /* The HOLD report's horizon, re-derived from this state's
     * election maximum on the one thread that reads it. */
    state->arenaDecl.reportHorizonUs = kraftNodeReleaseReportHorizonUs(state);
    ownedArenaDrain(&state->arena);
}

bool kraftStateNoteVisible(kraftState *state, kraftRpcUniqueIndex index) {
    if (!state) {
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftStateNoteVisible");
    /* CAS-max: the owner is the one writer in the product, but the
     * runner notes from its own thread beside a ticking cluster, and a
     * monotone frontier costs nothing more than the loop.  The caller
     * learns whether THIS call raised it: a lost race or a lower index
     * is no advance, so no edge is owed for it. */
    kraftRpcUniqueIndex seen =
        atomic_load_explicit(&state->visibleIndex, memory_order_relaxed);
    while (seen < index) {
        if (atomic_compare_exchange_weak_explicit(&state->visibleIndex, &seen,
                                                  index, memory_order_release,
                                                  memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

/* THE RAIL IS ARMED BY A SERVING PROCESS ONLY (the persist init), so a
 * unit host — kraft's runner, the codec self-tests, which drive finders
 * on states they built on their own thread — is exempt BY CONSTRUCTION
 * rather than by a filter.  Unarmed, the door is one relaxed load. */
static _Atomic bool g_kraft_node_lookup_rail_armed = false;

void kraftNodeReleaseLookupRailArm(void) {
    atomic_store_explicit(&g_kraft_node_lookup_rail_armed, true,
                          memory_order_relaxed);
}

void kraftStateNodeLookupNoteGate(kraftState *state, const char *site) {
    if (!state ||
        !atomic_load_explicit(&g_kraft_node_lookup_rail_armed,
                              memory_order_relaxed) ||
        kraftStateNodeReadersDepth(state) != 0) {
        return;
    }
    atomic_fetch_add_explicit(&g_kraft_node_lookup_outside_gate_total, 1,
                              memory_order_relaxed);
    if (!atomic_exchange_explicit(&g_kraft_node_lookup_outside_gate_named, true,
                                  memory_order_relaxed)) {
        kraftLogLine("[KRAFT-NODE-RELEASE] a kraftNode lookup ran with NO "
                     "reader gate entered on its state (site %s): the "
                     "readers-only release does not discharge this reader, "
                     "so a node it resolves can be freed under it — "
                     "cluster.kraft.node_release.lookup_outside_gate_total "
                     "(named once)\n",
                     site ? site : "?");
    }
    /* A SERVING PROCESS WITH ASSERTIONS STOPS HERE: a lookup with no
     * hold is the use-after-free this release rule does not discharge,
     * and a sanitizer build should name the site rather than race it. */
    assert(!"kraftNode lookup outside the node-reader gate");
}

bool kraftLeaderIdSnapshot(kraftState *state, kraftNodeId *outId) {
    if (outId) {
        *outId = 0;
    }
    if (!state) {
        return false;
    }
    KRAFT_NODE_READERS_HOLD(state);
    const kraftNode *leader =
        kraftLeaderSnapshot(state, "kraftLeaderIdSnapshot");
    if (!leader) {
        return false;
    }
    if (outId) {
        *outId = leader->nodeId;
    }
    return true;
}

/* THE INSTALL: one release store, publishing the leader to its off-owner
 * readers (kraftLeaderIdSnapshot).  The argument is a frame's sender, and
 * a sender is resolved from OLD, NEW or the known-peers table
 * (kraftStateResolvePeerArm) or built fresh; both retire paths take a
 * node out of all three in the same section as its latch
 * (kraftNodeScrubStoredRefs_), and no retire runs between a frame's
 * resolve and its install.  So a parked node is never installed — stated
 * here, not counted.
 *
 * THE ONE STAMP EVERY LEADER-ACCEPTING FRAME TAKES — the follower's
 * AppendEntries (both stamps), the candidate's fold into it, and the
 * InstallSnapshot — each reached only with the frame's term at or above
 * this node's.  So it is where a forced electorate this node armed is
 * SUPERSEDED: another node leads at a term at or above this node's,
 * above the term the electorate was armed at, and its log stands
 * (kraftForcedIntentSupersede; rpc.h, kraftStateForceConfiguration). */
void kraftStateLeaderInstall(kraftState *state, kraftNode *node) {
    if (!state) {
        return;
    }
    assert(!node || !node->parked);
    atomic_store_explicit(&state->leader, node, memory_order_release);
    if (node && node != state->self) {
        kraftForcedIntentSupersede(state);
    }
}

uint64_t kraftNodeReleaseReportHorizonUs(const kraftState *state) {
    const uint64_t byElections =
        state ? KRAFT_NODE_RELEASE_REPORT_HORIZON_ELECTIONS *
                    (uint64_t)state->config.electionTimeoutMaxMs * 1000ULL
              : 0;
    return byElections > KRAFT_NODE_RELEASE_REPORT_THRESHOLD_FLOOR_US
               ? byElections
               : KRAFT_NODE_RELEASE_REPORT_THRESHOLD_FLOOR_US;
}

bool kraftStateRetireDepartedNode(kraftState *state, kraftNode *node) {
    if (!state || !node || node == state->self) {
        return false;
    }
    kraftMembershipMutateBegin(state);
    const bool published = vecPtrContains(NODES_OLD_NODES(state), node) ||
                           vecPtrContains(NODES_NEW_NODES(state), node);
    /* THE LATCH, then the scrub, in one section: a node another retire
     * path already latched (a survivor force-shrunk in the take-to-commit
     * gap) is left to that path. */
    const bool latched = !published && kraftNodeReleaseClaim_(node);
    if (latched) {
        /* The stored references a detach scrubs — `leader`, a transfer
         * aimed at it, the undo journal, the known-peers row — by the
         * detach's own function; the membership vecs are the one thing NOT
         * touched: the END already removed it from them. */
        kraftNodeScrubStoredRefs_(state, node);
    }
    kraftMembershipMutateEnd(state);
    if (!latched) {
        return false;
    }
    kraftStateGraveyardRetire_(state, node);
    return true;
}

/* ════════════════════════════════════════════════════════════════════
 * THE MEMBERSHIP CRITICAL SECTION
 * (INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION — full contract at the
 * declaration of kraftMembershipMutateBegin in kraft.h)
 * ════════════════════════════════════════════════════════════════════ */

/* THE READINGS, process-wide for the same reason the release rails are:
 * the mechanism is ONE, and an operator asking "is this node mutating
 * membership off its lock" is asking about the node, not about a group.
 * Rendered by the embedder under `cluster.kraft.membership`. */
static _Atomic uint64_t g_kraft_membership_mutations_total = 0;
static _Atomic uint64_t g_kraft_membership_view_published_total = 0;
static _Atomic uint64_t g_kraft_membership_walker_stale_total = 0;
static _Atomic uint64_t g_kraft_membership_off_section_total = 0;

uint64_t kraftMembershipMutationsTotal(void) {
    return atomic_load_explicit(&g_kraft_membership_mutations_total,
                                memory_order_relaxed);
}

uint64_t kraftMembershipViewPublishedTotal(void) {
    return atomic_load_explicit(&g_kraft_membership_view_published_total,
                                memory_order_relaxed);
}

uint64_t kraftMembershipWalkerSawStaleViewTotal(void) {
    return atomic_load_explicit(&g_kraft_membership_walker_stale_total,
                                memory_order_relaxed);
}

uint64_t kraftMembershipMutationOffSectionTotal(void) {
    return atomic_load_explicit(&g_kraft_membership_off_section_total,
                                memory_order_relaxed);
}

/* THE OPENER'S TOKEN.  A per-thread unique ADDRESS rather than a
 * pthread_t: pthread_t is not portably an integer.  "Held by self" is
 * `membershipOwner == this thread's token`, which is exact on every
 * shape a section is opened on — the owner, a seat's builder before its
 * hand-over, BOOT, a no-pool unit host — and sends every other reader
 * (an off-owner epoch accessor, a worker resolving a seat its builder
 * still writes) to the published view.  No section is ever contended:
 * every mutator and every live reader is the state's owner, or runs
 * before the hand-over or after the hand-back, so the owner's program
 * order is the exclusion and the token only answers "is this section
 * MINE". */
static _Thread_local uint8_t tls_membership_token_;

static uintptr_t kraftMembershipSelfToken_(void) {
    return (uintptr_t)&tls_membership_token_;
}

bool kraftMembershipSectionHeldBySelf(const kraftState *state) {
    if (!state) {
        return false;
    }
    return atomic_load_explicit(&((kraftState *)state)->membershipOwner,
                                memory_order_relaxed) ==
           kraftMembershipSelfToken_();
}

/* THE LEAKED-SECTION DETECTOR.  Called at a thread's QUIESCENT POINT —
 * the end of a tick pass, the return of a frame dispatch — where by
 * construction no membership section can be open on the calling thread:
 * every section is opened and closed on one control path inside that
 * pass.  A thread that still owns the section here has RETURNED OUT OF
 * A NESTED SECTION WITHOUT ITS END, which the balance record cannot
 * see (kraft.h, the predicate's stated hole): `membershipDepth` stays
 * above zero, `membershipOwner` names this thread forever, the
 * section's publication never runs, and this thread's later writes
 * outside any section read as compliant.  Counted on
 * `membership.section_leaked_total` (MUST STAY ZERO) and named once per
 * observation; it does NOT release the section, because the leaked
 * depth is the evidence and a forced End would hide which site leaked. */
static _Atomic uint64_t g_kraft_membership_section_leaked_total = 0;
uint64_t kraftMembershipSectionLeakedTotal(void) {
    return atomic_load_explicit(&g_kraft_membership_section_leaked_total,
                                memory_order_relaxed);
}
void kraftMembershipSectionLeakCheck(const kraftState *state,
                                     const char *site) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    if (!kraftMembershipSectionHeldBySelf(state)) {
        return;
    }
    atomic_fetch_add_explicit(&g_kraft_membership_section_leaked_total, 1,
                              memory_order_relaxed);
    kraftLogLine("[KRAFT-MEMBERSHIP] SECTION LEAKED at %s — this thread still "
                 "owns the membership critical section (depth %" PRIu32
                 ") at a point where every section it opened must have "
                 "closed; cluster.kraft.membership.section_leaked_total\n",
                 site ? site : "(unnamed site)", state->membershipDepth);
}

void kraftMembershipAssertInSection(const kraftState *state, const char *site) {
    if (!state) {
        return;
    }
    /* AN UNCONSTRUCTED STATE HAS NO SECTION, so it can be outside no
     * section.  kraft's own single-threaded runners drive states that
     * never reached a constructor, and counting them here would make
     * this rail a reading about the runner rather than about the
     * product. */
    if (state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    if (kraftMembershipSectionHeldBySelf(state)) {
        return;
    }
    /* IT DOES NOT OPEN THE SECTION AND DOES NOT REFUSE.  A mutation site
     * added without the section is a CODE defect whose repair is the
     * section; opening one here would silently make the new site correct
     * and hide the one thing this rail exists to name. */
    atomic_fetch_add_explicit(&g_kraft_membership_off_section_total, 1,
                              memory_order_relaxed);
    kraftLogLine(
        "[KRAFT-MEMBERSHIP] MUTATION OFF SECTION at %s — this "
        "state's membership object was written outside its "
        "section; cluster.kraft.membership.mutation_off_section_total\n",
        site ? site : "(unnamed site)");
}

/* ── THE VIEW CELL'S DECLARATION ──────────────────────────────────────
 *
 * INDIRECT, because the view is a pointer to an immutable object a
 * reader holds across a supersession; SERIALIZED, because ANY class may
 * publish it and what decides the right is a critical section rather
 * than a thread class.  The injected predicate is the section's own
 * depth record — thread IDENTITY, so a second thread of any class fails
 * it, which is strictly stronger than a class test; its one limit (a
 * leaked Begin) is stated at INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-
 * SECTION in kraft.h.
 *
 * OWNED_OOM_LEAK, DERIVED: a superseded view's readers hold it BY
 * POINTER with no bound short of the gate, so releasing one on the
 * arena's growth-failure arm — under an unlocked acquire load — is the
 * exact use-after-free the mechanism exists to prevent.  A bounded,
 * once-per-failure leak in a process that is not exiting is the same
 * choice the HOLD terminal makes. */
static bool kraftMembershipCellWriterOk_(const void *owner) {
    return kraftMembershipSectionHeldBySelf((const kraftState *)owner);
}

static void kraftMembershipCellNoteViolation_(const ownedCellDecl *decl,
                                              const void *owner) {
    /* THE SAME READING kraftMembershipAssertInSection MAKES, reached
     * through the substrate's
     * declaration rather than by a hand-written test at the site:
     * `cluster.kraft.membership.mutation_off_section_total`, named on
     * stderr.  It is not reachable while the outermost End's own
     * unbalanced arm stands in front of it — that arm returns without
     * publishing — so this is the STRUCTURAL statement for any future
     * publisher rather than a second detector of a state we already
     * catch. */
    kraftMembershipAssertInSection((const kraftState *)owner,
                                   decl && decl->name ? decl->name
                                                      : "ownedCellPublish");
}

/* THE BOUND'S PUBLISHED RECORD (kraftState.snapshotBoundRecord): its
 * writers are serialized by `logReadLock`. */
static const ownedSeqDecl kraftSnapshotBoundRecordDecl_ = {
    .name = "kraft.snapshot.bound",
    .versions = KRAFT_SNAPSHOT_BOUND_RECORD_VERSIONS,
    .version_bytes = sizeof(kraftSnapshotBoundRecord),
    .discipline = OWNED_WRITER_SERIALIZED,
};

static const ownedCellDecl kraftMembershipCellDecl_ = {
    .name = "kraft.membership.view",
    .form = OWNED_CELL_INDIRECT,
    .discipline = OWNED_WRITER_SERIALIZED,
    .writer_ok = kraftMembershipCellWriterOk_,
    .note_violation = kraftMembershipCellNoteViolation_,
    .release = kraftArenaViewRelease_,
    .describe = kraftArenaViewDescribe_,
    .oom = OWNED_OOM_LEAK,
};

void kraftMembershipMutateBegin(kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): every membership mutation
     * is a section opened by an act on the state, so the section's own
     * door is where an act still run off the owner is counted. */
    (void)kraftStateOwnerNoteEntry(state, "kraftMembershipMutateBegin");
    if (kraftMembershipSectionHeldBySelf(state)) {
        /* NESTED: join the outer section.  The mutation sites call
         * each other, and ONE publication per LOGICAL mutation is what
         * the depth record buys. */
        state->membershipDepth++;
        /* A mutation joined whatever section is open — a READ section
         * included — so that section's outermost exit owes the
         * publication and the learner-rule re-derivation. */
        state->membershipDirty = true;
        return;
    }
    atomic_store_explicit(&state->membershipOwner, kraftMembershipSelfToken_(),
                          memory_order_relaxed);
    state->membershipDepth = 1;
    state->membershipDirty = true;
}

/* THE SECTION TAKEN TO READ (kraft.h, kraftMembershipReadBegin).  The
 * same opener's token and the same depth record as a
 * mutator's section, so a read nested in a mutation joins it and a
 * mutation nested in a read marks it dirty; only the outermost exit's
 * work differs, and it differs by what happened inside, never by which
 * entry point opened the section. */
void kraftMembershipReadBegin(kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    if (kraftMembershipSectionHeldBySelf(state)) {
        state->membershipDepth++;
        return;
    }
    atomic_store_explicit(&state->membershipOwner, kraftMembershipSelfToken_(),
                          memory_order_relaxed);
    state->membershipDepth = 1;
    state->membershipDirty = false;
}

/* THE OWNER'S TAKE of one member's peer columns, from the live node.
 * Called only from the owner's own publication, inside its section: every
 * field is written on the owner, read here in its own program order.  The
 * slot's four words are plain owner fields, legal to read only here. */
static kraftMemberPeerColumns kraftMemberPeerTake_(kraftNode *node) {
    kraftConsensus *const c = &node->consensus;
    return (kraftMemberPeerColumns){
        .taken = true,
        .nextIndex = atomic_load_explicit(&c->leaderData.nextIndex,
                                          memory_order_relaxed),
        .matchIndex = atomic_load_explicit(&c->leaderData.matchIndex,
                                           memory_order_relaxed),
        .appendSendTotal = atomic_load_explicit(&c->leaderData.appendSendTotal,
                                                memory_order_relaxed),
        .appendAckTotal = atomic_load_explicit(&c->leaderData.appendAckTotal,
                                               memory_order_relaxed),
        .catchupPending = atomic_load_explicit(&c->leaderData.catchupPending,
                                               memory_order_relaxed),
        .slot = kraftLeaderSlotStateOf(c->leaderData.catchupInFlightSinceMs,
                                       c->leaderData.installMinCovered,
                                       c->leaderData.installRequest,
                                       c->leaderData.shipId),
        .lastObservedTerm =
            atomic_load_explicit(&node->lastObservedTerm, memory_order_relaxed),
        .realAppendSendUs = kraftNodeRealAppendSendUsRelaxed(node),
        .heartbeatSendUs = kraftNodeHeartbeatSendUsRelaxed(node),
        .participation = kraftNodeParticipationRelaxed(node),
        .stint =
            atomic_load_explicit(&c->leaderData.stint, memory_order_relaxed),
        .installRequestTotal =
            {
#define KRAFT_INSTALL_DRIVE_TAKE_(name, str)                                   \
    [KRAFT_INSTALL_DRIVE_##name] = atomic_load_explicit(                       \
        &c->leaderData.installRequestTotal[KRAFT_INSTALL_DRIVE_##name],        \
        memory_order_relaxed),
                KRAFT_INSTALL_DRIVE_CAUSES(KRAFT_INSTALL_DRIVE_TAKE_)
#undef KRAFT_INSTALL_DRIVE_TAKE_
            },
        .installLostTotal = atomic_load_explicit(
            &c->leaderData.installLostTotal, memory_order_relaxed),
        .recordInstallsShipped = atomic_load_explicit(
            &c->leaderData.installShippedRecord, memory_order_relaxed),
        .shipRewindTotal = atomic_load_explicit(&c->leaderData.shipRewindTotal,
                                                memory_order_relaxed),
    };
}

/* Record the owner's take for `nodeId` (section held).  A row that cannot
 * be recorded leaves the next membership-only publication reading the
 * member's columns as not taken — unknown, never a zero. */
static void kraftMemberPeerRecord_(kraftState *state, const kraftNodeId nodeId,
                                   const kraftMemberPeerColumns *p,
                                   const kraftTimestamp heardMs) {
    for (uint32_t i = 0; i < state->groupLastPeerCount; i++) {
        if (state->groupLastPeerIds[i] == nodeId) {
            state->groupLastPeers[i] = *p;
            state->groupLastHeardMs[i] = heardMs;
            return;
        }
    }
    if (state->groupLastPeerCount == state->groupLastPeerCap) {
        const uint32_t cap =
            state->groupLastPeerCap ? state->groupLastPeerCap * 2u : 1u;
        kraftNodeId *ids =
            zrealloc(state->groupLastPeerIds, (size_t)cap * sizeof(*ids));
        if (!ids) {
            return;
        }
        state->groupLastPeerIds = ids;
        kraftMemberPeerColumns *cols =
            zrealloc(state->groupLastPeers, (size_t)cap * sizeof(*cols));
        if (!cols) {
            return;
        }
        state->groupLastPeers = cols;
        kraftTimestamp *heard =
            zrealloc(state->groupLastHeardMs, (size_t)cap * sizeof(*heard));
        if (!heard) {
            return;
        }
        state->groupLastHeardMs = heard;
        state->groupLastPeerCap = cap;
    }
    state->groupLastPeerIds[state->groupLastPeerCount] = nodeId;
    state->groupLastPeers[state->groupLastPeerCount] = *p;
    state->groupLastHeardMs[state->groupLastPeerCount] = heardMs;
    state->groupLastPeerCount++;
}

/* Every column of one peer row, compared field by field (a struct's
 * padding is not a column). */
static bool kraftMemberPeerSame_(const kraftMemberPeerColumns *a,
                                 const kraftMemberPeerColumns *b) {
    return a->taken == b->taken && a->nextIndex == b->nextIndex &&
           a->matchIndex == b->matchIndex &&
           a->appendSendTotal == b->appendSendTotal &&
           a->appendAckTotal == b->appendAckTotal &&
           a->catchupPending == b->catchupPending && a->slot == b->slot &&
           a->lastObservedTerm == b->lastObservedTerm &&
           a->realAppendSendUs == b->realAppendSendUs &&
           a->heartbeatSendUs == b->heartbeatSendUs &&
           a->participation == b->participation && a->stint == b->stint &&
           memcmp(a->installRequestTotal, b->installRequestTotal,
                  sizeof(a->installRequestTotal)) == 0 &&
           a->installLostTotal == b->installLostTotal &&
           a->recordInstallsShipped == b->recordInstallsShipped &&
           a->shipRewindTotal == b->shipRewindTotal;
}

/* Every CARRIED column of the scalar half, field by field: everything but
 * the publication's own stamps (`seq`, `takenUs`), which move on every
 * publication by definition. */
static bool kraftGroupSnapshotSameCarried_(const kraftGroupSnapshot *a,
                                           const kraftGroupSnapshot *b) {
    return a->owned == b->owned && a->owner == b->owner &&
           a->leaderKnown == b->leaderKnown && a->leaderId == b->leaderId &&
           a->term == b->term && a->role == b->role &&
           a->commitIndex == b->commitIndex &&
           a->lastApplied == b->lastApplied &&
           a->materializedIndex == b->materializedIndex &&
           a->visibleIndex == b->visibleIndex &&
           a->termCommitTerm == b->termCommitTerm &&
           a->termCommitIndex == b->termCommitIndex &&
           a->votedFor == b->votedFor &&
           a->termVoteBootLoads == b->termVoteBootLoads &&
           a->votesRefusedByDurableRecord == b->votesRefusedByDurableRecord &&
           a->leaderLacksCurrentTermEntry == b->leaderLacksCurrentTermEntry &&
           a->boundIndex == b->boundIndex && a->boundTerm == b->boundTerm &&
           a->boundShape == b->boundShape &&
           a->boundEpoch.term == b->boundEpoch.term &&
           a->boundEpoch.index == b->boundEpoch.index;
}

/* Did any member's carried column — its peer row or its silence — move
 * since the owner's last publication?  Section held, on the owner: the
 * live nodes are read in the owner's own program order, against the rows
 * that publication recorded.  A member with no recorded row (added since)
 * is a move. */
static bool kraftMemberColumnsMoved_(kraftState *state) {
    vecPtr *const sets[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (size_t s = 0; s < 2; s++) {
        if (!sets[s]) {
            continue;
        }
        const uint32_t n = vecPtrCount(sets[s]);
        for (uint32_t i = 0; i < n; i++) {
            void *raw = NULL;
            if (vecPtrGet(sets[s], i, &raw) != VEC_OK || !raw) {
                continue;
            }
            kraftNode *const node = (kraftNode *)raw;
            bool found = false;
            for (uint32_t k = 0; k < state->groupLastPeerCount; k++) {
                if (state->groupLastPeerIds[k] != node->nodeId) {
                    continue;
                }
                found = true;
                const kraftMemberPeerColumns now = kraftMemberPeerTake_(node);
                if (!kraftMemberPeerSame_(&now, &state->groupLastPeers[k]) ||
                    kraftNodeLastContactRelaxed(node) !=
                        state->groupLastHeardMs[k]) {
                    return true;
                }
                break;
            }
            if (!found) {
                return true;
            }
        }
    }
    return false;
}

/* The owner's last take for `node`, or the not-taken row (section held).
 * THE TAKE IS COPIED ONLY WITHIN ITS STINT: a take recorded under another
 * stint of this member (it left and returned, its record seeded or its
 * object new) is the previous stint's, so the member reads not taken
 * until the owner takes it again.  The node is a member of a vec the
 * section holds, so it is alive; ACQUIRE orders its stint against the
 * seed's release. */
static kraftMemberPeerColumns kraftMemberPeerLast_(const kraftState *state,
                                                   const kraftNode *node) {
    const uint64_t stint = atomic_load_explicit(
        &node->consensus.leaderData.stint, memory_order_acquire);
    for (uint32_t i = 0; i < state->groupLastPeerCount; i++) {
        if (state->groupLastPeerIds[i] == node->nodeId) {
            if (state->groupLastPeers[i].stint != stint) {
                break;
            }
            return state->groupLastPeers[i];
        }
    }
    return (kraftMemberPeerColumns){0};
}

/* Build this state's published view from the live vecs.  Called with
 * the section HELD and at depth 0's edge, so every field below is read
 * at one instant and no other thread can be mid-write.
 *
 * Returns NULL on allocation failure, which is not fatal: the previous
 * view stays published and `membershipGeneration` still advances, so a
 * walker reads `view->generation < generation` and the staleness is
 * COUNTED rather than silent. */
static kraftMembershipView *kraftMembershipViewBuild_(kraftState *state,
                                                      uint64_t generation,
                                                      bool ownerTake) {
    /* THE SCALAR HALF is the section-owned `groupLast`: the owner's last
     * take (kraftGroupSnapshotPublish wrote it under this section), or
     * the empty, un-owned tuple — never re-taken here, because this may
     * be any thread's section and the scalar fields are the owner's.
     *
     * THE PEER COLUMNS follow the same rule per member: `ownerTake` (the
     * owner's own publication) reads each member's columns from the live
     * node and records them; any other publication copies the owner's
     * last take for that node id (kraftMemberPeerColumns). */
    vecPtr *const oldNodes = NODES_OLD_NODES(state);
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    const uint32_t oldCount = oldNodes ? vecPtrCount(oldNodes) : 0u;
    const uint32_t newCount = newNodes ? vecPtrCount(newNodes) : 0u;
    const size_t total = (size_t)oldCount + (size_t)newCount;

    kraftMembershipView *view =
        zcalloc(1, sizeof(*view) + total * sizeof(view->members[0]));
    if (!view) {
        return NULL;
    }

    view->generation = generation;
    view->group = state->groupLast;
    view->jointStartIndex = atomic_load_explicit(
        &state->jointConsensusStartIndex, memory_order_relaxed);
    view->jointEndIndex = state->jointConsensusEndIndex;
    view->jointEndRoundStart = state->jointConsensusEndRoundStart;
    view->viewConfigEpochTerm = state->viewConfigEpochTerm;
    view->viewConfigEpochIndex = state->viewConfigEpochIndex;
    view->selfVoterEligible = state->selfVoterEligible;
    view->builtUs = kraftStateNowUs(state);

    /* THE OWNER'S TAKE RECORDS EXACTLY THE MEMBERS IT NAMES: the table is
     * reset here and every member below is recorded again, so a departed
     * member's take never outlives the build that no longer names it.  The
     * moved check reads members only, so the reset moves no publication. */
    if (ownerTake) {
        state->groupLastPeerCount = 0;
    }

    size_t written = 0;
    vecPtr *const sets[2] = {oldNodes, newNodes};
    const uint32_t counts[2] = {oldCount, newCount};
    uint32_t emitted[2] = {0u, 0u};
    uint32_t voters[2] = {0u, 0u};
    for (size_t s = 0; s < 2; s++) {
        if (!sets[s]) {
            continue;
        }
        /* VOTERS FIRST, THEN LEARNERS: two passes over the run, so the
         * run's voter prefix is a count rather than a test every
         * quorum walker would have to repeat (kraftMembershipView). */
        for (int pass = 0; pass < 2; pass++) {
            const kraftMemberRole want =
                pass == 0 ? KRAFT_MEMBER_VOTER : KRAFT_MEMBER_LEARNER;
            for (uint32_t i = 0; i < counts[s] && written < total; i++) {
                void *raw = NULL;
                if (vecPtrGet(sets[s], i, &raw) != VEC_OK || !raw) {
                    continue;
                }
                const kraftNode *node = (const kraftNode *)raw;
                const kraftMemberRole role =
                    kraftNodeRoleIn(node, (kraftMemberRun)s);
                if (role != want) {
                    continue;
                }
                kraftMembershipMember *m = &view->members[written++];
                emitted[s]++;
                if (role == KRAFT_MEMBER_VOTER) {
                    voters[s]++;
                }
                m->nodeId = node->nodeId;
                m->runId = node->runId;
                m->role = role;
                memcpy(m->endpoint, node->endpoint, sizeof(m->endpoint));
                m->isSelf = (node == state->self);
                m->verified = (node->status == KRAFT_NODE_VERIFIED);
                m->inOld = oldNodes && vecPtrContains(oldNodes, (void *)node);
                m->inNew = newNodes && vecPtrContains(newNodes, (void *)node);
                /* The silence column, read through the node's own relaxed
                 * accessor (the word publishes no other datum); a reader
                 * trusts it with the scalar half (`group.owned`). */
                m->lastHeardMs = kraftNodeLastContactRelaxed(node);
                if (ownerTake) {
                    m->peer = kraftMemberPeerTake_((kraftNode *)node);
                    kraftMemberPeerRecord_(state, node->nodeId, &m->peer,
                                           m->lastHeardMs);
                } else {
                    m->peer = kraftMemberPeerLast_(state, node);
                }
                if (node->client) {
                    const size_t hostLen =
                        strnlen(node->client->ip.ip, sizeof(m->host) - 1);
                    memcpy(m->host, node->client->ip.ip, hostLen);
                    m->host[hostLen] = '\0';
                    m->port = node->client->ip.port;
                }
            }
        }
    }
    /* THE COUNTS DESCRIBE WHAT WAS WRITTEN, never what was intended: a
     * slot the walk skipped (a NULL element) must not leave a reader
     * indexing a zeroed row as a member with node id 0. */
    view->oldCount = emitted[0];
    view->newCount = emitted[1];
    view->oldVoters = voters[0];
    view->newVoters = voters[1];
    return view;
}

/* ── THE LEARNER RULE (kraft.h, INV-KRAFT-LEARNER-RULE) ──────────────── */

/* L: self is a VOTER of either run.  Pointer identity is the question
 * the published view already answers this way (`isSelf` is `node ==
 * state->self`), because every seat that places self in a
 * configuration places THIS object: the self seed, and the fold's seat,
 * which seats self for a record whose derived id is self's.  A self
 * seated as a LEARNER
 * is a member that does not campaign, which is exactly what ineligible
 * means.  Called with the section held. */
static bool kraftLearnerRuleSelfInSomeRun_(kraftState *state) {
    if (!state->self) {
        return false;
    }
    vecPtr *const oldNodes = NODES_OLD_NODES(state);
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    return (oldNodes && vecPtrContains(oldNodes, state->self) &&
            kraftNodeIsVoterIn(state->self, KRAFT_RUN_OLD)) ||
           (newNodes && vecPtrContains(newNodes, state->self) &&
            kraftNodeIsVoterIn(state->self, KRAFT_RUN_NEW));
}

/* retired: the latch stands at EXACTLY the current view epoch.  Called
 * with the section held. */
static bool kraftLearnerRuleRetired_(const kraftState *state) {
    return state->retireLatchSet &&
           state->retireLatchEpoch.term == state->viewConfigEpochTerm &&
           state->retireLatchEpoch.index == state->viewConfigEpochIndex;
}

/* stopped: a joint window is open over an EMPTY NEW run.  The one
 * producer is a START this state could not name whole (the fold's
 * refusal arm opens the window and seats nothing), so the node decides
 * nothing in it and must not campaign.  Inside a section the NEW run is
 * empty for an instant before a fold seats it; the rule reads only at
 * the outermost exit, after the whole entry is seated.  Called with the
 * section held. */
static bool kraftLearnerRuleStopped_(kraftState *state) {
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    return state->jointConsensusStartIndex != 0 &&
           (!newNodes || vecPtrCount(newNodes) == 0);
}

/* seated: the snapshot bound is a SEAT — this state holds no store and no
 * entry at or below the index its vote floor states, so it has no body a
 * leader could serve or ship.  Read from the published record (one
 * lock-free copy).  The SEAT's one producer (boundSeatAndFold_) and its
 * one end (kraftStateInstallComplete) each publish the shape BEFORE their
 * configuration fold, so that fold's exit derives the flag.  Called with
 * the section held. */
static bool kraftLearnerRuleSeated_(kraftState *state) {
    kraftSnapshotBoundShape shape = KRAFT_BOUND_SHAPE_NONE;
    kraftStateSnapshotBoundRead(state, NULL, NULL, &shape);
    return shape == KRAFT_BOUND_SHAPE_SEAT;
}

/* held: a position stands that this state answers for and its log does
 * not hold yet — the embedder's (kraftStateHoldPosition) or the
 * acknowledged floor its seat's record carried (kraftState.ackFloorIndex)
 * — so it grants by that position and starts no candidacy.  Owner fields
 * written only inside a section.  Called with the section held. */
static bool kraftLearnerRuleHeld_(const kraftState *state) {
    return state->heldIndex != 0 || state->ackFloorIndex != 0;
}

/* THE RE-DERIVATION, the one writer of the flag on every raft state, at
 * the outermost exit of every section that mutated, BEFORE the view is
 * built — so the published view and the live flag carry the derived
 * value from one instant. */
static void kraftLearnerRuleRederive_(kraftState *state) {
    state->selfVoterEligible =
        kraftLearnerRuleSelfInSomeRun_(state) &&
        !kraftLearnerRuleRetired_(state) && !kraftLearnerRuleStopped_(state) &&
        !kraftLearnerRuleSeated_(state) && !kraftLearnerRuleHeld_(state);
}

static void kraftMembershipPublish_(kraftState *state, bool mutated);

/* THE OUTERMOST EXIT, for a section opened by either entry point.  A
 * section in which nothing mutated clears the opener's token and nothing
 * else; one in which anything mutated re-derives the learner rule and
 * publishes, exactly once. */
static void kraftMembershipSectionClose_(kraftState *state) {
    if (state->membershipDirty) {
        state->membershipDirty = false;
        kraftLearnerRuleRederive_(state);
        kraftMembershipPublish_(state, /*mutated=*/true);
    }
    atomic_store_explicit(&state->membershipOwner, 0, memory_order_relaxed);
}

void kraftMembershipReadEnd(kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    if (!kraftMembershipSectionHeldBySelf(state)) {
        kraftMembershipAssertInSection(state, "kraftMembershipReadEnd");
        return;
    }
    if (--state->membershipDepth > 0) {
        return;
    }
    kraftMembershipSectionClose_(state);
}

void kraftMembershipMutateEnd(kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }
    if (!kraftMembershipSectionHeldBySelf(state)) {
        /* Unbalanced End.  Named rather than absorbed: an End without a
         * Begin means some path returned out of a section, and the
         * depth record would then name an opener that is no longer in
         * it. */
        kraftMembershipAssertInSection(state, "kraftMembershipMutateEnd");
        return;
    }
    if (--state->membershipDepth > 0) {
        return; /* inner section; the outermost End publishes */
    }
    kraftMembershipSectionClose_(state);
}

static void kraftMembershipPublish_(kraftState *state, const bool mutated) {
    /* ONE MUTATION, ONE PUBLICATION.  The generation is minted inside
     * the section, stamped into the view, and published AFTER the view —
     * so a walker that observes the new generation and an older view
     * has genuinely read a stale configuration, and the only producers
     * of that are a failed build here and a state whose first section
     * has not completed.
     *
     * THE OWNER'S PUBLICATION (`mutated` false) re-states the membership
     * it found and so mints NO generation: the generation counts
     * membership changes, and every reader that keys an edge on it (the
     * adapter's membership-change observer, the forget authority's read
     * order) must not see an owner pass as one. */
    const uint64_t generation =
        mutated ? ++state->membershipGenCounter : state->membershipGenCounter;
    /* `mutated` false is the OWNER'S publication (kraftGroupSnapshotPublish
     * is its only caller): only it takes the peer columns. */
    kraftMembershipView *fresh =
        kraftMembershipViewBuild_(state, generation, /*ownerTake=*/!mutated);
    if (fresh) {
        /* ONE PUBLICATION, AND ITS RETIREMENT, through the cell: the
         * writer check, one release exchange, and the displaced view
         * handed to this state's arena under the conjunction that
         * already governs every node row.  The retire takes the arena's
         * own lock (the substrate's) inside this section; nothing else
         * is held: the retire's whole body is a bounded array push whose
         * only call is realloc. */
        ownedCellPublish(&state->membershipCell, fresh);
        atomic_fetch_add_explicit(&g_kraft_membership_view_published_total, 1,
                                  memory_order_relaxed);
        atomic_store_explicit(&state->viewLearnerCount,
                              (fresh->oldCount - fresh->oldVoters) +
                                  (fresh->newCount - fresh->newVoters),
                              memory_order_relaxed);
    }
    if (!mutated) {
        return; /* the owner's re-statement: no generation, no mutation */
    }
    atomic_store_explicit(&state->membershipGeneration, generation,
                          memory_order_release);
    atomic_fetch_add_explicit(&g_kraft_membership_mutations_total, 1,
                              memory_order_relaxed);
}

/* ── THE GROUP SNAPSHOT (contract at kraftGroupSnapshotPublish, kraft.h) ── */
static _Atomic uint64_t g_kraft_group_snapshot_published_total = 0;
static _Atomic uint64_t g_kraft_group_snapshot_refused_total = 0;

uint64_t kraftGroupSnapshotPublishedTotal(void) {
    return atomic_load_explicit(&g_kraft_group_snapshot_published_total,
                                memory_order_relaxed);
}

uint64_t kraftGroupSnapshotPublishRefusedTotal(void) {
    return atomic_load_explicit(&g_kraft_group_snapshot_refused_total,
                                memory_order_relaxed);
}

static bool kraftGroupSnapshotRefuse_(const kraftState *state,
                                      const char *arm) {
    atomic_fetch_add_explicit(&g_kraft_group_snapshot_refused_total, 1,
                              memory_order_relaxed);
    kraftLogLine(
        "[KRAFT-OWNER] group snapshot publication REFUSED arm=%s "
        "group=%" PRIu64 " owner=%" PRIu64 " thread=%" PRIu64
        ": nothing published "
        "(kraftGroupSnapshotPublishRefusedTotal)\n",
        arm, state ? (uint64_t)(uintptr_t)state->userData : (uint64_t)0,
        (uint64_t)kraftStateOwner(state), (uint64_t)kraftOwnerThreadSelf());
    return false;
}

/* THE TAKE, on the owner and outside the membership section: every
 * field below is written on the owner, so these reads are the owner's
 * own program order (the accessors' orders are the ones the fields
 * declare for an owner re-read).  The bound is read under `logReadLock`
 * — a leaf, never taken inside the membership section, which is why the
 * take precedes the section — and the leader through the readers gate,
 * which hands back a value. */
static void kraftGroupSnapshotTake_(kraftState *state, kraftGroupSnapshot *g) {
    *g = (kraftGroupSnapshot){0};
    g->owned = true;
    g->owner = kraftStateOwner(state);
    g->takenUs = kraftStateNowUs(state);
    g->leaderKnown = kraftLeaderIdSnapshot(state, &g->leaderId);
    const kraftConsensusView cv = kraftConsensusSnapshot(state->self);
    g->term = cv.term;
    g->role = cv.role;
    g->commitIndex = kraftStateCommitIndexRelaxed(state);
    g->lastApplied = kraftStateLastAppliedRelaxed(state);
    g->materializedIndex =
        atomic_load_explicit(&state->materializedIndex, memory_order_relaxed);
    g->visibleIndex = kraftStateVisibleIndexAcquire(state);
    g->termCommitTerm =
        atomic_load_explicit(&state->termCommitTerm, memory_order_relaxed);
    g->termCommitIndex =
        atomic_load_explicit(&state->termCommitIndex, memory_order_relaxed);
    g->votedFor =
        atomic_load_explicit(&state->vote.votedFor, memory_order_relaxed);
    g->termVoteBootLoads = atomic_load_explicit(&state->vote.termVoteBootLoads,
                                                memory_order_relaxed);
    g->votesRefusedByDurableRecord = atomic_load_explicit(
        &state->vote.votesRefusedByDurableRecord, memory_order_relaxed);
    g->leaderLacksCurrentTermEntry = kraftLeaderLacksCurrentTermEntry(state);
    pthread_mutex_lock(&state->logReadLock);
    g->boundIndex = state->snapshot.lastIncludedIndex;
    g->boundTerm = state->snapshot.lastIncludedTerm;
    g->boundShape = state->snapshot.boundShape;
    g->boundEpoch = state->snapshot.boundEpoch;
    pthread_mutex_unlock(&state->logReadLock);
}

bool kraftGroupSnapshotPublish(kraftState *state) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return kraftGroupSnapshotRefuse_(state, "unconstructed");
    }
    if (kraftStateOwner(state) == 0) {
        return kraftGroupSnapshotRefuse_(state, "no_owner");
    }
    if (!kraftStateOwnerNoteEntry(state, "kraftGroupSnapshotPublish")) {
        return kraftGroupSnapshotRefuse_(state, "off_owner");
    }
    if (kraftMembershipSectionHeldBySelf(state)) {
        return kraftGroupSnapshotRefuse_(state, "inside_section");
    }

    kraftGroupSnapshot g;
    kraftGroupSnapshotTake_(state, &g);

    /* THE ONE PUBLICATION, inside the section every publication of this
     * cell takes: a READ section (nothing mutated, so its close publishes
     * nothing of its own), in which this act stores the take and
     * publishes the whole record.
     *
     * ONLY WHEN A CARRIED COLUMN MOVED — and "moved" covers EVERY column
     * the record carries: the scalar half field by field, and every
     * member's peer row and silence against the rows the owner's last
     * publication recorded.  So a reader never holds a column older than
     * the owner's last pass, and a pass that moved nothing allocates
     * nothing.  No clock enters: a column that did not move is not stale. */
    kraftMembershipReadBegin(state);
    if (state->groupSeq != 0 &&
        kraftGroupSnapshotSameCarried_(&state->groupLast, &g) &&
        !kraftMemberColumnsMoved_(state)) {
        kraftMembershipReadEnd(state);
        return true; /* the published record already states this pass */
    }
    g.seq = ++state->groupSeq;
    state->groupLast = g;
    kraftMembershipPublish_(state, /*mutated=*/false);
    kraftMembershipReadEnd(state);
    atomic_fetch_add_explicit(&g_kraft_group_snapshot_published_total, 1,
                              memory_order_relaxed);
    return true;
}

bool kraftGroupSnapshotAcquire(kraftState *state, kraftGroupSnapshot *out,
                               uint64_t *outGeneration) {
    if (out) {
        *out = (kraftGroupSnapshot){0};
    }
    if (outGeneration) {
        *outGeneration = 0;
    }
    if (!state || !out) {
        return false;
    }
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    if (!hold.view || !hold.view->group.owned) {
        return false;
    }
    *out = hold.view->group;
    if (outGeneration) {
        *outGeneration = hold.view->generation;
    }
    return true;
}

bool kraftStateLeaderKnownPublished(kraftState *state) {
    if (!state) {
        return false;
    }
    kraftGroupSnapshot g;
    if (kraftGroupSnapshotAcquire(state, &g, NULL)) {
        return g.leaderKnown;
    }
    /* No owned record: the live pointer is the only reading this state
     * has (contract in kraft.h). */
    return kraftHasLeader(state);
}

const kraftMembershipView *kraftMembershipSnapshot(kraftState *state) {
    if (!state) {
        return NULL;
    }
    /* ONE ACQUIRE LOAD, the cell's — legal only inside this state's
     * reader scope, which is what makes the arena's C2 total for views
     * rather than one-reader-wide. */
    const kraftMembershipView *view =
        (const kraftMembershipView *)ownedCellRead(&state->membershipCell);
    const uint64_t generation = atomic_load_explicit(
        &state->membershipGeneration, memory_order_acquire);
    if (view && view->generation < generation) {
        /* INFORMATIONAL, and its producers are named: a view build that
         * could not allocate (the generation advanced, the view did
         * not), and the instants between a completed section's view
         * store and its generation store on another core.  It is NOT a
         * rail — a walker reading one configuration behind is a
         * correct, self-consistent answer about a moment; it is a
         * reading of how often that happens. */
        atomic_fetch_add_explicit(&g_kraft_membership_walker_stale_total, 1,
                                  memory_order_relaxed);
    }
    return view;
}

/* THE WALKER'S HOLD — contract at KRAFT_MEMBERSHIP_HOLD in kraft.h.
 *
 * ENTER FIRST, THEN LOAD.  Loading before entering would leave a window
 * in which the arena's drain samples an idle gate while this reader
 * already holds the pointer — the same ordering the adapter's own
 * reader scope documents for node rows, for the same reason. */
/* Element-level NULL-safe walk of one live set for a node id.  A slot
 * the count admits but that reads NULL is a version of the container
 * between a clear's count publication and its memset, or a slot past a
 * concurrent shrink (vec.c): not a member at this instant. */
static kraftNode *liveSetFindNodeId_(vecPtr *set, kraftNodeId nodeId) {
    if (!set) {
        return NULL;
    }
    const uint32_t n = vecPtrCount(set);
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(set, i, &raw) != VEC_OK || !raw) {
            continue;
        }
        kraftNode *node = (kraftNode *)raw;
        if (node->nodeId == nodeId) {
            return node;
        }
    }
    return NULL;
}

struct kraftNode *kraftMembershipRowNode(const kraftMembershipHold *hold,
                                         const kraftMembershipMember *row) {
    if (!hold || !hold->state || !row) {
        return NULL;
    }
    kraftState *state = hold->state;
    if (row->isSelf) {
        return state->self;
    }
    kraftNode *node = liveSetFindNodeId_(NODES_OLD_NODES(state), row->nodeId);
    if (!node) {
        node = liveSetFindNodeId_(NODES_NEW_NODES(state), row->nodeId);
    }
    return node;
}

void kraftMembershipHoldOpen(kraftMembershipHold *hold, kraftState *state) {
    if (!hold) {
        return;
    }

    hold->state = NULL;
    hold->view = NULL;
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        /* An unconstructed state has no cell to read and no arena to
         * enter — the same carve-out Begin/End already make, so kraft's
         * own single-threaded
         * runners walk nothing and no reading moves. */
        return;
    }

    kraftStateNodeReadersEnter(state);
    hold->state = state;
    hold->view = kraftMembershipSnapshot(state);
}

void kraftMembershipHoldClose(kraftMembershipHold *hold) {
    if (!hold || !hold->state) {
        return;
    }

    /* THE READ-END READING.  `kraftMembershipSnapshot` answered "was
     * this view current when it was taken"; this answers "was it still
     * current when the walk finished", which is the half a load-time
     * test cannot see and the only one that scales with how long a
     * reader holds its answer.  Read under the gate, before it is left,
     * so the view is still guaranteed live at the comparison. */
    if (hold->view) {
        const uint64_t generation = atomic_load_explicit(
            &hold->state->membershipGeneration, memory_order_acquire);
        if (hold->view->generation < generation) {
            atomic_fetch_add_explicit(&g_kraft_membership_walker_stale_total, 1,
                                      memory_order_relaxed);
        }
    }

    kraftStateNodeReadersExit(hold->state);
    hold->state = NULL;
    hold->view = NULL;
}

/* --- Term-runaway tripwire ------------------------------------------
 *
 * THE CONDITION.  This node's term is strictly greater than the
 * highest term any peer has ever declared to us, it holds no
 * leadership, and both have been true continuously for longer than the
 * persistence window.
 *
 * WHY IT NEEDS A TRIPWIRE AT ALL.  Raft's only downward-term mechanism
 * is §5.1 adoption: a node lowers nothing, it merely raises to a
 * higher term it hears.  For the node that already holds the highest
 * term in the cluster, that mechanism is unreachable by construction.
 * It campaigns, its RequestVotes carry a term nobody has heard, and if
 * those messages are not arriving — a broken outbound, a one-way
 * partition, a dropped link — nobody adopts, nobody replies, its
 * election times out, and it campaigns again at a higher term still.
 * Meanwhile it rejects every message the cluster sends it as stale.
 * The two facts that make this obvious (our term, and the cluster's)
 * exist on the same node, and nothing was holding them side by side.
 *
 * WHAT IT DOES NOT DO.  It does not step the node down, and must not:
 * a node cannot safely lower its own term (it may have voted in it),
 * and a self-demotion driven by a peer-reported number would be a
 * forgery channel for any peer that can lie about its term.  The
 * tripwire is a DIAGNOSTIC — it converts a condition previously
 * visible only by hand-diffing two forensic samples into a counter and
 * a line.  The repair belongs below consensus, where the cause is.
 *
 * THE THRESHOLDS, both derived rather than chosen.  The window is
 * KRAFT_TERM_RUNAWAY_WINDOW_ELECTIONS election timeouts: no legitimate
 * election, contested or not, leaves one node strictly ahead of every
 * peer for that long.  The gap threshold is the number of terms a node
 * could legitimately accrue INSIDE that window while campaigning at
 * the fastest permitted rate — window / minimum election interval — so
 * a node under genuine contention can never trip it, and a node
 * campaigning into silence exceeds it. */

/* How many election timeouts the ahead-and-winning-nothing condition
 * must persist before it is reported.  Four: two is within reach of an
 * unlucky split vote, and anything larger only delays a report of a
 * condition that never resolves on its own. */
#define KRAFT_TERM_RUNAWAY_WINDOW_ELECTIONS 4u

/* THE two election-scale quantities, read in ONE place (kraft.h
 * contract).  The embedder owns the timers, so both bounds are handed
 * in: the upper bound always (config.electionTimeoutMaxMs, the paper
 * fallback until set), the lower bound when the embedder arms its timer
 * from a configured minimum (config.electionTimeoutMinMs) — then the
 * library reads exactly the number the timer arms with.  Only an
 * embedder that names no minimum gets one DERIVED: half the upper bound,
 * floored at the fallback minimum.  The lower bound is the fastest a
 * node may legitimately re-campaign; the upper bound is the silence a
 * follower tolerates before it campaigns at all.  Every election-scale
 * deadline in the library is a multiple of one of these two and never a
 * fresh constant: the §9.6 pre-vote refusal window is the minimum, the
 * in-flight backstop's budget is the minimum, the term-runaway window
 * is KRAFT_TERM_RUNAWAY_WINDOW_ELECTIONS maxima, the check-quorum window
 * is one maximum. */
uint64_t kraftElectionTimeoutMaxMs(const kraftState *state) {
    if (!state || !state->config.electionTimeoutMaxMs) {
        return (uint64_t)KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS;
    }
    return (uint64_t)state->config.electionTimeoutMaxMs;
}

uint64_t kraftElectionTimeoutMinMs(const kraftState *state) {
    if (state && state->config.electionTimeoutMinMs) {
        return (uint64_t)state->config.electionTimeoutMinMs;
    }
    const uint64_t derivedMin = kraftElectionTimeoutMaxMs(state) / 2u;
    return derivedMin > (uint64_t)KRAFT_ELECTION_TIMEOUT_MIN_FALLBACK_MS
               ? derivedMin
               : (uint64_t)KRAFT_ELECTION_TIMEOUT_MIN_FALLBACK_MS;
}

static uint64_t termRunawayElectionMaxMs(const kraftState *state) {
    return kraftElectionTimeoutMaxMs(state);
}

static uint64_t termRunawayElectionMinMs(const kraftState *state) {
    return kraftElectionTimeoutMinMs(state);
}

void kraftStateEvaluateTermRunaway(kraftState *state) {
    if (!state || !state->self) {
        return;
    }
    /* THIS EVALUATOR READS LIKE AN OBSERVER: it runs in the owner's
     * per-state tick, and every consensus datum it touches still
     * arrives through an accessor with a declared order, so its
     * reading does not depend on which thread calls it.
     *
     * ROLE comes from ONE kraftConsensusSnapshot, taken here and used
     * for both the leader early-out and the report line below.  Two
     * separate loads could straddle a step-down and produce a report
     * that says LEADER about a node the early-out already decided was
     * not one; and the raw `state->self->consensus.role` this used to
     * read was the very thing the paragraph below claimed it did not
     * do.  BOTH terms compared are published copies — the peers' from
     * `maxObservedPeerTerm`, ours from `selfTermPublished`, both plain
     * owner fields (kraft.h states the contract at both fields).
     * `consensus.term` itself belongs to the consensus thread and is not read
     * here, and NO MEMBERSHIP CONTAINER IS WALKED here at all — see the
     * peer-term paragraph below. */
    const kraftConsensusView selfView = kraftConsensusSnapshot(state->self);

    /* A leader is by definition winning something, so it cannot be
     * running away — and its term legitimately leads any follower that
     * has not yet heard from it. */
    if (selfView.role == KRAFT_LEADER) {
        state->termRunawayAheadSinceUs = 0;
        return;
    }

    const uint64_t selfTerm = state->selfTermPublished;

    /* Highest term ANY peer has ever declared to us, ONE read of
     * the maximum the receive path publishes (`maxObservedPeerTerm`,
     * kraft.h — the contract, and the reason it is not derived here, are
     * stated at the field).  `heard` gates the whole evaluation: a node
     * that has genuinely never heard from a peer (boot, standalone, a
     * group with no other members) is not a runaway, it is alone, and
     * reporting it would be noise — and "never heard" is exactly the
     * published zero.
     *
     * THE WALK THAT USED TO BE HERE IS GONE, not duplicated.  It read
     * `NODES_OLD_NODES(state)` — the membership CONTAINER POINTER, which
     * `kraftRpcJointConsensusFinalize` swaps inside the membership
     * section — from a thread that was not the one swapping it.  Its tolerance
     * argument was about stale ELEMENTS and never reached the pointer itself,
     * which is the datum ThreadSanitizer reported. */
    const uint64_t maxPeerTerm = state->maxObservedPeerTerm;
    const bool heard = maxPeerTerm != 0;
    if (!heard || selfTerm <= maxPeerTerm) {
        state->termRunawayAheadSinceUs = 0;
        return;
    }

    const uint64_t nowUs = kraftStateNowUs(state);
    if (state->termRunawayAheadSinceUs == 0) {
        state->termRunawayAheadSinceUs = nowUs;
        return; /* first observation — persistence not yet established */
    }
    const uint64_t aheadMs =
        kraftElapsed(nowUs, state->termRunawayAheadSinceUs) / 1000u;
    const uint64_t windowMs = (uint64_t)KRAFT_TERM_RUNAWAY_WINDOW_ELECTIONS *
                              termRunawayElectionMaxMs(state);
    if (aheadMs < windowMs) {
        return;
    }
    const uint64_t gapThreshold = windowMs / termRunawayElectionMinMs(state);
    const uint64_t gap = selfTerm - maxPeerTerm;
    if (gap <= gapThreshold) {
        /* Ahead, and has been for a while, but by an amount normal
         * campaigning explains.  Keep watching without reporting. */
        return;
    }

    /* Throttle to one line per window — the condition does not resolve
     * on its own, so an unthrottled report would repeat every tick. */
    if (state->termRunawayLastLogUs != 0 &&
        kraftElapsed(nowUs, state->termRunawayLastLogUs) / 1000u < windowMs) {
        return;
    }
    state->termRunawayLastLogUs = nowUs;
    kraftNoteTermRunawayDetected();
    kraftLogLine(
        "[KRAFT-INTEGRITY] TERM RUNAWAY: node=%" PRIu64 " group=%" PRIu64
        " role=%s is at term %" PRIu64 " while the highest term any "
        "peer has declared is %" PRIu64 " (gap=%" PRIu64 " > threshold=%" PRIu64
        "), and has led nothing for %" PRIu64 "ms. Raft cannot "
        "correct this: its only downward-term mechanism is adopting a "
        "HIGHER term, and this node already holds the highest — so our "
        "messages are not reaching the cluster. Check the transport's "
        "outbound liveness, not consensus.\n",
        (uint64_t)state->self->nodeId, (uint64_t)(uintptr_t)state->userData,
        kraftRoles[selfView.role], selfTerm, maxPeerTerm, gap, gapThreshold,
        aheadMs);
}

/* THE ONE CLOCK READ (contract at kraftInternals.clock in kraft.h).  The
 * installed clock if any, else datakit's monotonic clock.  Every time the
 * library reads goes through here, so a simulator that installs a virtual
 * clock moves every timer, window, age and deadline together. */
uint64_t kraftStateNowUs(const kraftState *state) {
    if (state && state->internals.clock.nowUs) {
        return state->internals.clock.nowUs(state->internals.clock.ctx);
    }
    return timeUtilMonotonicUs();
}

uint64_t kraftStateNowMs(const kraftState *state) {
    return kraftStateNowUs(state) / 1000ULL;
}

uint64_t kraftStateStampMs(const kraftState *state) {
    const uint64_t now = kraftStateNowMs(state);
    return now ? now : 1;
}

uint64_t kraftStateIntakeMs(const kraftState *state) {
    /* NOW FIRST, then the intake: an intake read after this now and
     * clamped to it is an earlier instant, the direction that reads a
     * frame as heard. */
    const uint64_t nowUs = kraftStateNowUs(state);
    if (!state || !state->internals.clock.intakeUs) {
        return nowUs / 1000ULL;
    }
    const uint64_t intakeUs =
        state->internals.clock.intakeUs(state, state->internals.clock.ctx);
    return (intakeUs < nowUs ? intakeUs : nowUs) / 1000ULL;
}

/* THE library's one stderr line emitter (kraft.h contract).  Every
 * `[KRAFT...` line in kraft goes through here so all of them carry the
 * same wall-clock stamp in the same shape the embedder's own
 * diagnostics use — a consensus line and a persistence line can then be
 * merged into one timeline by sorting, instead of being anchored on
 * whatever neighbouring stamped line happened to be nearby.
 *
 * WALL, not monotonic, and deliberately: this stamp is never compared
 * against anything by code — it exists to be read beside stamps from
 * OTHER processes, which only a wall clock can be.  Every elapsed-time
 * decision in the library uses the state's clock (kraftStateNowUs).
 *
 * The line body is emitted byte-identically after the stamp, so every
 * existing grep for `[KRAFT-INTEGRITY] ...` still matches.  The whole
 * line is written under the stream lock so a stamp can never be split
 * from its body by a concurrent writer. */
void kraftLogLine(const char *fmt, ...) {
    const uint64_t wallUs = timeUtilUs(); /* datakit: gettimeofday */
    const time_t secs = (time_t)(wallUs / 1000000ULL);
    struct tm tmval;
    char stamp[40] = {0};
    if (gmtime_r(&secs, &tmval) &&
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &tmval) > 0) {
        /* nothing further: the sub-second field is appended below */
    } else {
        /* A clock the C library cannot render must not silently drop
         * the line the caller is emitting; the body still goes out. */
        stamp[0] = '\0';
    }

    va_list ap;
    va_start(ap, fmt);
    flockfile(stderr);
    if (stamp[0]) {
        fprintf(stderr, "%s.%03uZ ", stamp,
                (unsigned)((wallUs / 1000ULL) % 1000ULL));
    }
    vfprintf(stderr, fmt, ap);
    funlockfile(stderr);
    va_end(ap);
}

static bool kraftInitNodesInternal(kraftState *state) {
    /* The containers' run tags, once: the END's swap moves the vecs
     * between them, never the containers (kraftNodes, kraft.h). */
    _NODES_OLD(state)->run = KRAFT_RUN_OLD;
    _NODES_NEW(state)->run = KRAFT_RUN_NEW;
    /* Holds pointers to *kraftNode */
    NODES_OLD_NODES(state) = vecPtrNewGrowable(32, NULL);
    if (!NODES_OLD_NODES(state)) {
        D("CRITICAL: Failed to allocate NODES_OLD_NODES");
        return false;
    }

    NODES_NEW_NODES(state) = vecPtrNewGrowable(32, NULL);
    if (!NODES_NEW_NODES(state)) {
        D("CRITICAL: Failed to allocate NODES_NEW_NODES");
        vecPtrFree(NODES_OLD_NODES(state));
        return false;
    }

    state->knownPeers = vecPtrNewGrowable(8, NULL);
    if (!state->knownPeers) {
        D("CRITICAL: Failed to allocate knownPeers");
        vecPtrFree(NODES_OLD_NODES(state));
        vecPtrFree(NODES_NEW_NODES(state));
        return false;
    }
    vecPtrSetRetireSlotBuffers(state->knownPeers, true);

    /* The membership vecs are walked UNLOCKED by embedder reader
     * threads while this (writer) thread grows them; a grow must
     * therefore retire its old slot buffer rather than let realloc
     * free it under a reader's loaded pointer.  Node MEMORY has the
     * deferred-free graveyard for the same reason; this closes the
     * slot-ARRAY half of that hazard. */
    vecPtrSetRetireSlotBuffers(NODES_OLD_NODES(state), true);
    vecPtrSetRetireSlotBuffers(NODES_NEW_NODES(state), true);

    /* NO TALLY VECS.  The four `vec`s that used to live here — the
     * real-vote and pre-vote tallies for each configuration — are
     * RETIRED: the tally is now a FOLD the election owner performs over
     * one `_Atomic uint64_t` slot per voter, on the voter's own
     * `kraftNode` (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER, kraft.h).  With
     * them go three hazards that had no repair short of retirement: two
     * thread classes mutating one `vec`, `vecClear`'s owner-only
     * `memset` under a walker's scan, and — because these four were the
     * only growable vecs in this state that never received
     * `vecSetRetireSlotBuffers` — a realloc that would free the slot
     * buffer under an unlocked reader's loaded pointer once a group
     * passed 32 voters.  There is nothing to allocate and nothing to
     * free; a per-node slot costs 16 bytes and is zeroed by the node
     * allocator's own calloc. */
    return true;
}

bool kraftStateConstruct(kraftState *state) {
    if (!state) {
        return false;
    }

    if (state->constructed == KRAFT_STATE_CONSTRUCTED) {
        kraftLogLine("[KRAFT-INTEGRITY] state construct REFUSED: state "
                     "already constructed — a second construct would "
                     "overwrite live locks\n");
        return false;
    }

    /* calloc zero-fill is NOT a portable pthread_mutex_t init. */
    pthread_mutex_init(&state->logReadLock, NULL);
    /* THIS STATE'S OWNED-STATE ARENA, wired with the mutexes for the
     * same reason: an embedder's BY-VALUE singleton reaches no static
     * initialiser, so the gate, the idle stamp and the row lock have to
     * be assigned explicitly, and this constructor is the one funnel
     * every kraftState passes through before any thread that could enter
     * the gate or retire a row exists.  The idle stamp starts at 0,
     * which is older than every park instant — so a state that has never
     * had a reader relies on the drain's DIRECT depth sample, which
     * reads idle. */
    /* PER STATE, because the HOLD report's horizon is derived from this
     * state's election maximum (kraftNodeReleaseReportHorizonUs), which
     * the embedder configures after construction: the drain re-derives
     * it in the state's owner's pass, the one thread that reads it. */
    state->arenaDecl = kraftStateArenaDecl_;
    ownedArenaInit(&state->arena, &state->arenaDecl);
    /* THE BOUND'S PUBLISHED RECORD over its own storage, before any
     * thread can read it: no publication yet reads as no bound. */
    ownedSeqInit(&state->snapshotBoundRecord, &kraftSnapshotBoundRecordDecl_,
                 state, state->snapshotBoundRecordWords);

    /* THE MEMBERSHIP OBJECT'S ONE SECTION: its depth record and the
     * opener's token start empty.  A state that skipped this constructor
     * DECLINES the section outright (kraftMembershipMutateBegin's stamp
     * test), which is what keeps kraft's own single-threaded runners
     * working unchanged. */
    state->membershipDepth = 0;
    state->membershipDirty = false;
    state->membershipGenCounter = 0;
    /* THE LEARNER RULE starts with no latch; the journal starts
     * complete. */
    state->retireLatchSet = false;
    state->retireLatchEpoch = (kraftViewConfigEpoch){0};
    /* No bound record until a bound is placed: the destructor releases
     * this pointer, so a by-value state must start it NULL. */
    state->snapshot.boundEpoch = (kraftViewConfigEpoch){0};
    state->snapshot.boundEpochDigest = 0;
    state->snapshot.boundConfig = NULL;
    state->snapshot.boundConfigLen = 0;
    state->snapshot.lastIncludedDigest = 0;
    /* THE CHAIN starts at index 0 with the named seed and no position, not
     * yet vouched for: the owner's first chain step reads the store it
     * opened, and only an empty one makes this empty vector the chain of
     * the log (kraft.h, `logChain`).  The destructor releases the two
     * arrays, so a by-value state must start them NULL. */
    state->logChain.base = 0;
    state->logChain.baseDigest = KRAFT_LOG_CHAIN_SEED;
    state->logChain.at = NULL;
    state->logChain.count = 0;
    state->logChain.cap = 0;
    state->logChain.unfolded = false;
    state->logChain.vouched = false;
    state->logChain.answered = false;
    state->logChain.lost = false;
    state->logChain.brackets = 0;
    state->logChain.staged = false;
    state->logChain.stagedFrom = 0;
    state->logChain.stagedAt = NULL;
    state->logChain.stagedCount = 0;
    state->logChain.stagedCap = 0;
    state->configUndoPushFailed = 0;
    atomic_store_explicit(&state->configRefoldOwedFrom, 0,
                          memory_order_release);
    atomic_store_explicit(&state->config.testConfigUndoPushRefuseNext, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&state->membershipOwner, 0, memory_order_relaxed);
    /* THE VIEW CELL: one declaration for every state, this state's own
     * owner (the section predicate's subject) and this state's own arena
     * (what a displaced view retires into). */
    ownedCellInit(&state->membershipCell, &kraftMembershipCellDecl_, state,
                  &state->arena);
    atomic_store_explicit(&state->membershipGeneration, 0,
                          memory_order_relaxed);
    /* The scalar half starts EMPTY and un-owned: until the owner's first
     * take, every published record says "no owned tuple". */
    state->groupLast = (kraftGroupSnapshot){0};
    state->groupSeq = 0;
    state->groupLastPeerIds = NULL;
    state->groupLastPeers = NULL;
    state->groupLastHeardMs = NULL;
    state->groupLastPeerCount = 0;
    state->groupLastPeerCap = 0;
    /* NO OWNER REGISTERED until the embedder hands the state to one
     * (kraftStateOwnerSet): every caller is the owner. */
    atomic_store_explicit(&state->ownerId, 0, memory_order_relaxed);
    atomic_store_explicit(&state->offOwnerNamed, false, memory_order_relaxed);

    state->constructed = KRAFT_STATE_CONSTRUCTED;
    return true;
}

kraftState *kraftStateNew(void) {
    kraftState *state = zcalloc(1, sizeof(*state));
    if (state && !kraftStateConstruct(state)) {
        zfree(state);
        return NULL;
    }
    return state;
}

/* The stamp test both init functions run.  A state that did not come
 * from a constructor has zero-filled mutexes, and every acquire on
 * them fails; refusing here is the only place the fault can still be
 * named as a construction fault instead of surfacing later as an
 * eternal submit refusal on one arm and unserialized index minting on
 * the other. */
static bool kraftStateIsConstructed(const kraftState *state) {
    if (state && state->constructed == KRAFT_STATE_CONSTRUCTED) {
        return true;
    }

    kraftLogLine("[KRAFT-INTEGRITY] state init REFUSED: state not "
                 "constructed (kraftStateNew / kraftStateConstruct) — its "
                 "locks are zero-filled\n");
    return false;
}

bool kraftStateInitRaft(kraftState *state, const size_t ipCount,
                        kraftIp *const *ip, const kraftClusterId clusterId,
                        const kraftNodeId selfNodeId) {
    if (!kraftStateIsConstructed(state)) {
        return false;
    }

    /* COPY, NEVER ADOPT.  The caller's array stays the caller's, freed
     * however the caller allocated it; kraft releases only what it
     * allocated itself (kraftStateDestruct, zfree).  Adopting it made
     * every embedder that allocated with the system allocator, or freed
     * its array after init, corrupt the heap at destroy.
     * Copied before any field is written, so a failed copy keeps
     * nothing. */
    kraftIp **copies = NULL;
    if (ipCount > 0) {
        if (!ip) {
            return false;
        }
        copies = zcalloc(ipCount, sizeof(*copies));
        if (!copies) {
            return false;
        }
        for (size_t i = 0; i < ipCount; i++) {
            copies[i] = zcalloc(1, sizeof(kraftIp));
            if (!copies[i]) {
                for (size_t j = 0; j < i; j++) {
                    zfree(copies[j]);
                }
                zfree(copies);
                return false;
            }
            if (ip[i]) {
                *copies[i] = *ip[i];
            }
        }
    }
    state->initialIpsCount = ipCount;
    state->initialIps = copies;

    state->mode.runningAs = KRAFT_RUN_MODE_RAFT;

    /* Initialize configuration defaults */
    /* Pre-Vote Protocol (Raft thesis §9.6)
     * Bug fixes applied Nov 26:
     * - Bug #1: PRE_CANDIDATE now properly transitions to CANDIDATE
     * - Bug #2: Vote replies validated against election term
     * - Bug #3: Pre-vote replies validated against pre-vote term (prevents
     * double election) STILL DEBUGGING: Seed 1764198454 hangs with Pre-Vote
     * enabled but not disabled */
    state->config.enablePreVote = true; /* RE-ENABLED - Leader Completeness
                                           violation specific to Pre-Vote */
    state->config.enableLeadershipTransfer =
        true; /* Re-enabled after confirming not the cause */
    state->config.enableReadIndex =
        true; /* Linearizable reads via Raft §6.4.  pendingReads,
                 currentRound and lastConfirmedRound are the state's
                 owner's fields (INV-READINDEX-ROUND, kraft.h). */
    state->config.electionTimeoutMaxMs = KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS;
    state->config.learnerCatchupThreshold =
        KRAFT_LEARNER_CATCHUP_THRESHOLD_DEFAULT;
    /* No snapshot bound until a seat, a truncation or an install places
     * one, and no install pending.  No install authority either: that is
     * the embedder's `internals.snapshot.install_apply`, NULL until it
     * declares one (the install section, rpc.c). */
    state->snapshot.lastIncludedIndex = 0;
    state->snapshot.lastIncludedTerm = 0;
    state->snapshot.boundShape = KRAFT_BOUND_SHAPE_NONE;
    kraftStateSnapshotBoundPublish(state);
    state->snapshot.install.pending = false;
    state->snapshot.install.leaderId = 0;
    state->snapshot.install.frameTerm = 0;
    state->snapshot.install.covered = 0;
    state->snapshot.install.coveredTerm = 0;

    /* Initialize leadership transfer state */
    state->transfer.state = KRAFT_TRANSFER_NONE;
    state->transfer.targetId = 0;
    state->transfer.startTime = 0;
    state->transfer.timeout = 0;
    state->transfer.targetMatchIndex = 0;

    /* Initialize ReadIndex state (Raft thesis §6.4) */
    state->readIndex.pendingReads = NULL;
    state->readIndex.currentRound = 0;
    state->readIndex.lastConfirmedRound = 0;

    /* Add ourself to nodes so we know not to count ourself for replication */
    state->self = kraftNodeAllocateSelf(clusterId, selfNodeId);

    /* THE VIEW STAMP AT BIRTH: no configuration entry has taken effect
     * on a state that has not read its log yet, so the epoch is (0, 0).
     * Set explicitly rather than left to a calloc, because
     * kraftStateConstruct also serves states EMBEDDED in an embedder's
     * own struct, and a re-init of one must land on the same reading a
     * fresh allocation does.  The self seed below names no entry, which
     * is what (0, 0) says, and so states no digest. */
    state->viewConfigEpochTerm = 0;
    state->viewConfigEpochIndex = 0;
    state->viewConfigEpochDigest = 0;

    /* Add ourself to nodes list for accounting and vote regulation.
     * Bracketed like every other mutator — this runs on BOOT, and the
     * uniformity is the point: the section is what makes "every mutator
     * takes it" a property of the mechanism rather than a rule each
     * site is trusted to remember.  It also publishes the FIRST view,
     * so a walker that arrives before any membership change reads a
     * configuration rather than NULL. */
    kraftInitNodesInternal(state);
    kraftMembershipMutateBegin(state);
    kraftNodeForceVerify(_NODES_OLD(state), state->self);
    /* No write of the flag: the seed's own exit derives it (self is a
     * voter of NODES_OLD, so it reads eligible), and the first
     * published view carries that value.  A joiner withdraws the seed
     * (kraftStateSelfUnseat) and reads ineligible from that exit. */
    kraftMembershipMutateEnd(state);

    /* Initialize ReadIndex after nodes are set up (needs vec allocation) */
    kraftReadIndexInit(state);

    /* Initialize metrics */
    kraftMetricsInit(&state->metrics);

    return true;
}

bool kraftStateInitStandalone(kraftState *state) {
    if (!kraftStateIsConstructed(state)) {
        return false;
    }

    state->mode.runningAs = KRAFT_RUN_MODE_STANDALONE;

    /* Standalone IS its own quorum; always a voter.
     *
     * The one PRODUCT writer of the flag outside the membership section,
     * named as such at the field's docblock (kraft.h).  A standalone
     * state allocates no membership vecs (kraftInitNodesInternal is
     * RAFT-only), applies no configuration entry and never campaigns,
     * and it opens a section only at teardown (the detach funnel), so
     * the flag is no membership fact here and no decision reads it; the
     * store is one atomic store of an `_Atomic bool`. */
    state->selfVoterEligible = true;

    /* A standalone state runs no configuration entries and allocates no
     * membership vecs at all (kraftInitNodesInternal is RAFT-only), so
     * it has no view to compare: (0, 0) is the permanent, correct
     * reading for one. */
    state->viewConfigEpochTerm = 0;
    state->viewConfigEpochIndex = 0;
    state->viewConfigEpochDigest = 0;

    /* Add ourself to nodes since we are both the only "leader" and the
     * only node to exist here. Certain fields are tracked off the self
     * node, so we need it to exist. */
    state->self = kraftNodeAllocateSelf(0, 0);

    return true;
}

/* Public-API submit + apply pipeline.  See kraft.h for contract.
 *
 * Single-entry common-case wrapper around kraftLogAppendRow +
 * (in standalone mode) immediate commit/apply.  Multi-node
 * mode also broadcasts AppendEntries RPCs to followers; an
 * embedder whose state stays in standalone mode never takes
 * that branch, but the path is wired for multi-node
 * embedders. */
bool kraftStateIsLeader(const kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    if (state->mode.runningAs == KRAFT_RUN_MODE_STANDALONE) {
        return true;
    }
    return IS_LEADER(state->self);
}

bool kraftStateSelfUnseat(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    kraftMembershipMutateBegin(state);
    if (membershipTakeLeavesOpenRoundNoVoter_(state, state->self)) {
        /* The same refusal the retire door makes, for the same reason:
         * self is the last voter of the configuration an open round is
         * installing, and only the log closes that round. */
        const kraftRpcUniqueIndex start = state->jointConsensusStartIndex;
        const kraftRpcUniqueIndex end = state->jointConsensusEndIndex;
        kraftMembershipMutateEnd(state);
        kraftLogLine("[KRAFT-MEMBERSHIP] self unseat REFUSED: this node is "
                     "the last voter of the configuration an open round is "
                     "installing (START %" PRIu64 ", END %" PRIu64 ")\n",
                     (uint64_t)start, (uint64_t)end);
        return false;
    }
    bool removed = false;
    if (vecPtrContains(NODES_OLD_NODES(state), state->self)) {
        vecPtrRemoveValue(NODES_OLD_NODES(state), state->self);
        removed = true;
    }
    if (vecPtrContains(NODES_NEW_NODES(state), state->self)) {
        vecPtrRemoveValue(NODES_NEW_NODES(state), state->self);
        removed = true;
    }
    /* The seat init gave is withdrawn, and only a configuration entry
     * that names this node seats it again (the fold's seat of self).
     * The exit derives the flag from the now-empty membership. */
    kraftMembershipMutateEnd(state);
    return removed;
}

void kraftStateSelfRetireLatch(kraftState *state) {
    if (!state) {
        return;
    }
    kraftMembershipMutateBegin(state);
    state->retireLatchSet = true;
    state->retireLatchEpoch = (kraftViewConfigEpoch){
        .term = state->viewConfigEpochTerm,
        .index = state->viewConfigEpochIndex,
    };
    /* Nothing else is written: the exit's re-derivation reads the latch
     * and lowers the flag. */
    kraftMembershipMutateEnd(state);
}

void kraftStateHoldPosition(kraftState *state, const kraftRpcUniqueIndex index,
                            const kraftTerm term, const uint64_t digest) {
    if (!state || (index == 0 && state->heldIndex == 0)) {
        return;
    }
    kraftMembershipMutateBegin(state);
    state->heldIndex = index;
    state->heldTerm = index == 0 ? 0 : term;
    state->heldDigest = index == 0 ? 0 : digest;
    state->heldDenialTerm = 0;
    /* Nothing else is written: the exit's re-derivation reads the held
     * position and lowers the flag, or raises it at the end (index 0). */
    kraftMembershipMutateEnd(state);
}

bool kraftStateHeldPosition(const kraftState *state, kraftRpcUniqueIndex *index,
                            kraftTerm *term) {
    const bool held = state && state->heldIndex != 0;
    if (index) {
        *index = held ? state->heldIndex : 0;
    }
    if (term) {
        *term = held ? state->heldTerm : 0;
    }
    return held;
}

void kraftStateAcknowledgedFloorRaise(kraftState *state,
                                      const kraftRpcUniqueIndex index,
                                      const kraftTerm term) {
    if (!state || index == 0 || term == 0 ||
        (index <= state->ackFloorIndex && term <= state->ackFloorTerm)) {
        return;
    }
    kraftMembershipMutateBegin(state);
    if (index > state->ackFloorIndex) {
        state->ackFloorIndex = index;
    }
    if (term > state->ackFloorTerm) {
        state->ackFloorTerm = term;
    }
    /* Nothing else is written: the exit's re-derivation reads the floor
     * and lowers the flag. */
    kraftMembershipMutateEnd(state);
}

/* THE LEARNER RULE's breach rail (kraft.h, kraftLearnerRuleRefusesCandidacy).
 * MUST STAY ZERO.  Process-wide, as the membership rails are. */
static _Atomic uint64_t g_kraft_learner_breach_total = 0;

uint64_t kraftLearnerBreachTotal(void) {
    return atomic_load_explicit(&g_kraft_learner_breach_total,
                                memory_order_relaxed);
}

bool kraftLearnerRuleRefusesCandidacy(kraftState *state, const bool preVote) {
    if (!state) {
        return false;
    }

    /* ONE SECTION for the rule and the flag, so the two are read at one
     * instant: by construction the last exit wrote the flag from these
     * same inputs, and a flag that disagrees with them here was written,
     * or had an input written, outside the section.  The section is the
     * leaf: the campaign's own locks (the vote binding, the log read
     * lock) are taken only after this returns. */
    bool refuse = false;
    bool eligible = false;
    bool inSomeRun = false;
    kraftMembershipReadBegin(state);
    eligible = state->selfVoterEligible;
    inSomeRun = kraftLearnerRuleSelfInSomeRun_(state);
    refuse = eligible && !inSomeRun;
    kraftMembershipReadEnd(state);

    if (refuse) {
        atomic_fetch_add_explicit(&g_kraft_learner_breach_total, 1,
                                  memory_order_relaxed);
        kraftLogLine("[KRAFT-LEARNER] BREACH at the %s gate — a state "
                     "read eligible while its configuration names self in "
                     "neither run; the candidacy is REFUSED.  Something "
                     "wrote the flag or a membership input outside the "
                     "membership section; "
                     "cluster.identity.rebind.learner_breach_total\n",
                     preVote ? "pre-vote" : "election");
    }
    return refuse;
}

void kraftStateSelfVoterEligibleRawStoreForTest(kraftState *state,
                                                const bool eligible) {
    if (!state) {
        return;
    }
    state->selfVoterEligible = eligible;
}

bool kraftStateSelfVoterEligible(const kraftState *state) {
    /* NULL-safe: an unattached / not-yet-initialised state is treated as
     * ineligible so a caller that races init never mistakes garbage for
     * a voter. */
    return state ? state->selfVoterEligible : false;
}

/* Self's membership row in the published view, or NULL.
 *
 * The view marks exactly one row per set with `isSelf`, and a node
 * carried through a joint round appears once in each run — so the OLD
 * copy and the NEW copy are distinct rows and `inOld` / `inNew` on
 * EITHER answer both questions.  Returns the first `isSelf` row; both
 * carry the same flags by construction (the builder computes them with
 * `vecPtrContains` over both sets under the section). */
static const kraftMembershipMember *
kraftViewSelfRow_(const kraftMembershipHold *hold) {
    const size_t rows = kraftMembershipHoldRows(hold);
    for (size_t i = 0; i < rows; i++) {
        if (hold->view->members[i].isSelf) {
            return &hold->view->members[i];
        }
    }
    return NULL;
}

/* SELF'S OWN ROLE, FROM THE PUBLISHED VIEW.
 *
 * self is a voter iff some row marked `isSelf` carries the VOTER role.
 * A row's role is the role IN THE RUN THE ROW BELONGS TO, and a node
 * named by both runs of a joint round has two rows, so a node promoted
 * inside a joint round — a learner of C_old, a voter of C_new — answers
 * true through its C_new row, the same disjunction the learner rule
 * reads.  A learner answers false: it is in its run's SET (`inOld` /
 * `inNew` are set membership and are TRUE on a learner row), but it is
 * counted in no quorum and its log trails the commit index without
 * bound, so every caller that asks "voter" — the read classes, the
 * self-is-voter wire flag, the boot eligibility, the serving role —
 * must read the role and not the set.
 *
 * IT USED TO ASK `vecPtrContains(NODES_*_NODES(state), state->self)`,
 * which is a walk of the container the END's commit transition
 * REPLACES.  The reader is not the mutator: an embedder's RPC encoder
 * can call this once per ENCODED FRAME, on its transport loop, on its
 * tick, on a worker thread and at boot — the highest-frequency
 * unsynchronised walk of these containers in the tree.  The question is
 * a pure VALUE question, so the view answers it completely and from ONE
 * instant, where two container walks could straddle the fold between
 * them and report self in neither set. */
bool kraftStateSelfIsVoterInConfig(const kraftState *state) {
    if (!state || !state->self) {
        return false;
    }

    KRAFT_MEMBERSHIP_HOLD(hold, (kraftState *)state);
    const size_t rows = kraftMembershipHoldRows(&hold);
    for (size_t i = 0; i < rows; i++) {
        const kraftMembershipMember *const m = &hold.view->members[i];
        if (m->isSelf && m->role == KRAFT_MEMBER_VOTER) {
            return true;
        }
    }
    return false;
}

bool kraftStateSelfIsInJointNew(const kraftState *state) {
    if (!state || !state->self) {
        return false;
    }

    KRAFT_MEMBERSHIP_HOLD(hold, (kraftState *)state);
    const kraftMembershipMember *const self = kraftViewSelfRow_(&hold);
    return self && self->inNew;
}

bool kraftStateSelfIsNamed(const kraftState *state) {
    if (!state || !state->self) {
        return false;
    }

    /* A row marked `isSelf` exists exactly when self is in the OLD run or
     * the NEW run of the view (the builder marks one row per run that
     * holds self), in whatever role. */
    KRAFT_MEMBERSHIP_HOLD(hold, (kraftState *)state);
    return kraftViewSelfRow_(&hold) != NULL;
}

bool kraftStateSelfRetired(kraftState *state) {
    if (!state) {
        return false;
    }
    /* The latch fields are section-owned and the epoch is written inside
     * the section, so one read section answers both at one instant —
     * through the rule's own `retired` term, not a second spelling of it
     * (kraft.h, INV-KRAFT-LEARNER-RULE). */
    kraftMembershipReadBegin(state);
    const bool retired = kraftLearnerRuleRetired_(state);
    kraftMembershipReadEnd(state);
    return retired;
}

/* ════════════════════════════════════════════════════════════════════
 * THE CANDIDATE-CONFIGURATION VISITOR (contract at its declaration in
 * kraft.h).
 *
 * THE SIMULATION.  Values only: two id lists (the simulated OLD and
 * NEW vecs) and the two simulated phase indices, seeded from the live
 * object and walked DOWN the journal.  Each step is the exact inverse
 * kraft performs for that record:
 *
 *   START (configUndoApplyStart): NEW is cleared and the window index
 *     restored to the record's `priorStartIndex`; OLD is untouched and
 *     the END index is not a START's to move.
 *   END (configUndoApplyEnd): a journaled END names the OPEN phase (no
 *     record stands at or below an END whose swap ran), so the runs
 *     still hold C_old and C_new and the revert is the index restore
 *     alone: the window reopens at `priorJointStart` and the END index
 *     clears.  The record's surviving slots give the scrubbed ids it
 *     reports, a scrubbed (NULL) slot dropped exactly as the revert
 *     drops it.
 *
 * A truncation at index i takes every record at or above i (the
 * truncation taker pops the tail, descending), so the configuration
 * that truncation leaves is the simulation's state after the record at
 * i — which is what is emitted for that record.
 * ════════════════════════════════════════════════════════════════════ */

typedef struct kraftCandIds_ {
    uint64_t *ids;
    uint32_t len;
} kraftCandIds_;

static void kraftCandIdsFree_(kraftCandIds_ *l) {
    zfree(l->ids);
    l->ids = NULL;
    l->len = 0;
}

static bool kraftCandIdsFromVec_(vecPtr *v, kraftCandIds_ *out) {
    out->ids = NULL;
    out->len = 0;
    const uint32_t n = v ? (uint32_t)vecPtrCount(v) : 0u;
    if (n == 0) {
        return true;
    }
    out->ids = zcalloc(n, sizeof(*out->ids));
    if (!out->ids) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(v, i, &raw) == VEC_OK && raw) {
            out->ids[out->len++] = (uint64_t)((const kraftNode *)raw)->nodeId;
        }
    }
    return true;
}

/* One captured configuration: the public shape plus the one allocation
 * its three id arrays live in. */
typedef struct kraftCandCapture_ {
    kraftCandidateConfig cfg;
    uint64_t *storage;
} kraftCandCapture_;

/* Capture one configuration of the simulated object, with the run shape
 * kraftQuorumViewSets computes from the same two indices. */
static bool kraftCandCaptureOne_(kraftCandCapture_ *out, const bool isView,
                                 const kraftRpcUniqueIndex recordIdx,
                                 const kraftConfigUndoKind recordKind,
                                 const kraftCandIds_ *simOld,
                                 const kraftCandIds_ *simNew,
                                 const kraftRpcUniqueIndex simStart,
                                 const kraftRpcUniqueIndex simEnd,
                                 const kraftCandIds_ *scrubbed) {
    const kraftCandIds_ *runs[2] = {NULL, NULL};
    uint32_t runCount = 1;
    if (simStart != 0) {
        runs[0] = simOld;
        if (simNew->len != 0) {
            runs[1] = simNew;
            runCount = 2;
        }
    } else if (simEnd != 0) {
        runs[0] = simNew;
    } else {
        runs[0] = simOld;
    }

    const size_t total = (size_t)runs[0]->len +
                         (runCount == 2 ? (size_t)runs[1]->len : 0u) +
                         (size_t)scrubbed->len;
    memset(out, 0, sizeof(*out));
    if (total > 0) {
        out->storage = zcalloc(total, sizeof(*out->storage));
        if (!out->storage) {
            return false;
        }
    }

    size_t at = 0;
    out->cfg.isView = isView;
    out->cfg.recordIdx = recordIdx;
    out->cfg.recordKind = recordKind;
    out->cfg.runCount = runCount;
    for (uint32_t r = 0; r < runCount; r++) {
        out->cfg.runIds[r] = out->storage ? out->storage + at : NULL;
        out->cfg.runLen[r] = runs[r]->len;
        if (runs[r]->len) {
            memcpy(out->storage + at, runs[r]->ids,
                   (size_t)runs[r]->len * sizeof(*out->storage));
            at += runs[r]->len;
        }
    }
    out->cfg.scrubbedIds = scrubbed->len ? out->storage + at : NULL;
    out->cfg.scrubbedCount = scrubbed->len;
    if (scrubbed->len) {
        memcpy(out->storage + at, scrubbed->ids,
               (size_t)scrubbed->len * sizeof(*out->storage));
    }
    return true;
}

/* One END record's scrubbed C_old ids: a slot whose pointer the detach
 * funnel NULLed still names its member by the record's value copy
 * (`priorOldIds`).  A record whose id copy failed names none (the
 * journal is then counted incomplete). */
static bool kraftCandEndRecordIds_(const kraftConfigUndo *rec,
                                   kraftCandIds_ *scrubbed) {
    scrubbed->ids = NULL;
    scrubbed->len = 0;
    if (rec->priorOldCount == 0 || !rec->priorOldNodes || !rec->priorOldIds) {
        return true;
    }
    scrubbed->ids = zcalloc(rec->priorOldCount, sizeof(*scrubbed->ids));
    if (!scrubbed->ids) {
        return false;
    }
    for (size_t i = 0; i < rec->priorOldCount; i++) {
        if (!rec->priorOldNodes[i]) {
            scrubbed->ids[scrubbed->len++] = rec->priorOldIds[i];
        }
    }
    return true;
}

bool kraftMembershipCandidateConfigsVisit(
    kraftState *state, const kraftRpcUniqueIndex aboveIdx,
    kraftCandidateConfigVisitor visit, void *ctx, bool *out_complete,
    kraftRpcUniqueIndex *out_lastCommittedTransition) {
    if (out_complete) {
        *out_complete = false;
    }
    if (out_lastCommittedTransition) {
        *out_lastCommittedTransition = 0;
    }
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return false;
    }

    kraftCandCapture_ *caps = NULL;
    size_t capCount = 0;
    bool ok = true;
    bool complete = false;
    kraftRpcUniqueIndex lastCommitted = 0;
    kraftCandIds_ simOld = {0};
    kraftCandIds_ simNew = {0};
    const kraftCandIds_ none = {0};

    /* THE BOUND, read before the section: its reader takes no lock and a
     * bound only rises, so a bound raised during the visit can only make
     * `complete` more conservative. */
    kraftRpcUniqueIndex boundIdx = 0;
    kraftStateSnapshotBoundRead(state, &boundIdx, NULL, NULL);

    /* ── CAPTURE, under one read section ─────────────────────────────── */
    kraftMembershipReadBegin(state);
    const size_t journalLen = state->configUndoCount;
    lastCommitted = journalLen > 0 ? state->configUndo[0].priorViewEpoch.index
                                   : state->viewConfigEpochIndex;
    /* COMPLETE means every configuration a removal can still restore is
     * enumerated.  The journal enumerates the transitions it holds; the
     * newest one it does NOT hold is `lastCommitted` (each record's prior
     * epoch is the previous record's index, so the first record's prior
     * epoch — or the view's, with an empty journal — is that
     * transition).  Every removal is above commitIndex and above the
     * bound, so that transition is safe exactly when it is at or below
     * them; above them it is one a removal can take back by the prefix
     * re-fold, which this visitor does not enumerate (a completion
     * without its commit in the log; a whole entry above commit). */
    const kraftRpcUniqueIndex commitIdx = kraftStateCommitIndexRelaxed(state);
    const kraftRpcUniqueIndex frontier =
        commitIdx > boundIdx ? commitIdx : boundIdx;
    complete = state->configUndoPushFailed == 0 && lastCommitted <= frontier;

    caps = zcalloc(journalLen + 1, sizeof(*caps));
    ok = caps && kraftCandIdsFromVec_(NODES_OLD_NODES(state), &simOld) &&
         kraftCandIdsFromVec_(NODES_NEW_NODES(state), &simNew);
    kraftRpcUniqueIndex simStart = state->jointConsensusStartIndex;
    kraftRpcUniqueIndex simEnd = state->jointConsensusEndIndex;

    if (ok) {
        ok = kraftCandCaptureOne_(&caps[capCount], /*isView=*/true, 0,
                                  KRAFT_CFG_UNDO_START, &simOld, &simNew,
                                  simStart, simEnd, &none);
        capCount += ok ? 1 : 0;
    }

    for (size_t r = journalLen; ok && r-- > 0;) {
        const kraftConfigUndo *rec = &state->configUndo[r];
        if (rec->idx <= aboveIdx) {
            break; /* ascending journal: every lower record is at or below */
        }
        kraftCandIds_ scrubbed = {0};
        if (rec->kind == KRAFT_CFG_UNDO_START) {
            kraftCandIdsFree_(&simNew);
            simStart = rec->priorStartIndex;
        } else {
            /* An END record names the open phase (no record stands at
             * or below an END whose swap ran), so its revert is the
             * index restore alone. */
            if (!kraftCandEndRecordIds_(rec, &scrubbed)) {
                ok = false;
                break;
            }
            simStart = rec->priorJointStart;
            simEnd = 0;
        }
        ok = kraftCandCaptureOne_(&caps[capCount], /*isView=*/false, rec->idx,
                                  rec->kind, &simOld, &simNew, simStart, simEnd,
                                  &scrubbed);
        capCount += ok ? 1 : 0;
        kraftCandIdsFree_(&scrubbed);
    }
    kraftMembershipReadEnd(state);
    kraftCandIdsFree_(&simOld);
    kraftCandIdsFree_(&simNew);

    /* ── VISIT, under no kraft lock ──────────────────────────────────── */
    if (ok) {
        if (out_complete) {
            *out_complete = complete;
        }
        if (out_lastCommittedTransition) {
            *out_lastCommittedTransition = lastCommitted;
        }
        for (size_t i = 0; visit && i < capCount; i++) {
            visit(&caps[i].cfg, ctx);
        }
    }
    for (size_t i = 0; i < capCount; i++) {
        zfree(caps[i].storage);
    }
    zfree(caps);
    return ok;
}

uint64_t kraftStateConfigUndoPushFailed(const kraftState *state) {
    return state ? state->configUndoPushFailed : 0;
}

void kraftConfigUndoPushRefuseNextSet(kraftState *state, const uint32_t count) {
    if (!state) {
        return;
    }
    atomic_store_explicit(&state->config.testConfigUndoPushRefuseNext, count,
                          memory_order_relaxed);
}

/* ====================================================================
 * Peer-liveness oracle (per-node lastContact)
 *
 * kraftRpcProcess stamps `rpc->src->lastContact` on
 * EVERY received RPC, so at steady state a live peer's lastContact is
 * refreshed at heartbeat cadence (leader side: AE replies — including
 * IDX_TERM_MISMATCH rejections from a catching-up follower, which is
 * why "lagging but talking" counts as ALIVE; follower side: the
 * leader's AppendEntries).  A dead/partitioned peer's lastContact
 * stops advancing immediately.  This is the consensus-layer liveness
 * truth: unlike embedder side-channels (which may be quiet on an idle
 * cluster), kraft's own heartbeat traffic guarantees a live peer is
 * never silent for more than a few heartbeat intervals.
 * ==================================================================== */

/* THE ONE WALK from an id to a live node of this state; the contract,
 * including the caller's own reader-gate bracket, is at the declaration
 * in kraft.h. */
kraftNode *kraftStateNodeByIdLocked(kraftState *state, kraftNodeId nodeId) {
    if (!state) {
        return NULL;
    }
    kraftStateNodeLookupNoteGate(state, "kraftStateNodeByIdLocked");
    vecPtr *arrays[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (int a = 0; a < 2; a++) {
        if (!arrays[a]) {
            continue;
        }
        const uint32_t count = vecPtrCount(arrays[a]);
        for (uint32_t i = 0; i < count; i++) {
            kraftNode *node = NULL;
            if (vecPtrGet(arrays[a], i, (void **)&node) != VEC_OK || !node) {
                continue;
            }
            if (node->nodeId == nodeId) {
                return node;
            }
        }
    }
    return NULL;
}

/* Milliseconds since this node last received ANY RPC from `nodeId`.
 * Returns 0 for self (always in contact with ourselves), UINT64_MAX
 * for an unknown node or one that has never made contact — callers
 * treat "never heard from" as maximally silent, never as fresh.
 *
 * ONE WALK IN THE TREE: the container search is kraftStateNodeByIdLocked
 * and the arms below it (isOurself, lastContact) are this function's
 * own.  The bracket is taken HERE because the resolver publishes no
 * hold and the node is dereferenced after it answers — both gate calls
 * are non-blocking, so this stays legal on every thread class that
 * already asks this question. */
uint64_t kraftNodeSilenceMs(kraftState *state, uint64_t nodeId) {
    if (!state || !state->self) {
        return UINT64_MAX;
    }
    if (state->self->nodeId == nodeId) {
        return 0;
    }
    uint64_t silence = UINT64_MAX;
    kraftStateNodeReadersEnter(state);
    kraftNode *node = kraftStateNodeByIdLocked(state, (kraftNodeId)nodeId);
    if (node) {
        if (node->isOurself) {
            silence = 0;
        } else {
            /* ONE acquire load, then arithmetic on the LOCAL: the
             * stamp is written by the state's owner, and re-reading
             * it between the zero test and the subtraction would let
             * a frame landing in the gap turn "never heard from"
             * into a silence measured against a stamp the test never
             * saw. */
            const uint64_t contact =
                (uint64_t)kraftNodeLastContactAcquire(node);
            if (contact == 0) {
                silence = UINT64_MAX; /* never heard from */
            } else {
                /* ON THE INTAKE CLOCK: a frame of this peer's still
                 * waiting in the embedder's queue is not silence. */
                const uint64_t now = kraftStateIntakeMs(state);
                silence = now > contact ? now - contact : 0;
            }
        }
    }
    kraftStateNodeReadersExit(state);
    return silence;
}

/* ====================================================================
 * PARTICIPATION, COMMIT and group MEMBERSHIP accessors
 *
 * Each reads the field kraft ALREADY owns.  They exist so an embedder
 * that must ask "will this peer participate", "does it hold the log"
 * or "is it a voter here" spells each question by name against one
 * producer, instead of deriving all three from silence.
 * ==================================================================== */

void kraftStateParticipationSet(kraftState *state, kraftParticipation p) {
    if (!state) {
        return;
    }
    atomic_store_explicit(&state->config.participation, p,
                          memory_order_release);
}

kraftParticipation kraftStateParticipation(const kraftState *state) {
    if (!state) {
        return KRAFT_PARTICIPATION_ACTIVE;
    }
    return atomic_load_explicit(&state->config.participation,
                                memory_order_acquire);
}

/* Walk BOTH membership sets — joint consensus is judged the way the
 * quorum probe judges it — and hand the caller the node it names.
 * NULL when the id is not a member of this state at all, which is the
 * caller's cannot-judge. */
static kraftNode *kraftFindMemberNode_(kraftState *state, uint64_t nodeId) {
    if (!state) {
        return NULL;
    }
    kraftStateNodeLookupNoteGate(state, "kraftFindMemberNode_");
    vecPtr *arrays[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (int a = 0; a < 2; a++) {
        if (!arrays[a]) {
            continue;
        }
        const uint32_t count = vecPtrCount(arrays[a]);
        for (uint32_t i = 0; i < count; i++) {
            kraftNode *node = NULL;
            if (vecPtrGet(arrays[a], i, (void **)&node) != VEC_OK || !node) {
                continue;
            }
            if (node->nodeId == nodeId) {
                return node;
            }
        }
    }
    return NULL;
}

bool kraftNodeParticipation(kraftState *state, uint64_t nodeId,
                            kraftParticipation *out) {
    if (!state || !out) {
        return false;
    }
    if (state->self && state->self->nodeId == nodeId) {
        *out = kraftStateParticipation(state);
        return true;
    }
    KRAFT_NODE_READERS_HOLD(state); /* resolve and read, one hold */
    const kraftNode *node = kraftFindMemberNode_(state, nodeId);
    if (!node) {
        return false;
    }
    /* ACQUIRE: a PAUSED announcement withholds this peer's vote and is
     * read as a decision by the quorum oracles, so it must be paired
     * with the transport loop's release of the frame that carried it. */
    *out = kraftNodeParticipationAcquire(node);
    return true;
}

bool kraftNodeIsCurrent(kraftState *state, uint64_t nodeId, bool *out_current) {
    if (!state || !out_current) {
        return false;
    }
    if (state->self && state->self->nodeId == nodeId) {
        /* The leader's log IS the log, and a follower asking about
         * itself is asking about the copy it reads from. */
        *out_current = true;
        return true;
    }
    KRAFT_NODE_READERS_HOLD(state); /* resolve and read, one hold */
    kraftNode *node = kraftFindMemberNode_(state, nodeId);
    if (!node) {
        return false;
    }
    const uint64_t match = (uint64_t)atomic_load_explicit(
        &node->consensus.leaderData.matchIndex, memory_order_relaxed);
    /* ACQUIRE: "this peer holds the committed log" is a placement and
     * routing decision, so the commit frontier it is measured against
     * must be paired with the apply loop's release. */
    *out_current = match >= (uint64_t)kraftStateCommitIndexAcquire(state);
    return true;
}

kraftRpcUniqueIndex kraftStateMatchIndexOf(kraftState *state, uint64_t nodeId) {
    if (!state || nodeId == 0 ||
        (state->self && state->self->nodeId == nodeId)) {
        return 0;
    }
    /* Resolve and read inside ONE hold: the record is the node's,
     * and the node is released only behind its readers. */
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *node = kraftFindMemberNode_(state, nodeId);
    if (!node) {
        return 0;
    }
    /* ACQUIRE, as the record's decision-gating readers load it. */
    return atomic_load_explicit(&node->consensus.leaderData.matchIndex,
                                memory_order_acquire);
}

/* THE TWO SET QUESTIONS FOLLOW THE SECTION SPLIT of the membership
 * scalars above (kraftViewScalarsFromLiveFields_), for the same reason:
 * the sets and each member's role words are written only inside a
 * section, by its opener.  The opener therefore reads the live sets,
 * which hold what it is about to change or has just changed; every
 * other thread reads ONE published view, so its answer is one
 * configuration's and it touches no word the opener is writing.  A
 * state with no view yet has completed no section, and nothing else
 * runs against it, so the live body is the only answer there is. */
bool kraftNodeIsMember(kraftState *state, uint64_t nodeId) {
    if (state && !kraftViewScalarsFromLiveFields_(state)) {
        KRAFT_MEMBERSHIP_HOLD(hold, state);
        if (hold.view) {
            const uint64_t selfId =
                state->self ? (uint64_t)state->self->nodeId : 0;
            return kraftMembershipViewRowForId(hold.view, KRAFT_RUN_OLD, nodeId,
                                               selfId) != NULL ||
                   kraftMembershipViewRowForId(hold.view, KRAFT_RUN_NEW, nodeId,
                                               selfId) != NULL;
        }
    }
    KRAFT_NODE_READERS_HOLD(state); /* the walk derefs members */
    return kraftFindMemberNode_(state, nodeId) != NULL;
}

bool kraftNodeIsVoter(kraftState *state, uint64_t nodeId) {
    if (state && !kraftViewScalarsFromLiveFields_(state)) {
        KRAFT_MEMBERSHIP_HOLD(hold, state);
        if (hold.view) {
            /* BOTH RUNS' ROWS: a member being promoted is one node with
             * a learner row in the old run and a voter row in the new
             * one, and it is a voter of this state. */
            const uint64_t selfId =
                state->self ? (uint64_t)state->self->nodeId : 0;
            const kraftMembershipMember *const oldRow =
                kraftMembershipViewRowForId(hold.view, KRAFT_RUN_OLD, nodeId,
                                            selfId);
            const kraftMembershipMember *const newRow =
                kraftMembershipViewRowForId(hold.view, KRAFT_RUN_NEW, nodeId,
                                            selfId);
            return (oldRow && oldRow->role == KRAFT_MEMBER_VOTER) ||
                   (newRow && newRow->role == KRAFT_MEMBER_VOTER);
        }
    }
    KRAFT_NODE_READERS_HOLD(state); /* the walk derefs members */
    const kraftNode *node = kraftFindMemberNode_(state, nodeId);
    if (!node) {
        return false;
    }
    vecPtr *const oldNodes = NODES_OLD_NODES(state);
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    return (oldNodes && vecPtrContains(oldNodes, (void *)node) &&
            kraftNodeIsVoterIn(node, KRAFT_RUN_OLD)) ||
           (newNodes && vecPtrContains(newNodes, (void *)node) &&
            kraftNodeIsVoterIn(node, KRAFT_RUN_NEW));
}

const kraftMembershipMember *
kraftMembershipViewRowForId(const kraftMembershipView *view, kraftMemberRun run,
                            uint64_t nodeId, uint64_t selfId) {
    if (!view || nodeId == 0) {
        return NULL;
    }
    const uint32_t from = run == KRAFT_RUN_OLD ? 0u : view->oldCount;
    const uint32_t to =
        run == KRAFT_RUN_OLD ? view->oldCount : view->oldCount + view->newCount;
    for (uint32_t i = from; i < to; i++) {
        const kraftMembershipMember *row = &view->members[i];
        const uint64_t id = row->isSelf ? selfId : (uint64_t)row->nodeId;
        if (id == nodeId) {
            return row;
        }
    }
    return NULL;
}

/* THE CONTACT SURVEY (kraft.h): a majority of voters of every quorum set
 * the phase names (self counts; both OLD and NEW majorities under joint
 * consensus) has made contact within `windowMs`, and a voter counts
 * toward it only by a lastContact stamp inside the window
 * (INV-CHECK-QUORUM-COUNTS-ONLY-A-STAMP).  A voter never heard from is
 * no contact, for every reader; it is reported as its own population. */
void kraftQuorumSurveyContact(kraftState *state, uint64_t windowMs,
                              kraftQuorumContactSurvey *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!state || !state->self) {
        return;
    }
    /* THE quorum sets for the current configuration phase (rpc.h): both
     * majorities inside a joint window, C_new alone once the round's END
     * is appended.  Judging reachability against C_old for a
     * configuration the log already replaced would report a departing
     * dead voter as an unreachable quorum. */
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    kraftQuorumViewRun runs[2];
    const uint32_t runCount = kraftQuorumViewSets(hold.view, runs);
    /* ONE `now` for the whole survey, read on the INTAKE clock
     * (kraftInternals.clock.intakeUs): every frame taken in for this
     * state before it has run, so a voter whose reply still waits in the
     * embedder's queue is not counted silent.  Re-sampling per node lets
     * the clock advance mid-walk, so two voters carrying the same stamp
     * could land on opposite sides of the window in one evaluation. */
    const uint64_t now = kraftStateIntakeMs(state);
    bool everySetHasMajority = true;
    for (uint32_t s = 0; s < runCount; s++) {
        const uint32_t n = runs[s].count;
        if (n == 0) {
            continue; /* empty run imposes no quorum requirement */
        }
        out->setsEvaluated++;
        out->voters += n;
        uint32_t alive = 0;
        for (uint32_t i = 0; i < n; i++) {
            const kraftMembershipMember *row = &runs[s].rows[i];
            if (row->isSelf) {
                alive++; /* self always counts */
                continue;
            }
            const kraftNode *node = kraftMembershipRowNode(&hold, row);
            if (!node) {
                continue;
            }
            /* NEVER HEARD FROM is reported as its own population, with no
             * elapsed time to measure, and it is never contact. */
            const uint64_t contact =
                (uint64_t)kraftNodeLastContactAcquire(node);
            if (contact == 0) {
                out->unknownVoters++;
                continue;
            }
            const uint64_t silence = now > contact ? now - contact : 0;
            if (silence <= windowMs) {
                alive++;
                continue;
            }
            out->silentVoters++;
            if (silence > out->maxSilentMs) {
                out->maxSilentMs = silence;
            }
        }
        if (!(alive > n / 2)) {
            everySetHasMajority = false;
        }
    }
    out->majorityInEverySet = everySetHasMajority;
}

/* One-writer-per-term refusals, summed across every leader-side append
 * path.  See the kraftNoteSubmitRefusedTermAdvanced contract. */
static _Atomic uint64_t g_submits_refused_term_advanced = 0;

void kraftNoteSubmitRefusedTermAdvanced(void) {
    atomic_fetch_add_explicit(&g_submits_refused_term_advanced, 1,
                              memory_order_relaxed);
}

uint64_t kraftSubmitsRefusedTermAdvancedTotal(void) {
    return atomic_load_explicit(&g_submits_refused_term_advanced,
                                memory_order_relaxed);
}

/* Deposed-between-re-test-and-send refusals at the leader send
 * chokepoint.  See the kraftNoteSubmitRefusedDeposedMidSubmit contract. */
static _Atomic uint64_t g_submits_refused_deposed_mid_submit = 0;

void kraftNoteSubmitRefusedDeposedMidSubmit(void) {
    atomic_fetch_add_explicit(&g_submits_refused_deposed_mid_submit, 1,
                              memory_order_relaxed);
}

uint64_t kraftSubmitsRefusedDeposedMidSubmitTotal(void) {
    return atomic_load_explicit(&g_submits_refused_deposed_mid_submit,
                                memory_order_relaxed);
}

/* Transfer write-freeze refusals, summed across both leader-side append
 * paths.  See the kraftNoteSubmitRefusedTransferBlocked contract. */
static _Atomic uint64_t g_submits_refused_transfer_blocked = 0;

void kraftNoteSubmitRefusedTransferBlocked(void) {
    atomic_fetch_add_explicit(&g_submits_refused_transfer_blocked, 1,
                              memory_order_relaxed);
}

uint64_t kraftSubmitsRefusedTransferBlockedTotal(void) {
    return atomic_load_explicit(&g_submits_refused_transfer_blocked,
                                memory_order_relaxed);
}

bool kraftStepDownIfLeader(kraftState *state) {
    if (!state || !state->self || !IS_LEADER(state->self)) {
        return false;
    }
    /* THROUGH THE CANONICAL FUNNEL (rpc.c), which owns role + transfer
     * marker + BOTH timers.  The leader pointer goes to the honest
     * NULL-unknown first: a deposed leader must not keep reporting
     * itself, since readIndex forwards and STATS both consume it.
     *
     * The comment that stood here claimed "the follower election timer
     * re-arms through the normal follower flow".  THERE IS NO SUCH
     * FLOW.  Timers move only where code moves them, and the sole arm
     * site outside the funnel is the dispatcher's AppendEntries branch
     * — which requires an inbound current-term AppendEntries, i.e. it
     * requires the very election this node was supposed to be able to
     * start.  A voluntary step-down therefore produced a follower with
     * NO election slot armed: silent, passive, and unable to campaign
     * until some other node happened to win without it. */
    state->leader = NULL;
    kraftStepDownToFollower(state);
    return true;
}

/* Log-fork detections on the follower append path.  A same-term fork at an
 * UNCOMMITTED index is legal Raft repair (leader authoritative: truncate and
 * overwrite) and is tallied separately from a conflict at a COMMITTED index
 * (either term shape), which is reachable only when a durability lie or a
 * forced quorum was observed (kraft.h, the declaration). */
static _Atomic uint64_t g_log_fork_self_healed = 0;
static _Atomic uint64_t g_log_fork_committed_conflict = 0;

void kraftNoteLogForkSelfHealed(void) {
    atomic_fetch_add_explicit(&g_log_fork_self_healed, 1, memory_order_relaxed);
}

void kraftNoteLogForkCommittedConflict(void) {
    atomic_fetch_add_explicit(&g_log_fork_committed_conflict, 1,
                              memory_order_relaxed);
}

uint64_t kraftLogForkSelfHealedTotal(void) {
    return atomic_load_explicit(&g_log_fork_self_healed, memory_order_relaxed);
}

uint64_t kraftLogForkCommittedConflictTotal(void) {
    return atomic_load_explicit(&g_log_fork_committed_conflict,
                                memory_order_relaxed);
}

/* Self-authored truncations (kraft.h contract): the deposed-leader tail
 * a live leader's AppendEntries removes.  Legal Raft, deliberately
 * produced by every churn ladder — a COUNTER, never a rail — and the
 * precondition of the acked-truncated-write class, which had no
 * numeric surface at all before it. */
static _Atomic uint64_t g_log_truncated_self_authored = 0;

void kraftNoteLogTruncatedSelfAuthored(void) {
    atomic_fetch_add_explicit(&g_log_truncated_self_authored, 1,
                              memory_order_relaxed);
}

uint64_t kraftLogTruncatedSelfAuthoredTotal(void) {
    return atomic_load_explicit(&g_log_truncated_self_authored,
                                memory_order_relaxed);
}

/* Membership rollback on log truncation (kraft.h contract).  The first
 * counts Ongaro §4.1's revert running normally; the second counts the
 * unreachable-by-construction repair arm and MUST STAY ZERO. */
static _Atomic uint64_t g_config_transitions_rolled_back = 0;
static _Atomic uint64_t g_joint_window_rolled_back_stale = 0;

void kraftNoteConfigTransitionRolledBack(void) {
    atomic_fetch_add_explicit(&g_config_transitions_rolled_back, 1,
                              memory_order_relaxed);
}

uint64_t kraftConfigTransitionsRolledBackTotal(void) {
    return atomic_load_explicit(&g_config_transitions_rolled_back,
                                memory_order_relaxed);
}

void kraftNoteJointWindowRolledBackStale(void) {
    atomic_fetch_add_explicit(&g_joint_window_rolled_back_stale, 1,
                              memory_order_relaxed);
}

uint64_t kraftJointWindowRolledBackStaleTotal(void) {
    return atomic_load_explicit(&g_joint_window_rolled_back_stale,
                                memory_order_relaxed);
}

/* THE JOINT-END FAMILY (kraft.h contract, INV-JOINT-ONE-END).  Owned
 * here so there is ONE owner per number: the producer lives in
 * rpcLeader.c, the five apply arms in rpc.c, and the embedder reads
 * them through the getters rather than keeping a tally of its own. */
static _Atomic uint64_t g_joint_end_appended = 0;
static _Atomic uint64_t g_joint_end_reemitted = 0;
static _Atomic uint64_t g_joint_end_refused_already_ended = 0;
static _Atomic uint64_t g_joint_end_duplicate_applied = 0;
static _Atomic uint64_t g_joint_end_after_finalize = 0;
static _Atomic uint64_t g_joint_end_orphaned_window = 0;
static _Atomic uint64_t g_joint_end_widowed = 0;
static _Atomic uint64_t g_joint_end_malformed = 0;
/* THE DEPARTING LEADER'S PUBLICATION
 * (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT).  Written
 * from the END's commit transition on the one node whose own removal
 * that commit establishes; read from STATS.  Contract in kraft.h beside
 * the rest of this family. */
static _Atomic uint64_t g_joint_end_self_removed_publish = 0;
static _Atomic uint64_t g_joint_end_self_removed_publish_uncontacted = 0;
static _Atomic uint64_t g_joint_end_self_removed_publish_failed = 0;

void kraftNoteJointEndAppended(const bool byTickDriver) {
    atomic_fetch_add_explicit(&g_joint_end_appended, 1, memory_order_relaxed);
    if (byTickDriver) {
        atomic_fetch_add_explicit(&g_joint_end_reemitted, 1,
                                  memory_order_relaxed);
    }
}

void kraftNoteJointEndRefusedAlreadyEnded(void) {
    atomic_fetch_add_explicit(&g_joint_end_refused_already_ended, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndDuplicateApplied(void) {
    atomic_fetch_add_explicit(&g_joint_end_duplicate_applied, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndAfterFinalize(void) {
    atomic_fetch_add_explicit(&g_joint_end_after_finalize, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndOrphanedWindow(void) {
    atomic_fetch_add_explicit(&g_joint_end_orphaned_window, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndWidowed(void) {
    atomic_fetch_add_explicit(&g_joint_end_widowed, 1, memory_order_relaxed);
}

void kraftNoteJointEndMalformed(void) {
    atomic_fetch_add_explicit(&g_joint_end_malformed, 1, memory_order_relaxed);
}

void kraftNoteJointEndSelfRemovedPublish(void) {
    atomic_fetch_add_explicit(&g_joint_end_self_removed_publish, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndSelfRemovedPublishUncontacted(void) {
    atomic_fetch_add_explicit(&g_joint_end_self_removed_publish_uncontacted, 1,
                              memory_order_relaxed);
}

void kraftNoteJointEndSelfRemovedPublishFailed(void) {
    atomic_fetch_add_explicit(&g_joint_end_self_removed_publish_failed, 1,
                              memory_order_relaxed);
}

uint64_t kraftJointEndAppendedTotal(void) {
    return atomic_load_explicit(&g_joint_end_appended, memory_order_relaxed);
}

uint64_t kraftJointEndReemittedTotal(void) {
    return atomic_load_explicit(&g_joint_end_reemitted, memory_order_relaxed);
}

uint64_t kraftJointEndRefusedAlreadyEndedTotal(void) {
    return atomic_load_explicit(&g_joint_end_refused_already_ended,
                                memory_order_relaxed);
}

uint64_t kraftJointEndDuplicateAppliedTotal(void) {
    return atomic_load_explicit(&g_joint_end_duplicate_applied,
                                memory_order_relaxed);
}

uint64_t kraftJointEndAfterFinalizeTotal(void) {
    return atomic_load_explicit(&g_joint_end_after_finalize,
                                memory_order_relaxed);
}

uint64_t kraftJointEndOrphanedWindowTotal(void) {
    return atomic_load_explicit(&g_joint_end_orphaned_window,
                                memory_order_relaxed);
}

uint64_t kraftJointEndWidowedTotal(void) {
    return atomic_load_explicit(&g_joint_end_widowed, memory_order_relaxed);
}

uint64_t kraftJointEndMalformedTotal(void) {
    return atomic_load_explicit(&g_joint_end_malformed, memory_order_relaxed);
}

/* THE APPLIED FRONTIER'S FENCE (kraft.h contract): INSTALL_SNAPSHOT
 * frames refused because their state declares no install authority (no
 * `internals.snapshot.install_apply`).  Owned here beside the other
 * integrity counters; the one producer is the install section's
 * authority arm in rpc.c, and the embedder reads it through the getter. */
static _Atomic uint64_t g_snapshot_install_unauthorised = 0;

void kraftNoteSnapshotInstallUnauthorised(void) {
    atomic_fetch_add_explicit(&g_snapshot_install_unauthorised, 1,
                              memory_order_relaxed);
}

uint64_t kraftSnapshotInstallUnauthorisedTotal(void) {
    return atomic_load_explicit(&g_snapshot_install_unauthorised,
                                memory_order_relaxed);
}

uint64_t kraftJointEndSelfRemovedPublishTotal(void) {
    return atomic_load_explicit(&g_joint_end_self_removed_publish,
                                memory_order_relaxed);
}

uint64_t kraftJointEndSelfRemovedPublishUncontactedTotal(void) {
    return atomic_load_explicit(&g_joint_end_self_removed_publish_uncontacted,
                                memory_order_relaxed);
}

uint64_t kraftJointEndSelfRemovedPublishFailedTotal(void) {
    return atomic_load_explicit(&g_joint_end_self_removed_publish_failed,
                                memory_order_relaxed);
}

const char *kraftJointEndOutcomeName(const kraftJointEndOutcome outcome) {
    switch (outcome) {
    case KRAFT_JOINT_END_APPENDED:
        return "appended";
    case KRAFT_JOINT_END_NOT_LEADER:
        return "not_leader";
    case KRAFT_JOINT_END_NO_ROUND:
        return "no_round";
    case KRAFT_JOINT_END_UNREAD:
        return "unread";
    case KRAFT_JOINT_END_START_UNCOMMITTED:
        return "start_uncommitted";
    case KRAFT_JOINT_END_ALREADY_ENDED:
        return "already_ended";
    case KRAFT_JOINT_END_APPEND_REFUSED:
        return "append_refused";
    case KRAFT_JOINT_END_DECLINED_BY_HOOK:
        return "declined_by_hook";
    }
    return "unknown";
}

/* FOLLOWER COMMIT-ADVANCE OBSERVABILITY (kraft.h contract).  The
 * follower's leaderCommit rule is the ONLY commit-advance driver a
 * non-leading replica has, and every embedder await armed against that
 * replica resolves through it — yet the DEFERRED case (the rule ran and
 * declined to advance because it held no proof of agreement) was
 * structurally invisible: it prints nothing, charges nothing, and a
 * replica frozen there reads exactly like an idle one.  Establishing
 * that state required cross-correlating three nodes' logs against a
 * run's per-iteration timings.  These make it a single reading. */
static _Atomic uint64_t g_follower_commit_deferred = 0;

void kraftNoteFollowerCommitAdvanceDeferred(void) {
    atomic_fetch_add_explicit(&g_follower_commit_deferred, 1,
                              memory_order_relaxed);
}

uint64_t kraftFollowerCommitAdvanceDeferredTotal(void) {
    return atomic_load_explicit(&g_follower_commit_deferred,
                                memory_order_relaxed);
}

/* ELECTION-STORM DAMPERS (kraft.h contract).  Both mechanisms these
 * count were previously unobservable, and one of them (the heartbeat
 * agreement anchor) shipped, ran 184,944 times, did nothing, and was
 * only caught because a LATER change happened to be instrumented.  A
 * consensus mechanism that cannot be read is a mechanism that cannot be
 * evaluated; these ship WITH their counters. */
static _Atomic uint64_t g_prevote_refused_leader_live = 0;
static _Atomic uint64_t g_stale_term_rejections_enqueued = 0;
static _Atomic uint64_t g_transfer_expired = 0;
static _Atomic uint64_t g_transfer_rebegin_redriven = 0;
static _Atomic uint64_t g_transfer_cancelled_at_ready = 0;
static _Atomic uint64_t g_transfer_target_detached = 0;

void kraftNoteTransferCancelledAtReady(void) {
    atomic_fetch_add_explicit(&g_transfer_cancelled_at_ready, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferCancelledAtReadyTotal(void) {
    return atomic_load_explicit(&g_transfer_cancelled_at_ready,
                                memory_order_relaxed);
}

void kraftNoteTransferTargetDetached(void) {
    atomic_fetch_add_explicit(&g_transfer_target_detached, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferTargetDetachedTotal(void) {
    return atomic_load_explicit(&g_transfer_target_detached,
                                memory_order_relaxed);
}

void kraftNoteTransferExpired(void) {
    atomic_fetch_add_explicit(&g_transfer_expired, 1, memory_order_relaxed);
}

void kraftNoteTransferRebeginRedriven(void) {
    atomic_fetch_add_explicit(&g_transfer_rebegin_redriven, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferExpiredTotal(void) {
    return atomic_load_explicit(&g_transfer_expired, memory_order_relaxed);
}

uint64_t kraftTransferRebeginRedrivenTotal(void) {
    return atomic_load_explicit(&g_transfer_rebegin_redriven,
                                memory_order_relaxed);
}

void kraftNotePreVoteRefusedLeaderLive(void) {
    atomic_fetch_add_explicit(&g_prevote_refused_leader_live, 1,
                              memory_order_relaxed);
}

void kraftNoteStaleTermRejectionEnqueued(void) {
    atomic_fetch_add_explicit(&g_stale_term_rejections_enqueued, 1,
                              memory_order_relaxed);
}

uint64_t kraftPreVoteRefusedLeaderLiveTotal(void) {
    return atomic_load_explicit(&g_prevote_refused_leader_live,
                                memory_order_relaxed);
}

uint64_t kraftStaleTermRejectionsEnqueuedTotal(void) {
    return atomic_load_explicit(&g_stale_term_rejections_enqueued,
                                memory_order_relaxed);
}

/* ELECTION-CONVERGENCE INSTRUMENTS.  Each names a rule the election
 * arms were missing, so a zero here is itself a reading — the rule's
 * precondition never arose — while a rising count is the rule doing the
 * work it was added for.
 *
 * prevote_refused_self_leader — §9.6 refusals attributable to BEING the
 *   leader, kept separate from the freshness refusal beside it because
 *   the two answer different questions: the freshness counter says "a
 *   follower still hears the leader", this one says "the leader itself
 *   declined to endorse its own deposition".  It was a guaranteed GRANT
 *   before (a leader never stamps its own contact clock), and in a
 *   3-voter group that single grant is the entire pre-vote majority a
 *   disruptor needs.
 *
 * election_timer_rearmed_on_grant — Figure 2's "restart the election
 *   timeout on granting a vote".  Read it against vote-grant volume:
 *   the two should track 1:1.
 *
 * stepdown_timers_rearmed — depositions that went through the single
 *   step-down funnel and therefore left this node with an ARMED
 *   election timer.  Every increment is one node that, under the old
 *   code, became a follower with no election slot armed and no code
 *   path that would ever arm one. */
static _Atomic uint64_t g_prevote_refused_self_leader = 0;
static _Atomic uint64_t g_election_timer_rearmed_on_grant = 0;
static _Atomic uint64_t g_stepdown_timers_rearmed = 0;

/* term_runaway_detected — evaluation windows in which this node was
 * strictly ahead of every peer's highest declared term, holding no
 * leadership, for longer than the persistence window.
 *
 * It is the ONE counter here that reports a condition Raft cannot fix.
 * Every other election damper is receiver-side: they stop this node
 * from endorsing someone else's campaign.  None of them, and no part
 * of the protocol, helps a node whose own term has run away — §5.1's
 * only downward mechanism is learning a HIGHER term, which by
 * definition never fires for the node already holding the highest.
 * Such a node campaigns forever, rejects the cluster's traffic as
 * stale, and is rejected in return; if its messages are not reaching
 * the cluster at all, nothing inside consensus will ever correct it.
 *
 * Zero is the only healthy reading.  A single increment means this
 * node has been effectively excommunicated from its own group and the
 * cause is BELOW consensus — a broken outbound path, a dropped
 * partition, a wedged transport.  Look at the transport's outbound
 * liveness counters next, not at kraft's. */
static _Atomic uint64_t g_term_runaway_detected = 0;

void kraftNotePreVoteRefusedSelfLeader(void) {
    atomic_fetch_add_explicit(&g_prevote_refused_self_leader, 1,
                              memory_order_relaxed);
}

void kraftNoteTermRunawayDetected(void) {
    atomic_fetch_add_explicit(&g_term_runaway_detected, 1,
                              memory_order_relaxed);
}

uint64_t kraftTermRunawayDetectedTotal(void) {
    return atomic_load_explicit(&g_term_runaway_detected, memory_order_relaxed);
}

/* LEADER SEND-SIDE LIVENESS (kraft.h contract).  Four readings of the one
 * promise raft makes to every peer — "you hear from me within one
 * heartbeat interval whether or not you are at my tail":
 *
 *   broadcast_skipped_behind — an entry broadcast left a peer out because
 *     its nextIndex was not at the tail (informational; nonzero under any
 *     pipelined load, it is the peer that lost the ack race for one
 *     index).  Each skip flags the peer for the next heartbeat's catch-up
 *     drain, so growth here with a flat matchIndex is the drain not
 *     running.
 *   heartbeat_prev_lookup_miss — the per-node heartbeat found no entry
 *     below the peer's nextIndex in this leader's log and sent nothing.
 *     The single permanent per-(group, peer) heartbeat drop in the
 *     protocol: no frame out means no reply in, no reply means no
 *     catch-up flag, and nothing else re-drives it.  MUST STAY ZERO.
 *   heartbeat_broadcast — the entry-less heartbeat fan-out ran (the
 *     denominator for the two above; a leader whose broadcasts stop
 *     advancing while it still leads is the starvation below).
 *   heartbeat_starved — two consecutive heartbeat broadcasts of one
 *     leadership term were separated by more than the election-timeout
 *     upper bound: a follower not at the tail could have timed out in
 *     the gap.  The heartbeat slot used to be re-armed by every entry
 *     broadcast, so a submit gap shorter than the interval pushed the
 *     deadline forever; the cadence is fixed now and this is the witness
 *     that it stays fixed.  MUST STAY ZERO. */
static _Atomic uint64_t g_broadcast_skipped_behind = 0;
static _Atomic uint64_t g_heartbeat_prev_lookup_miss = 0;
static _Atomic uint64_t g_heartbeat_broadcast = 0;
static _Atomic uint64_t g_heartbeat_starved = 0;

void kraftNoteBroadcastSkippedBehind(void) {
    atomic_fetch_add_explicit(&g_broadcast_skipped_behind, 1,
                              memory_order_relaxed);
}

void kraftNoteHeartbeatPrevLookupMiss(void) {
    atomic_fetch_add_explicit(&g_heartbeat_prev_lookup_miss, 1,
                              memory_order_relaxed);
}

void kraftNoteHeartbeatBroadcast(void) {
    atomic_fetch_add_explicit(&g_heartbeat_broadcast, 1, memory_order_relaxed);
}

void kraftNoteHeartbeatStarved(void) {
    atomic_fetch_add_explicit(&g_heartbeat_starved, 1, memory_order_relaxed);
}

uint64_t kraftBroadcastSkippedBehindTotal(void) {
    return atomic_load_explicit(&g_broadcast_skipped_behind,
                                memory_order_relaxed);
}

uint64_t kraftHeartbeatPrevLookupMissTotal(void) {
    return atomic_load_explicit(&g_heartbeat_prev_lookup_miss,
                                memory_order_relaxed);
}

uint64_t kraftHeartbeatBroadcastTotal(void) {
    return atomic_load_explicit(&g_heartbeat_broadcast, memory_order_relaxed);
}

uint64_t kraftHeartbeatStarvedTotal(void) {
    return atomic_load_explicit(&g_heartbeat_starved, memory_order_relaxed);
}

/* ELECTION DECISIONS (kraft.h contract).  Which seat leads is the
 * system's to decide, and until these existed the decision left no
 * record: a bundle audit asked why one node won a boot election that
 * another had won in forty earlier runs and nothing could answer.
 * campaigns: this node started an election (term incremented);
 * votes_granted: this node granted its vote to a peer; votes_received:
 * a peer's grant this node counted toward its own campaign; won: this
 * node promoted itself.  Every campaign and every win also writes one
 * stderr line naming the term and the tally. */
static _Atomic uint64_t g_election_campaigns = 0;
static _Atomic uint64_t g_election_votes_granted = 0;
static _Atomic uint64_t g_election_votes_received = 0;
static _Atomic uint64_t g_election_won = 0;

void kraftNoteElectionCampaign(void) {
    atomic_fetch_add_explicit(&g_election_campaigns, 1, memory_order_relaxed);
}

void kraftNoteElectionVoteGranted(void) {
    atomic_fetch_add_explicit(&g_election_votes_granted, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionVoteReceived(void) {
    atomic_fetch_add_explicit(&g_election_votes_received, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionWon(void) {
    atomic_fetch_add_explicit(&g_election_won, 1, memory_order_relaxed);
}

uint64_t kraftStateTakeElectionDurationUs(kraftState *state) {
    if (!state || !state->self) {
        return 0;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftStateTakeElectionDurationUs");
    const uint64_t owed_us = state->self->consensus.lastElectionDurationUs;
    state->self->consensus.lastElectionDurationUs = 0;
    return owed_us;
}

uint64_t kraftElectionCampaignsTotal(void) {
    return atomic_load_explicit(&g_election_campaigns, memory_order_relaxed);
}

uint64_t kraftElectionVotesGrantedTotal(void) {
    return atomic_load_explicit(&g_election_votes_granted,
                                memory_order_relaxed);
}

uint64_t kraftElectionVotesReceivedTotal(void) {
    return atomic_load_explicit(&g_election_votes_received,
                                memory_order_relaxed);
}

uint64_t kraftElectionWonTotal(void) {
    return atomic_load_explicit(&g_election_won, memory_order_relaxed);
}

/* ELECTION ENTRY (kraft.h contract): the refusals that end a round
 * without a campaign, each of which leaves the term where it is. */
static _Atomic uint64_t g_vote_refused_log_not_current = 0;
static _Atomic uint64_t g_prevote_refused_log_not_current = 0;
static _Atomic uint64_t g_election_candidacy_reprobed = 0;
static _Atomic uint64_t g_election_conversion_declined = 0;
static _Atomic uint64_t g_election_promotion_superseded = 0;
static _Atomic uint64_t g_election_refused_ineligible = 0;

void kraftNoteVoteRefusedLogNotCurrent(void) {
    atomic_fetch_add_explicit(&g_vote_refused_log_not_current, 1,
                              memory_order_relaxed);
}

void kraftNotePreVoteRefusedLogNotCurrent(void) {
    atomic_fetch_add_explicit(&g_prevote_refused_log_not_current, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionCandidacyReprobed(void) {
    atomic_fetch_add_explicit(&g_election_candidacy_reprobed, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionConversionDeclined(void) {
    atomic_fetch_add_explicit(&g_election_conversion_declined, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionPromotionSuperseded(void) {
    atomic_fetch_add_explicit(&g_election_promotion_superseded, 1,
                              memory_order_relaxed);
}

void kraftNoteElectionRefusedIneligible(void) {
    atomic_fetch_add_explicit(&g_election_refused_ineligible, 1,
                              memory_order_relaxed);
}

uint64_t kraftElectionPromotionSupersededTotal(void) {
    return atomic_load_explicit(&g_election_promotion_superseded,
                                memory_order_relaxed);
}

uint64_t kraftVoteRefusedLogNotCurrentTotal(void) {
    return atomic_load_explicit(&g_vote_refused_log_not_current,
                                memory_order_relaxed);
}

uint64_t kraftPreVoteRefusedLogNotCurrentTotal(void) {
    return atomic_load_explicit(&g_prevote_refused_log_not_current,
                                memory_order_relaxed);
}

uint64_t kraftElectionCandidacyReprobedTotal(void) {
    return atomic_load_explicit(&g_election_candidacy_reprobed,
                                memory_order_relaxed);
}

uint64_t kraftElectionConversionDeclinedTotal(void) {
    return atomic_load_explicit(&g_election_conversion_declined,
                                memory_order_relaxed);
}

uint64_t kraftElectionRefusedIneligibleTotal(void) {
    return atomic_load_explicit(&g_election_refused_ineligible,
                                memory_order_relaxed);
}

/* THE TALLY FOLD's own numbers — the direct reading that
 * INV-KRAFT-VOTE-TALLY-SINGLE-OWNER's mechanism is on the path.
 * Process-wide beside the election counters above, because an embedder
 * running one raft per shard reads them without walking groups; the
 * contract for each is on its declaration in kraft.h. */
static _Atomic uint64_t g_vote_tally_folds = 0;
static _Atomic uint64_t g_vote_ballots_posted = 0;
static _Atomic uint64_t g_vote_ballots_folded = 0;
static _Atomic uint64_t g_vote_ballots_stale_dropped = 0;
static _Atomic uint64_t g_vote_tally_overflow_failstop = 0;

void kraftNoteVoteTallyFold(void) {
    atomic_fetch_add_explicit(&g_vote_tally_folds, 1, memory_order_relaxed);
}

void kraftNoteVoteBallotPosted(void) {
    atomic_fetch_add_explicit(&g_vote_ballots_posted, 1, memory_order_relaxed);
}

void kraftNoteVoteBallotFolded(void) {
    atomic_fetch_add_explicit(&g_vote_ballots_folded, 1, memory_order_relaxed);
}

void kraftNoteVoteBallotStaleDropped(void) {
    atomic_fetch_add_explicit(&g_vote_ballots_stale_dropped, 1,
                              memory_order_relaxed);
}

void kraftNoteVoteTallyOverflowFailstop(void) {
    atomic_fetch_add_explicit(&g_vote_tally_overflow_failstop, 1,
                              memory_order_relaxed);
}

uint64_t kraftVoteTallyFoldsTotal(void) {
    return atomic_load_explicit(&g_vote_tally_folds, memory_order_relaxed);
}

uint64_t kraftVoteBallotsPostedTotal(void) {
    return atomic_load_explicit(&g_vote_ballots_posted, memory_order_relaxed);
}

uint64_t kraftVoteBallotsFoldedTotal(void) {
    return atomic_load_explicit(&g_vote_ballots_folded, memory_order_relaxed);
}

uint64_t kraftVoteBallotsStaleDroppedTotal(void) {
    return atomic_load_explicit(&g_vote_ballots_stale_dropped,
                                memory_order_relaxed);
}

uint64_t kraftVoteTallyOverflowFailstopTotal(void) {
    return atomic_load_explicit(&g_vote_tally_overflow_failstop,
                                memory_order_relaxed);
}

void kraftNoteElectionTimerRearmedOnGrant(void) {
    atomic_fetch_add_explicit(&g_election_timer_rearmed_on_grant, 1,
                              memory_order_relaxed);
}

void kraftNoteStepDownTimersRearmed(void) {
    atomic_fetch_add_explicit(&g_stepdown_timers_rearmed, 1,
                              memory_order_relaxed);
}

uint64_t kraftPreVoteRefusedSelfLeaderTotal(void) {
    return atomic_load_explicit(&g_prevote_refused_self_leader,
                                memory_order_relaxed);
}

uint64_t kraftElectionTimerRearmedOnGrantTotal(void) {
    return atomic_load_explicit(&g_election_timer_rearmed_on_grant,
                                memory_order_relaxed);
}

uint64_t kraftStepDownTimersRearmedTotal(void) {
    return atomic_load_explicit(&g_stepdown_timers_rearmed,
                                memory_order_relaxed);
}

/* CHECK-QUORUM (Ongaro §6.2) accounting — see the kraft.h contract.
 * The step-down total is INFORMATIONAL, never a must-stay-zero
 * tripwire: a genuine partition increments it, and that increment is
 * the mechanism working.  The gauge is a process high-water of the
 * longest contact age observed BEYOND the window, which separates a
 * voter that just crossed the line from one that is gone. */
static _Atomic uint64_t g_check_quorum_stepdown = 0;
static _Atomic uint64_t g_check_quorum_contact_lost_ms_max = 0;

void kraftNoteCheckQuorumStepDown(void) {
    atomic_fetch_add_explicit(&g_check_quorum_stepdown, 1,
                              memory_order_relaxed);
}

void kraftNoteCheckQuorumContactLostMs(uint64_t silentMs) {
    uint64_t seen = atomic_load_explicit(&g_check_quorum_contact_lost_ms_max,
                                         memory_order_relaxed);
    while (silentMs > seen) {
        if (atomic_compare_exchange_weak_explicit(
                &g_check_quorum_contact_lost_ms_max, &seen, silentMs,
                memory_order_relaxed, memory_order_relaxed)) {
            return;
        }
        /* `seen` was reloaded by the failed exchange; retry only while
         * our sample is still the larger one. */
    }
}

uint64_t kraftCheckQuorumStepDownTotal(void) {
    return atomic_load_explicit(&g_check_quorum_stepdown, memory_order_relaxed);
}

uint64_t kraftCheckQuorumContactLostMsMax(void) {
    return atomic_load_explicit(&g_check_quorum_contact_lost_ms_max,
                                memory_order_relaxed);
}

/* THE WITHHELD STEP-DOWN's tally — see the kraft.h contract.  A
 * COUNTER, never a rail: its only producer is the hooks-only hold at
 * config.testCheckQuorumHoldUntilMs, and it advances once per verdict
 * that was reached and not acted on. */
static _Atomic uint64_t g_check_quorum_stepdown_withheld = 0;

void kraftNoteCheckQuorumStepDownWithheld(void) {
    atomic_fetch_add_explicit(&g_check_quorum_stepdown_withheld, 1,
                              memory_order_relaxed);
}

uint64_t kraftCheckQuorumStepDownWithheldTotal(void) {
    return atomic_load_explicit(&g_check_quorum_stepdown_withheld,
                                memory_order_relaxed);
}

/* NON-MEMBER VOTE REFUSALS (kraft.h contract).  The two responder-side
 * counters read as a pair with the requester-side one:
 *
 * prevote/vote_refused_non_member — a campaign arrived from a node this
 *   node's BASELINE configuration does not name.  In a healthy cluster
 *   this is ZERO: every voter of a group is named by every other
 *   voter's committed configuration.  A STANDING non-zero names one
 *   specific pathology — some node still believes it is a voter of a
 *   group the committed configuration removed it from, and is
 *   campaigning against it.  The refusal itself costs one reply frame
 *   per campaign; what a rising count SAYS is that the departed node
 *   has not retired yet.
 *
 * non_member_refusals_observed — the same event counted at the OTHER
 *   end.  Non-zero here means THIS node is the one that has not
 *   retired.  It is a gauge of evidence and never an action: kraft
 *   moves no configuration on a peer's say-so, and the embedder's own
 *   level decides when enough of its believed voters have refused it. */
static _Atomic uint64_t g_prevote_refused_non_member = 0;
static _Atomic uint64_t g_vote_refused_non_member = 0;
static _Atomic uint64_t g_non_member_refusals_observed = 0;

void kraftNotePreVoteRefusedNonMember(void) {
    atomic_fetch_add_explicit(&g_prevote_refused_non_member, 1,
                              memory_order_relaxed);
}

void kraftNoteVoteRefusedNonMember(void) {
    atomic_fetch_add_explicit(&g_vote_refused_non_member, 1,
                              memory_order_relaxed);
}

void kraftNoteNonMemberRefusalObserved(void) {
    atomic_fetch_add_explicit(&g_non_member_refusals_observed, 1,
                              memory_order_relaxed);
}

uint64_t kraftPreVoteRefusedNonMemberTotal(void) {
    return atomic_load_explicit(&g_prevote_refused_non_member,
                                memory_order_relaxed);
}

uint64_t kraftVoteRefusedNonMemberTotal(void) {
    return atomic_load_explicit(&g_vote_refused_non_member,
                                memory_order_relaxed);
}

uint64_t kraftNonMemberRefusalsObservedTotal(void) {
    return atomic_load_explicit(&g_non_member_refusals_observed,
                                memory_order_relaxed);
}

/* LEARNER VOTE REFUSALS (kraft.h, kraftRpcRequesterIsLearnerMember). */
static _Atomic uint64_t g_prevote_refused_learner = 0;
static _Atomic uint64_t g_vote_refused_learner = 0;

void kraftNotePreVoteRefusedLearner(void) {
    atomic_fetch_add_explicit(&g_prevote_refused_learner, 1,
                              memory_order_relaxed);
}

void kraftNoteVoteRefusedLearner(void) {
    atomic_fetch_add_explicit(&g_vote_refused_learner, 1, memory_order_relaxed);
}

uint64_t kraftPreVoteRefusedLearnerTotal(void) {
    return atomic_load_explicit(&g_prevote_refused_learner,
                                memory_order_relaxed);
}

uint64_t kraftVoteRefusedLearnerTotal(void) {
    return atomic_load_explicit(&g_vote_refused_learner, memory_order_relaxed);
}

/* RPC REPLY/RESPONSE TOTALITY (kraft.h contract).  Every counter below
 * marks a point where a protocol reply or response arm is NOT delivered
 * or NOT acted on.  Each one was previously structurally dark: the code
 * dropped the frame and returned, so the resulting stall was
 * indistinguishable from an idle cluster.  They ship WITH their arms.
 *
 * The bounded command-name accessor lives here too: every diagnostic
 * below prints a WIRE-SUPPLIED command byte, and the raw
 * kraftRpcCmds[cmd] indexing those call sites used has no bound. */
static _Atomic uint64_t g_rpc_encode_failed = 0;
static _Atomic uint64_t g_rpc_reply_suppressed = 0;
static _Atomic uint64_t g_higher_term_adopted_on_forward = 0;
static _Atomic uint64_t g_timeout_now_honored = 0;
static _Atomic uint64_t g_timeout_now_refused = 0;
/* The receiver's refusals of an invitation whose judgement this log is
 * behind (the frame's last-entry pair ahead of ours under the vote rule);
 * each is also a refusal above. */
static _Atomic uint64_t g_timeout_now_declined_behind = 0;
/* THE DECLINE LEDGER — the invitation's return leg, read from the
 * LEADER's side.  STRUCTURAL is an episode this frame ended early
 * (every honoured decline is structural); IGNORED is a frame
 * that failed one of the three guards (no transfer of ours at READY,
 * a sender that is not our target, or a term that is not the one we
 * invited at).  IGNORED is expected to be rare and is NOT a rail: a
 * late decline from a superseded episode is the ordinary way a
 * cancelled transfer's target answers, and counting it as a fault
 * would make a healthy race look like an attack. */
static _Atomic uint64_t g_transfer_decline_structural = 0;
static _Atomic uint64_t g_transfer_decline_ignored = 0;
/* THE INVITATION LEDGER.  `campaign_intent_dropped_total` counts
 * accepted TimeoutNow invitations a STRUCTURAL refusal ended (the
 * frame's inline campaign refused, rpc.c), which is the state the
 * transferring leader cannot tell from silence, and it MUST STAY ZERO on
 * a healthy cluster: a node that is a learner should not have been chosen
 * as a transfer target in the first place. */
static _Atomic uint64_t g_campaign_intent_dropped = 0;
static _Atomic uint64_t g_install_snapshot_unhandled = 0;
static _Atomic uint64_t g_forward_resp_unroutable = 0;
static _Atomic uint64_t g_follower_ae_refused_silent = 0;
static _Atomic uint64_t g_ack_rejected_not_same_chain = 0;
static _Atomic uint64_t g_ack_rejected_stale_term = 0;
static _Atomic uint64_t g_peer_record_out_of_range = 0;
static _Atomic uint64_t g_stale_term_rejections_received = 0;
/* THE TRUNCATED-FOLLOWER REPAIR RAILS.  Contract —
 * each one's class and its why sentence — in kraft.h beside the
 * kraftNote* declarations. */
static _Atomic uint64_t g_mismatch_next_index_walkback = 0;
static _Atomic uint64_t g_match_index_retreated_on_mismatch = 0;
static _Atomic uint64_t g_catchup_empty_batch_refused = 0;
static _Atomic uint64_t g_ack_prev_zero_below_record = 0;
static _Atomic uint64_t g_peer_record_reset_on_restart = 0;
/* INV-CATCHUP-BOUNDED-REPAIR's rails, plus the two silent decisions
 * that made its absence unreadable.  Contract —
 * each one's class and its why sentence — in kraft.h beside the
 * kraftNote* declarations. */
static _Atomic uint64_t g_catchup_declined_in_flight = 0;
static _Atomic uint64_t g_catchup_in_flight_budget_expired = 0;
static _Atomic uint64_t g_catchup_reset_to_beginning = 0;
static _Atomic uint64_t g_ack_ignored_stale = 0;
static _Atomic uint64_t g_mismatch_ignored_stale = 0;
/* THE ENCODE'S OWN SIZE, summed over every catch-up batch this process
 * has put on the wire.  Contract in kraft.h beside its accessor. */
static _Atomic uint64_t g_catchup_bytes_shipped = 0;
static _Atomic uint64_t g_farewell_unsent = 0;
/* READ-INDEX ROUND IDENTITY.  Node-level mirrors of the per-state
 * kraftReadIndex accounting: an embedder running one raft per shard
 * reads these once instead of walking every group's struct.  See the
 * kraftNoteReadIndex* docblock in kraft.h for each one's meaning and
 * its MUST-STAY-ZERO / INFORMATIONAL class. */
static _Atomic uint64_t g_readindex_round_lookup_miss = 0;
static _Atomic uint64_t g_readindex_confirm_certificate_reused = 0;
static _Atomic uint64_t g_readindex_rounds_retired_term_change = 0;
static _Atomic uint64_t g_readindex_rounds_retired_same_term_departure = 0;
static _Atomic uint64_t g_readindex_rounds_confirmed_fresh = 0;
static _Atomic uint64_t g_readindex_rounds_expired_unconfirmed = 0;
static _Atomic uint64_t g_readindex_rounds_confirm_inline = 0;
static _Atomic uint64_t g_check_quorum_evaluations = 0;

const char *kraftRpcCmdName(uint64_t cmd) {
    const uint64_t names =
        (uint64_t)(sizeof(kraftRpcCmds) / sizeof(*kraftRpcCmds));
    if (cmd >= names || !kraftRpcCmds[cmd]) {
        return "<OUT-OF-PROTOCOL>";
    }
    return kraftRpcCmds[cmd];
}

void kraftNoteRpcEncodeFailed(void) {
    atomic_fetch_add_explicit(&g_rpc_encode_failed, 1, memory_order_relaxed);
}

void kraftNoteRpcReplySuppressed(void) {
    atomic_fetch_add_explicit(&g_rpc_reply_suppressed, 1, memory_order_relaxed);
}

void kraftNoteHigherTermAdoptedOnForward(void) {
    atomic_fetch_add_explicit(&g_higher_term_adopted_on_forward, 1,
                              memory_order_relaxed);
}

void kraftNoteTimeoutNowHonored(void) {
    atomic_fetch_add_explicit(&g_timeout_now_honored, 1, memory_order_relaxed);
}

void kraftNoteTimeoutNowRefused(void) {
    atomic_fetch_add_explicit(&g_timeout_now_refused, 1, memory_order_relaxed);
}

void kraftNoteTimeoutNowDeclinedBehind(void) {
    atomic_fetch_add_explicit(&g_timeout_now_declined_behind, 1,
                              memory_order_relaxed);
}

void kraftNoteTransferDeclineStructural(void) {
    atomic_fetch_add_explicit(&g_transfer_decline_structural, 1,
                              memory_order_relaxed);
}

void kraftNoteTransferDeclineIgnored(void) {
    atomic_fetch_add_explicit(&g_transfer_decline_ignored, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferDeclineStructuralTotal(void) {
    return atomic_load_explicit(&g_transfer_decline_structural,
                                memory_order_relaxed);
}

uint64_t kraftTransferDeclineIgnoredTotal(void) {
    return atomic_load_explicit(&g_transfer_decline_ignored,
                                memory_order_relaxed);
}

void kraftNoteCampaignIntentDropped(void) {
    atomic_fetch_add_explicit(&g_campaign_intent_dropped, 1,
                              memory_order_relaxed);
}

uint64_t kraftCampaignIntentDroppedTotal(void) {
    return atomic_load_explicit(&g_campaign_intent_dropped,
                                memory_order_relaxed);
}

void kraftNoteInstallSnapshotUnhandled(void) {
    atomic_fetch_add_explicit(&g_install_snapshot_unhandled, 1,
                              memory_order_relaxed);
}

void kraftNoteForwardRespUnroutable(void) {
    atomic_fetch_add_explicit(&g_forward_resp_unroutable, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexRoundLookupMiss(void) {
    atomic_fetch_add_explicit(&g_readindex_round_lookup_miss, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexConfirmCertificateReused(void) {
    atomic_fetch_add_explicit(&g_readindex_confirm_certificate_reused, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexRoundRetiredTermChange(void) {
    atomic_fetch_add_explicit(&g_readindex_rounds_retired_term_change, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexRoundRetiredSameTermDeparture(void) {
    atomic_fetch_add_explicit(&g_readindex_rounds_retired_same_term_departure,
                              1, memory_order_relaxed);
}

void kraftNoteReadIndexRoundConfirmedFresh(void) {
    atomic_fetch_add_explicit(&g_readindex_rounds_confirmed_fresh, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexRoundExpiredUnconfirmed(void) {
    atomic_fetch_add_explicit(&g_readindex_rounds_expired_unconfirmed, 1,
                              memory_order_relaxed);
}

void kraftNoteReadIndexRoundConfirmInline(void) {
    atomic_fetch_add_explicit(&g_readindex_rounds_confirm_inline, 1,
                              memory_order_relaxed);
}

void kraftNoteCheckQuorumEvaluated(void) {
    atomic_fetch_add_explicit(&g_check_quorum_evaluations, 1,
                              memory_order_relaxed);
}

uint64_t kraftReadIndexRoundsConfirmInlineTotal(void) {
    return atomic_load_explicit(&g_readindex_rounds_confirm_inline,
                                memory_order_relaxed);
}

uint64_t kraftCheckQuorumEvaluationsTotal(void) {
    return atomic_load_explicit(&g_check_quorum_evaluations,
                                memory_order_relaxed);
}

void kraftNoteFollowerAppendRefusedSilent(void) {
    atomic_fetch_add_explicit(&g_follower_ae_refused_silent, 1,
                              memory_order_relaxed);
}

void kraftNoteAckRejectedNotSameChain(void) {
    atomic_fetch_add_explicit(&g_ack_rejected_not_same_chain, 1,
                              memory_order_relaxed);
}

void kraftNoteAckRejectedStaleTerm(void) {
    atomic_fetch_add_explicit(&g_ack_rejected_stale_term, 1,
                              memory_order_relaxed);
}

/* A per-peer record this state is about to act on lies OUTSIDE this
 * state's own bounds — see kraft.h's peer_record_out_of_range_total
 * contract.  MUST STAY ZERO: it names a record written by a different
 * state through an aliased node object. */
void kraftNotePeerRecordOutOfRange(void) {
    atomic_fetch_add_explicit(&g_peer_record_out_of_range, 1,
                              memory_order_relaxed);
}

void kraftNoteStaleTermRejectionReceived(void) {
    atomic_fetch_add_explicit(&g_stale_term_rejections_received, 1,
                              memory_order_relaxed);
}

/* ── THE TRUNCATED-FOLLOWER REPAIR RAILS ─────────────────────────────
 * Contract in kraft.h.  Every one of these is written from the
 * reply-processing or leader-send path and read from STATS, so they
 * carry the same relaxed accounting discipline as their neighbours. */
void kraftNoteMismatchNextIndexWalkback(void) {
    atomic_fetch_add_explicit(&g_mismatch_next_index_walkback, 1,
                              memory_order_relaxed);
}

void kraftNoteMatchIndexRetreatedOnMismatch(void) {
    atomic_fetch_add_explicit(&g_match_index_retreated_on_mismatch, 1,
                              memory_order_relaxed);
}

void kraftNoteCatchupEmptyBatchRefused(void) {
    atomic_fetch_add_explicit(&g_catchup_empty_batch_refused, 1,
                              memory_order_relaxed);
}

/* INFORMATIONAL, never a rail: an AE-OK naming index 0 while the record
 * stands above 0 is the ordinary IN-FLIGHT heartbeat OK — answered while
 * the record was 0, landing after a later ack advanced it.  The full
 * derivation, and why the echo stamp is not withheld for it, is at the
 * judgement site in rpcLeader.c. */
void kraftNoteAckPrevZeroBelowRecord(void) {
    atomic_fetch_add_explicit(&g_ack_prev_zero_below_record, 1,
                              memory_order_relaxed);
}

void kraftNotePeerRecordResetOnRestart(void) {
    atomic_fetch_add_explicit(&g_peer_record_reset_on_restart, 1,
                              memory_order_relaxed);
}

/* ── INV-CATCHUP-BOUNDED-REPAIR ──────────────────────────────────────
 * Written by the state's owner (the drive's decline and expiry arms,
 * the builder's full-log re-ship, the reply arms' two stale arms),
 * read from STATS: the same relaxed
 * accounting discipline as their neighbours above. */
void kraftNoteCatchupDeclinedInFlight(void) {
    atomic_fetch_add_explicit(&g_catchup_declined_in_flight, 1,
                              memory_order_relaxed);
}

void kraftNoteCatchupInFlightBudgetExpired(void) {
    atomic_fetch_add_explicit(&g_catchup_in_flight_budget_expired, 1,
                              memory_order_relaxed);
}

void kraftNoteCatchupResetToBeginning(void) {
    atomic_fetch_add_explicit(&g_catchup_reset_to_beginning, 1,
                              memory_order_relaxed);
}

void kraftNoteAckIgnoredStale(void) {
    atomic_fetch_add_explicit(&g_ack_ignored_stale, 1, memory_order_relaxed);
}

void kraftNoteMismatchIgnoredStale(void) {
    atomic_fetch_add_explicit(&g_mismatch_ignored_stale, 1,
                              memory_order_relaxed);
}

void kraftNoteCatchupBytesShipped(uint64_t bytes) {
    atomic_fetch_add_explicit(&g_catchup_bytes_shipped, bytes,
                              memory_order_relaxed);
}

uint64_t kraftCatchupBytesShippedTotal(void) {
    return atomic_load_explicit(&g_catchup_bytes_shipped, memory_order_relaxed);
}

uint64_t kraftCatchupDeclinedInFlightTotal(void) {
    return atomic_load_explicit(&g_catchup_declined_in_flight,
                                memory_order_relaxed);
}

uint64_t kraftCatchupInFlightBudgetExpiredTotal(void) {
    return atomic_load_explicit(&g_catchup_in_flight_budget_expired,
                                memory_order_relaxed);
}

uint64_t kraftCatchupResetToBeginningTotal(void) {
    return atomic_load_explicit(&g_catchup_reset_to_beginning,
                                memory_order_relaxed);
}

uint64_t kraftAckIgnoredStaleTotal(void) {
    return atomic_load_explicit(&g_ack_ignored_stale, memory_order_relaxed);
}

uint64_t kraftMismatchIgnoredStaleTotal(void) {
    return atomic_load_explicit(&g_mismatch_ignored_stale,
                                memory_order_relaxed);
}

/* ── THE DEPARTING MEMBER'S FAREWELL ─────────────────────────────────
 * Written from the END's commit transition — the thread that advanced
 * commitIndex, which is the state's owner — and read
 * from STATS: the same relaxed accounting discipline as its neighbours.
 * MUST STAY ZERO; the contract, and the enumeration of its only
 * producers, is in kraft.h. */
void kraftNoteFarewellUnsent(void) {
    atomic_fetch_add_explicit(&g_farewell_unsent, 1, memory_order_relaxed);
}

uint64_t kraftFarewellUnsentTotal(void) {
    return atomic_load_explicit(&g_farewell_unsent, memory_order_relaxed);
}

uint64_t kraftMismatchNextIndexWalkbackTotal(void) {
    return atomic_load_explicit(&g_mismatch_next_index_walkback,
                                memory_order_relaxed);
}

uint64_t kraftMatchIndexRetreatedOnMismatchTotal(void) {
    return atomic_load_explicit(&g_match_index_retreated_on_mismatch,
                                memory_order_relaxed);
}

uint64_t kraftCatchupEmptyBatchRefusedTotal(void) {
    return atomic_load_explicit(&g_catchup_empty_batch_refused,
                                memory_order_relaxed);
}

uint64_t kraftAckPrevZeroBelowRecordTotal(void) {
    return atomic_load_explicit(&g_ack_prev_zero_below_record,
                                memory_order_relaxed);
}

uint64_t kraftPeerRecordResetOnRestartTotal(void) {
    return atomic_load_explicit(&g_peer_record_reset_on_restart,
                                memory_order_relaxed);
}

uint64_t kraftRpcEncodeFailedTotal(void) {
    return atomic_load_explicit(&g_rpc_encode_failed, memory_order_relaxed);
}

uint64_t kraftRpcReplySuppressedTotal(void) {
    return atomic_load_explicit(&g_rpc_reply_suppressed, memory_order_relaxed);
}

uint64_t kraftHigherTermAdoptedOnForwardTotal(void) {
    return atomic_load_explicit(&g_higher_term_adopted_on_forward,
                                memory_order_relaxed);
}

uint64_t kraftTimeoutNowHonoredTotal(void) {
    return atomic_load_explicit(&g_timeout_now_honored, memory_order_relaxed);
}

uint64_t kraftTimeoutNowRefusedTotal(void) {
    return atomic_load_explicit(&g_timeout_now_refused, memory_order_relaxed);
}

uint64_t kraftTimeoutNowDeclinedBehindTotal(void) {
    return atomic_load_explicit(&g_timeout_now_declined_behind,
                                memory_order_relaxed);
}

/* ── THE ANNOUNCED-PAUSE WITHHOLDS (contract in kraft.h) ─────────────
 *
 * Three refusals, ONE input: `state->config.participation`.  A node
 * whose embedder stood it down withholds VOTE and COMMIT while keeping
 * CONTACT, so each of these fires on a frame that WAS delivered and IS
 * answered — a refusal is contact; silence is not.  All three are
 * INFORMATIONAL: nonzero is the level working. */
static _Atomic uint64_t g_participation_paused_vote_refused = 0;
static _Atomic uint64_t g_participation_paused_timeout_now_refused = 0;
static _Atomic uint64_t g_participation_paused_matchindex_withheld = 0;
static _Atomic uint64_t g_participation_paused_promotion_refused = 0;

void kraftNoteParticipationPausedVoteRefused(void) {
    atomic_fetch_add_explicit(&g_participation_paused_vote_refused, 1,
                              memory_order_relaxed);
}

void kraftNoteParticipationPausedPromotionRefused(void) {
    atomic_fetch_add_explicit(&g_participation_paused_promotion_refused, 1,
                              memory_order_relaxed);
}

uint64_t kraftParticipationPausedPromotionRefusedTotal(void) {
    return atomic_load_explicit(&g_participation_paused_promotion_refused,
                                memory_order_relaxed);
}

uint64_t kraftParticipationPausedVoteRefusedTotal(void) {
    return atomic_load_explicit(&g_participation_paused_vote_refused,
                                memory_order_relaxed);
}

void kraftNoteParticipationPausedTimeoutNowRefused(void) {
    atomic_fetch_add_explicit(&g_participation_paused_timeout_now_refused, 1,
                              memory_order_relaxed);
}

uint64_t kraftParticipationPausedTimeoutNowRefusedTotal(void) {
    return atomic_load_explicit(&g_participation_paused_timeout_now_refused,
                                memory_order_relaxed);
}

void kraftNoteParticipationPausedMatchIndexWithheld(void) {
    atomic_fetch_add_explicit(&g_participation_paused_matchindex_withheld, 1,
                              memory_order_relaxed);
}

uint64_t kraftParticipationPausedMatchIndexWithheldTotal(void) {
    return atomic_load_explicit(&g_participation_paused_matchindex_withheld,
                                memory_order_relaxed);
}

uint64_t kraftInstallSnapshotUnhandledTotal(void) {
    return atomic_load_explicit(&g_install_snapshot_unhandled,
                                memory_order_relaxed);
}

uint64_t kraftForwardRespUnroutableTotal(void) {
    return atomic_load_explicit(&g_forward_resp_unroutable,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexRoundLookupMissTotal(void) {
    return atomic_load_explicit(&g_readindex_round_lookup_miss,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexConfirmCertificateReusedTotal(void) {
    return atomic_load_explicit(&g_readindex_confirm_certificate_reused,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexRoundsRetiredTermChangeTotal(void) {
    return atomic_load_explicit(&g_readindex_rounds_retired_term_change,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexRoundsRetiredSameTermDepartureTotal(void) {
    return atomic_load_explicit(&g_readindex_rounds_retired_same_term_departure,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexRoundsConfirmedFreshTotal(void) {
    return atomic_load_explicit(&g_readindex_rounds_confirmed_fresh,
                                memory_order_relaxed);
}

uint64_t kraftReadIndexRoundsExpiredUnconfirmedTotal(void) {
    return atomic_load_explicit(&g_readindex_rounds_expired_unconfirmed,
                                memory_order_relaxed);
}

uint64_t kraftFollowerAppendRefusedSilentTotal(void) {
    return atomic_load_explicit(&g_follower_ae_refused_silent,
                                memory_order_relaxed);
}

uint64_t kraftAckRejectedNotSameChainTotal(void) {
    return atomic_load_explicit(&g_ack_rejected_not_same_chain,
                                memory_order_relaxed);
}

uint64_t kraftStaleTermRejectionsReceivedTotal(void) {
    return atomic_load_explicit(&g_stale_term_rejections_received,
                                memory_order_relaxed);
}

uint64_t kraftAckRejectedStaleTermTotal(void) {
    return atomic_load_explicit(&g_ack_rejected_stale_term,
                                memory_order_relaxed);
}

uint64_t kraftPeerRecordOutOfRangeTotal(void) {
    return atomic_load_explicit(&g_peer_record_out_of_range,
                                memory_order_relaxed);
}

/* Submit-refusal classification (kraft.h contract).  Thread-local:
 * every refusal arm runs on the submitting thread (the state's owner
 * for the minting arms), so the last note on this thread IS this
 * submit's class. */
static _Thread_local kraftSubmitRefusal tls_submit_refusal;
static _Atomic uint64_t g_submit_refused_by_class[KRAFT_SUBMIT_REFUSAL__COUNT];

void kraftSubmitRefusalNote(kraftSubmitRefusal why) {
    tls_submit_refusal = why;
    if ((int)why > 0 && (int)why < (int)KRAFT_SUBMIT_REFUSAL__COUNT) {
        atomic_fetch_add_explicit(&g_submit_refused_by_class[(int)why], 1,
                                  memory_order_relaxed);
    }
}

kraftSubmitRefusal kraftSubmitRefusalLastOnThread(void) {
    return tls_submit_refusal;
}

/* PROMOTION BARRIER ACCOUNTING (kraft.h contract): every promotion
 * ends in exactly one of appended / skipped-tail-current-term /
 * refused(class), so the three sum to promotions and a shortfall is
 * an unaccounted path.  The skip used to be silent: a client append
 * that reached the log tail inside promotion's unserialised window
 * made the tail current-term, the §5.4.2 gate read "redundant", and
 * the term's first entry was the client's own — the entry whose
 * verdict depended on the barrier became the entry that established
 * it. */
static _Atomic uint64_t g_promote_noop_appended = 0;
static _Atomic uint64_t g_promote_noop_skipped_tail_current_term = 0;
static _Atomic uint64_t
    g_promote_noop_refused_by_class[KRAFT_SUBMIT_REFUSAL__COUNT];

void kraftPromoteNoopNoteAppended(void) {
    atomic_fetch_add_explicit(&g_promote_noop_appended, 1,
                              memory_order_relaxed);
}

void kraftPromoteNoopNoteSkippedTailCurrentTerm(void) {
    atomic_fetch_add_explicit(&g_promote_noop_skipped_tail_current_term, 1,
                              memory_order_relaxed);
}

void kraftPromoteNoopNoteRefused(kraftSubmitRefusal why) {
    int slot = (int)why;
    if (slot <= 0 || slot >= (int)KRAFT_SUBMIT_REFUSAL__COUNT) {
        /* A refusal with no class noted is itself a finding: charge
         * it to OTHER so it is never a silence. */
        slot = (int)KRAFT_SUBMIT_REFUSAL_OTHER;
    }
    atomic_fetch_add_explicit(&g_promote_noop_refused_by_class[slot], 1,
                              memory_order_relaxed);
}

uint64_t kraftPromoteNoopAppendedTotal(void) {
    return atomic_load_explicit(&g_promote_noop_appended, memory_order_relaxed);
}

uint64_t kraftPromoteNoopSkippedTailCurrentTermTotal(void) {
    return atomic_load_explicit(&g_promote_noop_skipped_tail_current_term,
                                memory_order_relaxed);
}

uint64_t kraftPromoteNoopRefusedTotal(kraftSubmitRefusal why) {
    const int slot = (int)why;
    if (slot <= 0 || slot >= (int)KRAFT_SUBMIT_REFUSAL__COUNT) {
        return 0;
    }
    return atomic_load_explicit(&g_promote_noop_refused_by_class[slot],
                                memory_order_relaxed);
}

uint64_t kraftPromoteNoopRefusedTotalAll(void) {
    uint64_t sum = 0;
    for (int i = 1; i < (int)KRAFT_SUBMIT_REFUSAL__COUNT; i++) {
        sum += atomic_load_explicit(&g_promote_noop_refused_by_class[i],
                                    memory_order_relaxed);
    }
    return sum;
}

/* The membership gate's re-append of the election no-op (kraft.h,
 * kraftMembershipTermNoopRedrivenNote). */
static _Atomic uint64_t g_membership_term_noop_redriven = 0;
static _Atomic uint64_t g_membership_term_noop_redrive_refused = 0;

void kraftMembershipTermNoopRedrivenNote(const bool appended) {
    atomic_fetch_add_explicit(appended
                                  ? &g_membership_term_noop_redriven
                                  : &g_membership_term_noop_redrive_refused,
                              1, memory_order_relaxed);
}

uint64_t kraftMembershipTermNoopRedrivenTotal(void) {
    return atomic_load_explicit(&g_membership_term_noop_redriven,
                                memory_order_relaxed);
}

uint64_t kraftMembershipTermNoopRedriveRefusedTotal(void) {
    return atomic_load_explicit(&g_membership_term_noop_redrive_refused,
                                memory_order_relaxed);
}

bool kraftLeaderLacksCurrentTermEntry(const kraftState *state) {
    if (!state || !state->self || !IS_LEADER(state->self)) {
        return false;
    }
    /* ACQUIRE both halves: the F(term) latch gates whether a read may be
     * served at this leader's frontier, and the term it is compared
     * against is written by a thread this one is not. */
    return atomic_load_explicit(&state->termCommitTerm, memory_order_acquire) !=
           kraftNodeTermAcquire(state->self);
}

static const char *const kSubmitRefusalNames[] = {
    [KRAFT_SUBMIT_REFUSAL_NONE] = "NONE",
    [KRAFT_SUBMIT_REFUSAL_NOT_LEADER] = "NOT_LEADER",
    [KRAFT_SUBMIT_REFUSAL_TERM_ADVANCED] = "TERM_ADVANCED",
    [KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED] = "TRANSFER_BLOCKED",
    [KRAFT_SUBMIT_REFUSAL_STALE_MINT] = "STALE_MINT",
    [KRAFT_SUBMIT_REFUSAL_INDEX_OCCUPIED] = "INDEX_OCCUPIED",
    [KRAFT_SUBMIT_REFUSAL_BEGIN_FOREIGN] = "BEGIN_FOREIGN",
    [KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED] = "CODEC_UNWIRED",
    [KRAFT_SUBMIT_REFUSAL_NOT_RUN] = "NOT_RUN",
    [KRAFT_SUBMIT_REFUSAL_ENCODE_FAILED] = "ENCODE_FAILED",
    [KRAFT_SUBMIT_REFUSAL_TXN_COMMIT_FAILED] = "TXN_COMMIT_FAILED",
    [KRAFT_SUBMIT_REFUSAL_REENTRANT] = "REENTRANT",
    [KRAFT_SUBMIT_REFUSAL_TERM_FENCED] = "TERM_FENCED",
    [KRAFT_SUBMIT_REFUSAL_ADMISSION] = "ADMISSION",
    [KRAFT_SUBMIT_REFUSAL_STORE_BUSY] = "STORE_BUSY",
    [KRAFT_SUBMIT_REFUSAL_STORE_FAILED] = "STORE_FAILED",
    [KRAFT_SUBMIT_REFUSAL_STORE_CLOSED] = "STORE_CLOSED",
    [KRAFT_SUBMIT_REFUSAL_OTHER] = "OTHER",
};
/* A class appended to the enum without a name here fails the build; one
 * inserted mid-enum without a name fails kraft-test row 347. */
static_assert(sizeof(kSubmitRefusalNames) / sizeof(*kSubmitRefusalNames) ==
                  (size_t)KRAFT_SUBMIT_REFUSAL__COUNT,
              "every kraftSubmitRefusal has a name");

const char *kraftSubmitRefusalName(kraftSubmitRefusal why) {
    return (uint32_t)why < (uint32_t)KRAFT_SUBMIT_REFUSAL__COUNT &&
                   kSubmitRefusalNames[why]
               ? kSubmitRefusalNames[why]
               : "?";
}

kraftSubmitRefusal kraftSubmitRefusalOfBegin(const kvidxError begun) {
    switch (begun) {
    case KVIDX_OK:
        return KRAFT_SUBMIT_REFUSAL_NONE;
    case KVIDX_ERROR_TRANSACTION_ACTIVE:
        return KRAFT_SUBMIT_REFUSAL_BEGIN_FOREIGN;
    case KVIDX_ERROR_LOCKED:
        return KRAFT_SUBMIT_REFUSAL_STORE_BUSY;
    case KVIDX_ERROR_CLOSED:
        return KRAFT_SUBMIT_REFUSAL_STORE_CLOSED;
    default:
        return KRAFT_SUBMIT_REFUSAL_STORE_FAILED;
    }
}

kraftSubmitRefusal kraftSubmitRefusalOfInsert(const kvidxError inserted) {
    return inserted == KVIDX_ERROR_DUPLICATE_KEY
               ? KRAFT_SUBMIT_REFUSAL_INDEX_OCCUPIED
               : kraftSubmitRefusalOfBegin(inserted);
}

uint64_t kraftSubmitRefusedByClassTotal(kraftSubmitRefusal why) {
    if ((int)why <= 0 || (int)why >= (int)KRAFT_SUBMIT_REFUSAL__COUNT) {
        return 0;
    }
    return atomic_load_explicit(&g_submit_refused_by_class[(int)why],
                                memory_order_relaxed);
}

kraftLogReadLockTryResult kraftLogReadLockTry(kraftState *state,
                                              int *out_errno) {
    if (!state) {
        if (out_errno) {
            *out_errno = EINVAL;
        }
        return KRAFT_LOG_READ_LOCK_INVALID;
    }

    const int rc = pthread_mutex_trylock(&state->logReadLock);

    if (out_errno) {
        *out_errno = rc;
    }

    if (rc == 0) {
        return KRAFT_LOG_READ_LOCK_TAKEN;
    }

    if (rc == EBUSY) {
        return KRAFT_LOG_READ_LOCK_WOULD_BLOCK;
    }

    /* Any other errno is a statement about the MUTEX, not about a
     * holder: on a platform whose zero-filled pthread_mutex_t carries
     * no signature this is EINVAL on every acquire, forever, so an
     * unconstructed state reads INVALID, never busy.  No submit refusal
     * class is noted here: nothing on this path is a submit — the
     * caller maps the INVALID arm to its own refusal. */
    kraftLogLine("[KRAFT-INTEGRITY] log read lock INVALID: errno=%d — the "
                 "state was not constructed\n",
                 rc);
    return KRAFT_LOG_READ_LOCK_INVALID;
}

static bool kraftSubmitImpl(kraftState *state, const uint8_t *bytes, size_t len,
                            kraftTerm expected_term, uint64_t *out_index,
                            uint64_t *out_term);

bool kraftSubmitFencedEx(kraftState *state, const uint8_t *bytes, size_t len,
                         uint64_t expected_term, kraftSubmitRefusal *out_why,
                         uint64_t *out_index, uint64_t *out_term) {
    tls_submit_refusal = KRAFT_SUBMIT_REFUSAL_OTHER;
    const bool ok = kraftSubmitImpl(state, bytes, len, (kraftTerm)expected_term,
                                    out_index, out_term);
    if (out_why) {
        *out_why = ok ? KRAFT_SUBMIT_REFUSAL_NONE : tls_submit_refusal;
    }
    return ok;
}

bool kraftSubmitEx(kraftState *state, const uint8_t *bytes, size_t len,
                   kraftSubmitRefusal *out_why, uint64_t *out_index,
                   uint64_t *out_term) {
    return kraftSubmitFencedEx(state, bytes, len, /*expected_term=*/0, out_why,
                               out_index, out_term);
}

bool kraftSubmit(kraftState *state, const uint8_t *bytes, size_t len) {
    /* The index-blind form.  Every caller of it is one that does not
     * await, so it reports nothing because nothing asked. */
    return kraftSubmitImpl(state, bytes, len, /*expected_term=*/0,
                           /*out_index=*/NULL, /*out_term=*/NULL);
}

bool kraftStateLeaderOwnTermApplied(kraftState *state, uint64_t *out_term) {
    if (out_term) {
        *out_term = 0;
    }
    if (!state || !state->self) {
        return false;
    }
    if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
        if (out_term) {
            *out_term = (uint64_t)kraftNodeTermRelaxed(state->self);
        }
        return true;
    }
    if (!IS_LEADER(state->self)) {
        return false;
    }
    const kraftTerm ownTerm = state->self->consensus.leaderTerm
                                  ? state->self->consensus.leaderTerm
                                  : kraftNodeTermRelaxed(state->self);
    if (out_term) {
        *out_term = (uint64_t)ownTerm;
    }
    const kraftRpcUniqueIndex at =
        atomic_load_explicit(&state->materializedIndex, memory_order_acquire);
    if (at == 0) {
        return false;
    }
    kraftTerm atTerm = 0;
    bool known = false;
    {
        const uint8_t *dummy = NULL;
        size_t dummyLen = 0;
        uint64_t dummyCmd = 0;
        /* logReadLock: one scalar read (the term at one index). */
        pthread_mutex_lock(&state->logReadLock);
        if (at == state->snapshot.lastIncludedIndex) {
            atTerm = state->snapshot.lastIncludedTerm;
            known = true;
        } else {
            /* Absent or a failed read alike leaves it unproven, and the
             * caller refuses: nothing is decided on a term never read. */
            known = kvidxRead(KRAFT_ENTRIES(state), at, &atTerm, &dummyCmd,
                              &dummy, &dummyLen) == KVIDX_OK;
        }
        pthread_mutex_unlock(&state->logReadLock);
    }
    return known && atTerm == ownTerm;
}

/* THE EMBEDDER'S ADMISSION, at the mint point (kraft.h, internals.submit):
 * asked on the owner, in the frame that appends, after every refusal of
 * kraft's own and before an index is minted.  A refusal is noted
 * ADMISSION and nothing is minted. */
static bool kraftSubmitAdmitted_(kraftState *state, const uint8_t *bytes,
                                 size_t len) {
    if (!state->internals.submit.admit ||
        state->internals.submit.admit(state, bytes, len)) {
        return true;
    }
    /* A refusal for want of an own-term entry must not wait on an entry
     * nothing appends: the no-op is re-driven first, so the class noted
     * below is the one the caller reads. */
    kraftRpcLeaderOwnTermNoopDrive(state);
    kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_ADMISSION);
    return false;
}

/* THE MINT, one act of the state's owner (kraft.h, `ownerId`): the
 * index mint, the kvidx append and the broadcast run in the owner's
 * program order, so two mints are two acts of one thread and neither
 * can observe the other half-done.  A standalone state's owner is
 * registered too (the embedder's stage), so a mint from any other thread
 * is counted at the entry check below. */
static bool kraftSubmitImpl(kraftState *state, const uint8_t *bytes, size_t len,
                            kraftTerm expected_term, uint64_t *out_index,
                            uint64_t *out_term) {
    if (!state || !state->self || !bytes || len == 0) {
        return false;
    }
    /* THE OWNER'S ENTRY: a leader mint (kraft.h, `ownerId`). */
    (void)kraftStateOwnerNoteEntry(state, "kraftSubmit");

    /* SELF-RE-ENTRY, refused before anything is minted.  This thread is
     * inside THIS state's mint, in the embedder's standalone-write
     * callback, which is appending rows at the tail it read: a nested
     * mint would take the same tail, two writers of one index range
     * interleaved by the call stack.  Nothing has been minted or
     * appended here, so the refusal is retry-safe in the strongest
     * sense. */
    if (kraftSubmitWouldReenter(state)) {
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_REENTRANT);
        kraftLogLine("[KRAFT-INTEGRITY] submit REFUSED: this thread is "
                     "already inside this group's submit section (the "
                     "embedder's standalone-write callback) — nothing "
                     "minted, nothing appended, caller re-drives\n");
        return false;
    }

    /* RAFT mode: only the leader may submit.  Use the leader-side
     * RPC machinery (PopulateEntryAppend + LeaderSendRpc) so the
     * entry is appended to the leader's log AND broadcast to
     * followers via AppendEntries in one atomic flow.  This is
     * the same pattern loopy-demo uses for client SUBMIT — the
     * proven replication path.  Without this, RAFT-mode submits
     * would only land in the leader's local log and never reach
     * followers, breaking cluster-wide consistency.
     *
     * Non-leader submits return false; callers must route writes
     * to the current leader (leader-forwarding is the embedder's
     * responsibility, not kraft's). */
    if (state->mode.runningAs == KRAFT_RUN_MODE_RAFT) {
        if (!IS_LEADER(state->self)) {
            kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_NOT_LEADER);
            return false;
        }
        if (!state->internals.entry.encode || !state->internals.entry.release) {
            /* Entry codec missing (runtime tier transition unwired it,
             * or a per-group state was published before its codec
             * install).  REFUSE — never fall through to the local-only
             * append below.  That fallback minted ++currentIndex with
             * NO one-writer-per-term re-test, NO
             * transfer freeze, and stamped the LIVE term (not
             * leaderTerm) — so a node whose term had advanced under it
             * appended an unbroadcast phantom entry at (currentTerm,
             * localNext).  A phantom row raises the restated tail for the
             * §5.4.1 election comparison, so this node can later WIN an
             * election carrying an entry the cluster never agreed to
             * and force-deliver it via catchup over the true leader's
             * DIFFERENT entry at the same (term, index) — a same-term
             * log fork.  Refusal is honest: without a codec nothing can be
             * broadcast, so the entry could never commit anyway. */
            kraftLogLine("[KRAFT-INTEGRITY] RAFT-mode submit REFUSED: entry "
                         "codec unwired (tier transition / pre-install "
                         "window) — nothing appended, caller retries after "
                         "rewire\n");
            kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED);
            return false;
        } else {
            /* ONE WRITER PER TERM, re-tested beside the mint.  The role
             * test and the mint are one act of the owner, so this cannot
             * fire on a stale read; it stays as a named refusal for a
             * role forced outside the election path, and costs a branch.
             * Refuse retryably — the caller re-routes to the current
             * leader.
             *
             * leaderTerm == 0 only for a role forced outside the
             * election path (test harness); fall back to accepting so
             * behaviour there is unchanged. */
            const kraftTerm submitLeaderTerm =
                state->self->consensus.leaderTerm;
            if (!IS_LEADER(state->self) ||
                (submitLeaderTerm != 0 &&
                 kraftNodeTermRelaxed(state->self) != submitLeaderTerm)) {
                kraftNoteSubmitRefusedTermAdvanced();
                kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TERM_ADVANCED);
                return false;
            }
            /* THE CALLER'S TERM FENCE, one more conjunct of the same act:
             * the entry is stamped with the term read here, so a caller
             * that named another term is refused before anything is
             * minted — the entry can never enter this log in a term its
             * caller did not address. */
            if (expected_term != 0 &&
                kraftNodeTermRelaxed(state->self) != expected_term) {
                kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TERM_FENCED);
                return false;
            }
            /* TRANSFER WRITE FREEZE (Raft thesis §3.10): an in-flight
             * leadership transfer freezes the log frontier so the
             * catch-up gate's targetMatch >= currentIndex snapshot
             * stays true through the target's election.  The transfer
             * machine's gate is an act of the same owner, so no append
             * can land between the gate's read and TimeoutNow.  Refuse
             * retryably — bounded by the per-transfer timeout.
             *
             * The mint (kraftRpcPopulateEntryAppend) judges the freeze
             * again, for every caller.  This door stays AHEAD of the
             * embedder admission below because that admission has a side
             * effect (an admitted control floor raises the leader's own
             * floor): a submit the freeze refuses must be refused before
             * it, so no floor moves with no row behind it, and its
             * caller reads TRANSFER_BLOCKED rather than an admission
             * refusal. */
            if (kraftTransferIsBlocking(state)) {
                kraftNoteSubmitRefusedTransferBlocked();
                kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED);
                return false;
            }
            /* THE EMBEDDER'S ADMISSION, the last test before the mint and
             * in the same owner act, so no other append lands between
             * its answer and this entry's index. */
            if (!kraftSubmitAdmitted_(state, bytes, len)) {
                return false;
            }
            kraftRpc rpc;
            memset(&rpc, 0, sizeof(rpc));
            if (!kraftRpcPopulateEntryAppend(state, &rpc,
                                             KRAFT_STORAGE_CMD_APPEND_ENTRIES,
                                             bytes, (uint64_t)len)) {
                return false;
            }
            const bool sent = kraftRpcLeaderSendRpc(state, &rpc);
            /* THE APPENDED INDEX, read in the mint's own act, and only
             * where the append is PROVEN.
             *
             * `kraftRpcPopulateEntryAppend` set `currentIndex` to the
             * index it minted; `kraftRpcLeaderSendRpc` does not re-mint
             * a stale pre-mint — it REFUSES it (STALE_MINT /
             * INDEX_OCCUPIED) and rolls `currentIndex` back to durable
             * max.  So `sent == true` means the entry is in THIS log at
             * exactly this index, and a false reports nothing at all.
             * Every mint on this state is an act of its owner, so
             * nothing can have moved the value in between. */
            if (sent && out_index) {
                *out_index =
                    (uint64_t)kraftNodeCurrentIndexRelaxed(state->self);
            }
            /* AND THE TERM THAT INDEX WAS MINTED UNDER, read here for
             * the same reason and with the same proof.  The entry
             * kraftRpcPopulateEntryAppend stamped carries this term,
             * and nothing else runs on this state inside this act.
             * Read afterwards by the
             * caller it would name the term the append was OBSERVED
             * under — a different statement in exactly the
             * leadership-change window the (index, term) pair exists
             * to describe. */
            if (sent && out_term) {
                *out_term = (uint64_t)kraftNodeTermRelaxed(state->self);
            }
            if (rpc.entry) {
                state->internals.entry.release(&rpc);
            }
            return sent;
        }
    }

    /* STANDALONE: assign a fresh log index + append locally.  The state's
     * registered owner (the embedder's stage) makes every mint, so the
     * read-modify-write below is its program order; an entry off it was
     * counted at the owner's entry check above.  (RAFT mode never
     * reaches here: the codec-wired path returns above and the
     * codec-unwired case refuses.) */
    const kraftTerm term = kraftNodeTermRelaxed(state->self);
    /* The caller's term fence, as in the RAFT arm: the entry is stamped
     * with `term`, read in this act. */
    if (expected_term != 0 && term != expected_term) {
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TERM_FENCED);
        return false;
    }
    /* The embedder's admission, as in the RAFT arm: before the mint. */
    if (!kraftSubmitAdmitted_(state, bytes, len)) {
        return false;
    }
    /* MINT LOCALLY; publish AFTER the append.  The append goes through
     * the ONE DOOR (kraftLogAppendDurable): it commits inside this
     * thread's own exclusive bracket, so the tail restated below names a
     * durable row (INV-LOG-TAIL-DURABLE, kraft.h `currentIndex`), and a
     * transaction another thread holds on this log REFUSES it
     * (BEGIN_FOREIGN, re-mintable) rather than letting the row ride a
     * transaction whose owner may abort it.  A failed append publishes
     * nothing and the next mint re-reads the unchanged tail, so no index
     * slot is skipped. */
    const kraftRpcUniqueIndex index =
        kraftNodeCurrentIndexRelaxed(state->self) + 1;

    kraftSubmitRefusal appendWhy = KRAFT_SUBMIT_REFUSAL_NONE;
    if (!kraftLogAppendDurable(state, index, term,
                               KRAFT_STORAGE_CMD_APPEND_ENTRIES, bytes,
                               (uint64_t)len, &appendWhy)) {
        kraftSubmitRefusalNote(appendWhy);
        return false;
    }
    kraftStateSetLogTail(state, index, term);
    /* The append SUCCEEDED at `index`, minted three lines above in this
     * same act — the strongest form of "the index came from the
     * call that appended it".  The failure arm above published nothing
     * and returned without reporting, so a caller never sees an
     * index for an entry that is not in this log. */
    if (out_index) {
        *out_index = (uint64_t)index;
    }
    /* The standalone arm's term is the one read beside the mint and
     * stamped into the entry by kraftLogAppendRow — so the pair reported
     * here is the entry's own. */
    if (out_term) {
        *out_term = (uint64_t)term;
    }

    /* Standalone: a single node IS its own quorum, so the entry is
     * committed in this act and applied here through the registered
     * apply callback, unless an index below it is held, which is
     * re-probed first (kraftStandaloneCommitThrough, rpc.h, states who
     * advances a standalone commitIndex and why its walk is unbudgeted). */
    if (state->mode.runningAs == KRAFT_RUN_MODE_STANDALONE) {
        kraftStandaloneCommitThrough(state, index);
    }
    /* else (KRAFT_RUN_MODE_RAFT): broadcast to followers.
     * That branch waits for B.5 multi-node bring-up. */
    return true;
}

const char *
kraftMembershipSubmitOutcomeName(kraftMembershipSubmitOutcome outcome) {
    switch (outcome) {
    case KRAFT_MEMBERSHIP_SUBMIT_OK:
        return "ok";
    case KRAFT_MEMBERSHIP_SUBMIT_NOT_RAFT:
        return "not_raft";
    case KRAFT_MEMBERSHIP_SUBMIT_NOT_LEADER:
        return "not_leader";
    case KRAFT_MEMBERSHIP_SUBMIT_JOINT_OPEN:
        return "joint_open";
    case KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD:
        return "bad_payload";
    case KRAFT_MEMBERSHIP_SUBMIT_APPEND_FAILED:
        return "append_failed";
    case KRAFT_MEMBERSHIP_SUBMIT_TERM_UNCOMMITTED:
        return "term_uncommitted";
    case KRAFT_MEMBERSHIP_SUBMIT_MULTI_MEMBER:
        return "multi_member";
    case KRAFT_MEMBERSHIP_SUBMIT_UNIDENTIFIABLE_MEMBER:
        return "unidentifiable_member";
    case KRAFT_MEMBERSHIP_SUBMIT_NO_VOTER:
        return "no_voter";
    }
    return "unknown";
}

static bool membershipIdSetHas(const kraftNodeId *ids, size_t count,
                               kraftNodeId id) {
    for (size_t i = 0; i < count; i++) {
        if (ids[i] == id) {
            return true;
        }
    }
    return false;
}

/* INV-KRAFT-ONE-MEMBER-PER-ROUND — THE IDENTITY JUDGE (contract at
 * kraftSubmitMembershipChange's declaration).
 *
 * Called in the START's own act on the state's owner, with the joint
 * phase read CLOSED in that act, so the view's baseline run IS the
 * configuration the START would be appended against: nothing can open a
 * round between this read and the append.  Reads only; the caller appends
 * nothing on a refusal.
 *
 * NEW is a SET of ids: a self endpoint the builder named twice, or two
 * spellings of one bind, fold to one member.  Self's baseline row is
 * read as `state->self->nodeId` — the id the embedder asserted at attach
 * equals its own derivation over its bind, so the payload's self
 * endpoint and the row name the same member. */
/* The judge's collector over the parser's visit: one (id, role) per
 * distinct id, refusing an unidentifiable member and a member named
 * twice with two roles. */
typedef struct membershipJudgeSet {
    kraftNodeId *ids;
    kraftMemberRole *roles;
    size_t count;
    kraftNodeId (*idOf)(const char *, size_t, int);
    kraftMembershipSubmitOutcome verdict;
} membershipJudgeSet;

static bool membershipJudgeCollect_(void *ud, const kraftMemberRecord *rec) {
    membershipJudgeSet *set = (membershipJudgeSet *)ud;
    const kraftNodeId id = set->idOf(
        rec->ip.ip, strnlen(rec->ip.ip, sizeof(rec->ip.ip)), rec->ip.port);
    if (id == 0) {
        set->verdict = KRAFT_MEMBERSHIP_SUBMIT_UNIDENTIFIABLE_MEMBER;
        return false;
    }
    for (size_t i = 0; i < set->count; i++) {
        if (set->ids[i] == id) {
            if (set->roles[i] != rec->role) {
                set->verdict = KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD;
                return false;
            }
            return true;
        }
    }
    set->ids[set->count] = id;
    set->roles[set->count] = rec->role;
    set->count++;
    return true;
}

static kraftMembershipSubmitOutcome
membershipIdentityJudge(kraftState *state, const uint8_t *bytes, size_t len) {
    kraftNodeId (*const idOf)(const char *, size_t, int) =
        state->config.nodeIdForEndpoint;
    if (!idOf) {
        return KRAFT_MEMBERSHIP_SUBMIT_OK;
    }
    /* THE SET THE ROUND WOULD MATERIALISE, read by the ONE parser the
     * fold reads it with (kraftConfigPayloadParse): whole member
     * records, a trailing element ignored.  A payload the parser
     * refuses is BAD_PAYLOAD here, and never reaches a follower. */
    size_t members = 0;
    if (!kraftConfigPayloadParse(bytes, len, &members, NULL, NULL, NULL,
                                 NULL)) {
        return KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD;
    }
    membershipJudgeSet newSet = {
        .ids = zcalloc(members, sizeof(*newSet.ids)),
        .roles = zcalloc(members, sizeof(*newSet.roles)),
        .count = 0,
        .idOf = idOf,
        .verdict = KRAFT_MEMBERSHIP_SUBMIT_OK,
    };
    if (!newSet.ids || !newSet.roles) {
        zfree(newSet.ids);
        zfree(newSet.roles);
        return KRAFT_MEMBERSHIP_SUBMIT_APPEND_FAILED;
    }
    (void)kraftConfigPayloadParse(bytes, len, NULL, NULL, NULL,
                                  membershipJudgeCollect_, &newSet);
    kraftMembershipSubmitOutcome verdict = newSet.verdict;
    if (verdict == KRAFT_MEMBERSHIP_SUBMIT_OK) {
        size_t voters = 0;
        for (size_t i = 0; i < newSet.count; i++) {
            voters += newSet.roles[i] == KRAFT_MEMBER_VOTER ? 1 : 0;
        }
        if (voters == 0) {
            verdict = KRAFT_MEMBERSHIP_SUBMIT_NO_VOTER;
        }
    }
    if (verdict != KRAFT_MEMBERSHIP_SUBMIT_OK) {
        zfree(newSet.ids);
        zfree(newSet.roles);
        return verdict;
    }

    kraftStateNodeReadersEnter(state);
    const kraftMembershipView *view = kraftMembershipSnapshot(state);
    const size_t oldRows = view ? (size_t)view->oldCount : 0;
    kraftNodeId *oldIds = oldRows ? zcalloc(oldRows, sizeof(*oldIds)) : NULL;
    kraftMemberRole *oldRoles =
        oldRows ? zcalloc(oldRows, sizeof(*oldRoles)) : NULL;
    size_t oldCount = 0;
    if (!view || oldRows == 0) {
        /* No published baseline: nothing to compare against, so the
         * difference is not computable — refused, never guessed. */
        verdict = KRAFT_MEMBERSHIP_SUBMIT_UNIDENTIFIABLE_MEMBER;
    } else if (!oldIds || !oldRoles) {
        verdict = KRAFT_MEMBERSHIP_SUBMIT_APPEND_FAILED;
    } else {
        for (size_t i = 0; i < oldRows; i++) {
            const kraftMembershipMember *row = &view->members[i];
            const kraftNodeId id =
                row->isSelf ? state->self->nodeId : row->nodeId;
            if (id == 0) {
                verdict = KRAFT_MEMBERSHIP_SUBMIT_UNIDENTIFIABLE_MEMBER;
                break;
            }
            if (!membershipIdSetHas(oldIds, oldCount, id)) {
                oldRoles[oldCount] = row->role;
                oldIds[oldCount++] = id;
            }
        }
    }
    kraftStateNodeReadersExit(state);

    if (verdict == KRAFT_MEMBERSHIP_SUBMIT_OK) {
        /* ONE MEMBER PER ROUND, where a member's ROLE CHANGE is one
         * change (a promotion round moves one learner to voter and
         * nothing else). */
        size_t delta = 0;
        for (size_t i = 0; i < oldCount; i++) {
            delta +=
                membershipIdSetHas(newSet.ids, newSet.count, oldIds[i]) ? 0 : 1;
        }
        for (size_t i = 0; i < newSet.count; i++) {
            size_t at = oldCount;
            for (size_t j = 0; j < oldCount; j++) {
                if (oldIds[j] == newSet.ids[i]) {
                    at = j;
                    break;
                }
            }
            if (at == oldCount) {
                delta += 1;
            } else if (oldRoles[at] != newSet.roles[i]) {
                delta += 1;
            }
        }
        if (delta > 1) {
            KC_LOG("reject: round changes %zu members (old=%zu new=%zu)", delta,
                   oldCount, newSet.count);
            verdict = KRAFT_MEMBERSHIP_SUBMIT_MULTI_MEMBER;
        }
    }
    zfree(oldRoles);
    zfree(oldIds);
    zfree(newSet.ids);
    zfree(newSet.roles);
    return verdict;
}

kraftMembershipSubmitOutcome
kraftSubmitMembershipChange(kraftState *state, const uint8_t *new_config_bytes,
                            size_t new_config_len) {
    KC_LOG("SubmitMembershipChange entry state=%p len=%zu", (void *)state,
           new_config_len);
    if (!state || !state->self) {
        KC_LOG("reject: state/self NULL");
        return KRAFT_MEMBERSHIP_SUBMIT_NOT_RAFT;
    }
    /* THE OWNER'S ENTRY: a membership round's mint. */
    (void)kraftStateOwnerNoteEntry(state, "kraftSubmitMembershipChange");
    if (!new_config_bytes || new_config_len == 0) {
        KC_LOG("reject: NULL/empty config");
        return KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD;
    }
    KC_LOG("SubmitMembershipChange: self->nodeId=%" PRIu64
           " runningAs=%d is_leader=%d any_joint=%d",
           (uint64_t)state->self->nodeId, (int)state->mode.runningAs,
           IS_LEADER(state->self) ? 1 : 0,
           kraftOperatingUnderJointConsensusAny(state) ? 1 : 0);
    if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
        KC_LOG("reject: runningAs != RAFT (%d)", (int)state->mode.runningAs);
        return KRAFT_MEMBERSHIP_SUBMIT_NOT_RAFT;
    }
    if (!IS_LEADER(state->self)) {
        KC_LOG("reject: not leader");
        return KRAFT_MEMBERSHIP_SUBMIT_NOT_LEADER;
    }
    /* THE JOINT-OPEN ADMISSION GATE, AS ONE READ.
     *
     * `kraftOperatingUnderJointConsensusAny` is two loads of two plain
     * fields, and the END arm of kraftRpcJointConsensusFold
     * writes them in the order `startIndex = 0; endIndex = idx;`.  A
     * reader that observed the first store and not yet the second read
     * Any == FALSE and was ADMITTED INTO AN OPEN END PHASE — not an
     * exotic memory model: permitted on TSO, and trivially by the
     * compiler.  Admitted there, the START arm's own first clause fires
     * and runs the END's commit transition on THIS thread while the
     * transport loop may be inside the same transition; two concurrent
     * finalizes execute clear(OLD)+swap twice, and the double swap
     * leaves NODES_OLD pointing at the CLEARED vec — an EMPTY VOTER SET,
     * with both entry guards having passed before either swap.
     *
     * READ FROM THE PUBLISHED VIEW, which is why the phase indices live
     * INSIDE it.  Both fields are written inside ONE membership
     * critical section and published together, so one acquire load of
     * the view is one COHERENT observation of the pair and the tear is
     * gone by construction.
     *
     * The gate and the append below are ONE act of the state's owner:
     * no other submitter and no fold can run between them, so the check
     * is not re-taken before the append. */
    kraftStateNodeReadersEnter(state);
    const kraftMembershipView *gateView = kraftMembershipSnapshot(state);
    const bool jointOpen =
        gateView
            ? (gateView->jointStartIndex != 0 || gateView->jointEndIndex != 0)
            : kraftOperatingUnderJointConsensusAny(state);
    const kraftRpcUniqueIndex gateStart =
        gateView ? gateView->jointStartIndex
                 : atomic_load_explicit(&state->jointConsensusStartIndex,
                                        memory_order_relaxed);
    const kraftRpcUniqueIndex gateEnd =
        gateView ? gateView->jointEndIndex : state->jointConsensusEndIndex;
    kraftStateNodeReadersExit(state);
    /* The coherent pair is read only by the rejection trace below,
     * which compiles out. */
    (void)gateStart;
    (void)gateEnd;
    if (jointOpen) {
        KC_LOG("reject: already in joint consensus "
               "(startIdx=%" PRIu64 " endIdx=%" PRIu64 " commitIndex=%" PRIu64
               ")",
               (uint64_t)gateStart, (uint64_t)gateEnd,
               (uint64_t)kraftStateCommitIndexRelaxed(state));
        return KRAFT_MEMBERSHIP_SUBMIT_JOINT_OPEN;
    }
    if (!flexValidateBuffer(new_config_bytes, new_config_len)) {
        KC_LOG("reject: invalid flex payload");
        return KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD;
    }

    /* Through the control-append funnel: a membership START dropped on
     * a mint collision is not re-driven by anything (unlike the END,
     * which the commit-advance auto-emit re-fires), so the whole
     * joint-consensus transition would silently never begin. */

    /* INV-KRAFT-ONE-MEMBER-PER-ROUND, judged here — with the phase read
     * closed in this same act — and BEFORE the term gate, whose refusal
     * may append: a payload refused for its shape leaves the log exactly
     * as it found it. */
    {
        const kraftMembershipSubmitOutcome identity =
            membershipIdentityJudge(state, new_config_bytes, new_config_len);
        if (identity != KRAFT_MEMBERSHIP_SUBMIT_OK) {
            return identity;
        }
    }

    /* INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT (contract in kraft.h, at
     * this function's declaration): no START until this leader's
     * commitIndex names an entry of its OWN term.  Read in the same act
     * as the START's append, so nothing can append between them — the
     * no-op re-append below included.
     *
     * The JOINT_OPEN gate above is not enough on its own: the boot fold
     * (kraftReconstructMembershipReadFromLog) closes an appended END's phase
     * without proof of its commit, so a rebooted node that wins an
     * election reads the phase CLOSED over an END that may never
     * commit.  A follower receiving this leader's next START would then
     * take that START as proof the END committed and drop the END's
     * undo record, and a later truncation of both would leave that
     * follower with a configuration its log does not fold to.
     *
     * The term compared is the LEADERSHIP term — the term every append
     * of this stint is stamped with, and so the term the START would
     * carry.  The committed entry's term is read from the log, or from
     * the snapshot metadata when commitIndex is the snapshot boundary,
     * because a compacted prefix is committed and `lastIncludedTerm` is
     * the term of exactly that index.  A term that cannot be read
     * refuses: the gate admits only on proof. */
    const kraftTerm ownTerm = state->self->consensus.leaderTerm
                                  ? state->self->consensus.leaderTerm
                                  : kraftNodeTermRelaxed(state->self);
    const kraftRpcUniqueIndex commitAt = kraftStateCommitIndexRelaxed(state);
    kraftTerm commitTerm = 0;
    bool commitTermKnown = false;
    uint64_t tailIdx = 0;
    kraftTerm tailTerm = 0;
    /* Whether the tail's term was READ: an empty body (NOT_FOUND) is a
     * tail of term 0, but a failed read names no tail term, so the no-op
     * re-drive below is skipped rather than decided on a read never
     * made. */
    bool tailTermRead = true;
    {
        const uint8_t *gDummy = NULL;
        size_t gDummyLen = 0;
        uint64_t gDummyCmd = 0;
        /* logReadLock: scalar-only reads (two terms and the max key). */
        pthread_mutex_lock(&state->logReadLock);
        if (commitAt != 0 && commitAt == state->snapshot.lastIncludedIndex) {
            commitTerm = state->snapshot.lastIncludedTerm;
            commitTermKnown = true;
        } else if (commitAt != 0) {
            commitTermKnown =
                kvidxRead(KRAFT_ENTRIES(state), commitAt, &commitTerm,
                          &gDummyCmd, &gDummy, &gDummyLen) == KVIDX_OK;
        }
        const kvidxError tailMax =
            kvidxReadMaxKey(KRAFT_ENTRIES(state), &tailIdx);
        if (tailMax == KVIDX_OK && tailIdx > 0) {
            tailTermRead =
                kvidxRead(KRAFT_ENTRIES(state), tailIdx, &tailTerm, &gDummyCmd,
                          &gDummy, &gDummyLen) == KVIDX_OK;
        } else if (tailMax != KVIDX_ERROR_NOT_FOUND) {
            tailTermRead = false;
        }
        pthread_mutex_unlock(&state->logReadLock);
    }
    if (!commitTermKnown || commitTerm != ownTerm) {
        if (!tailTermRead) {
            /* The tail's term is unread: whether a no-op is owed is not
             * known, so none is appended here; TERM_UNCOMMITTED stands
             * and the leader's beat drive re-reads the tail. */
            KC_LOG("reject: no committed entry of this leader's term, and the "
                   "tail's term is unread — no re-drive this call");
            return KRAFT_MEMBERSHIP_SUBMIT_TERM_UNCOMMITTED;
        }
        /* THE RE-DRIVE (Lemma Q: a quiet group can still change
         * membership).  An own-term entry on the tail commits by
         * ordinary replication wherever a majority is reachable, and
         * then this gate opens.  A tail with NO own-term entry — the
         * promotion's no-op refused by the control funnel — has nothing
         * that will ever commit at this term, so the refusal appends the
         * no-op itself, through the same funnel the promotion uses.  It
         * appends only while the tail lacks an own-term entry, so it
         * cannot loop: after one append the tail holds one.  Under a
         * standing transfer the re-drive is not owed: the mint's frontier
         * freeze would refuse it. */
        const kraftOwnTermNoopRedrive redrive =
            kraftRpcLeaderRedriveOwnTermNoop(state, ownTerm, tailTerm);
        if (redrive != KRAFT_OWN_TERM_NOOP_NOT_OWED) {
            kraftMembershipTermNoopRedrivenNote(redrive ==
                                                KRAFT_OWN_TERM_NOOP_APPENDED);
        }
        KC_LOG("reject: no committed entry of this leader's term "
               "(commitIndex=%" PRIu64 " commitTerm=%" PRIu64
               " known=%d ownTerm=%" PRIu64 " tailTerm=%" PRIu64 ")",
               (uint64_t)commitAt, (uint64_t)commitTerm,
               commitTermKnown ? 1 : 0, (uint64_t)ownTerm, (uint64_t)tailTerm);
        return KRAFT_MEMBERSHIP_SUBMIT_TERM_UNCOMMITTED;
    }

    const bool sent = kraftRpcLeaderAppendControlEntry(
        state, KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START, new_config_bytes,
        new_config_len);
    KC_LOG("LeaderSendRpc → %s (currentIdx=%" PRIu64 ")", sent ? "OK" : "FAIL",
           (uint64_t)kraftNodeCurrentIndexRelaxed(state->self));
    return sent ? KRAFT_MEMBERSHIP_SUBMIT_OK
                : KRAFT_MEMBERSHIP_SUBMIT_APPEND_FAILED;
}

kvidxError kraftLogReadEntryTermCmd(kraftState *state, kraftRpcUniqueIndex idx,
                                    kraftTerm *out_term, uint64_t *out_cmd) {
    if (!state || idx == 0) {
        return KVIDX_ERROR_NOT_FOUND;
    }
    kraftTerm term = 0;
    uint64_t cmd = 0;
    const uint8_t *data = NULL;
    size_t len = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError found =
        kvidxRead(KRAFT_ENTRIES(state), idx, &term, &cmd, &data, &len);
    pthread_mutex_unlock(&state->logReadLock);
    if (found == KVIDX_OK) {
        if (out_term) {
            *out_term = term;
        }
        if (out_cmd) {
            *out_cmd = cmd;
        }
    }
    return found;
}

/* THE DURABLE SEEDS' ONE CLAMP: the local log's high-water mark, which a
 * seed may never exceed — a watermark above it claims entries this node
 * does not physically hold.  On a CUT the mark is the larger of the
 * body's tail and the bound: an empty body above a cut still covers the
 * bound (the store's floor attested it at the restore), and a body above
 * the bound covers its tail.  A SEAT's bound covers nothing applied and
 * never raises the mark.  KVIDX_OK with `*clamped` the seed clamped to
 * the mark and `*held` (when non-NULL) whether the log holds anything at
 * all — an empty log has no mark and clamps nothing, and each seed states
 * what it does then.  A FAILED read of the body's max answers its code
 * with neither output written: the mark is unknown, so no seed may be
 * taken from it. */
[[nodiscard]] static kvidxError
kraftStateDurableSeedClampRead_(kraftState *state, kraftRpcUniqueIndex seed,
                                const char *which, kraftRpcUniqueIndex *clamped,
                                bool *held) {
    uint64_t log_max = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &log_max);
    bool have_max = maxRead == KVIDX_OK;
    if (!kvidxReadFailed(maxRead) &&
        state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT &&
        (!have_max || log_max < (uint64_t)state->snapshot.lastIncludedIndex)) {
        log_max = (uint64_t)state->snapshot.lastIncludedIndex;
        have_max = true;
    }
    pthread_mutex_unlock(&state->logReadLock);
    (void)which; /* read only by KC_LOG, which a build may compile out */
    if (kvidxReadFailed(maxRead)) {
        KC_LOG("%s: REFUSED, the log's max read failed (%s); nothing seeded",
               which, kvidxErrorString(maxRead));
        return maxRead;
    }
    if (held) {
        *held = have_max;
    }
    *clamped = seed;
    if (have_max && seed > (kraftRpcUniqueIndex)log_max) {
        KC_LOG("%s: CLAMPED %" PRIu64 " -> %" PRIu64 " (above local log max)",
               which, (uint64_t)seed, log_max);
        *clamped = (kraftRpcUniqueIndex)log_max;
    }
    return KVIDX_OK;
}

kvidxError
kraftStateApplySeedFromDurable(kraftState *state,
                               kraftRpcUniqueIndex applied_watermark) {
    if (!state) {
        return KVIDX_OK;
    }
    /* THIS SEED IS AN ASSERTION, NOT A HINT: it declares that every
     * index <= applied_watermark has already taken effect on this node.
     * Acting on a WRONG one is unrecoverable — kraftApplyCommitted only walks
     * above lastApplied, and kraftUpdateCommitIndex rejects any N <=
     * lastApplied, so a committed entry the seed skipped is never
     * applied and never re-driven. It is also silent. The error is
     * strictly one-sided (too low merely re-applies, and every embedder
     * apply path is idempotent), so both guards below resolve DOWNWARD.
     *
     * CLAMP to the local log's high-water mark
     * (kraftStateDurableSeedClampRead_, the one clamp both durable seeds
     * take; an empty log clamps nothing here, as it never has).  A
     * FAILED read of the mark seeds nothing and answers its code: the
     * boot refuses by name rather than seed above a log it never read. */
    kraftRpcUniqueIndex seed = 0;
    const kvidxError clamp = kraftStateDurableSeedClampRead_(
        state, applied_watermark, "SEED_APPLIED", &seed, NULL);
    if (clamp != KVIDX_OK) {
        return clamp;
    }

    /* RAISE-ONLY. A bare assignment let a second seed call, or a seed
     * arriving after any apply had already run, move the frontier
     * BACKWARDS — which does not lose data (the tail re-applies) but
     * does re-drive entries already materialized, and silently
     * contradicts the assertion a previous caller made. */
    if (seed <= kraftStateLastAppliedRelaxed(state)) {
        D("SEED_APPLIED: ignored %" PRIu64 " (not above lastApplied=%" PRIu64
          ")",
          (uint64_t)seed, (uint64_t)kraftStateLastAppliedRelaxed(state));
        return KVIDX_OK;
    }

    kraftStateLastAppliedStore(state, seed);
    if (kraftStateCommitIndexRelaxed(state) < seed) {
        kraftStateCommitIndexStore(state, seed);
    }

    /* Seed the materialization frontier to the SAME value.  At rest the
     * live invariant is M == lastApplied — both apply-loop tails store
     * M = state->lastApplied post-completion — and this seed runs at
     * boot with the apply gate still closed, so no in-flight apply can
     * make them legitimately differ here.  The seed's ASSERTION ("every
     * index <= seed already took effect on this node") is exactly M's
     * contract ("M >= i => index i's effect is present, never observed-
     * absent by a respecting reader"): at boot those effects are the
     * durably-committed rows already in the embedder's store, so a
     * post-restart reader that gates on M >= i (kraftCommitAwait,
     * kraftReadIndexAwait, the cross-shard read barrier's
     * grp->materializedIndex disjunct) finds the row rather than
     * parking forever on a quiesced node.  Without this the field is
     * zero-initialised and only advances on the FIRST live apply, so on
     * a node that takes no new writes after restart every such waiter
     * hangs.
     *
     * RAISE-ONLY and monotone (the atomic's own contract).  We are past
     * the seed <= lastApplied guard, so seed exceeds the pre-seed
     * lastApplied, which at this boot site equals M; the guard below
     * still refuses to lower M should a live apply ever have advanced it
     * first (it cannot at this site, but the store must never regress
     * the frontier). */
    {
        const kraftRpcUniqueIndex prev_mat = atomic_load_explicit(
            &state->materializedIndex, memory_order_relaxed);
        if (seed > prev_mat) {
            atomic_store_explicit(&state->materializedIndex, seed,
                                  memory_order_release);
        }
    }

    D("SEED_APPLIED: node runId=%" PRIu64 ", applied_watermark=%" PRIu64
      " (lastApplied=%" PRIu64 " commitIndex=%" PRIu64
      " materializedIndex=%" PRIu64 ")",
      state->self ? (uint64_t)state->self->runId : 0, (uint64_t)seed,
      kraftStateLastAppliedRelaxed(state), kraftStateCommitIndexRelaxed(state),
      (uint64_t)atomic_load_explicit(&state->materializedIndex,
                                     memory_order_relaxed));
    return KVIDX_OK;
}

/* Contract and proof at the declaration (kraft.h).  The three steps are
 * the contract's three clauses, in its order: the clamp, the raise, the
 * edge. */
kvidxError kraftStateCommitSeedFromDurable(kraftState *state,
                                           kraftRpcUniqueIndex proven_applied) {
    if (!state) {
        return KVIDX_OK;
    }
    /* THE CLAMP — the applied seed's own, so the two seeds can never
     * disagree about which entries this node holds.  An empty log holds
     * no entry a commit could name.  RAISE-ONLY, and commitIndex alone:
     * lastApplied is the applied seed's assertion and is never moved
     * here, so every index above it re-applies. */
    bool held = false;
    kraftRpcUniqueIndex seed = 0;
    const kvidxError clamp = kraftStateDurableSeedClampRead_(
        state, proven_applied, "SEED_COMMIT", &seed, &held);
    if (clamp != KVIDX_OK) {
        /* The mark was never read: nothing seeded, nothing armed. */
        return clamp;
    }
    if (!held || seed <= kraftStateCommitIndexRelaxed(state)) {
        return KVIDX_OK;
    }
    kraftStateCommitIndexStore(state, seed);

    /* THE EDGE.  A raise always leaves commit above lastApplied
     * (lastApplied <= the old commit < seed), and nothing else would
     * apply the backlog on an idle group: due NOW hands it to the
     * state's owner on its first pass. */
    kraftApplyRedriveArmYield(state);
    D("SEED_COMMIT: commitIndex=%" PRIu64 " lastApplied=%" PRIu64
      " (proven applied %" PRIu64 ")",
      (uint64_t)seed, kraftStateLastAppliedRelaxed(state),
      (uint64_t)proven_applied);
    return KVIDX_OK;
}

void kraftStateSetLogTail(kraftState *state, kraftRpcUniqueIndex previousIndex,
                          kraftTerm previousTerm) {
    /* The log-tail restatement: TERM first, INDEX last, both RELEASE.
     * The transport loop reads the pair to cap what it will accept from
     * a follower, and the index is the discriminator there. */
    kraftNodeCurrentTermStore(state->self, previousTerm);
    kraftNodeCurrentIndexStore(state->self, previousIndex);
    D("SET_LOG_TAIL: node runId=%" PRIu64 ", tail [idx=%" PRIu64
      ", term=%" PRIu64 "]",
      (uint64_t)state->self->runId, (uint64_t)previousIndex,
      (uint64_t)previousTerm);
}

/* Restate the log tail (`self->consensus.{currentIndex,currentTerm}`) from
 * the published chain vector, or from STORAGE while it is unfolded.  MUST
 * follow every operation that shortens the log (a truncation, an aborted
 * follower batch, recovery): the restated pair is the discriminator of the
 * follower heartbeat cap and the next leader mint's base, so a tail left
 * stale past a truncation is a hazard.  A FAILED read restates nothing and
 * answers false ("tail unchanged"): the vote comparison and the campaign
 * read the log itself, and refuse on a failed read rather than fall back
 * to this pair.  Runs on the state's owner, or at boot; its writer class
 * is declared at `currentIndex` in kraft.h. */
bool kraftStateRefreshLogTail(kraftState *state) {
    uint64_t maxIndex = 0;
    uint64_t maxTerm = 0;
    uint64_t cmd = 0;
    const uint8_t *data = NULL;
    size_t len = 0;

    /* The highest index in the log and its term: the vector's last
     * position, else two scalar reads of the store (data pointer unused),
     * under logReadLock either way.
     *
     * A BODY THAT DOES NOT PASS THE SNAPSHOT BOUND RESTATES THE BOUND
     * (either shape): the bound is the log's entry at its index, so an
     * empty body above a CUT is the tail (bound, bound term) — the pair
     * the Election Restriction fallback, the heartbeat cap and the next
     * leader mint (tail + 1) must read — never (0, 0). */
    pthread_mutex_lock(&state->logReadLock);
    const uint64_t boundIndex = (uint64_t)state->snapshot.lastIncludedIndex;
    const uint64_t boundTerm = (uint64_t)state->snapshot.lastIncludedTerm;
    if (kraftLogChainFolded(state)) {
        const size_t count = state->logChain.count;
        const uint64_t end = (uint64_t)state->logChain.base + count;
        const bool body = count != 0 && end > boundIndex;
        const uint64_t index = body ? end : boundIndex;
        const uint64_t term =
            body ? (uint64_t)state->logChain.at[count - 1].term : boundTerm;
        pthread_mutex_unlock(&state->logReadLock);
        kraftNodeCurrentTermStore(state->self, term);
        kraftNodeCurrentIndexStore(state->self, index);
        return true;
    }
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIndex);
    if (maxRead == KVIDX_ERROR_NOT_FOUND) {
        pthread_mutex_unlock(&state->logReadLock);
        D("REFRESH_LOG_TAIL: body empty, tail restated to the bound (%" PRIu64
          ", %" PRIu64 ")",
          boundIndex, boundTerm);
        kraftNodeCurrentTermStore(state->self, boundTerm);
        kraftNodeCurrentIndexStore(state->self, boundIndex);
        return true;
    }
    if (maxRead != KVIDX_OK) {
        /* A FAILED read of the max restates nothing: the tail stands
         * exactly as it was, never the bound from a read never made. */
        pthread_mutex_unlock(&state->logReadLock);
        D("REFRESH_LOG_TAIL: max read FAILED (%s), tail unchanged",
          kvidxErrorString(maxRead));
        return false;
    }

    /* Get the term for that index; a row the max named that does not
     * read restates nothing either. */
    if (kvidxRead(KRAFT_ENTRIES(state), maxIndex, &maxTerm, &cmd, &data,
                  &len) != KVIDX_OK) {
        pthread_mutex_unlock(&state->logReadLock);
        D("REFRESH_LOG_TAIL: max=%" PRIu64 " but its row did not read, tail "
          "unchanged",
          maxIndex);
        return false;
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (maxIndex < boundIndex) {
        maxIndex = boundIndex;
        maxTerm = boundTerm;
    }

    D("REFRESH_LOG_TAIL: from [idx=%" PRIu64 ", term=%" PRIu64
      "] to [idx=%" PRIu64 ", term=%" PRIu64 "]",
      kraftNodeCurrentIndexRelaxed(state->self),
      kraftNodeCurrentTermRelaxed(state->self), maxIndex, maxTerm);

    kraftNodeCurrentTermStore(state->self, maxTerm);
    kraftNodeCurrentIndexStore(state->self, maxIndex);

    return true;
}

/* Term/vote persists REFUSED because no saveTermVote slot was wired.
 * Contract on the getter in kraft.h. */
static _Atomic uint64_t g_term_vote_persist_no_hook_total;
static _Atomic bool g_term_vote_persist_no_hook_announced;

uint64_t kraftTermVotePersistNoHookTotal(void) {
    return atomic_load_explicit(&g_term_vote_persist_no_hook_total,
                                memory_order_relaxed);
}

/* Raft Figure 2 persistent state (currentTerm, votedFor) — see the
 * kraft.h prototype docblocks for the full contract. */
bool kraftStatePersistTermVote(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    /* Every runtime term/vote mutation funnels through here immediately
     * after the in-memory stamp, so the current pair is — from this
     * point on — a THIS-LIFETIME decision, not the boot-restored
     * record.  Clear the provenance flag even when no store is wired:
     * provenance describes the in-memory value, not its durability. */
    KRAFT_VOTE(state).votedForFromBootRestore = false;
    /* PUBLISH THE TERM for the tripwire, here and nowhere
     * else on the runtime path: this funnel is reached from every
     * runtime term mutation immediately after its in-memory stamp, so
     * one store here covers adoption, the vote grant's adoption, the
     * candidate's adoption and the campaign bump alike.  Stamped
     * BEFORE the durability attempt on purpose — the value published
     * is the one the node is running under, which is what the tripwire
     * compares against peer terms; a durability refusal rolls the
     * in-memory term back through the caller's own path and the next
     * mutation re-publishes.  A plain owner store: the reader is the
     * same thread. */
    state->selfTermPublished = (uint64_t)kraftNodeTermRelaxed(state->self);
    if (!state->internals.persistState.saveTermVote) {
        /* NO DURABLE HOME WIRED — FAIL-STOP.
         *
         * A persist that cannot reach its durable home never reports
         * success unwritten, and having no home AT ALL is the limiting
         * case of not reaching one: there is no reading under which
         * "recorded" is true here.  Returning true would leave this
         * funnel with one arm outside the contract every other arm
         * keeps — and the whole value of the contract is that no caller
         * has to ask which arm it got.  So this refuses, and kraft's
         * own rollback sites do the rest: the RequestVote grant is
         * never sent, the candidacy is rolled back to follower with its
         * term decremented and the backoff armed, the adopted term is
         * not acted on.  A node that cannot record a vote does not cast
         * one.
         *
         * What that buys is election safety's cheapest failure mode:
         * grant T to X, die, restart with a zeroed record below T,
         * grant T again to Y — two leaders in one term committing
         * DIFFERENT entries at the same (term, index), a fork the
         * follower log-matching check (terms only) can never detect.
         *
         * REACHABILITY, read from the source rather than assumed.  The
         * five call sites — term adoption (rpc.c:534, rpc.c:3385), vote
         * grant (rpc.c:644), candidate-adopts-leader
         * (rpcCandidate.c:441), candidacy self-vote (rpcCandidate.c:877)
         * — each require an inbound consensus frame or a campaign.  An
         * embedder that runs a state as a raft therefore always wires
         * the slot; one that does not run it as a raft never arrives
         * here, because a state with neither a frame source nor an
         * election timer cannot reach any of the five.
         *
         * Counted and announced ONCE per process even so: the refusal
         * is correct but it is not self-explaining at the call site,
         * and a wiring mistake must read as a wiring mistake rather
         * than as a cluster that mysteriously will not elect. */
        atomic_fetch_add_explicit(&g_term_vote_persist_no_hook_total, 1,
                                  memory_order_relaxed);
        if (!atomic_exchange_explicit(&g_term_vote_persist_no_hook_announced,
                                      true, memory_order_relaxed)) {
            kraftLogLine(
                "[KRAFT-INTEGRITY] term/vote persist REFUSED: no durable "
                "home — internals.persistState.saveTermVote is unwired on "
                "group %" PRIu64 " node %" PRIu64
                " — this node grants no vote and starts no candidacy it "
                "cannot record (Raft Figure 2 persistent state).  Wire "
                "saveTermVote/loadTermVote before running this state as a "
                "raft\n",
                (uint64_t)(uintptr_t)state->userData,
                (uint64_t)state->self->nodeId);
        }
        return false;
    }
    return state->internals.persistState.saveTermVote(
        state, kraftNodeTermRelaxed(state->self), KRAFT_VOTED_FOR(state));
}

kvidxError kraftStateRestorePersistentTermVote(kraftState *state) {
    if (!state || !state->self) {
        return KVIDX_ERROR_INVALID_ARGUMENT;
    }
    if (!state->internals.persistState.loadTermVote) {
        /* No durable home wired — keep whatever the log-tail seed set. */
        return KVIDX_OK;
    }

    kraftTerm persistedTerm = 0;
    kraftRunId persistedVote = 0;
    if (!state->internals.persistState.loadTermVote(state, &persistedTerm,
                                                    &persistedVote)) {
        /* THE BOOT STOPS: a vote this node cannot read is a vote it cannot
         * keep, so nothing is restored and the caller refuses by name. */
        return KVIDX_ERROR_IO;
    }

    /* Log-tail floor: consensus.currentTerm holds the last log entry's
     * term (seeded by kraftStateRefreshLogTail /
     * kraftStateSetLogTail before this runs).  Appending an
     * entry at term T implies this node had adopted T, so the restored
     * currentTerm can never be below it — this also covers legacy
     * stores that predate the term/vote record. */
    const kraftTerm logTailTerm = kraftNodeCurrentTermRelaxed(state->self);
    const kraftTerm restored =
        persistedTerm > logTailTerm ? persistedTerm : logTailTerm;

    /* Telemetry: a PRESENT record round-tripped the restart (virgin
     * loads — both zero — do not count). */
    if (persistedTerm != 0 || persistedVote != 0) {
        atomic_fetch_add_explicit(&KRAFT_VOTE(state).termVoteBootLoads, 1,
                                  memory_order_relaxed);
    }

    /* A durable record AHEAD of the log's own evidence is legitimate —
     * a term adopts (or a vote is cast) without any entry ever landing
     * at it — but it is also exactly what log truncation/loss beneath
     * an intact meta store looks like.  Announce it loudly so a boot
     * after suspected log damage carries the discrepancy in stderr
     * next to the [KRAFT-INTEGRITY] gapless checks, instead of the
     * record silently winning the max() below. */
    if (persistedTerm > logTailTerm) {
        kraftLogLine("[KRAFT-INTEGRITY] boot term/vote record is NEWER than "
                     "the log's evidence: persisted=[term=%" PRIu64
                     " votedFor=%" PRIu64 "] logTailTerm=%" PRIu64
                     " — honoring the durable record (expected when a term "
                     "advanced without an entry landing; ALSO the signature "
                     "of a lost log suffix beneath an intact meta store — "
                     "cross-check the kraft-log gapless audit)\n",
                     (uint64_t)persistedTerm, (uint64_t)persistedVote,
                     (uint64_t)logTailTerm);
    }

    kraftNodeTermStore(state->self, restored);
    /* The boot seed is a term mutation like any other and does NOT run
     * through the persist funnel, so it publishes its own copy — or the
     * observer would spend this node's whole first term reading zero
     * and comparing a restored term against peers as if it were behind
     * them. */
    state->selfTermPublished = (uint64_t)restored;
    /* A recorded vote binds to the exact term it was cast in.  When the
     * restored term is ABOVE the persisted one (log floor won), no vote
     * has been cast at the restored term — 0 (open) is the only safe
     * value.  Restoring a stale vote into a newer term would wrongly
     * consume this node's single legal vote for that newer term. */
    KRAFT_VOTED_FOR(state) = (persistedTerm == restored) ? persistedVote : 0;
    /* Provenance: the in-memory vote (when one survived) is the boot
     * record's, not a this-lifetime cast — the flag that attributes a
     * later same-term refusal to the durable record (the double-vote
     * tripwire counter).  Any runtime re-stamp clears it via the
     * kraftStatePersistTermVote funnel. */
    KRAFT_VOTE(state).votedForFromBootRestore = (KRAFT_VOTED_FOR(state) != 0);

    D("RESTORE_TERM_VOTE: persisted=[term=%" PRIu64 " votedFor=%" PRIu64
      "] logTailTerm=%" PRIu64 " -> restored=[term=%" PRIu64
      " votedFor=%" PRIu64 "]",
      persistedTerm, persistedVote, logTailTerm,
      kraftNodeTermRelaxed(state->self), KRAFT_VOTED_FOR(state));

    return KVIDX_OK;
}

static const char *const kCommittedConflictClassNames[] = {
    [KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST] = "tail-lost",
    [KRAFT_COMMITTED_CONFLICT_CLASS_PROVABLE] = "provable",
    [KRAFT_COMMITTED_CONFLICT_CLASS_HELD] = "held",
};
_Static_assert(sizeof(kCommittedConflictClassNames) /
                       sizeof(kCommittedConflictClassNames[0]) ==
                   (size_t)KRAFT_COMMITTED_CONFLICT_CLASS__COUNT,
               "one name per committed-conflict class");

static const char *const kCommittedConflictRestoreNames[] = {
    [KRAFT_COMMITTED_CONFLICT_RESTORE_UNREADABLE] = "unreadable",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ABSENT] = "absent",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_RESTORED] = "restored",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SEAT] = "seat",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_INSTALLED] = "installed",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_OVERWRITTEN] = "overwritten",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_ABOVE_COMMIT] = "above-commit",
    [KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SUPERSEDED] = "superseded",
};
_Static_assert(sizeof(kCommittedConflictRestoreNames) /
                       sizeof(kCommittedConflictRestoreNames[0]) ==
                   (size_t)KRAFT_COMMITTED_CONFLICT_RESTORE__COUNT,
               "one name per committed-conflict restore verdict");

const char *kraftCommittedConflictClassName(kraftCommittedConflictClass klass) {
    return (uint32_t)klass < (uint32_t)KRAFT_COMMITTED_CONFLICT_CLASS__COUNT
               ? kCommittedConflictClassNames[klass]
               : "?";
}

const char *
kraftCommittedConflictRestoreName(kraftCommittedConflictRestore verdict) {
    return (uint32_t)verdict < (uint32_t)KRAFT_COMMITTED_CONFLICT_RESTORE__COUNT
               ? kCommittedConflictRestoreNames[verdict]
               : "?";
}

const char *kraftCommittedConflictLatchName(kraftCommittedConflictLatch latch) {
    switch (latch) {
    case KRAFT_COMMITTED_CONFLICT_NONE:
        return "none";
    case KRAFT_COMMITTED_CONFLICT_REBUILD:
        return "rebuild";
    case KRAFT_COMMITTED_CONFLICT_HOLD:
        return "hold";
    }
    return "?";
}

const char *kraftCommittedConflictActivationName(const uint8_t activation) {
    return activation == 0
               ? "unjudged"
               : kraftCommittedConflictRestoreName(
                     (kraftCommittedConflictRestore)(activation - 1u));
}

static const char *const kInstallDriveCauseNames[] = {
#define KRAFT_INSTALL_DRIVE_NAME_(name, str) [KRAFT_INSTALL_DRIVE_##name] = str,
    KRAFT_INSTALL_DRIVE_CAUSES(KRAFT_INSTALL_DRIVE_NAME_)
#undef KRAFT_INSTALL_DRIVE_NAME_
};
_Static_assert(sizeof(kInstallDriveCauseNames) /
                       sizeof(kInstallDriveCauseNames[0]) ==
                   (size_t)KRAFT_INSTALL_DRIVE__COUNT,
               "one name per install drive cause");

const char *kraftInstallDriveCauseName(const kraftInstallDriveCause cause) {
    return (uint32_t)cause < (uint32_t)KRAFT_INSTALL_DRIVE__COUNT
               ? kInstallDriveCauseNames[cause]
               : "?";
}

/* Contract and the five proofs at the declaration (kraft.h).  Every read
 * below is of a durable fact the activation already restored: the bound
 * and the chain (one hold of logReadLock), the seeded commit, and the
 * log's tail. */
static kraftCommittedConflictRestore
kraftStateCommittedConflictJudge_(kraftState *state) {
    if (!state || !state->self ||
        !state->internals.persistState.loadCommittedConflict) {
        return KRAFT_COMMITTED_CONFLICT_RESTORE_ABSENT;
    }
    kraftRpcUniqueIndex d = 0;
    kraftTerm s = 0;
    kraftTerm r = 0;
    kraftCommittedConflictClass klass =
        KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST;
    bool present = false;
    if (!state->internals.persistState.loadCommittedConflict(
            state, &d, &s, &r, &klass, &present)) {
        return KRAFT_COMMITTED_CONFLICT_RESTORE_UNREADABLE;
    }
    if (!present) {
        return KRAFT_COMMITTED_CONFLICT_RESTORE_ABSENT;
    }

    kraftCommittedConflictRestore verdict =
        KRAFT_COMMITTED_CONFLICT_RESTORE_RESTORED;
    pthread_mutex_lock(&state->logReadLock);
    const kraftSnapshotBoundShape shape = state->snapshot.boundShape;
    const kraftRpcUniqueIndex boundIndex = state->snapshot.lastIncludedIndex;
    const kraftTerm boundTerm = state->snapshot.lastIncludedTerm;
    kraftTerm heldTerm = 0;
    uint64_t heldDigest = 0;
    const kvidxError position =
        kraftLogReadPositionAtLocked(state, d, &heldTerm, &heldDigest);
    pthread_mutex_unlock(&state->logReadLock);
    const bool held = position == KVIDX_OK;
    kraftRpcUniqueIndex tail = 0;
    kraftTerm tailTerm = 0;
    const kvidxError tailRead =
        kraftStateReadLastLogEntry(state, &tail, &tailTerm);
    if (kvidxReadFailed(position) || tailRead != KVIDX_OK) {
        /* A judge that could not read the log decides nothing: neither
         * "overwritten" nor "superseded" may come from a read never made,
         * so the activation stops by the embedder's latched sentence. */
        kraftLogLine(
            "[KRAFT-INTEGRITY] COMMITTED-CONFLICT RECORD UNREAD "
            "group=%" PRIu64 " node=%" PRIu64 " d=%" PRIu64
            " — the log's position or tail read failed (%s); the "
            "activation refuses\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            (uint64_t)d,
            kvidxErrorString(kvidxReadFailed(position) ? position : tailRead));
        return KRAFT_COMMITTED_CONFLICT_RESTORE_UNREADABLE;
    }
    if (shape == KRAFT_BOUND_SHAPE_SEAT) {
        verdict = KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SEAT;
    } else if (shape == KRAFT_BOUND_SHAPE_CUT &&
               (boundIndex > d || (boundIndex == d && boundTerm != s))) {
        verdict = KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_INSTALLED;
    } else if (held && heldTerm != s) {
        verdict = KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_OVERWRITTEN;
    } else if (klass == KRAFT_COMMITTED_CONFLICT_CLASS_PROVABLE &&
               d > kraftStateCommitIndexRelaxed(state)) {
        /* PROVABLE ONLY: a HELD d may lie above the fork (kraft.h, (d)). */
        verdict = KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_ABOVE_COMMIT;
    } else if (tailTerm > r) {
        verdict = KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SUPERSEDED;
    }

    if (verdict != KRAFT_COMMITTED_CONFLICT_RESTORE_RESTORED) {
        /* THE END, through the one save door (divergence 0).  A refused
         * end is the embedder's to count and name; the fact this judge
         * read is durable, so the next activation ends the record again. */
        if (state->internals.persistState.saveCommittedConflict) {
            (void)state->internals.persistState.saveCommittedConflict(
                state, 0, 0, 0, KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST);
        }
        kraftLogLine("[KRAFT-INTEGRITY] COMMITTED-CONFLICT RECORD ENDED "
                     "group=%" PRIu64 " node=%" PRIu64 " d=%" PRIu64
                     " s=%" PRIu64 " R=%" PRIu64 " class=%s why=%s — the "
                     "divergence it named is gone; nothing restored\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)d, (uint64_t)s,
                     (uint64_t)r, kraftCommittedConflictClassName(klass),
                     kraftCommittedConflictRestoreName(verdict));
        return verdict;
    }

    /* THE SEED, before publication: REBUILD with its floor only where the
     * class is provable and a live install may repair this store
     * (kraftStateConflictRebuilds, the live disposition's predicate);
     * HOLD dominates everywhere else, as it does live.  The record is
     * seeded as offered, so a frame after the boot re-offers only a change
     * of it. */
    const bool rebuild = klass == KRAFT_COMMITTED_CONFLICT_CLASS_PROVABLE &&
                         kraftStateConflictRebuilds(state);
    const kraftCommittedConflictLatch latch =
        rebuild ? KRAFT_COMMITTED_CONFLICT_REBUILD
                : KRAFT_COMMITTED_CONFLICT_HOLD;
    state->committedConflictFloor = rebuild ? d : 0;
    state->committedConflictRecordDivergence = d;
    state->committedConflictRecordStoredTerm = s;
    state->committedConflictRecordClass = klass;
    atomic_store_explicit(&state->committedConflictLatch, (uint8_t)latch,
                          memory_order_release);
    kraftLogLine("[KRAFT-INTEGRITY] COMMITTED-CONFLICT RESTORED group=%" PRIu64
                 " node=%" PRIu64 " d=%" PRIu64 " s=%" PRIu64 " R=%" PRIu64
                 " class=%s latch=%s — this member's committed prefix stands "
                 "contradicted from its durable record; every read class "
                 "refuses it until the divergence ends\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId, (uint64_t)d, (uint64_t)s,
                 (uint64_t)r, kraftCommittedConflictClassName(klass),
                 rebuild ? "REBUILD" : "HOLD");
    return verdict;
}

/* THE JUDGE AND ITS ONE WORD: every verdict the judge returns is stored
 * as the state's activation byte (the verdict plus one, so 0 stays
 * "unjudged"), before the state is reachable in the product
 * (kraftState.committedConflictActivation). */
kraftCommittedConflictRestore
kraftStateRestorePersistentCommittedConflict(kraftState *state) {
    const kraftCommittedConflictRestore verdict =
        kraftStateCommittedConflictJudge_(state);
    if (state) {
        atomic_store_explicit(&state->committedConflictActivation,
                              (uint8_t)((uint8_t)verdict + 1u),
                              memory_order_release);
    }
    return verdict;
}

/* ── THE BOOT (contract at kraftStateBoot, rpc.h) ─────────────────────── */

static const char *const kBootStepNames[KRAFT_BOOT__COUNT] = {
    [KRAFT_BOOT_NONE] = "none",
    [KRAFT_BOOT_FRESH] = "fresh",
    [KRAFT_BOOT_BOUND] = "bound",
    [KRAFT_BOOT_FOUNDING] = "founding",
    [KRAFT_BOOT_CHAIN] = "chain",
    [KRAFT_BOOT_TAIL] = "tail",
    [KRAFT_BOOT_TERM_VOTE] = "term_vote",
    [KRAFT_BOOT_APPLIED] = "applied",
    [KRAFT_BOOT_COMMIT] = "commit",
    [KRAFT_BOOT_CONFLICT] = "conflict",
    [KRAFT_BOOT_CONFIGURATION] = "configuration",
    [KRAFT_BOOT_RESUME] = "resume",
};

const char *kraftBootStepName(const kraftBootStep step) {
    return (uint32_t)step < (uint32_t)KRAFT_BOOT__COUNT ? kBootStepNames[step]
                                                        : "?";
}

/* FRESH: every field a step re-derives still holds the constructor's
 * value, read from the fields kraft keeps.  A raised derivation latch
 * (the chain's `lost`, the configuration's refold) is a derivation lost
 * on this state before the call; no boot step releases the
 * configuration's, so it is refused here rather than carried. */
static bool kraftStateBootFresh_(const kraftState *state) {
    return state->snapshot.boundShape == KRAFT_BOUND_SHAPE_NONE &&
           state->snapshot.lastIncludedIndex == 0 && !state->logChain.vouched &&
           !state->logChain.unfolded && !kraftStateLogDerivationLost(state) &&
           kraftNodeCurrentTermRelaxed(state->self) == 0 &&
           KRAFT_VOTED_FOR(state) == 0 &&
           kraftStateLastAppliedRelaxed(state) == 0 &&
           kraftStateCommitIndexRelaxed(state) == 0 &&
           kraftStateCommittedConflictLatchAcquire(state) ==
               KRAFT_COMMITTED_CONFLICT_NONE &&
           kraftStateCommittedConflictActivationAcquire(state) == 0;
}

/* The first refusal: its step and its read class, nothing after it. */
static kraftBootStep kraftStateBootRefuse_(kraftBootReport *out,
                                           const kraftBootStep step,
                                           const kvidxError code) {
    out->refused = step;
    out->code = code;
    return step;
}

kraftBootStep kraftStateBoot(kraftState *state, const kraftBootSources *sources,
                             kraftBootReport *out) {
    static const kraftBootSources none = {0};
    const kraftBootSources *const src = sources ? sources : &none;
    *out =
        (kraftBootReport){.refused = KRAFT_BOOT_NONE,
                          .code = KVIDX_OK,
                          .bound = KRAFT_BOUND_RESTORE_ABSENT,
                          .founding = KRAFT_GENESIS_ALREADY_PRESENT,
                          .appliedSource = KVIDX_OK,
                          .committedSource = KVIDX_OK,
                          .conflict = KRAFT_COMMITTED_CONFLICT_RESTORE_ABSENT};
    if (!state || !state->self || !kraftStateBootFresh_(state)) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_FRESH, KVIDX_OK);
    }

    out->bound =
        kraftStateRestoreSnapshotBound(state, src->storeFloor, &out->seen);
    if (out->bound == KRAFT_BOUND_RESTORE_NOT_SEATED ||
        out->bound == KRAFT_BOUND_RESTORE_UNREADABLE) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_BOUND, KVIDX_OK);
    }

    /* FOUNDING into an empty log only: a seated bound or any entry is
     * already founded (kraftStateBootstrapGenesis's own test, read here
     * first so the source is asked only when its entry can be written).
     * A max read that failed is no empty log. */
    if (src->founding && state->snapshot.boundShape == KRAFT_BOUND_SHAPE_NONE) {
        uint64_t bodyMax = 0;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError body = kvidxReadMaxKey(KRAFT_ENTRIES(state), &bodyMax);
        pthread_mutex_unlock(&state->logReadLock);
        if (kvidxReadFailed(body)) {
            return kraftStateBootRefuse_(out, KRAFT_BOOT_FOUNDING, body);
        }
        if (body == KVIDX_ERROR_NOT_FOUND) {
            const uint8_t *payload = NULL;
            size_t len = 0;
            out->foundingAsked = true;
            const kvidxError asked =
                src->founding(state, src->ctx, &payload, &len);
            if (asked != KVIDX_OK) {
                return kraftStateBootRefuse_(out, KRAFT_BOOT_FOUNDING, asked);
            }
            if (payload) {
                out->founding = kraftStateBootstrapGenesis(state, payload, len);
                if (out->founding == KRAFT_GENESIS_FAILED) {
                    return kraftStateBootRefuse_(out, KRAFT_BOOT_FOUNDING,
                                                 KVIDX_OK);
                }
            }
        }
    }

    if (!kraftStateLogChainRestore(state)) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_CHAIN, KVIDX_OK);
    }

    /* RESUME: on a log whose acknowledgements are not durable, a fully
     * stated attested position above its extent, or one its body names at
     * another term, seats the log there before the tail, the term and the
     * seeds are read from it; on a durable log either refuses by name.  An
     * index alone changes nothing (BOUND judged it). */
    out->resume = kraftStateResumeAtAttested(
        state, src->storeFloor, src->storeTerm, src->storeDigest,
        src->logDurability, &out->resumedFrom);
    if (kraftBootResumeRefused(out->resume)) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_RESUME, KVIDX_OK);
    }
    if (!kraftStateRefreshLogTail(state)) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_TAIL, KVIDX_OK);
    }
    const kvidxError termVote = kraftStateRestorePersistentTermVote(state);
    if (termVote != KVIDX_OK) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_TERM_VOTE, termVote);
    }

    if (src->applied) {
        out->appliedSource = src->applied(state, src->ctx, &out->applied);
        if (out->appliedSource != KVIDX_OK) {
            return kraftStateBootRefuse_(out, KRAFT_BOOT_APPLIED,
                                         out->appliedSource);
        }
        const kvidxError seeded =
            out->applied ? kraftStateApplySeedFromDurable(state, out->applied)
                         : KVIDX_OK;
        if (seeded != KVIDX_OK) {
            return kraftStateBootRefuse_(out, KRAFT_BOOT_APPLIED, seeded);
        }
    }
    if (src->committed) {
        out->committedSource = src->committed(state, src->ctx, &out->committed);
        if (out->committedSource != KVIDX_OK) {
            return kraftStateBootRefuse_(out, KRAFT_BOOT_COMMIT,
                                         out->committedSource);
        }
        const kvidxError seeded =
            out->committed
                ? kraftStateCommitSeedFromDurable(state, out->committed)
                : KVIDX_OK;
        if (seeded != KVIDX_OK) {
            return kraftStateBootRefuse_(out, KRAFT_BOOT_COMMIT, seeded);
        }
    }

    out->conflict = kraftStateRestorePersistentCommittedConflict(state);
    if (out->conflict == KRAFT_COMMITTED_CONFLICT_RESTORE_UNREADABLE) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_CONFLICT, KVIDX_OK);
    }
    const kvidxError folded = kraftReconstructMembershipReadFromLog(state);
    if (folded != KVIDX_OK) {
        return kraftStateBootRefuse_(out, KRAFT_BOOT_CONFIGURATION, folded);
    }
    /* THE HELD POSITIONS THIS LOG ALREADY REACHES END HERE
     * (kraftStateHoldsEndWhereReached): a floor its bound's record carried
     * over a log that holds its index ended before the stop, and the next
     * record would not have carried it. */
    kraftStateHoldsEndWhereReached(state);
    /* The stop is a state, not a refusal: read on the boot's thread, the
     * state still unreachable, after the fold's last section exit. */
    if (kraftLearnerRuleStopped_(state)) {
        out->stoppedStart = state->jointConsensusStartIndex;
    }
    return KRAFT_BOOT_NONE;
}

void kraftStateDestruct(kraftState *state) {
    if (!state) {
        return;
    }
    /* A state that never went through a constructor owns NOTHING: its
     * mutexes are a zero fill (destroying one is undefined), and every
     * vec and pointer below is still the calloc zero.  Refusing here is also
     * what makes the destructor IDEMPOTENT — it clears the stamp as
     * its last act — so an embedder whose teardown ladder reaches it
     * twice pays nothing the second time. */
    if (state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return;
    }

    /* Every ship this state still holds ends here, while its members
     * can still be walked. */
    kraftLeaderShipsEndAll(state);

    /* Release EVERY surviving arena row UNCONDITIONALLY — the ones the
     * HOLD terminal is holding included — and take the arena's lock down
     * with them: teardown means no reader can be in flight, so neither
     * conjunct of the release predicate applies.  Each row's cargo was
     * already detached from its owner — a node from the membership vecs
     * by kraftNodeDetach (a departed member found in none by
     * kraftStateRetireDepartedNode), a view by the publication that
     * displaced it — so this cannot double-free with the run records'
     * free below or with the CURRENT view's release.
     *
     * Unlocked inside the substrate, deliberately — the one pass that
     * runs after every retiring and draining thread has been joined, and
     * the mutex it would take is the one it destroys. */
    ownedArenaDestruct(&state->arena);

    /* Drop the pending-config-transition undo journal.  Teardown never
     * runs the deferred END effects (there is no cluster left to tell)
     * and the records own only their copied pointer lists — the nodes
     * themselves belong to the membership vecs freed below. */
    kraftRpcConfigUndoFree(state);

    /* A forced electorate still armed at teardown: its two buffers. */
    zfree(KRAFT_VOTE(state).forcedIntent.payload);
    zfree(KRAFT_VOTE(state).forcedIntent.voterIds);
    memset(&KRAFT_VOTE(state).forcedIntent, 0,
           sizeof(KRAFT_VOTE(state).forcedIntent));

    /* The snapshot bound's record of its configuration (either shape). */
    zfree(state->snapshot.boundConfig);
    state->snapshot.boundConfig = NULL;
    state->snapshot.boundConfigLen = 0;

    /* The install manager, and the sink of an assembly standing in it,
     * when an embedder initialised the manager (a state that never did
     * holds a zeroed one, which frees nothing).  An install being applied off
     * this thread holds the state itself, so a state reaching here has none in
     * flight. */
    kraftSnapshotManagerFree(&state->snapshots);

    /* The log's chain vector and its stage. */
    zfree(state->logChain.at);
    zfree(state->logChain.stagedAt);
    state->logChain.at = NULL;
    state->logChain.stagedAt = NULL;
    state->logChain.count = 0;
    state->logChain.cap = 0;
    state->logChain.stagedCount = 0;
    state->logChain.stagedCap = 0;

    /* THE NODE RECORDS OF BOTH RUNS AND SELF, EACH FREED EXACTLY ONCE.
     * One record may sit in both runs (a joint round's fold seats OLD's
     * object into NEW by pointer, configSeatObjectFor_), and self sits in
     * a run beside its own field (the self seed; a fold naming self).  So
     * each record popped is first taken out of BOTH runs, every slot,
     * before it is freed: no later pop returns it and no later compare
     * reads a freed address.  Self is skipped in the walk and freed once
     * below, through the same release, so the live count moves for it.
     * The known-peers table and the arena hold no record of a run or
     * self (kraftStateKnownPeerAdopt's guard; both retire paths take a
     * record out of every run before they park it), so their frees never
     * meet one of these.  A record's free reads its own fields and its
     * owned client only: no log, no timer, no other part of this state.
     * No tally vecs to free — the tally is per-node slots the node's own
     * release frees with it (kraftInitNodesInternal's note). */
    atomic_store_explicit(&state->leader, NULL, memory_order_relaxed);
    vecPtr *const runs[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (size_t r = 0; r < 2; r++) {
        void *raw = NULL;
        while (runs[r] && vecPtrPop(runs[r], &raw) == VEC_OK) {
            (void)vecPtrRemoveValue(runs[0], raw);
            (void)vecPtrRemoveValue(runs[1], raw);
            if (raw && raw != state->self) {
                kraftNodeFreeMemory((kraftNode *)raw);
            }
        }
    }
    if (state->self) {
        kraftNodeFreeMemory(state->self);
        state->self = NULL;
    }
    vecPtrFree(runs[0]);
    vecPtrFree(runs[1]);
    NODES_OLD_NODES(state) = NULL;
    NODES_NEW_NODES(state) = NULL;

    /* Free ReadIndex state */
    kraftReadIndexFree(state);

    /* kraftStateInitRaft accepts ownership of the caller's heap-allocated
     * `kraftIp**` array (one element per peer + self).  The contract is
     * ownership transfer on success — embedders MUST NULL their local
     * pointer after a successful init.  Walk the array now and free each
     * slot + the outer pointer.  Standalone-mode init leaves both the
     * count and pointer at zero, so the loop is a clean no-op there.
     *
     * THE ARRAY AND ITS SLOTS ARE kraft's OWN COPIES, minted with
     * zcalloc by kraftStateInitRaft, so the release is zfree.  The
     * caller's original is the caller's to free. */
    if (state->initialIps) {
        for (size_t i = 0; i < state->initialIpsCount; i++) {
            zfree(state->initialIps[i]);
        }
        zfree(state->initialIps);
        state->initialIps = NULL;
        state->initialIpsCount = 0;
    }

    /* The known-peers table owns its nodes: no membership vec names
     * them, so they are released here, with the state. */
    if (state->knownPeers) {
        const uint32_t n = vecPtrCount(state->knownPeers);
        for (uint32_t i = 0; i < n; i++) {
            void *raw = NULL;
            if (vecPtrGet(state->knownPeers, i, &raw) == VEC_OK && raw) {
                kraftNodeFreeMemory((kraftNode *)raw);
            }
        }
        vecPtrFree(state->knownPeers);
        state->knownPeers = NULL;
    }

    /* THE PUBLISHED VIEW comes down with the state, unlocked for the
     * same reason the arena release above is: teardown runs after
     * every thread that could hold this state's reader gate has been
     * joined, and the mutex that would protect the exchange is
     * destroyed two lines below.  Superseded views were already retired
     * and released by the arena above; this is the CURRENT one, which no
     * drain ever sees because it is still published, so the cell's
     * destructor releases it DIRECTLY rather than through an arena that
     * is already down. */
    ownedCellDestruct(&state->membershipCell);
    ownedSeqDestruct(&state->snapshotBoundRecord);
    /* The owner's last peer take goes with the cell it fed. */
    zfree(state->groupLastPeerIds);
    zfree(state->groupLastPeers);
    zfree(state->groupLastHeardMs);
    state->groupLastPeerIds = NULL;
    state->groupLastPeers = NULL;
    state->groupLastHeardMs = NULL;
    state->groupLastPeerCount = 0;
    state->groupLastPeerCap = 0;

    pthread_mutex_destroy(&state->logReadLock);
    /* The stamp goes down WITH the lock it describes: a destroyed
     * mutex is no more acquirable than a zero-filled one, so a state
     * re-offered to an init after this point must be refused. */
    state->constructed = 0;
}

void kraftStateFree(kraftState *state) {
    if (!state) {
        return;
    }
    /* THE DESTRUCTOR PLUS THE STORAGE.  Every embedder that allocated
     * the state calls this; one that owns the storage — a by-value
     * singleton embedded in its own struct — calls kraftStateDestruct
     * and nothing else. */
    kraftStateDestruct(state);
    zfree(state);
}
