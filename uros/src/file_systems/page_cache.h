/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * page_cache.h — Generic block-level page cache for filesystem servers
 *
 * Provides an LRU cache of disk blocks keyed by physical block number.
 * Designed to be filesystem-independent: any server that reads blocks
 * via device_read() can use this cache to avoid repeated IPC round-trips.
 *
 * Usage:
 *   struct page_cache *pc = page_cache_create(256, my_writeback, dev);
 *   dev->cache = pc;
 *   // ... filesystem reads will check/populate the cache ...
 *   page_cache_destroy(pc);
 */

#ifndef _PAGE_CACHE_H_
#define _PAGE_CACHE_H_

#include <mach.h>
#include <mach/vm_types.h>
#include <pthread.h>
#include <stdint.h>

/*
 * Hash buckets.  Must scale with the entry count or lookups degrade into
 * long linear chain walks.  The DMA page cache holds up to 4096 entries
 * (#265); with the old 128 buckets that was a load factor of 32 and made
 * cached reads measurably slower.  4096 buckets keeps the load factor at
 * ~1 (array is 16 KB per cache — negligible).
 */
#define PAGE_CACHE_HASH_BUCKETS	4096

/*
 * #599: how many of the oldest entries eviction looks at for a clean one
 * before it writes a dirty one back; the self-test builds its case around it.
 */
#define PAGE_CACHE_VICTIM_SCAN	64

/* The most blocks that one page_cache_read_ahead() reads. */
#define PAGE_CACHE_AHEAD	32

/* A block on its way between the disk and its slot. */
struct page_cache_move {
	daddr_t		block;
	vm_offset_t	data;
	vm_size_t	size;
	int		rc;		/* what became of it: 0, or why not */
};

/*
 * Moves blocks, each whole, and says of each in its `rc' what became of it (#965): a
 * writeback writes them to the disk, a fill reads them from it.  They are given together
 * so that a disk with a queue has them all at once (#113, #115, #117); in what order they
 * go is the disk's to choose, and one that fails says nothing about the others.
 *
 * #599: it takes no lock, waits for nothing but its device, and never calls into a page
 * cache.  A fill is run with no lock of the cache's held.
 */
typedef void (*page_cache_move_fn)(void *ctx, struct page_cache_move *m,
				   unsigned int n);

/*
 * #599: an entry's state.  FREE: on the free list.  FILLING: keyed, being
 * read by whoever keyed it; not data yet -- nobody else may
 * see its bytes, and every lookup of its key waits.  VALID: a cached block.
 * ORPHAN: pinned when its block was discarded; no key, freed at the last put.
 *
 * 🔑 A CLEAN BLOCK IS WHAT THE DISK HAS.  A slot is keyed before its block is read, so
 * whoever writes that block to the disk by another way finds the key, waits for the read,
 * and puts its own bytes over it (page_cache_wrote(), page_cache_write()).
 */
#define PC_FREE		0
#define PC_FILLING	1
#define PC_VALID	2
#define PC_ORPHAN	3

struct page_cache_entry {
	daddr_t			pc_block;	/* disk block number (key) */
	vm_offset_t		pc_data;	/* cached block data */
	vm_size_t		pc_size;	/* size of cached data */
	int			pc_dirty;	/* block has been modified */
	int			pc_wfail;	/* #599: its writeback failed,
						   and it was said once */
	int			pc_state;	/* #599: PC_FREE .. PC_ORPHAN */
	/*
	 * #599: pins -- pointers into pc_data held outside pc_lock (a
	 * page_cache_get's caller, until page_cache_put).  A pinned entry is
	 * never re-keyed or reused: a pin guards identity and lifetime, not
	 * content.
	 */
	unsigned int		pc_refs;
	/*
	 * #599: pc_wgen counts the writes into the slot; a sync marks the
	 * block clean only if it is the count it copied when it collected the
	 * block, so a write that lands during the writeback keeps it dirty.
	 * pc_dirty_seq is the cache's pc_seq when it went dirty (the sync's
	 * horizon), pc_tried the sync call that last collected it.
	 */
	unsigned int		pc_wgen;
	uint64_t		pc_dirty_seq;
	unsigned int		pc_tried;
	int			pc_busy;	/* #384: writeback in flight —
						   its data is being written
						   outside pc_lock, so eviction
						   must skip this entry */
	struct page_cache_entry	*pc_hash_next;	/* hash chain */
	struct page_cache_entry	*pc_lru_next;	/* toward MRU */
	struct page_cache_entry	*pc_lru_prev;	/* toward LRU */
};

