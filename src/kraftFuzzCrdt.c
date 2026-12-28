/* Kraft CRDT Property-Based Fuzzer Implementation
 *
 * Verifies CRDT mathematical properties through random testing.
 */

#include "kraftFuzzCrdt.h"
#include "crdt.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* =========================================================================
 * Internal Utilities
 * ========================================================================= */

typedef struct fuzzCrdtState {
    kraftFuzzCrdtConfig config;
    kraftFuzzCrdtStats stats;
    kraftCrdtManager *mgr;
    uint64_t rngState;
} fuzzCrdtState;

static uint64_t crdtRand(fuzzCrdtState *state) {
    state->rngState ^= state->rngState >> 12;
    state->rngState ^= state->rngState << 25;
    state->rngState ^= state->rngState >> 27;
    return state->rngState * 0x2545F4914F6CDD1DULL;
}

static uint32_t crdtRandRange(fuzzCrdtState *state, uint32_t min,
                              uint32_t max) {
    if (min >= max) {
        return min;
    }
    return min + (crdtRand(state) % (max - min + 1));
}

static void *zmalloc(size_t size) {
    return calloc(1, size);
}

static void zfree(void *ptr) {
    free(ptr);
}

/* =========================================================================
 * LWW Register Testing
 * ========================================================================= */

/* Simple LWW value for testing */
typedef struct testLwwValue {
    uint64_t timestamp;
    uint32_t nodeId;
    char data[64];
} testLwwValue;

static testLwwValue *createLwwValue(fuzzCrdtState *state, uint64_t ts,
                                    uint32_t node) {
    /* The value is a pure function of (ts, node); no run state is read. */
    (void)state;
    testLwwValue *v = zmalloc(sizeof(testLwwValue));
    v->timestamp = ts;
    v->nodeId = node;
    snprintf(v->data, sizeof(v->data), "value-%" PRIu64 "-%" PRIu32, ts, node);
    return v;
}

static testLwwValue *mergeLww(const testLwwValue *a, const testLwwValue *b) {
    testLwwValue *result = zmalloc(sizeof(testLwwValue));
    /* LWW: highest timestamp wins, break ties by nodeId */
    if (a->timestamp > b->timestamp ||
        (a->timestamp == b->timestamp && a->nodeId > b->nodeId)) {
        *result = *a;
    } else {
        *result = *b;
    }
    return result;
}

static bool lwwEquals(const testLwwValue *a, const testLwwValue *b) {
    return a->timestamp == b->timestamp && a->nodeId == b->nodeId &&
           strcmp(a->data, b->data) == 0;
}

static bool testLwwCommutativity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.lwwRegister;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        uint64_t ts1 = crdtRandRange(state, 1, 1000000);
        uint64_t ts2 = crdtRandRange(state, 1, 1000000);
        uint32_t node1 = crdtRandRange(state, 0, 9);
        uint32_t node2 = crdtRandRange(state, 0, 9);

        testLwwValue *a = createLwwValue(state, ts1, node1);
        testLwwValue *b = createLwwValue(state, ts2, node2);

        testLwwValue *ab = mergeLww(a, b);
        testLwwValue *ba = mergeLww(b, a);

        stats->commutativityChecks++;

        if (!lwwEquals(ab, ba)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "LWW commutativity: merge(a,b) != merge(b,a) for "
                     "ts=%" PRIu64 ",%" PRIu64,
                     ts1, ts2);
            free(a);
            free(b);
            free(ab);
            free(ba);
            return false;
        }

        stats->commutativityPassed++;
        free(a);
        free(b);
        free(ab);
        free(ba);
    }
    return true;
}

static bool testLwwAssociativity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.lwwRegister;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testLwwValue *a =
            createLwwValue(state, crdtRandRange(state, 1, 1000000),
                           crdtRandRange(state, 0, 9));
        testLwwValue *b =
            createLwwValue(state, crdtRandRange(state, 1, 1000000),
                           crdtRandRange(state, 0, 9));
        testLwwValue *c =
            createLwwValue(state, crdtRandRange(state, 1, 1000000),
                           crdtRandRange(state, 0, 9));

        testLwwValue *ab = mergeLww(a, b);
        testLwwValue *ab_c = mergeLww(ab, c);

        testLwwValue *bc = mergeLww(b, c);
        testLwwValue *a_bc = mergeLww(a, bc);

        stats->associativityChecks++;

        if (!lwwEquals(ab_c, a_bc)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "LWW associativity: merge(merge(a,b),c) != "
                     "merge(a,merge(b,c))");
            free(a);
            free(b);
            free(c);
            free(ab);
            free(ab_c);
            free(bc);
            free(a_bc);
            return false;
        }

        stats->associativityPassed++;
        free(a);
        free(b);
        free(c);
        free(ab);
        free(ab_c);
        free(bc);
        free(a_bc);
    }
    return true;
}

static bool testLwwIdempotence(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.lwwRegister;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testLwwValue *a =
            createLwwValue(state, crdtRandRange(state, 1, 1000000),
                           crdtRandRange(state, 0, 9));
        testLwwValue *aa = mergeLww(a, a);

        stats->idempotenceChecks++;

        if (!lwwEquals(a, aa)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "LWW idempotence: merge(a,a) != a");
            free(a);
            free(aa);
            return false;
        }

        stats->idempotencePassed++;
        free(a);
        free(aa);
    }
    return true;
}

