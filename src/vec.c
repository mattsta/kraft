#include "vec.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* ====================================================================
 * Internal Structures
 *
 * The vector struct contains metadata and a pointer to the data array.
 * The struct itself is stable; only the data pointer is reallocated
 * when growing, allowing single-pointer API and stack allocation.
 *
 * THE SHARED-WALK PUBLICATION PROTOCOL
 *
 * A vec has ONE owner — the thread that calls the mutating (non-const)
 * API — and may have any number of WALKERS on other threads calling
 * only the const API.  That shape is not hypothetical: it is how the
 * kraft membership vecs are used, and `retireSlotBuffers` below exists
 * for it.  Retiring the old slot buffer keeps a walker's loaded base
 * pointer VALID; it does not by itself make that pointer, the
 * capacity, or the slot contents VISIBLE in any defined order, and a
 * walker that pairs a fresh `count` with a stale `data` indexes past
 * the end of a buffer that is alive but shorter.  Lifetime and
 * visibility are two halves of one contract, and only one of them was
 * implemented here.
 *
 * So the three walker-visible fields are atomic and `count` is THE
 * publication point.  The rule has no exceptions, which is why it
 * needs no comment at its call sites:
 *
 *   - OWNER (non-const API) reads its own fields RELAXED — nobody else
 *     writes them — and publishes every count change with RELEASE,
 *     after the slot writes that change makes visible.
 *   - WALKER (const API) loads count with ACQUIRE first, and only then
 *     loads `data`.  That acquire pairs with the owner's release, so
 *     the slot buffer, its capacity and its contents are all at least
 *     as new as the count the walker is about to trust.
 *
 * What that buys, exactly: APPEND and READ may run concurrently, and a
 * walker sees a prefix of the owner's appends in which every element
 * it counts is fully written.  What it does not buy, and cannot: an
 * operation that rewrites ALREADY-PUBLISHED slots (insert, remove,
 * set, clear, shrink) overwrites values a walker may be mid-read of,
 * and no ordering makes that atomic.  Those are OWNER-ONLY and the
 * embedder must serialize them against its walkers.  A count SHRINK is
 * nevertheless published BEFORE the shift that follows it, so the
 * worst a walker can do is read a stale in-bounds slot rather than a
 * duplicated tail.
 * ==================================================================== */

struct vec {
    uint64_t *_Atomic data_;    /* Heap-allocated slot buffer */
    _Atomic uint32_t count_;    /* Current number of elements */
    _Atomic uint32_t capacity_; /* Total allocated slots */
    bool growable;              /* Auto-grow on push when full */
    vecGrowthPolicy growth;     /* Growth policy (only used if growable) */
    /* RETIRE-UNTIL-TEARDOWN slot buffers (opt-in).  A grow on a
     * flagged vec parks the OLD slot array here instead of letting
     * realloc free it, and vecFree drains the list.  This exists for
     * vecs walked UNLOCKED by reader threads while a single writer
     * thread grows them (the kraft membership vecs): a walker's
     * loaded data pointer stays valid for the vec's whole lifetime,
     * and geometric growth bounds the parked total at under twice the
     * final capacity.  Written only by the owning writer thread; read
     * only at teardown. */
    bool retireSlotBuffers;
    uint64_t **retired;
    uint32_t retiredCount;
    uint32_t retiredCap;
};

struct vecPtr {
    void **_Atomic data_; /* Heap-allocated pointer-slot buffer */
    _Atomic uint32_t count_;
    _Atomic uint32_t capacity_;
    bool growable;
    vecGrowthPolicy growth;
    /* Layout mirror of struct vec — the two are cast-aliased.  Every
     * vecPtr entry point delegates to its vec twin, so no code reads
     * these members; they exist to keep the aliasing honest. */
    bool retireSlotBuffers;
    uint64_t **retired;
    uint32_t retiredCount;
    uint32_t retiredCap;
};

