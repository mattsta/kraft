/* The reference wire codec for kraftRpc frames; layout and contract in
 * protocolBinary.h. */

#include "protocolBinary.h"
#include "entryCoder.h"

#include "../../deps/datakit/src/datakit.h"
#include "../../deps/datakit/src/flex.h"

#include <string.h>

/* Little-endian integer access, independent of host byte order. */
static void putU32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static void putU64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint32_t getU32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        v |= (uint32_t)p[i] << (8 * i);
    }
    return v;
}

static uint64_t getU64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

/* THE FIELD ORDER, written once for both directions.  Adding or removing
 * a scalar field means changing it here and in
 * KRAFT_PROTOCOL_BINARY_FIELDS, and moving the magic, since a peer on the
 * old layout cannot read the new frame.  The entry length is always the
 * last field. */
#define ENTRY_LEN_FIELD (KRAFT_PROTOCOL_BINARY_FIELDS - 1)

static void fieldsOut(const kraftRpc *rpc, uint64_t entryLen,
                      uint64_t f[KRAFT_PROTOCOL_BINARY_FIELDS]) {
    f[0] = (uint64_t)rpc->cmd;
    f[1] = rpc->flags;
    f[2] = rpc->runId;
    f[3] = rpc->nodeId;
    f[4] = rpc->term;
    f[5] = rpc->leaderCommit;
    f[6] = rpc->previousIndex;
    f[7] = rpc->previousTerm;
    f[8] = rpc->visibleIndex;
    f[9] = rpc->excludingEpoch.term;
    f[10] = rpc->excludingEpoch.index;
    f[11] = rpc->previousDigest;
    f[12] = rpc->lastIndex;
    f[13] = rpc->timestamp;
    f[14] = rpc->groupId;
    f[15] = rpc->installId;
    f[16] = rpc->installExtent;
    f[ENTRY_LEN_FIELD] = entryLen;
}

static void fieldsIn(kraftRpc *rpc,
                     const uint64_t f[KRAFT_PROTOCOL_BINARY_FIELDS]) {
    rpc->cmd = (kraftRpcCmd)f[0];
    rpc->flags = (uint8_t)f[1];
    rpc->runId = f[2];
    rpc->nodeId = f[3];
    rpc->term = f[4];
    rpc->leaderCommit = f[5];
    rpc->previousIndex = f[6];
    rpc->previousTerm = f[7];
    rpc->visibleIndex = f[8];
    rpc->excludingEpoch.term = f[9];
    rpc->excludingEpoch.index = f[10];
    rpc->previousDigest = f[11];
    rpc->lastIndex = f[12];
    rpc->timestamp = f[13];
    rpc->groupId = f[14];
    rpc->installId = f[15];
    rpc->installExtent = f[16];
}

bool kraftProtocolBinaryEncode(const kraftState *state, const kraftRpc *rpc,
                               uint8_t **buf, uint64_t *len) {
    (void)state;
    if (!rpc || !buf || !len) {
        return false;
    }
    const uint64_t entryLen = rpc->entry ? flexBytes(rpc->entry) : 0;
    const uint64_t total = KRAFT_PROTOCOL_BINARY_HEADER + entryLen;
    if (total - 4 > UINT32_MAX) {
        return false; /* frame length must fit the u32 length field */
    }
    uint8_t *out = zmalloc(total);
    uint64_t f[KRAFT_PROTOCOL_BINARY_FIELDS];
    fieldsOut(rpc, entryLen, f);
    putU32(out, (uint32_t)(total - 4));
    putU32(out + 4, KRAFT_PROTOCOL_BINARY_MAGIC);
    for (int i = 0; i < KRAFT_PROTOCOL_BINARY_FIELDS; i++) {
        putU64(out + 8 + 8 * i, f[i]);
    }
    if (entryLen) {
        memcpy(out + KRAFT_PROTOCOL_BINARY_HEADER, rpc->entry, entryLen);
    }
    *buf = out;
    *len = total;
    return true;
}

/* What one frame decoded to. */
typedef enum frameVerdict {
    FRAME_DECODED,
    /* The frame is whole and its framing intact, but its content is
     * refused: an entry flex that is not well formed, or an AppendEntries
     * whose flex is not whole entries.  The frames behind it are intact. */
    FRAME_CONTENT_REFUSED,
    /* The framing is lost: a bad magic, a frame too short for the header,
     * or a header whose entry length disagrees with the frame.  No byte
     * after it can be trusted to start a frame. */
    FRAME_FRAMING_LOST
} frameVerdict;

