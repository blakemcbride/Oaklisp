// This file is part of Oaklisp.
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License as
// published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// The GNU GPL is available at http://www.gnu.org/licenses/gpl.html
// or from the Free Software Foundation, 59 Temple Place - Suite 330,
// Boston, MA 02111-1307, USA


/*
 * gc-ms.c - Non-moving mark-sweep garbage collector
 *
 * Design (GC.md):
 *   - The heap is a set of regions: spans of 1 MB chunks, mapped on
 *     demand within a budget and unmapped when they sweep empty, each
 *     with its own object-start and mark bitmaps (1 bit per word).
 *   - Allocation: segregated free lists by size class over all
 *     regions, TLABs out of big free runs or a region's virgin tail.
 *   - Collection: mark from the roots (concurrently with threads),
 *     sweep lazily, region by region, during allocation.
 *   - The copying GC (gc.c) is retained for pre-dump compaction
 *     only; the heap grows by mapping a region, never by copying.
 */

#define _REENTRANT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* sched_getaffinity: the default marker count */
#endif

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "data.h"
#include "gc-ms.h"
#include "gc.h"
#include "gc-stats.h"
#include "weak.h"
#include "xmalloc.h"
#include "stacks.h"
#include "signals.h"
#include "oak-atomic.h"
#include "native.h"
#include "threads.h"

#ifdef _WIN32
#include <malloc.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif


/* ------------------------------------------------------------------ */
/*  Regions                                                            */
/* ------------------------------------------------------------------ */

size_t ms_region_l1[(size_t)1 << MS_L1_BITS];

/* The heap's regions, in mapping order, and what they add up to. */
static ms_region_t *ms_regions, *ms_regions_tail;
static size_t ms_mapped;		/* words in all regions */
static size_t ms_nregions;

/* The region TLABs and large requests are bumped out of first. */
static ms_region_t *alloc_region;

/* GET-DATA's slots (gc-ms.h): a table of the regions by slot, each
   region holding as many consecutive slots as it has chunks.  Grown
   by replacing the table; a reader that still holds the old one
   finds its regions there, so the old tables are kept, chained from
   the new one (bounded: each is half the size of the next). */
typedef struct ms_slot_table {
    struct ms_slot_table *older;
    size_t n;
    ms_region_t *r[];
} ms_slot_table_t;
static size_t ms_slots_ptr;		/* ms_slot_table_t *, published */

/* The copying collector's destination span (ms_evacuate_begin). */
static size_t evac_chunks;

/* Pacing (with threads; 0 without): the words the mutators may map
   past the budget while a cycle runs, and before it that a cycle is
   asked for ahead of the budget (ms_set_pacing). */
static size_t ms_headroom;
/* Words handed out since the last cycle's snapshot (its initial
   mark): with what that mark found live, the heap's occupancy, which
   the trigger compares with the budget. */
static size_t ms_since_snapshot;
#ifdef THREADS
static void ms_request_cycle(const char *reason);
static int gc_requested;
#endif

/* A counter or a flag one thread writes under a lock and another
   reads without it (the pacing's counters, the work list's), so that
   the compiler sees the sharing: a relaxed atomic access is the
   plain one on every machine. */
#define SHARED_GET(v)	OAK_LOAD_RELAXED(&(v))
#define SHARED_SET(v, x)	OAK_STORE_RELAXED(&(v), (x))
#define SHARED_ADD(v, d)	OAK_STORE_RELAXED(&(v), OAK_LOAD_RELAXED(&(v)) + (d))

/* The lazy sweep's state (defined with it, below). */
static ms_region_t *sweep_region;
static bool lazy_sweep_active;

#define BM_WORDS(r)	(((r)->chunks * MS_REGION_WORDS + 63) / 64)
#define BM_IDX(r, p)	((size_t)((p) - (r)->start))
#define BM_SET(bm, i)	((bm)[(i)/64] |=  (1ULL << ((i) % 64)))
#define BM_CLR(bm, i)	((bm)[(i)/64] &= ~(1ULL << ((i) % 64)))
/* A test is a relaxed atomic load: the marker reads bits the mutators
   set (TLAB object starts, free entries) and the sweeper reads bits
   the markers set. */
#define BM_TEST(bm, i)	(OAK_LOAD_RELAXED(&(bm)[(i)/64]) & (1ULL << ((i) % 64)))

/* Objstart bits are set by the locked slow paths and the collector in
   words they may share, so those updates are atomic with threads; the
   TLAB fast path on every thread sets them with no lock, in words
   that are the TLAB's alone (TLAB_ALIGN), with a plain store. */
static inline void
ms_objstart_set(ms_region_t *r, ref_t *p)
{
    size_t i = BM_IDX(r, p);

#ifdef THREADS
    (void)OAK_ATOMIC_FETCH_OR_U64(&r->objstart[i / 64], 1ULL << (i % 64));
#else
    BM_SET(r->objstart, i);
#endif
}

/* The free bit of a free-list entry's first word: set as the entry is
   made, cleared as it is taken (under alloc_lock), and tested by the
   marker, which may run meanwhile: a reference landing in a free
   entry is garbage, and marking the entry would trace the dead
   objects in it and whatever they point to, as it did before -- harmless,
   but it kept garbage alive and made verify mode follow it.  A stale
   reading costs nothing: an entry taken during a mark is born black
   by its taker, and one not yet seen as free is merely marked as
   before. */
static inline void
ms_free_set(ms_region_t *r, ref_t *p)
{
    size_t i = BM_IDX(r, p);

#ifdef THREADS
    (void)OAK_ATOMIC_FETCH_OR_U64(&r->freebm[i / 64], 1ULL << (i % 64));
#else
    BM_SET(r->freebm, i);
#endif
}

static inline void
ms_free_clear(ms_region_t *r, ref_t *p)
{
    size_t i = BM_IDX(r, p);

#ifdef THREADS
    (void)OAK_ATOMIC_FETCH_AND_U64(&r->freebm[i / 64], ~(1ULL << (i % 64)));
#else
    BM_CLR(r->freebm, i);
#endif
}

static void
ms_fatal(const char *what, size_t words)
{
    fprintf(stderr, "\nFatal error: %s (%zu words; %zu words mapped in %zu"
	    " regions).\n", what, words, ms_mapped, ms_nregions);
    oak_exit(EXIT_FAILURE);
}

/* BYTES of memory aligned to the chunk size, zeroed, or NULL. */
static void *
ms_map_aligned(size_t bytes)
{
#ifdef _WIN32
    void *p = _aligned_malloc(bytes, MS_REGION_BYTES);

    if (p)
	memset(p, 0, bytes);
    return p;
#else
    size_t len = bytes + MS_REGION_BYTES;
    char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uintptr_t a;
    size_t head, tail;

    if (p == MAP_FAILED)
	return NULL;
    a = ((uintptr_t)p + MS_REGION_BYTES - 1) & ~(uintptr_t)(MS_REGION_BYTES - 1);
    head = (size_t)(a - (uintptr_t)p);
    tail = len - head - bytes;
    if (head)
	munmap(p, head);
    if (tail)
	munmap((char *)a + bytes, tail);
    return (void *)a;
#endif
}

static void
ms_unmap_aligned(void *p, size_t bytes)
{
#ifdef _WIN32
    (void)bytes;
    _aligned_free(p);
#else
    munmap(p, bytes);
#endif
}

/* Every chunk of R in the lookup table maps to VALUE (NULL to clear).
   A reader (the marker, running concurrently) sees either the old
   entry or the new one. */
static void
ms_table_set(ms_region_t *r, ms_region_t *value)
{
    uintptr_t c = (uintptr_t)r->start >> MS_REGION_LOG2_BYTES;
    size_t k;

    for (k = 0; k < r->chunks; k++, c++) {
	size_t *l2 = (size_t *)ms_region_l1[c >> MS_L2_BITS];

	if (l2 == NULL) {
	    l2 = (size_t *)xmalloc(MS_L2_SIZE * sizeof(size_t));
	    memset(l2, 0, MS_L2_SIZE * sizeof(size_t));
	    OAK_ATOMIC_STORE_REF(&ms_region_l1[c >> MS_L2_BITS], (size_t)l2);
	}
	OAK_ATOMIC_STORE_REF(&l2[c & (MS_L2_SIZE - 1)], (size_t)value);
    }
}

static size_t
ms_slot_alloc(ms_region_t *r)
{
    ms_slot_table_t *t = (ms_slot_table_t *)ms_slots_ptr;
    size_t n = t ? t->n : 0, i, k, run = 0;

    for (i = 0; i < n; i++) {
	run = t->r[i] ? 0 : run + 1;
	if (run == r->chunks) {
	    i = i + 1 - run;
	    goto found;
	}
    }
    {
	size_t want = n * 2;
	ms_slot_table_t *bigger;

	if (want < n + r->chunks)
	    want = n + r->chunks;
	if (want < 64)
	    want = 64;
	bigger = (ms_slot_table_t *)xmalloc(sizeof *bigger
					    + want * sizeof(ms_region_t *));
	bigger->older = t;
	bigger->n = want;
	memset(bigger->r, 0, want * sizeof(ms_region_t *));
	if (t)
	    memcpy(bigger->r, t->r, n * sizeof(ms_region_t *));
	OAK_ATOMIC_STORE_REF(&ms_slots_ptr, (size_t)bigger);
	t = bigger;
	i = n;
    }
found:
    for (k = 0; k < r->chunks; k++)
	t->r[i + k] = r;
    return i;
}

static void
ms_slot_free(ms_region_t *r)
{
    ms_slot_table_t *t = (ms_slot_table_t *)ms_slots_ptr;
    size_t k;

    for (k = 0; k < r->chunks; k++)
	t->r[r->slot + k] = NULL;
}

/* The least request, unaligned and aligned, that a look through every
   region found no virgin room for.  A virgin tail only shrinks, except
   when a region is made (ms_region_new) or found all dead
   (ms_region_reset), which forget these; until then any request at
   least as big fails at once.  Without them every allocation that
   missed the cursor region walked the whole list, and the regions grow
   with the live data.  Under alloc_lock, as the tails are. */
static size_t virgin_fail[2] = { SIZE_MAX, SIZE_MAX };

static inline void
ms_virgin_grew(void)
{
    virgin_fail[0] = virgin_fail[1] = SIZE_MAX;
}

/* A region over the CHUNKS chunks at MEM (aligned, zeroed): its
   struct and bitmaps, its slots, its table entries, on the list. */
static ms_region_t *
ms_region_new(void *mem, size_t chunks)
{
    size_t words = chunks * MS_REGION_WORDS;
    ms_region_t *r = (ms_region_t *)xmalloc(sizeof *r);
    size_t bm;

    memset(r, 0, sizeof *r);
    r->start = r->top = r->sweep_top = (ref_t *)mem;
    ms_virgin_grew();
    r->end = r->start + words;
    r->chunks = chunks;
    bm = BM_WORDS(r) * sizeof(uint64_t);
    r->objstart = (uint64_t *)xmalloc(bm);
    r->mark = (uint64_t *)xmalloc(bm);
    r->freebm = (uint64_t *)xmalloc(bm);
    memset(r->objstart, 0, bm);
    memset(r->mark, 0, bm);
    memset(r->freebm, 0, bm);
    r->slot = ms_slot_alloc(r);
    ms_table_set(r, r);
    if (ms_regions_tail)
	ms_regions_tail->next = r;
    else
	ms_regions = r;
    ms_regions_tail = r;
    ms_mapped += words;
    ms_nregions++;
    return r;
}

/* Map a region of CHUNKS chunks.  Called under alloc_lock, or with
   the world stopped. */
static ms_region_t *
ms_region_map(size_t chunks)
{
    size_t words = chunks * MS_REGION_WORDS;
    void *mem;

#ifdef MAX_NEW_SPACE_SIZE
    if (ms_mapped + words > MAX_NEW_SPACE_SIZE)
	ms_fatal("the heap would exceed MAX_NEW_SPACE_SIZE", words);
#endif
    mem = ms_map_aligned(chunks * MS_REGION_BYTES);
    if (mem == NULL)
	ms_fatal("cannot map a region", words);
#if MS_ADDR_BITS < OAK_WORD_SIZE
    if ((uintptr_t)mem >> MS_ADDR_BITS)
	ms_fatal("a region was mapped beyond the address range the"
		 " lookup table covers", words);
#endif
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: mapped a region of %zu chunk%s"
		" (%zu words mapped in %zu regions, budget %zu).\n",
		chunks, chunks == 1 ? "" : "s", ms_mapped + words,
		ms_nregions + 1, (size_t)e_next_newspace_size);
    return ms_region_new(mem, chunks);
}

static void
ms_region_free(ms_region_t *r)
{
    free(r->objstart);
    free(r->mark);
    free(r->freebm);
#ifdef OAK_GC_VERIFY
    free(r->verify_born);
#endif
    free(r);
}

/* Unmap R, which nothing refers into.  Under alloc_lock, no sweep in
   progress and no marker running. */
static void
ms_region_unmap(ms_region_t *r)
{
    ms_region_t **pp = &ms_regions, *prev = NULL;

    while (*pp != r) {
	prev = *pp;
	pp = &(*pp)->next;
    }
    *pp = r->next;
    if (ms_regions_tail == r)
	ms_regions_tail = prev;
    if (alloc_region == r)
	alloc_region = NULL;
    ms_table_set(r, NULL);
    ms_slot_free(r);
    ms_mapped -= r->chunks * MS_REGION_WORDS;
    ms_nregions--;
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: unmapped a region of %zu chunk%s"
		" (%zu words mapped in %zu regions, budget %zu).\n",
		r->chunks, r->chunks == 1 ? "" : "s", ms_mapped,
		ms_nregions, (size_t)e_next_newspace_size);
    ms_unmap_aligned(r->start, r->chunks * MS_REGION_BYTES);
    ms_region_free(r);
}

size_t
ms_mapped_words(void)
{
    return ms_mapped;
}

size_t
ms_allocated_words(void)
{
    size_t n = 0;
    ms_region_t *r;

    for (r = ms_regions; r; r = r->next)
	n += (size_t)(r->top - r->start);
    return n;
}

size_t
ms_region_count(void)
{
    return ms_nregions;
}

ssize_t
ms_get_data(const ref_t *p)
{
    ms_region_t *r = ms_region_of(p);

    if (r == NULL)
	return -1;
    return (ssize_t)(r->slot * MS_REGION_WORDS + (size_t)(p - r->start));
}

ref_t *
ms_crunch(size_t i)
{
    ms_slot_table_t *t = (ms_slot_table_t *)OAK_ATOMIC_LOAD_REF(&ms_slots_ptr);
    size_t j = i / MS_REGION_WORDS;
    ms_region_t *r;
    ref_t *p;

    if (t == NULL || j >= t->n || (r = t->r[j]) == NULL)
	return NULL;
    p = r->start + (i - r->slot * MS_REGION_WORDS);
    return p < r->end ? p : NULL;
}

/* Whether a region may be mapped: within the budget plus the headroom.
   The budget is e_next_newspace_size (LOAD-REG/STORE-REG
   next-newspace-size), set after every cycle to the copying
   collector's rule, never below the configured heap size (--size-heap,
   original_newspace_size).  With threads a cycle is asked for when the
   heap reaches the budget less the headroom (ms_region_map), and the
   mutators go on mapping up to the budget plus the headroom while it
   runs; a thread that needs more than that waits for the cycle.  The
   headroom is twice what was allocated during the last cycle's mark,
   between an eighth and a half of the budget. */
#define MS_RECLAIM_FACTOR 3

static bool
ms_may_map(void)
{
    size_t room = ms_headroom;
    size_t limit;

#ifdef THREADS
    /* While a cycle runs the runway is at least half the budget,
       whatever the headroom has learnt: the headroom sets when a
       cycle is asked for, this what the mutators may still map before
       the mark ends -- a wait costs them more than a region. */
    if (SHARED_GET(gc_concurrent_in_progress)
	&& room < (size_t)e_next_newspace_size / 2)
	room = (size_t)e_next_newspace_size / 2;
#endif
    limit = (size_t)e_next_newspace_size + room;
#ifdef MAX_NEW_SPACE_SIZE
    if (limit > MAX_NEW_SPACE_SIZE)
	limit = MAX_NEW_SPACE_SIZE;
#endif
    return ms_mapped < limit;
}

/* Words of the objects the mark traced this cycle: the live data, less
   what was born black meanwhile. */
static size_t marked_words;

/* Words allocated while the last cycle's mark ran, and whether a
   thread ran out of room and waited during the cycle.  What is
   allocated during a mark is born black and freed only by the next
   cycle, so the budget counts twice that on top of three times the
   live data (a program allocating faster than a mark runs would
   otherwise find each sweep freeing next to nothing, and wait at
   every cycle); it is also at least the live data plus
   MS_CYCLE_SPACING times that, so that a program allocating fast
   against little live data gets a cycle every so many cycle lengths
   rather than one after another (every cycle costs every thread two
   pauses), and at least MS_MIN_CYCLE_MS of allocation at the rate
   measured between the last two snapshots, for the same reason; and
   it grows by half after a cycle in which a thread waited.  The
   headroom is what was allocated during the mark, between an eighth
   and a half of the budget. */
static size_t ms_alloc_during_mark;	/* smoothed over the cycles */
#ifdef THREADS
static double ms_alloc_rate;		/* words per ms, smoothed */
static gc_ns_t ms_snapshot_ns;		/* when the mark began */
static bool ms_waited;
#endif
#define MS_CYCLE_SPACING 16
#define MS_MIN_CYCLE_MS 32

static void
ms_set_pacing(void)
{
#ifdef THREADS
    size_t budget = (size_t)e_next_newspace_size;
    size_t h = ms_alloc_during_mark;

    if (h < budget / 8)
	h = budget / 8;
    if (h > budget / 2)
	h = budget / 2;
    if (trace_gc > 1 && h != ms_headroom)
	fprintf(stderr, "; MS-GC: %zu words allocated during the mark%s:"
		" headroom %zu -> %zu.\n", ms_alloc_during_mark,
		ms_waited ? ", a thread waited" : "", ms_headroom, h);
    ms_headroom = h;
    ms_waited = false;
#else
    ms_headroom = 0;
#endif
}