/* The protocol's only vocabulary.  The trailing underscore on the
 * fields is deliberate: it makes every direct access a compile error,
 * so a future access cannot silently opt out of the ordering above. */

/* Owner side — nobody else writes these, so relaxed is the whole cost. */
static inline uint32_t vecCountOwner_(const vec *v) {
    return atomic_load_explicit(&v->count_, memory_order_relaxed);
}

/* Walker side — the acquire that every subsequent load rides on. */
static inline uint32_t vecCountWalker_(const vec *v) {
    return atomic_load_explicit(&v->count_, memory_order_acquire);
}

/* THE publication point.  Every count change goes through here. */
static inline void vecCountPublish_(vec *v, uint32_t n) {
    atomic_store_explicit(&v->count_, n, memory_order_release);
}

static inline uint64_t *vecSlots_(const vec *v) {
    return atomic_load_explicit(&v->data_, memory_order_relaxed);
}

static inline void vecSlotsSet_(vec *v, uint64_t *slots) {
    atomic_store_explicit(&v->data_, slots, memory_order_relaxed);
}

static inline uint32_t vecCap_(const vec *v) {
    return atomic_load_explicit(&v->capacity_, memory_order_relaxed);
}

static inline void vecCapSet_(vec *v, uint32_t capacity) {
    atomic_store_explicit(&v->capacity_, capacity, memory_order_relaxed);
}

/* ====================================================================
 * Error Handling
 * ==================================================================== */

const char *vecErrorString(vecError err) {
    switch (err) {
    case VEC_OK:
        return "Success";
    case VEC_ERROR_NULL:
        return "NULL pointer argument";
    case VEC_ERROR_NOMEM:
        return "Memory allocation failed";
    case VEC_ERROR_FULL:
        return "Vector at capacity";
    case VEC_ERROR_EMPTY:
        return "Vector is empty";
    case VEC_ERROR_BOUNDS:
        return "Index out of bounds";
    case VEC_ERROR_EXISTS:
        return "Element already exists";
    case VEC_ERROR_NOTFOUND:
        return "Element not found";
    case VEC_ERROR_INVALID:
        return "Invalid parameter";
    default:
        return "Unknown error";
    }
}

/* ====================================================================
 * Growth Policy
 * ==================================================================== */

vecGrowthPolicy vecDefaultGrowthPolicy(void) {
    return (vecGrowthPolicy){
        .numerator = VEC_DEFAULT_GROWTH_NUMERATOR,
        .denominator = VEC_DEFAULT_GROWTH_DENOMINATOR,
        .minGrowth = 8,
        .maxCapacity = VEC_MAX_CAPACITY,
    };
}

/* Calculate new capacity based on growth policy */
static uint32_t calculateGrowth(uint32_t current, vecGrowthPolicy policy) {
    /* Apply growth factor */
    uint64_t grown =
        ((uint64_t)current * policy.numerator) / policy.denominator;

    /* Ensure minimum growth */
    uint64_t withMin = current + policy.minGrowth;
    if (withMin > grown) {
        grown = withMin;
    }

    /* Cap at maximum */
    if (grown > policy.maxCapacity) {
        grown = policy.maxCapacity;
    }

    return (uint32_t)grown;
}

/* ====================================================================
 * Vector Creation & Destruction (uint64_t)
 * ==================================================================== */

vec *vecNew(uint32_t capacity, vecError *err) {
    if (capacity > VEC_MAX_CAPACITY) {
        if (err) {
            *err = VEC_ERROR_INVALID;
        }
        return NULL;
    }

    vec *v = malloc(sizeof(vec));
    if (!v) {
        if (err) {
            *err = VEC_ERROR_NOMEM;
        }
        return NULL;
    }

    uint64_t *const slots = calloc(capacity, sizeof(uint64_t));
    if (!slots) {
        free(v);
        if (err) {
            *err = VEC_ERROR_NOMEM;
        }
        return NULL;
    }

    vecSlotsSet_(v, slots);
    vecCapSet_(v, capacity);
    vecCountPublish_(v, 0);
    v->growable = false;
    v->retireSlotBuffers = false;
    v->retired = NULL;
    v->retiredCount = 0;
    v->retiredCap = 0;

    if (err) {
        *err = VEC_OK;
    }
    return v;
}

