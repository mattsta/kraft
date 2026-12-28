#ifndef KRAFT_SNAPSHOT_H
#define KRAFT_SNAPSHOT_H

#include <stdatomic.h> /* CAS-claimed lifecycle state (see manager) */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Kraft Snapshot Payload Manager
 * ========================================
 * The BYTES of an install (Raft §7), held per state.  The sending
 * embedder produces its payload itself and states it in a
 * kraftSnapshotMeta, with the streaming digest (kraftSnapshotDigest) over
 * the bytes.  The receiver hands every arriving chunk to kraft's chunk
 * entry (rpc.h), which assembles it here: the bytes go to a SINK the
 * embedder supplies (its spool), in order, and are folded in order into a
 * running digest; no buffer of the payload's size exists.  The last chunk
 * proves the digest and hands ONE INSTALL_SNAPSHOT frame to
 * kraftRpcProcess, which owns the protocol from there (rpc.c, the install
 * section).
 *
 * The bound itself — what a log no longer holds and the configuration at
 * it — is not this manager's: it is the state's snapshot bound
 * (kraftSnapshotBound, kraft.h), one durable record with a SEAT or CUT
 * shape.  The prefix truncation is kraftStateTruncateBefore (rpc.h).
 *
 * The manager's `state` word is also the receiver's INSTALLING LEVEL:
 * KRAFT_SNAPSHOT_APPLYING stands from the moment kraft hands a verified
 * payload to the embedder's install hook until the install completes or
 * is refused, and the follower's AppendEntries gate reads it.
 */

/* Forward declarations */
struct kraftState;
struct kraftNode;

/* =========================================================================
 * Snapshot Types
 * ========================================================================= */

/* Snapshot format: a payload is the whole state at its covered index. */
typedef enum kraftSnapshotFormat {
    KRAFT_SNAPSHOT_FULL = 1 /* Full state snapshot */
} kraftSnapshotFormat;

/* Snapshot manager state: the receiver's assembly and install levels. */
typedef enum kraftSnapshotState {
    KRAFT_SNAPSHOT_IDLE = 0,   /* No install in assembly */
    KRAFT_SNAPSHOT_INSTALLING, /* Follower receiving an install's chunks */
    KRAFT_SNAPSHOT_FAILED,     /* The assembled payload failed its checksum */
    /* THE INSTALLING LEVEL: a verified payload is being installed, from
     * kraft's call of the receiver's install hook to the frontier raise
     * (or the refusal).  Entered and left only by rpc.c's install
     * section; while it stands no new install claims the manager and the
     * follower answers NOT-APPENDED to any AppendEntries above its bound. */
    KRAFT_SNAPSHOT_APPLYING
} kraftSnapshotState;

/* Snapshot metadata */
typedef struct kraftSnapshotMeta {
    uint64_t snapshotId;        /* Unique snapshot identifier */
    uint64_t lastIncludedIndex; /* Last log index in snapshot */
    uint64_t lastIncludedTerm;  /* Term of last log index */
    uint64_t sizeBytes;         /* Snapshot size in bytes */
    uint32_t chunkCount;        /* Number of chunks (for streaming) */
    kraftSnapshotFormat format; /* Snapshot format */
    uint8_t checksum[32];       /* SHA-256 checksum */
} kraftSnapshotMeta;

/* Snapshot chunk for streaming transfer */
typedef struct kraftSnapshotChunk {
    uint64_t snapshotId;  /* Parent snapshot ID */
    uint32_t chunkIndex;  /* Chunk sequence number */
    uint32_t totalChunks; /* Total chunks in snapshot */
    uint64_t offset;      /* Byte offset in snapshot */
    uint32_t length;      /* Chunk data length */
    uint8_t *data;        /* Chunk data (caller owns) */
    bool isLast;          /* True if this is the final chunk */
} kraftSnapshotChunk;

/* =========================================================================
 * Configuration
 * ========================================================================= */

