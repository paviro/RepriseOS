/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright 2026 the RepriseOS and RevolaOS authors.
 */

/* After the library import Apple grows the shared block cache (audio read-ahead,
 * eApp memory, block-backed heaps) to max(heap total - import cost - 14 MiB,
 * 14 MiB) and never shrinks it. Once the library costs more than about 24 MiB the
 * 14 MiB floor takes the heap the reserve was meant to keep free and the UI fails
 * its allocations. Hard disks keep the native sizes, since a smaller read-ahead
 * means more spin-ups. Flash refills at no spin-up cost, so it keeps a larger
 * reserve of free heap and a 6 MiB floor: 2 MiB of read-ahead, the UI's two
 * blocks, the main-menu showcases, and artwork clients that share their blocks,
 * such as Cover Flow's. */

#include "internal.h"
#include "memory.h"
#include "../../rvx-sdk/rv_api.h"
#include "../../rvx-sdk/rv_sites.h"
#include "../../rvx-sdk/osos-2.0.5.h"

#define NOP 0xe1a00000u

/* Sorted orders of the library that Apple builds itself during the import: 2
 * copies the database order, and 22, 26 and 29 serve the playlist import.
 * Nothing reads them while browsing and a later request rebuilds the same order,
 * so the import's end releases them (4 bytes per track each). Orders read from
 * the iTunesDB stay: a rebuild would sort them with Apple's collation instead of
 * the order iTunes wrote. */
static void release_import_orders(uint8_t *owner)
{
    static const uint8_t built_orders[] = {2, 22, 26, 29};
    struct MediaList **slot =
        owner ? RV_FIELD(owner, MediaBrowser_library, struct MediaList **) : 0;
    struct MediaList *library = slot ? *slot : 0;
    if (!library)
        return;
    for (u32 i = 0; i < sizeof built_orders; i++)
        NATIVE_CALL(MediaList_InvalidateOrderCache)(library, built_orders[i]);
}

/* The size chosen after the import. */
static u32 import_cache_bytes;

/* Records share TrackData_default_extension until SongRecord_EnsurePrivateExtension
 * gives one its own slot, which the importer does before it reads an MHOD 14, 16, 17,
 * 19 or 20 string, even an empty one, and some database writers put empty MHOD 19 and
 * 20 on every track. An own extension whose fields are all zero reads the same as the
 * shared one, so it goes back to the pool and the record points at the shared one again
 * (48 bytes per track; a chunk is freed with its last slot). */
static void release_empty_extensions(uint8_t *owner)
{
    uint8_t *track_data =
        owner ? RV_FIELD(owner, MediaBrowser_track_data, uint8_t *) : 0;
    if (!track_data)
        return;
    void *pool = RV_FIELD(track_data, TrackData_extension_pool, void *);
    uint8_t *shared = track_data + TrackData_default_extension;
    for (uint8_t *record = RV_FIELD(track_data, TrackData_records, uint8_t *); record;
         record = RV_FIELD(record, MediaRecord_next, uint8_t *)) {
        uint8_t *extension = RV_FIELD(record, MediaRecord_extension, uint8_t *);
        if (!extension || extension == shared)
            continue;
        uint32_t used = 0;
        for (uint32_t i = SongRecordExtension_podcast_url;
             i < SongRecordExtension_bytes; i++)
            used |= extension[i];
        if (used)
            continue;
        RV_FIELD(record, MediaRecord_extension, uint8_t *) = shared;
        NATIVE_CALL(FixedPool_Free)(pool, extension);
    }
}

/* The import looks up playlist tracks by id in the record index (4 bytes per track).
 * TrackData_FindRecordByTrackId and TrackData_GetRecordIndexByDbid, its only readers,
 * build it again when it is missing. OnTheGo_WritePlaylistInfo (from System_SaveAll on
 * the UI task at a play/pause event or disk mode, and from one unnamed caller) and
 * GeniusPlaylist_WriteFile (the Genius save from the UI) call the second; with too
 * little heap for the index they write -1 indices. TrackData_LinkRecord and
 * SongRecord_Destroy free the index again, so it is resident only between a writer's
 * rebuild and the next record change. */
