# Message Reference

Every kraft message is one `kraftRpc` struct. Its `cmd` field names the
message kind. kraft does not define a byte-level wire format: the embedder's
`internals.protocol.encodeRpc` and `populateRpcFromClient` hooks turn a
`kraftRpc` into bytes and back (see [Custom Protocols](../guides/custom-protocols.md)).
This page lists the commands, the fields each one uses, the status codes,
and the helper predicates.

Source of truth: `kraftRpcCmd`, `kraftRpcStatus`, `kraftProtocolStatus` and
`kraftRpc` in `src/kraft.h`, and the dispatch and predicates in `src/rpc.h`
and `src/rpc.c`.

## Commands

`kraft.h` describes the command as a one-byte protocol slot ("RPC CMD is
limited to 1 byte"). Values 1-21 are in `enum kraftRpcCmd`. Values 22-24 are
in a separate anonymous `enum` further down `kraft.h` that continues the
numbering. Value 3 is unused (`kraftRpcCmdName` reports it as
"REMOVED DEFINITION").

| Value | Name                                               | Direction                 | Purpose                                                                                                            |
| ----: | -------------------------------------------------- | ------------------------- | ------------------------------------------------------------------------------------------------------------------ |
|     1 | `KRAFT_RPC_APPEND_ENTRIES`                         | leader to follower        | Replicate entries. With no entries, it is the heartbeat.                                                           |
|     2 | `KRAFT_RPC_REQUEST_VOTE`                           | candidate to voters       | Solicit a vote (§5.2).                                                                                             |
|     4 | `KRAFT_RPC_VOTE_REPLY_GRANTED`                     | voter to candidate        | Vote granted.                                                                                                      |
|     5 | `KRAFT_RPC_VOTE_REPLY_DENIED`                      | voter to candidate        | Vote denied.                                                                                                       |
|     6 | `KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH`     | follower to leader        | The request's term is older than the follower's. Carries the follower's higher term back so the leader steps down. |
|     7 | `KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH` | follower to leader        | The log has no entry at `prevLogIndex` with `prevLogTerm` (§5.3).                                                  |
|     8 | `KRAFT_RPC_APPEND_ENTRIES_REPLY_OK`                | follower to leader        | Append accepted. Names the match point.                                                                            |
|     9 | (removed definition)                               |                           | Never reused.                                                                                                      |
|    10 | `KRAFT_RPC_GOAWAY`                                 | node to peer              | Connection control: kraft will no longer talk to this node.                                                        |
|    11 | (removed definition)                               |                           | Never reused.                                                                                                      |
|    12 | `KRAFT_RPC_INSTALL_SNAPSHOT`                       | leader to follower        | Install a snapshot (§7). One logical frame.                                                                        |
|    13 | `KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK`              | follower to leader        | Install complete.                                                                                                  |
|    14 | `KRAFT_RPC_REQUEST_PREVOTE`                        | pre-candidate to voters   | Pre-vote probe (thesis §9.6).                                                                                      |
|    15 | `KRAFT_RPC_PREVOTE_REPLY_GRANTED`                  | voter to pre-candidate    | Pre-vote granted.                                                                                                  |
|    16 | `KRAFT_RPC_PREVOTE_REPLY_DENIED`                   | voter to pre-candidate    | Pre-vote denied.                                                                                                   |
|    17 | `KRAFT_RPC_TIMEOUT_NOW`                            | leader to transfer target | Start an election now (thesis §3.10). One-way.                                                                     |
|    18 | `KRAFT_RPC_READ_INDEX`                             | requester to leader       | Forwarded ReadIndex request (thesis §6.4).                                                                         |
|    19 | `KRAFT_RPC_READ_INDEX_RESP`                        | leader to requester       | Confirmed read index.                                                                                              |
|    20 | `KRAFT_RPC_PROPOSAL_FORWARD`                       | requester to leader       | Forwarded write proposal (entry bytes).                                                                            |
|    21 | `KRAFT_RPC_PROPOSAL_FORWARD_RESP`                  | leader to requester       | Assigned `[first, last]` index range.                                                                              |
|    22 | `KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER`             | voter to pre-candidate    | The requester is outside this node's committed baseline configuration.                                             |
|    23 | `KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER`                | voter to candidate        | The same refusal, for a real vote.                                                                                 |
|    24 | `KRAFT_RPC_TIMEOUT_NOW_DECLINED`                   | transfer target to leader | The target will not campaign. The return leg of `TIMEOUT_NOW`.                                                     |
|    25 | `KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT`                | follower to leader        | What the receiver holds of one install.                                                                            |
|    26 | `KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED`         | follower to leader        | The install was refused; echoes its covered pair and names its floor.                                              |

### Who handles what

- **`kraftRpcProcess(kraftState *, kraftRpc *, kraftRpcStatus *)`** is the
  entry point for every consensus command. It must run on the state's owner.
  Vote and pre-vote requests, `TIMEOUT_NOW`, `TIMEOUT_NOW_DECLINED`,
  `INSTALL_SNAPSHOT` and the four forward commands each go to their own
  handler. Everything else is dispatched by the receiver's role after the
  §5.1 higher-term adoption.
- **`GOAWAY`** is advisory. kraft sends it (`serverKitSendGoAway`,
  `src/serverKit.h`) to a node a configuration change left out. A received
  one gets the generic stamps every frame gets, and each role then drops it.
  Nothing needs to act on it: a node learns its departure from committed
  evidence (the farewell AppendEntries carrying the END, a NOT_A_MEMBER
  refusal).
- **Connection admission is the embedder's.** kraft carries no connection
  handshake. The embedder's transport decides who a connection is, and must
  refuse a frame whose `clusterId` is not this node's at the full 64-bit
  width, before any frame reaches `kraftRpcProcess`. An unknown authenticated
  sender is remembered with `kraftStateKnownPeerAdopt`, which never makes it a
  member of a configuration.

## Fields by command

The `kraftRpc` fields every frame carries are set by `kraftRpcPopulate`:
`term`, `timestamp`, `nodeId`, `runId`, `clusterId` and `flags`. The table
lists the other fields each command uses.

| Command                               | Fields used                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| ------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `APPEND_ENTRIES`                      | `previousIndex`/`previousTerm` (prevLog), `previousDigest` (the chain digest at prev), `leaderCommit`, `lastIndex` (last entry index carried, 0 when the frame has no entries), and the entries in `entry` through the entry codec. A request with `term == 0` is rejected as `KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD`.                                                                                                                                                                                                                                                                                              |
| `APPEND_ENTRIES_REPLY_OK`             | `previousIndex`/`previousTerm`/`previousDigest` name the match point. `visibleIndex` is the sender's store-visible frontier.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| `APPEND_ENTRIES_REPLY_*_MISMATCH`     | `term` is the replier's current term. `previousIndex` echoes the refused request's `previousIndex`. `timestamp` echoes the request's send stamp. On `IDX_TERM_MISMATCH`, `leaderCommit` carries the refuser's install floor (0 when none).                                                                                                                                                                                                                                                                                                                                                                               |
| `VOTE_REPLY_DENIED` (on log currency) | `previousIndex`/`previousTerm` carry the refuser's last log entry. Other refusals echo `previousIndex` with `previousTerm` 0.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `REQUEST_VOTE`, `REQUEST_PREVOTE`     | `previousIndex`/`previousTerm` (lastLogIndex/lastLogTerm).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| `*_REPLY_NOT_A_MEMBER`                | `excludingEpoch`: the `(term, index)` of the refuser's committed configuration entry that does not name the requester. `(0, 0)` when that entry is not yet committed at the refuser. `previousIndex`/`previousTerm` name that same entry, and `previousDigest` is the digest the refuser's epoch record kept there (0 when it states none). `leaderCommit` carries the refuser's committed term (the term of its entry at its committed-through; 0 beside a `(0, 0)` epoch). Any refusal of a requester the refuser's baseline does not name carries it, whichever check refused. Read by `kraftStateExcludedByRefusal`. |
| `INSTALL_SNAPSHOT`                    | `term` is the leader's. `previousIndex`/`previousTerm` are the covered `(index, term)`. `previousDigest` is the producer's digest at the covered pair. It is passed to `kraftRpcProcess` only after the embedder has assembled and verified the chunks in the receiver's snapshot manager.                                                                                                                                                                                                                                                                                                                               |
| `INSTALL_SNAPSHOT_REPLY_OK`           | `previousIndex`/`previousTerm`/`previousDigest` name the covered pair. The leader credits `matchIndex = covered` and `nextIndex = covered + 1`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `INSTALL_SNAPSHOT_REPLY_REFUSED`      | `previousIndex`/`previousTerm` echo the covered pair, whatever its term. `leaderCommit` is the floor, 0 when the receiver re-hosts. `timestamp` is 0.                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `INSTALL_SNAPSHOT_EXTENT`             | `installId`/`installExtent` name the install in assembly on the receiver and how many of its bytes it holds. `timestamp` is 0.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `TIMEOUT_NOW`                         | `previousIndex`/`previousTerm`: the inviter's last log entry.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `TIMEOUT_NOW_DECLINED`                | `nodeId` (sender), `previousTerm` (the invitation's term), and `leaderCommit` carrying a `kraftTimeoutNowDeclineReason` (only `KRAFT_TIMEOUT_NOW_DECLINE_STRUCTURAL`). The receiver adopts no term from this frame.                                                                                                                                                                                                                                                                                                                                                                                                      |
| `READ_INDEX` / `_RESP`                | Payload in `entry`: a request id, then for the response `{requestId, readIndex, success, responderTerm, responderRoundId}` (`src/readIndex.h`).                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `PROPOSAL_FORWARD` / `_RESP`          | Payload in `entry`: `{requestId, bytes}`, then `{requestId, first, last, success}` (`src/proposalForward.h`).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |

`groupId` is the multi-group routing key. It is 0 in single-group mode, and
kraft does not act on it (see [Multi-Raft](../concepts/multi-raft.md)).

## `kraftRpc` fields

| Field                                 | Type                                        | Notes                                                                                                                                 |
| ------------------------------------- | ------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------- |
| `cmd`                                 | `kraftRpcCmd`                               | Message kind.                                                                                                                         |
| `disconnectSource`                    | `bool`                                      | Set by kraft to ask the embedder to drop the source connection.                                                                       |
| `flags`                               | `uint8_t`                                   | `KRAFT_RPC_FLAG_PARTICIPATION_PAUSED` (0x01), `KRAFT_RPC_FLAG_APPLY_WINDOW_FULL` (0x02). Set on every frame by `kraftRpcPopulate`.    |
| `src`                                 | `kraftNode *`                               | Set by the embedder on receive. It is local and never carried on the wire.                                                            |
| `clusterId`, `runId`, `nodeId`        | `uint64_t`                                  | Sender identity.                                                                                                                      |
| `term`                                | `kraftTerm`                                 | Sender's current term.                                                                                                                |
| `leaderCommit`                        | `kraftRpcUniqueIndex`                       | Leader's commit index. On `IDX_TERM_MISMATCH` it carries the install floor instead, and on `TIMEOUT_NOW_DECLINED` the decline reason. |
| `previousIndex`, `previousTerm`       | index, term                                 | prevLog pair, or lastLog pair, or covered or match point, depending on the command.                                                   |
| `visibleIndex`                        | `kraftRpcUniqueIndex`                       | AppendEntries OK only. 0 elsewhere.                                                                                                   |
| `excludingEpoch`                      | `kraftViewConfigEpoch`                      | NOT_A_MEMBER refusals only. `(0, 0)` elsewhere.                                                                                       |
| `previousDigest`                      | `uint64_t`                                  | Chain digest at `(previousIndex, previousTerm)`. 0 means not stated.                                                                  |
| `lastIndex`                           | `kraftRpcUniqueIndex`                       | Last entry index carried. 0 when the frame carries no entries.                                                                        |
| `timestamp`                           | `kraftTimestamp`                            | Set at populate time. AppendEntries replies echo the request's value.                                                                 |
| `groupId`                             | `uint64_t`                                  | Multi-group routing key.                                                                                                              |
| `entry`, `len`, `resume`, `remaining` | `flex *`, `size_t`, `flexEntry *`, `size_t` | Payload flex, its byte length, the decode cursor, and the count of entries left to decode.                                            |

