# CRDT Support

`src/crdt.h` provides two things:

1. **Value-level CRDT helpers.** Constructors, mutators, queries and merge
   functions for five built-in types: LWW register, G-Counter, PN-Counter,
   G-Set and OR-Set. These are fully implemented and usable on their own.
2. **A CRDT manager** (`kraftCrdtManager`). It is a registry that maps key
   names and glob patterns to CRDT types and holds each type's operation
   table. It also declares a log-compaction and value API, but that part is
   not yet connected to the kraft log (see
   [What is not implemented](#what-is-not-implemented)).

Source of truth: `src/crdt.h` and `src/crdt.c`.

## How it works in kraft

kraft's consensus path does not interpret entry payloads, and it does not
call into `crdt.c`. An embedder that wants CRDT semantics keeps CRDT values
in its own state machine. For example, its `internals.data.apply` hook
decodes a committed entry and calls the matching helper below. It can use
`kraftCrdtMergeFn` and friends to combine replica values however it chooses.

`kraftCrdtAttach` only records a `kraftState *` in `mgr->attachedState`.
Nothing in the library reads that field.

## Types

| Type                    | Purpose                                                                                                                                                                                                                                         |
| ----------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraftCrdtType`         | `KRAFT_CRDT_NONE`, `KRAFT_CRDT_LWW_REGISTER`, `KRAFT_CRDT_G_COUNTER`, `KRAFT_CRDT_PN_COUNTER`, `KRAFT_CRDT_G_SET`, `KRAFT_CRDT_OR_SET`, `KRAFT_CRDT_MV_REGISTER`. User types start at `KRAFT_CRDT_USER_TYPE_BASE` (100). Ids 1-99 are reserved. |
| `kraftCrdtOp`           | `KRAFT_CRDT_OP_SET`, `_INC`, `_DEC`, `_ADD`, `_REMOVE`, `_MERGE`, `_DELETE`.                                                                                                                                                                    |
| `kraftCrdtTimestamp`    | `wallClock` (us), `logicalClock`, `nodeId`.                                                                                                                                                                                                     |
| `kraftCrdtLwwValue`     | `timestamp`, `data`, `dataLen`.                                                                                                                                                                                                                 |
| `kraftCrdtCounterValue` | An array of `kraftCrdtCounterEntry { nodeId, increments, decrements }`, one node's two monotone `uint64_t` counts. Both counter kinds use it.                                                                                                   |
| `kraftCrdtGSetValue`    | An array of `kraftCrdtSetElement { data, dataLen, addedAt }`.                                                                                                                                                                                   |
| `kraftCrdtOrSetValue`   | An array of `kraftCrdtOrSetElement { data, dataLen, tag, nodeId, removed }`, plus `nextTag`.                                                                                                                                                    |
| `kraftCrdtTypeOps`      | `merge`, `apply`, `equals`, `serialize`, `deserialize`, `free`, `canCompact`, `name`.                                                                                                                                                           |
| `kraftCrdtManager`      | The registered types and keys, compaction and tombstone settings, statistics, and `attachedState`.                                                                                                                                              |

`KRAFT_CRDT_MV_REGISTER` has a name (`kraftCrdtTypeName`) but no
implementation and no registration function.

## Value helpers

Every constructor and merge function returns a new heap value that the caller
owns. Release it with the matching free function. The storage comes from
datakit's allocator (`zcalloc`/`zrealloc`/`zfree`), as the rest of kraft's
does.

### LWW register

```c
kraftCrdtLwwValue *kraftCrdtLwwNew(const void *data, size_t dataLen,
                                   uint32_t nodeId, uint64_t timestamp);
void kraftCrdtLwwFree(kraftCrdtLwwValue *value);
kraftCrdtLwwValue *kraftCrdtLwwMerge(const kraftCrdtLwwValue *a,
                                     const kraftCrdtLwwValue *b);
```

`New` copies `data`. It sets `timestamp.wallClock` to `timestamp`,
`timestamp.nodeId` to `nodeId`, and `logicalClock` to 0. `Merge` returns a
copy of the winner, comparing by `wallClock`, then `logicalClock`, then
`nodeId`. A full tie keeps `a`. If one input is `NULL`, it copies the other.
If both are `NULL`, it returns `NULL`.

### G-Counter

```c
kraftCrdtCounterValue *kraftCrdtGCounterNew(void);
void kraftCrdtCounterFree(kraftCrdtCounterValue *value);
void kraftCrdtGCounterIncrement(kraftCrdtCounterValue *value, uint32_t nodeId,
                                int64_t amount);
int64_t kraftCrdtGCounterTotal(const kraftCrdtCounterValue *value);
kraftCrdtCounterValue *kraftCrdtGCounterMerge(const kraftCrdtCounterValue *a,
                                              const kraftCrdtCounterValue *b);
```

`Increment` adds `amount` to `nodeId`'s increments and ignores a negative
amount. Only node `nodeId` raises its own entry; counts accumulate modulo
2^64. `Total` is the sum of all increments minus the sum of all decrements
(always 0 for a G-Counter), returned as the two's-complement difference of
the two `uint64_t` sums. `Merge` is the join: every node holds the maximum of
its increments and the maximum of its decrements over `a` and `b` (an absent
node or a `NULL` input reads zero). The join is commutative, associative and
idempotent, so merging a state again changes nothing.

### PN-Counter

```c
kraftCrdtCounterValue *kraftCrdtPnCounterNew(void);
void kraftCrdtPnCounterIncrement(kraftCrdtCounterValue *value, uint32_t nodeId,
                                 int64_t amount);
void kraftCrdtPnCounterDecrement(kraftCrdtCounterValue *value, uint32_t nodeId,
                                 int64_t amount);
int64_t kraftCrdtPnCounterTotal(const kraftCrdtCounterValue *value);
kraftCrdtCounterValue *kraftCrdtPnCounterMerge(const kraftCrdtCounterValue *a,
                                               const kraftCrdtCounterValue *b);
```

A PN-Counter uses the same structure as a G-Counter: per node, P (the
increments) and N (the decrements), each monotone. `Increment` raises P by a
non-negative amount and N by the magnitude of a negative one. `Decrement` is
its mirror: it raises N by a non-negative amount and P by the magnitude of a
negative one. Neither negates an `int64_t`, so `INT64_MIN` is the magnitude
2^63. `Total` is the sum of P minus the sum of N. Free it with
`kraftCrdtCounterFree`.

`Merge` is the same join as the G-Counter's: each node's maximum of P and
maximum of N. A signed net per node could not be joined this way, since a
decrement lowers it; two monotone counts can. Both counter kinds register the
same `equals`, which compares states node by node (an absent node reads
zero), so two counters with equal totals but different per-node counts are
not equal.

### G-Set

```c
kraftCrdtGSetValue *kraftCrdtGSetNew(void);
void kraftCrdtGSetFree(kraftCrdtGSetValue *value);
bool kraftCrdtGSetAdd(kraftCrdtGSetValue *value, const void *data, size_t dataLen);
bool kraftCrdtGSetContains(const kraftCrdtGSetValue *value, const void *data,
                           size_t dataLen);
kraftCrdtGSetValue *kraftCrdtGSetMerge(const kraftCrdtGSetValue *a,
                                       const kraftCrdtGSetValue *b);
```

Elements are compared as raw bytes. `Add` copies the bytes and returns true
if the element is now present, including when it already was. It returns
false for `NULL` or zero-length data. `Merge` is set union. `addedAt` is
the wall-clock microseconds (`timeUtilUs`) of the element's add; a merge keeps
the smallest stamp recorded for an element, so neither `Merge` nor `apply`'s
copy restamps it.

### OR-Set

```c
kraftCrdtOrSetValue *kraftCrdtOrSetNew(void);
void kraftCrdtOrSetFree(kraftCrdtOrSetValue *value);
uint64_t kraftCrdtOrSetAdd(kraftCrdtOrSetValue *value, const void *data,
                           size_t dataLen, uint32_t nodeId);
bool kraftCrdtOrSetRemove(kraftCrdtOrSetValue *value, const void *data,
                          size_t dataLen);
bool kraftCrdtOrSetContains(const kraftCrdtOrSetValue *value, const void *data,
                            size_t dataLen);
uint32_t kraftCrdtOrSetActiveCount(const kraftCrdtOrSetValue *value);
kraftCrdtOrSetValue *kraftCrdtOrSetMerge(const kraftCrdtOrSetValue *a,
                                         const kraftCrdtOrSetValue *b);
uint32_t kraftCrdtOrSetPurgeTombstones(kraftCrdtOrSetValue *value,
                                       uint64_t olderThanMs);
```

- **Add** appends a new tagged element and returns its tag. Tags start at 1
  from `nextTag`. It returns 0 on failure or for empty data.
- **Remove** tombstones every live element whose bytes match, and returns
  whether any matched.
- **Contains** and **ActiveCount** see only non-removed elements.
- **Merge** unions elements by `(tag, nodeId)`. If either side marks an
  element removed, it stays removed.
- **PurgeTombstones** drops every removed element and returns the count.
  `olderThanMs` is currently ignored.

## Manager API

### Lifecycle and types

```c
kraftCrdtManager *kraftCrdtManagerNew(void);
void kraftCrdtManagerFree(kraftCrdtManager *mgr);
bool kraftCrdtAttach(kraftCrdtManager *mgr, struct kraftState *state);
void kraftCrdtDetach(kraftCrdtManager *mgr);

bool kraftCrdtRegisterBuiltins(kraftCrdtManager *mgr);
bool kraftCrdtRegisterLwwRegister(kraftCrdtManager *mgr);
bool kraftCrdtRegisterGCounter(kraftCrdtManager *mgr);
bool kraftCrdtRegisterPnCounter(kraftCrdtManager *mgr);
bool kraftCrdtRegisterGSet(kraftCrdtManager *mgr);
bool kraftCrdtRegisterOrSet(kraftCrdtManager *mgr);
bool kraftCrdtRegisterType(kraftCrdtManager *mgr, const char *name,
                           kraftCrdtType typeId, const kraftCrdtTypeOps *ops);
const kraftCrdtTypeOps *kraftCrdtGetTypeOps(const kraftCrdtManager *mgr,
                                            kraftCrdtType type);
```

`ManagerNew` sets these defaults:

- `minEntriesForCompaction` = 10
- `maxEntriesPerKey` = 1000
- `preserveTombstones` = true
- `tombstoneRetentionMs` = 24 h

`RegisterBuiltins` registers the five implemented types. Their ops tables
provide `merge`, `apply`, `equals`, `free` and `canCompact`. `serialize` and
`deserialize` are `NULL`.

The built-in `apply` functions return a new value with the operation applied
to a copy of `current`:

| Type         | Accepted ops          | Behaviour                                                                                                      |
| ------------ | --------------------- | -------------------------------------------------------------------------------------------------------------- |
| LWW register | `OP_SET`              | Sets the value.                                                                                                |
| G-Counter    | `OP_INC`              | `opData` is an `int64_t` amount. Defaults to 1.                                                                |
| PN-Counter   | `OP_INC`, `OP_DEC`    | `opData` is an `int64_t` amount (copied, so any alignment). Defaults to 1. `OP_DEC` calls `Decrement` with it. |
| G-Set        | `OP_ADD`              | Adds `opData`.                                                                                                 |
| OR-Set       | `OP_ADD`, `OP_REMOVE` | Adds or removes `opData`.                                                                                      |

LWW, G-Counter, PN-Counter and G-Set return `NULL` for any other op.

`RegisterType` refuses a `typeId` below `KRAFT_CRDT_USER_TYPE_BASE`.
Registering an id that already exists replaces its ops. The `name` pointer is
stored as given, not copied.

### Key declarations

```c
bool kraftCrdtDeclareKey(kraftCrdtManager *mgr, const char *key, kraftCrdtType type);
bool kraftCrdtDeclarePattern(kraftCrdtManager *mgr, const char *pattern,
                             kraftCrdtType type);
kraftCrdtType kraftCrdtGetKeyType(const kraftCrdtManager *mgr, const char *key);
bool kraftCrdtRemoveKey(kraftCrdtManager *mgr, const char *key);
```

- **Patterns** support `*`, which matches any run of characters, including
  an empty one. No other wildcard is recognised.
- **GetKeyType** checks exact declarations first, then patterns in
  declaration order. It returns `KRAFT_CRDT_NONE` when nothing matches.
- **Re-declaring** the same string updates its type.
- **RemoveKey** removes the declaration whose string equals `key` exactly.

### Configuration and statistics

```c
void kraftCrdtConfigureCompaction(kraftCrdtManager *mgr, uint32_t minEntries,
                                  uint32_t maxEntries);
void kraftCrdtConfigureTombstones(kraftCrdtManager *mgr, bool preserve,
                                  uint64_t retentionMs);   /* 0 = forever */
void kraftCrdtGetStats(const kraftCrdtManager *mgr, kraftCrdtStats *stats);
void kraftCrdtResetStats(kraftCrdtManager *mgr);
const char *kraftCrdtTypeName(kraftCrdtType type);
const char *kraftCrdtOpName(kraftCrdtOp op);
```

The configure calls store their values in the manager. No current code path
reads them. `kraftCrdtStats` reports `entriesCompacted`, `bytesReclaimed`,
`compactionRuns`, `mergeOperations`, `registeredTypes` and `registeredKeys`.
Today, only `compactionRuns` and the two registration counts change (see
below).

### What is not implemented

These manager functions are declared in `crdt.h` but are stubs in `crdt.c`:

| Function                   | Current behaviour                                                                                                                                    |
| -------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraftCrdtNeedsCompaction` | Always returns 0.                                                                                                                                    |
| `kraftCrdtCompactKey`      | Zeroes `*result`, sets `success = true` and `keysProcessed = 1`, increments `compactionRuns`, and returns true. It does not read or rewrite any log. |
| `kraftCrdtCompactAll`      | Calls `kraftCrdtCompactKey` for every declaration. `keysProcessed` equals the declaration count. All other result fields are 0.                      |
| `kraftCrdtGetValue`        | Sets `*outValue = NULL`, `*outLen = 0`, and returns false.                                                                                           |
| `kraftCrdtApplyOp`         | Returns false and does nothing.                                                                                                                      |

## Threading

`crdt.h` states no threading contract, and `crdt.c` takes no locks. Treat a
manager and each value as single-owner. If more than one thread touches one,
serialise access yourself, for example by doing all CRDT work on the owning
thread of the `kraftState` whose entries you apply.

## Sketch

The sketch merges two replicas' G-Counters and folds an OR-Set operation
through a registered type's ops table:

```c
#include "crdt.h"

int64_t counterExample(void) {
    kraftCrdtCounterValue *a = kraftCrdtGCounterNew();
    kraftCrdtCounterValue *b = kraftCrdtGCounterNew();
    kraftCrdtGCounterIncrement(a, /*nodeId=*/1, 5);
    kraftCrdtGCounterIncrement(b, /*nodeId=*/2, 3);

    kraftCrdtCounterValue *m = kraftCrdtGCounterMerge(a, b);
    int64_t total = kraftCrdtGCounterTotal(m); /* 8 */

    kraftCrdtCounterFree(a);
    kraftCrdtCounterFree(b);
    kraftCrdtCounterFree(m);
    return total;
}

uint32_t orSetViaOps(void) {
    kraftCrdtManager *mgr = kraftCrdtManagerNew();
    kraftCrdtRegisterBuiltins(mgr);
    kraftCrdtDeclarePattern(mgr, "cart:*", KRAFT_CRDT_OR_SET);

    const kraftCrdtTypeOps *ops =
        kraftCrdtGetTypeOps(mgr, kraftCrdtGetKeyType(mgr, "cart:42"));

    void *v1 = ops->apply(NULL, KRAFT_CRDT_OP_ADD, "apple", 5, 1, 0);
    void *v2 = ops->apply(v1, KRAFT_CRDT_OP_REMOVE, "apple", 5, 1, 0);
    uint32_t live = kraftCrdtOrSetActiveCount(v2); /* 0 */

    ops->free(v1);
    ops->free(v2);
    kraftCrdtManagerFree(mgr);
    return live;
}
```