/* =========================================================================
 * G-Counter and PN-Counter Testing: the library's own counters
 * =========================================================================
 * Both kinds are crdt.c's values, built, mutated and merged through its
 * API. Every property is decided by this file's per-node reader (each
 * node's increments and decrements, an absent node reading zero), never by
 * the library's equality alone; every verdict also asserts that the
 * registered `equals` agrees with the reader, so a broken equality cannot
 * hide a broken merge. One property set runs for both kinds: a G-Counter
 * mutates by increments, a PN-Counter by signed increments and by
 * decrements. In the convergence run each replica raises only its own
 * node's counts, the join's precondition, and the merged state must read
 * every replica's ledger exactly. */

enum {
    COUNTER_AMOUNT_MAX = 100,         /* each mutation's magnitude: 1..max */
    COUNTER_MUTATIONS_PER_VALUE = 5,  /* mutations building one operand */
    COUNTER_MONOTONICITY_STEPS = 20,  /* mutations per monotonicity walk */
    COUNTER_CONVERGENCE_STEPS = 50,   /* mutations and exchanges per run */
    COUNTER_CONVERGENCE_DIVISOR = 10, /* convergence runs per property op */
};

/* The three ways a PN-Counter is mutated: a positive increment, a negative
 * increment (which raises decrements), and a decrement. */
typedef enum counterPnMutation {
    COUNTER_PN_INCREMENT = 0,
    COUNTER_PN_NEGATIVE_INCREMENT,
    COUNTER_PN_DECREMENT,
    COUNTER_PN_MUTATION_COUNT
} counterPnMutation;

typedef struct counterKind {
    kraftFuzzCrdtTypeStats *stats;
    const kraftCrdtTypeOps *ops; /* the registered type, whose equals must
                                  * agree with the per-node reader */
    const char *label;           /* in failure messages */
    const char *typeName;        /* in the per-type results */
    kraftCrdtCounterValue *(*create)(void);
    kraftCrdtCounterValue *(*merge)(const kraftCrdtCounterValue *a,
                                    const kraftCrdtCounterValue *b);
    bool signedAmounts;
} counterKind;

/* The per-node reader: node `nodeId`'s two counts in `v`, zero when the
 * node is absent. */
static void counterReadNode(const kraftCrdtCounterValue *v, uint32_t nodeId,
                            uint64_t *increments, uint64_t *decrements) {
    *increments = 0;
    *decrements = 0;
    for (uint32_t i = 0; i < v->entryCount; i++) {
        if (v->entries[i].nodeId == nodeId) {
            *increments = v->entries[i].increments;
            *decrements = v->entries[i].decrements;
            return;
        }
    }
}

/* Every node `named` holds reads the same in `other`. */
static bool counterNodesAgree(const kraftCrdtCounterValue *named,
                              const kraftCrdtCounterValue *other) {
    for (uint32_t i = 0; i < named->entryCount; i++) {
        const uint32_t nodeId = named->entries[i].nodeId;
        uint64_t ni, nd, oi, od;
        counterReadNode(named, nodeId, &ni, &nd);
        counterReadNode(other, nodeId, &oi, &od);
        if (ni != oi || nd != od) {
            return false;
        }
    }
    return true;
}

static bool counterStatesEqual(const kraftCrdtCounterValue *x,
                               const kraftCrdtCounterValue *y) {
    return counterNodesAgree(x, y) && counterNodesAgree(y, x);
}

/* The registered equals answers what the per-node reader answers. */
static bool counterEqualsAgrees(fuzzCrdtState *state, const counterKind *kind,
                                const char *what,
                                const kraftCrdtCounterValue *x,
                                const kraftCrdtCounterValue *y) {
    const bool read = counterStatesEqual(x, y);
    if (kind->ops->equals(x, y) != read) {
        snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                 "%s %s: the registered equals answers %s where the "
                 "per-node reading answers %s",
                 kind->label, what, read ? "unequal" : "equal",
                 read ? "equal" : "unequal");
        return false;
    }
    return true;
}

/* A property's verdict that `x` and `y` are one state: the per-node
 * reading decides, and the registered equals must agree. */
static bool counterJudgeEqual(fuzzCrdtState *state, const counterKind *kind,
                              const char *what, const kraftCrdtCounterValue *x,
                              const kraftCrdtCounterValue *y) {
    if (!x || !y) {
        snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                 "%s %s: a merge returned no value", kind->label, what);
        return false;
    }
    if (!counterStatesEqual(x, y)) {
        snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                 "%s %s: the states differ per node (values %" PRId64
                 " vs %" PRId64 ")",
                 kind->label, what, kraftCrdtPnCounterTotal(x),
                 kraftCrdtPnCounterTotal(y));
        return false;
    }
    return counterEqualsAgrees(state, kind, what, x, y);
}

/* One mutation of node `nodeId` in `v`; what it added to each count is
 * returned through `incAdded` and `decAdded`. */
static void counterMutate(fuzzCrdtState *state, const counterKind *kind,
                          kraftCrdtCounterValue *v, uint32_t nodeId,
                          uint64_t *incAdded, uint64_t *decAdded) {
    const int64_t amount = (int64_t)crdtRandRange(state, 1, COUNTER_AMOUNT_MAX);
    *incAdded = 0;
    *decAdded = 0;
    if (!kind->signedAmounts) {
        kraftCrdtGCounterIncrement(v, nodeId, amount);
        *incAdded = (uint64_t)amount;
        return;
    }
    switch ((counterPnMutation)(crdtRand(state) % COUNTER_PN_MUTATION_COUNT)) {
    case COUNTER_PN_INCREMENT:
        kraftCrdtPnCounterIncrement(v, nodeId, amount);
        *incAdded = (uint64_t)amount;
        break;
    case COUNTER_PN_NEGATIVE_INCREMENT:
        kraftCrdtPnCounterIncrement(v, nodeId, -amount);
        *decAdded = (uint64_t)amount;
        break;
    default:
        kraftCrdtPnCounterDecrement(v, nodeId, amount);
        *decAdded = (uint64_t)amount;
        break;
    }
}