## `kraftRpcStatus`

`kraftRpcProcess` writes the receive outcome to `*status`. `kraftRpcReplyError`
maps each status to a reply command as follows:

| Value | Status                                                | Reply sent                               |
| ----: | ----------------------------------------------------- | ---------------------------------------- |
|     1 | `KRAFT_RPC_STATUS_OK`                                 | None (caller error, counted).            |
|     2 | `KRAFT_RPC_STATUS_REJECTED_SELF_RUNID`                | None. Sets `disconnectSource`.           |
|     3 | `KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH`         | `APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH` |
|     4 | `KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD`          | `APPEND_ENTRIES_REPLY_TERM_MISMATCH`     |
|     5 | `KRAFT_RPC_STATUS_REJECTED_VOTE_TERM_TOO_OLD`         | `VOTE_REPLY_DENIED`                      |
|     6 | `KRAFT_RPC_STATUS_REJECTED_VOTE_ALREADY_VOTED`        | `VOTE_REPLY_DENIED`                      |
|     7 | `KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT`      | `VOTE_REPLY_DENIED`                      |
|     8 | `KRAFT_RPC_STATUS_INVALID_SELF_ROLE`                  | None (no reply is defined, counted).     |
|     9 | `KRAFT_RPC_STATUS_REJECTED_VOTE_PARTICIPATION_PAUSED` | `VOTE_REPLY_DENIED`                      |
|    10 | `KRAFT_RPC_STATUS_REJECTED_VOTE_LEARNER`              | `VOTE_REPLY_DENIED`                      |