static void
ms_set_budget(size_t amount)
{
    size_t want = MS_RECLAIM_FACTOR * marked_words + amount;

#ifdef THREADS
    {
	/* Between cycles: at least MS_CYCLE_SPACING marks' worth of
	   allocation, and at least MS_MIN_CYCLE_MS of it at the rate
	   measured between the last two snapshots. */
	size_t spacing = MS_CYCLE_SPACING * ms_alloc_during_mark;
	size_t period = (size_t)(ms_alloc_rate * MS_MIN_CYCLE_MS);
	size_t old = (size_t)e_next_newspace_size;

	want += 2 * ms_alloc_during_mark;
	if (period > spacing)
	    spacing = period;
	if (want < marked_words + 2 * ms_alloc_during_mark + spacing)
	    want = marked_words + 2 * ms_alloc_during_mark + spacing;
	if (ms_waited && want < old + old / 2)
	    want = old + old / 2;
	/* No more than doubled in one cycle: one long cycle, with a
	   lot allocated during it, is not a trend. */
	if (want > 2 * old)
	    want = 2 * old;
    }
#endif
    if (want < original_newspace_size)
	want = original_newspace_size;
#ifdef MAX_NEW_SPACE_SIZE
    if (want > MAX_NEW_SPACE_SIZE)
	want = MAX_NEW_SPACE_SIZE;
#endif
    if (trace_gc > 1 && want != (size_t)e_next_newspace_size)
	fprintf(stderr, "; MS-GC: %zu words live in %zu mapped: "
		"budget %zu -> %zu.\n", marked_words, ms_mapped,
		(size_t)e_next_newspace_size, want);
    e_next_newspace_size = want;
    ms_set_pacing();
}


/* ------------------------------------------------------------------ */
/*  Size classes                                                       */
/* ------------------------------------------------------------------ */

/*
 * Classes 0 to 31 each hold one size, 1 to 32 words; above that a
 * class holds a range, to its maximum:
 *
 * Class   Max words
 *  32      48
 *  33      64
 *  34      96
 *  35     128
 *  36     192
 *  37     256
 *  38     512
 *  39    1024
 *  40    inf   (large objects)
 *
 * The allocator takes the first entry of a request's class that is
 * big enough.  In a class holding a range, entries smaller than the
 * request are walked past, and a heap that keeps many small objects
 * alive between dead ones fills a class with such holes: every
 * allocation then walked them all, and the time to build a big live
 * structure grew with its square.  One size per class for the sizes
 * nearly every object has makes the first entry always fit.
 */

#define MS_EXACT_CLASSES 32

static const size_t class_max[NUM_SIZE_CLASSES] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
    48, 64, 96, 128, 192, 256, 512, 1024,
    (size_t)-1   /* large: no upper bound */
};

int
ms_size_class(size_t n)
{
    /* The smallest class whose max >= n: direct for the exact classes,
       a short scan above them. */
    if (n <= MS_EXACT_CLASSES)
	return n == 0 ? 0 : (int)n - 1;
    for (int i = MS_EXACT_CLASSES; i < NUM_SIZE_CLASSES; i++)
	if (n <= class_max[i])
	    return i;
    return NUM_SIZE_CLASSES - 1;
}

size_t
ms_class_max_words(int sc)
{
    return class_max[sc];
}


/* ------------------------------------------------------------------ */
/*  Free lists                                                         */
/* ------------------------------------------------------------------ */

/*
 * Each free-list entry occupies the dead object's memory:
 *   word[0] = next pointer (ref_t* cast to ref_t), 0 = end of list
 *   word[1] = the entry's size in words (class 0 entries have none)
 * An entry lies within one region, below its sweep_top; the sweep
 * that made it has passed it entirely (the sweeps, below), so the
 * allocator may use any entry on the lists.
 *
 * free_list_heads[sc] points to the first entry in class sc, or NULL.
 */

static ref_t *free_list_heads[NUM_SIZE_CLASSES];

/* Total words on free lists (for statistics / GC triggering). */
static size_t free_list_total_words;

/* A run of dead words onto its free list (the sweeps, below). */
static void ms_sweep_run_end(ref_t **run_start, size_t *run_len);

#define TLAB_MIN_FREE 257	/* a free run this big can be a TLAB */
static bool tlab_free_none;

/* Whether an object allocated below its region's sweep_top must be
   born black: during a concurrent mark (the sweep would free it
   otherwise), which with threads lasts through the clearing of the
   weak pointer table after it (the clearing, and a weak pointer's
   reader, test the mark bits: a new object's weak pointer would be
   cleared). */
#define MS_BORN_BLACK() \
    OAK_UNLIKELY(OAK_LOAD_RELAXED(&gc_phase) >= GC_PHASE_CONCURRENT_MARK)

/* An entry's size field, checked: a zero would loop the allocator,
   and in a debugging build an entry running past its region is a
   corrupt list. */
static inline bool
ms_entry_ok(ref_t *p, size_t size)
{
#ifdef FAST
    return size != 0;
#else
    ms_region_t *r;

    return size != 0 && (r = ms_region_of(p)) != NULL && p + size <= r->end;
#endif
}

ref_t *
ms_free_list_alloc(size_t n_words)
{
    int sc = ms_size_class(n_words);

    /* Only try the exact class — don't search larger classes.
       Within the class, only return entries with actual_size >= n_words. */
    {
	ref_t **prev = &free_list_heads[sc];
	ref_t *p = *prev;
	while (p) {
	    size_t actual_size = (sc == 0) ? 1 : (size_t)p[1];
	    if (!ms_entry_ok(p, actual_size)) {
		prev = (ref_t **)p;
		p = (ref_t *)(*p);
		continue;
	    }
	    if (actual_size >= n_words) {
		ms_region_t *r = ms_region_of(p);

		*prev = (ref_t *)(*p);
		ms_objstart_set(r, p);
		ms_free_clear(r, p);
		free_list_total_words -= actual_size;
		SHARED_ADD(ms_since_snapshot, actual_size);

		/* Born-black: during concurrent mark, objects allocated
		   from the free list (below sweep_top) must have their
		   mark bit set so sweep doesn't reclaim them. */
		if (MS_BORN_BLACK())
		    ms_mark_alloc(p);
#if defined(THREADS) && defined(OAK_GC_VERIFY)
		ms_verify_log_alloc(p, 3, n_words);
#endif

		/* Zero gap words beyond what the caller will use.
		   This prevents the copying GC's linear scavenge
		   from seeing stale PTR_TAG values in the gap,
		   and ensures no stale data leaks into live objects
		   via the sweep's length computation. */
		if (actual_size > n_words)
		    memset(p + n_words, 0,
			   (actual_size - n_words) * sizeof(ref_t));
		return p;
	    }
	    prev = (ref_t **)p;
	    p = (ref_t *)(*p);
	}
    }

    /* The exact class is empty: split the first entry of a larger
       class, and put the rest back on the list for its size.  Without
       this, a request whose class has run dry starts a collection
       however much else is free.  Each cycle starts the lists afresh. */
    for (int c = sc + 1; c < NUM_SIZE_CLASSES; c++) {
	ref_t **prev = &free_list_heads[c];
	ref_t *p = *prev;

	while (p) {
	    size_t actual_size = (size_t)p[1];

	    if (!ms_entry_ok(p, actual_size)) {
		prev = (ref_t **)p;
		p = (ref_t *)(*p);
		continue;
	    }
	    if (actual_size > n_words) {
		ref_t *rest = p + n_words;
		size_t rest_size = actual_size - n_words;
		int rc = ms_size_class(rest_size);
		ms_region_t *r = ms_region_of(p);

		*prev = (ref_t *)(*p);
		ms_objstart_set(r, p);
		ms_free_clear(r, p);
		ms_objstart_set(r, rest);
		rest[0] = (ref_t)free_list_heads[rc];
		if (rest_size >= 2)
		    rest[1] = (ref_t)rest_size;
		ms_free_set(r, rest);
		free_list_heads[rc] = rest;
		free_list_total_words -= n_words;
		SHARED_ADD(ms_since_snapshot, n_words);
		if (rest_size >= TLAB_MIN_FREE)
		    tlab_free_none = false;

		if (MS_BORN_BLACK())
		    ms_mark_alloc(p);
#if defined(THREADS) && defined(OAK_GC_VERIFY)
		ms_verify_log_alloc(p, 4, n_words);
#endif
		return p;
	    }
	    prev = (ref_t **)p;
	    p = (ref_t *)(*p);
	}
    }
    return NULL;
}


/* ------------------------------------------------------------------ */
/*  Bump areas: the regions' virgin tails                              */
/* ------------------------------------------------------------------ */

/* A TLAB begins and ends on a bitmap word's boundary (64 words), so
   its objstart bits are in words no other thread touches, and the
   fast path sets them with a plain store (MS_TLAB_OBJSTART) -- the
   atomic ms_objstart_set is for the shared words the slow paths and
   the collector write.  The words skipped to align a start are zeroed
   and given an objstart bit: a dead filler for the next sweep. */
#define TLAB_ALIGN 64

static ref_t *
ms_align_up(ms_region_t *r, ref_t *p)
{
    size_t off = BM_IDX(r, p) % TLAB_ALIGN;

    return off == 0 ? p : p + (TLAB_ALIGN - off);
}

static void
ms_filler(ms_region_t *r, ref_t *p, size_t words)
{
    if (words == 0)
	return;
    memset(p, 0, words * sizeof(ref_t));
    ms_objstart_set(r, p);
}

/* Words available in R's virgin tail, from an aligned start if asked. */
static size_t
ms_virgin_room(ms_region_t *r, bool aligned)
{
    ref_t *start = aligned ? ms_align_up(r, r->top) : r->top;

    return start < r->end ? (size_t)(r->end - start) : 0;
}

/* WORDS out of R's virgin tail. */
static ref_t *
ms_virgin_take(ms_region_t *r, size_t words, bool aligned)
{
    ref_t *start = aligned ? ms_align_up(r, r->top) : r->top;

    if (r->top == r->start)
	r->empty_cycles = 0;
    ms_filler(r, r->top, (size_t)(start - r->top));
    SHARED_ADD(ms_since_snapshot, (size_t)(start + words - r->top));
    SHARED_SET(r->top, start + words);	/* the markers read it */
    return start;
}

/* A region with WORDS of virgin room: the cursor region, else the
   first on the list, which becomes the cursor. */
static ms_region_t *
ms_region_with_room(size_t words, bool aligned)
{
    ms_region_t *r = alloc_region;

    if (r && ms_virgin_room(r, aligned) >= words)
	return r;
    if (words >= virgin_fail[aligned])
	return NULL;
    for (r = ms_regions; r; r = r->next)
	if (ms_virgin_room(r, aligned) >= words) {
	    alloc_region = r;
	    return r;
	}
    virgin_fail[aligned] = words;
    return NULL;
}

/* A new region with room for WORDS, the cursor from now on. */
static ms_region_t *
ms_map_for(size_t words)
{
    size_t chunks = (words + MS_REGION_WORDS - 1) / MS_REGION_WORDS;

    alloc_region = ms_region_map(chunks);
    return alloc_region;
}

/* WORDS from a virgin tail: a region with room, else a new region
   within the budget, or regardless of it when FORCE. */
static ref_t *
ms_virgin_alloc(size_t words, bool aligned, bool force)
{
    ms_region_t *r = ms_region_with_room(words, aligned);

    if (r == NULL) {
	if (!force && !ms_may_map())
	    return NULL;
	r = ms_map_for(words);
    }
    return ms_virgin_take(r, words, aligned);
}

void
ms_bump_alloc_notify(ref_t *p, size_t n_words)
{
    ms_objstart_set(ms_region_of(p), p);
    (void)n_words;
}


/* ------------------------------------------------------------------ */
/*  TLABs (thread-local allocation buffers)                            */
/* ------------------------------------------------------------------ */

/* With threads a TLAB per thread; without, the one at index 0 is the
   allocator's bump cursor, so that ALLOCATE's fast path is the same
   few instructions in both builds (data.h). */

ref_t *tlab_cursor_array[MS_TLAB_COUNT];
ref_t *tlab_end_array[MS_TLAB_COUNT];
ref_t *tlab_base_array[MS_TLAB_COUNT];
uint64_t *tlab_bm_array[MS_TLAB_COUNT];

static void
ms_tlab_install(int idx, ms_region_t *r, ref_t *start, ref_t *end)
{
    /* The unused tail of the TLAB being replaced is retired: zeroed,
       and given an objstart bit, so that it is neither absorbed into
       the extent of the object before it (a stale word there would
       be taken for a reference) nor left for a sweep to count as that
       object's. */
    ms_tlab_retire(tlab_cursor_array[idx], tlab_end_array[idx]);
    tlab_base_array[idx] = start;
    tlab_bm_array[idx] = &r->objstart[BM_IDX(r, start) / 64];
    tlab_cursor_array[idx] = start;
    tlab_end_array[idx] = end;
}

/* A TLAB out of a virgin tail: TLAB_SIZE words from a region with
   that much, else what a region has, down to TLAB_MIN_FREE or the
   request, else from a new region (within the budget, or regardless
   when FORCE). */
static ref_t *
ms_tlab_from_virgin(size_t min_words, bool force,
		    ms_region_t **out_r, ref_t **out_end)
{
    size_t least = min_words > TLAB_MIN_FREE ? min_words : TLAB_MIN_FREE;
    size_t words = TLAB_SIZE;
    ms_region_t *r = ms_region_with_room(TLAB_SIZE, true);
    ref_t *start;

    if (r == NULL && (r = ms_region_with_room(least, true)) != NULL)
	words = ms_virgin_room(r, true);
    if (r == NULL) {
	if (!force && !ms_may_map())
	    return NULL;
	r = ms_map_for(TLAB_SIZE);
    }
    start = ms_virgin_take(r, words, true);
    *out_r = r;
    *out_end = start + words;
    return start;
}

/* A TLAB out of a free-list entry: the biggest-class entry of at
   least TLAB_MIN_FREE words, trimmed to aligned edges, the trimmings
   going back on the lists.  During a concurrent mark the TLAB lies
   below its region's sweep_top, so everything allocated in it must be
   born black, which the fast path does not do: the TLAB's mark bits
   are all set as it is carved (ms_blacken), whole bitmap words of its
   own, so every object later placed in it is marked wherever it
   starts.  The sweep looks at objstart bits only, so the bits at
   other positions are harmless, and the next cycle clears them. */
/* No free run served last time, and none has been added since: the
   search would find nothing again (cleared by the sweeps and the
   split).  TLAB_MIN_FREE is the least size of every entry in the
   classes searched. */
static bool tlab_free_none = true;

#ifdef THREADS
static void ms_blacken(ms_region_t *r, ref_t *start, ref_t *end);
static void ms_scan_self(int idx, bool self);
static size_t gc_mark_epoch;
static size_t gc_scan_epoch[MAX_THREAD_COUNT];
#endif

static ref_t *
ms_tlab_from_free(size_t min_words, ms_region_t **out_r, ref_t **out_end)
{
    size_t need = min_words + 2 * TLAB_ALIGN;

    if (need < TLAB_MIN_FREE)
	need = TLAB_MIN_FREE;
    if (tlab_free_none)
	return NULL;
    for (int c = NUM_SIZE_CLASSES - 1; c >= 0 && class_max[c] >= need; c--) {
	ref_t **prev = &free_list_heads[c];
	ref_t *p = *prev;

	while (p) {
	    size_t actual_size = (size_t)p[1];

	    if (!ms_entry_ok(p, actual_size)) {
		prev = (ref_t **)p;
		p = (ref_t *)(*p);
		continue;
	    }
	    if (actual_size >= need) {
		ms_region_t *r = ms_region_of(p);
		ref_t *start = ms_align_up(r, p);
		ref_t *end = p + actual_size;
		size_t tail = BM_IDX(r, end) % TLAB_ALIGN;
		size_t head = (size_t)(start - p);

		*prev = (ref_t *)(*p);
		ms_free_clear(r, p);
		free_list_total_words -= actual_size;
		end -= tail;
		if (head != 0) {
		    size_t len = head;
		    ms_sweep_run_end(&p, &len);	/* keeps p's objstart bit */
		}
		if (tail != 0) {
		    ref_t *t = end;
		    size_t len = tail;

		    ms_objstart_set(r, t);
		    ms_sweep_run_end(&t, &len);
		}
		/* No more than a TLAB's worth; the rest goes back on its
		   list.  A whole big run as one TLAB counted as handed out
		   at once, which brought cycles on far too early, and
		   during a mark its unused tail is retired black at the
		   remark and freed only by the next cycle. */
		if ((size_t)(end - start) > TLAB_SIZE) {
		    ref_t *rest = start + TLAB_SIZE;
		    size_t len = (size_t)(end - rest);

		    ms_objstart_set(r, rest);
		    ms_sweep_run_end(&rest, &len);
		    end = start + TLAB_SIZE;
		}
#ifdef THREADS
		if (MS_BORN_BLACK())
		    ms_blacken(r, start, end);
#endif
		SHARED_ADD(ms_since_snapshot, (size_t)(end - start));
		*out_r = r;
		*out_end = end;
		return start;
	    }
	    prev = (ref_t **)p;
	    p = (ref_t *)(*p);
	}
    }
    tlab_free_none = true;
    return NULL;
}


/* Whether a request of N words can be met without collecting: by a
   free-list entry (of its class or a larger one, see the split above)
   big enough for it, from a region's virgin tail, or from a region
   the budget allows mapping.  Total free words say nothing about
   that: the lists could hold any amount in pieces all smaller than
   N.  The same tests as the allocator's, exactly: a request this says
   fits must then be met, or the caller would collect for ever. */
static bool
ms_space_for(size_t n_words)
{
    int sc = ms_size_class(n_words);

    for (int c = sc; c < NUM_SIZE_CLASSES; c++) {
	ref_t *p = free_list_heads[c];
	while (p) {
	    size_t actual_size = (c == 0) ? 1 : (size_t)p[1];
	    if (!ms_entry_ok(p, actual_size)) {
		p = (ref_t *)(*p);
		continue;
	    }
	    if (c == sc ? actual_size >= n_words : actual_size > n_words)
		return true;
	    p = (ref_t *)(*p);
	}
    }
    if (ms_region_with_room(n_words, false))
	return true;
    return ms_may_map();
}