/* A fresh operand: COUNTER_MUTATIONS_PER_VALUE mutations of random nodes. */
static kraftCrdtCounterValue *counterOperand(fuzzCrdtState *state,
                                             const counterKind *kind) {
    kraftCrdtCounterValue *v = kind->create();
    if (!v) {
        return NULL;
    }
    for (uint32_t j = 0; j < COUNTER_MUTATIONS_PER_VALUE; j++) {
        uint64_t inc, dec;
        counterMutate(state, kind, v,
                      crdtRandRange(state, 0, state->config.replicaCount - 1),
                      &inc, &dec);
    }
    return v;
}

static bool counterCommutativity(fuzzCrdtState *state,
                                 const counterKind *kind) {
    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        kraftCrdtCounterValue *a = counterOperand(state, kind);
        kraftCrdtCounterValue *b = counterOperand(state, kind);
        kraftCrdtCounterValue *ab = kind->merge(a, b);
        kraftCrdtCounterValue *ba = kind->merge(b, a);

        kind->stats->commutativityChecks++;
        const bool ok =
            a && b &&
            counterJudgeEqual(
                state, kind, "commutativity: merge(a,b) != merge(b,a)", ab, ba);
        kraftCrdtCounterFree(a);
        kraftCrdtCounterFree(b);
        kraftCrdtCounterFree(ab);
        kraftCrdtCounterFree(ba);
        if (!ok) {
            return false;
        }
        kind->stats->commutativityPassed++;
    }
    return true;
}

static bool counterAssociativity(fuzzCrdtState *state,
                                 const counterKind *kind) {
    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        kraftCrdtCounterValue *a = counterOperand(state, kind);
        kraftCrdtCounterValue *b = counterOperand(state, kind);
        kraftCrdtCounterValue *c = counterOperand(state, kind);
        kraftCrdtCounterValue *ab = kind->merge(a, b);
        kraftCrdtCounterValue *abC = kind->merge(ab, c);
        kraftCrdtCounterValue *bc = kind->merge(b, c);
        kraftCrdtCounterValue *aBc = kind->merge(a, bc);

        kind->stats->associativityChecks++;
        const bool ok = a && b && c && ab && bc &&
                        counterJudgeEqual(state, kind,
                                          "associativity: merge(merge(a,b),c) "
                                          "!= merge(a,merge(b,c))",
                                          abC, aBc);
        kraftCrdtCounterFree(a);
        kraftCrdtCounterFree(b);
        kraftCrdtCounterFree(c);
        kraftCrdtCounterFree(ab);
        kraftCrdtCounterFree(abC);
        kraftCrdtCounterFree(bc);
        kraftCrdtCounterFree(aBc);
        if (!ok) {
            return false;
        }
        kind->stats->associativityPassed++;
    }
    return true;
}

static bool counterIdempotence(fuzzCrdtState *state, const counterKind *kind) {
    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        kraftCrdtCounterValue *a = counterOperand(state, kind);
        kraftCrdtCounterValue *aa = kind->merge(a, a);
        kraftCrdtCounterValue *copy = kind->merge(NULL, a);

        kind->stats->idempotenceChecks++;
        const bool ok =
            a &&
            counterJudgeEqual(state, kind, "idempotence: merge(a,a) != a", aa,
                              a) &&
            counterJudgeEqual(state, kind, "idempotence: merge(NULL,a) != a",
                              copy, a);
        kraftCrdtCounterFree(a);
        kraftCrdtCounterFree(aa);
        kraftCrdtCounterFree(copy);
        if (!ok) {
            return false;
        }
        kind->stats->idempotencePassed++;
    }
    return true;
}

/* A mutation of `nodeId` moved that node's counts by exactly what it added
 * and no other node's. */
static bool counterOnlyNodeMoved(const kraftCrdtCounterValue *prev,
                                 const kraftCrdtCounterValue *cur,
                                 uint32_t nodeId, uint64_t incAdded,
                                 uint64_t decAdded) {
    uint64_t pi, pd, ci, cd;
    counterReadNode(prev, nodeId, &pi, &pd);
    counterReadNode(cur, nodeId, &ci, &cd);
    if (ci != pi + incAdded || cd != pd + decAdded) {
        return false;
    }
    const kraftCrdtCounterValue *sides[] = {prev, cur};
    for (size_t s = 0; s < sizeof(sides) / sizeof(sides[0]); s++) {
        for (uint32_t i = 0; i < sides[s]->entryCount; i++) {
            const uint32_t other = sides[s]->entries[i].nodeId;
            if (other == nodeId) {
                continue;
            }
            counterReadNode(prev, other, &pi, &pd);
            counterReadNode(cur, other, &ci, &cd);
            if (pi != ci || pd != cd) {
                return false;
            }
        }
    }
    return true;
}

/* Monotonicity in the lattice: a mutation only raises the mutated node's
 * counts, an earlier state merges into a later one as nothing, and the
 * registered equals tells the two states apart as the reader does. */