static frameVerdict decodeFrame(kraftRpc *rpc, const uint8_t *frame,
                                uint64_t len) {
    if (len < KRAFT_PROTOCOL_BINARY_HEADER ||
        (uint64_t)getU32(frame) + 4 != len ||
        getU32(frame + 4) != KRAFT_PROTOCOL_BINARY_MAGIC) {
        return FRAME_FRAMING_LOST;
    }
    uint64_t f[KRAFT_PROTOCOL_BINARY_FIELDS];
    for (int i = 0; i < KRAFT_PROTOCOL_BINARY_FIELDS; i++) {
        f[i] = getU64(frame + 8 + 8 * i);
    }
    const uint64_t entryLen = f[ENTRY_LEN_FIELD];
    if (entryLen != len - KRAFT_PROTOCOL_BINARY_HEADER) {
        return FRAME_FRAMING_LOST;
    }

    memset(rpc, 0, sizeof(*rpc));
    fieldsIn(rpc, f);
    if (entryLen) {
        const uint8_t *bytes = frame + KRAFT_PROTOCOL_BINARY_HEADER;
        /* The payload came off the network: prove it is a well-formed
         * flex before anything walks it. */
        if (!flexValidateBufferDeep(bytes, entryLen)) {
            return FRAME_CONTENT_REFUSED;
        }
        flex *entry = zmalloc(entryLen);
        memcpy(entry, bytes, entryLen);
        const size_t slots = flexCount(entry);
        /* THE ENTRY ARITY IS APPEND_ENTRIES' ALONE.  Only AppendEntries
         * carries entry-coded records, walked by entry.decode on receive
         * (rpcFollower.c) ENTRYCODER_SLOTS_PER_ENTRY elements at a time, so
         * only its flex must be whole entries, and only its `remaining`
         * counts them.  Every other command's flex is kraft's own frame
         * (a forwarded read's request id, its five-field answer, a
         * forwarded proposal and its answer), read field by field by its
         * receiver, which tests its own shape: kept as validated, with
         * `remaining` 0. */
        size_t entries = 0;
        if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES) {
            if (slots % ENTRYCODER_SLOTS_PER_ENTRY != 0) {
                zfree(entry);
                return FRAME_CONTENT_REFUSED;
            }
            entries = slots / ENTRYCODER_SLOTS_PER_ENTRY;
        }
        rpc->entry = entry;
        rpc->len = entryLen;
        rpc->remaining = entries;
        rpc->resume = NULL;
    }
    return FRAME_DECODED;
}

bool kraftProtocolBinaryDecode(kraftRpc *rpc, const uint8_t *frame,
                               uint64_t len) {
    if (!rpc || !frame) {
        return false;
    }
    return decodeFrame(rpc, frame, len) == FRAME_DECODED;
}

bool kraftProtocolBinaryFrameComplete(protoKitBuffer *buf) {
    if (!buf || !buf->buf || buf->used < 4) {
        return false;
    }
    return buf->used >= (size_t)getU32((const uint8_t *)buf->buf) + 4;
}

kraftProtocolStatus kraftProtocolBinaryPopulateRpc(kraftState *state,
                                                   kraftNode *node,
                                                   kraftRpc *rpc) {
    (void)state;
    if (!node || !rpc || !node->client) {
        /* No buffer to take a frame from: no call can make progress. */
        return KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR;
    }
    protoKitBuffer *buf = &node->client->buf;
    /* A bad magic is read as soon as the frame's first eight bytes are
     * here: its length field is garbage too, and a frame of that length
     * might never complete. */
    if (buf->buf && buf->used >= 8 &&
        getU32((const uint8_t *)buf->buf + 4) != KRAFT_PROTOCOL_BINARY_MAGIC) {
        buf->used = 0;
        return KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR;
    }
    if (!kraftProtocolBinaryFrameComplete(buf)) {
        return KRAFT_PROTOCOL_STATUS_NO_RPC;
    }
    const uint64_t frameLen = (uint64_t)getU32((const uint8_t *)buf->buf) + 4;
    const frameVerdict verdict =
        decodeFrame(rpc, (const uint8_t *)buf->buf, frameLen);

    if (verdict == FRAME_FRAMING_LOST) {
        /* Nothing buffered after a lost frame boundary can be trusted to
         * start a frame: discard it all. */
        buf->used = 0;
        return KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR;
    }

    /* Consume the frame whether or not its content was accepted: a refused
     * frame is reported once, never re-read, and the next frame starts
     * right after it. */
    buf->used -= frameLen;
    if (buf->used > 0) {
        memmove(buf->buf, (uint8_t *)buf->buf + frameLen, buf->used);
    }
    return verdict == FRAME_DECODED ? KRAFT_PROTOCOL_STATUS_RPC_POPULATED
                                    : KRAFT_PROTOCOL_STATUS_PARSE_ERROR;
}

void kraftProtocolFree(void *buf) {
    zfree(buf);
}
