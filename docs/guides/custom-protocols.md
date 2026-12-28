# Custom Protocols

kraft defines what a message means (`kraftRpc`, see the
[Message Reference](../reference/messages.md)). It does not define what a
message looks like on the wire. An embedder supplies that through two
codecs installed on each `kraftState`:

- **The frame codec**, `internals.protocol`. It turns a whole `kraftRpc`
  into bytes for the transport, and turns bytes from a peer back into a
  `kraftRpc`.
- **The entry codec**, `internals.entry`. It packs log entries into
  `rpc->entry` (a datakit `flex`) on the leader and unpacks them on the
  follower.

`src/protoKit.h` is a small helper for accumulating a byte stream into
complete PDUs before the frame codec parses them.

Working examples in the tree:

- `src/demo/entryCoder.c` is the production entry codec (CMake object
  target `kraft-demo-impl`), and it is unit-tested in `src/kraftTestRunner.c`.
- `src/loopy-demo/loopyServer.c` (kraft-loopy) wires a frame codec, its own
  entry codec, and protoKit.

For wiring every other hook (transport, timers, persistence, apply), see
[Embedding kraft](embedding.md).

## How kraft uses the hooks

### Sending

Every outbound frame goes through one send routine in `src/rpc.c`:

1. If any of `protocol.encodeRpc`, `rpc.sendRpc` or `protocol.freeRpc` is
   not installed, the frame is not sent. The miss is counted in
   `kraftRpcEncodeFailedTotal()`.
2. kraft calls `encodeRpc(state, rpc, &buf, &len)`. If it returns false, the
   frame is not sent and the failure is counted the same way.
3. kraft calls `sendRpc(state, rpc, buf, len, node)`, then
   `freeRpc(buf)` regardless of the send result.

### Receiving

kraft never calls `populateRpcFromClient` itself. The embedder's receive
loop calls it, then:

1. sets `rpc->src` to the sending `kraftNode`, or `NULL` when the receiving
   state holds no object for the sender,
2. drops the frame if `rpc->src` is `NULL` and `kraftRpcCmdSenderNeed(rpc->cmd)`
   is `KRAFT_RPC_SENDER_NEEDS_RECORD`; when it is
   `KRAFT_RPC_SENDER_NEEDS_ADDRESS` (a request kraft answers to its sender),
   adopts an object for the sender into the known-peers table
   (`kraftStateKnownPeerAdopt`) before dispatch; when it is
   `KRAFT_RPC_SENDER_NEEDS_NOTHING` (a one-way frame), leaves `rpc->src`
   `NULL` and adopts nothing,
3. passes the frame to `kraftRpcProcess` on the state's owner. A `GOAWAY`
   is advisory and needs no special handling. Connection admission,
   including refusing a frame from another `clusterId`, is the transport's:
   kraft carries no handshake,
4. frees `rpc->entry` after `kraftRpcProcess` returns: kraft reads it during
   the call and copies what it keeps.

### Entries

| Hook               | Called by kraft when                                                                                                                                |
| ------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------- |
| `entry.encode`     | A single entry is minted (`kraftSubmit`, the election no-op, joint-consensus entries).                                                              |
| `entry.encodeBulk` | A batch is built by the custom-submit path (`kraftRpcLeaderSendRpcCustomV2` and `kraftRpcLeaderSendRpcCustomV2Ex`).                                 |
| `entry.decode`     | A follower processes an AppendEntries. kraft sets `rpc->resume = flexHead(rpc->entry)` first, then calls `decode` in a loop until it returns false. |
| `entry.release`    | kraft is done with an `rpc` it built itself. Called only when `rpc->entry` is non-`NULL`.                                                           |

If a codec hook is missing, kraft refuses rather than crashing:

- A missing `encode` or `encodeBulk` refuses the submit with
  `KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED`. No index is minted.
- A missing `decode` refuses the AppendEntries with no reply. This is
  counted in `kraftFollowerAppendRefusedSilentTotal()`.

## The hooks

Install them on `state->internals` after `kraftStateInit*` returns and before
the state is published to other threads or attached to a multi-raft group.

### Frame codec (`internals.protocol`)

```c
bool (*encodeRpc)(const struct kraftState *state, const struct kraftRpc *rpc,
                  uint8_t **buf, uint64_t *len);
void (*freeRpc)(void *buf);
kraftProtocolStatus (*populateRpcFromClient)(struct kraftState *state,
                                             struct kraftNode *node,
                                             struct kraftRpc *rpc);
```

