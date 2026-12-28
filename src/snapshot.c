#include "snapshot.h"
#include "kraft.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Internal Helpers
 * ========================================================================= */

/* SHA-256 (FIPS 180-4), self-contained.
 *
 * The meta struct declares `checksum[32]` as SHA-256 and this file is
 * BOTH ends of the contract (the streaming digest for the sender and for
 * the assembly, kraftSnapshotDigest in snapshot.h; verification at
 * install), so the declaration is true rather than a
 * 32-byte XOR fold wearing its name.  An XOR fold is order-blind and
 * collision-trivial — any transposition of 32-byte-aligned blocks, or
 * any pair of cancelling bit flips, verified clean; for the artifact
 * that transfers a lagging replica's ENTIRE state, that is not an
 * integrity check.  Scope stated honestly: this detects CORRUPTION;
 * tamper-resistance is the transport-security umbrella's concern, not
 * a checksum's. */
static const uint32_t kraftSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t kraftSha256Rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static void kraftSha256Block(kraftSnapshotDigest *c, const uint8_t p[64]) {
    uint32_t w[64];
    for (size_t i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (size_t i = 16; i < 64; i++) {
        const uint32_t s0 = kraftSha256Rotr(w[i - 15], 7) ^
                            kraftSha256Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = kraftSha256Rotr(w[i - 2], 17) ^
                            kraftSha256Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->state[0], b = c->state[1], cc = c->state[2],
             d = c->state[3], e = c->state[4], f = c->state[5], g = c->state[6],
             h = c->state[7];
    for (size_t i = 0; i < 64; i++) {
        const uint32_t S1 = kraftSha256Rotr(e, 6) ^ kraftSha256Rotr(e, 11) ^
                            kraftSha256Rotr(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + S1 + ch + kraftSha256K[i] + w[i];
        const uint32_t S0 = kraftSha256Rotr(a, 2) ^ kraftSha256Rotr(a, 13) ^
                            kraftSha256Rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c->state[0] += a;
    c->state[1] += b;
    c->state[2] += cc;
    c->state[3] += d;
    c->state[4] += e;
    c->state[5] += f;
    c->state[6] += g;
    c->state[7] += h;
}

void kraftSnapshotDigestInit(kraftSnapshotDigest *c) {
    c->state[0] = 0x6a09e667;
    c->state[1] = 0xbb67ae85;
    c->state[2] = 0x3c6ef372;
    c->state[3] = 0xa54ff53a;
    c->state[4] = 0x510e527f;
    c->state[5] = 0x9b05688c;
    c->state[6] = 0x1f83d9ab;
    c->state[7] = 0x5be0cd19;
    c->totalLen = 0;
    c->bufLen = 0;
}

void kraftSnapshotDigestUpdate(kraftSnapshotDigest *c, const uint8_t *data,
                               size_t len) {
    c->totalLen += (uint64_t)len;
    while (len > 0) {
        if (c->bufLen == 0 && len >= 64) {
            kraftSha256Block(c, data);
            data += 64;
            len -= 64;
            continue;
        }
        const size_t take = (64 - c->bufLen) < len ? (64 - c->bufLen) : len;
        memcpy(c->buf + c->bufLen, data, take);
        c->bufLen += take;
        data += take;
        len -= take;
        if (c->bufLen == 64) {
            kraftSha256Block(c, c->buf);
            c->bufLen = 0;
        }
    }
}

void kraftSnapshotDigestFinal(kraftSnapshotDigest *c, uint8_t out[32]) {
    const uint64_t bitLen = c->totalLen * 8ULL;
    const uint8_t pad = 0x80;
    kraftSnapshotDigestUpdate(c, &pad, 1);
    const uint8_t zero = 0;
    /* totalLen mutates as padding is fed; the loop condition reads the
     * BUFFER fill instead, which is the actual block-boundary truth. */
    while (c->bufLen != 56) {
        kraftSnapshotDigestUpdate(c, &zero, 1);
    }
    uint8_t lenBytes[8];
    for (size_t i = 0; i < 8; i++) {
        lenBytes[i] = (uint8_t)(bitLen >> (56 - 8 * i));
    }
    kraftSnapshotDigestUpdate(c, lenBytes, 8);
    for (size_t i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->state[i]);
    }
}

void kraftSnapshotChecksum(const uint8_t *data, size_t len, uint8_t out[32]) {
    kraftSnapshotDigest c;
    kraftSnapshotDigestInit(&c);
    kraftSnapshotDigestUpdate(&c, data, len);
    kraftSnapshotDigestFinal(&c, out);
}

/* =========================================================================
 * Configuration
 * ========================================================================= */

kraftSnapshotConfig kraftSnapshotConfigDefault(void) {
    return (kraftSnapshotConfig){.chunkSizeBytes =
                                     KRAFT_SNAPSHOT_DEFAULT_CHUNK_SIZE};
}

/* =========================================================================
 * Initialization & Lifecycle
 * ========================================================================= */

bool kraftSnapshotManagerInit(kraftSnapshotManager *mgr,
                              const kraftSnapshotConfig *config) {
    memset(mgr, 0, sizeof(*mgr));

    if (config) {
        mgr->config = *config;
    } else {
        mgr->config = kraftSnapshotConfigDefault();
    }
    /* Never zero once initialised: the chunk size is also the manager's
     * "was initialised" word (kraftSnapshotManagerIsInit). */
    if (mgr->config.chunkSizeBytes == 0) {
        mgr->config.chunkSizeBytes = KRAFT_SNAPSHOT_DEFAULT_CHUNK_SIZE;
    }

    mgr->state = KRAFT_SNAPSHOT_IDLE;

    return true;
}

bool kraftSnapshotManagerIsInit(const kraftSnapshotManager *mgr) {
    return mgr->config.chunkSizeBytes != 0;
}

void kraftSnapshotManagerFree(kraftSnapshotManager *mgr) {
    kraftSnapshotInstallSinkDiscard(mgr);
    memset(mgr, 0, sizeof(*mgr));
}

/* A sink this manager does not keep is discarded by it: a sink handed to
 * Begin is the manager's from that call, whatever Begin answers. */
static void snapshotSinkDrop_(const kraftSnapshotSink *sink) {
    if (sink && sink->discard) {
        sink->discard(sink->ctx);
    }
}

/* THE ASSEMBLY'S BYTES GIVEN BACK.  An install's bytes are scratch from
 * its first chunk to its end: the chunks write them to the sink, the
 * running digest folds them, the embedder's apply reads them through the
 * reader, and nothing reads them once the install has ended (lowered, or
 * abandoned before it rose).  So every end discards the sink, exactly
 * once: the standing word is cleared before the embedder's discard runs,
 * and a manager that holds no sink (never initialised, or already ended)
 * gives nothing back. */
/* The two words every frame states, published beside each change. */
static void snapshotWirePublish_(kraftSnapshotManager *mgr, const uint64_t id,
                                 const uint64_t extent) {
    atomic_store_explicit(&mgr->wireInstallExtent, extent,
                          memory_order_release);
    atomic_store_explicit(&mgr->wireInstallId, id, memory_order_release);
}

void kraftSnapshotInstallWire(const kraftSnapshotManager *mgr, uint64_t *id,
                              uint64_t *extent) {
    kraftSnapshotManager *const m = (kraftSnapshotManager *)mgr;
    *id = atomic_load_explicit(&m->wireInstallId, memory_order_acquire);
    *extent =
        *id ? atomic_load_explicit(&m->wireInstallExtent, memory_order_acquire)
            : 0;
}

void kraftSnapshotInstallSinkDiscard(kraftSnapshotManager *mgr) {
    mgr->extent = 0;
    snapshotWirePublish_(mgr, 0, 0);
    if (!mgr->sinkStanding) {
        return;
    }
    const kraftSnapshotSink sink = mgr->sink;
    mgr->sinkStanding = false;
    mgr->sink = (kraftSnapshotSink){0};
    snapshotSinkDrop_(&sink);
}

/* =========================================================================
 * Install Assembly (Follower)
 * ========================================================================= */

bool kraftSnapshotInstallBegin(kraftSnapshotManager *mgr,
                               const kraftSnapshotMeta *meta,
                               const kraftSnapshotSink *sink) {
    kraftSnapshotState st =
        atomic_load_explicit(&mgr->state, memory_order_acquire);
    if (st == KRAFT_SNAPSHOT_APPLYING) {
        /* AN INSTALL IS BEING APPLIED: its store work is in flight under
         * the embedder's hook, reading the standing sink, and abandoning
         * that sink under it would strand the work with no completion.
         * The sending leader holds this peer's one repair slot until the
         * applied install answers, so a refusal here costs a re-ship at
         * most. */
        snapshotSinkDrop_(sink);
        return false;
    }
    if (st == KRAFT_SNAPSHOT_INSTALLING) {
        /* Already installing - check if same snapshot.  Installs are
         * single-threaded among themselves (one receive path), so
         * this arm is owner-recursive, not a cross-thread claim. */
        if (mgr->currentSnapshot.snapshotId == meta->snapshotId) {
            /* Continue the assembly on the sink it began with. */
            snapshotSinkDrop_(sink);
            return true;
        }
        /* Different snapshot - abort current and start new */
        kraftSnapshotInstallAbort(mgr);
        st = KRAFT_SNAPSHOT_IDLE;
    }

    /* A NEW ASSEMBLY OWES A WHOLE SINK: somewhere to write its bytes and
     * a way to read them back.  Without one nothing is claimed. */
    if (!sink || !sink->write || !sink->read) {
        snapshotSinkDrop_(sink);
        return false;
    }

    /* Claim (IDLE / FAILED -> INSTALLING) via CAS so a concurrent Begin
     * on another thread cannot also claim. */
    if (!atomic_compare_exchange_strong_explicit(
            &mgr->state, &st, KRAFT_SNAPSHOT_INSTALLING, memory_order_acq_rel,
            memory_order_acquire)) {
        snapshotSinkDrop_(sink);
        return false; /* Raced a claim; leader will resend */
    }

    /* The claim's own sink, extent and digest (single owner from the claim
     * on).  A FAILED or aborted assembly discarded its sink at that end. */
    kraftSnapshotInstallSinkDiscard(mgr);
    mgr->sink = *sink;
    mgr->sinkStanding = true;
    kraftSnapshotDigestInit(&mgr->digest);
    mgr->installVerified = false;
    /* A fresh claim states no covered digest until its first chunk's. */
    mgr->installCoveredDigest = 0;

    /* Copy metadata */
    mgr->currentSnapshot = *meta;
    snapshotWirePublish_(mgr, meta->snapshotId, 0);

    return true;
}

bool kraftSnapshotInstallDigestNote(kraftSnapshotManager *mgr,
                                    const uint64_t digest) {
    if (mgr->state != KRAFT_SNAPSHOT_INSTALLING) {
        return false;
    }
    if (digest != 0 && (mgr->installCoveredDigest == 0 ||
                        mgr->installCoveredDigest == digest)) {
        mgr->installCoveredDigest = digest;
        return true;
    }
    kraftSnapshotInstallAbort(mgr);
    return false;
}

uint64_t kraftSnapshotInstallExtent(const kraftSnapshotManager *mgr,
                                    const uint64_t snapshotId) {
    const kraftSnapshotState st = atomic_load_explicit(
        &((kraftSnapshotManager *)mgr)->state, memory_order_acquire);
    if ((st != KRAFT_SNAPSHOT_INSTALLING && st != KRAFT_SNAPSHOT_APPLYING) ||
        mgr->currentSnapshot.snapshotId != snapshotId) {
        return 0;
    }
    return mgr->extent;
}

bool kraftSnapshotInstallWriteChunk(kraftSnapshotManager *mgr,
                                    const kraftSnapshotChunk *chunk,
                                    uint64_t *out_extent) {
    if (out_extent) {
        *out_extent = kraftSnapshotInstallExtent(mgr, chunk->snapshotId);
    }
    if (mgr->state != KRAFT_SNAPSHOT_INSTALLING) {
        return false;
    }

    if (chunk->snapshotId != mgr->currentSnapshot.snapshotId) {
        return false;
    }

    /* THE EXTENT IS THE WIRE CONTRACT: the sink holds bytes [0, extent) of
     * this install, written in order and folded in order into its running
     * digest, and nothing else.
     *
     * §7 defines an InstallSnapshot chunk by its byte OFFSET into one
     * snapshot file, and a leader sends those offsets sequentially.  A
     * chunk landing ABOVE the extent is therefore not a legal
     * continuation: it is a gap, and it is refused with the extent
     * answered, so the sender resumes from there.
     *
     * A chunk at or BELOW the extent is a retransmit of bytes this
     * install already holds, and bytes under one id never change: it is
     * taken, and it is neither written nor hashed again, so a duplicate
     * that arrives late (after the digest was verified, too) changes
     * nothing.  A chunk that straddles the extent contributes only its
     * bytes past it. */
    if (chunk->offset > mgr->extent) {
        return false;
    }
    const uint64_t end = chunk->offset + (uint64_t)chunk->length;
    if (end <= mgr->extent) {
        return true;
    }
    const uint64_t held = mgr->extent - chunk->offset;
    const uint8_t *const fresh = chunk->data + held;
    const size_t freshLen = (size_t)(end - mgr->extent);
    if (!mgr->sink.write(mgr->sink.ctx, mgr->extent, fresh, freshLen)) {
        /* The sink took nothing it can vouch for: the extent stands, and
         * the sender's resume from it writes these bytes again. */
        return false;
    }
    kraftSnapshotDigestUpdate(&mgr->digest, fresh, freshLen);
    mgr->extent = end;
    snapshotWirePublish_(mgr, mgr->currentSnapshot.snapshotId, end);
    if (out_extent) {
        *out_extent = end;
    }

    /* New bytes, so any earlier verification no longer names them. */
    mgr->installVerified = false;

    return true;
}

bool kraftSnapshotInstallFinish(kraftSnapshotManager *mgr) {
    if (mgr->state != KRAFT_SNAPSHOT_INSTALLING) {
        return false;
    }

    /* The digest of exactly the bytes the sink holds, finished on a copy:
     * the running state stays the fold of [0, extent). */
    kraftSnapshotDigest finished = mgr->digest;
    uint8_t checksum[32];
    kraftSnapshotDigestFinal(&finished, checksum);
    if (memcmp(checksum, mgr->currentSnapshot.checksum, 32) != 0) {
        mgr->installVerified = false;
        mgr->state = KRAFT_SNAPSHOT_FAILED;
        kraftSnapshotInstallSinkDiscard(mgr);
        return false;
    }

    /* WHAT THIS VERIFIES IS THE TRANSFER: complete, and checksum-proven
     * intact.  NO INDEX MOVES here.  The payload stays INSTALLING with
     * its verification recorded, and ONE INSTALL_SNAPSHOT frame goes to
     * kraftRpcProcess, whose install section gates the frame's term and
     * leader, raises the installing level (APPLYING), runs the embedder's
     * install hook and, once the store holds the payload, makes the CUT
     * bound durable and raises the frontiers to the covered index. */
    mgr->installVerified = true;
    return true;
}

bool kraftSnapshotInstallReader(const kraftSnapshotManager *mgr,
                                kraftSnapshotReader *out) {
    if (!mgr->sinkStanding) {
        return false;
    }
    *out = (kraftSnapshotReader){
        .ctx = mgr->sink.ctx, .read = mgr->sink.read, .sizeBytes = mgr->extent};
    return true;
}

void kraftSnapshotInstallAbort(kraftSnapshotManager *mgr) {
    if (mgr->state == KRAFT_SNAPSHOT_INSTALLING) {
        mgr->state = KRAFT_SNAPSHOT_IDLE;
        kraftSnapshotInstallSinkDiscard(mgr);
        mgr->installVerified = false;
        mgr->installCoveredDigest = 0;
    }
}

/* =========================================================================
 * Query Functions
 * ========================================================================= */

kraftSnapshotState kraftSnapshotGetState(const kraftSnapshotManager *mgr) {
    return mgr->state;
}

bool kraftSnapshotNodeNeedsSnapshot(struct kraftState *state,
                                    const struct kraftNode *node) {
    if (!state || !node) {
        return false;
    }
    kraftNode *n = (kraftNode *)node;
    /* The peer's own report first: an install floor (a SEAT's bound, or a
     * committed conflict's divergence index) is never repaired by
     * entries, whatever this log still holds. */
    if (n->consensus.leaderData.installFloor != 0) {
        return true;
    }
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    /* The entries a peer needs start at its next index; this log holds
     * nothing at or below its bound (its first index is DERIVED as
     * bound + 1), so a next index there can only be met by an install. */
    return bound != 0 && (kraftRpcUniqueIndex)atomic_load_explicit(
                             &n->consensus.leaderData.nextIndex,
                             memory_order_relaxed) <= bound;
}
