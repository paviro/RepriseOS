/* SPDX-License-Identifier: GPL-3.0-only */

/* Pager prototype, emulator only. A window at PAGER_WINDOW is mapped with 4 KiB pages
 * backed by files in /Reprise/Cache, up to PAGER_FRAMES of them in RAM frames. The
 * title string cache's data moves into its area at the cache's first growth in the
 * import, the cache's entries into theirs after the import, each in its own area:
 * HeapBuffer_Resize changes their size in place (pages past the new end are dropped
 * and read as zero again), and freeing the area's address releases it. After the
 * import the library's large orders move to the order area and the ArtworkDB's
 * thumbnail records to the thumbnail area. A data abort on a window page from an SVC
 * task with IRQs enabled sends the task to pager_trampoline, which loads the page in
 * task context (pager_fill, blocking on the file read) and resumes the faulting
 * instruction. A frame's page is written back only when its hash changed. A failed
 * store of a move leaves its data in the heap (the title data, the entries, an order,
 * the thumbnail chains the store had not reached). A failed write-back, a failed page
 * read, a failed lock, or a page fault on a mapped page that repeats past STALE_LIMIT
 * ends on the panic screen with the counters in pager_state. */

#include "internal.h"
#include "memory.h"
#include "osos.h"
#include "native/path.h"
#include "../../rvx-sdk/rv_api.h"
#include "../../rvx-sdk/rv_sites.h"
#include "../../rvx-sdk/osos-2.0.5.h"

extern int (*cfw_pager_abort)(uint32_t *);

static int swap_write(void *file, const void *data, uint32_t size)
{
    uint32_t written = 0;
    return !osos_file_write(file, data, size, &written) && written == size;
}

#define PAGE 4096u
#define PAGER_WINDOW 0x40000000u
#define PAGER_WINDOW_BYTES (16u << 20)
#define PAGER_PAGES (PAGER_WINDOW_BYTES / PAGE)
#define PAGER_FRAMES 32
#define MAGIC 0x50475232u /* "PGR2" */
#define SWAP_FOLDER "/Reprise/Cache"
#define AREA_DATA 0
#define AREA_ENTRIES 1
#define AREA_ORDERS 2
#define AREA_POOL 3
#define AREAS 4
#define ORDER_FIRST 2048u
#define POOL_FIRST 3072u
#define POOL_PAGES (PAGER_PAGES - POOL_FIRST)
#define THUMB_STAGE 0x10000u
#define MAX_ORDERS 16
#define ORDER_MIN_BYTES 0x10000u
#define ORDER_LIMIT 0x30
#define TITLE_CACHE_NAME "TrackData::NameCache"
#define STATUS_BAD (-0x32)
#define STATUS_NO_MEMORY (-0x6c)
#define L1_ENTRY_FLAGS 0x11u /* coarse page table, domain 0 */
#define STALE_LIMIT 64

struct area {
    uint32_t first, pages; /* window pages */
    const char *path;
};

/* Title data, title entries, orders, artwork thumbnails. */
static const struct area areas[AREAS] = {
    {0, 1536, "/Reprise/Cache/titles.bin"},
    {1536, 512, "/Reprise/Cache/entries.bin"},
    {ORDER_FIRST, POOL_FIRST - ORDER_FIRST, "/Reprise/Cache/orders.bin"},
    {POOL_FIRST, POOL_PAGES, "/Reprise/Cache/thumbs.bin"},
};

struct buffer_area {
    uint8_t *buffer; /* the HeapBuffer whose data is the area, or null */
    uint32_t used;   /* pages under its capacity */
};

struct order_region {
    uint32_t first, pages; /* pages 0: unused */
};

struct pager {
    uint32_t magic;
    uint32_t pending_far, pending_pc, pending_cpsr,
        pending_busy; /* pager_arm.S offsets 4-16 */
    uint32_t window, pages, frames;
    int16_t *map;   /* page -> frame, -1 */
    int16_t *owner; /* frame -> page, -1 */
    uint32_t *sums;
    uint8_t *frame_base;
    uint32_t *tables;
    void *files[AREAS];
    uint32_t hand;
    uint32_t faults, fills, writebacks, refused, stale, setup_us;
    uint32_t fill_us, max_fill_us, write_us;
    uint32_t moved_bytes; /* bytes copied into the window by migrations */
    uint32_t migrations, resizes, drops, releases, zero_fills, written_pages;
    uint32_t *in_file; /* page bitmap: the page's bytes are in its area's file */
    uint32_t paged_orders;
    struct buffer_area buffers[2];
    struct order_region orders[MAX_ORDERS];
    uint32_t thumb_pages, thumbs, thumb_chunks;
    uint32_t l1_reinstalls, write_errors, read_errors, lock_errors;
    uint32_t stale_far, stale_run; /* retries of one address with its page mapped */
    uint32_t mutex[16];
    uint8_t *frame_allocation, *table_allocation;
    volatile uint32_t active_fills;
    uint32_t checksums[PAGER_PAGES]; /* valid only when in_file is set */
    uint32_t trace_next;
    uint32_t trace[128]; /* (caller lr, faulting pc) pairs */
};

