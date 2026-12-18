/* SPDX-License-Identifier: GPL-3.0-only */

/* FixedPool_Allocate takes the first chunk with a free slot, walking from the newest
 * chunk, and makes a chunk only after reaching the oldest, so filling a pool reads
 * every chunk header once per chunk it adds: a 100,000-track play queue (4,000 chunks)
 * reads about 8 million. FixedPool_Free walks from the newest chunk to the one holding
 * the slot. For pools whose walks grow long, two chunks are remembered: the one from
 * which the last full walk found every older chunk full, and the one that held the last
 * freed slot. A full newest chunk sends the allocation to the remembered chunk when it
 * has a free slot, before any walk; chunks are built, filled and freed as Apple does.
 * The slot comes from the remembered chunk where Apple would take the first free slot
 * of the walk; nothing reads a slot's position, the position scan in memory.c
 * replaces Apple's address index. artwork.c pushes a just-allocated slot back into
 * its chunk, which the allocation walk reached, so both remembered chunks stay
 * valid. */

#include "internal.h"
#include "memory.h"
#include "../../rvx-sdk/rv_api.h"
#include "../../rvx-sdk/rv_sites.h"
#include "../../rvx-sdk/osos-2.0.5.h"

#define HINTS 8
/* Chunks walked before a pool gets a hint; shorter walks keep Apple's path. */
#define HINT_WALK 32

#define CHUNK_FIELD(chunk, field, type) RV_FIELD(chunk, FixedPoolChunk_##field, type)

struct pool_hint {
    const uint8_t *pool;
    uint8_t *full_from; /* this chunk and every older one have no free slot */
    uint8_t *last_owner;
};

/* Pools of different tasks share the table, so every access runs with IRQs masked. */
static struct pool_hint hints[HINTS];
static uint32_t hint_victim;

static struct pool_hint *hint_find(const uint8_t *pool)
{
    for (uint32_t i = 0; i < HINTS; i++)
        if (hints[i].pool == pool)
            return &hints[i];
    return 0;
}

/* A copy of the pool's hint; both chunks are 0 when it has none. */
static struct pool_hint hint_read(const uint8_t *pool)
{
    struct pool_hint copy = {pool, 0, 0};
    uint32_t cpsr = cfw_rvx_lock();
    struct pool_hint *hint = hint_find(pool);
    if (hint)
        copy = *hint;
    cfw_rvx_unlock(cpsr);
    return copy;
}

/* Sets the pool's full_from, or after a free (owner set) clears it and remembers the
 * owner. With create, a pool without a hint takes the next slot of the table. */
static void hint_write(const uint8_t *pool, uint8_t *full_from, uint8_t *owner,
                       int freed, int create)
{
    uint32_t cpsr = cfw_rvx_lock();
    struct pool_hint *hint = hint_find(pool);
    if (!hint && create) {
        hint = &hints[hint_victim];
        hint_victim = (hint_victim + 1) % HINTS;
        hint->pool = pool;
        hint->full_from = 0;
        hint->last_owner = 0;
    }
    if (hint && freed) {
        hint->full_from = 0;
        hint->last_owner = owner;
    } else if (hint) {
        hint->full_from = full_from;
    }
    cfw_rvx_unlock(cpsr);
}

void rvx_pool_forget(const void *pool)
{
    uint32_t cpsr = cfw_rvx_lock();
    struct pool_hint *hint = hint_find(pool);
    if (hint)
        hint->pool = 0;
    cfw_rvx_unlock(cpsr);
}

static int chunk_holds(const uint8_t *chunk, const uint8_t *slot)
{
    return CHUNK_FIELD(chunk, first, uint8_t *) <= slot &&
           slot <= CHUNK_FIELD(chunk, last, uint8_t *);
}

/* A remembered chunk is a live chunk of this pool: FixedPool_FreeChunk leaves the
 * magic and pool words in the freed memory, so the counts and free list are checked
 * too. */
static int chunk_of(const uint8_t *chunk, const uint8_t *pool)
{
    if (!chunk || CHUNK_FIELD(chunk, magic, uint32_t) != FixedPoolChunk_Magic ||
        CHUNK_FIELD(chunk, pool, const uint8_t *) != pool ||
        CHUNK_FIELD(chunk, free, uint32_t) > CHUNK_FIELD(chunk, slots, uint32_t))
        return 0;
    const uint8_t *free_list = CHUNK_FIELD(chunk, free_list, const uint8_t *);
    return !free_list || chunk_holds(chunk, free_list);
}

static void *take_slot(uint8_t *pool, uint8_t *chunk)
{
    CHUNK_FIELD(chunk, free, uint32_t) -= 1;
    uint8_t *slot = CHUNK_FIELD(chunk, free_list, uint8_t *);
    CHUNK_FIELD(chunk, free_list, uint8_t *) = *(uint8_t **)slot;
    NATIVE_CALL(Memory_Zero)(slot, RV_FIELD(pool, FixedPool_slot_size, int32_t));
    return slot;
}