static void release_record_index(uint8_t *owner)
{
    uint8_t *track_data =
        owner ? RV_FIELD(owner, MediaBrowser_track_data, uint8_t *) : 0;
    if (track_data)
        NATIVE_CALL(TrackData_FreeRecordIndex)(track_data);
}

/* Runs once the import has built every list, so it also drops what the import alone
 * used; what that frees comes off the import cost the cache is sized by. */
static u32 block_cache_budget(u32 heap_total, u32 import_cost, u32 owner,
                              const void *next)
{
    (void)next;
    uint32_t free_before =
        RV_FIELD(*(void **)ADDR_MainHeap, MainHeap_free_bytes, uint32_t);
    release_import_orders((uint8_t *)owner);
    release_empty_extensions((uint8_t *)owner);
    release_record_index((uint8_t *)owner);
    pager_page_orders((uint8_t *)owner);
    uint32_t free_after =
        RV_FIELD(*(void **)ADDR_MainHeap, MainHeap_free_bytes, uint32_t);
    import_cost = rvx_import_cost(import_cost, free_before, free_after);
    import_cache_bytes =
        rvx_block_cache_size(heap_total, import_cost,
                             rvx_storage_is_flash((const uint16_t *)ADDR_ATA_Identify));
    return import_cache_bytes;
}

static const struct rvx_hook cache_budget_hooks[] = {
    {RV_SITE_BlockCache_ImportCost_word, (u32)block_cache_budget, 0,
     RV_HOOK_MODE_REPLACE, 0},
    {RV_SITE_BlockCache_ReserveNative_word, NOP, 0, RV_HOOK_MODE_REPLACE, 0},
    {RV_SITE_BlockCache_FloorTest_word, NOP, 0, RV_HOOK_MODE_REPLACE, 0},
    {RV_SITE_BlockCache_FloorSet_word, NOP, 0, RV_HOOK_MODE_REPLACE, 0},
};

/* Called with r0 = cache bytes - 10 MiB, as Apple computes it; may be negative. */
static u32 read_ahead(u32 over_reserve, const void *next)
{
    (void)next;
    return rvx_media_read_ahead(over_reserve + RVX_PLAYER_RESERVE);
}

static const struct rvx_hook read_ahead_hooks[] = {
    {RV_SITE_MediaPlayer_ReadAheadMinTest_word, (u32)read_ahead, 0,
     RV_HOOK_MODE_REPLACE, 0},
    {RV_SITE_MediaPlayer_ReadAheadMinSet_word, NOP, 0, RV_HOOK_MODE_REPLACE, 0},
};

/* Apple rounds fixed-pool slots to 16 bytes; 8 keeps the 36-byte ArtworkDB
 * thumbnail records in 40-byte slots instead of 48. */
static const struct rvx_hook pool_hooks[] = {
    {RV_SITE_FixedPool_SlotRoundAdd_word, 0xe2840007u, 0, RV_HOOK_MODE_REPLACE,
     0}, /* add r0, r4, #7 */
    {RV_SITE_FixedPool_SlotRoundMask_word, 0xe3c00007u, 0, RV_HOOK_MODE_REPLACE,
     0}, /* bic r0, r0, #7 */
};

/* Client ring: each node {next, previous, client **}. Clients with a weight share
 * their blocks with the rebalancer; the others keep max(held, desired). */