static bool counterMonotonicity(fuzzCrdtState *state, const counterKind *kind) {
    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        kraftCrdtCounterValue *cur = kind->create();
        if (!cur) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "%s monotonicity: no value", kind->label);
            return false;
        }
        for (uint32_t step = 0; step < COUNTER_MONOTONICITY_STEPS; step++) {
            kraftCrdtCounterValue *prev = kind->merge(cur, NULL);
            const uint32_t nodeId =
                crdtRandRange(state, 0, state->config.replicaCount - 1);
            uint64_t inc, dec;
            counterMutate(state, kind, cur, nodeId, &inc, &dec);
            kraftCrdtCounterValue *joined = kind->merge(prev, cur);

            kind->stats->monotonicityChecks++;
            bool ok = prev != NULL;
            if (ok && !counterOnlyNodeMoved(prev, cur, nodeId, inc, dec)) {
                snprintf(state->stats.lastFailure,
                         sizeof(state->stats.lastFailure),
                         "%s monotonicity: a mutation of node %" PRIu32
                         " did not raise exactly its own counts",
                         kind->label, nodeId);
                ok = false;
            }
            ok = ok &&
                 counterJudgeEqual(state, kind,
                                   "monotonicity: merge(earlier,later) != "
                                   "later",
                                   joined, cur) &&
                 counterEqualsAgrees(state, kind,
                                     "monotonicity: earlier against later",
                                     prev, cur);
            kraftCrdtCounterFree(prev);
            kraftCrdtCounterFree(joined);
            if (!ok) {
                kraftCrdtCounterFree(cur);
                return false;
            }
            kind->stats->monotonicityPassed++;
        }
        kraftCrdtCounterFree(cur);
    }
    return true;
}

/* Convergence under gossip: each replica raises only its own node and
 * merges whole replicas into itself in random order (so states are merged
 * again and again); after a final exchange every replica equals the merged
 * state, and the merged state reads each node's ledger exactly: every
 * increment and decrement counted once. */
static bool counterConvergence(fuzzCrdtState *state, const counterKind *kind) {
    const uint32_t n = state->config.replicaCount;
    const uint32_t runs =
        state->config.opsPerProperty / COUNTER_CONVERGENCE_DIVISOR;
    kraftCrdtCounterValue **replicas = zmalloc(n * sizeof(*replicas));
    uint64_t *ledgerInc = zmalloc(n * sizeof(*ledgerInc));
    uint64_t *ledgerDec = zmalloc(n * sizeof(*ledgerDec));
    bool ok = replicas && ledgerInc && ledgerDec;
    if (!ok) {
        snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                 "%s convergence: no memory for %" PRIu32 " replicas",
                 kind->label, n);
    }

    for (uint32_t run = 0; ok && run < runs; run++) {
        memset(ledgerInc, 0, n * sizeof(*ledgerInc));
        memset(ledgerDec, 0, n * sizeof(*ledgerDec));
        for (uint32_t r = 0; r < n; r++) {
            replicas[r] = kind->create();
            ok = ok && replicas[r];
        }

        for (uint32_t step = 0; ok && step < COUNTER_CONVERGENCE_STEPS;
             step++) {
            const uint32_t x = crdtRandRange(state, 0, n - 1);
            if (crdtRand(state) % 2 == 0) {
                uint64_t inc, dec;
                counterMutate(state, kind, replicas[x], x, &inc, &dec);
                ledgerInc[x] += inc;
                ledgerDec[x] += dec;
            } else {
                const uint32_t y = crdtRandRange(state, 0, n - 1);
                kraftCrdtCounterValue *next =
                    kind->merge(replicas[x], replicas[y]);
                ok = next != NULL;
                if (ok) {
                    kraftCrdtCounterFree(replicas[x]);
                    replicas[x] = next;
                }
            }
        }
        if (!ok) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "%s convergence: a create or merge returned no value",
                     kind->label);
        }

        kraftCrdtCounterValue *merged = ok ? kind->create() : NULL;
        for (uint32_t r = 0; merged && r < n; r++) {
            kraftCrdtCounterValue *next = kind->merge(merged, replicas[r]);
            kraftCrdtCounterFree(merged);
            merged = next;
        }
        if (ok && !merged) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "%s convergence: a merge returned no value", kind->label);
            ok = false;
        }

        for (uint32_t r = 0; ok && r < n; r++) {
            kraftCrdtCounterValue *replicaMerged =
                kind->merge(replicas[r], merged);
            kind->stats->convergenceChecks++;
            char what[sizeof(state->stats.lastFailure)];
            snprintf(what, sizeof(what),
                     "convergence: replica %" PRIu32 " did not converge", r);
            ok = counterJudgeEqual(state, kind, what, replicaMerged, merged);
            kraftCrdtCounterFree(replicaMerged);
            if (ok) {
                kind->stats->convergencePassed++;
            }
        }

        if (ok) {
            kind->stats->convergenceChecks++;
            for (uint32_t x = 0; ok && x < n; x++) {
                uint64_t inc, dec;
                counterReadNode(merged, x, &inc, &dec);
                if (inc != ledgerInc[x] || dec != ledgerDec[x]) {
                    snprintf(state->stats.lastFailure,
                             sizeof(state->stats.lastFailure),
                             "%s convergence: node %" PRIu32 " reads +%" PRIu64
                             " -%" PRIu64 " where its replica applied +%" PRIu64
                             " -%" PRIu64,
                             kind->label, x, inc, dec, ledgerInc[x],
                             ledgerDec[x]);
                    ok = false;
                }
            }
            if (ok) {
                kind->stats->convergencePassed++;
            }
        }

        kraftCrdtCounterFree(merged);
        for (uint32_t r = 0; r < n; r++) {
            kraftCrdtCounterFree(replicas[r]);
            replicas[r] = NULL;
        }
    }

    zfree(replicas);
    zfree(ledgerInc);
    zfree(ledgerDec);
    return ok;
}