struct page_cache {
	pthread_mutex_t		pc_lock;	/* protects all fields below */
	/*
	 * #599: one page_cache_sync at a time; taken before pc_lock, and
	 * never with an ext2 lock held.  Two syncs -- the writeback thread's
	 * and ds_ext2_sync's -- used to overwrite each other's marks.
	 */
	pthread_mutex_t		pc_sync_lock;
	/*
	 * #599: broadcast when a fill ends; every wait for a FILLING key is
	 * on it, and the key is looked up again after the wait -- never the
	 * old pointer.  pc_nwaiters counts the threads inside the wait (the
	 * self-test watches it).
	 */
	pthread_cond_t		pc_cond;
	unsigned int		pc_nwaiters;
	uint64_t		pc_seq;		/* ticks at every clean->dirty;
						   64 bits: it never wraps */
	unsigned int		pc_sync_calls;
	unsigned int		pc_max_entries;
	/*
	 * #599: every slot is this size, fixed at creation: pc_data and pc_size
	 * never change after it.  A non-DMA cache owns one slab
	 * (pc_slab) cut into the slots; a DMA cache's slots are the pool its
	 * creator allocated, which is not the cache's to free.
	 */
	vm_size_t		pc_block_size;
	vm_offset_t		pc_slab;	/* non-DMA slots, owned (0 = DMA) */
	vm_size_t		pc_slab_size;
	unsigned int		pc_count;
	unsigned int		pc_hits;
	unsigned int		pc_misses;
	unsigned int		pc_evictions;
	unsigned int		pc_writebacks;
	page_cache_move_fn	pc_writeback;	/* writes dirty blocks */
	void			*pc_writeback_ctx; /* opaque context for callback */
	struct page_cache_entry	*pc_pool;	/* pre-allocated entry array */
	struct page_cache_entry	*pc_free;	/* singly-linked free list */
	/* DMA pool: pre-allocated wired pages, lent to the device or not */
	vm_offset_t		pc_dma_pool;	  /* base VA (0 = no DMA) */
	vm_size_t		pc_dma_pool_size; /* total pool bytes */
	struct page_cache_entry	*pc_hash[PAGE_CACHE_HASH_BUCKETS];
	/* LRU sentinels: head.pc_lru_next = MRU, tail.pc_lru_prev = LRU */
	struct page_cache_entry	pc_lru_head;
	struct page_cache_entry	pc_lru_tail;
};

/*
 * Create a page cache with the given maximum number of cached blocks.
 * 'writeback' is called when dirty blocks must be written (eviction or sync).
 * 'ctx' is passed as-is to the callback (typically the device port).
 *
 * 🔴 'writeback' MUST NOT BE NULL, and a cache asked for without one is
 * refused: NULL comes back, as for an allocation failure (#573).  This used
 * to say that dirty blocks were then "silently discarded", and that is what
 * happened to every write on a mount configured before its block size was
 * known: the data was dropped, counted as written, and the sync succeeded
 * over a file of zeros.  A cache that holds a filesystem's blocks cannot
 * have dirty data it is allowed to lose.
 *
 * Returns NULL on allocation failure or without a writeback.
 */
struct page_cache *page_cache_create(unsigned int max_entries,
				     vm_size_t block_size,
				     page_cache_move_fn writeback,
				     void *ctx);

/*
 * Destroy a page cache and free what it owns: the slab of a non-DMA cache,
 * the entries, the cache.  Never a DMA pool -- that belongs to whoever
 * allocated it (device_dma_alloc_sg), and is theirs to free (#599).
 *
 * Refuses, freeing nothing, while any block is dirty: a cache that holds a
 * filesystem's blocks cannot drop data it was given.  Returns 0 when
 * destroyed, non-zero when refused.
 */
int page_cache_destroy(struct page_cache *pc);

/*
 * #599: the page cache's self-test, run at ext_server's start; *ran counts
 * the cases, *wrong the wrong answers, *failed which ones.
 */
void page_cache_selftest(unsigned int *ran, unsigned int *wrong,
			 unsigned int *failed);	/* bit n-1: case n failed */

/*
 * Set only by page_cache_selftest, while it runs at ext_server's start
 * before any other thread: the failures it provokes on purpose are not
 * printed, so that the boot log does not report a failing disk that is a
 * passing test.
 */
extern int page_cache_quiet;

/*
 * #599: the block, cached and pinned -- or read into the cache by `fill' and
 * then pinned.
 *
 *  - held VALID: pinned, one hit;
 *  - being read by another get: waits for that fill, then looks again;
 *  - not held: a slot is keyed FILLING (one miss), `fill' runs with no lock
 *    held, and the entry is published VALID and pinned -- or, if the fill
 *    failed, withdrawn: an unread entry never leaves this function.
 *
 * Answers 0 and a pinned entry in *ep; 0 and NULL when there is no slot to
 * give (fill not called: read uncached); or the fill's non-zero answer, with
 * nothing cached.  Every pinned entry is given back with page_cache_put.
 */
int page_cache_get(struct page_cache *pc, daddr_t block,
		   page_cache_move_fn fill, void *ctx,
		   struct page_cache_entry **ep)
	__attribute__((warn_unused_result));

/* #599: give a pin back. */
void page_cache_put(struct page_cache *pc, struct page_cache_entry *e);

/*
 * #599: is `block' held -- cached or being read?  A hint for readahead: no
 * pin, no statistics.
 */
int page_cache_contains(struct page_cache *pc, daddr_t block);