static u32 kept_blocks(uint8_t *cache, uint8_t *skip)
{
    u32 block_bytes = RV_FIELD(cache, BlockCache_block_bytes, u32);
    u32 kept = 0;
    void **ring = RV_FIELD(cache, BlockCache_clients, void **);
    for (void **node = ring[0]; node != ring; node = node[0]) {
        uint8_t *client = *(uint8_t **)node[2];
        if (!client || client == skip || RV_FIELD(client, BlockCacheClient_weight, u32))
            continue;
        u32 desired =
            (RV_FIELD(client, BlockCacheClient_desired_bytes, u32) + block_bytes - 1) /
            block_bytes;
        u32 held = RV_FIELD(client, BlockCacheClient_block_count, u32);
        kept += held > desired ? held : desired;
    }
    return kept;
}

static int grown_for_game;

/* Before Apple's acquire: grow the cache so the game's blocks fit beside what the
 * other clients keep, as far as the heap allows. */
static u32 game_blocks_acquire(u32 manager, const void *next)
{
    uint8_t *cache = NATIVE_CALL(BlockCache_Get)();
    u32 block_bytes = cache ? RV_FIELD(cache, BlockCache_block_bytes, u32) : 0;
    if (block_bytes) {
        uint8_t **client_slot =
            RV_FIELD((uint8_t *)manager, EAppBlockManager_client, uint8_t **);
        NATIVE_CALL(Mutex_Lock)(cache + BlockCache_lock);
        u32 total = RV_FIELD(cache, BlockCache_total_blocks, u32);
        u32 kept = kept_blocks(cache, client_slot ? *client_slot : 0);
        NATIVE_CALL(Mutex_Unlock)(cache + BlockCache_lock);
        u32 request =
            RV_FIELD((uint8_t *)manager, EAppBlockManager_request_blocks, u32);
        u32 add = rvx_block_cache_shortfall(
            total, kept, request,
            RV_FIELD(*(void **)ADDR_MainHeap, MainHeap_free_bytes, u32), block_bytes);
        if (add) {
            NATIVE_CALL(BlockCache_Grow)((total + add) * block_bytes);
            grown_for_game = 1;
        }
    }
    return rvx_next(next, manager, 0, 0, 0, 0, 0);
}

/* After Apple's release: free unassigned blocks above the import size, as
 * BlockCache_Trim does but without waiting for pending requests, which the
 * rebalancer is still serving while the game's blocks come back. */
static u32 game_blocks_release(u32 manager, const void *next)
{
    u32 result = rvx_next(next, manager, 0, 0, 0, 0, 0);
    uint8_t *cache = NATIVE_CALL(BlockCache_Get)();
    u32 block_bytes = cache ? RV_FIELD(cache, BlockCache_block_bytes, u32) : 0;
    if (!grown_for_game || !block_bytes)
        return result;
    grown_for_game = 0;
    NATIVE_CALL(Mutex_Lock)(cache + BlockCache_lock);
    u32 keep = import_cache_bytes / block_bytes;
    u32 total = RV_FIELD(cache, BlockCache_total_blocks, u32);
    u32 extra = total > keep ? total - keep : 0;
    u32 free_before = RV_FIELD(cache, BlockCache_free_count, u32);
    if (extra > free_before)
        extra = free_before;
    /* Each free node is {tag, next, previous, block}; the list head has the same
     * shape with the node count at +0x10. Erase takes the address of the variable
     * holding the node, checks the node's tag against the list's, unlinks and
     * frees it, runs the block's destructor, and stores the next node through
     * out_next; passing the same variable for both walks the list. */
    void *list = cache + BlockCache_free_blocks;
    void *node = RV_FIELD(cache, BlockCache_free_blocks + 4, void *); /* list.first */
    for (u32 i = 0; i < extra && node != list; i++)
        NATIVE_CALL(BlockList_Erase)(&node, list, &node);
    RV_FIELD(cache, BlockCache_total_blocks, u32) -=
        free_before - RV_FIELD(cache, BlockCache_free_count, u32);
    NATIVE_CALL(BlockCache_PostRebalance)(cache, 0);
    NATIVE_CALL(Mutex_Unlock)(cache + BlockCache_lock);
    return result;
}