- **`encodeRpc`** allocates `*buf`, writes `*len` bytes, and returns true.
  The bytes must carry every field the receiver's `kraftRpc` needs (see
  [What a frame must carry](#what-a-frame-must-carry)).
- **`freeRpc`** releases a buffer that `encodeRpc` returned.
- **`populateRpcFromClient`** parses one frame from the node's inbound
  buffer (`node->client->buf`, a `protoKitBuffer`) into `*rpc` and returns:
  - `KRAFT_PROTOCOL_STATUS_RPC_POPULATED` when it decoded a frame,
  - `KRAFT_PROTOCOL_STATUS_NO_RPC` when the buffer holds no complete frame
    yet,
  - `KRAFT_PROTOCOL_STATUS_PARSE_ERROR` or
    `KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR` on failure.

### Entry codec (`internals.entry`)

```c
bool (*encodeBulk)(struct kraftRpc *rpc, kraftTerm term,
                   kraftStorageCmd originalCmd, const size_t count,
                   const kraftRpcUniqueIndex idx[], const void *data[],
                   const size_t len[]);
bool (*encode)(struct kraftRpc *rpc, kraftRpcUniqueIndex idx, kraftTerm term,
               kraftStorageCmd originalCmd, const void *entry, size_t len);
bool (*decode)(struct kraftRpc *rpc, kraftRpcUniqueIndex *idx, kraftTerm *term,
               kraftStorageCmd *originalCmd, uint8_t **entry, size_t *len);
void (*release)(struct kraftRpc *rpc);
```

`src/demo/entryCoder.h` provides `entryCoderEncodeBulk`, `entryCoderEncode`,
`entryCoderDecode` and `entryCoderFree`. Their signatures match these four
slots exactly. Their contract, which any replacement should keep:

- **Encode appends.** Each call appends to `rpc->entry`, creating the flex
  if it is `NULL`. Each entry is a 4-slot tuple `(idx, term, cmd, bytes)`
  (`ENTRYCODER_SLOTS_PER_ENTRY`). The encoder updates `rpc->len` to
  `flexBytes(rpc->entry)` and adds the entry count to `rpc->remaining`.
- **Bulk encode is all or nothing.** `entryCoderEncodeBulk` assembles its
  chunks and merges them once. On failure it leaves `rpc->entry` unchanged.
- **Payloads are exact bytes.** The payload is written with the exact flex
  append, so a payload that looks like a number is still stored as bytes.
  Followers must store, hash and chain the same bytes the leader stored.
- **Decode yields one entry per call.** It reads at `rpc->resume`, advances
  the cursor, decrements `rpc->remaining`, and returns false once
  `remaining` reaches 0. `*entry` points into `rpc->entry`. It is not a
  copy.
- **Value constraints.** `originalCmd` is always > 0 and `idx` is always
  > 0. `term` is > 0 except for the genesis entry: index 1, term 0,
  >    `KRAFT_STORAGE_CMD_CONFIG_GENESIS`.

`src/loopy-demo/loopyServer.c` wires `entryCoder` directly
(`entryCoderEncode`, `entryCoderEncodeBulk`, `entryCoderDecode`,
`entryCoderFree`).

### What a frame must carry

To reconstruct a `kraftRpc`, the frame codec must transport:

- **Scalar fields:** `cmd`, `flags`, `runId`, `nodeId`, `term`,
  `leaderCommit`, `previousIndex`, `previousTerm`, `visibleIndex`,
  `excludingEpoch`, `previousDigest`, `installId`, `installExtent`,
  `lastIndex`, `timestamp` and `groupId`. Every frame states `installId`
  and `installExtent`: they tell the leader which install the sender is
  assembling and how many of its bytes it holds, so a codec that drops them
  leaves every shipped install unacknowledged.
- **Payload:** the `rpc->len` bytes of `rpc->entry`, plus enough to restore
  `rpc->remaining` (the entry count) on the receiver. `ENTRYCODER_SLOTS_PER_ENTRY`
  is in the header so a receiver using `entryCoder` can compute the count as
  `flexCount(entry) / ENTRYCODER_SLOTS_PER_ENTRY`.

The forwarded ReadIndex and proposal commands also carry their payload in
`entry`.

Do not carry `src`, `disconnectSource`, `resume`, `intakeUs` or
`carriesConfiguration`. They are local to each side: a decoder that copies
the whole struct zeroes `intakeUs` and leaves `carriesConfiguration` false.
After `kraftRpcProcess` returns, the inbound frame's `entry` belongs to
the receive loop, which frees it (as the harness in `src/kraftTest.c` does).

### The shipped wire codec

`src/demo/protocolBinary.h` is a complete, portable implementation of
exactly this list, paired with `entryCoder`, and kraft-loopy uses it:

- `kraftProtocolBinaryEncode` (`encodeRpc`) and `kraftProtocolFree`
  (`freeRpc`);
- `kraftProtocolBinaryPopulateRpc` (`populateRpcFromClient`), which takes one
  complete frame off `node->client->buf`;
- `kraftProtocolBinaryFrameComplete`, the `protoKit` predicate;
- `kraftProtocolBinaryDecode`, the frame-to-`kraftRpc` step on its own.

A frame is a little-endian `u32` length, the magic
`KRAFT_PROTOCOL_BINARY_MAGIC`, `KRAFT_PROTOCOL_BINARY_FIELDS` `u64` scalar
fields in a fixed order, then the entry flex bytes. On receive the payload is
validated with `flexValidateBufferDeep` and copied into a flex the decoded RPC
owns, `remaining` is restored from `ENTRYCODER_SLOTS_PER_ENTRY`, and `resume`
is left `NULL`. Release the payload after `kraftRpcProcess` with
`internals.entry.release`. A malformed frame is consumed and reported as
`KRAFT_PROTOCOL_STATUS_PARSE_ERROR`.

## PDU framing with protoKit

```c
protoKitStatus protoKitProcessPacketData(protoKit *pk, protoKitBuffer *buf,
                                         uint8_t *data, size_t len);
bool protoKitBufferCleanup(protoKit *pk, protoKitBuffer *buf,
                           ptrdiff_t expectedSize);
void protoKitBufferRelease(protoKitBuffer *buf);
```

- **`protoKit`** holds one embedder predicate, `bufferHasValidPDU`, which
  answers "does the buffer hold a complete PDU?". By convention it also sets
  `buf->pdu.dataSize`.
- **`protoKitBuffer`** tracks `used`, `allocated` and `buf`, plus `pdu.start`
  and `pdu.dataSize`. `PK_CURRENT_LENGTH(buf)` gives the bytes from
  `pdu.start` to the end.
- **`protoKitProcessPacketData`** appends `data` to the buffer, growing it
  as needed. It returns `PROTOKIT_STATUS_PDU_AVAILABLE` when the predicate
  accepts the buffer, `PROTOKIT_STATUS_NO_PDU` otherwise, and
  `PROTOKIT_STATUS_SYSTEM_ERROR` for `NULL` or empty input.
- **`protoKitBufferCleanup`** consumes a processed PDU of `expectedSize`
  bytes and reports whether another valid PDU follows.
- **`protoKitBufferRelease`** is the only way to free a buffer's storage.
  It accepts `NULL`.

kraft-loopy's predicate, `bufferHasValidRPC`, checks a 4-byte length prefix.
Its populate hook consumes the frame with its own `memmove` instead of
calling `protoKitBufferCleanup`. Whichever style you pick, keep the predicate
and the consumption in agreement.

## Threading

- **Inbound buffer.** `node->client->buf` has one writer: the transport
  receive loop that owns the connection's reads (`kraftClient`, `kraft.h`).
  Run `protoKitProcessPacketData` and `populateRpcFromClient` there.
- **Processing.** `kraftRpcProcess` is served on the state's owner.
- **Entry hooks.** kraft reads each entry slot once per call and calls
  through that local copy. kraft relies on the codec being pure
  serialization into and out of `rpc`, never touching the log. Every mint
  is an act of the state's owner.

## Observability

| Counter                                                              | Meaning                                                                                                                      |
| -------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------- |
| `kraftRpcEncodeFailedTotal()`                                        | A frame was not sent: no wire installed, or `encodeRpc` returned false. Must be zero.                                        |
| `kraftFollowerAppendRefusedSilentTotal()`                            | An AppendEntries was refused because the follower's log could not be opened, for example because the entry codec is unwired. |
| `kraftSubmitRefusedByClassTotal(KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED)` | Submits refused because the entry codec was not installed.                                                                   |

## Sketch

Install the shipped entry codec and a frame codec of your own. Here is a
receive loop shaped like kraft-loopy's:

```c
#include "kraft.h"
#include "protoKit.h"
#include "rpc.h"
#include "demo/entryCoder.h"

static bool myHasPdu(protoKitBuffer *b);               /* your framing   */
static bool myEncodeRpc(const kraftState *s, const kraftRpc *rpc,
                        uint8_t **buf, uint64_t *len); /* your wire format */
static void myFreeRpc(void *buf);
static kraftProtocolStatus myPopulate(kraftState *s, kraftNode *node,
                                      kraftRpc *rpc);
static protoKit kit = {.bufferHasValidPDU = myHasPdu};

void installCodecs(kraftState *s) {
    s->internals.protocol.encodeRpc = myEncodeRpc;
    s->internals.protocol.freeRpc = myFreeRpc;
    s->internals.protocol.populateRpcFromClient = myPopulate;

    s->internals.entry.encode = entryCoderEncode;
    s->internals.entry.encodeBulk = entryCoderEncodeBulk;
    s->internals.entry.decode = entryCoderDecode;
    s->internals.entry.release = entryCoderFree;
}

/* Transport receive loop for one connection. Assumes this thread is also
 * the state's owner. If it is not, hand each populated frame to the owner. */
void onBytes(kraftState *s, kraftNode *node, uint8_t *data, size_t len) {
    protoKitProcessPacketData(&kit, &node->client->buf, data, len);

    kraftRpc rpc = {0};
    while (s->internals.protocol.populateRpcFromClient(s, node, &rpc) ==
           KRAFT_PROTOCOL_STATUS_RPC_POPULATED) {
        rpc.src = node;
        kraftRpcStatus status;
        (void)kraftRpcProcess(s, &rpc, &status);
        if (rpc.entry) {
            flexFree(rpc.entry); /* the decoded payload is ours */
        }
        rpc = (kraftRpc){0};
    }
}
```

`myPopulate` decodes the scalar fields. It rebuilds `rpc->entry` from the
received payload bytes, for example with `flexDuplicate` after checking that
`flexBytes` of those bytes equals the length your framing stated. It then
sets `rpc->len` and `rpc->remaining`, and consumes the frame from
`node->client->buf`.