struct pager *pager_state;
static uint8_t *artwork;
static uint8_t enabled;
static uint8_t pager_disabled; /* a setup failed: the window stays off for this boot */

uint32_t probe_read_dfsr(void);
uint32_t probe_read_dfar(void);
uint32_t probe_read_spsr(void);
void probe_clean(const void *start, const void *end);
void probe_tlb_flush_entry(uint32_t va);
void probe_tlb_flush_all(void);
void pager_write_spsr(uint32_t spsr);
void pager_clean_invalidate(const void *start, const void *end);
void pager_trampoline(void);

static void set_pte(struct pager *g, uint32_t page, uint32_t value)
{
    uint32_t *pte = g->tables + page;
    *pte = value;
    probe_clean(pte, pte + 1);
    probe_tlb_flush_entry(g->window + page * PAGE);
}

static uint32_t area_of(uint32_t page)
{
    uint32_t a = 0;
    while (a + 1 < AREAS && page >= areas[a + 1].first)
        a++;
    return a;
}

/* A page lives in its area's file at its offset from the area's start. Seeks the
 * page's file and returns it, or null. */
static void *swap_seek(struct pager *g, uint32_t page)
{
    uint32_t a = area_of(page);
    void *file = g->files[a];
    return !osos_file_seek(file, (page - areas[a].first) * PAGE, 0) ? file : 0;
}

static uint32_t hash(const uint32_t *words)
{
    uint32_t h = 0x811c9dc5u;
    for (uint32_t i = 0; i < PAGE / 4; i++)
        h = (h ^ words[i]) * 0x01000193u;
    return h;
}

static int in_file(struct pager *g, uint32_t page)
{
    return (g->in_file[page / 32] >> (page % 32)) & 1;
}

static void set_in_file(struct pager *g, uint32_t page, int on)
{
    if (on)
        g->in_file[page / 32] |= 1u << (page % 32);
    else
        g->in_file[page / 32] &= ~(1u << (page % 32));
}

/* Mutex_Lock returns 0 once the mutex is held; a relock by the owner or a damaged
 * mutex would run the tables unlocked. */
static void lock(struct pager *g)
{
    if (NATIVE_CALL(Mutex_Lock)(g->mutex)) {
        g->lock_errors++;
        NATIVE_CALL(Runtime_Abort)();
    }
}

/* The window's first-level entries point at the pager's second-level tables. */
static void install_l1(struct pager *g)
{
    uint32_t *l1 = (uint32_t *)MMU_TRANSLATION_TABLE + (g->window >> 20);
    uint32_t sections = (g->pages * PAGE) >> 20;
    for (uint32_t s = 0; s < sections; s++)
        l1[s] = (uint32_t)(g->tables + s * 256) | L1_ENTRY_FLAGS;
    probe_clean(l1, l1 + sections);
    probe_tlb_flush_all();
}

/* Abort mode, IRQs masked. 1 = retry or redirect to the trampoline, 0 = panic. */
int pager_abort_c(uint32_t *frame)
{
    struct pager *g = pager_state;
    uint32_t fsr = probe_read_dfsr() & 0xf, far = probe_read_dfar();
    if ((fsr != 0x7 && fsr != 0x5) || far < g->window ||
        far >= g->window + g->pages * PAGE)
        return 0;
    /* MMU_Setup rebuilds the first-level table in IRAM (Hibernate_Resume runs it), which
     * drops the window's entries: a section fault inside the window puts them back. */
    uint32_t section = (far - g->window) >> 20;
    uint32_t *l1 = (uint32_t *)MMU_TRANSLATION_TABLE + (g->window >> 20);
    if (l1[section] != ((uint32_t)(g->tables + section * 256) | L1_ENTRY_FLAGS)) {
        /* Only replace missing entries. A foreign mapping is never ours to reclaim. */
        for (unsigned i = 0; i < PAGER_WINDOW_BYTES >> 20; i++)
            if (l1[i] && l1[i] != ((uint32_t)(g->tables + i * 256) | L1_ENTRY_FLAGS))
                return 0;
        install_l1(g);
        g->l1_reinstalls++;
        return 1;
    }
    uint32_t page = (far - g->window) / PAGE;
    uint32_t spsr = probe_read_spsr();
    int redirect = (spsr & 0x1f) == 0x13 && !(spsr & 0x80) && !g->pending_busy;
    /* A mapped page faults while another task is between the two stores of a fill or
     * an eviction. A task the trampoline can take waits on the mutex in pager_fill;
     * any other context retries the access, bounded per address. */
    if (g->map[page] >= 0 && !redirect) {
        probe_tlb_flush_entry(far & ~(PAGE - 1));
        g->stale++;
        if (far != g->stale_far) {
            g->stale_far = far;
            g->stale_run = 0;
        }
        return ++g->stale_run <= STALE_LIMIT;
    }
    if (!redirect) {
        g->refused++;
        return 0;
    }
    g->active_fills++;
    g->pending_far = far;
    g->pending_pc = frame[13] - 8;
    g->pending_cpsr = spsr;
    g->pending_busy = 1;
    frame[13] = (uint32_t)pager_trampoline + 8;
    pager_write_spsr((spsr & ~0x20u) | 0x80);
    g->faults++;
    return 1;
}