ref_t *
ms_alloc_slow_locked(size_t n_words, int idx)
{
    ref_t *p;

#ifdef THREADS
    /* A thread whose stacks are unscanned this cycle allocates only
       white objects (its old TLAB's, below sweep_top, which the marker
       traces when they are reachable).  Anything from here on would be
       black -- a TLAB above sweep_top or blackened, a born-black
       entry -- and a fresh object's initializing stores are not
       barriered, so a reference held only by the unscanned stack and
       stored into one would be lost.  So the thread scans itself first
       (its stacks are synchronized for the slow path), under
       alloc_lock, where the snapshot cannot come between the scan and
       the allocation.  The round, if one is pending, is completed at
       the thread's next safepoint; a thread created after the roots'
       round holds only references the marker reaches, and scans
       itself here all the same.  Not before the snapshot, while the
       threads acknowledge the barrier: nothing is born black yet, and
       what a scan finds then does not count (GC-12). */
    if (SHARED_GET(gc_satb_active)
	&& SHARED_GET(gc_phase) == GC_PHASE_CONCURRENT_MARK
	&& SHARED_GET(gc_scan_epoch[idx]) != SHARED_GET(gc_mark_epoch))
	ms_scan_self(idx, true);

    /* The trigger: a cycle is asked for when the heap's occupancy --
       what the last mark found live, and what has been handed out
       since its snapshot -- comes within the headroom of the budget,
       so that the cycle ends before the mutators run out of room. */
    if (!SHARED_GET(gc_concurrent_in_progress) && !SHARED_GET(gc_requested)
	&& SHARED_GET(marked_words) + SHARED_GET(ms_since_snapshot) + ms_headroom
	   >= (size_t)e_next_newspace_size)
	ms_request_cycle("heap at its trigger");
#endif

    /* 1. A small request wants a TLAB, so that the ones after it take
       no lock: out of a big free entry, sweeping for one if need be,
       else out of a virgin tail. */
    if (n_words <= TLAB_SIZE) {
	ms_region_t *r;
	ref_t *new_end, *new_start;

	for (;;) {
	    new_start = ms_tlab_from_free(n_words, &r, &new_end);
	    if (new_start || !ms_lazy_sweep_one())
		break;
	}
	if (!new_start)
	    new_start = ms_tlab_from_virgin(n_words, false, &r, &new_end);
	if (new_start) {
	    ms_tlab_install(idx, r, new_start, new_end);
	    tlab_cursor_array[idx] = new_start + n_words;
	    MS_TLAB_OBJSTART(idx, new_start);
	    return new_start;
	}
    }

    /* 2. Try free list: a large request, or scraps only. */
    p = ms_free_list_alloc(n_words);
    if (p)
	return p;

    /* 2b. Try lazy sweep to populate free lists. */
    while (ms_lazy_sweep_one()) {
	p = ms_free_list_alloc(n_words);
	if (p)
	    return p;
    }

    /* 3. A virgin tail, or a new region within the budget. */
    p = ms_virgin_alloc(n_words, false, false);
    if (p) {
	ms_bump_alloc_notify(p, n_words);
	return p;
    }

    if (trace_gc > 2) {
	ms_region_t *r;
	size_t rooms = 0, biggest = 0, empties = 0;

	for (r = ms_regions; r; r = r->next) {
	    size_t room = ms_virgin_room(r, false);
	    if (room >= n_words)
		rooms++;
	    if (room > biggest)
		biggest = room;
	    if (r->top == r->start)
		empties++;
	}
	fprintf(stderr, "; MS-GC: no room for %zu words: sweep %s at region"
		" %p, tlab_free_none %d, virgin_fail %zu/%zu, %zu regions with"
		" room (biggest %zu), %zu empty, free %zu.\n",
		n_words, lazy_sweep_active ? "active" : "done",
		(void *)sweep_region, tlab_free_none, virgin_fail[0],
		virgin_fail[1], rooms, biggest, empties, free_list_total_words);
    }
    return NULL;  /* GC needed */
}


/* After a cycle has left nothing big enough: the heap grows past its
   budget, which follows.  There is no copying fallback. */
static ref_t *
ms_alloc_beyond_budget(size_t n_words, int idx, const char *reason)
{
    ref_t *p;

    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: nothing big enough after the cycle"
		" (%s): growing past the budget.\n", reason);
    if (n_words <= TLAB_SIZE) {
	ms_region_t *r;
	ref_t *end;

	p = ms_tlab_from_virgin(n_words, true, &r, &end);
	ms_tlab_install(idx, r, p, end);
	tlab_cursor_array[idx] = p + n_words;
	MS_TLAB_OBJSTART(idx, p);
    } else {
	p = ms_virgin_alloc(n_words, false, true);
	ms_bump_alloc_notify(p, n_words);
    }
    if (ms_mapped > (size_t)e_next_newspace_size) {
	e_next_newspace_size = ms_mapped;
	ms_set_pacing();
    }
    return p;
}

/* ALLOCATE's slow path, out of line (data.h). */
ref_t *
ms_allocate_slow(size_t words, char *reason)
{
    int idx = MS_TLAB_INDEX;
    ref_t *p;

#ifdef THREADS
    /* Not a blocking lock: a thread blocked in one could not do its
       part of a handshake round.  A spin, then yields: the GC thread
       sweeping in the background holds the lock a block at a time,
       and on one CPU a spinner would hold it off for its slice. */
    {
	int spins = 0;

	while (oak_mutex_trylock(&alloc_lock) != 0) {
	    if (OAK_LOAD_RELAXED(&gc_pending))
		wait_for_gc();
	    else if (++spins > 64)
		oak_thread_yield();
	    else
		OAK_CPU_RELAX();
	}
    }
#endif
    p = ms_alloc_slow_locked(words, idx);
    /* ms_collect runs a cycle, or with threads waits for the GC
       thread's to end (asking for one if none is running); a request
       still unmet after it maps a region past the budget. */
    while (!p) {
	ms_collect(false, reason, words);
	p = ms_alloc_slow_locked(words, idx);
	if (!p)
	    p = ms_alloc_beyond_budget(words, idx, reason);
    }
#if defined(THREADS) && defined(OAK_GC_VERIFY)
    ms_verify_log_alloc(p, 2, words);
#endif
#ifdef THREADS
    oak_mutex_unlock(&alloc_lock);
#endif
    return p;
}

void
ms_tlab_retire(ref_t *cursor, ref_t *end)
{
    size_t remaining;

    if (!cursor || cursor >= end)
	return;
    remaining = (size_t)(end - cursor);

    /* Zero the unused region so it doesn't confuse the mark phase
       (zeroed words are fixnum 0, not pointers). */
    memset(cursor, 0, remaining * sizeof(ref_t));

    /* Set an objstart bit so the sweep can find and reclaim it. */
    ms_objstart_set(ms_region_of(cursor), cursor);
}


void
ms_tlab_retire_all(void)
{
#ifdef THREADS
    extern int next_index;
    int n = OAK_LOAD_RELAXED(&next_index);   /* snapshot under alloc_lock */
#else
    int n = 1;
#endif

    for (int i = 0; i < n; i++) {
	/* A dead thread's TLAB is still worth retiring so the sweep can
	   reclaim it; only its stacks have gone away. */
	ms_tlab_retire(tlab_cursor_array[i], tlab_end_array[i]);
	tlab_cursor_array[i] = NULL;
	tlab_end_array[i] = NULL;
	tlab_base_array[i] = NULL;
	tlab_bm_array[i] = NULL;
    }
}


/* ------------------------------------------------------------------ */
/*  SATB write barrier buffers                                         */
/* ------------------------------------------------------------------ */

int gc_satb_active = 0;

/* --gc-threads (gc.h): the threads marking in parallel with the
   concurrent collector, 0 for the default; in every build, so that
   the option is accepted in every build. */
int gc_threads_wanted;

/*
 * Dropping an entry would break the snapshot-at-the-beginning
 * invariant: an object whose last remaining reference was overwritten
 * during concurrent mark would never be marked and would then be
 * swept while still live.  A mutator can easily overwrite more than
 * SATB_BUFFER_SIZE pointer slots in one mark phase, so with threads a
 * full buffer is handed to the marker and a fresh one begun (without
 * threads the one buffer grows; it is never used, the mark being
 * stop-the-world there).
 *
 * Each buffer is private to one thread: only that thread appends to
 * it (the GC thread on its behalf while it is parked), and it hands
 * the buffer over at each handshake.  The buffer carries the epoch
 * of the cycle its entries belong to: entries logged after a cycle's
 * last handshake, before the barrier went off, are stale by the next
 * cycle, and are discarded at its first append.
 */

#ifdef THREADS
ref_t *satb_buffer_array[MAX_THREAD_COUNT];
size_t satb_count_array[MAX_THREAD_COUNT];
size_t satb_size_array[MAX_THREAD_COUNT];
static size_t satb_epoch_array[MAX_THREAD_COUNT];
#else
ref_t *satb_buffer;
size_t satb_count = 0;
size_t satb_size = 0;
#endif

/* Make room for one more entry in a SATB buffer. */
static void
satb_room(ref_t **bufp, size_t count, size_t *sizep)
{
    size_t new_size;
    ref_t *bigger;

    if (count < *sizep)
	return;

    new_size = *sizep ? 2 * *sizep : SATB_BUFFER_SIZE;
    bigger = (ref_t *)realloc(*bufp, new_size * sizeof(ref_t));
    if (bigger == NULL) {
	fprintf(stderr,
		"\nFatal error: out of memory growing a GC write barrier"
		" buffer to %zu entries.\n", new_size);
	oak_exit(EXIT_FAILURE);
    }
    *bufp = bigger;
    *sizep = new_size;
}

#ifdef THREADS
/* The cycle's epoch, and each thread's scan state: a thread whose
   gc_scan_epoch is not the cycle's has not scanned its stacks this
   cycle, and its barrier logs the values it stores as well as the
   ones it overwrites ("Handshakes", below).  The GC thread advances
   the epoch before it turns the barrier on (a release), and the
   barrier reads it after the flag (an acquire). */
static size_t gc_mark_epoch;
static size_t gc_scan_epoch[MAX_THREAD_COUNT];

/* Buffers handed to the markers, full or at a handshake: packets of
   refs on their work list ("Parallel marking", below). */
static void ms_work_put(ref_t *buf, size_t count, size_t epoch, int kind);
#define MS_WORK_REFS 0

/* The buffer of thread IDX is this cycle's: entries of an earlier
   epoch are dropped. */
static inline void
satb_fresh(int idx)
{
    size_t epoch = SHARED_GET(gc_mark_epoch);

    if (satb_epoch_array[idx] != epoch) {
	satb_epoch_array[idx] = epoch;
	satb_count_array[idx] = 0;
    }
}

/* Thread IDX's buffer goes to the marker, and it starts a fresh one. */
static void
satb_handoff(int idx)
{
    if (satb_buffer_array[idx] == NULL || satb_count_array[idx] == 0)
	return;
    ms_work_put(satb_buffer_array[idx], satb_count_array[idx],
		satb_epoch_array[idx], MS_WORK_REFS);
    satb_buffer_array[idx] = NULL;
    satb_size_array[idx] = 0;
    satb_count_array[idx] = 0;
}

static void
satb_append(int idx, ref_t v)
{
    satb_fresh(idx);
    if (satb_count_array[idx] >= satb_size_array[idx]) {
	satb_handoff(idx);
	satb_room(&satb_buffer_array[idx], 0, &satb_size_array[idx]);
    }
    satb_buffer_array[idx][satb_count_array[idx]++] = v;
}

void
satb_log_store(ref_t *addr, ref_t v)
{
    int idx = oak_thread_index_var;
    ref_t old_val;

    OAK_ATOMIC_FENCE_ACQUIRE();	/* the epoch, after the flag */
    old_val = OAK_LOAD_RELAXED(addr);	/* another thread may be storing */
    /* Only pointer-tagged values (skip fixnums and immediates). */
    if (old_val & PTR_MASK)
	satb_append(idx, old_val);
    if ((v & PTR_MASK)
	&& SHARED_GET(gc_scan_epoch[idx]) != SHARED_GET(gc_mark_epoch))
	satb_append(idx, v);
}

void
satb_log_value(ref_t v)
{
    if (v & PTR_MASK) {
	OAK_ATOMIC_FENCE_ACQUIRE();
	satb_append(oak_thread_index_var, v);
    }
}
#else
static void
satb_append(ref_t v)
{
    satb_room(&satb_buffer, satb_count, &satb_size);
    satb_buffer[satb_count++] = v;
}

void
satb_log_store(ref_t *addr, ref_t v)
{
    ref_t old_val = *addr;

    (void)v;
    if (old_val & PTR_MASK)
	satb_append(old_val);
}

void
satb_log_value(ref_t v)
{
    if (v & PTR_MASK)
	satb_append(v);
}
#endif


/* ------------------------------------------------------------------ */
/*  Concurrent marking state                                           */
/* ------------------------------------------------------------------ */

int gc_phase = GC_PHASE_IDLE;
#ifdef THREADS
int gc_weak_window = 0;
#endif

#ifdef THREADS
/*
 * The GC thread.  Every cycle runs on a thread of its own, started at
 * the first request, so that no mutator is out of action for the
 * length of a mark: a mutator asks for a cycle (ms_request_cycle: at
 * the trigger, or an explicit GC) and goes on, or when it has no room
 * left waits for the next cycle to end (ms_wait_cycle), parked at a
 * safepoint.  The GC thread has no slot in the thread arrays: it
 * runs no Oaklisp code, allocates nothing, holds no roots, and the
 * stop-the-world handshakes it runs do not wait for it; its index is
 * MS_GC_THREAD_INDEX.  A dump or a world load, which move or unmap
 * the heap, hold it off (ms_gc_hold) until they are done.
 */
int gc_concurrent_in_progress = 0;

static oak_mutex_t gc_concurrent_lock = OAK_MUTEX_INITIALIZER;
static oak_cond_t  gc_concurrent_done_cv = OAK_COND_INITIALIZER;
static oak_cond_t  gc_request_cv = OAK_COND_INITIALIZER;
static int gc_requested;		/* a cycle is wanted */
static const char *gc_request_reason;
static size_t gc_request_amount;	/* the most a waiter needs */
static unsigned long gc_cycles_done;
static int gc_sweeping;			/* the GC thread sweeps in the background */
static int gc_hold;			/* dumps and world loads in progress */
static bool gc_thread_started;

static void *ms_gc_thread_main(void *arg);
static void ms_background_sweep(void);
static bool ms_help_mark(int idx);
static int ms_cpus;			/* the CPUs the process may run on */
static bool ms_run_open;
static oak_mutex_t ms_work_lock = OAK_MUTEX_INITIALIZER;
static oak_cond_t ms_work_cv = OAK_COND_INITIALIZER;
static oak_cond_t ms_run_cv = OAK_COND_INITIALIZER;

void
gc_safepoint_init(void)
{
#ifdef OAK_NEEDS_DYNAMIC_MUTEX_INIT
    oak_mutex_init(&gc_concurrent_lock);
    oak_cond_init(&gc_concurrent_done_cv);
    oak_cond_init(&gc_request_cv);
    oak_mutex_init(&ms_work_lock);
    oak_cond_init(&ms_work_cv);
    oak_cond_init(&ms_run_cv);
    oak_mutex_init(&gc_hs_lock);
    oak_cond_init(&gc_hs_cv);
#endif
}

/* Under gc_concurrent_lock. */
static void
ms_gc_thread_start_locked(void)
{
    oak_thread_t t;

    if (gc_thread_started)
	return;
    if (oak_thread_create(&t, ms_gc_thread_main, NULL) != 0) {
	fprintf(stderr, "\nFatal error: cannot start the GC thread.\n");
	oak_exit(EXIT_FAILURE);
    }
    gc_thread_started = true;
}

/* Ask for a cycle, unless one is running or already asked for. */
static void
ms_request_cycle(const char *reason)
{
    oak_mutex_lock(&gc_concurrent_lock);
    if (!SHARED_GET(gc_concurrent_in_progress) && !SHARED_GET(gc_requested)) {
	SHARED_SET(gc_requested, 1);
	gc_request_reason = reason;
	ms_gc_thread_start_locked();
	oak_cond_broadcast(&gc_request_cv);
    }
    oak_mutex_unlock(&gc_concurrent_lock);
}

/* No room for AMOUNT words (ALLOC), or a collection the program asked
   for: wait for the next cycle to end (asking for one if none is
   running), parked at a safepoint.  Only an allocation's wait counts
   as a thread having waited, which grows the budget (ms_set_budget):
   a program calling GC in a loop is not short of room.  alloc_lock is
   held on entry and again on return. */
static void
ms_wait_cycle(const char *reason, size_t amount, bool alloc)
{
    int idx = *(int *)oak_tls_get(index_key);
    unsigned long target;
    gc_timer_t wait;

    gc_stats_begin(&wait, GC_EV_ALLOC_WAIT);
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: thread %d waits for a cycle (%s, %zu words):"
		" %zu mapped, budget %zu, headroom %zu, %zu free, phase %d.\n",
		idx, reason, amount, ms_mapped, (size_t)e_next_newspace_size,
		ms_headroom, free_list_total_words, SHARED_GET(gc_phase));
    oak_mutex_unlock(&alloc_lock);
    /* Advertise that we are parked for the whole time we are out of
       action, including while re-acquiring the allocator lock: the
       stop-the-world handshake spins until every thread's gc_ready
       flag is set. */
    GC_READY_SET(idx);
    oak_mutex_lock(&gc_concurrent_lock);
    target = gc_cycles_done + 1;
    if (alloc)
	ms_waited = true;
    if (amount > gc_request_amount)
	gc_request_amount = amount;
    if (!SHARED_GET(gc_concurrent_in_progress) && !SHARED_GET(gc_requested)) {
	SHARED_SET(gc_requested, 1);
	gc_request_reason = reason;
	ms_gc_thread_start_locked();
	oak_cond_broadcast(&gc_request_cv);
    }
    /* Until the cycle ends: help the trace while one runs (a run
       starting wakes the waiters here), else wait.  The run is tested
       again under the lock: a run opened between the test and the
       wait would otherwise be missed. */
    while (gc_cycles_done < target) {
	oak_mutex_unlock(&gc_concurrent_lock);
	(void)ms_help_mark(idx);
	oak_mutex_lock(&gc_concurrent_lock);
	if (gc_cycles_done < target && !SHARED_GET(ms_run_open))
	    oak_cond_wait(&gc_concurrent_done_cv, &gc_concurrent_lock);
    }
    oak_mutex_unlock(&gc_concurrent_lock);
    /* Leave the parked state the way wait_for_gc does: under gc_lock,
       which the GC thread holds for the whole of a stop-the-world
       pause.  Clearing gc_ready without it let a thread woken here run
       straight through the next cycle's initial mark, which had
       counted it as parked, so what it allocated meanwhile was neither
       a root nor born black. */
    oak_mutex_lock(&gc_lock);
    GC_READY_CLEAR(idx);
    oak_mutex_unlock(&gc_lock);
    while (oak_mutex_trylock(&alloc_lock) != 0) {
	if (OAK_LOAD_RELAXED(&gc_pending))
	    wait_for_gc();
	else
	    oak_thread_yield();
    }
    gc_stats_end(&wait, GC_EV_ALLOC_WAIT, reason);
}