static counterKind counterKindFor(fuzzCrdtState *state, kraftCrdtType type) {
    const bool pn = type == KRAFT_CRDT_PN_COUNTER;
    return (counterKind){
        .stats = pn ? &state->stats.pnCounter : &state->stats.gCounter,
        .ops = kraftCrdtGetTypeOps(state->mgr, type),
        .label = pn ? "PN-Counter" : "G-Counter",
        .typeName = pn ? "PN_COUNTER" : "G_COUNTER",
        .create = pn ? kraftCrdtPnCounterNew : kraftCrdtGCounterNew,
        .merge = pn ? kraftCrdtPnCounterMerge : kraftCrdtGCounterMerge,
        .signedAmounts = pn,
    };
}

/* The one property set both counter kinds run. */
static bool counterProperties(fuzzCrdtState *state, const counterKind *kind) {
    if (!kind->ops) {
        snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                 "%s: the type is not registered", kind->label);
        return false;
    }
    const uint32_t mask = state->config.propertyMask;
    bool passed = true;
    if (mask & CRDT_PROP_COMMUTATIVITY) {
        passed = counterCommutativity(state, kind);
    }
    if (passed && (mask & CRDT_PROP_ASSOCIATIVITY)) {
        passed = counterAssociativity(state, kind);
    }
    if (passed && (mask & CRDT_PROP_IDEMPOTENCE)) {
        passed = counterIdempotence(state, kind);
    }
    if (passed && (mask & CRDT_PROP_MONOTONICITY)) {
        passed = counterMonotonicity(state, kind);
    }
    if (passed && (mask & CRDT_PROP_CONVERGENCE)) {
        passed = counterConvergence(state, kind);
    }
    return passed;
}

/* =========================================================================
 * G-Set Testing
 * ========================================================================= */

#define MAX_GSET_ELEMENTS 64

typedef struct testGSetValue {
    uint64_t elements[MAX_GSET_ELEMENTS];
    uint32_t count;
} testGSetValue;

static testGSetValue *createGSet(void) {
    return zmalloc(sizeof(testGSetValue));
}

static bool gSetContains(const testGSetValue *s, uint64_t elem) {
    for (uint32_t i = 0; i < s->count; i++) {
        if (s->elements[i] == elem) {
            return true;
        }
    }
    return false;
}

static void gSetAdd(testGSetValue *s, uint64_t elem) {
    if (!gSetContains(s, elem) && s->count < MAX_GSET_ELEMENTS) {
        s->elements[s->count++] = elem;
    }
}

static testGSetValue *mergeGSet(const testGSetValue *a,
                                const testGSetValue *b) {
    testGSetValue *result = zmalloc(sizeof(testGSetValue));

    for (uint32_t i = 0; i < a->count && result->count < MAX_GSET_ELEMENTS;
         i++) {
        result->elements[result->count++] = a->elements[i];
    }

    for (uint32_t i = 0; i < b->count && result->count < MAX_GSET_ELEMENTS;
         i++) {
        if (!gSetContains(result, b->elements[i])) {
            result->elements[result->count++] = b->elements[i];
        }
    }

    return result;
}

static bool gSetEquals(const testGSetValue *a, const testGSetValue *b) {
    if (a->count != b->count) {
        return false;
    }
    for (uint32_t i = 0; i < a->count; i++) {
        if (!gSetContains(b, a->elements[i])) {
            return false;
        }
    }
    return true;
}

static bool testGSetCommutativity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.gSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testGSetValue *a = createGSet();
        testGSetValue *b = createGSet();

        for (uint32_t j = 0; j < 10; j++) {
            gSetAdd(a, crdtRandRange(state, 1, 100));
            gSetAdd(b, crdtRandRange(state, 1, 100));
        }

        testGSetValue *ab = mergeGSet(a, b);
        testGSetValue *ba = mergeGSet(b, a);

        stats->commutativityChecks++;

        if (!gSetEquals(ab, ba)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "G-Set commutativity: merge(a,b) != merge(b,a)");
            free(a);
            free(b);
            free(ab);
            free(ba);
            return false;
        }

        stats->commutativityPassed++;
        free(a);
        free(b);
        free(ab);
        free(ba);
    }
    return true;
}

static bool testGSetAssociativity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.gSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testGSetValue *a = createGSet();
        testGSetValue *b = createGSet();
        testGSetValue *c = createGSet();

        for (uint32_t j = 0; j < 5; j++) {
            gSetAdd(a, crdtRandRange(state, 1, 50));
            gSetAdd(b, crdtRandRange(state, 1, 50));
            gSetAdd(c, crdtRandRange(state, 1, 50));
        }

        testGSetValue *ab = mergeGSet(a, b);
        testGSetValue *ab_c = mergeGSet(ab, c);
        testGSetValue *bc = mergeGSet(b, c);
        testGSetValue *a_bc = mergeGSet(a, bc);

        stats->associativityChecks++;

        if (!gSetEquals(ab_c, a_bc)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "G-Set associativity failed");
            free(a);
            free(b);
            free(c);
            free(ab);
            free(ab_c);
            free(bc);
            free(a_bc);
            return false;
        }

        stats->associativityPassed++;
        free(a);
        free(b);
        free(c);
        free(ab);
        free(ab_c);
        free(bc);
        free(a_bc);
    }
    return true;
}