/* Unmaps frame f's page; with keep a changed page is written back, without it the
 * page reads as zero again. */
static void evict(struct pager *g, uint32_t f, int keep)
{
    int16_t old = g->owner[f];
    if (old < 0)
        return;
    uint8_t *frame = g->frame_base + f * PAGE;
    uint32_t va = g->window + (uint32_t)old * PAGE;
    pager_clean_invalidate((void *)va, (void *)(va + PAGE));
    /* The map entry goes first: a fault on the page from here on takes the trampoline
     * and waits on the mutex. */
    g->map[old] = -1;
    set_pte(g, (uint32_t)old, 0);
    g->owner[f] = -1;
    uint32_t sum = keep ? hash((uint32_t *)frame) : 0;
    if (keep && sum != g->sums[f]) {
        /* Changed pages that follow in the next frames go out in the same write and
         * stay mapped with their new hash. This requires the first boot's file growth
         * to fill the frames in page order, which the import's sequential writes do. */
        uint32_t run = 1;
        while (f + run < g->frames && g->owner[f + run] == old + (int32_t)run &&
               area_of(old + run) == area_of(old)) {
            uint8_t *next = frame + run * PAGE;
            uint32_t next_va = va + run * PAGE;
            pager_clean_invalidate((void *)next_va, (void *)(next_va + PAGE));
            uint32_t sum = hash((uint32_t *)next);
            if (sum == g->sums[f + run]) {
                /* The hash read the frame through its heap alias; the page keeps its
                 * window mapping, so those lines go before the window writes it. */
                pager_clean_invalidate(next, next + PAGE);
                break;
            }
            g->sums[f + run] = sum;
            run++;
        }
        uint32_t t = NATIVE_CALL(Clock_GetMicroseconds)();
        void *file = swap_seek(g, (uint32_t)old);
        if (!file || !swap_write(file, frame, run * PAGE)) {
            /* The page is unmapped and its bytes are in no file. */
            g->write_errors++;
            NATIVE_CALL(Runtime_Abort)();
        }
        for (uint32_t i = 0; i < run; i++) {
            g->checksums[old + i] = i ? g->sums[f + i] : sum;
            set_in_file(g, (uint32_t)old + i, 1);
        }
        if (run > 1)
            pager_clean_invalidate(frame + PAGE, frame + run * PAGE);
        g->write_us += NATIVE_CALL(Clock_GetMicroseconds)() - t;
        g->writebacks++;
        g->written_pages += run;
    }
    if (!keep)
        set_in_file(g, (uint32_t)old, 0);
    pager_clean_invalidate(frame, frame + PAGE);
}

/* Task context, IRQs as the faulting code had them. */
void pager_fill(uint32_t far, uint32_t lr, uint32_t pc)
{
    struct pager *g = pager_state;
    uint32_t slot = (g->trace_next++ % 64) * 2;
    g->trace[slot] = lr;
    g->trace[slot + 1] = pc;
    lock(g);
    uint32_t page = (far - g->window) / PAGE;
    if (g->map[page] >= 0) {
        /* Mapped by a fill that ran between the fault and the lock, or an old TLB entry.
         * The retry takes the page table; a run of such faults on one address past
         * STALE_LIMIT is a table defect. */
        probe_tlb_flush_entry(far & ~(PAGE - 1));
        g->stale++;
        if (far != g->stale_far) {
            g->stale_far = far;
            g->stale_run = 0;
        }
        if (++g->stale_run > STALE_LIMIT)
            NATIVE_CALL(Runtime_Abort)();
    } else {
        uint32_t t = NATIVE_CALL(Clock_GetMicroseconds)();
        uint32_t f = g->hand;
        g->hand = (g->hand + 1) % g->frames;
        evict(g, f, 1);
        uint8_t *frame = g->frame_base + f * PAGE;
        if (in_file(g, page)) {
            /* Pages go to the file whole, so a short read is a file error. */
            uint32_t got = 0;
            void *file = swap_seek(g, page);
            if (!file || osos_file_read(file, frame, PAGE, &got) || got < PAGE) {
                g->read_errors++;
                NATIVE_CALL(Runtime_Abort)();
            }
        } else {
            uint32_t *words = (uint32_t *)frame;
            for (uint32_t i = 0; i < PAGE / 4; i++)
                words[i] = 0;
            g->zero_fills++;
        }
        g->sums[f] = hash((uint32_t *)frame);
        if (in_file(g, page) && g->checksums[page] != g->sums[f]) {
            g->read_errors++;
            NATIVE_CALL(Runtime_Abort)();
        }
        pager_clean_invalidate(frame, frame + PAGE);
        /* The page table entry goes first: a task that reads map[page] >= 0 afterwards
         * finds the page mapped. */
        set_pte(g, page, (uint32_t)frame | 0xff0 | 0xc | 2);
        g->owner[f] = (int16_t)page;
        g->map[page] = (int16_t)f;
        uint32_t spent = NATIVE_CALL(Clock_GetMicroseconds)() - t;
        g->fill_us += spent;
        if (spent > g->max_fill_us)
            g->max_fill_us = spent;
        g->fills++;
    }
    uint32_t irq = cfw_rvx_lock();
    g->active_fills--;
    cfw_rvx_unlock(irq);
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
}