vec *vecNewGrowable(uint32_t initialCapacity, vecError *err) {
    return vecNewGrowableCustom(initialCapacity, vecDefaultGrowthPolicy(), err);
}

vec *vecNewGrowableCustom(uint32_t initialCapacity, vecGrowthPolicy policy,
                          vecError *err) {
    vec *v = vecNew(initialCapacity, err);
    if (!v) {
        return NULL;
    }

    v->growable = true;
    v->growth = policy;

    if (err) {
        *err = VEC_OK;
    }
    return v;
}

void vecFree(vec *v) {
    if (!v) {
        return;
    }

    /* Retired slot buffers live exactly as long as the vec (teardown
     * is single-threaded; no walker can outlive the vec's owner). */
    for (uint32_t i = 0; i < v->retiredCount; i++) {
        free(v->retired[i]);
    }
    free(v->retired);
    free(vecSlots_(v));
    free(v);
}

/* ====================================================================
 * Vector Information
 * ==================================================================== */

uint32_t vecCount(const vec *v) {
    return v ? vecCountWalker_(v) : 0;
}

uint32_t vecCapacity(const vec *v) {
    return v ? vecCap_(v) : 0;
}

bool vecIsEmpty(const vec *v) {
    return v ? (vecCountWalker_(v) == 0) : true;
}

bool vecIsFull(const vec *v) {
    return v ? (vecCountWalker_(v) >= vecCap_(v)) : true;
}

bool vecIsGrowable(const vec *v) {
    return v ? v->growable : false;
}

/* ====================================================================
 * Vector Modification
 * ==================================================================== */

/* Grow the slot buffer to newCapacity (already validated > current).
 *
 * Flagged vecs (retireSlotBuffers) take the retire path: allocate
 * fresh, copy, PARK the old buffer — never realloc, because realloc
 * may free-and-move under an unlocked reader's loaded pointer.  A
 * park-bookkeeping allocation failure refuses the grow (the old
 * buffer stays live and authoritative), which is the safe direction:
 * no path may ever free a buffer a concurrent walker could hold. */
static vecError vecGrowSlots_(vec *v, uint32_t newCapacity) {
    if (!v->retireSlotBuffers) {
        uint64_t *newData =
            realloc(vecSlots_(v), newCapacity * sizeof(uint64_t));
        if (!newData) {
            return VEC_ERROR_NOMEM;
        }
        memset(newData + vecCap_(v), 0,
               (newCapacity - vecCap_(v)) * sizeof(uint64_t));
        vecSlotsSet_(v, newData);
        vecCapSet_(v, newCapacity);
        return VEC_OK;
    }
    if (v->retiredCount == v->retiredCap) {
        const uint32_t ncap = v->retiredCap ? v->retiredCap * 2u : 4u;
        uint64_t **grown = realloc(v->retired, ncap * sizeof(*v->retired));
        if (!grown) {
            return VEC_ERROR_NOMEM;
        }
        v->retired = grown;
        v->retiredCap = ncap;
    }
    uint64_t *newData = malloc(newCapacity * sizeof(uint64_t));
    if (!newData) {
        return VEC_ERROR_NOMEM;
    }
    memcpy(newData, vecSlots_(v), vecCap_(v) * sizeof(uint64_t));
    memset(newData + vecCap_(v), 0,
           (newCapacity - vecCap_(v)) * sizeof(uint64_t));
    v->retired[v->retiredCount++] = vecSlots_(v);
    vecSlotsSet_(v, newData);
    vecCapSet_(v, newCapacity);
    return VEC_OK;
}

