/* entryCoder.c
 *
 * Encodes user data 'entry' of size 'len' into 'rpc->entry'.
 * Decodes user data from 'rpc->entry' back into individual entries.
 *
 * The 'rpc->entry' is used by protocolBinary.c/kraftProtocolBinaryEncode to
 * populate an on-wire format for the entire RPC.
 *
 * Also decodes user data from 'rpc->entry' back into an RPC. */

#include "entryCoder.h"
#include "endianForceLittle.h"

#include "../../deps/datakit/deps/xxHash/xxhash.h"
#include "../../deps/datakit/src/flex.h"

#include <inttypes.h> /* PRIu64 for ENC_LOG when ENTRYCODER_DEBUG=1 */
#include <stdio.h>    /* fprintf when ENTRYCODER_DEBUG=1 */
#include <string.h>   /* memset for zero-init of stack-fan-out databox arrays */

/* Compile-time debug toggle for entry encode/decode path.
 * Flip 0 → 1 locally to trace; revert before committing.
 * Tracing here is verbose (fires per RPC encode and per
 * decoded entry on the receive side) so leave OFF in
 * any shipped state. */
#ifndef ENTRYCODER_DEBUG
#define ENTRYCODER_DEBUG 0
#endif
#if ENTRYCODER_DEBUG
#define ENC_LOG(fmt, ...)                                                      \
    fprintf(stderr, "[entryCoder] " fmt "\n", ##__VA_ARGS__)
#else
#define ENC_LOG(...) ((void)0)
#endif

/* Append 'entry' of length 'len' into 'rpc'.
 * Can be called multiple times to append multiple entries to 'rpc' */
bool entryCoderEncode(kraftRpc *rpc, kraftRpcUniqueIndex idx, kraftTerm term,
                      kraftStorageCmd originalCmd, const void *entry,
                      size_t len) {
    if (!rpc) {
        assert(NULL);
        return false;
    }

    /* Our commands must never be zero */
    assert(originalCmd > 0);

    const databox boxIndex = {.data.u = idx, .type = DATABOX_UNSIGNED_64};
    const databox boxTerm = {.data.u = term, .type = DATABOX_UNSIGNED_64};
    const databox boxCmd = {.data.u = originalCmd, .type = DATABOX_UNSIGNED_64};
    const databox boxEntry = {
        .data.bytes.ccstart = entry, .type = DATABOX_BYTES, .len = len};

    const databox *boxBoxes[] = {&boxIndex, &boxTerm, &boxCmd, &boxEntry};

    if (!rpc->entry) {
        rpc->entry = flexNew();
    }

    /* Append this metadata and entry to the aggregate RPC request, EXACT:
     * the payload is opaque bytes and must arrive as the bytes the leader
     * stored — a payload that spells a number would otherwise be stored as
     * that number (flexAppendMultiple's conversion), and the follower would
     * append, hash and chain other bytes than the leader's (the chain
     * digest's premise, INV-A-LOG-POSITION-IS-ITS-PREFIX). */
    flexAppendMultipleExact(&rpc->entry, ENTRYCODER_SLOTS_PER_ENTRY, boxBoxes);

    /* Update bytes inside our entry */
    rpc->len = flexBytes(rpc->entry);
    rpc->remaining++;

    return true;
}

/* Append bulk 'entry' of length 'len' into 'rpc'. */
/* Stack-budget cap for the per-call databox fan-out arrays.  Each
 * kraft entry maps to 4 databox slots (idx, term, cmd, data); at
 * 32 entries we burn 32 * 4 * sizeof(databox) = 2 KiB on the
 * stack — well under any reasonable stack budget.  Counts above
 * the cap fall back to a zcalloc heap buffer instead.
 *
 * Mirrors the same fixed-threshold + heap-fallback pattern
 * datakit's multimap.c uses (see MULTIMAP_STACK_THRESHOLD).
 * NEVER use a VLA here: VLAs declared inside an `if` block lose
 * their stack storage when the block exits, and the dangling
 * pointer pattern is exactly how this function used to (silently)
 * corrupt its working buffers — every encoded RPC scribbled on
 * whatever the stack allocator handed out next, and the receive
 * side saw garbage. */
#define ENTRYCODER_STACK_THRESHOLD 32

/* ENTRYCODER_SLOTS_PER_ENTRY is declared in entryCoder.h, because the
 * embedder divides a decoded blob's flex element count by it to learn
 * how many entries the blob carries and must not re-spell it.
 *
 * datakit's flex insert path (flexInsert_____ via the self-aliasing
 * guard commonFlexInsertCalculatePreconditions_) accepts at most
 * COMMON_INSERT_MAX_CONTENTS_ (== 8) contents per single insert, so a
 * single flexAppendMultiple call may carry at most 2 whole entries.  We
 * append in entry-aligned chunks of this size so every entry's 4-slot
 * tuple stays consecutive and lands in one flex op (field cohesion)
 * while never exceeding the insert cap.  Do NOT collapse this back to a
 * single count*4 append: that re-trips the assert and, in NDEBUG
 * builds, overflows the fixed-size stack tracking arrays inside
 * flexInsert_____ (and the VLAs flexAppendMultiple itself sizes by the
 * slot count). */
#define ENTRYCODER_ENTRIES_PER_APPEND                                          \
    2 /* 2 * 4 slots == 8, the flex insert cap */

bool entryCoderEncodeBulk(kraftRpc *rpc, kraftTerm term,
                          kraftStorageCmd originalCmd, const size_t count,
                          const kraftRpcUniqueIndex idx[], const void *data[],
                          const size_t len[]) {
    ENC_LOG("encodeBulk enter rpc=%p term=%" PRIu64 " cmd=%d count=%zu",
            (void *)rpc, (uint64_t)term, (int)originalCmd, count);
    if (!rpc) {
        assert(NULL);
        return false;
    }

    /* Our commands must never be zero */
    assert(originalCmd > 0);

    const size_t slotCount = count * 4;

    /* Fixed-size function-scope stack buffers — the canonical
     * datakit pattern (see MULTIMAP_STACK_THRESHOLD).  No VLAs
     * because a VLA inside an inner block would dangle when the
     * block exits; a function-scope VLA is allowed by C99 but
     * still produces hard-to-audit codegen and bypasses the
     * ASAN stack-poisoning we get from fixed-size arrays. */
    databox boxStack[ENTRYCODER_STACK_THRESHOLD * 4];
    databox *boxBoxesStack[ENTRYCODER_STACK_THRESHOLD * 4];

    databox *box = boxStack;
    databox **boxBoxes = boxBoxesStack;
    bool heapAlloc = false;

    if (count > ENTRYCODER_STACK_THRESHOLD) {
        /* zcalloc (NOT zmalloc) so the bitfield-aliased word
         * inside `databox.allocated/created/big/unused/len`
         * starts at zero — the per-entry assignment below only
         * overwrites the `type` (and for DATABOX_BYTES, `len`)
         * fields; the rest of the bitfield word would otherwise
         * be uninitialized garbage that the encoder downstream
         * reads as part of the same 64-bit word. */
        box = zcalloc(slotCount, sizeof(*box));
        boxBoxes = zcalloc(slotCount, sizeof(*boxBoxes));
        if (!box || !boxBoxes) {
            zfree(box);
            zfree(boxBoxes);
            return false;
        }
        heapAlloc = true;
    } else {
        /* Stack arrays — zero-init via memset.  Designated-init
         * literals in the loop below only touch the named fields;
         * the same bitfield-word concern applies, so wipe the
         * whole used range up front. */
        memset(box, 0, slotCount * sizeof(*box));
        memset(boxBoxes, 0, slotCount * sizeof(*boxBoxes));
    }

    /* Per-entry fan-out into 4 typed slots (idx, term, cmd, data).
     * Outer index `e` walks input arrays [0..count); inner step
     * fills `box[e*4 + 0..3]` and the corresponding boxBoxes
     * pointers.  Previous form indexed input arrays with the
     * outer slot index directly, which read past the end of
     * idx/data/len whenever count > 1 — undefined-behavior path
     * that asan / corruption would surface but happened to not
     * segfault for count=1. */
    for (size_t e = 0; e < count; e++) {
        const size_t b = e * 4;
        box[b].data.u = idx[e];
        box[b].type = DATABOX_UNSIGNED_64;
        box[b + 1].data.u = term;
        box[b + 1].type = DATABOX_UNSIGNED_64;
        box[b + 2].data.u = originalCmd;
        box[b + 2].type = DATABOX_UNSIGNED_64;
        box[b + 3].data.bytes.ccstart = data[e];
        box[b + 3].type = DATABOX_BYTES;
        box[b + 3].len = len[e];

        boxBoxes[b] = &box[b];
        boxBoxes[b + 1] = &box[b + 1];
        boxBoxes[b + 2] = &box[b + 2];
        boxBoxes[b + 3] = &box[b + 3];
    }

    /* NO pre-creation of an empty rpc->entry here: the assembly below
     * treats a NULL `rpc->entry` as "nothing to merge ahead of the
     * chunks" and installs the merge result directly.  Creating an
     * empty flex first would only add a zero-payload input to the
     * merge and an immediate free. */

    /* O(N) ASSEMBLY — build chunks, then ONE exact-sized merge.
     *
     * The previous form appended every chunk into the SAME growing
     * `rpc->entry`, and flex reallocs to its EXACT new size on every
     * append (flexResize_ zreallocs to newTotalBytes; flex carries no
     * capacity slack).  Assembling N entries therefore moved O(N^2)
     * bytes.  A 2 MB catchup batch is tens of thousands of entries, and
     * a thread census caught 89.3% of a wedged node's tick thread inside
     * that realloc chain — the same signature at all three sitings of
     * this encode.
     *
     * `flexBulkMergeFlex` is exactly the two-pass fix, and it already
     * exists: it sums flexTotalBytes_ over its inputs, does ONE
     * flexResize to the final size, then memcpys each payload into
     * place.  Each chunk here is a fresh flex built by exactly ONE
     * flexAppendMultiple (still within the flex insert self-aliasing
     * guard, COMMON_INSERT_MAX_CONTENTS_ == 8 slots), so per-chunk work
     * is constant and total assembly is O(total bytes).
     *
     * WIRE BYTES ARE IDENTICAL, and that is the load-bearing claim.  A
     * flex payload is the concatenation of self-describing per-entry
     * encodings: appending e1..eN at the tail yields
     * `enc(e1) || ... || enc(eN)`, and the merge copies each source's
     * payload (header stripped) in the same order, yielding the same
     * byte sequence.  Each entry's encoding depends only on its own
     * databoxes — flex entries carry their own forward and backward
     * length prefixes, with no cross-entry back-references — so no
     * encoding changes with position.  The only recomputed fields are
     * the header's totalBytes/count varints, set to the same values N
     * appends would have left.  The decoder cannot tell the two apart.
     * A pre-existing `rpc->entry` is merged as the FIRST input, so
     * append-onto-existing semantics are preserved exactly. */
    const size_t chunkCount = (count + ENTRYCODER_ENTRIES_PER_APPEND - 1) /
                              ENTRYCODER_ENTRIES_PER_APPEND;
    /* +1 slot for a pre-existing rpc->entry merged ahead of the chunks. */
    const size_t mergeCap = chunkCount + 1;

    flex *mergeStack[ENTRYCODER_STACK_THRESHOLD + 1];
    flex **merge = mergeStack;
    bool mergeHeap = false;
    if (mergeCap > (sizeof(mergeStack) / sizeof(mergeStack[0]))) {
        merge = zcalloc(mergeCap, sizeof(*merge));
        if (!merge) {
            if (heapAlloc) {
                zfree(box);
                zfree(boxBoxes);
            }
            return false;
        }
        mergeHeap = true;
    }

    size_t mergeCount = 0;
    flex *existing = rpc->entry; /* NULL on a fresh rpc */
    if (existing) {
        merge[mergeCount++] = existing;
    }

    const size_t chunkFirst = mergeCount; /* chunks start after `existing` */
    bool chunkFail = false;
    for (size_t e = 0; e < count; e += ENTRYCODER_ENTRIES_PER_APPEND) {
        const size_t entriesThisChunk =
            (count - e) < ENTRYCODER_ENTRIES_PER_APPEND
                ? (count - e)
                : ENTRYCODER_ENTRIES_PER_APPEND;
        const size_t chunkSlots = entriesThisChunk * ENTRYCODER_SLOTS_PER_ENTRY;
        const size_t base = e * ENTRYCODER_SLOTS_PER_ENTRY;
        flex *chunk = flexNew();
        if (!chunk) {
            chunkFail = true;
            break;
        }
        /* EXACT, as entryCoderEncode's append and for its reason: the
         * payload slot carries opaque bytes, never a numeral to convert. */
        flexAppendMultipleExact(&chunk, (uint_fast32_t)chunkSlots,
                                (const databox **const)&boxBoxes[base]);
        merge[mergeCount++] = chunk;
    }

    flex *merged =
        chunkFail
            ? NULL
            : flexBulkMergeFlex((const flex *const *const)merge, mergeCount);

    /* Free the chunks only — never `existing`, which is still the
     * caller's flex until the merge succeeds. */
    for (size_t i = chunkFirst; i < mergeCount; i++) {
        flexFree(merge[i]);
    }
    if (mergeHeap) {
        zfree(merge);
    }

    if (!merged) {
        /* Assembly failed: leave `rpc->entry` exactly as it was, so the
         * caller's refusal is honest and nothing is half-appended. */
        if (heapAlloc) {
            zfree(box);
            zfree(boxBoxes);
        }
        return false;
    }
    if (existing) {
        flexFree(existing);
    }
    rpc->entry = merged;

    /* Update bytes inside our entry */
    rpc->len = flexBytes(rpc->entry);
    rpc->remaining += count;

    if (heapAlloc) {
        zfree(box);
        zfree(boxBoxes);
    }

    ENC_LOG("encodeBulk done rpc->len=%zu remaining=%zu", (size_t)rpc->len,
            (size_t)rpc->remaining);
    return true;
}

/* Each call of 'entryCoderDecode' returns ONE entry.
 * Call in a loop to retrieve all entries frpm RPC.
 *
 * Return values:
 *   true - populated 'entry' and 'len'
 *   false - no more data in RPC.  Stop processing. */
bool entryCoderDecode(kraftRpc *rpc, kraftRpcUniqueIndex *idx, kraftTerm *term,
                      kraftStorageCmd *originalCmd, uint8_t **entry,
                      size_t *len) {
    if (!rpc->entry) {
        return false;
    }

    if (!rpc->remaining) {
        return false;
    }

    databox boxIdx;
    databox boxTerm;
    databox boxCmd;
    databox boxEntry;

    /* Read-then-advance protocol: `rpc->resume` always points at
     * the next slot to read.  Every flex element gets read by
     * `flexGetByType(current, &box)` (no advance), then current is
     * stepped forward by `flexNext(...)`.  The kraft library's
     * follower path (deps/kraft/src/rpcFollower.c::processAppendEntries)
     * sets rpc->resume = flexHead(rpc->entry) BEFORE the first decode
     * call, so we MUST start by reading at that position — not by
     * advancing first.
     *
     * Earlier the demo used `flexGetNextByType` (advance-then-read)
     * with a NULL-resume special case.  When the follower set
     * resume = flexHead(entry), the demo's else-branch fired and
     * skipped slot 0 (idx), reading slot 1 (term) into boxIdx,
     * slot 2 into boxTerm, etc.  Symptom: every decoded entry
     * reported `term` = the encoder's `cmd` value.  See `#450`. */
    flexEntry *current = rpc->resume ? rpc->resume : flexHead(rpc->entry);

    flexGetByType(current, &boxIdx);
    ENC_LOG("decode post-idx type=%u u=%" PRIu64, (unsigned)boxIdx.type,
            (uint64_t)boxIdx.data.u);
    current = flexNext(rpc->entry, current);
    if (!current) {
        return false;
    }

    flexGetByType(current, &boxTerm);
    ENC_LOG("decode post-term type=%u u=%" PRIu64, (unsigned)boxTerm.type,
            (uint64_t)boxTerm.data.u);
    current = flexNext(rpc->entry, current);
    if (!current) {
        return false;
    }

    flexGetByType(current, &boxCmd);
    ENC_LOG("decode post-cmd type=%u u=%" PRIu64, (unsigned)boxCmd.type,
            (uint64_t)boxCmd.data.u);
    current = flexNext(rpc->entry, current);
    if (!current) {
        return false;
    }

    flexGetByType(current, &boxEntry);
    ENC_LOG("decode post-entry type=%u len=%zu", (unsigned)boxEntry.type,
            (size_t)boxEntry.len);
    /* Advance one more so subsequent decode calls land on the
     * next entry's slot 0.  flexNext returning NULL at end-of-
     * flex is fine — we only consume it if there are more
     * entries (rpc->remaining > 0 on the next call). */
    current = flexNext(rpc->entry, current);

    rpc->remaining--;

    /* Save next position to try */
    rpc->resume = current;

    /* Every entry a leader stamped carries its leadership term, which is
     * above 0.  The one entry no leader stamped is the genesis
     * configuration: term 0 at index 1, written locally by each founder
     * and shipped to a member that starts from an empty log. */
    assert(boxTerm.data.u > 0 ||
           (boxIdx.data.u == 1 &&
            boxCmd.data.u == KRAFT_STORAGE_CMD_CONFIG_GENESIS));
    assert(boxIdx.data.u > 0);

    if (idx) {
        *idx = boxIdx.data.u;
    }
    if (term) {
        *term = boxTerm.data.u;
    }
    /* The payload slot is written EXACT, so it reads back as bytes; read
     * through databoxBytes, which names the box's bytes in either of its
     * forms, never through a union member a form does not use.  A slot that
     * is not bytes carries no payload. */
    const bool entryIsBytes = DATABOX_IS_BYTES(&boxEntry);
    if (len) {
        *len = entryIsBytes ? boxEntry.len : 0;
    }
    if (entry) {
        *entry = entryIsBytes ? (uint8_t *)databoxBytes(&boxEntry) : NULL;
    }

    /* Also, all our commands are > 0 */
    assert(boxCmd.data.u > 0);
    if (originalCmd) {
        *originalCmd = boxCmd.data.u;
    }

    return true;
}

void entryCoderFree(kraftRpc *rpc) {
    flexFree(rpc->entry);
}