/* Drops the pages first..end-1: resident ones lose their frame unwritten and all of
 * them read as zero again. Caller holds the mutex. */
static void drop_range(struct pager *g, uint32_t first, uint32_t end)
{
    for (uint32_t f = 0; f < g->frames; f++)
        if (g->owner[f] >= (int32_t)first && g->owner[f] < (int32_t)end)
            evict(g, f, 0);
    for (uint32_t page = first; page < end; page++)
        set_in_file(g, page, 0);
    if (first < end)
        g->drops += end - first;
}

/* A failed setup frees what it took; the callers (title cache growth during the import,
 * the order and thumbnail moves after it) stay out of the window for the boot. */
static void release_storage(struct pager *g, uint8_t *frames, uint8_t *tables,
                            uint8_t *arrays)
{
    for (uint32_t a = 0; g && a < AREAS; a++)
        if (g->files[a])
            osos_file_close(g->files[a]);
    if (arrays)
        NATIVE_CALL(Heap_Free)(arrays);
    if (tables)
        NATIVE_CALL(Heap_Free)(tables);
    if (frames)
        NATIVE_CALL(Heap_Free)(frames);
    if (g)
        NATIVE_CALL(Heap_Free)(g);
}

static int pager_setup_failed(struct pager *g, uint8_t *frames, uint8_t *tables,
                              uint8_t *arrays)
{
    pager_disabled = 1;
    release_storage(g, frames, tables, arrays);
    return 0;
}

static int pager_setup(void)
{
    if (pager_disabled || !enabled)
        return 0;
    const uint32_t *l1 = (const uint32_t *)MMU_TRANSLATION_TABLE + (PAGER_WINDOW >> 20);
    for (unsigned i = 0; i < PAGER_WINDOW_BYTES >> 20; i++)
        if (l1[i])
            return 0;
    uint32_t t0 = NATIVE_CALL(Clock_GetMicroseconds)();
    struct pager *g = NATIVE_CALL(Heap_AllocateZeroed)(sizeof *g);
    uint8_t *frames = NATIVE_CALL(Heap_Allocate)(PAGER_FRAMES * PAGE + PAGE);
    uint8_t *tables = NATIVE_CALL(Heap_AllocateZeroed)(PAGER_PAGES * 4 + 1024);
    uint8_t *arrays = NATIVE_CALL(Heap_AllocateZeroed)(
        PAGER_PAGES * 2 + PAGER_FRAMES * 2 + PAGER_FRAMES * 4 + PAGER_PAGES / 8);
    if (!g || !frames || !tables || !arrays)
        return pager_setup_failed(g, frames, tables, arrays);
    g->frame_allocation = frames;
    g->table_allocation = tables;
    g->magic = MAGIC;
    g->window = PAGER_WINDOW;
    g->pages = PAGER_PAGES;
    g->frames = PAGER_FRAMES;
    g->frame_base = (uint8_t *)(((uint32_t)frames + PAGE - 1) & ~(PAGE - 1));
    g->tables = (uint32_t *)(((uint32_t)tables + 1023) & ~1023u);
    g->map = (int16_t *)arrays;
    g->owner = (int16_t *)(arrays + PAGER_PAGES * 2);
    g->sums = (uint32_t *)(arrays + PAGER_PAGES * 2 + PAGER_FRAMES * 2);
    g->in_file =
        (uint32_t *)(arrays + PAGER_PAGES * 2 + PAGER_FRAMES * 2 + PAGER_FRAMES * 4);
    for (uint32_t i = 0; i < PAGER_PAGES; i++)
        g->map[i] = -1;
    for (uint32_t i = 0; i < PAGER_FRAMES; i++)
        g->owner[i] = -1;
    NATIVE_CALL(Mutex_Init)(g->mutex);

    NATIVE_CALL(Directory_CreateWithParents)(SWAP_FOLDER, 0);
    for (uint32_t a = 0; a < AREAS; a++) {
        struct osos_path path;
        osos_path_init(&path, areas[a].path);
        if (osos_file_open(&path, RV_FILE_READ | RV_FILE_WRITE, &g->files[a]))
            return pager_setup_failed(g, frames, tables, arrays);
    }

    /* Only the title data grows after migration. Reserve its maximum extent before
     * replacing any pointers. Other areas publish only completed writes. */
    uint32_t size;
    void *file = g->files[AREA_DATA];
    if (osos_file_size(file, &size))
        return pager_setup_failed(g, frames, tables, arrays);
    uint32_t limit = areas[AREA_DATA].pages * PAGE;
    if (size < limit) {
        if (osos_file_seek(file, size, 0))
            return pager_setup_failed(g, frames, tables, arrays);
        for (unsigned i = 0; i < PAGER_FRAMES * PAGE; i++)
            g->frame_base[i] = 0;
        while (size < limit) {
            uint32_t n = limit - size;
            if (n > PAGER_FRAMES * PAGE)
                n = PAGER_FRAMES * PAGE;
            if (!swap_write(file, g->frame_base, n))
                return pager_setup_failed(g, frames, tables, arrays);
            size += n;
        }
    }

    uint32_t cpsr = cfw_rvx_lock();
    probe_clean(g->tables, g->tables + PAGER_PAGES);
    install_l1(g);
    pager_state = g;
    cfw_pager_abort = pager_abort_c;
    cfw_rvx_unlock(cpsr);
    g->setup_us = NATIVE_CALL(Clock_GetMicroseconds)() - t0;
    return 1;
}