/* Snapshot configuration: the chunk size payloads are shipped in (never 0
 * on an initialised manager).  Nothing in this library
 * takes a snapshot on its own: the embedder decides when a payload is
 * produced (its bounded-log cut and its install job), so the manager
 * carries no trigger policy, no thresholds and no retention of its own. */
typedef struct kraftSnapshotConfig {
    uint32_t chunkSizeBytes;
} kraftSnapshotConfig;

/* Default configuration values */
#define KRAFT_SNAPSHOT_DEFAULT_CHUNK_SIZE (1 * 1024 * 1024) /* 1 MB */

/* =========================================================================
 * The streaming digest, the sink and the reader
 * ========================================================================= */

/* SHA-256 as a running state: Init, any number of Updates, Final.  The
 * digest kraftSnapshotMeta.checksum declares is this one over the payload's
 * bytes in order: the sending embedder folds them as it writes its spool,
 * and the assembly folds each byte once as it is written to the sink.  Any
 * split of the bytes into Updates gives the value of one pass.  Final
 * consumes the state it is given; a caller that folds on finishes a copy. */
typedef struct kraftSnapshotDigest {
    uint32_t state[8];
    uint64_t totalLen;
    uint8_t buf[64];
    size_t bufLen;
} kraftSnapshotDigest;

void kraftSnapshotDigestInit(kraftSnapshotDigest *d);
void kraftSnapshotDigestUpdate(kraftSnapshotDigest *d, const uint8_t *data,
                               size_t len);
void kraftSnapshotDigestFinal(kraftSnapshotDigest *d, uint8_t out[32]);

/* WHERE AN ASSEMBLY'S BYTES GO: the embedder's storage for one install in
 * assembly (a spool file; memory in a test), handed to
 * kraftSnapshotInstallBegin.
 *
 *   write   — `len` bytes at `offset`; the assembly writes each byte once,
 *             in order (offset is always the extent so far).  False means
 *             the bytes are not held: the extent does not move.
 *   read    — `len` bytes at `offset` back, of bytes written; used by the
 *             install hook's reader.
 *   discard — the storage released.  Called exactly once for every sink
 *             handed to Begin: at once when Begin does not start a new
 *             assembly with it, otherwise at that assembly's end (abort, a
 *             failed digest, the install's lowering, the manager's free).
 *
 * A SINK HANDED TO BEGIN IS THE MANAGER'S FROM THAT CALL, whatever Begin
 * answers: the caller never discards it.  Threading: the state's owner for
 * write and discard; `read` may be called by the embedder's install worker
 * through the reader until the install is lowered. */
typedef struct kraftSnapshotSink {
    void *ctx;
    bool (*write)(void *ctx, uint64_t offset, const uint8_t *data, size_t len);
    bool (*read)(void *ctx, uint64_t offset, uint8_t *out, size_t len);
    void (*discard)(void *ctx);
} kraftSnapshotSink;

/* WHAT THE INSTALL HOOK READS: the verified payload, `sizeBytes` long, read
 * at any offset through the assembly's sink.  Valid from the hook's call
 * until the install is lowered (its completion or its refusal), which
 * discards the sink. */
typedef struct kraftSnapshotReader {
    void *ctx;
    bool (*read)(void *ctx, uint64_t offset, uint8_t *out, size_t len);
    uint64_t sizeBytes;
} kraftSnapshotReader;

/* =========================================================================
 * Snapshot Manager
 * ========================================================================= */