/* Apple's chunk: the slots chained through their first word, pushed at the head. */
static uint8_t *make_chunk(uint8_t *pool)
{
    uint32_t size = RV_FIELD(pool, FixedPool_slot_size, uint32_t);
    uint32_t slots = RV_FIELD(pool, FixedPool_slots, uint32_t);
    uint8_t *chunk =
        NATIVE_CALL(Heap_Allocate)(slots * size + FixedPoolChunk_AllocationBytes);
    if (!chunk)
        return 0;
    CHUNK_FIELD(chunk, magic, uint32_t) = FixedPoolChunk_Magic;
    CHUNK_FIELD(chunk, pool, uint8_t *) = pool;
    CHUNK_FIELD(chunk, slots, uint32_t) = slots;
    CHUNK_FIELD(chunk, free, uint32_t) = slots;
    uint8_t *slot = chunk + FixedPoolChunk_bytes;
    CHUNK_FIELD(chunk, first, uint8_t *) = slot;
    CHUNK_FIELD(chunk, last, uint8_t *) = slot + (slots - 1) * size;
    for (uint32_t i = 1; i < slots; i++, slot += size)
        *(uint8_t **)slot = slot + size;
    CHUNK_FIELD(chunk, free_list, uint8_t *) = CHUNK_FIELD(chunk, first, uint8_t *);
    *CHUNK_FIELD(chunk, last, uint8_t **) = 0;
    CHUNK_FIELD(chunk, next, uint8_t *) = RV_FIELD(pool, FixedPool_chunks, uint8_t *);
    RV_FIELD(pool, FixedPool_chunks, uint8_t *) = chunk;
    return chunk;
}

static void *pool_allocate(uint8_t *pool, const void *next)
{
    (void)next;
    if (!NATIVE_CALL(FixedPool_IsValid)(pool))
        return 0;
    /* full_from names an older chunk than the newest, so a free slot in the newest is
     * the walk's first result and needs no hint. */
    uint8_t *head = RV_FIELD(pool, FixedPool_chunks, uint8_t *);
    if (head && CHUNK_FIELD(head, free, uint32_t))
        return take_slot(pool, head);
    struct pool_hint hint = hint_read(pool);
    uint8_t *owner = chunk_of(hint.last_owner, pool) ? hint.last_owner : 0;
    uint32_t walked = 0;
    for (uint8_t *chunk = head; chunk && chunk != hint.full_from;
         chunk = CHUNK_FIELD(chunk, next, uint8_t *), walked++) {
        if (CHUNK_FIELD(chunk, free, uint32_t))
            return take_slot(pool, chunk);
        if (owner && CHUNK_FIELD(owner, free, uint32_t))
            return take_slot(pool, owner);
        owner = 0;
    }
    uint8_t *chunk = make_chunk(pool);
    if (!chunk)
        return 0;
    /* Every chunk older than the new one was full. */
    if (head)
        hint_write(pool, head, 0, 0, walked >= HINT_WALK);
    return take_slot(pool, chunk);
}

static void pool_free(uint8_t *pool, uint8_t *slot, const void *next)
{
    (void)next;
    if (!NATIVE_CALL(FixedPool_IsValid)(pool))
        return;
    /* A slot of the newest chunk is the walk's first result; full_from names an older
     * chunk, so such a free leaves the hint as it is. */
    uint8_t *head = RV_FIELD(pool, FixedPool_chunks, uint8_t *);
    struct pool_hint hint = {pool, 0, head};
    uint8_t *chunk = head;
    uint32_t walked = 0;
    if (!head || !chunk_holds(head, slot)) {
        hint = hint_read(pool);
        chunk = hint.last_owner;
        if (!chunk_of(chunk, pool) || !chunk_holds(chunk, slot)) {
            for (chunk = head; chunk;
                 chunk = CHUNK_FIELD(chunk, next, uint8_t *), walked++)
                if (chunk_holds(chunk, slot))
                    break;
            if (!chunk)
                return;
        }
    }
    uint32_t free = ++CHUNK_FIELD(chunk, free, uint32_t);
    if (free == CHUNK_FIELD(chunk, slots, uint32_t) &&
        (RV_FIELD(pool, FixedPool_chunks, uint8_t *) != chunk ||
         CHUNK_FIELD(chunk, next, uint8_t *))) {
        hint_write(pool, 0, 0, 1, 0);
        NATIVE_CALL(FixedPool_FreeChunk)(chunk);
        return;
    }
    *(uint8_t **)slot = CHUNK_FIELD(chunk, free_list, uint8_t *);
    CHUNK_FIELD(chunk, free_list, uint8_t *) = slot;
    /* A hint that names this chunk with full_from clear reads the same after the write;
     * a pool without a hint reads last_owner 0, so the compare also covers that case. */
    if (hint.last_owner != chunk || hint.full_from)
        hint_write(pool, 0, chunk, 1, walked >= HINT_WALK);
}

/* FixedPool_Destroy frees every chunk; FixedPool_Free is the only other caller of
 * FixedPool_FreeChunk. */
static void pool_destroy(uint8_t *pool, const void *next)
{
    rvx_pool_forget(pool);
    rvx_next(next, (uint32_t)pool, 0, 0, 0, 0, 0);
}

static const struct rvx_hook pool_walk_hooks[] = {
    {RV_SITE_FixedPool_Destroy_entry, (u32)pool_destroy, 0, RV_HOOK_MODE_FILTER, 0},
    {RV_SITE_FixedPool_Free_entry, (u32)pool_free, 0, RV_HOOK_MODE_REPLACE, 0},
    {RV_SITE_FixedPool_Allocate_entry, (u32)pool_allocate, 0, RV_HOOK_MODE_REPLACE, 0},
};

/* Hints name chunks: they hold while destroyed pools drop theirs and every free clears
 * full_from, so allocation is only replaced once both hooks are in. */
void rvx_pool_bind(void)
{
    for (uint32_t i = 0; i < 3; i++)
        if (rvx_bind_core(&pool_walk_hooks[i]) != OK)
            return;
}