/* Writes bytes from data to the swap file at page first, the last page padded with
 * zeros, and marks the pages as in the file. Caller holds the mutex. */
static int store_pages(struct pager *g, uint32_t first, const uint8_t *data,
                       uint32_t bytes)
{
    uint32_t whole = bytes & ~(PAGE - 1);
    void *file = swap_seek(g, first);
    int ok = file && (!whole || swap_write(file, data, whole));
    if (ok)
        for (uint32_t offset = 0; offset < whole; offset += PAGE)
            g->checksums[first + offset / PAGE] =
                hash((const uint32_t *)(data + offset));
    if (ok && whole < bytes) {
        /* The last page's tail lies past the heap block. */
        uint8_t *frame = g->frame_base + g->hand * PAGE;
        evict(g, g->hand, 1);
        for (uint32_t i = 0; i < PAGE; i++)
            frame[i] = i < bytes - whole ? data[whole + i] : 0;
        /* An eviction may have changed the file cursor. */
        file = swap_seek(g, first + whole / PAGE);
        ok = file && swap_write(file, frame, PAGE);
        if (ok)
            g->checksums[first + whole / PAGE] = hash((uint32_t *)frame);
        pager_clean_invalidate(frame, frame + PAGE);
    }
    if (ok)
        for (uint32_t page = first; page < first + (bytes + PAGE - 1) / PAGE; page++)
            set_in_file(g, page, 1);
    g->moved_bytes += ok ? bytes : 0;
    if (!ok)
        g->write_errors++;
    return ok;
}

/* Moves a heap-backed HeapBuffer's data to the start of buffer area a. */
static void migrate(uint8_t *buffer, uint32_t a)
{
    if (!enabled || (!pager_state && !pager_setup()))
        return;
    struct pager *g = pager_state;
    struct buffer_area *area = &g->buffers[a];
    if (area->buffer)
        return;
    uint8_t *data = RV_FIELD(buffer, HeapBuffer_data, uint8_t *);
    uint32_t capacity = RV_FIELD(buffer, HeapBuffer_capacity, uint32_t);
    if (!data || capacity > areas[a].pages * PAGE)
        return;
    lock(g);
    int ok = store_pages(g, areas[a].first, data, capacity);
    if (ok) {
        area->used = (capacity + PAGE - 1) / PAGE;
        area->buffer = buffer;
        RV_FIELD(buffer, HeapBuffer_data, uint8_t *) =
            (uint8_t *)(g->window + areas[a].first * PAGE);
        g->migrations++;
    }
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
    if (ok)
        NATIVE_CALL(Heap_FreeWithTag)(data, 4);
}

/* First fit for pages in the order area. Caller holds the mutex. */
static int place_order(struct pager *g, uint32_t pages, uint32_t *out_first)
{
    uint32_t first = ORDER_FIRST;
    for (;;) {
        uint32_t end = first + pages, next = 0;
        if (end > POOL_FIRST)
            return 0;
        for (uint32_t i = 0; i < MAX_ORDERS; i++) {
            struct order_region *r = &g->orders[i];
            if (r->pages && r->first < end && first < r->first + r->pages &&
                r->first + r->pages > next)
                next = r->first + r->pages;
        }
        if (!next) {
            *out_first = first;
            return 1;
        }
        first = next;
    }
}

/* Moves the title cache's entries to their area and the library's large orders into
 * the order area of the window after the import. */