typedef struct kraftSnapshotManager {
    kraftSnapshotConfig config; /* Configuration */

    /* Current manager state.
     *
     * LIFECYCLE CLAIM CONTRACT: `state` is the manager's ownership
     * word.  kraftSnapshotInstallBegin claims into INSTALLING via
     * compare-exchange, and a LOSER refuses (false) instead of mutating
     * a sink another claim owns.  Sink/extent/digest/meta fields are
     * mutated only by the current claim holder; Finish's FAILED and Abort's
     * IDLE are owner stores.  APPLYING is entered and left by rpc.c's install
     * section alone (on the state's owner, kraft.h `ownerId`), and no
     * claim breaks it.
     *
     * `installVerified` is true exactly while an INSTALLING payload has
     * passed its checksum (kraftSnapshotInstallFinish) and has not yet
     * been handed to the install hook: the one condition under which an
     * INSTALL_SNAPSHOT frame may be acted on. */
    _Atomic kraftSnapshotState state;  /* Current operation state */
    kraftSnapshotMeta currentSnapshot; /* Metadata of current/last snapshot */
    /* THE ASSEMBLY: the sink the claim took (`sinkStanding` true exactly
     * while the manager owns one), the EXTENT (the sink holds bytes
     * [0, extent) of the install, written in order) and the running digest
     * of exactly those bytes. */
    kraftSnapshotSink sink;
    bool sinkStanding;
    uint64_t extent;
    kraftSnapshotDigest digest;
    /* THE SAME TWO WORDS AS EVERY FRAME STATES THEM (kraftRpc.installId,
     * installExtent): the id while a sink stands (0 otherwise) and the
     * extent, written by the claim holder with release beside each change
     * and read with acquire by kraftRpcPopulate, which runs for every
     * outbound frame on whatever thread sends it. */
    _Atomic uint64_t wireInstallId;
    _Atomic uint64_t wireInstallExtent;
    bool installVerified;
    /* THE COVERED POSITION'S CHAIN DIGEST the install in assembly states
     * (kraftRpc.previousDigest of its chunks): recorded by its first chunk
     * and restated by every later one (kraftSnapshotInstallDigestNote),
     * 0 while no install is assembling.  Owned by the claim holder. */
    uint64_t installCoveredDigest;
} kraftSnapshotManager;

/* =========================================================================
 * Configuration Functions
 * ========================================================================= */

/* Get default configuration */
kraftSnapshotConfig kraftSnapshotConfigDefault(void);

/* SHA-256 of `data` into out[32] in one pass — the streaming digest's
 * Init, Update and Final over one buffer. */
void kraftSnapshotChecksum(const uint8_t *data, size_t len, uint8_t out[32]);

/* =========================================================================
 * Initialization & Lifecycle
 * ========================================================================= */

/* Initialize snapshot manager with configuration */
bool kraftSnapshotManagerInit(kraftSnapshotManager *mgr,
                              const kraftSnapshotConfig *config);

/* Free snapshot manager (a standing sink is discarded) */
void kraftSnapshotManagerFree(kraftSnapshotManager *mgr);

/* Was the manager initialised (and not freed since)? */
bool kraftSnapshotManagerIsInit(const kraftSnapshotManager *mgr);

/* Discard the standing sink, once, and zero the extent.  Called at every
 * end of an install (its lowering, or its abandonment before it rose):
 * nothing reads the payload's bytes after that.  Safe on a manager that
 * holds no sink or was never initialised. */
void kraftSnapshotInstallSinkDiscard(kraftSnapshotManager *mgr);

/* =========================================================================
 * Install Assembly (Follower)
 * ========================================================================= */

/* Begin assembling an install's payload (as follower): claims the
 * manager into INSTALLING, writing to `sink`.  A different payload already
 * INSTALLING is abandoned for this one (its sink discarded); an install
 * being APPLIED is never broken — the claim refuses, and the leader
 * re-ships after its answer.  The same payload already INSTALLING answers
 * true and keeps the sink it began with.  `sink` is the manager's from
 * this call (kraftSnapshotSink): kept by a new assembly, discarded here on
 * every other outcome; NULL is allowed for a chunk that can only continue
 * an assembly, and starts none. */
bool kraftSnapshotInstallBegin(kraftSnapshotManager *mgr,
                               const kraftSnapshotMeta *meta,
                               const kraftSnapshotSink *sink);

