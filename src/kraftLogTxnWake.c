/* kraftLogTxnWake — implementation.  Contract in the header. */

#include "kraftLogTxnWake.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

/* Every publish, counted on the publishing thread. */
static _Atomic uint64_t g_publish_total;

/* ONE ATOMIC POINTER TO THE EMBEDDER'S IMMUTABLE RECORD (contract in
 * kraftLogTxnWake.h).  Published once at bring-up and cleared once at
 * teardown — and the clear runs while transaction-closing threads are
 * still publishing (the embedder clears this slot BEFORE it joins them,
 * so a late commit cannot kick a torn-down embedder), which is why the
 * slot is an atomic and the record is read through one acquire load:
 * two plain fields here were a data race ThreadSanitizer named (a group
 * owner's commit publishing against the shutdown's clear), and two
 * atomics would still hand a reader an old handler with a cleared
 * context.  No lock: a terminal must not take a lock to announce
 * itself. */
static _Atomic(const kraftLogTxnTerminalObserver *) g_terminal_observer;

void kraftLogTxnWakeSetTerminalObserver(
    const kraftLogTxnTerminalObserver *obs) {
    atomic_store_explicit(&g_terminal_observer, obs, memory_order_release);
}

bool kraftLogTxnWakeClearTerminalObserverIf(
    const kraftLogTxnTerminalObserver *obs) {
    const kraftLogTxnTerminalObserver *expect = obs;
    return obs != NULL && atomic_compare_exchange_strong_explicit(
                              &g_terminal_observer, &expect, NULL,
                              memory_order_acq_rel, memory_order_relaxed);
}

void kraftLogTxnWakePublish(void) {
    atomic_fetch_add_explicit(&g_publish_total, 1, memory_order_relaxed);
    const kraftLogTxnTerminalObserver *const obs =
        atomic_load_explicit(&g_terminal_observer, memory_order_acquire);
    if (obs && obs->fn) {
        /* No lock of this unit exists to hold: the handler reaches into
         * the embedder and takes the embedder's own locks. */
        obs->fn(obs->ctx);
    }
}

void kraftLogTxnWakeStatsGet(kraftLogTxnWakeStats *out) {
    if (!out) {
        return;
    }
    out->publish_total =
        atomic_load_explicit(&g_publish_total, memory_order_relaxed);
}

/* ====================================================================
 * Self-test — the push, from a foreign thread, with no clock.
 * ==================================================================== */

/* The observer the self-test installs: counts its own calls through the
 * context it was registered with, so a call from any other record is
 * not counted here. */
static void logTxnWakeSelfTestObserver_(void *ctx) {
    atomic_fetch_add_explicit((_Atomic uint64_t *)ctx, 1, memory_order_relaxed);
}

/* A terminal published by ANOTHER THREAD, the closer's real shape: the
 * observer runs on the thread that closed, never on the one that
 * registered it.  Joined, so the publish has happened when pthread_join
 * returns, with nothing to pace and no interval to guess. */
static void *logTxnWakeSelfTestPublisher_(void *arg) {
    (void)arg;
    kraftLogTxnWakePublish();
    return NULL;
}

int kraftLogTxnWakeSelfTest(void) {
    int fails = 0;

#define TXNWAKE_CHECK(cond, msg)                                               \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "kraftLogTxnWakeSelfTest FAIL: %s\n", (msg));      \
            fails++;                                                           \
        }                                                                      \
    } while (0)

    /* (1) NO OBSERVER: the publish is counted and calls nothing. */
    {
        kraftLogTxnWakeSetTerminalObserver(NULL);
        kraftLogTxnWakeStats a = {0};
        kraftLogTxnWakeStatsGet(&a);
        kraftLogTxnWakePublish();
        kraftLogTxnWakeStats b = {0};
        kraftLogTxnWakeStatsGet(&b);
        TXNWAKE_CHECK(b.publish_total == a.publish_total + 1,
                      "a publish with no observer was not counted");
    }

    /* (2) A JOINED FOREIGN PUBLISHER FIRES THE OBSERVER EXACTLY ONCE,
     * and the publish is counted once beside it. */
    _Atomic uint64_t calls = 0;
    const kraftLogTxnTerminalObserver mine = {
        .fn = logTxnWakeSelfTestObserver_,
        .ctx = (void *)&calls,
    };
    {
        kraftLogTxnWakeSetTerminalObserver(&mine);
        kraftLogTxnWakeStats a = {0};
        kraftLogTxnWakeStatsGet(&a);
        pthread_t publisher;
        const bool spawned =
            pthread_create(&publisher, NULL, logTxnWakeSelfTestPublisher_,
                           NULL) == 0;
        TXNWAKE_CHECK(spawned, "could not spawn the foreign publisher");
        if (spawned) {
            pthread_join(publisher, NULL);
        }
        kraftLogTxnWakeStats b = {0};
        kraftLogTxnWakeStatsGet(&b);
        TXNWAKE_CHECK(atomic_load_explicit(&calls, memory_order_relaxed) == 1,
                      "a foreign publisher did not fire the observer exactly "
                      "once");
        TXNWAKE_CHECK(b.publish_total == a.publish_total + 1,
                      "a foreign publish was not counted exactly once");
    }

    /* (3) THE OWNER'S CLEAR LEAVES A SUCCESSOR'S RECORD.  The slot names
     * the successor, so the predecessor's clear answers false and the
     * successor still receives the next publish. */
    {
        _Atomic uint64_t successorCalls = 0;
        const kraftLogTxnTerminalObserver successor = {
            .fn = logTxnWakeSelfTestObserver_,
            .ctx = (void *)&successorCalls,
        };
        kraftLogTxnWakeSetTerminalObserver(&successor);
        TXNWAKE_CHECK(!kraftLogTxnWakeClearTerminalObserverIf(&mine),
                      "a predecessor's clear cleared its successor's record");
        kraftLogTxnWakePublish();
        TXNWAKE_CHECK(
            atomic_load_explicit(&successorCalls, memory_order_relaxed) == 1,
            "the successor's record stopped receiving publishes after a "
            "predecessor's clear");
        TXNWAKE_CHECK(atomic_load_explicit(&calls, memory_order_relaxed) == 1,
                      "a record no longer in the slot was fired");

        /* The successor's own clear empties the slot, and a publish then
         * reaches nobody. */
        TXNWAKE_CHECK(kraftLogTxnWakeClearTerminalObserverIf(&successor),
                      "the record's own clear did not clear the slot");
        kraftLogTxnWakePublish();
        TXNWAKE_CHECK(
            atomic_load_explicit(&successorCalls, memory_order_relaxed) == 1,
            "a cleared record was fired");
    }

#undef TXNWAKE_CHECK

    if (fails == 0) {
        fprintf(stderr, "kraftLogTxnWakeSelfTest: PASS\n");
    }
    return fails;
}