void
ms_gc_hold(void)
{
    int idx = *(int *)oak_tls_get(index_key);

    /* Parked while waiting: the cycle's pauses need us at a
       safepoint. */
    GC_READY_SET(idx);
    oak_mutex_lock(&gc_concurrent_lock);
    gc_hold++;
    while (SHARED_GET(gc_concurrent_in_progress) || SHARED_GET(gc_sweeping))
	oak_cond_wait(&gc_concurrent_done_cv, &gc_concurrent_lock);
    oak_mutex_unlock(&gc_concurrent_lock);
    oak_mutex_lock(&gc_lock);
    GC_READY_CLEAR(idx);
    oak_mutex_unlock(&gc_lock);
}

void
ms_gc_release(void)
{
    oak_mutex_lock(&gc_concurrent_lock);
    if (gc_hold > 0 && --gc_hold == 0 && SHARED_GET(gc_requested))
	oak_cond_broadcast(&gc_request_cv);
    oak_mutex_unlock(&gc_concurrent_lock);
}


/* ------------------------------------------------------------------ */
/*  Handshakes                                                         */
/* ------------------------------------------------------------------ */

/*
 * A mark stops no thread for any other.  Its roots are taken one
 * thread at a time: the GC thread asks for a round (gc_hs_request, a
 * number; gc_pending makes every mutator look), and each mutator does
 * its part at its next safepoint (ms_handshake_poll, from wait_for_gc,
 * where its stacks are synchronized), or the GC thread does it for a
 * thread parked, sleeping, waiting or blocked in C (gc_ready set:
 * its stacks are synchronized too, and it leaves that state under
 * gc_lock, which the GC thread holds meanwhile).  The round is over
 * when every live thread's gc_hs_done is the request.
 *
 * The first handshake of a cycle (the thread's gc_scan_epoch is not
 * the cycle's) retires the thread's TLAB and scans its registers and
 * stacks into its barrier buffer, which the marker drains; every
 * handshake hands the buffer over.  The barrier makes this sound
 * (satb_log_store): it logs the value overwritten always, the
 * snapshot's rule, and while the thread's stacks are unscanned the
 * value stored too, so a reference held only by an unscanned stack
 * and stored into an already-marked object survives the stack
 * dropping it; a scanned stack holds only references the marker will
 * reach (loaded from marked objects, logged, or allocated black).
 *
 * Before that, and before the snapshot, one round only acknowledges
 * (gc_hs_ack_round: no scan, the buffer handed over): a thread that had read the barrier's flag
 * off just as it went on could still make the store the read was for,
 * unlogged, after the roots round had scanned another thread that then
 * loaded the overwritten value, the snapshot's only path to it (GC-4).
 * A safepoint never comes between the read and the store, so once
 * every thread has passed one, every store sees the barrier on.
 *
 * The mark ends by rounds of flushes: after one that marks nothing
 * new (every buffer drained, the mark stack empty before and after),
 * everything reachable is marked, whatever the mutators go on doing.
 * An entry logged after a thread's flush in that round refers to an
 * object the marker read before the overwrite -- or the object was
 * found from an entry drained in the round, which marked it.
 */
static size_t gc_hs_request;			/* the round asked for */
static size_t gc_hs_ack_round;			/* a round with no scans */
static size_t gc_hs_done[MAX_THREAD_COUNT];	/* the last done, per thread */
/* The GC thread waits here between looks at the threads, and a thread
   that has done its part signals it (without the lock: a signal lost
   in the window costs the timed wait's millisecond, no more), so that
   on one core the round ends when the last thread is in, not when its
   slice ends. */
static oak_mutex_t gc_hs_lock = OAK_MUTEX_INITIALIZER;
static oak_cond_t gc_hs_cv = OAK_COND_INITIALIZER;

static void ms_scan_thread_roots(int idx, void (*sink)(int, ref_t));

static void
ms_satb_sink(int idx, ref_t r)
{
    satb_append(idx, r);
}

/* Thread IDX's scan, the first handshake of a cycle: its TLAB
   retired, its roots into its buffer, the buffer to the marker.  By
   the thread itself (SELF) with its stacks synchronized -- at a
   safepoint, or on the allocator's slow path before it allocates
   anything black (ms_alloc_slow_locked) -- or by the GC thread for a
   parked one, under gc_lock. */
static void
ms_scan_self(int idx, bool self)
{
    gc_timer_t scan;

    gc_stats_begin(&scan, GC_EV_SCAN);
    /* The TLAB carved before the snapshot: what is allocated from it
       now would lie below sweep_top unmarked. */
    ms_tlab_retire(tlab_cursor_array[idx], tlab_end_array[idx]);
    tlab_cursor_array[idx] = NULL;
    tlab_end_array[idx] = NULL;
    tlab_base_array[idx] = NULL;
    tlab_bm_array[idx] = NULL;
    satb_fresh(idx);
    ms_scan_thread_roots(idx, ms_satb_sink);
    SHARED_SET(gc_scan_epoch[idx], SHARED_GET(gc_mark_epoch));
    satb_handoff(idx);
    if (self)
	gc_stats_end(&scan, GC_EV_SCAN, NULL);
}

/* Thread IDX's part of round ROUND: by the thread itself (SELF), at
   a safepoint, or by the GC thread for a parked one, under gc_lock. */
static void
ms_handshake(int idx, size_t round, bool self)
{
    if (round != SHARED_GET(gc_hs_ack_round)
	&& SHARED_GET(gc_scan_epoch[idx]) != SHARED_GET(gc_mark_epoch))
	ms_scan_self(idx, self);
    satb_handoff(idx);
    /* A release: the GC thread that sees the round done sees the
       buffer on the list. */
    OAK_ATOMIC_STORE_REF(&gc_hs_done[idx], round);
    if (self)
	oak_cond_broadcast(&gc_hs_cv);
}

/* A mutator at a safepoint, its stacks synchronized (wait_for_gc). */
void
ms_handshake_poll(int idx)
{
    size_t round = OAK_ATOMIC_LOAD_REF(&gc_hs_request);

    if (SHARED_GET(gc_hs_done[idx]) != round)
	ms_handshake(idx, round, true);
}

/* A round: every live thread's handshake, by itself or by this
   thread for the parked ones.  A thread created meanwhile joins the
   round (its slot was reset when it was handed out); one that exits
   leaves it.  Returns once all are in. */
static void
ms_handshake_round(const char *what, bool scan)
{
    size_t round = SHARED_GET(gc_hs_request) + 1;
    gc_timer_t timer;

    gc_stats_begin(&timer, GC_EV_ROUND);
    if (!scan)
	SHARED_SET(gc_hs_ack_round, round);
    OAK_ATOMIC_STORE_REF(&gc_hs_request, round);
    OAK_STORE_RELEASE(&gc_pending, true);
    for (;;) {
	bool all = true;
	int n = OAK_LOAD_RELAXED(&next_index);

	for (int i = 0; i < n; i++) {
	    if (GC_THREAD_DEAD(i)
		|| OAK_ATOMIC_LOAD_REF(&gc_hs_done[i]) == round)
		continue;
	    if (GC_READY(i)) {
		oak_mutex_lock(&gc_lock);
		if (GC_READY(i) && !GC_THREAD_DEAD(i)
		    && SHARED_GET(gc_hs_done[i]) != round)
		    ms_handshake(i, round, false);
		oak_mutex_unlock(&gc_lock);
		if (OAK_ATOMIC_LOAD_REF(&gc_hs_done[i]) == round)
		    continue;
	    }
	    all = false;
	}
	if (all)
	    break;
	oak_mutex_lock(&gc_hs_lock);
	oak_cond_timedwait_ms(&gc_hs_cv, &gc_hs_lock, 1);
	oak_mutex_unlock(&gc_hs_lock);
    }
    SHARED_SET(gc_pending, false);
    gc_stats_end(&timer, GC_EV_ROUND, what);
}

#ifdef THREADS
/* A thread about to exit: its TLAB, retired by the thread itself while
   it still counts as live, before it is marked dead (GC-5).  Marked
   dead first, the TLAB was nobody's: the rounds skip a dead thread, so
   no handshake retired it, and its unused tail, below sweep_top with no
   object start, was swept free and handed out again; the retire that
   came later zeroed live words and set an object start inside a live
   object.  As at the thread's own first handshake (ms_scan_self): no
   lock, and not parked -- a cycle cannot get past a live thread that
   has not done its part, and what another thread sweeps meanwhile is
   no TLAB of ours.  Parked, it let the GC thread make a handshake for
   it, handing the barrier buffer over while ms_thread_exiting did too:
   the buffer went to the marker twice and was freed twice. */
void
ms_thread_retire_tlab(int idx)
{
    ms_tlab_retire(tlab_cursor_array[idx], tlab_end_array[idx]);
    tlab_cursor_array[idx] = NULL;
    tlab_end_array[idx] = NULL;
    tlab_base_array[idx] = NULL;
    tlab_bm_array[idx] = NULL;
}
#endif

/* A thread about to exit: its buffer goes to the marker (its stacks
   go away, so nothing else of it is a root).  From the thread, before
   it is marked dead; and again from its slot's destructor. */
void
ms_thread_exiting(int idx)
{
    satb_handoff(idx);
}

/* A slot handed back for reuse: its next occupant has no part in the
   current round done, and no stacks scanned. */
void
ms_thread_slot_reset(int idx)
{
    SHARED_SET(gc_scan_epoch[idx], 0);
    OAK_ATOMIC_STORE_REF(&gc_hs_done[idx], 0);
}

#ifdef OAK_GC_VERIFY
/* Request all mutator threads to stop (STW pause): verify mode's,
   for its check at the end of a mark.  Sets gc_pending and waits for
   all gc_ready[] flags.  Returns the thread count snapshot. */
static int
stw_request_pause(int my_index_val)
{
    int gc_thread_count;
    gc_timer_t handshake;

    if (my_index_val >= 0)
	GC_READY_SET(my_index_val);
    set_gc_flag(true);   /* locks gc_lock, sets gc_pending */
    gc_stats_begin(&handshake, GC_EV_HANDSHAKE);
    gc_thread_count = oak_threads_await_ready();
    gc_stats_end(&handshake, GC_EV_HANDSHAKE, NULL);

    return gc_thread_count;
}

/* Release all mutator threads from a STW pause. */
static void
stw_release(int my_index_val)
{
    if (my_index_val >= 0)
	GC_READY_CLEAR(my_index_val);
    set_gc_flag(false);   /* gc_pending=false, unlocks gc_lock */
}
#endif /* OAK_GC_VERIFY */

#endif /* THREADS */


/* Set mark bit for born-black allocation during concurrent mark. */
void
ms_mark_alloc(ref_t *p)
{
    ms_region_t *r = ms_region_of(p);
    size_t idx;

    if (r == NULL)
	return;
    idx = BM_IDX(r, p);
#if defined(THREADS) && defined(OAK_GC_VERIFY)
    if (r->verify_born == NULL) {
	r->verify_born = (uint64_t *)xmalloc(BM_WORDS(r) * sizeof(uint64_t));
	memset(r->verify_born, 0, BM_WORDS(r) * sizeof(uint64_t));
    }
    OAK_ATOMIC_FETCH_OR_U64(&r->verify_born[idx / 64], 1ULL << (idx % 64));
#endif
#ifdef THREADS
    OAK_ATOMIC_FETCH_OR_U64(&r->mark[idx / 64], 1ULL << (idx % 64));
#else
    BM_SET(r->mark, idx);
#endif
}

#ifdef THREADS
/* Born black, the whole of [START, END): a TLAB carved from a free
   run during the mark.  Whole bitmap words (TLAB_ALIGN), the TLAB's
   own, though the marker may set a bit in them meanwhile, so atomic. */
static void
ms_blacken(ms_region_t *r, ref_t *start, ref_t *end)
{
    size_t w0 = BM_IDX(r, start) / 64, w1 = BM_IDX(r, end) / 64, w;

#ifdef OAK_GC_VERIFY
    if (r->verify_born == NULL) {
	r->verify_born = (uint64_t *)xmalloc(BM_WORDS(r) * sizeof(uint64_t));
	memset(r->verify_born, 0, BM_WORDS(r) * sizeof(uint64_t));
    }
    for (w = w0; w < w1; w++)
	OAK_ATOMIC_FETCH_OR_U64(&r->verify_born[w], ~0ULL);
#endif
    for (w = w0; w < w1; w++)
	OAK_ATOMIC_FETCH_OR_U64(&r->mark[w], ~0ULL);
}
#endif


/* ------------------------------------------------------------------ */
/*  Deferred objstart recording for the dump compaction                */
/* ------------------------------------------------------------------ */

static ref_t **deferred_objstarts;
static size_t  deferred_count;
static size_t  deferred_cap;

void
ms_record_transport(ref_t *new_place)
{
    if (deferred_count >= deferred_cap) {
	deferred_cap = deferred_cap ? deferred_cap * 2 : 4096;
	deferred_objstarts = (ref_t **)realloc(
	    deferred_objstarts, deferred_cap * sizeof(ref_t *));
	if (!deferred_objstarts) {
	    fprintf(stderr, "gc-ms: deferred objstart realloc failed\n");
	    oak_exit(EXIT_FAILURE);
	}
    }
    deferred_objstarts[deferred_count++] = new_place;
}


/* ------------------------------------------------------------------ */
/*  Object extent (from the object-start bitmap)                       */
/* ------------------------------------------------------------------ */

/* Extent of the object starting at obj, taken from the object-start
   bitmap.  This is the authoritative record of allocation boundaries:
   a naked cell (from MAKE-CELL) holds an arbitrary value in word[0],
   which a type-directed length lookup would happily read as a type
   pointer and derive a length from the *next* object's memory.  The
   region's top bounds it: beyond lies the virgin tail. */
static size_t
ms_objstart_extent(ms_region_t *r, ref_t *obj)
{
    size_t limit, idx, next;

    if (r == NULL)		/* a corrupt mark stack */
	ms_fatal("an object to mark lies in no region", 0);
    limit = BM_IDX(r, SHARED_GET(r->top));
    idx = BM_IDX(r, obj);

    if (idx + 1 >= limit)
	return 1;
    next = idx + 1;
    while (next < limit && !BM_TEST(r->objstart, next))
	next++;
    return next - idx;
}


/* ------------------------------------------------------------------ */
/*  Find object start from an interior address (for locatives)         */
/* ------------------------------------------------------------------ */

static ref_t *
find_object_start(ms_region_t *r, ref_t *addr)
{
    size_t idx = BM_IDX(r, addr);
    size_t w = idx / 64;
    int bit = (int)(idx % 64);

    /* Mask: keep bits 0..bit (at or below the target). */
    uint64_t word = OAK_LOAD_RELAXED(&r->objstart[w]) & ((2ULL << bit) - 1);

    /* Scan backward through bitmap words. */
    while (word == 0) {
	if (w == 0) return NULL;
	w--;
	word = OAK_LOAD_RELAXED(&r->objstart[w]);
    }

    int highest = 63 - CLZ64(word);
    return r->start + w * 64 + highest;
}

#if defined(THREADS) && defined(OAK_GC_VERIFY)
/* Verify mode's own mark (ms_verify_marks) takes a locative that
   points exactly at an object's first word for no reference at all.
   That is what a method's bp is, and every context frame's saved bp,
   when the method's type has no instance variables of its own: such a
   type's place in the instance is at its end (kernel1-maketype.oak),
   so bp is one past the receiver, at the next object in memory.  The
   mutator makes it from the receiver, after its own scan as often as
   not, so the concurrent mark has no reason to keep that next object,
   and counting the locative would report a dead object as missed.  A
   locative made on purpose at an object's first word (%CRUNCH of a
   pointer) is the price: verify mode does not check what only such a
   locative holds. */
static bool ms_verify_marking;
#endif

/* The region and the object a reference lands in, or NULL: spatic
   (one block, rejected first: nearly every pointer in a world image
   is one), the stacks, C data and garbage give NULL.  A locative, or
   a pointer not on an object start, is taken to its containing
   object: MAKE-LAMBDA allocates the operation and its method as one
   object, and the method is referred to on its own (e_current_method,
   context frames), often after the operation has become garbage. */
static inline ms_region_t *
ms_mark_target(ref_t ref, ref_t **objp)
{
    ref_t *p = ANY_TO_PTR(ref);
    ms_region_t *r;

    if (SPATIC_PTR(p))
	return NULL;
    r = ms_region_of(p);
    if (r == NULL)
	return NULL;
#if defined(THREADS) && defined(OAK_GC_VERIFY)
    if (ms_verify_marking && TAG_IS(ref, LOC_TAG)
	&& BM_TEST(r->objstart, BM_IDX(r, p)))
	return NULL;
#endif
    if (TAG_IS(ref, LOC_TAG) || !BM_TEST(r->objstart, BM_IDX(r, p))) {
	p = find_object_start(r, p);
	if (p == NULL)
	    return NULL;
    }
    /* Into a free-list entry: garbage (ms_free_set). */
    if (BM_TEST(r->freebm, BM_IDX(r, p)))
	return NULL;
    *objp = p;
    return r;
}