void vecSetRetireSlotBuffers(vec *v, bool on) {
    if (v) {
        v->retireSlotBuffers = on;
    }
}

uint32_t vecRetiredSlotBufferCount(const vec *v) {
    return v ? v->retiredCount : 0;
}

vecError vecReserve(vec *v, uint32_t newCapacity) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (newCapacity > VEC_MAX_CAPACITY) {
        return VEC_ERROR_INVALID;
    }

    /* Don't shrink */
    if (newCapacity <= vecCap_(v)) {
        return VEC_OK;
    }

    return vecGrowSlots_(v, newCapacity);
}

vecError vecPush(vec *v, uint64_t value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    /* Check if we need to grow */
    if (vecCountOwner_(v) >= vecCap_(v)) {
        if (!v->growable) {
            return VEC_ERROR_FULL;
        }

        /* Calculate new capacity */
        uint32_t newCapacity = calculateGrowth(vecCap_(v), v->growth);
        if (newCapacity <= vecCap_(v)) {
            /* Already at max capacity */
            return VEC_ERROR_FULL;
        }

        const vecError gerr = vecGrowSlots_(v, newCapacity);
        if (gerr != VEC_OK) {
            return gerr;
        }
    }

    /* Add element.  THE append edge: the slot write lands first and the
     * count that exposes it is published second, so a walker that sees
     * the new count is guaranteed the element behind it. */
    const uint32_t n = vecCountOwner_(v);
    vecSlots_(v)[n] = value;
    vecCountPublish_(v, n + 1);
    return VEC_OK;
}

vecError vecPushUnique(vec *v, uint64_t value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (vecContains(v, value)) {
        return VEC_ERROR_EXISTS;
    }

    return vecPush(v, value);
}

vecError vecPop(vec *v, uint64_t *value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (vecCountOwner_(v) == 0) {
        return VEC_ERROR_EMPTY;
    }

    if (value) {
        *value = vecSlots_(v)[vecCountOwner_(v) - 1];
    }

    vecCountPublish_(v, vecCountOwner_(v) - 1);
    return VEC_OK;
}

vecError vecInsert(vec *v, uint32_t index, uint64_t value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (index > vecCountOwner_(v)) {
        return VEC_ERROR_BOUNDS;
    }

    /* For now, insert doesn't auto-grow. Use push instead. */
    if (vecCountOwner_(v) >= vecCap_(v)) {
        return VEC_ERROR_FULL;
    }

    /* Shift elements right */
    if (index < vecCountOwner_(v)) {
        memmove(&vecSlots_(v)[index + 1], &vecSlots_(v)[index],
                (vecCountOwner_(v) - index) * sizeof(uint64_t));
    }

    vecSlots_(v)[index] = value;
    vecCountPublish_(v, vecCountOwner_(v) + 1);

    return VEC_OK;
}

vecError vecRemove(vec *v, uint32_t index, uint64_t *value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (index >= vecCountOwner_(v)) {
        return VEC_ERROR_BOUNDS;
    }

    if (value) {
        *value = vecSlots_(v)[index];
    }

    /* THE shrink edge, published BEFORE the shift that implements it.
     * A removal rewrites published slots, so it is owner-only by
     * contract (see the protocol note at the top) — but retiring the
     * tail first is still strictly better than retiring it last: an
     * out-of-contract walker then reads a stale in-bounds slot rather
     * than the duplicate the shift leaves behind. */
    const uint32_t n = vecCountOwner_(v);
    vecCountPublish_(v, n - 1);

    if (index < n - 1) {
        memmove(&vecSlots_(v)[index], &vecSlots_(v)[index + 1],
                (n - index - 1) * sizeof(uint64_t));
    }

    return VEC_OK;
}