/* Take a received chunk of the payload being assembled.  A chunk at or
 * below the extent is a retransmit: taken (true), neither written nor
 * hashed.  One that straddles the extent writes and hashes only its bytes
 * past it.  One above the extent is a gap: refused (false).  `*out_extent`
 * (optional) is the install's extent after the call, 0 when no assembly of
 * this chunk's id stands: what the receiver answers the sender. */
bool kraftSnapshotInstallWriteChunk(kraftSnapshotManager *mgr,
                                    const kraftSnapshotChunk *chunk,
                                    uint64_t *out_extent);

/* The extent of the install `snapshotId` while it is assembling or being
 * applied here, 0 otherwise.  An extent is a statement about ONE process
 * life of ONE assembly: it is never durable. */
uint64_t kraftSnapshotInstallExtent(const kraftSnapshotManager *mgr,
                                    uint64_t snapshotId);

/* EVERY CHUNK OF ONE INSTALL RESTATES ONE COVERED DIGEST
 * (INV-A-LOG-POSITION-IS-ITS-PREFIX; kraftRpc.previousDigest): the first
 * chunk the assembly takes records `digest`, every later chunk must
 * restate it.  A chunk that states none (0) or another value ABORTS the
 * install being assembled and returns false: a payload whose chunks name
 * two positions names none, and the bound it would place could seed no
 * chain.  Call after the chunk's Begin, before its write. */
bool kraftSnapshotInstallDigestNote(kraftSnapshotManager *mgr, uint64_t digest);

/* Verify the assembled payload: the running digest's final value against
 * the checksum its metadata declares.  True leaves the manager INSTALLING
 * with `installVerified` set: ONE INSTALL_SNAPSHOT frame then goes to
 * kraftRpcProcess, which owns the install from there (the level, the hook,
 * the raise, the reply).  False marks the payload FAILED and discards its
 * sink.  Moves no kraft index. */
bool kraftSnapshotInstallFinish(kraftSnapshotManager *mgr);

/* What every frame states of the install in assembly here
 * (kraftRpc.installId, installExtent): 0 and 0 when no sink stands. */
void kraftSnapshotInstallWire(const kraftSnapshotManager *mgr, uint64_t *id,
                              uint64_t *extent);

/* The reader over the standing sink (kraftSnapshotReader), for the install
 * hook.  False when the manager holds no sink. */
bool kraftSnapshotInstallReader(const kraftSnapshotManager *mgr,
                                kraftSnapshotReader *out);

/* Abandon the payload being assembled (never one being applied); its sink
 * is discarded. */
void kraftSnapshotInstallAbort(kraftSnapshotManager *mgr);

/* =========================================================================
 * Query Functions
 * ========================================================================= */

/* Get the manager's state (the follower's AppendEntries gate reads
 * APPLYING through it). */
kraftSnapshotState kraftSnapshotGetState(const kraftSnapshotManager *mgr);

/* Does `node`, as THIS LEADER's record of it stands, need an install
 * rather than entries?  True when its next index lies at or below the
 * log's snapshot bound (the entries it needs are gone from this log), or
 * when it reported an install floor of its own (a SEAT, which entries
 * can never make a member).  Reads the bound under `logReadLock`. */
bool kraftSnapshotNodeNeedsSnapshot(struct kraftState *state,
                                    const struct kraftNode *node);

/* =========================================================================
 * THE CONFIGURATION AT A CUT (Raft §7: "the snapshot's metadata includes
 * the latest configuration in the log as of lastIncludedIndex").
 *
 * This manager's metadata carries none: the configuration is the
 * snapshot BOUND's (kraftSnapshotBound, kraft.h), which every capture
 * takes from the state's own committed prefix and every install's hook
 * states beside the covered index.  A member whose log starts above 1
 * folds its membership from that recorded configuration and then the
 * entries above it — the same fold a member replaying from 1 reaches,
 * because the recorded configuration IS that fold's value at the cut.
 * No cut is ever taken inside an open joint round, so ONE configuration
 * is always the whole membership at the bound.
 * ========================================================================= */

#endif /* KRAFT_SNAPSHOT_H */