static const struct rvx_hook game_hooks[] = {
    {RV_SITE_EAppBlocks_Acquire_call, (u32)game_blocks_acquire, 0, RV_HOOK_MODE_FILTER,
     0},
    {RV_SITE_EAppBlocks_Release_call, (u32)game_blocks_release, 0, RV_HOOK_MODE_FILTER,
     0},
};

/* A game that built its own playback list leaves the App's and the Now Playing
 * model's current items on a record of that list. The game's teardown frees the
 * list and tells neither, so both point into freed memory until the next
 * current-item event. Play in that window reads freed memory. After every game
 * end the UI task runs both refreshes. Each copies the player's current item, or
 * drops its own when the player has none. The reset may run twice for one game
 * end. */
static u32 reset_after_game(u32 service, const void *next)
{
    u32 result = rvx_next(next, service, 0, 0, 0, 0, 0);
    /* Replacing the list leaves the player's index at -1, so App_SyncCurrentItem
     * sees a changed index whenever the App's item came from the old list. */
    void *app = *(void **)ADDR_App;
    if (app)
        NATIVE_CALL(App_SyncCurrentItem)(app);
    /* NowPlayingModel_Get would create the model; one that does not exist yet
     * holds no item. */
    void *model = *(void **)ADDR_NowPlayingModel_Instance;
    if (model)
        NATIVE_CALL(NowPlayingModel_RefreshCurrentItem)(model);
    return result;
}

static const struct rvx_hook game_end_hook = {
    RV_SITE_GamesService_ResetAfterGame_entry, (u32)reset_after_game, 0,
    RV_HOOK_MODE_FILTER, 0};

/* The showcases (the pane covers of Music, Videos, Podcasts and Photos) share a fixed
 * MediaArtworkProvider_showcase_blocks, 12 with Apple's tables, that their sessions
 * hold without giving any back. Showcases with few albums take all the blocks they
 * need first, and the others share the rest. At the flash floor that is the whole
 * cache, and a screen with its own artwork client waits for a block forever (Genius
 * Mixes hangs the UI). After Apple's split the budgets shrink to what the cache can
 * spare, and each shrunk window to what its budget holds; a showcase pages through
 * all its albums, a smaller window at a time.
 *
 * morgenman found the Genius Mixes hang on a 47,000-track flash library (#110). */
static u32 load_showcases(u32 provider, const void *next)
{
    u32 result = rvx_next(next, provider, 0, 0, 0, 0, 0);
    uint8_t *cache = NATIVE_CALL(BlockCache_Get)();
    u32 block_bytes = cache ? RV_FIELD(cache, BlockCache_block_bytes, u32) : 0;
    if (!block_bytes)
        return result;
    u32 cap = rvx_showcase_blocks(
        RV_FIELD(cache, BlockCache_total_blocks, u32) * block_bytes, block_bytes,
        RV_FIELD(provider, MediaArtworkProvider_showcase_blocks, u32));
    uint8_t *showcases = (uint8_t *)provider + MediaArtworkProvider_showcases;
    uint8_t *windows = (uint8_t *)provider + MediaArtworkProvider_windows;
    u32 budgets[RVX_SHOWCASES];
    for (u32 i = 0; i < RVX_SHOWCASES; i++)
        budgets[i] = RV_FIELD(showcases + i * MediaArtworkShowcase_bytes,
                              MediaArtworkShowcase_block_budget, u32);
    rvx_showcase_clamp(budgets, cap);
    for (u32 i = 0; i < RVX_SHOWCASES; i++) {
        uint8_t *showcase = showcases + i * MediaArtworkShowcase_bytes;
        uint8_t *window = windows + i * MediaArtworkShowcase_bytes;
        if (RV_FIELD(showcase, MediaArtworkShowcase_block_budget, u32) == budgets[i])
            continue;
        RV_FIELD(showcase, MediaArtworkShowcase_block_budget, u32) = budgets[i];
        int32_t size = (int32_t)budgets[i] *
                       ((const int32_t *)ADDR_MediaArtworkShowcaseAlbumsPerBlock)[i];
        int32_t count = RV_FIELD(window, MediaArtworkShowcaseWindow_count, int32_t);
        if (size > count)
            size = count;
        int32_t start = RV_FIELD(window, MediaArtworkShowcaseWindow_start, int32_t);
        RV_FIELD(window, MediaArtworkShowcaseWindow_size, int32_t) = size;
        RV_FIELD(window, MediaArtworkShowcaseWindow_end, int32_t) = start + size - 1;
        RV_FIELD(window, MediaArtworkShowcaseWindow_current, int32_t) = start;
    }
    return result;
}