uint32_t vecRemoveValue(vec *v, uint64_t value) {
    if (!v) {
        return 0;
    }

    uint32_t removed = 0;

    /* Search backwards to avoid iterator invalidation */
    for (uint32_t i = vecCountOwner_(v); i > 0; i--) {
        if (vecSlots_(v)[i - 1] == value) {
            vecRemove(v, i - 1, NULL);
            removed++;
        }
    }

    return removed;
}

vecError vecRemoveFirst(vec *v, uint64_t value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    for (uint32_t i = 0; i < vecCountOwner_(v); i++) {
        if (vecSlots_(v)[i] == value) {
            return vecRemove(v, i, NULL);
        }
    }

    return VEC_ERROR_NOTFOUND;
}

void vecClear(vec *v) {
    if (v) {
        vecCountPublish_(v, 0);
        /* Optionally zero memory for security */
        memset(vecSlots_(v), 0, vecCap_(v) * sizeof(uint64_t));
    }
}

vecError vecShrinkToFit(vec *v) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    /* Retire-flagged vecs (membership vecs walked lock-free off the
     * rpc thread) NEVER relocate their slot buffer outside the parking
     * path in vecGrowSlots_ — a shrink here would free-and-move the
     * base under an unlocked walker, silently bypassing the entire
     * retire design.  Keeping the slack is the safe direction; report
     * success (shrink is best-effort by contract). */
    if (v->retireSlotBuffers) {
        return VEC_OK;
    }

    if (vecCountOwner_(v) == vecCap_(v)) {
        return VEC_OK; /* Already fits */
    }

    /* Reallocate data array to exact size */
    uint32_t newCapacity = vecCountOwner_(v) > 0 ? vecCountOwner_(v) : 1;
    uint64_t *newData = realloc(vecSlots_(v), newCapacity * sizeof(uint64_t));
    if (!newData) {
        /* Shrink failure is not critical */
        return VEC_OK;
    }

    vecSlotsSet_(v, newData);
    vecCapSet_(v, newCapacity);

    return VEC_OK;
}

/* ====================================================================
 * Vector Access
 * ==================================================================== */

vecError vecGet(const vec *v, uint32_t index, uint64_t *value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (index >= vecCountWalker_(v)) {
        return VEC_ERROR_BOUNDS;
    }

    if (value) {
        *value = vecSlots_(v)[index];
    }

    return VEC_OK;
}

vecError vecSet(vec *v, uint32_t index, uint64_t value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (index >= vecCountOwner_(v)) {
        return VEC_ERROR_BOUNDS;
    }

    vecSlots_(v)[index] = value;
    return VEC_OK;
}

uint64_t *vecData(const vec *v) {
    if (!v || vecCountWalker_(v) == 0) {
        return NULL;
    }

    return vecSlots_(v);
}

vecError vecFirst(const vec *v, uint64_t *value) {
    return vecGet(v, 0, value);
}

vecError vecLast(const vec *v, uint64_t *value) {
    if (!v) {
        return VEC_ERROR_EMPTY;
    }

    /* ONE acquire, and the index derived from it — re-loading the count
     * for the subscript would let the emptiness test and the subscript
     * disagree about which vec they are talking about. */
    const uint32_t n = vecCountWalker_(v);
    if (n == 0) {
        return VEC_ERROR_EMPTY;
    }

    if (value) {
        *value = vecSlots_(v)[n - 1];
    }

    return VEC_OK;
}

/* ====================================================================
 * Vector Search & Query
 * ==================================================================== */

vecError vecFind(const vec *v, uint64_t value, uint32_t *index) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    for (uint32_t i = 0; i < vecCountWalker_(v); i++) {
        if (vecSlots_(v)[i] == value) {
            if (index) {
                *index = i;
            }
            return VEC_OK;
        }
    }

    return VEC_ERROR_NOTFOUND;
}

bool vecContains(const vec *v, uint64_t value) {
    return vecFind(v, value, NULL) == VEC_OK;
}