void pager_page_orders(uint8_t *owner)
{
    if (!enabled)
        return;
    uint8_t *track_data =
        owner ? RV_FIELD(owner, MediaBrowser_track_data, uint8_t *) : 0;
    uint8_t *entries = track_data ? RV_FIELD(track_data + TrackData_title_cache,
                                             StringCache_entries, uint8_t *)
                                  : 0;
    if (entries && RV_FIELD(entries, HeapBuffer_magic, uint32_t) == HeapBuffer_Magic &&
        (!pager_state || !pager_state->buffers[AREA_ENTRIES].buffer))
        migrate(entries, AREA_ENTRIES);
    struct MediaList **slot =
        owner ? RV_FIELD(owner, MediaBrowser_library, struct MediaList **) : 0;
    struct MediaList *library = slot ? *slot : 0;
    if (!library || (!pager_state && !pager_setup()))
        return;
    struct pager *g = pager_state;
    /* Album Artists sorts groups by looking up entries in random order.
     * With no native Album Artist index it uses the Album index instead.
     * Its 79 pages at 80k would thrash the shared 32-frame window. */
    unsigned hot_order = 0;
    if (rvx_extension_service("album-artists"))
        hot_order =
            RV_FIELD(library, MediaList_order_index + AlbumArtist_order_mode * 4,
                     uint8_t *)
                ? AlbumArtist_order_mode
                : MediaOrderMode_Album;
    for (uint32_t mode = 1; mode <= ORDER_LIMIT; mode++) {
        if (mode == hot_order)
            continue;
        uint8_t **order_slot =
            &RV_FIELD(library, MediaList_order_index + mode * 4, uint8_t *);
        uint8_t *order = *order_slot;
        if (!order || ((uint32_t)order >= g->window &&
                       (uint32_t)order < g->window + PAGER_WINDOW_BYTES))
            continue;
        uint32_t bytes = RV_FIELD(order, MediaOrder_bytes, uint32_t);
        uint32_t pages = (bytes + PAGE - 1) / PAGE, first = 0, index = MAX_ORDERS;
        if (bytes < ORDER_MIN_BYTES || bytes > (POOL_FIRST - ORDER_FIRST) * PAGE)
            continue;
        for (uint32_t i = 0; i < MAX_ORDERS; i++)
            if (!g->orders[i].pages)
                index = i;
        lock(g);
        int ok = index < MAX_ORDERS && place_order(g, pages, &first) &&
                 store_pages(g, first, order, bytes);
        if (ok) {
            g->orders[index].first = first;
            g->orders[index].pages = pages;
            *order_slot = (uint8_t *)(g->window + first * PAGE);
            g->paged_orders++;
        }
        NATIVE_CALL(Mutex_Unlock)(g->mutex);
        if (ok)
            NATIVE_CALL(Heap_Free)(order);
    }
}

static int is_title_cache(const uint8_t *cache)
{
    const char *name = (const char *)(cache + StringCache_name);
    const char *want = TITLE_CACHE_NAME;
    for (uint32_t i = 0; want[i]; i++)
        if (name[i] != want[i])
            return 0;
    return name[sizeof TITLE_CACHE_NAME - 1] == 0;
}

/* AREA_DATA for the title cache's data field, else -1. The entries move after the
 * import (pager_page_orders): during it they share the frames with the data, and
 * their partly filled pages are evicted and written again and again. */
static int area_for_field(void **field)
{
    return is_title_cache((uint8_t *)field - StringCache_data) ? AREA_DATA : -1;
}

/* The buffer area holding buffer, or -1. */
static int area_of_buffer(const uint8_t *buffer)
{
    struct pager *g = pager_state;
    for (int a = 0; g && buffer && a < 2; a++)
        if (g->buffers[a].buffer == buffer)
            return a;
    return -1;
}

/* (buffer field, delta) */
static int grow(void **field, int32_t delta, const void *next)
{
    int a = enabled && field ? area_for_field(field) : -1;
    if (a >= 0 && *field && area_of_buffer(*field) < 0)
        migrate(*field, (uint32_t)a);
    int status = (int)rvx_next(next, (uint32_t)field, (uint32_t)delta, 0, 0, 0, 0);
    if (a >= 0 && !status && *field && area_of_buffer(*field) < 0)
        migrate(*field, (uint32_t)a);
    return status;
}

/* (buffer, bytes) */
static int resize(uint8_t *buffer, uint32_t bytes, const void *next)
{
    int a = area_of_buffer(buffer);
    if (a < 0)
        return (int)rvx_next(next, (uint32_t)buffer, bytes, 0, 0, 0, 0);
    if (RV_FIELD(buffer, HeapBuffer_magic, uint32_t) != HeapBuffer_Magic)
        return STATUS_BAD;
    if (bytes > areas[a].pages * PAGE)
        return STATUS_NO_MEMORY;
    struct pager *g = pager_state;
    struct buffer_area *area = &g->buffers[a];
    uint32_t pages = (bytes + PAGE - 1) / PAGE;
    lock(g);
    if (pages < area->used)
        drop_range(g, areas[a].first + pages, areas[a].first + area->used);
    area->used = pages;
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
    RV_FIELD(buffer, HeapBuffer_capacity, uint32_t) = bytes;
    RV_FIELD(buffer, HeapBuffer_length, uint32_t) = bytes;
    g->resizes++;
    return 0;
}

static void retire_if_unused(struct pager *g);