static const struct rvx_hook showcase_hook = {
    RV_SITE_MediaArtworkProvider_LoadShowcases_entry, (u32)load_showcases, 0,
    RV_HOOK_MODE_FILTER, 0};

#define ORDER_LIMIT 0x30 /* order slots in a MediaList */

/* Replaces Apple's position lookup, which keeps an index of (entry, position)
 * pairs sorted by address beside each order it is asked about: 8 bytes per entry,
 * as large as a play-all queue, asked twice per track change. Scanning the order
 * gives the same position. Returns the position, or -1 if absent, in r0. Apple's
 * function also returns the entry in r1, and none of its thirteen callers reads
 * it. */
static u32 entry_position(u32 entry, u32 order, u32 reverse_arg, const void *next)
{
    (void)next;
    uint8_t *list = entry ? RV_FIELD((uint8_t *)entry, MediaEntry_list, uint8_t *) : 0;
    if (!list || !RV_FIELD((uint8_t *)entry, MediaEntry_parent, void *) || !order)
        return UINT32_MAX;
    uint8_t reverse = (uint8_t)reverse_arg;
    NATIVE_CALL(MediaList_ResolveOrderMode)((struct MediaList *)list, &order, &reverse);
    if (!order || order > ORDER_LIMIT ||
        NATIVE_CALL(MediaList_BuildOrderIndex)((struct MediaList *)list, order))
        return UINT32_MAX;
    uint8_t *entries = RV_FIELD(list, MediaList_order_index + order * 4, uint8_t *);
    u32 count = RV_FIELD(entries, MediaOrder_count, u32);
    u32 *items = (u32 *)(entries + MediaOrder_entries);
    for (u32 i = 0; i < count; i++)
        if (items[i] == entry)
            return reverse ? count - i - 1 : i;
    return UINT32_MAX;
}

static const struct rvx_hook position_hook = {
    RV_SITE_MediaList_GetEntryOrderIndex_entry, (u32)entry_position, 0,
    RV_HOOK_MODE_REPLACE, 0};

/* An MHOD 52 body: sort type, track count, then a database-order position per track
 * from RVX_ORDER_POSITIONS. Apple reads it into the reader's 0x40000-byte buffer
 * and skips a larger one, so a list of more than 65,524 entries loses the orders
 * iTunes wrote and Apple sorts it with its own collation. A larger body is
 * read in chunks into a heap block, up to RVX_ORDER_LIMIT, a cap against corrupt
 * files (262,132 tracks, far more than the heap holds), and installed as Apple does:
 * the mode's caches dropped, a copy of the database order filled with the entries at
 * the given positions. */
#define ORDER_INDEX_NATIVE 0x40000u
#define ORDER_INDEX_LIMIT_WORD 0xe3510601u /* cmp r1, #RVX_ORDER_LIMIT */

