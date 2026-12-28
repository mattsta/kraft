#ifndef KRAFT_PROTOCOL_BINARY_H
#define KRAFT_PROTOCOL_BINARY_H

/* THE REFERENCE WIRE CODEC for kraftRpc frames between processes.
 *
 * kraft defines no wire format: the embedder serializes each outgoing
 * kraftRpc through internals.protocol.encodeRpc and parses received bytes
 * through internals.protocol.populateRpcFromClient.  This codec is a
 * complete, portable implementation of that pair, paired with the entry
 * coder (entryCoder.h) for the entry payload:
 *
 *   frame := u32 frameLen          (bytes after this field)
 *            u32 magic             KRAFT_PROTOCOL_BINARY_MAGIC ("KRF3")
 *            u64 x KRAFT_PROTOCOL_BINARY_FIELDS   (the scalar fields)
 *            entry bytes           (the entry flex, entryLen bytes)
 *
 * All integers are little-endian.  Every scalar field kraft writes on an
 * outgoing kraftRpc is carried exactly as kraft set it (the same fields
 * the in-process test harness copies), for every command.  `src`, `resume`
 * and `disconnectSource` are receiver-local and are not sent.
 *
 * On receive the entry payload is COPIED into a flex the decoded RPC owns:
 * the caller releases it after kraftRpcProcess with
 * internals.entry.release (entryCoderFree).  Every command's flex is
 * carried.  An APPEND_ENTRIES flex must be whole entries
 * (ENTRYCODER_SLOTS_PER_ENTRY elements each); its `remaining` is restored
 * as flexCount(entry) / ENTRYCODER_SLOTS_PER_ENTRY and `resume` is left
 * NULL, which is what entryCoderDecode expects.  Every other command's
 * flex (a forwarded read or proposal and their answers) is kept as
 * validated with `remaining` 0; its receiver reads its own fields. */

#include "../kraft.h"
#include "../protoKit.h"
#include "../rpc.h"

#define KRAFT_PROTOCOL_BINARY_MAGIC 0x3346524BU /* "KRF3", little-endian */
#define KRAFT_PROTOCOL_BINARY_FIELDS 18
#define KRAFT_PROTOCOL_BINARY_HEADER (4 + 4 + 8 * KRAFT_PROTOCOL_BINARY_FIELDS)

/* internals.protocol.encodeRpc.  *buf is released with kraftProtocolFree. */
bool kraftProtocolBinaryEncode(const kraftState *state, const kraftRpc *rpc,
                               uint8_t **buf, uint64_t *len);

/* Decode one complete frame (`frame`, `len` bytes, starting at the length
 * field) into `rpc`.  False on a malformed frame (lost framing, a flex that
 * is not well formed, or an AppendEntries flex that is not whole entries);
 * `rpc` then owns nothing. */
bool kraftProtocolBinaryDecode(kraftRpc *rpc, const uint8_t *frame,
                               uint64_t len);

/* protoKit's PDU predicate: does `buf` hold at least one complete frame? */
bool kraftProtocolBinaryFrameComplete(protoKitBuffer *buf);

/* internals.protocol.populateRpcFromClient: take one complete frame off
 * the front of node->client->buf (accumulated by protoKitProcessPacketData)
 * and decode it.  Four answers:
 *   RPC_POPULATED  the front frame decoded and was consumed.
 *   NO_RPC         no complete frame is buffered yet; nothing consumed.
 *   PARSE_ERROR    the front frame was refused for its CONTENT (a flex
 *                  that is not well formed, or an AppendEntries flex that
 *                  is not whole entries).  It was consumed and the framing
 *                  is intact: the caller goes on to the next frame.
 *   SYSTEM_ERROR   the FRAMING is lost (a bad magic, a frame too short for
 *                  the header, a header whose entry length disagrees with
 *                  the frame), or there is no buffer.  Everything buffered
 *                  was discarded, since no byte after a lost boundary can
 *                  be trusted to start a frame; the caller stops reading
 *                  this buffer until its transport delivers more. */
kraftProtocolStatus kraftProtocolBinaryPopulateRpc(kraftState *state,
                                                   kraftNode *node,
                                                   kraftRpc *rpc);

/* internals.protocol.freeRpc. */
void kraftProtocolFree(void *buf);

#endif /* KRAFT_PROTOCOL_BINARY_H */