`KRAFT_RPC_STATUS__COUNT` is one past the last value. It is not a status.

## `kraftProtocolStatus`

`internals.protocol.populateRpcFromClient` returns one of these values:

| Value                                 | Meaning                                           |
| ------------------------------------- | ------------------------------------------------- |
| `KRAFT_PROTOCOL_STATUS_RPC_POPULATED` | A complete frame was decoded into the `kraftRpc`. |
| `KRAFT_PROTOCOL_STATUS_NO_RPC`        | No complete frame is buffered yet.                |
| `KRAFT_PROTOCOL_STATUS_PARSE_ERROR`   | The buffered bytes are not a valid frame.         |
| `KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR`  | Internal failure.                                 |

## Helpers

```c
const char *kraftRpcCmdName(uint64_t cmd);              /* "<OUT-OF-PROTOCOL>" if unknown */
static inline const char *kraftRpcStatusName(const kraftRpcStatus status);
bool kraftRpcCmdIsAwaited(uint64_t cmd);
kraftRpcSenderNeed kraftRpcCmdSenderNeed(uint64_t cmd);
bool kraftRpcPopulate(kraftState *state, kraftRpc *rpc);
```

- **`kraftRpcCmdIsAwaited`** is true for commands whose loss leaves a waiter
  parked: `READ_INDEX`, `READ_INDEX_RESP`, `PROPOSAL_FORWARD`,
  `PROPOSAL_FORWARD_RESP`, `TIMEOUT_NOW`, `TIMEOUT_NOW_DECLINED` and
  `INSTALL_SNAPSHOT_REPLY_OK`. Every other command is replaceable: the
  protocol's own resend covers it.
- **`kraftRpcCmdSenderNeed`** names what a frame needs of its sender, one
  class per wire command (every non-wire value is `NOTHING`):
  - `KRAFT_RPC_SENDER_NEEDS_RECORD`: the vote and pre-vote GRANTED/DENIED
    replies, the three AppendEntries replies, and `INSTALL_SNAPSHOT_REPLY_OK`,
    which kraft credits to the responder's run record. Never pass one to
    `kraftRpcProcess` with `rpc->src == NULL`. Drop it instead.
  - `KRAFT_RPC_SENDER_NEEDS_ADDRESS`: `APPEND_ENTRIES`, `REQUEST_VOTE`,
    `REQUEST_PREVOTE`, `INSTALL_SNAPSHOT`, `READ_INDEX` and
    `PROPOSAL_FORWARD`, which kraft answers by a send to `rpc->src`. Never
    pass one with `rpc->src == NULL`: adopt an object for an unknown sender
    into the known-peers table first.
  - `KRAFT_RPC_SENDER_NEEDS_NOTHING`: `GOAWAY`, `TIMEOUT_NOW`,
    `TIMEOUT_NOW_DECLINED`, `READ_INDEX_RESP`, `PROPOSAL_FORWARD_RESP` and
    both `NOT_A_MEMBER` replies, which kraft acts on by id, request id or term
    alone. Pass one with `rpc->src == NULL` when the sender is unknown, and
    adopt nothing for it.

## Observability

These process-wide counters relate to messages (declared in `kraft.h`):

| Counter                                                                                                  | Meaning                                                                                     |
| -------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------- |
| `kraftRpcEncodeFailedTotal()`                                                                            | `encodeRpc` refused a frame, or no wire was installed. Must be zero.                        |
| `kraftRpcReplySuppressedTotal()`                                                                         | A status with no reply mapping. Must be zero.                                               |
| `kraftAwaitedSendRefusedTotal()`                                                                         | An awaited frame's send was refused (`src/rpc.h`).                                          |
| `kraftHigherTermAdoptedOnForwardTotal()`                                                                 | §5.1 fired on a forward channel.                                                            |
| `kraftTimeoutNowHonoredTotal()`, `kraftTimeoutNowRefusedTotal()`, `kraftTimeoutNowDeclinedBehindTotal()` | `TIMEOUT_NOW` outcomes.                                                                     |
| `kraftInstallSnapshotUnhandledTotal()`                                                                   | An `INSTALL_SNAPSHOT` arrived without an assembled and verified payload.                    |
| `kraftForwardRespUnroutableTotal()`                                                                      | A forward response could not be addressed.                                                  |
| `kraftFollowerAppendRefusedSilentTotal()`                                                                | An AppendEntries was refused with no reply (for example, the entry codec is not installed). |