static void install_order_index(struct MediaList *list, const uint32_t *body)
{
    uint32_t mode = NATIVE_CALL(ITunesDB_MapSortType)(body[0]);
    uint8_t *root = list ? RV_FIELD(list, MediaList_root, uint8_t *) : 0;
    /* MediaEntry_groups holds the widened track count (trackcount.c). */
    if (!root || body[1] != RV_FIELD(root, MediaEntry_groups, uint32_t) || !mode ||
        mode > ORDER_LIMIT)
        return;
    NATIVE_CALL(MediaList_InvalidateOrderCacheIfMode)(list, mode);
    uint8_t *order = NATIVE_CALL(MediaList_CopyOrderIndex)(list, 1);
    if (!order)
        return;
    const uint32_t *positions = body + RVX_ORDER_POSITIONS / 4;
    uint32_t *entries = (uint32_t *)(order + MediaOrder_entries);
    for (uint32_t i = 0; i < body[1]; i++) {
        struct MediaEntry *entry =
            NATIVE_CALL(MediaList_GetEntryByOrderIndex)(list, 1, 0, positions[i]);
        if (!entry) {
            NATIVE_CALL(MediaOrder_Free)(order);
            return;
        }
        entries[i] = (uint32_t)entry;
    }
    /* The invalidate emptied the slot, except for mode 1, whose order the copy rebuilt;
     * Apple leaks that one. */
    uint8_t **slot = &RV_FIELD(list, MediaList_order_index + mode * 4, uint8_t *);
    NATIVE_CALL(MediaOrder_Free)(*slot);
    *slot = order;
}

static uint32_t import_order_index(uint32_t reader, uint32_t list, uint32_t buffer,
                                   uint32_t bytes, const void *next)
{
    if (bytes <= ORDER_INDEX_NATIVE)
        return rvx_next(next, reader, list, buffer, bytes, 0, 0);
    if (bytes > RVX_ORDER_LIMIT)
        return NATIVE_CALL(ITunesDB_SkipImportBytes)((void *)reader, bytes);
    uint8_t *body = NATIVE_CALL(Heap_Allocate)(bytes);
    if (!body)
        return NATIVE_CALL(ITunesDB_SkipImportBytes)((void *)reader, bytes);
    uint32_t result = 0;
    for (uint32_t done = 0; done < bytes && !result;) {
        uint32_t step =
            bytes - done < ORDER_INDEX_NATIVE ? bytes - done : ORDER_INDEX_NATIVE;
        result = (uint32_t)NATIVE_CALL(ITunesDB_ReadImportBytes)((void *)reader,
                                                                 body + done, step);
        done += step;
    }
    if (!result && rvx_order_fits(bytes, ((const uint32_t *)body)[1]))
        install_order_index((struct MediaList *)list, (const uint32_t *)body);
    NATIVE_CALL(Heap_Free)(body);
    return result;
}

/* The limit rises only once the call reads into its own buffer: Apple's read refuses
 * more than 0x40000 bytes and the reader's buffer holds no more. */
static const struct rvx_hook order_index_call = {
    RV_SITE_ITunesDB_ImportPlaylistOrderIndex_call, (u32)import_order_index, 0,
    RV_HOOK_MODE_REPLACE, 0};
static const struct rvx_hook order_index_limit = {
    RV_SITE_ITunesDB_OrderIndexBytesLimit_word, ORDER_INDEX_LIMIT_WORD, 0,
    RV_HOOK_MODE_REPLACE, 0};

static void bind_all(const struct rvx_hook *hooks, u32 count)
{
    for (u32 i = 0; i < count; i++)
        rvx_bind_core(&hooks[i]);
}

void rvx_memory_bind(void)
{
    bind_all(cache_budget_hooks, 4);
    bind_all(read_ahead_hooks, 2);
    bind_all(pool_hooks, 2);
    rvx_pool_bind();
    pager_bind();
    rvx_queue_bind();
    rvx_browse_bind();
    rvx_compare_bind();
    rvx_import_bind();
    if (rvx_bind_core(&order_index_call) == OK)
        rvx_bind_core(&order_index_limit);
    bind_all(game_hooks, 2);
    rvx_bind_core(&game_end_hook);
    rvx_bind_core(&position_hook);
    rvx_bind_core(&showcase_hook);
}