/* ------------------------------------------------------------------ */
/*  Mark phase                                                         */
/* ------------------------------------------------------------------ */

/* Objects marked, in all: the termination test's measure (a round
   that marks nothing new ends the mark). */
static unsigned long mark_stack_pushes;

#define MARK_STACK_INITIAL 4096

/* The mark stack of the single-threaded cycle and of verify mode's
   check, with the world stopped; the concurrent mark's workers each
   have their own (ms_worker_t). */
#if !defined(THREADS) || defined(OAK_GC_VERIFY)
static ref_t **mark_stack;
static size_t mark_stack_size;
static size_t mark_stack_top;

static void
mark_stack_init(void)
{
    mark_stack_size = MARK_STACK_INITIAL;
    mark_stack_top = 0;
    mark_stack = (ref_t **)xmalloc(mark_stack_size * sizeof(ref_t *));
}

static void
mark_stack_push(ref_t *obj)
{
    if (mark_stack_top >= mark_stack_size) {
	mark_stack_size *= 2;
	mark_stack = (ref_t **)realloc(mark_stack,
				       mark_stack_size * sizeof(ref_t *));
	if (!mark_stack) {
	    fprintf(stderr, "gc-ms: mark stack realloc failed\n");
	    oak_exit(EXIT_FAILURE);
	}
    }
    mark_stack[mark_stack_top++] = obj;
    mark_stack_pushes++;
}

static ref_t *
mark_stack_pop(void)
{
    return mark_stack[--mark_stack_top];
}


/*
 * Mark an object in the heap and push it onto the mark stack
 * if not already marked.  For spatic objects, do nothing (they
 * are permanent and always considered live).  With the world
 * stopped: the single-threaded cycle's, and verify mode's.
 */
static void
ms_mark_ref(ref_t ref)
{
    ms_region_t *r;
    ref_t *p;
    size_t idx;

    if (!(ref & PTR_MASK))
	return;   /* fixnum or immediate — not a pointer */
    r = ms_mark_target(ref, &p);
    if (r == NULL)
	return;
    idx = BM_IDX(r, p);
    if (!BM_TEST(r->mark, idx)) {
	BM_SET(r->mark, idx);
	mark_stack_push(p);
    }
}
#endif


/*
 * Trace: pop objects from the mark stack, scan their fields,
 * mark any pointer-containing fields.  The single-threaded cycle's.
 */
#ifndef THREADS
static void
ms_trace(void)
{
    while (mark_stack_top > 0) {
	ref_t *obj = mark_stack_pop();
	size_t len = ms_objstart_extent(ms_region_of(obj), obj);

	marked_words += len;
	for (size_t i = 0; i < len; i++) {
	    ref_t val = obj[i];
	    if (val & PTR_MASK)
		ms_mark_ref(val);
	}
    }
}
#endif


#ifdef THREADS
/* ------------------------------------------------------------------ */
/*  Parallel marking                                                   */
/* ------------------------------------------------------------------ */

/*
 * The concurrent mark is traced by several threads at once: the GC
 * thread, the marker threads it starts (ms_markers in all, counting
 * itself: --gc-threads, by default one per CPU the process may run
 * on, at most MS_MAX_MARKERS), and any mutator parked for want of
 * memory while a trace runs, which helps instead of idling
 * (ms_help_mark, from ms_wait_cycle).
 *
 * Work is in packets on a shared list (ms_work_list, under
 * ms_work_lock): refs to mark -- a thread's barrier buffer, handed
 * over when full or at a handshake, its root scan among them
 * (satb_handoff) -- a range of spatic to scan for roots, or marked
 * objects to trace, which a worker exports from its own mark stack
 * when another worker is waiting for work and the list is empty.  A
 * worker traces from its own stack and takes a packet when that runs
 * dry; a run of the trace is over when the list is empty and every
 * worker is waiting: the last to go idle declares it done and wakes
 * the others.  A packet of refs logged in an earlier cycle (its
 * epoch) is dropped: its entries refer to objects marked then.
 *
 * Nothing a worker writes is read by another: the mark bits are set
 * atomically (the first to set one traces the object), and the
 * objstart and free bits, the regions' tops and the objects' fields
 * are read as the single marker read them, racing with the mutators
 * only, as before.  What each worker marks and traces is counted
 * per worker and summed as it leaves the run.
 */
#define MS_PACKET_SIZE 512		/* objects in a packet at most */
#define MS_EXPORT_MIN 8			/* a stack worth exporting half of */
#define MS_EXPORT_INTERVAL 256		/* marks between a worker's exports */
#define MS_SPIN_NS 20000		/* a worker spins this long before sleeping */
#define MS_SPATIC_CHUNK 16384		/* words of spatic per packet */
#define MS_MAX_MARKERS 8		/* the default's cap */

#define MS_WORK_OBJECTS 1		/* MS_WORK_REFS is 0 (above) */
#define MS_WORK_RANGE 2

struct ms_work {
    ref_t *buf;		/* refs or objects, malloc'd; a range: into spatic */
    size_t count;
    size_t epoch;	/* refs: the cycle they were logged in */
    int kind;
    struct ms_work *next;
};

/* A worker's state, written by it at every push: on cache lines of
   its own, or the workers slow each other down to a crawl. */
typedef struct OAK_CACHE_ALIGNED ms_worker {
    ref_t **stack;
    size_t size, top;
    unsigned long pushes;	/* objects it marked this run */
    unsigned long exported_at;	/* pushes at its last export */
    size_t words;		/* words it traced this run */
} ms_worker_t;

static int ms_markers;			/* the GC thread and its markers */
static bool ms_spin_ok;	/* this run: a CPU to spin on for each marker */
static ms_worker_t ms_pool_workers[MAX_THREAD_COUNT];	/* 0 the GC thread's */
static ms_worker_t ms_helper_workers[MAX_THREAD_COUNT];	/* a parked mutator's */

/* The list and the run, under ms_work_lock (defined with the GC
   thread's state, above, with the condition variables: ms_work_cv
   for the workers -- a packet, the run's end, a new run -- and
   ms_run_cv for the GC thread waiting for the workers to leave).
   The two every push reads are on a line the rest never dirties. */
static struct {
    struct ms_work *list;
    int idle;		/* workers spinning or asleep for want of work */
} OAK_CACHE_ALIGNED ms_work;
#define ms_work_list ms_work.list
#define ms_work_idle ms_work.idle
static OAK_CACHE_ALIGNED int ms_work_active;	/* workers not asleep for want of work */
static int ms_work_waiting;		/* of the idle, asleep */
static bool ms_work_done;		/* the run is over */
static size_t ms_run_number;		/* the marker threads wake for a new one */
static int ms_run_members, ms_run_left;	/* workers in the run, and out of it */
static unsigned long ms_run_pushes;	/* the run's sums */
static size_t ms_run_words;
/* Counts for --trace-gc 3, under the lock. */
static unsigned long ms_dbg_exports, ms_dbg_packets, ms_dbg_moved,
    ms_dbg_spins, ms_dbg_sleeps, ms_dbg_takes;

static struct ms_work *
ms_work_new(ref_t *buf, size_t count, size_t epoch, int kind)
{
    struct ms_work *w = (struct ms_work *)xmalloc(sizeof *w);

    w->buf = buf;
    w->count = count;
    w->epoch = epoch;
    w->kind = kind;
    return w;
}

/* A packet onto the list, a waiting worker woken.  From the mutators
   (a barrier buffer), the GC thread (a parked thread's buffer, under
   gc_lock; spatic) and the workers (an export). */
static void
ms_work_put(ref_t *buf, size_t count, size_t epoch, int kind)
{
    struct ms_work *w = ms_work_new(buf, count, epoch, kind);

    oak_mutex_lock(&ms_work_lock);
    w->next = SHARED_GET(ms_work_list);
    SHARED_SET(ms_work_list, w);
    if (ms_work_waiting > 0)
	oak_cond_signal(&ms_work_cv);
    oak_mutex_unlock(&ms_work_lock);
}

static inline void
ms_worker_push_raw(ms_worker_t *w, ref_t *obj)
{
    if (OAK_UNLIKELY(w->top >= w->size)) {
	w->size = w->size ? 2 * w->size : MARK_STACK_INITIAL;
	w->stack = (ref_t **)realloc(w->stack, w->size * sizeof(ref_t *));
	if (!w->stack) {
	    fprintf(stderr, "gc-ms: mark stack realloc failed\n");
	    oak_exit(EXIT_FAILURE);
	}
    }
    w->stack[w->top++] = obj;
}

/* The bottom half of the worker's stack to the list, in packets, the
   sleeping workers woken: a worker is idle and the list is empty
   (read without the lock: a stale reading costs a packet, or delays
   one by a push), and this worker has marked MS_EXPORT_INTERVAL
   objects since its last export -- so a worker filling its stack
   from a wide object (a big vector, a hash table's buckets) exports
   hundreds at a time, not a handful at every push.  The bottom of
   the stack holds the oldest entries, the biggest subtrees of a deep
   structure: a worker tracing a tree with a stack never deeper than
   the tree gives the bulk of it away. */
static void
ms_worker_export(ms_worker_t *w)
{
    size_t n = w->top / 2, from = 0;
    struct ms_work *head = NULL, *tail = NULL;
    int packets = 0;

    while (from < n) {
	size_t k = n - from;
	ref_t *buf;
	struct ms_work *pk;

	if (k > MS_PACKET_SIZE)
	    k = MS_PACKET_SIZE;
	buf = (ref_t *)xmalloc(k * sizeof(ref_t));
	for (size_t i = 0; i < k; i++)
	    buf[i] = (ref_t)(uintptr_t)w->stack[from + i];
	from += k;
	pk = ms_work_new(buf, k, 0, MS_WORK_OBJECTS);
	pk->next = head;
	head = pk;
	if (tail == NULL)
	    tail = pk;
	packets++;
    }
    memmove(w->stack, w->stack + n, (w->top - n) * sizeof(ref_t *));
    w->top -= n;
    w->exported_at = w->pushes;
    oak_mutex_lock(&ms_work_lock);
    ms_dbg_exports++;
    ms_dbg_packets += packets;
    ms_dbg_moved += w->top;
    tail->next = SHARED_GET(ms_work_list);
    SHARED_SET(ms_work_list, head);
    if (ms_work_waiting > 0) {
	if (packets > 1)
	    oak_cond_broadcast(&ms_work_cv);
	else
	    oak_cond_signal(&ms_work_cv);
    }
    oak_mutex_unlock(&ms_work_lock);
}

/*
 * Mark an object atomically and push it on the worker's stack if it
 * was unmarked.  A reference to an object allocated since the
 * snapshot (above its region's sweep_top) is ignored: implicitly
 * live, never swept, and holding only references the marker reaches
 * by other means (a scanned thread stores nothing else, an unscanned
 * one allocates nothing there).  Not marked and not traced -- a
 * mutator that keeps overwriting fields with fresh objects would
 * otherwise feed the termination rounds for as long as it allocates.
 */
static inline void
ms_mark_ref_concurrent(ms_worker_t *w, ref_t ref)
{
    ms_region_t *r;
    ref_t *p;
    size_t idx;
    uint64_t bit, old;

    if (!(ref & PTR_MASK))
	return;
    r = ms_mark_target(ref, &p);
    if (r == NULL)
	return;
    if (p >= r->sweep_top)
	return;
    idx = BM_IDX(r, p);
    bit = 1ULL << (idx % 64);
#ifdef MS_EXPERIMENT_PLAIN_MARK
    if (r->mark[idx / 64] & bit)
	return;
    r->mark[idx / 64] |= bit;
    old = 0;
#else
    old = OAK_ATOMIC_FETCH_OR_U64(&r->mark[idx / 64], bit);
#endif
    if (old & bit)
	return;
    ms_worker_push_raw(w, p);
    w->pushes++;
    if (w->top >= MS_EXPORT_MIN
	&& w->pushes - w->exported_at >= MS_EXPORT_INTERVAL
	&& SHARED_GET(ms_work_idle) > 0 && SHARED_GET(ms_work_list) == NULL)
	ms_worker_export(w);
}

static inline void
ms_worker_trace(ms_worker_t *w, ref_t *obj)
{
    size_t len = ms_objstart_extent(ms_region_of(obj), obj);

    w->words += len;
    for (size_t i = 0; i < len; i++) {
	ref_t val = OAK_LOAD_RELAXED(&obj[i]);	/* the mutators write it */
	if (val & PTR_MASK)
	    ms_mark_ref_concurrent(w, val);
    }
}

/* Without the lock: a packet, or the run's end, or the spin's time
   up, or nobody else active to make a packet. */
static void
ms_worker_spin(void)
{
    gc_ns_t t0 = gc_now();

    while (SHARED_GET(ms_work_list) == NULL && !SHARED_GET(ms_work_done)
	   && SHARED_GET(ms_work_active) > 1
	   && gc_now() - t0 < MS_SPIN_NS)
	OAK_CPU_RELAX();
}

/* A worker's run: its stack, then packets, until the run is done.  A
   worker out of work spins a while before it sleeps, the packets
   being small against the cost of a wake-up -- unless the markers
   and the mutators together outnumber the CPUs (ms_spin_ok, set for
   the run), when a spinning marker would take a CPU from a mutator
   or from a marker with work. */
static void
ms_worker_run(ms_worker_t *w)
{
    bool spun = !SHARED_GET(ms_spin_ok);

    for (;;) {
	struct ms_work *pk;

	while (w->top > 0)
	    ms_worker_trace(w, w->stack[--w->top]);

	oak_mutex_lock(&ms_work_lock);
	while ((pk = SHARED_GET(ms_work_list)) == NULL) {
	    if (!spun && SHARED_GET(ms_work_active) > 1) {
		ms_dbg_spins++;
		SHARED_ADD(ms_work_idle, 1);
		oak_mutex_unlock(&ms_work_lock);
		ms_worker_spin();
		oak_mutex_lock(&ms_work_lock);
		SHARED_ADD(ms_work_idle, -1);
		spun = true;
		continue;
	    }
	    SHARED_ADD(ms_work_active, -1);
	    if (SHARED_GET(ms_work_active) == 0) {
		/* The last one in: nothing to take, nobody to make more. */
		SHARED_SET(ms_work_done, true);
		oak_cond_broadcast(&ms_work_cv);
		oak_mutex_unlock(&ms_work_lock);
		return;
	    }
	    SHARED_ADD(ms_work_idle, 1);
	    ms_work_waiting++;
	    ms_dbg_sleeps++;
	    while (SHARED_GET(ms_work_list) == NULL && !SHARED_GET(ms_work_done))
		oak_cond_wait(&ms_work_cv, &ms_work_lock);
	    ms_work_waiting--;
	    SHARED_ADD(ms_work_idle, -1);
	    if (SHARED_GET(ms_work_done)) {
		oak_mutex_unlock(&ms_work_lock);
		return;
	    }
	    SHARED_ADD(ms_work_active, 1);
	}
	SHARED_SET(ms_work_list, pk->next);
	ms_dbg_takes++;
	oak_mutex_unlock(&ms_work_lock);
	spun = !SHARED_GET(ms_spin_ok);
	w->exported_at = w->pushes;

	switch (pk->kind) {
	case MS_WORK_REFS:
	    if (pk->epoch == SHARED_GET(gc_mark_epoch))
		for (size_t j = 0; j < pk->count; j++)
		    ms_mark_ref_concurrent(w, pk->buf[j]);
	    free(pk->buf);
	    break;
	case MS_WORK_OBJECTS:
	    for (size_t j = 0; j < pk->count; j++)
		ms_worker_push_raw(w, (ref_t *)(uintptr_t)pk->buf[j]);
	    free(pk->buf);
	    break;
	case MS_WORK_RANGE:
	    /* Spatic: any pointer from the world image into the heap
	       is a root.  The mutators write it meanwhile, under the
	       barrier: a word read old was there since the snapshot,
	       and one read new refers to what the snapshot's rules
	       mark anyway, while what was overwritten is in a barrier
	       buffer. */
	    for (size_t j = 0; j < pk->count; j++) {
		ref_t v = OAK_LOAD_RELAXED(&pk->buf[j]);
		if ((v & PTR_MASK) && !SPATIC_PTR(ANY_TO_PTR(v)))
		    ms_mark_ref_concurrent(w, v);
	    }
	    break;
	}
	free(pk);
    }
}

/* Out of the run: the worker's counts into the run's, the GC thread
   told. */
static void
ms_worker_leave(ms_worker_t *w)
{
    oak_mutex_lock(&ms_work_lock);
    ms_run_pushes += w->pushes;
    ms_run_words += w->words;
    w->pushes = 0;
    w->words = 0;
    ms_run_left++;
    oak_cond_broadcast(&ms_run_cv);
    oak_mutex_unlock(&ms_work_lock);
}

/* A marker thread: a worker for every run. */
static void *
ms_marker_thread_main(void *arg)
{
    ms_worker_t *w = (ms_worker_t *)arg;
    int *idx = (int *)xmalloc(sizeof(int));
    size_t seen = 0;

    *idx = MS_GC_THREAD_INDEX;
    oak_tls_set(index_key, idx);
    oak_thread_index_var = MS_GC_THREAD_INDEX;
    for (;;) {
	oak_mutex_lock(&ms_work_lock);
	while (ms_run_number == seen)
	    oak_cond_wait(&ms_work_cv, &ms_work_lock);
	seen = ms_run_number;
	oak_mutex_unlock(&ms_work_lock);
	ms_worker_run(w);
	ms_worker_leave(w);
    }
    return NULL;
}

/* The CPUs this process may run on. */
static int
ms_cpu_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO si;

    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
#else
    long n;
#ifdef CPU_COUNT
    cpu_set_t set;

    if (sched_getaffinity(0, sizeof set, &set) == 0)
	return CPU_COUNT(&set);
#endif
    n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}

/* The markers, started with the GC thread: ms_markers - 1 threads
   besides it. */