static bool testGSetIdempotence(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.gSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testGSetValue *a = createGSet();

        for (uint32_t j = 0; j < 10; j++) {
            gSetAdd(a, crdtRandRange(state, 1, 100));
        }

        testGSetValue *aa = mergeGSet(a, a);

        stats->idempotenceChecks++;

        if (!gSetEquals(a, aa)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "G-Set idempotence: merge(a,a) != a");
            free(a);
            free(aa);
            return false;
        }

        stats->idempotencePassed++;
        free(a);
        free(aa);
    }
    return true;
}

static bool testGSetMonotonicity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.gSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testGSetValue *a = createGSet();
        uint32_t prevCount = 0;

        for (uint32_t j = 0; j < 20; j++) {
            gSetAdd(a, crdtRandRange(state, 1, 100));

            stats->monotonicityChecks++;

            if (a->count < prevCount) {
                snprintf(state->stats.lastFailure,
                         sizeof(state->stats.lastFailure),
                         "G-Set monotonicity: size decreased from %u to %u",
                         prevCount, a->count);
                free(a);
                return false;
            }

            stats->monotonicityPassed++;
            prevCount = a->count;
        }

        free(a);
    }
    return true;
}

/* =========================================================================
 * OR-Set Testing
 * ========================================================================= */

typedef struct testOrSetElement {
    uint64_t value;
    uint64_t tag;
    bool removed;
} testOrSetElement;

typedef struct testOrSetValue {
    testOrSetElement elements[MAX_GSET_ELEMENTS];
    uint32_t count;
    uint64_t nextTag;
} testOrSetValue;

static testOrSetValue *createOrSet(void) {
    testOrSetValue *s = zmalloc(sizeof(testOrSetValue));
    s->nextTag = 1;
    return s;
}

static void orSetAdd(testOrSetValue *s, uint64_t value) {
    if (s->count < MAX_GSET_ELEMENTS) {
        s->elements[s->count].value = value;
        s->elements[s->count].tag = s->nextTag++;
        s->elements[s->count].removed = false;
        s->count++;
    }
}

static void orSetRemove(testOrSetValue *s, uint64_t value) {
    for (uint32_t i = 0; i < s->count; i++) {
        if (s->elements[i].value == value && !s->elements[i].removed) {
            s->elements[i].removed = true;
        }
    }
}

static uint32_t orSetActiveCount(const testOrSetValue *s) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < s->count; i++) {
        if (!s->elements[i].removed) {
            count++;
        }
    }
    return count;
}

static testOrSetValue *mergeOrSet(const testOrSetValue *a,
                                  const testOrSetValue *b) {
    testOrSetValue *result = zmalloc(sizeof(testOrSetValue));
    result->nextTag = a->nextTag > b->nextTag ? a->nextTag : b->nextTag;

    /* Add all elements from a */
    for (uint32_t i = 0; i < a->count && result->count < MAX_GSET_ELEMENTS;
         i++) {
        result->elements[result->count] = a->elements[i];
        result->count++;
    }

    /* Merge elements from b */
    for (uint32_t i = 0; i < b->count; i++) {
        bool found = false;
        for (uint32_t j = 0; j < result->count; j++) {
            if (result->elements[j].tag == b->elements[i].tag) {
                /* Same tag - merge removed status (removed wins) */
                if (b->elements[i].removed) {
                    result->elements[j].removed = true;
                }
                found = true;
                break;
            }
        }
        if (!found && result->count < MAX_GSET_ELEMENTS) {
            result->elements[result->count] = b->elements[i];
            result->count++;
        }
    }

    return result;
}

