/* kraftLogTxnWake — the log-transaction terminal, pushed.
 *
 * Every closer calls kraftLogTxnWakePublish after its terminal; the
 * publish fires the one observer on the closing thread with no lock
 * held; nothing in kraft waits on it.
 *
 * THE EVENT.  A leader-side submit refuses re-mintably when another
 * transaction owns the log connection at the moment it tries to append.
 * All three re-mintable classes are that one event seen from three
 * angles:
 *
 *   BEGIN_FOREIGN    kvidxBeginTxn found a transaction already open on
 *                    the shared log connection.
 *   STALE_MINT       durable max moved under a pre-minted index,
 *                    observed from INSIDE our own transaction.
 *   INDEX_OCCUPIED   the minted row is already present.
 *
 * Every one of them clears when the racing transaction ENDS — commit or
 * abort.  A refused submit is refused at once with nothing minted, and
 * the attempt that follows is its caller's act: a re-submit after this
 * terminal re-reads durable max and meets a free connection.  The
 * terminal is the edge that tells a consumer which parked as a
 * continuation (the embedder's control rows, its posted submits) that
 * its next attempt can land; it is an edge pushed to that consumer,
 * never a wake a kraft thread blocks for.
 *
 * THE KEY IS ONE PROCESS-WIDE EDGE, carrying no log identity.  The
 * contended resource is the kvidx CONNECTION, not the kraft state (an
 * embedder may share one connection between a consensus log and its
 * own write-ahead log, and its own brackets on that connection publish
 * here too), so a consumer re-judges its own predicate on every edge,
 * and an edge from another log costs it one re-check. */

#pragma once
#ifndef KRAFT_LOG_TXN_WAKE_H
#define KRAFT_LOG_TXN_WAKE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PRODUCER.  Call AFTER a log transaction has reached its terminal
 * (kvidxCommit returned, or kvidxAbort completed), with the log's own
 * locks released.  Counts the publish and fires the observer below, if
 * one is registered, on this thread. */
void kraftLogTxnWakePublish(void);

/* THE OBSERVER: one embedder callback, fired by every publish.
 *
 * THE RECORD IS THE EMBEDDER'S, IMMUTABLE ONCE PUBLISHED, and this unit
 * holds ONE atomic pointer to it: publish = a release store of the
 * pointer, clear = a release store of NULL, fire = an acquire load and
 * a call through the record.  So a publisher never reads a torn pair (an
 * old handler with a cleared context) and a clear concurrent with a
 * terminal is a defined act, not a data race — which is what a
 * teardown needs, since it clears this slot BEFORE it joins the threads
 * that close transactions (so a peer's commit cannot kick an embedder
 * being torn down) and those threads are still publishing.  The record
 * must outlive every thread that can load it: the embedder frees it only
 * after it has joined them (its own teardown order).
 *
 * Registered ONCE at bring-up (before any peer can make this node
 * append); NULL clears.  Fired on the thread that closed the transaction
 * and with no lock of this unit held — so the handler must be a cheap
 * predicate plus a wake, never work of its own. */
typedef void (*kraftLogTxnTerminalObserverFn)(void *ctx);
typedef struct kraftLogTxnTerminalObserver {
    kraftLogTxnTerminalObserverFn fn;
    void *ctx;
} kraftLogTxnTerminalObserver;
void kraftLogTxnWakeSetTerminalObserver(const kraftLogTxnTerminalObserver *obs);
/* THE OWNER'S OWN CLEAR: the record's owner, about to free it, clears
 * the slot only if the slot still names THIS record (a compare-and-
 * exchange to NULL), so a successor's record is never cleared by a
 * predecessor's teardown and a record is never freed while the slot
 * can still hand it out.  True when it cleared.  The unconditional
 * Set(NULL) above stays the teardown ORDER's act; this is the lifetime's. */
bool kraftLogTxnWakeClearTerminalObserverIf(
    const kraftLogTxnTerminalObserver *obs);

/* STATS export.  `publish_total` counts every publish, whether or not an
 * observer stood to receive it.  An embedder whose own brackets publish
 * beside kraft's closers can count one terminal more than once (a
 * consensus log on an embedder handle that publishes its own closes),
 * so the field is read as a delta that moved, never as a count of
 * terminals. */
typedef struct kraftLogTxnWakeStats {
    uint64_t publish_total;
} kraftLogTxnWakeStats;

void kraftLogTxnWakeStatsGet(kraftLogTxnWakeStats *out);

/* Scripted proof of the push: a foreign publisher fires the observer
 * exactly once, a publish with no observer is counted and calls
 * nothing, and the owner's clear leaves a successor's record.  Reads no
 * clock.  It installs and clears its own records, so it runs only in a
 * process with no embedder observer registered.  Returns the failure
 * count (0 = pass). */
int kraftLogTxnWakeSelfTest(void);

#ifdef __cplusplus
}
#endif

#endif /* KRAFT_LOG_TXN_WAKE_H */