static void
ms_markers_start(void)
{
    int n = gc_threads_wanted;

    ms_cpus = ms_cpu_count();
    if (n <= 0) {
	n = ms_cpus;
	if (n > MS_MAX_MARKERS)
	    n = MS_MAX_MARKERS;
    }
    if (n > MAX_THREAD_COUNT)
	n = MAX_THREAD_COUNT;
    ms_markers = 1;
    for (int i = 1; i < n; i++) {
	oak_thread_t t;

	if (oak_thread_create(&t, ms_marker_thread_main,
			      &ms_pool_workers[i]) != 0) {
	    fprintf(stderr, "; MS-GC: cannot start marker thread %d of %d.\n",
		    i, n - 1);
	    break;
	}
	ms_markers++;
    }
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: %d thread%s mark%s.\n", ms_markers,
		ms_markers == 1 ? "" : "s", ms_markers == 1 ? "s" : "");
}

/* A run of the trace, by the GC thread: every marker, and whoever
   joins, until the list is empty and all are idle.  The roots the
   GC thread marked into its own stack and the packets on the list
   are the run's start. */
static void
ms_trace_parallel(void)
{
    gc_ns_t t0 = gc_now();

    SHARED_SET(ms_spin_ok, ms_markers + oak_live_thread_count() <= ms_cpus);
    oak_mutex_lock(&ms_work_lock);
    SHARED_SET(ms_work_done, false);
    SHARED_SET(ms_work_active, ms_markers);
    ms_run_members = ms_markers;
    ms_run_left = 0;
    ms_run_pushes = 0;
    ms_run_words = 0;
    ms_run_number++;
    SHARED_SET(ms_run_open, true);
    oak_cond_broadcast(&ms_work_cv);
    oak_mutex_unlock(&ms_work_lock);
    /* The mutators parked for want of memory: they help. */
    oak_mutex_lock(&gc_concurrent_lock);
    oak_cond_broadcast(&gc_concurrent_done_cv);
    oak_mutex_unlock(&gc_concurrent_lock);

    ms_worker_run(&ms_pool_workers[0]);
    ms_worker_leave(&ms_pool_workers[0]);

    oak_mutex_lock(&ms_work_lock);
    while (ms_run_left < ms_run_members)
	oak_cond_wait(&ms_run_cv, &ms_work_lock);
    SHARED_SET(ms_run_open, false);
    mark_stack_pushes += ms_run_pushes;
    SHARED_ADD(marked_words, ms_run_words);
    if (trace_gc > 2) {
	fprintf(stderr, "\n; run %zu: %d members, %lu marked, %zu words,"
		" %lu exports (%lu packets, %lu moved), %lu takes,"
		" %lu spins, %lu sleeps, %.2f ms\n",
		ms_run_number, ms_run_members, ms_run_pushes, ms_run_words,
		ms_dbg_exports, ms_dbg_packets, ms_dbg_moved, ms_dbg_takes,
		ms_dbg_spins, ms_dbg_sleeps, (double)(gc_now() - t0) / 1e6);
	ms_dbg_exports = ms_dbg_packets = ms_dbg_moved = ms_dbg_takes =
	    ms_dbg_spins = ms_dbg_sleeps = 0;
    }
    oak_mutex_unlock(&ms_work_lock);
}

/* A mutator parked for a cycle (ms_wait_cycle): a worker in the run,
   if one is open.  Returns whether it was. */
static bool
ms_help_mark(int idx)
{
    ms_worker_t *w = &ms_helper_workers[idx];
    int saved_crash_recovery;

    oak_mutex_lock(&ms_work_lock);
    if (!SHARED_GET(ms_run_open) || SHARED_GET(ms_work_done)) {
	oak_mutex_unlock(&ms_work_lock);
	return false;
    }
    ms_run_members++;
    SHARED_ADD(ms_work_active, 1);
    oak_mutex_unlock(&ms_work_lock);
    /* As on the GC thread: a bad pointer aborts rather than
       longjmping into the interpreter. */
    saved_crash_recovery = crash_recovery_installed;
    crash_recovery_installed = 0;
    ms_worker_run(w);
    crash_recovery_installed = saved_crash_recovery;
    ms_worker_leave(w);
    return true;
}

/* Spatic, in ranges, onto the list. */
static void
ms_work_put_spatic(void)
{
    for (ref_t *p = spatic.start; p < spatic.end; p += MS_SPATIC_CHUNK) {
	size_t n = (size_t)(spatic.end - p);

	if (n > MS_SPATIC_CHUNK)
	    n = MS_SPATIC_CHUNK;
	ms_work_put(p, n, 0, MS_WORK_RANGE);
    }
}

/* The GC thread's own sink, for the global roots. */
static void
ms_worker0_sink(int idx, ref_t r)
{
    (void)idx;
    ms_mark_ref_concurrent(&ms_pool_workers[0], r);
}

#endif /* THREADS */


#if defined(THREADS) && defined(OAK_GC_VERIFY)
/*
 * Verify mode (-DOAK_GC_VERIFY): at the end of the remark pause, with
 * the world still stopped, mark the heap again from scratch and
 * compare.  An object the fresh mark reaches below its region's
 * sweep_top that the concurrent mark missed would be swept while
 * live: a missing write barrier or born-black.  Each one is reported
 * with the object that refers to it, then kept, so the run can go on.
 */
static unsigned long ms_verify_cycles, ms_verify_missed_total;
static int ms_verify_from_marked;
volatile int ms_verify_stw_owner = MS_NO_STW_OWNER;

/* Verify mode: a ring of recent allocations, to say where a missed
   object came from.  Path 1 is the TLAB fast path, 2 the slow path;
   3 is a free-list allocation (logged too, inside the slow path). */
#define VLOG_SIZE (1 << 22)
static struct vlog { ref_t *p; size_t words; int thread, phase, path; unsigned long cycle; }
    *ms_vlog;
static volatile unsigned long ms_vlog_next;