/* (allocation, tag) */
static void free_with_tag(void *allocation, uint32_t tag, const void *next)
{
    struct pager *g = pager_state;
    uint32_t address = (uint32_t)allocation;
    if (!g || address < g->window || address >= g->window + PAGER_WINDOW_BYTES) {
        rvx_next(next, address, tag, 0, 0, 0, 0);
        return;
    }
    uint32_t page = (address - g->window) / PAGE;
    lock(g);
    for (uint32_t a = 0; a < 2; a++) {
        struct buffer_area *area = &g->buffers[a];
        if (area->buffer && page == areas[a].first) {
            drop_range(g, page, page + area->used);
            area->used = 0;
            area->buffer = 0;
            g->releases++;
        }
    }
    for (uint32_t i = 0; page >= ORDER_FIRST && page < POOL_FIRST && i < MAX_ORDERS;
         i++)
        if (g->orders[i].pages && g->orders[i].first == page) {
            drop_range(g, page, page + g->orders[i].pages);
            g->orders[i].pages = 0;
            g->releases++;
        }
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
    retire_if_unused(g);
}

/* A chain copied into the area, applied to its image once the stage holding it is in
 * the file. */
struct moved_chain {
    uint8_t *image;
    uint32_t first; /* window address of the copy */
    uint32_t count;
};

/* Points the images at their copies and marks the old heads. The stage write that
 * holds the chains has succeeded. */
static void apply_moves(struct pager *g, const struct moved_chain *moves, uint32_t n,
                        uint32_t slot)
{
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *head = RV_FIELD(moves[i].image, ArtworkImage_thumbs, uint8_t *);
        RV_FIELD(head, ArtworkThumb_next, uint32_t) = moves[i].first | 1;
        RV_FIELD(moves[i].image, ArtworkImage_thumbs, uint32_t) = moves[i].first;
        g->thumbs += moves[i].count;
        uint32_t end = moves[i].first + moves[i].count * slot;
        uint32_t pages = (end - g->window - POOL_FIRST * PAGE + PAGE - 1) / PAGE;
        if (pages > g->thumb_pages)
            g->thumb_pages = pages;
    }
}

/* Copies the imported ArtworkDB's thumbnail chains into the thumbnail area, each
 * chain's records one after another, through a 64 KiB stage. Once a stage is in the
 * file, the images whose chains it completed point at the copies, the copies' next
 * fields at each other, and each old head's next field holds the copy's address with
 * bit 0 set, so a chain several images share is copied once. A failed stage write
 * leaves the images it had not reached on their heap chains and keeps the pool; the
 * pool's chunks are freed only after every chain moved. Nothing allocates from the
 * pool after the import. */
static void page_thumbs(uint8_t *db)
{
    uint8_t *pool = db ? RV_FIELD(db, ArtworkDatabase_thumb_pool, uint8_t *) : 0;
    if (!pool || (!pager_state && !pager_setup()))
        return;
    struct pager *g = pager_state;
    uint32_t slot = RV_FIELD(pool, FixedPool_slot_size, uint32_t);
    if (!slot || slot > PAGE)
        return;
    /* ArtworkDatabase_thumb_count holds the pool's live records, each copied once into
     * the area. A database over the area stays in the heap. */
    if (!rvx_page_span_fits(0, RV_FIELD(db, ArtworkDatabase_thumb_count, uint32_t),
                            slot, POOL_PAGES * PAGE))
        return;
    /* Chains completed between two stage writes: at most one per slot of a stage, plus
     * the chain that completes right after a write. */
    uint32_t max_moves = THUMB_STAGE / slot + 2;
    uint8_t *stage = NATIVE_CALL(Heap_Allocate)(THUMB_STAGE +
                                                max_moves * sizeof(struct moved_chain));
    if (!stage)
        return;
    struct moved_chain *moves = (struct moved_chain *)(stage + THUMB_STAGE);
    uint32_t pending = 0;
    lock(g);
    drop_range(g, POOL_FIRST, POOL_FIRST + g->thumb_pages);
    g->thumb_pages = 0;
    uint32_t bytes = 0, staged = 0,
             flushed = 0; /* area bytes used, in stage, written */
    int ok = 1;
    for (uint8_t *image = RV_FIELD(db, ArtworkDatabase_first_image, uint8_t *);
         image && ok; image = RV_FIELD(image, ArtworkImage_next, uint8_t *)) {
        uint8_t *head = RV_FIELD(image, ArtworkImage_thumbs, uint8_t *);
        if (!head)
            continue;
        uint32_t moved = RV_FIELD(head, ArtworkThumb_next, uint32_t);
        if (moved & 1) {
            RV_FIELD(image, ArtworkImage_thumbs, uint32_t) = moved & ~1u;
            continue;
        }
        uint32_t count = 0;
        for (uint8_t *t = head; t; t = RV_FIELD(t, ArtworkThumb_next, uint8_t *))
            count++;
        if (!rvx_page_span_fits(bytes, count, slot, POOL_PAGES * PAGE)) {
            ok = 0;
            break;
        }
        uint32_t first = g->window + POOL_FIRST * PAGE + bytes;
        uint32_t i = 0;
        for (uint8_t *t = head; t && ok;
             t = RV_FIELD(t, ArtworkThumb_next, uint8_t *), i++) {
            uint32_t next =
                RV_FIELD(t, ArtworkThumb_next, uint32_t) ? first + (i + 1) * slot : 0;
            for (uint32_t b = 0; b < slot; b++) {
                uint8_t byte = t[b];
                if (b - ArtworkThumb_next < 4u)
                    byte = (uint8_t)(next >> (8 * (b - ArtworkThumb_next)));
                stage[staged++] = byte;
                if (staged == THUMB_STAGE) {
                    ok = store_pages(g, POOL_FIRST + flushed / PAGE, stage, staged);
                    if (!ok)
                        break;
                    flushed += staged;
                    staged = 0;
                    apply_moves(g, moves, pending, slot);
                    pending = 0;
                }
            }
            bytes += slot;
        }
        if (ok) {
            moves[pending].image = image;
            moves[pending].first = first;
            moves[pending].count = count;
            pending++;
        }
    }
    if (ok && staged)
        ok = store_pages(g, POOL_FIRST + flushed / PAGE, stage, staged);
    if (ok)
        apply_moves(g, moves, pending, slot);
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
    NATIVE_CALL(Heap_Free)(stage);
    if (!ok)
        return;
    rvx_pool_forget(pool);
    while (RV_FIELD(pool, FixedPool_chunks, uint8_t *)) {
        NATIVE_CALL(FixedPool_FreeChunk)(RV_FIELD(pool, FixedPool_chunks, uint8_t *));
        g->thumb_chunks++;
    }
}