uint32_t vecCountValue(const vec *v, uint64_t value) {
    if (!v) {
        return 0;
    }

    uint32_t count = 0;
    for (uint32_t i = 0; i < vecCountWalker_(v); i++) {
        if (vecSlots_(v)[i] == value) {
            count++;
        }
    }

    return count;
}

/* ====================================================================
 * Vector Iteration
 * ==================================================================== */

vecIter vecIterator(const vec *v) {
    return (vecIter){
        .v = v,
        .index = 0,
        .valid = (v != NULL && vecCountWalker_(v) > 0),
    };
}

bool vecIterHasNext(const vecIter *it) {
    return it && it->valid && it->v && it->index < vecCountWalker_(it->v);
}

bool vecIterNext(vecIter *it, uint64_t *value) {
    if (!vecIterHasNext(it)) {
        return false;
    }

    if (value) {
        *value = vecSlots_(it->v)[it->index];
    }

    it->index++;

    /* Check if still valid after increment */
    if (it->index >= vecCountWalker_(it->v)) {
        it->valid = false;
    }

    return true;
}

void vecForEach(const vec *v, vecForEachFn fn, void *userData) {
    if (!v || !fn) {
        return;
    }

    for (uint32_t i = 0; i < vecCountWalker_(v); i++) {
        fn(vecSlots_(v)[i], userData);
    }
}

/* ====================================================================
 * Pointer Vector Implementation
 *
 * These are simple wrappers that cast between void* and uint64_t.
 * On 64-bit systems this is direct. On 32-bit, we waste space but
 * maintain compatibility and simplicity.
 * ==================================================================== */

vecPtr *vecPtrNew(uint32_t capacity, vecError *err) {
    return (vecPtr *)vecNew(capacity, err);
}

vecPtr *vecPtrNewGrowable(uint32_t initialCapacity, vecError *err) {
    return (vecPtr *)vecNewGrowable(initialCapacity, err);
}

vecPtr *vecPtrNewGrowableCustom(uint32_t initialCapacity,
                                vecGrowthPolicy policy, vecError *err) {
    return (vecPtr *)vecNewGrowableCustom(initialCapacity, policy, err);
}

void vecPtrFree(vecPtr *v) {
    vecFree((vec *)v);
}

uint32_t vecPtrCount(const vecPtr *v) {
    return vecCount((const vec *)v);
}

uint32_t vecPtrCapacity(const vecPtr *v) {
    return vecCapacity((const vec *)v);
}

bool vecPtrIsEmpty(const vecPtr *v) {
    return vecIsEmpty((const vec *)v);
}

bool vecPtrIsFull(const vecPtr *v) {
    return vecIsFull((const vec *)v);
}

bool vecPtrIsGrowable(const vecPtr *v) {
    return vecIsGrowable((const vec *)v);
}

vecError vecPtrPush(vecPtr *v, void *value) {
    return vecPush((vec *)v, (uintptr_t)value);
}

void vecPtrSetRetireSlotBuffers(vecPtr *v, bool on) {
    vecSetRetireSlotBuffers((vec *)v, on);
}

uint32_t vecPtrRetiredSlotBufferCount(const vecPtr *v) {
    return vecRetiredSlotBufferCount((const vec *)v);
}

vecError vecPtrPushUnique(vecPtr *v, void *value) {
    if (!v) {
        return VEC_ERROR_NULL;
    }

    if (vecPtrContains(v, value)) {
        return VEC_ERROR_EXISTS;
    }

    return vecPtrPush(v, value);
}

vecError vecPtrPop(vecPtr *v, void **value) {
    uint64_t val;
    vecError err = vecPop((vec *)v, &val);
    if (err == VEC_OK && value) {
        *value = (void *)(uintptr_t)val;
    }
    return err;
}

vecError vecPtrInsert(vecPtr *v, uint32_t index, void *value) {
    return vecInsert((vec *)v, index, (uintptr_t)value);
}