void
ms_verify_log_alloc(ref_t *p, int path, size_t words)
{
    unsigned long i;
    static int enabled = -1;

    /* The log costs every allocation an atomic add, which shifts the
       timing; OAK_GC_VERIFY_LOG=0 turns it off. */
    if (enabled < 0) {
	const char *e = getenv("OAK_GC_VERIFY_LOG");
	enabled = !(e && *e == '0');
    }
    if (!enabled)
	return;
    if (!ms_vlog) {
	struct vlog *fresh = calloc(VLOG_SIZE, sizeof(*fresh)), *none = NULL;
	if (!__atomic_compare_exchange_n(&ms_vlog, &none, fresh, 0,
					 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	    free(fresh);
    }
    i = __atomic_fetch_add(&ms_vlog_next, 1, __ATOMIC_RELAXED) & (VLOG_SIZE - 1);
    ms_vlog[i].p = p;
    ms_vlog[i].words = words;
    ms_vlog[i].thread = *(int *)oak_tls_get(index_key);
    ms_vlog[i].phase = SHARED_GET(gc_phase);
    ms_vlog[i].path = path;
    ms_vlog[i].cycle = ms_verify_cycles;
}

static void
ms_verify_find_alloc(ref_t *p)
{
    unsigned long n = ms_vlog_next, i, k, found = 0;

    for (k = 0; k < VLOG_SIZE && k < n && found < 3; k++) {
	i = (n - 1 - k) & (VLOG_SIZE - 1);
	if (ms_vlog[i].p <= p && p < ms_vlog[i].p + ms_vlog[i].words) {
	    fprintf(stderr, ";   %p (+%ld) allocated %lu allocations ago (%zu words)"
		    " by thread %d, phase %d, path %d, in cycle %lu (now %lu)\n",
		    (void *)ms_vlog[i].p, (long)(p - ms_vlog[i].p), k,
		    ms_vlog[i].words, ms_vlog[i].thread, ms_vlog[i].phase,
		    ms_vlog[i].path, ms_vlog[i].cycle, ms_verify_cycles);
	    found++;
	}
    }
    if (!found)
	fprintf(stderr, ";   %p not among the last %lu allocations\n",
		(void *)p, n < VLOG_SIZE ? n : (unsigned long)VLOG_SIZE);
}

void
ms_verify_stw_alloc(int idx, const char *how)
{
    fprintf(stderr, "; GC VERIFY: thread %d allocating (%s) while thread %d"
	    " has the world stopped (phase %d)\n",
	    idx, how, ms_verify_stw_owner, SHARED_GET(gc_phase));
}
static void ms_mark_roots(void);

static const char *
ms_verify_type_name(ref_t type)
{
    if (type == e_cons_type) return "cons";
    if (type == e_env_type) return "env";
    if (type == e_segment_type) return "segment";
    if (type == e_method_type) return "method";
    if (type == e_operation_type) return "operation";
    if (type == e_fixnum_type) return "fixnum?";
    return "?";
}

static void
ms_verify_report(const char *what, ref_t *from, size_t field, ref_t *obj)
{
    ms_region_t *r = ms_region_of(obj);
    size_t len = ms_objstart_extent(r, obj);

    fprintf(stderr, "; GC VERIFY: missed %p %s (%zu words: %#lx %#lx %#lx)",
	    (void *)obj, ms_verify_type_name(obj[0]),
	    len, (unsigned long)obj[0],
	    (unsigned long)(len > 1 ? obj[1] : 0),
	    (unsigned long)(len > 2 ? obj[2] : 0));
    if (from) {
	ms_region_t *fr = ms_region_of(from);

	fprintf(stderr, " via field %zu of %p %s (%zu words, marked %d,"
		" above sweep_top %d)",
		field, (void *)from, ms_verify_type_name(from[0]),
		ms_objstart_extent(fr, from), ms_verify_from_marked,
		from >= fr->sweep_top);
	fprintf(stderr, " born-black %d",
		fr->verify_born
		? BM_TEST(fr->verify_born, BM_IDX(fr, from)) != 0 : 0);
    } else
	fprintf(stderr, " from %s", what);
    fprintf(stderr, "\n");
    ms_verify_find_alloc(obj);
    if (from)
	ms_verify_find_alloc(from);
}

/* Verify mode: the regions' verify bitmaps for this cycle. */
static void
ms_verify_cycle_begin(void)
{
    ms_region_t *r;

    if (!ms_vlog)
	ms_vlog = calloc(VLOG_SIZE, sizeof(*ms_vlog));
    for (r = ms_regions; r; r = r->next) {
	size_t bytes = BM_WORDS(r) * sizeof(uint64_t);

	free(r->verify_born);
	r->verify_born = (uint64_t *)xmalloc(bytes);
	memset(r->verify_born, 0, bytes);
    }
}

static void
ms_verify_marks(void)
{
    unsigned long missed = 0, reported = 0, via_field;
    ms_region_t *r;
    size_t nr = 0, k;
    uint64_t **done;

    /* Each region's concurrent result, then its marks cleared. */
    for (r = ms_regions; r; r = r->next)
	nr++;
    done = (uint64_t **)xmalloc((nr ? nr : 1) * sizeof(uint64_t *));
    for (r = ms_regions, k = 0; r; r = r->next, k++) {
	size_t bytes = BM_WORDS(r) * sizeof(uint64_t);

	done[k] = (uint64_t *)xmalloc(bytes);
	memcpy(done[k], r->mark, bytes);
	memset(r->mark, 0, bytes);
    }

    /* What must be marked: everything reachable from the roots now,
       the objects allocated during the mark included (which the
       concurrent mark never traced: the barriers stand in). */
    ms_verify_marking = true;
    ms_mark_roots();

    while (mark_stack_top > 0) {
	ref_t *obj = mark_stack_pop();
	ms_region_t *oreg = ms_region_of(obj);
	size_t len = ms_objstart_extent(oreg, obj);

	for (size_t i = 0; i < len; i++) {
	    ref_t val = obj[i];
	    ref_t *t;
	    ms_region_t *tr;
	    size_t idx, tk;

	    if (!(val & PTR_MASK) || !(tr = ms_mark_target(val, &t)))
		continue;
	    idx = BM_IDX(tr, t);
	    for (r = ms_regions, tk = 0; r != tr; r = r->next, tk++)
		;
	    if (idx < BM_IDX(tr, tr->sweep_top) && !BM_TEST(done[tk], idx)
		&& !BM_TEST(tr->mark, idx) && reported < 20) {
		size_t oi;

		for (r = ms_regions, oi = 0; r != oreg; r = r->next, oi++)
		    ;
		ms_verify_from_marked =
		    obj >= oreg->sweep_top
		    || BM_TEST(done[oi], BM_IDX(oreg, obj)) != 0;
		ms_verify_report(NULL, obj, i, t);
		reported++;
	    }
	    ms_mark_ref(val);
	}
    }

    ms_verify_marking = false;

    /* Report the rest only if none was reached through a field: those
       were reached straight from the roots. */
    via_field = reported;
    for (r = ms_regions, k = 0; r; r = r->next, k++) {
	size_t limit = BM_IDX(r, r->sweep_top);

	for (size_t w = 0; w < BM_WORDS(r); w++) {
	    uint64_t lost = r->mark[w] & ~done[k][w];
	    while (lost) {
		size_t idx = w * 64 + CTZ64(lost);
		lost &= lost - 1;
		if (idx >= limit)
		    break;
		if (!via_field && reported < 20) {
		    ms_verify_report("the roots", NULL, 0, r->start + idx);
		    reported++;
		}
		missed++;
	    }
	    r->mark[w] |= done[k][w];
	}
	free(done[k]);
    }
    free(done);

    ms_verify_cycles++;
    ms_verify_missed_total += missed;
    if (missed || trace_gc)
	fprintf(stderr, "; GC VERIFY cycle %lu: %lu live object%s missed"
		" (%lu in all)\n", ms_verify_cycles, missed,
		missed == 1 ? "" : "s", ms_verify_missed_total);
}
#endif

/* A root is worth a call only if it is a pointer not into spatic:
   nearly every word of spatic and of the stacks is a fixnum or points
   into spatic, and this is the collector's one pass over them. */
#define MS_ROOT(sink, idx, r)						\
    do { ref_t _r = (r);						\
	 if ((_r & PTR_MASK) && !SPATIC_PTR(ANY_TO_PTR(_r)))		\
	     (sink)((idx), _r); } while (0)

/* Spatic space, with the world stopped: any pointer from the world
   image into the heap is a root.  The single-threaded cycle's and
   verify mode's; with threads the scan is concurrent. */
#if !defined(THREADS) || defined(OAK_GC_VERIFY)
static void
ms_mark_spatic(void)
{
    ref_t *p;

    for (p = spatic.start; p < spatic.end; p++)
	if ((*p & PTR_MASK) && !SPATIC_PTR(ANY_TO_PTR(*p)))
	    ms_mark_ref(*p);
}
#endif

/* The global registers and tables: roots no thread owns.  To SINK:
   the mark stack, or with threads the GC thread's own worker, once
   every thread's stacks are in (they are set at boot and change
   rarely, and a value set after the snapshot came from a protected
   source). */
static void
ms_mark_global_roots(void (*sink)(int, ref_t))
{
#define MS_GLOBAL(r) (sink)(0, (r))
    MS_GLOBAL(e_nil);
    MS_GLOBAL(e_t);
    MS_GLOBAL(e_boot_code);
    MS_GLOBAL(e_fixnum_type);
    MS_GLOBAL(e_loc_type);
    MS_GLOBAL(e_cons_type);
    MS_GLOBAL(e_env_type);
    MS_GLOBAL(e_object_type);
    MS_GLOBAL(e_segment_type);
    MS_GLOBAL(e_uninitialized);
    MS_GLOBAL(e_method_type);
    MS_GLOBAL(e_operation_type);

    /* Tables stored as pointers with offset */
    if (e_subtype_table)
	MS_GLOBAL(PTR_TO_REF(e_subtype_table - 2));
    if (e_argless_tag_trap_table)
	MS_GLOBAL(PTR_TO_REF(e_argless_tag_trap_table - 2));
    if (e_arged_tag_trap_table)
	MS_GLOBAL(PTR_TO_REF(e_arged_tag_trap_table - 2));
#undef MS_GLOBAL
}

/* The roots one thread owns, which no barrier covers: its registers,
   its examine buffer, its value and context stacks and their
   segments.  Each goes to SINK: the mark stack (the single-threaded
   cycle, verify mode) or the thread's barrier buffer (a handshake).
   With threads the thread's stacks must be synchronized -- at a
   safepoint of its own, or parked -- and nobody else may be scanning
   them. */
static void
ms_scan_thread_roots(int idx, void (*sink)(int, ref_t))
{
    ref_t *p;
#ifdef THREADS
    int my_index = idx;
#else
    (void)idx;
#endif

    MS_ROOT(sink, idx, PTR_TO_REF(e_env));
    MS_ROOT(sink, idx, e_code_segment);
    MS_ROOT(sink, idx, e_current_method);
    MS_ROOT(sink, idx, e_process);
    MS_ROOT(sink, idx, PTR_TO_LOC(e_bp));

    /* GC examine buffer */
    for (p = gc_examine_buffer; p < gc_examine_ptr; p++)
	MS_ROOT(sink, idx, *p);

    /* Value stack */
    for (p = value_stack.bp; p <= value_stack.sp; p++)
	MS_ROOT(sink, idx, *p);

    /* Context stack */
    for (p = context_stack.bp; p <= context_stack.sp; p++)
	MS_ROOT(sink, idx, *p);

    /* Stack segments (linked lists in the heap) */
    MS_ROOT(sink, idx, value_stack.segment);
    MS_ROOT(sink, idx, context_stack.segment);
}

#if !defined(THREADS) || defined(OAK_GC_VERIFY)
/* The mark stack as a sink. */
static void
ms_mark_sink(int idx, ref_t r)
{
    (void)idx;
    ms_mark_ref(r);
}

/* Every root, with the world stopped: the global ones, every live
   thread's, and spatic.  The single-threaded cycle's, and verify
   mode's. */
static void
ms_mark_roots(void)
{
    ms_mark_global_roots(ms_mark_sink);
#ifdef THREADS
    for (int i = 0; i < OAK_LOAD_RELAXED(&next_index); i++)
	if (!GC_THREAD_DEAD(i))
	    ms_scan_thread_roots(i, ms_mark_sink);
#else
    ms_scan_thread_roots(0, ms_mark_sink);
#endif
    ms_mark_spatic();
}
#endif
#undef MS_ROOT

/* Before a cycle: every region's marks cleared.  Under alloc_lock,
   so the list is stable; a region mapped after this starts with none
   either. */
static void
ms_clear_marks(void)
{
    ms_region_t *r;

    for (r = ms_regions; r; r = r->next)
	memset(r->mark, 0, BM_WORDS(r) * sizeof(uint64_t));
}

/* The cycle's snapshot: every region's sweep_top is its top.  With
   the world stopped (or one thread). */
static void
ms_snapshot_tops(void)
{
    ms_region_t *r;

    for (r = ms_regions; r; r = r->next)
	r->sweep_top = r->top;
}


/* ------------------------------------------------------------------ */
/*  Sweep phase                                                        */
/* ------------------------------------------------------------------ */

/* A sweep puts each run of adjacent dead objects on a free list as
   one entry (rather than each object on its own): a heap of dead
   conses then yields blocks big enough to serve as TLABs, allocated
   from without the lock, instead of a lock per cons.  1-word entries
   go to class 0 (no room for a size field); all others store their
   size in word[1] so the allocator can check an entry is big enough.
   The entry keeps its first object's objstart bit, by which
   find_object_start still finds it; it is re-used if the entry is
   allocated, and stays set for the next sweep if not. */
static void
ms_sweep_run_end(ref_t **run_start, size_t *run_len)
{
    ref_t *p = *run_start;
    size_t len = *run_len;

    if (len == 0)
	return;
    {
	int sc = ms_size_class(len);

	p[0] = (ref_t)free_list_heads[sc];
	if (len >= 2)
	    p[1] = (ref_t)len;
	ms_free_set(ms_region_of(p), p);
	free_list_heads[sc] = p;
	free_list_total_words += len;
	if (len >= TLAB_MIN_FREE)
	    tlab_free_none = false;
    }
    *run_start = NULL;
    *run_len = 0;
}


/* ------------------------------------------------------------------ */
/*  Lazy sweep                                                         */
/* ------------------------------------------------------------------ */

/* The sweep goes region by region in SWEEP_BLOCK_SIZE-word blocks,
   each block one call under alloc_lock, between the regions' start
   and their sweep_top; what was allocated above sweep_top (during
   the mark, or since) carries no mark bit and must not be swept.  A
   run of dead objects open at a block's end carries over to the
   next block, so an entry never extends past the cursor and the
   allocator may use any entry on the lists.  A region found with
   nothing live and nothing allocated since the snapshot is reset to
   virgin in one step, with no entries, and a region empty for
   MS_EMPTY_CYCLES sweeps in a row is unmapped when the heap is over
   its budget. */
static ms_region_t *sweep_region;	/* being swept, or NULL */
static size_t sweep_cursor;		/* word index into it */
static ref_t *sweep_run;		/* the open run of dead objects */
static size_t sweep_dead;		/* dead words found in it so far */
static bool   lazy_sweep_active;	/* true when regions remain to sweep */

#define MS_EMPTY_CYCLES 2

void
ms_prepare_lazy_sweep(void)
{
#ifndef THREADS
    /* The sweep frees what the mark did not reach, and its memory is
       used again: the global method cache's raw refs go first, and so
       do the native call sites' (they are no roots either).  With
       threads they are flushed as the mark begins, and a hit during
       it logs the method (SATB_READ_RAW). */
    oak_gmc_flush();
    oak_native_flush_sites();
#endif

    /* Clear all free lists — they will be rebuilt incrementally
       as blocks are lazily swept -- and their entries' free bits. */
    for (int i = 0; i < NUM_SIZE_CLASSES; i++)
	free_list_heads[i] = NULL;
    free_list_total_words = 0;
    tlab_free_none = true;
    for (ms_region_t *r = ms_regions; r; r = r->next)
	memset(r->freebm, 0, BM_WORDS(r) * sizeof(uint64_t));
}

/* The sweep may begin.  Under alloc_lock, or with the world
   stopped. */
void
ms_start_lazy_sweep(void)
{
    sweep_region = ms_regions;
    sweep_cursor = 0;
    sweep_run = NULL;
    sweep_dead = 0;
    lazy_sweep_active = true;
}

/* Nothing marked below sweep_top, nothing allocated above it. */
static bool
ms_region_all_dead(ms_region_t *r)
{
    size_t n = BM_IDX(r, r->sweep_top), w = n / 64, i;

    if (r->top != r->sweep_top)
	return false;
    for (i = 0; i < w; i++)
	if (r->mark[i])
	    return false;
    if (n % 64 && (r->mark[w] & ((1ULL << (n % 64)) - 1)))
	return false;
    return true;
}

/* All dead: virgin again, in one step. */
static void
ms_region_reset(ms_region_t *r)
{
    size_t bytes = (BM_IDX(r, r->top) + 63) / 64 * sizeof(uint64_t);

    memset(r->objstart, 0, bytes);
    memset(r->mark, 0, bytes);
    memset(r->freebm, 0, bytes);
    r->sweep_top = r->start;
    SHARED_SET(r->top, r->start);
    r->live_words = 0;
    r->empty_cycles++;
    ms_virgin_grew();
}

/* Unmap empty regions beyond the budget (hysteresis: empty for
   MS_EMPTY_CYCLES sweeps), the biggest first.  No sweep in progress. */
static void
ms_unmap_surplus(void)
{
    while (ms_mapped > (size_t)e_next_newspace_size) {
	ms_region_t *r, *best = NULL;

	for (r = ms_regions; r; r = r->next)
	    if (r->top == r->start && r->empty_cycles >= MS_EMPTY_CYCLES
		&& (best == NULL || r->chunks > best->chunks))
		best = r;
	if (best == NULL)
	    break;
	ms_region_unmap(best);
    }
}

bool
ms_lazy_sweep_one(void)
{
    if (!lazy_sweep_active)
	return false;

    for (;;) {
	ms_region_t *r = sweep_region;
	size_t limit, start, end, start_w, end_w;

	if (r == NULL) {
	    lazy_sweep_active = false;
	    if (trace_gc > 1) {
		size_t live = 0, allocated = 0, empties = 0;

		for (r = ms_regions; r; r = r->next) {
		    live += r->live_words;
		    allocated += (size_t)(r->top - r->start);
		    if (r->top == r->start)
			empties++;
		}
		fprintf(stderr, "; MS-GC: sweep done: %zu live, %zu free on"
			" the lists, %zu allocated in %zu regions, %zu empty.\n",
			live, free_list_total_words, allocated, ms_nregions,
			empties);
	    }
	    ms_unmap_surplus();
	    return false;
	}
	limit = BM_IDX(r, r->sweep_top);
	if (sweep_cursor == 0) {
	    if (limit == 0) {
		/* Nothing from before the cycle: empty then, and still
		   if nothing has been allocated into it since. */
		if (r->top == r->start)
		    r->empty_cycles++;
		else
		    r->empty_cycles = 0;
		sweep_region = r->next;
		continue;
	    }
	    /* (The weak pointer table is cleared before the sweep
	       starts, so a reset, which moves sweep_top, cannot change
	       what the readers' liveness test, ms_weak_alive, says.) */
	    if (ms_region_all_dead(r)) {
		ms_region_reset(r);
		sweep_region = r->next;
		return true;
	    }
	    sweep_dead = 0;
	}

	/* One block of R: walk objstart bits in [start, end). */
	start = sweep_cursor;
	end = start + SWEEP_BLOCK_SIZE;
	if (end > limit)
	    end = limit;
	sweep_cursor = end;
	start_w = start / 64;
	end_w = (end + 63) / 64;

	for (size_t w = start_w; w < end_w; w++) {
	    uint64_t os_word = r->objstart[w];
	    if (os_word == 0) continue;

	    while (os_word != 0) {
		int bit = CTZ64(os_word);
		os_word &= os_word - 1;

		size_t idx = w * 64 + bit;
		if (idx < start || idx >= end) continue;

		ref_t *obj = r->start + idx;

		/* An object extends to the next objstart bit (not to
		   what its type says: a naked cell's word[0] can look
		   like a type).  So a run of dead objects extends from
		   its first to the next live one, and only that end is
		   looked for. */
		if (BM_TEST(r->mark, idx)) {
		    /* Live.  The mark bit stays: the next cycle clears
		       them all, and the weak pointer table's readers
		       test them while it is being cleared, which the
		       sweep overlaps. */
		    if (sweep_run) {
			size_t run_len = (size_t)(obj - sweep_run);
			sweep_dead += run_len;
			ms_sweep_run_end(&sweep_run, &run_len);
		    }
		} else if (sweep_run) {
		    BM_CLR(r->objstart, idx);	/* into the run */
		} else {
		    sweep_run = obj;
		}
	    }
	}
	if (end >= limit) {
	    /* The region's end: close the run at sweep_top. */
	    if (sweep_run) {
		size_t run_len = (size_t)(r->sweep_top - sweep_run);
		sweep_dead += run_len;
		ms_sweep_run_end(&sweep_run, &run_len);
	    }
	    r->live_words = limit - sweep_dead;
	    r->empty_cycles = 0;
	    sweep_region = r->next;
	    sweep_cursor = 0;
	}
	tlab_free_none = false;
	return true;
    }
}


void
ms_lazy_sweep_finish(void)
{
    while (ms_lazy_sweep_one())
	;
}


/* ------------------------------------------------------------------ */
/*  Weak pointer handling                                              */
/* ------------------------------------------------------------------ */

/* Whether a weakly held object survived the mark whose marks stand:
   outside the heap, allocated since the snapshot (above its region's
   sweep_top: born black or implicitly live, and not necessarily
   marked), or marked.  Read by the mutators too (ms_weak_read in
   data.h) while the table is being cleared after the remark. */
bool
ms_weak_alive(ref_t ref)
{
    ref_t *p = ANY_TO_PTR(ref);
    ms_region_t *r = ms_region_of(p);

    if (r == NULL)
	return true;
    if (p >= r->sweep_top)
	return true;
    /* A locative, or a pointer into an object, as ms_mark_target takes
       it: the method MAKE-LAMBDA allocates with its operation, marked
       as the operation is (GC-11). */
    if (TAG_IS(ref, LOC_TAG) || !BM_TEST(r->objstart, BM_IDX(r, p))) {
	p = find_object_start(r, p);
	if (p == NULL)
	    return false;
    }
    return BM_TEST(r->mark, BM_IDX(r, p)) != 0;
}

#ifdef THREADS
/* The weak-read window (gc-ms.h): from the first termination round of
   a mark to the end of the weak table's clearing, a read of a weak
   pointer comes here.  A value read through a weak pointer during the
   mark is logged in the reading thread's barrier buffer, and the
   termination rounds drain the buffers; but one read after the
   thread's flush in the last round, or after the barrier went off,
   was in no buffer anyone drained, so an object the snapshot held
   only weakly could be handed out, left unmarked and swept while the
   reader held it.  In the window the entry is read again here, under
   ms_weak_lock: until the mark is final, an object the mark has not
   reached goes on ms_weak_grey, which the termination marks and
   traces before it may end (ms_weak_take_grey decides that under the
   same lock); once final, the marks are complete, and such an object
   reads as nil -- its entry is about to be cleared.  ms_weak_final
   is reset as the next cycle begins, before its marks are cleared: a
   reader that saw the window open and gets here late finds the entry
   cleared or its object live, and puts a live object on the list at
   worst, marked by the next termination. */
static oak_mutex_t ms_weak_lock = OAK_MUTEX_INITIALIZER;
static bool ms_weak_final;		/* the mark is over; under the lock */
static ref_t *ms_weak_grey;		/* read, not yet marked; under the lock */
static size_t ms_weak_grey_count, ms_weak_grey_size;

void
ms_weak_init(void)
{
#ifdef OAK_NEEDS_DYNAMIC_MUTEX_INIT
    oak_mutex_init(&ms_weak_lock);
#endif
}

ref_t
ms_weak_read_window(size_t i)
{
    ref_t v;

    oak_mutex_lock(&ms_weak_lock);
    v = wp_table_get(i);
    if ((v & PTR_MASK) && !ms_weak_alive(v)) {
	if (ms_weak_final)
	    v = e_nil;
	else {
	    if (ms_weak_grey_count == ms_weak_grey_size) {
		size_t n = ms_weak_grey_size ? 2 * ms_weak_grey_size : 64;
		ref_t *g = (ref_t *)realloc(ms_weak_grey, n * sizeof(ref_t));

		if (g == NULL) {
		    fprintf(stderr, "Fatal error: out of memory for weak reads.\n");
		    oak_exit(EXIT_FAILURE);
		}
		ms_weak_grey = g;
		ms_weak_grey_size = n;
	    }
	    ms_weak_grey[ms_weak_grey_count++] = v;
	}
    }
    oak_mutex_unlock(&ms_weak_lock);
    return v;
}

/* At the end of a quiet termination round: mark what the readers put
   on the list and answer true (another round is due), or with the list
   empty declare the mark final and answer false. */
static bool
ms_weak_take_grey(void)
{
    ref_t *g;
    size_t n;

    oak_mutex_lock(&ms_weak_lock);
    n = ms_weak_grey_count;
    if (n == 0) {
	ms_weak_final = true;
	oak_mutex_unlock(&ms_weak_lock);
	return false;
    }
    g = ms_weak_grey;
    ms_weak_grey = NULL;
    ms_weak_grey_count = ms_weak_grey_size = 0;
    oak_mutex_unlock(&ms_weak_lock);
    for (size_t i = 0; i < n; i++)
	ms_worker0_sink(0, g[i]);
    free(g);
    return true;
}

/* A new cycle, before its marks are cleared. */
static void
ms_weak_new_cycle(void)
{
    oak_mutex_lock(&ms_weak_lock);
    ms_weak_final = false;
    oak_mutex_unlock(&ms_weak_lock);
}
#endif /* THREADS */

/* The weak pointer table after a mark: entries whose objects did not
   survive are cleared.  With threads this runs after the remark, the
   mutators going on (a read of an entry not yet cleared tests the
   mark bit itself, ms_weak_read_window) and new weak pointers being made
   under wp_lock, which is held throughout. */
static unsigned long
ms_post_gc_wp(void)
{
    unsigned long count = 0;
    long i;

    THREADY(oak_mutex_lock(&wp_lock));
    for (i = 0; i < wp_index; i++) {
	ref_t ref = wp_table[1 + i];

	if ((ref & PTR_MASK) && !ms_weak_alive(ref)) {
	    OAK_STORE_RELEASE(&wp_table[1 + i], e_nil);
	    count++;
	}
    }
    rebuild_wp_hashtable_locked();
    THREADY(oak_mutex_unlock(&wp_lock));
    return count;
}


/* ------------------------------------------------------------------ */
/*  Main collection entry point                                        */
/* ------------------------------------------------------------------ */

/* A cycle: the mark (stop-the-world in a single-threaded build; with
   threads concurrent, on the GC thread, its roots taken by
   handshakes), the weak pointers, the budget, and the start of the
   lazy sweep.  AMOUNT is what the request that asked for it needs;
   with threads the most any waiter needs is added to it.  Without
   threads there is no alloc_lock; with threads it is taken here as
   needed and not held on return. */
static void
ms_run_cycle(const char *reason, size_t amount)
{
    long old_used;
    gc_timer_t cycle;
#ifdef THREADS
    gc_ns_t t_mark;
    unsigned rounds = 0;

    gc_stats_begin(&cycle, GC_EV_CYCLE);
    /* Finish any lazy sweep remaining from the previous cycle, a block
       at a time so that the allocator gets in between, and end holding
       the lock.  This must happen before we clear the mark bitmaps. */
    for (;;) {
	oak_mutex_lock(&alloc_lock);
	if (!ms_lazy_sweep_one())
	    break;
	oak_mutex_unlock(&alloc_lock);
    }
#else
    gc_stats_begin(&cycle, GC_EV_MARK_SWEEP);
    ms_lazy_sweep_finish();
#endif

    old_used = (long)ms_allocated_words() - (long)free_list_total_words;

    if (trace_gc == 1)
	fprintf(stderr, "\n;MS-GC");
    if (trace_gc > 1)
	fprintf(stderr, "\n; Mark-sweep GC due to %s.\n", reason);

    /* The cycle's snapshot: every region's sweep_top is its top, and
       its marks are cleared.  Objects allocated above sweep_top during
       the mark are implicitly live and will not be swept.

       Without threads the one TLAB is retired first.  With threads
       each thread retires its own at its first handshake: the TLAB
       fast path in ALLOCATE_PROT takes no lock, so nobody else may
       touch it while the thread runs, and what the thread allocates
       from it between the snapshot and its handshake (below
       sweep_top, unmarked) is covered by that handshake's scan of its
       stacks and by the barrier's logging of what an unscanned thread
       stores. */
#ifndef THREADS
    ms_tlab_retire_all();
    ms_snapshot_tops();
#endif

    /* --- Mark phase --- */
    if (trace_gc > 1) {
	fprintf(stderr, "; Marking... [heap=%zu words in %zu regions,"
		" used=%ld, free_list=%zu]",
		ms_mapped, ms_nregions, old_used + (long)free_list_total_words,
		free_list_total_words);
	fflush(stderr);
    }

#ifdef THREADS
    ms_weak_new_cycle();
#endif
    ms_clear_marks();
#if !defined(THREADS) || defined(OAK_GC_VERIFY)
    mark_stack_init();
#endif
    SHARED_SET(marked_words, 0);
#if defined(THREADS) && defined(OAK_GC_VERIFY)
    ms_verify_cycle_begin();
#endif

    /* Disable crash recovery during GC so that any SIGSEGV from bad
       pointers results in an immediate abort rather than longjmping
       back to the interpreter loop (which would re-trigger GC).
       crash_recovery_installed is thread-local, so this only covers
       the collecting thread. */
    int saved_crash_recovery = crash_recovery_installed;
    crash_recovery_installed = 0;

#ifdef THREADS
    /* === The barrier: the epoch (every thread unscanned, every buffer
       stale), then the flag; and a round that has every thread past a
       safepoint since (GC-4, Handshakes above), before the snapshot:
       a thread that scanned itself before the last of them was in, as
       it must before it allocates anything black, could load after its
       scan what another overwrites unlogged (GC-12). === */
    SHARED_ADD(gc_mark_epoch, 1);
    OAK_ATOMIC_FENCE_RELEASE();	/* the epoch, then the flag */
    SHARED_SET(gc_satb_active, 1);
    oak_mutex_unlock(&alloc_lock);

    /* The caches of raw refs, no roots: emptied now, and a hit during
       the mark logs the method it yields (SATB_READ_RAW), so what the
       sweep frees is in none of them. */
    oak_gmc_flush();
    oak_native_flush_sites();

    ms_handshake_round("barrier", false);
    rounds++;

    /* === The snapshot, under alloc_lock: born black for what is
       allocated from free entries from now on, and the regions'
       sweep_tops.  A TLAB carved after this is above its region's
       sweep_top or blackened. === */
    oak_mutex_lock(&alloc_lock);
    SHARED_SET(gc_phase, GC_PHASE_CONCURRENT_MARK);
    ms_snapshot_tops();

    /* The allocation rate, for the pacing: what was handed out since
       the last snapshot, over the time since; smoothed, half this
       measure and half the last. */
    {
	gc_ns_t now = gc_now();
	double ms = ms_snapshot_ns ? (double)(now - ms_snapshot_ns) / 1e6 : 0;
	double rate = ms > 0.01 ? (double)ms_since_snapshot / ms : 0;

	if (rate > 0)
	    ms_alloc_rate = ms_alloc_rate > 0 ? (ms_alloc_rate + rate) / 2 : rate;
	if (trace_gc > 1)
	    fprintf(stderr, "\n; %zu words allocated in the %.1f ms since the"
		    " last snapshot (%.0f/ms; smoothed %.0f/ms).",
		    ms_since_snapshot, ms, rate, ms_alloc_rate);
	SHARED_SET(ms_since_snapshot, 0);
	ms_snapshot_ns = now;
	t_mark = now;
    }
    oak_mutex_unlock(&alloc_lock);

    /* === The roots: each thread's at its own handshake, into its
       barrier buffer; the global ones and spatic by this thread once
       every stack is in (tracing earlier could read a TLAB tail not
       yet retired as the object before it). === */
    ms_handshake_round("roots", true);
    rounds++;
    if (trace_gc > 1) { fprintf(stderr, " roots"); fflush(stderr); }

    ms_mark_global_roots(ms_worker0_sink);
    if (trace_gc > 1) {
	fprintf(stderr, "\n; Concurrent tracing, %d thread%s...", ms_markers,
		ms_markers == 1 ? "" : "s");
	fflush(stderr);
    }
    ms_work_put_spatic();
    ms_trace_parallel();

    /* === Termination: rounds of flushes until one marks nothing and
       no weak read is waiting to be marked (the weak-read window opens
       first: from here on a read of a weak pointer goes through
       ms_weak_read_window, and the window stays open until the weak
       table is cleared). === */
    SHARED_SET(gc_weak_window, 1);
    for (;;) {
	unsigned long before = mark_stack_pushes;

	ms_handshake_round("flush", true);
	rounds++;
	ms_trace_parallel();
	if (mark_stack_pushes != before)
	    continue;
	if (!ms_weak_take_grey())
	    break;
	ms_trace_parallel();
    }
    if (trace_gc > 1) {
	fprintf(stderr, " done in %u rounds.", rounds);
	fflush(stderr);
    }

#ifdef OAK_GC_VERIFY
    /* With the world stopped (the mode's one pause): a fresh mark from
       the roots as they are now, against the concurrent one. */
    {
	gc_timer_t pause;

	gc_stats_begin(&pause, GC_EV_VERIFY);
	(void)stw_request_pause(MS_GC_THREAD_INDEX);
	ms_verify_stw_owner = MS_GC_THREAD_INDEX;
	ms_tlab_retire_all();
	ms_verify_marks();
	ms_verify_stw_owner = MS_NO_STW_OWNER;
	gc_stats_end(&pause, GC_EV_VERIFY, reason);
	stw_release(MS_GC_THREAD_INDEX);
    }
#endif

    /* The barrier goes off.  Entries logged from here to the next
       cycle's first handshake are of this epoch and are dropped then
       (satb_fresh); they refer to marked objects anyway. */
    SHARED_SET(gc_satb_active, 0);

    /* What the mutators allocated meanwhile, for the pacing: what
       the allocator handed out since the snapshot.  Smoothed: half
       this cycle's, half what it was. */
    {
	size_t during = SHARED_GET(ms_since_snapshot);

	ms_alloc_during_mark = ms_alloc_during_mark
	    ? (ms_alloc_during_mark + during) / 2 : during;
	if (trace_gc > 1)
	    fprintf(stderr, "\n; %zu words allocated in the mark's %.2f ms"
		    " (smoothed %zu).", during,
		    (double)(gc_now() - t_mark) / 1e6, ms_alloc_during_mark);
    }
#else
    /* Single-threaded: STW mark. */
    ms_mark_roots();
    if (trace_gc > 1) { fprintf(stderr, " roots"); fflush(stderr); }
    ms_trace();
#endif

    crash_recovery_installed = saved_crash_recovery;

    if (trace_gc > 1)
	fprintf(stderr, "\n; Mark complete.\n");

#ifndef THREADS
    /* --- Weak pointers (with threads: after the sweep starts, below) --- */
    if (trace_gc > 1)
	fprintf(stderr, "; Scanning weak pointer table...");
    {
	unsigned long wp_count = ms_post_gc_wp();
	if (trace_gc > 1)
	    fprintf(stderr, " %lu entr%s discarded.\n",
		    wp_count, wp_count != 1 ? "ies" : "y");
    }
#endif

    /* --- Sweep phase --- */
#ifndef THREADS
    SHARED_SET(gc_phase, GC_PHASE_SWEEP);
#endif

#if !defined(THREADS) || defined(OAK_GC_VERIFY)
    /* Free the mark stack before sweeping — it's no longer needed. */
    free(mark_stack);
    mark_stack = NULL;
    mark_stack_size = 0;
#endif

#ifdef THREADS
    /* The waiters' needs, and the eager sweep for them below. */
    oak_mutex_lock(&gc_concurrent_lock);
    if (gc_request_amount > amount)
	amount = gc_request_amount;
    gc_request_amount = 0;
    oak_mutex_unlock(&gc_concurrent_lock);

    /* The allocator's structures, under its lock: the budget, the
       free lists and free bits cleared.  Then the weak pointers are
       cleared, and only then does the sweep start: until it does, no
       memory of an object the mark did not reach is used again, so
       its mark bit still says it is dead.  (Cleared while the sweep
       ran, an entry whose dead object's words had just been handed
       out again, as a new object or a TLAB, both born black, was
       judged by the new marks and kept, pointing into another
       object.)  The mutators go on meanwhile, from the regions'
       virgin tails or by waiting for this cycle's end; a read of a
       weak pointer tests the mark bit (ms_weak_read_window), and
       born black stays on, the phase being still the mark's. */
    oak_mutex_lock(&alloc_lock);
#endif
    /* The budget for the next cycle, from what the mark found. */
    ms_set_budget(amount);

    /* Prepare the lazy sweep: clear the free lists and their free
       bits.  Blocks will be swept on demand by allocating threads
       (ms_lazy_sweep_one) once it is started, below. */
    ms_prepare_lazy_sweep();

    if (trace_gc > 1)
	fprintf(stderr, "; Lazy sweep prepared (%zu regions).\n", ms_nregions);

#ifdef THREADS
    oak_mutex_unlock(&alloc_lock);

    /* --- Weak pointers, concurrently, before the sweep (the
       weak-read window still open, the mark final) --- */
    if (trace_gc > 1)
	fprintf(stderr, "; Scanning weak pointer table...");
    {
	unsigned long wp_count = ms_post_gc_wp();
	if (trace_gc > 1)
	    fprintf(stderr, " %lu entr%s discarded.\n",
		    wp_count, wp_count != 1 ? "ies" : "y");
    }
    SHARED_SET(gc_weak_window, 0);

    oak_mutex_lock(&alloc_lock);
    ms_start_lazy_sweep();
    SHARED_SET(gc_phase, GC_PHASE_IDLE);
    oak_mutex_unlock(&alloc_lock);
#else
    SHARED_SET(gc_phase, GC_PHASE_IDLE);
#endif

    /* Sweep enough blocks now to satisfy the requested amount, so that
       the retry of whoever asked finds room (or the budget's).  With
       threads the lock is taken a block at a time: a big request
       could have the whole heap swept here. */
    {
#ifdef THREADS
	oak_mutex_lock(&alloc_lock);
	while (!ms_space_for(amount) && ms_lazy_sweep_one()) {
	    oak_mutex_unlock(&alloc_lock);
	    oak_mutex_lock(&alloc_lock);
	}
	oak_mutex_unlock(&alloc_lock);
#else
	ms_start_lazy_sweep();
	while (!ms_space_for(amount) && ms_lazy_sweep_one()) {
	    /* keep sweeping */
	}
#endif
	if (trace_gc > 1 && free_list_total_words > 0)
	    fprintf(stderr, "; Eagerly swept %zu words.\n",
		    free_list_total_words);
    }

    if (trace_gc == 1)
	fprintf(stderr, ":%ld%%",
		old_used > 0
		? (100 * (long)free_list_total_words) / old_used : 0);
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC complete.  %zu free on the lists,"
		" %zu words mapped in %zu regions, budget %zu,"
		" headroom %zu.\n",
		free_list_total_words, ms_mapped, ms_nregions,
		(size_t)e_next_newspace_size, ms_headroom);
    if (trace_gc == 1)
	fprintf(stderr, "\n");

#ifdef THREADS
    gc_stats_end(&cycle, GC_EV_CYCLE, reason);
#else
    {
	double ms = gc_stats_end(&cycle, GC_EV_MARK_SWEEP, reason);
	if (trace_gc > 1)
	    fprintf(stderr, "; MS-GC pause %.3f ms.\n", ms);
    }
#endif
}


#ifdef THREADS
/* The GC thread: a cycle for every request, when none is held off. */
static void *
ms_gc_thread_main(void *arg)
{
    int *idx = (int *)xmalloc(sizeof(int));

    (void)arg;
    *idx = MS_GC_THREAD_INDEX;
    oak_tls_set(index_key, idx);
    oak_thread_index_var = MS_GC_THREAD_INDEX;
    ms_markers_start();
    oak_mutex_lock(&gc_concurrent_lock);
    for (;;) {
	const char *reason;

	while (!SHARED_GET(gc_requested) || gc_hold)
	    oak_cond_wait(&gc_request_cv, &gc_concurrent_lock);
	SHARED_SET(gc_requested, 0);
	reason = gc_request_reason;
	SHARED_SET(gc_concurrent_in_progress, 1);
	oak_mutex_unlock(&gc_concurrent_lock);

	ms_run_cycle(reason, 0);

	oak_mutex_lock(&gc_concurrent_lock);
	SHARED_SET(gc_concurrent_in_progress, 0);
	gc_cycles_done++;
	oak_cond_broadcast(&gc_concurrent_done_cv);

	/* The rest of the sweep, in the background (a dump or a world
	   load waits for this to stop too). */
	SHARED_SET(gc_sweeping, 1);
	oak_mutex_unlock(&gc_concurrent_lock);
	ms_background_sweep();
	oak_mutex_lock(&gc_concurrent_lock);
	SHARED_SET(gc_sweeping, 0);
	oak_cond_broadcast(&gc_concurrent_done_cv);
    }
    return NULL;
}

/* The background sweep: after a cycle, the GC thread sweeps what is
   left of the lazy sweep a block at a time, taking alloc_lock for
   each, so that the allocating threads find free runs ready and
   the next cycle has no sweep to finish -- until the sweep is done,
   or a cycle is asked for (its start finishes the sweep, as before),
   or a dump or a world load holds the collector off.  With more
   threads than CPUs it yields between blocks: a mutator on the
   sweeper's CPU would otherwise find the lock taken whenever it
   ran. */
static void
ms_background_sweep(void)
{
    bool yields = oak_live_thread_count() + 1 > ms_cpus;
    gc_timer_t timer;
    unsigned long blocks = 0;

    gc_stats_begin(&timer, GC_EV_SWEEP);
    for (;;) {
	bool stop, more;

	oak_mutex_lock(&gc_concurrent_lock);
	stop = SHARED_GET(gc_requested) || gc_hold;
	oak_mutex_unlock(&gc_concurrent_lock);
	if (stop)
	    break;
	oak_mutex_lock(&alloc_lock);
	more = ms_lazy_sweep_one();
	oak_mutex_unlock(&alloc_lock);
	if (!more)
	    break;
	blocks++;
	if (yields)
	    oak_thread_yield();
    }
    gc_stats_end(&timer, GC_EV_SWEEP, NULL);
    if (trace_gc > 2)
	fprintf(stderr, "; MS-GC: background sweep: %lu block%s.\n",
		blocks, blocks == 1 ? "" : "s");
}
#endif


/* A collection for a request of AMOUNT words: with threads, wait for
   the GC thread's next cycle to end (asking for one if none runs);
   without, run one here.  The caller holds alloc_lock where there is
   one, and has synchronized its state. */
void
ms_collect(bool pre_dump, char *reason, size_t amount)
{
    /* For world dumps, use the copying GC which produces a contiguous
       heap suitable for serialization; it runs its own stop-the-world
       handshake. */
    if (pre_dump) {
	gc(pre_dump, true, reason, amount);
	return;
    }
#ifdef THREADS
    ms_wait_cycle(reason, amount, true);
#else
    ms_run_cycle(reason, amount);
#endif
}


/* The GC and FULL-GC instructions: a collection asked for by the
   program: a cycle run here, or with threads one of the GC thread's,
   waited for; the copying collector is not used (in a threads build it
   would run under the marker, and in both it would copy the heap). */
void
ms_collect_explicit(const char *reason)
{
#ifdef THREADS
    while (oak_mutex_trylock(&alloc_lock) != 0) {
	if (OAK_LOAD_RELAXED(&gc_pending))
	    wait_for_gc();
	else
	    oak_thread_yield();
    }
    ms_wait_cycle(reason, 0, false);
    oak_mutex_unlock(&alloc_lock);
#else
    ms_run_cycle(reason, 0);
#endif
}


/* ------------------------------------------------------------------ */
/*  Initialization, and the dump compaction's hooks                    */
/* ------------------------------------------------------------------ */

/* Everything that referred into the regions: the TLABs, the free
   lists, the sweep, the born list. */
static void
ms_forget_heap(void)
{
    for (int i = 0; i < MS_TLAB_COUNT; i++) {
	tlab_cursor_array[i] = NULL;
	tlab_end_array[i] = NULL;
	tlab_base_array[i] = NULL;
	tlab_bm_array[i] = NULL;
    }
    for (int i = 0; i < NUM_SIZE_CLASSES; i++)
	free_list_heads[i] = NULL;
    free_list_total_words = 0;
    tlab_free_none = true;
    lazy_sweep_active = false;
    sweep_region = NULL;
    sweep_cursor = 0;
    sweep_run = NULL;
    alloc_region = NULL;
}

static void
ms_unmap_all(void)
{
    while (ms_regions)
	ms_region_unmap(ms_regions);
    ms_forget_heap();
}

/* LOAD-WORLD: the heap goes, with the GC thread held off until
   ms_init makes the new one. */
void
ms_destroy(void)
{
#ifdef THREADS
    ms_gc_hold();
#endif
    ms_unmap_all();
}

void
ms_init(void)
{
    ms_unmap_all();
    e_next_newspace_size = original_newspace_size;
    ms_alloc_during_mark = 0;
    ms_set_pacing();
#ifdef THREADS
    ms_gc_release();
#endif
}

void
ms_evacuate_begin(bool full)
{
    size_t need = ms_mapped + (full ? spatic.size : 0), chunks;
    void *mem;

    if (need == 0)
	need = 1;
    chunks = (need + MS_REGION_WORDS - 1) / MS_REGION_WORDS;
    /* The world is stopped: the TLABs' tails are zeroed, and the
       copying collector reads objects by their types.  It can be led
       to the word after an object too, by a method's bp (GC-9), so
       that has to be a ref wherever an object can end: another
       object's first word, a free run's (a pointer to the next, which
       passes for a fixnum), a TLAB's tail, or the first word of a
       region's virgin tail, which an emptied region's old contents
       are in. */
    ms_tlab_retire_all();
    for (ms_region_t *r = ms_regions; r; r = r->next)
	if (r->top < r->end)
	    *r->top = INT_TO_REF(0);
    mem = ms_map_aligned(chunks * MS_REGION_BYTES);
    if (mem == NULL)
	ms_fatal("cannot map the dump compaction's destination",
		 chunks * MS_REGION_WORDS);
#if MS_ADDR_BITS < OAK_WORD_SIZE
    if ((uintptr_t)mem >> MS_ADDR_BITS)
	ms_fatal("a region was mapped beyond the address range the"
		 " lookup table covers", chunks * MS_REGION_WORDS);
#endif
    new_space.start = (ref_t *)mem;
    new_space.size = chunks * MS_REGION_WORDS;
    new_space.end = new_space.start + new_space.size;
    free_point = new_space.start;
    evac_chunks = chunks;
    deferred_count = 0;
}

void
ms_evacuate_end(void)
{
    ms_region_t *r;
    size_t want;

    /* The old regions go; the destination span is the heap, one
       region, with the objstart bits of what was transported into
       it. */
    ms_unmap_all();
    r = ms_region_new(new_space.start, evac_chunks);
    r->sweep_top = free_point;
    SHARED_SET(r->top, free_point);
    for (size_t i = 0; i < deferred_count; i++) {
	ref_t *p = deferred_objstarts[i];
	if (p >= r->start && p < r->top)
	    BM_SET(r->objstart, BM_IDX(r, p));
    }
    free(deferred_objstarts);
    deferred_objstarts = NULL;
    deferred_count = 0;
    deferred_cap = 0;
    alloc_region = r;

    /* The budget, from a perfect count of the live data. */
    want = MS_RECLAIM_FACTOR * (size_t)(r->top - r->start);
    if (want < original_newspace_size)
	want = original_newspace_size;
#ifdef MAX_NEW_SPACE_SIZE
    if (want > MAX_NEW_SPACE_SIZE)
	want = MAX_NEW_SPACE_SIZE;
#endif
    e_next_newspace_size = want;
    ms_set_pacing();
    if (trace_gc > 1)
	fprintf(stderr, "; MS-GC: the heap is the compacted span: %zu words"
		" live in %zu mapped, budget %zu.\n",
		(size_t)(r->top - r->start), ms_mapped, want);
}
