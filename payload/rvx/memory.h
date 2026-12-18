/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright 2026 the RepriseOS and RevolaOS authors.
 */
#pragma once
#include <stdint.h>

/* The sizes the memory rules choose, kept apart from the hooks so the host tests
 * can check them. memory.c has the reasoning. */

#define RVX_MIB (1024u * 1024u)
#define RVX_NATIVE_RESERVE (14u * RVX_MIB)
#define RVX_NATIVE_FLOOR (14u * RVX_MIB)
#define RVX_FLASH_RESERVE (24u * RVX_MIB)
#define RVX_FLASH_FLOOR (6u * RVX_MIB)
/* The native media-player read-ahead: max(cache - PLAYER_RESERVE, PLAYER_MIN). */
#define RVX_PLAYER_RESERVE (10u * RVX_MIB)
#define RVX_PLAYER_MIN (6u * RVX_MIB)
/* The eApp block manager's request for a game. */
#define RVX_GAME_BLOCKS (8u * RVX_MIB)
/* Read-ahead that still plays ALAC at 1 Mbps with seeking and skipping. */
#define RVX_PLAYER_FLOOR (2u * RVX_MIB)
/* Heap that growing the cache for a game leaves free for the game and the UI. */
#define RVX_GROW_HEAP_MARGIN (1u * RVX_MIB)
/* Cache the main-menu showcases leave for the UI's two blocks and for a screen that
 * opens its own artwork client, such as Genius Mixes. */
#define RVX_SHOWCASE_SPARE (2u * RVX_MIB)
#define RVX_SHOWCASES 4 /* music, video, podcast and photo */

/* Subtract only memory actually returned to the heap during import cleanup. */
static inline uint32_t rvx_import_cost(uint32_t cost, uint32_t before, uint32_t after)
{
    uint32_t freed = after > before ? after - before : 0;
    return cost > freed ? cost - freed : 0;
}

/* MHOD 52 stores the positions after a 48-byte header. */
#define RVX_ORDER_POSITIONS 0x30u
#define RVX_ORDER_LIMIT 0x100000u

static inline int rvx_order_fits(uint32_t bytes, uint32_t tracks)
{
    return bytes >= RVX_ORDER_POSITIONS && bytes <= RVX_ORDER_LIMIT &&
           tracks <= (bytes - RVX_ORDER_POSITIONS) / sizeof(uint32_t);
}

/* The block cache after the import: max(heap - import - reserve, floor). */
static inline uint32_t rvx_block_cache_size(uint32_t heap_total, uint32_t import_cost,
                                            int flash)
{
    uint32_t reserve = flash ? RVX_FLASH_RESERVE : RVX_NATIVE_RESERVE;
    uint32_t floor = flash ? RVX_FLASH_FLOOR : RVX_NATIVE_FLOOR;
    uint32_t size = heap_total > import_cost && heap_total - import_cost > reserve
                        ? heap_total - import_cost - reserve
                        : 0;
    return size < floor ? floor : size;
}

/* The media player's read-ahead for a cache of cache_bytes. The native minimum
 * shrinks only where a game would not fit beside it, which only the flash floor
 * reaches: on a hard disk the cache is at least 14 MiB and the result is Apple's. */
static inline uint32_t rvx_media_read_ahead(uint32_t cache_bytes)
{
    uint32_t minimum = RVX_PLAYER_MIN;
    if (cache_bytes < RVX_PLAYER_MIN + RVX_GAME_BLOCKS)
        minimum = cache_bytes > RVX_PLAYER_FLOOR + RVX_GAME_BLOCKS
                      ? cache_bytes - RVX_GAME_BLOCKS
                      : RVX_PLAYER_FLOOR;
    return cache_bytes > RVX_PLAYER_RESERVE + minimum ? cache_bytes - RVX_PLAYER_RESERVE
                                                      : minimum;
}

/* Blocks to add to a cache of total blocks so that request blocks fit beside the
 * kept blocks of clients that do not share theirs, leaving RVX_GROW_HEAP_MARGIN of
 * heap_free unused. */
static inline uint32_t rvx_block_cache_shortfall(uint32_t total, uint32_t kept,
                                                 uint32_t request, uint32_t heap_free,
                                                 uint32_t block_bytes)
{
    if (!block_bytes || kept + request <= total)
        return 0;
    uint32_t wanted = kept + request - total;
    uint32_t spare = heap_free > RVX_GROW_HEAP_MARGIN
                         ? (heap_free - RVX_GROW_HEAP_MARGIN) / block_bytes
                         : 0;
    return wanted < spare ? wanted : spare;
}

/* Blocks the main-menu showcases may hold in a cache of cache_bytes: Apple's native
 * total where it fits beside the read-ahead and RVX_SHOWCASE_SPARE (from a 10 MiB
 * cache up), else the blocks left beside them. */
static inline uint32_t rvx_showcase_blocks(uint32_t cache_bytes, uint32_t block_bytes,
                                           uint32_t native)
{
    if (!block_bytes)
        return native;
    uint32_t used = rvx_media_read_ahead(cache_bytes) + RVX_SHOWCASE_SPARE;
    uint32_t left = cache_bytes > used ? (cache_bytes - used) / block_bytes : 0;
    return left < native ? left : native;
}

/* Lowers the showcase budgets until they add up to at most cap, one block at a time
 * from the largest, leaving each showcase that has a budget at least one block. */
static inline void rvx_showcase_clamp(uint32_t budgets[RVX_SHOWCASES], uint32_t cap)
{
    for (;;) {
        uint32_t sum = 0, largest = 0;
        for (uint32_t i = 0; i < RVX_SHOWCASES; i++) {
            sum += budgets[i];
            if (budgets[i] > budgets[largest])
                largest = i;
        }
        if (sum <= cap || budgets[largest] <= 1)
            return;
        budgets[largest]--;
    }
}

/* Only enable the experimental pager for libraries beyond the largest
 * playable baseline. The count comes from the decoded mhlt header. */
static inline int rvx_page_library(uint32_t tracks, int flash)
{
    return flash && tracks > 70000;
}

static inline int rvx_page_span_fits(uint32_t used, uint32_t count, uint32_t slot,
                                     uint32_t capacity)
{
    return slot && used <= capacity && count <= (capacity - used) / slot;
}

void rvx_pool_forget(const void *pool);
void pager_bind(void);
void pager_page_orders(uint8_t *owner);
void pager_artwork_loaded(uint8_t *db);
void rvx_pool_bind(void);
void rvx_queue_bind(void);
void rvx_browse_bind(void);
void rvx_compare_bind(void);
void rvx_import_bind(void);