vecError vecPtrRemove(vecPtr *v, uint32_t index, void **value) {
    uint64_t val;
    vecError err = vecRemove((vec *)v, index, &val);
    if (err == VEC_OK && value) {
        *value = (void *)(uintptr_t)val;
    }
    return err;
}

uint32_t vecPtrRemoveValue(vecPtr *v, void *value) {
    return vecRemoveValue((vec *)v, (uintptr_t)value);
}

vecError vecPtrRemoveFirst(vecPtr *v, void *value) {
    return vecRemoveFirst((vec *)v, (uintptr_t)value);
}

void vecPtrClear(vecPtr *v) {
    vecClear((vec *)v);
}

vecError vecPtrReserve(vecPtr *v, uint32_t newCapacity) {
    return vecReserve((vec *)v, newCapacity);
}

vecError vecPtrShrinkToFit(vecPtr *v) {
    return vecShrinkToFit((vec *)v);
}

vecError vecPtrGet(const vecPtr *v, uint32_t index, void **value) {
    uint64_t val;
    vecError err = vecGet((const vec *)v, index, &val);
    if (err == VEC_OK && value) {
        *value = (void *)(uintptr_t)val;
    }
    return err;
}

vecError vecPtrSet(vecPtr *v, uint32_t index, void *value) {
    return vecSet((vec *)v, index, (uintptr_t)value);
}

void **vecPtrData(const vecPtr *v) {
    return (void **)vecData((const vec *)v);
}

vecError vecPtrFirst(const vecPtr *v, void **value) {
    uint64_t val;
    vecError err = vecFirst((const vec *)v, &val);
    if (err == VEC_OK && value) {
        *value = (void *)(uintptr_t)val;
    }
    return err;
}

vecError vecPtrLast(const vecPtr *v, void **value) {
    uint64_t val;
    vecError err = vecLast((const vec *)v, &val);
    if (err == VEC_OK && value) {
        *value = (void *)(uintptr_t)val;
    }
    return err;
}

vecError vecPtrFind(const vecPtr *v, void *value, uint32_t *index) {
    return vecFind((const vec *)v, (uintptr_t)value, index);
}

bool vecPtrContains(const vecPtr *v, void *value) {
    return vecContains((const vec *)v, (uintptr_t)value);
}

uint32_t vecPtrCountValue(const vecPtr *v, void *value) {
    return vecCountValue((const vec *)v, (uintptr_t)value);
}

vecPtrIter vecPtrIterator(const vecPtr *v) {
    vecIter it = vecIterator((const vec *)v);
    return (vecPtrIter){
        .v = v,
        .index = it.index,
        .valid = it.valid,
    };
}

bool vecPtrIterHasNext(const vecPtrIter *it) {
    return vecIterHasNext((const vecIter *)it);
}

bool vecPtrIterNext(vecPtrIter *it, void **value) {
    uint64_t val;
    bool result = vecIterNext((vecIter *)it, &val);
    if (result && value) {
        *value = (void *)(uintptr_t)val;
    }
    return result;
}

void vecPtrForEach(const vecPtr *v, vecPtrForEachFn fn, void *userData) {
    if (!v || !fn) {
        return;
    }

    /* A POINTER vec's zero slot is NULL, never an element: a clear
     * publishes the shrunk count BEFORE it zeroes the slots (vecClear),
     * so a walker that loaded the count one instruction earlier reads
     * a slot being zeroed.  The generic vecForEach cannot filter zero
     * (a value vec may hold it legitimately); this wrapper can, and
     * every callback in the tree then receives an element or nothing —
     * the rule the identity-filtered walkers already keep by hand. */
    const vec *base = (const vec *)v;
    for (uint32_t i = 0; i < vecCountWalker_(base); i++) {
        void *element = (void *)(uintptr_t)vecSlots_(base)[i];
        if (element) {
            fn(element, userData);
        }
    }
}

/* vi:ai et sw=4 ts=4: */