/* Artwork loads before the track count is known. Defer relocation until the
 * importer has validated and byte-swapped the mhlt header. */
void pager_artwork_loaded(uint8_t *db)
{
    artwork = db;
}

static u32 track_header(u32 header, u32 expected, u32 length, const void *next)
{
    uint32_t count = ((const uint32_t *)header)[2];
    enabled = !pager_disabled && length >= expected &&
              rvx_page_library(
                  count, rvx_storage_is_flash((const uint16_t *)ADDR_ATA_Identify));
    if (enabled && artwork && !pager_state)
        page_thumbs(artwork);
    return rvx_next(next, header, expected, length, 0, 0, 0);
}

/* Library and artwork can be torn down in either order. Close the files only
 * after the final window owner has released its references. */
static void retire_if_unused(struct pager *g)
{
    if (artwork || g->buffers[0].buffer || g->buffers[1].buffer || g->active_fills)
        return;
    for (unsigned i = 0; i < MAX_ORDERS; i++)
        if (g->orders[i].pages)
            return;
    lock(g);
    drop_range(g, 0, PAGER_PAGES);
    uint32_t cpsr = cfw_rvx_lock();
    uint32_t *l1 = (uint32_t *)MMU_TRANSLATION_TABLE + (PAGER_WINDOW >> 20);
    for (unsigned i = 0; i < PAGER_WINDOW_BYTES >> 20; i++)
        if (l1[i] == ((uint32_t)(g->tables + i * 256) | L1_ENTRY_FLAGS))
            l1[i] = 0;
    probe_clean(l1, l1 + (PAGER_WINDOW_BYTES >> 20));
    probe_tlb_flush_all();
    cfw_pager_abort = 0;
    pager_state = 0;
    enabled = 0;
    cfw_rvx_unlock(cpsr);
    NATIVE_CALL(Mutex_Unlock)(g->mutex);
    release_storage(g, g->frame_allocation, g->table_allocation, (uint8_t *)g->map);
}

static u32 destroy_artwork(u32 db, const void *next)
{
    u32 result = rvx_next(next, db, 0, 0, 0, 0, 0);
    if ((uint8_t *)db == artwork) {
        artwork = 0;
        if (pager_state)
            retire_if_unused(pager_state);
    }
    return result;
}

static const struct rvx_hook pager_hooks[] = {
    {RV_SITE_ITunesDB_TrackHeader_call, (u32)track_header, 0, RV_HOOK_MODE_FILTER, 0},
    {RV_SITE_Library_DestroyArtwork_call, (u32)destroy_artwork, 0, RV_HOOK_MODE_FILTER,
     0},
    {RV_SITE_HeapBuffer_Grow_entry, (u32)grow, 0, RV_HOOK_MODE_FILTER, 0},
    {RV_SITE_HeapBuffer_Resize_entry, (u32)resize, 0, RV_HOOK_MODE_FILTER, 0},
    {RV_SITE_Heap_FreeWithTag_entry, (u32)free_with_tag, 0, RV_HOOK_MODE_FILTER, 0},
};

void pager_bind(void)
{
    for (uint32_t i = 0; i < sizeof pager_hooks / sizeof pager_hooks[0]; i++)
        if (rvx_bind_core(&pager_hooks[i]) != OK)
            pager_disabled = 1;
}