static bool orSetEquals(const testOrSetValue *a, const testOrSetValue *b) {
    /* Compare active elements only */
    if (orSetActiveCount(a) != orSetActiveCount(b)) {
        return false;
    }

    for (uint32_t i = 0; i < a->count; i++) {
        if (a->elements[i].removed) {
            continue;
        }

        bool found = false;
        for (uint32_t j = 0; j < b->count; j++) {
            if (!b->elements[j].removed &&
                b->elements[j].tag == a->elements[i].tag) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

static bool testOrSetCommutativity(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.orSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testOrSetValue *a = createOrSet();
        testOrSetValue *b = createOrSet();

        for (uint32_t j = 0; j < 5; j++) {
            orSetAdd(a, crdtRandRange(state, 1, 50));
            orSetAdd(b, crdtRandRange(state, 1, 50));
        }

        /* Some removes */
        if (a->count > 0) {
            orSetRemove(a, a->elements[0].value);
        }
        if (b->count > 0) {
            orSetRemove(b, b->elements[0].value);
        }

        testOrSetValue *ab = mergeOrSet(a, b);
        testOrSetValue *ba = mergeOrSet(b, a);

        stats->commutativityChecks++;

        if (!orSetEquals(ab, ba)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "OR-Set commutativity: merge(a,b) != merge(b,a)");
            free(a);
            free(b);
            free(ab);
            free(ba);
            return false;
        }

        stats->commutativityPassed++;
        free(a);
        free(b);
        free(ab);
        free(ba);
    }
    return true;
}

static bool testOrSetIdempotence(fuzzCrdtState *state) {
    kraftFuzzCrdtTypeStats *stats = &state->stats.orSet;

    for (uint32_t i = 0; i < state->config.opsPerProperty; i++) {
        testOrSetValue *a = createOrSet();

        for (uint32_t j = 0; j < 10; j++) {
            orSetAdd(a, crdtRandRange(state, 1, 50));
        }

        if (a->count > 2) {
            orSetRemove(a, a->elements[0].value);
            orSetRemove(a, a->elements[1].value);
        }

        testOrSetValue *aa = mergeOrSet(a, a);

        stats->idempotenceChecks++;

        if (!orSetEquals(a, aa)) {
            snprintf(state->stats.lastFailure, sizeof(state->stats.lastFailure),
                     "OR-Set idempotence: merge(a,a) != a");
            free(a);
            free(aa);
            return false;
        }

        stats->idempotencePassed++;
        free(a);
        free(aa);
    }
    return true;
}

/* =========================================================================
 * Main Test Runner
 * ========================================================================= */

kraftFuzzCrdtConfig kraftFuzzCrdtConfigDefault(void) {
    kraftFuzzCrdtConfig config = {0};
    config.maxOperations = 100000; /* 100k total ops default */
    config.replicaCount = 10;      /* 10 replicas default */
    config.seed = (uint32_t)time(NULL);
    config.typeFilter = KRAFT_CRDT_NONE; /* all types */
    config.propertyMask = CRDT_PROP_ALL;
    config.mode = CRDT_MODE_RANDOM;
    config.opsPerProperty = 10000; /* 10k ops per property default */
    config.mergeDepth = 10;        /* deeper merge chains */
    config.valueSize = 64;
    config.convergenceRounds = 20; /* more convergence rounds */
    config.partitionProbability = 0.1f;
    config.verbose = false;
    config.reportInterval = 10000; /* less frequent reporting */
    config.stopOnFailure = true;
    return config;
}

static void runTypeTests(fuzzCrdtState *state, kraftCrdtType type) {
    kraftFuzzCrdtTypeStats *stats = NULL;
    bool passed = true;

    switch (type) {
    case KRAFT_CRDT_LWW_REGISTER:
        stats = &state->stats.lwwRegister;
        stats->typeName = "LWW_REGISTER";

        if (state->config.propertyMask & CRDT_PROP_COMMUTATIVITY) {
            if (!testLwwCommutativity(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_ASSOCIATIVITY)) {
            if (!testLwwAssociativity(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_IDEMPOTENCE)) {
            if (!testLwwIdempotence(state)) {
                passed = false;
            }
        }
        break;

    case KRAFT_CRDT_G_COUNTER:
    case KRAFT_CRDT_PN_COUNTER: {
        const counterKind kind = counterKindFor(state, type);
        stats = kind.stats;
        stats->typeName = kind.typeName;
        passed = counterProperties(state, &kind);
        break;
    }

    case KRAFT_CRDT_G_SET:
        stats = &state->stats.gSet;
        stats->typeName = "G_SET";

        if (state->config.propertyMask & CRDT_PROP_COMMUTATIVITY) {
            if (!testGSetCommutativity(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_ASSOCIATIVITY)) {
            if (!testGSetAssociativity(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_IDEMPOTENCE)) {
            if (!testGSetIdempotence(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_MONOTONICITY)) {
            if (!testGSetMonotonicity(state)) {
                passed = false;
            }
        }
        break;

    case KRAFT_CRDT_OR_SET:
        stats = &state->stats.orSet;
        stats->typeName = "OR_SET";

        if (state->config.propertyMask & CRDT_PROP_COMMUTATIVITY) {
            if (!testOrSetCommutativity(state)) {
                passed = false;
            }
        }
        if (passed && (state->config.propertyMask & CRDT_PROP_IDEMPOTENCE)) {
            if (!testOrSetIdempotence(state)) {
                passed = false;
            }
        }
        break;

    default:
        return;
    }

    if (!passed) {
        state->stats.failedType = type;
        state->stats.totalFailed++;
    }
}

kraftFuzzCrdtResult kraftFuzzCrdtRun(const kraftFuzzCrdtConfig *config,
                                     kraftFuzzCrdtStats *stats) {
    fuzzCrdtState state = {0};
    state.config = *config;
    state.rngState = config->seed;
    if (state.rngState == 0) {
        state.rngState = 1;
    }

    /* The counter cases read the registered types: each verdict asserts
     * their equality agrees with the per-node reader. */
    state.mgr = kraftCrdtManagerNew();
    if (!state.mgr || !kraftCrdtRegisterBuiltins(state.mgr)) {
        kraftCrdtManagerFree(state.mgr);
        return FUZZ_CRDT_ERROR;
    }

    clock_t start = clock();

    if (config->verbose) {
        printf("CRDT Property Fuzzer starting:\n");
        printf("  Seed: %u\n", config->seed);
        printf("  Replicas: %u\n", config->replicaCount);
        printf("  Ops per property: %u\n", config->opsPerProperty);
        printf("\n");
    }

    /* Test each CRDT type */
    kraftCrdtType types[] = {KRAFT_CRDT_LWW_REGISTER, KRAFT_CRDT_G_COUNTER,
                             KRAFT_CRDT_PN_COUNTER, KRAFT_CRDT_G_SET,
                             KRAFT_CRDT_OR_SET};

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (config->typeFilter != KRAFT_CRDT_NONE &&
            config->typeFilter != types[i]) {
            continue;
        }

        if (config->verbose) {
            printf("Testing %s...\n", kraftFuzzCrdtTypeName(types[i]));
        }

        runTypeTests(&state, types[i]);

        if (state.stats.totalFailed > 0 && config->stopOnFailure) {
            break;
        }
    }

    state.stats.elapsedMs = (clock() - start) * 1000 / CLOCKS_PER_SEC;

    /* Aggregate stats */
    kraftFuzzCrdtTypeStats *typeStats[] = {
        &state.stats.lwwRegister, &state.stats.gCounter, &state.stats.pnCounter,
        &state.stats.gSet, &state.stats.orSet};

    for (size_t i = 0; i < 5; i++) {
        state.stats.totalChecks += typeStats[i]->commutativityChecks +
                                   typeStats[i]->associativityChecks +
                                   typeStats[i]->idempotenceChecks +
                                   typeStats[i]->monotonicityChecks +
                                   typeStats[i]->convergenceChecks;
        state.stats.totalPassed += typeStats[i]->commutativityPassed +
                                   typeStats[i]->associativityPassed +
                                   typeStats[i]->idempotencePassed +
                                   typeStats[i]->monotonicityPassed +
                                   typeStats[i]->convergencePassed;
    }

    if (stats) {
        *stats = state.stats;
    }

    kraftCrdtManagerFree(state.mgr);
    if (state.stats.totalFailed > 0) {
        return FUZZ_CRDT_PROPERTY_VIOLATION;
    }
    return FUZZ_CRDT_SUCCESS;
}

void kraftFuzzCrdtPrintStats(const kraftFuzzCrdtStats *stats) {
    printf("\n--- CRDT Property Fuzzer Results ---\n");
    printf("Elapsed time:    %" PRIu64 " ms\n", stats->elapsedMs);
    printf("Total checks:    %" PRIu64 "\n", stats->totalChecks);
    printf("Passed:          %" PRIu64 "\n", stats->totalPassed);
    printf("Failed:          %" PRIu64 "\n", stats->totalFailed);
    printf("\n");

    printf("Per-Type Results:\n");

    const kraftFuzzCrdtTypeStats *types[] = {
        &stats->lwwRegister, &stats->gCounter, &stats->pnCounter, &stats->gSet,
        &stats->orSet};

    for (size_t i = 0; i < 5; i++) {
        const kraftFuzzCrdtTypeStats *t = types[i];
        if (!t->typeName) {
            continue;
        }

        uint64_t total = t->commutativityChecks + t->associativityChecks +
                         t->idempotenceChecks + t->monotonicityChecks +
                         t->convergenceChecks;
        uint64_t passed = t->commutativityPassed + t->associativityPassed +
                          t->idempotencePassed + t->monotonicityPassed +
                          t->convergencePassed;

        printf("  %s: %" PRIu64 "/%" PRIu64, t->typeName, passed, total);
        if (passed == total) {
            printf(" PASS\n");
        } else {
            printf(" FAIL\n");
        }

        if (t->commutativityChecks > 0) {
            printf("    Commutativity:  %" PRIu64 "/%" PRIu64 "\n",
                   t->commutativityPassed, t->commutativityChecks);
        }
        if (t->associativityChecks > 0) {
            printf("    Associativity:  %" PRIu64 "/%" PRIu64 "\n",
                   t->associativityPassed, t->associativityChecks);
        }
        if (t->idempotenceChecks > 0) {
            printf("    Idempotence:    %" PRIu64 "/%" PRIu64 "\n",
                   t->idempotencePassed, t->idempotenceChecks);
        }
        if (t->monotonicityChecks > 0) {
            printf("    Monotonicity:   %" PRIu64 "/%" PRIu64 "\n",
                   t->monotonicityPassed, t->monotonicityChecks);
        }
        if (t->convergenceChecks > 0) {
            printf("    Convergence:    %" PRIu64 "/%" PRIu64 "\n",
                   t->convergencePassed, t->convergenceChecks);
        }
    }

    if (stats->totalFailed > 0) {
        printf("\nFailure: %s\n", stats->lastFailure);
    }

    printf("------------------------------------\n");
}

const char *kraftFuzzCrdtPropertyName(kraftCrdtProperty property) {
    switch (property) {
    case CRDT_PROP_COMMUTATIVITY:
        return "commutativity";
    case CRDT_PROP_ASSOCIATIVITY:
        return "associativity";
    case CRDT_PROP_IDEMPOTENCE:
        return "idempotence";
    case CRDT_PROP_MONOTONICITY:
        return "monotonicity";
    case CRDT_PROP_CONVERGENCE:
        return "convergence";
    case CRDT_PROP_PERSISTENCE:
        return "persistence";
    default:
        return "unknown";
    }
}

const char *kraftFuzzCrdtTypeName(kraftCrdtType type) {
    switch (type) {
    case KRAFT_CRDT_NONE:
        return "NONE";
    case KRAFT_CRDT_LWW_REGISTER:
        return "LWW_REGISTER";
    case KRAFT_CRDT_G_COUNTER:
        return "G_COUNTER";
    case KRAFT_CRDT_PN_COUNTER:
        return "PN_COUNTER";
    case KRAFT_CRDT_G_SET:
        return "G_SET";
    case KRAFT_CRDT_OR_SET:
        return "OR_SET";
    default:
        return "UNKNOWN";
    }
}