/*
 * #599: write `len' bytes at `off' into a block the caller holds pinned
 * (page_cache_get), and mark it dirty, in one hold of the cache's lock.
 * KERN_INVALID_ARGUMENT past the end of the slot; KERN_ABORTED if the block
 * stopped being a cached block while pinned.
 */
int page_cache_modify(struct page_cache *pc, struct page_cache_entry *e,
		      vm_size_t off, vm_size_t len, vm_offset_t data)
	__attribute__((warn_unused_result));

/*
 * #912: copy `len' bytes at `off' out of a block the caller holds pinned
 * (page_cache_get) into `data', in one hold of the cache's lock.  A pin guards
 * identity, not content: page_cache_wrote and page_cache_modify copy into the
 * slot under the lock, so bytes read out of it with no lock held may be half
 * the old block and half the new one.  Copied here, they are all one or all
 * the other.  KERN_INVALID_ARGUMENT past the end of the slot, with nothing
 * copied; KERN_ABORTED if the block stopped being a cached block while pinned.
 */
int page_cache_copyout(struct page_cache *pc, struct page_cache_entry *e,
		       vm_size_t off, vm_size_t len, vm_offset_t data)
	__attribute__((warn_unused_result));

/*
 * Those of `blocks' that are not held, read into the cache by one call of `fill' (#965):
 * straight into their slots, each keyed FILLING before anything is read.  Who wants one
 * meanwhile waits for it and does not read it again.
 *
 * It is a guess about what will be wanted, and costs nobody anything: it leaves alone a
 * block that is held, cached or being read, takes free or clean slots alone, fewer blocks
 * where there are no more, and waits for nobody.  A block that could not be read is not
 * cached, and whoever asks for it has the disk's answer.
 *
 * It used to read into memory of its own and offer the blocks one by one, copied, with a
 * ticket by which the cache told bytes older than the disk's (#599); there are none now.
 */
void page_cache_read_ahead(struct page_cache *pc, const daddr_t *blocks,
			   unsigned int n, page_cache_move_fn fill, void *ctx);

/*
 * Write a whole block into the cache (#599): the bytes are copied and the
 * block marked dirty in one hold of the cache's lock, into the slot that
 * holds it or into one taken for it -- or the write is refused and nothing
 * changes.  'size' must be the cache's block size (KERN_INVALID_ARGUMENT
 * otherwise).  KERN_RESOURCE_SHORTAGE when there is no slot to give.
 *
 * It replaces page_cache_update, which on a miss dropped the lock, inserted,
 * then marked dirty: a readahead insert of the same block in between made
 * the insert a no-op, and a full cache made it return in silence -- the
 * write lost, and reported as done.  A block being read is waited for.
 */
int page_cache_write(struct page_cache *pc, daddr_t block,
		     vm_offset_t data, vm_size_t size)
	__attribute__((warn_unused_result));

/*
 * #599: the disk now holds exactly these bytes of `block', written there
 * without the cache -- a directory block.  A cached copy takes them (its
 * dirty bit left as it is; its write count moves, so a writeback of older
 * bytes in flight does not mark it clean); a copy being read is waited out
 * first, since the read may have had what the disk held before.
 * KERN_INVALID_ARGUMENT for anything but a whole block, with nothing done.
 */
int page_cache_wrote(struct page_cache *pc, daddr_t block,
		     vm_offset_t data, vm_size_t size)
	__attribute__((warn_unused_result));

/*
 * #599: `block' is dead -- freed, or about to belong to another file -- and
 * whatever the cache holds of it goes: a dirty copy is never written, and a
 * copy being read or written back is waited out first.  A pinned copy loses
 * its key and stays readable by whoever holds it (ORPHAN) until the last
 * page_cache_put frees it.
 */
void page_cache_discard(struct page_cache *pc, daddr_t block);

/*
 * Synchronize all dirty blocks to disk via the writeback callback, which is
 * given many of them at a time, in the order of their numbers.
 * Dirty blocks remain cached (clean) after successful writeback.
 * Returns the number of blocks that failed to write back.
 */
int page_cache_sync(struct page_cache *pc);

/*
 * Print cache statistics (hits, misses, evictions, writebacks, hit rate).
 */
void page_cache_print_stats(struct page_cache *pc);

/*
 * Create a DMA-backed page cache.  The caller pre-allocates a pool of
 * wired pages (e.g. via device_dma_alloc_sg) and passes the base VA and
 * the page count.  Each cache entry gets a fixed-size slot in them: where the
 * pool has been lent to the device (blk_lend()), the disk moves a block in and
 * out of its slot by itself.
 *
 * block_size: filesystem block size (e.g. 1024 or 4096).
 * pool_va:    base userspace VA of the DMA pool.
 * n_pages:    number of pages in the pool.
 * max_entries is capped to n_pages * (4096 / block_size).
 * Returns NULL on failure.
 */
struct page_cache *page_cache_create_dma(unsigned int max_entries,
					 vm_size_t block_size,
					 vm_offset_t pool_va,
					 unsigned int n_pages,
					 page_cache_move_fn writeback,
					 void *ctx);

#endif /* _PAGE_CACHE_H_ */
