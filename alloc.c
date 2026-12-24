/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/buffer_head.h>
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/math64.h>

#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_debug.h"

/*
 * Initialize allocator from superblock.
 *
 * Reads the 3-level bitmap pyramid from disk into vmalloc'd arrays.
 * The on-disk layout is:
 *   Block 0:   struct alloc_pool_header
 *   Block 1..: Level 0 words (packed 512 per block)
 *   Block ..:  Level 1 words
 *   Block ..:  Level 2 words
 *
 * Each level is a flat array of u64 words. A set bit = "has free blocks".
 * A cleared bit = "fully allocated".
 */

/*
 * Mark one L2 word as differing from its last-synced on-disk copy, so
 * briefs_alloc_sync's L2 pass can skip re-reading every bitmap block on
 * every checkpoint (on a mostly-free device that is hundreds of block
 * reads per checkpoint).  Caller holds alloc->lock.  NULL-safe: without
 * the map (init failure) sync falls back to a full scan.
 */
static inline void briefs_mark_l2_dirty(struct briefs_alloc *alloc, u64 w2)
{
	if (alloc->l2_dirty)
		alloc->l2_dirty[w2 >> 6] |= 1ULL << (w2 & 63);
}

int briefs_alloc_init(struct briefs_alloc *alloc, struct super_block *sb,
                      struct briefs_superblock *sb_disk)
{
	return briefs_alloc_init_at(alloc, sb,
		le64_to_cpu(sb_disk->trie_node_pool_start));
}

/*
 * Initialize allocator from an explicit on-disk pool block offset.
 */
/*
 * alloc_read_level - load one allocator-pyramid level from disk into
 * @dst: @words little-endian u64s starting at absolute block @start,
 * the last block clipped to the remaining words.  The caller owns the
 * shared array cleanup on failure.  Single source for the L0/L1/L2
 * load loops (2026-12-24 audit: they had triplicated).
 */
static int alloc_read_level(struct super_block *sb, u64 *dst, u64 words,
			    u64 start, u64 words_per_block, const char *label)
{
	u64 blocks = (words + words_per_block - 1) / words_per_block;
	u64 i, w = 0;

	for (i = 0; i < blocks; i++) {
		u64 remaining = words - w;
		u64 n = min_t(u64, remaining, words_per_block);
		struct buffer_head *bh;
		u64 j;

		bh = sb_bread(sb, start + i);
		if (!bh) {
			pr_err("briefs: failed to read allocator %s block %llu\n",
			       label, start + i);
			return -EIO;
		}
		for (j = 0; j < n; j++)
			dst[w + j] = le64_to_cpu(((__le64 *)bh->b_data)[j]);
		brelse(bh);
		w += n;
	}
	return 0;
}

int briefs_alloc_init_at(struct briefs_alloc *alloc, struct super_block *sb,
                          u64 pool_block)
{
	struct buffer_head *bh;
	struct alloc_pool_header *hdr;
	u64 pool_start, l0_blocks, l1_blocks, l2_blocks;
	u64 pos;
	int ret;

	if (!alloc || !sb)
		return -EINVAL;

	memset(alloc, 0, sizeof(*alloc));
	mutex_init(&alloc->lock);
	alloc->sb = sb;
	alloc->alloc_pool_start = pool_block;

	pool_start = pool_block;

	/* Read header block */
	bh = sb_bread(sb, pool_start);
	if (!bh) {
		pr_err("briefs: failed to read allocator header block at %llu\n", pool_start);
		return -EIO;
	}

	hdr = (struct alloc_pool_header *)bh->b_data;
	if (le32_to_cpu(hdr->magic) != ALLOC_MAGIC) {
		pr_err("briefs: invalid allocator magic: 0x%08x (expected 0x%08x)\n",
			le32_to_cpu(hdr->magic), ALLOC_MAGIC);
		brelse(bh);
		return -EINVAL;
	}

	alloc->l0_words = le64_to_cpu(hdr->l0_words);
	alloc->l1_words = le64_to_cpu(hdr->l1_words);
	alloc->l2_words = le64_to_cpu(hdr->l2_words);
	alloc->block_count = le64_to_cpu(hdr->block_count);
	alloc->free_count = le64_to_cpu(hdr->free_count);

	brelse(bh);

	pr_debug("briefs: allocator at block %llu: l0=%llu words, l1=%llu words, l2=%llu words, entries=%llu, free=%llu\n",
		 pool_block, alloc->l0_words, alloc->l1_words, alloc->l2_words,
		 alloc->block_count, alloc->free_count);

	/* Allocate arrays */
	alloc->l0 = __vmalloc(alloc->l0_words * sizeof(u64), GFP_KERNEL);
	alloc->l1 = __vmalloc(alloc->l1_words * sizeof(u64), GFP_KERNEL);
	alloc->l2 = __vmalloc(alloc->l2_words * sizeof(u64), GFP_KERNEL);

	if (!alloc->l0 || !alloc->l1 || !alloc->l2) {
		pr_err("briefs: failed to allocate allocator arrays\n");
		vfree(alloc->l0);
		vfree(alloc->l1);
		vfree(alloc->l2);
		return -ENOMEM;
	}

	/* Compute block counts per level */
	u64 words_per_block = sb->s_blocksize / sizeof(u64);

	l0_blocks = (alloc->l0_words + words_per_block - 1) / words_per_block;
	l1_blocks = (alloc->l1_words + words_per_block - 1) / words_per_block;
	l2_blocks = (alloc->l2_words + words_per_block - 1) / words_per_block;

	/*
	 * Read the three levels (contiguously after the header) through
	 * one shared loader -- the three hand-rolled loops had
	 * triplicated (2026-12-24 audit).  The caller owns the shared
	 * array cleanup on failure.
	 */
	pos = pool_start + 1;
	ret = alloc_read_level(sb, alloc->l0, alloc->l0_words,
			       pos, words_per_block, "L0");
	if (ret)
		goto out_free_arrays;
	pos += l0_blocks;
	ret = alloc_read_level(sb, alloc->l1, alloc->l1_words,
			       pos, words_per_block, "L1");
	if (ret)
		goto out_free_arrays;
	pos += l1_blocks;
	ret = alloc_read_level(sb, alloc->l2, alloc->l2_words,
			       pos, words_per_block, "L2");
	if (ret)
		goto out_free_arrays;

	pr_debug("briefs: allocator at block %llu initialized from disk (%llu entries, %llu free)\n",
		 pool_block, alloc->block_count, alloc->free_count);

	/*
	 * Dirty-word map for the L2 sync pass (briefs_alloc_sync).  Allocated
	 * last so no earlier failure path leaks it, but before the block-0
	 * reserve below, which marks word 0 dirty.  Small enough for kmalloc
	 * on typical sizes (one bit per L2 word).
	 */
	alloc->l2_dirty_words = (alloc->l2_words + 63) / 64;
	alloc->l2_dirty = kvcalloc(alloc->l2_dirty_words, sizeof(u64), GFP_KERNEL);
	if (!alloc->l2_dirty) {
		pr_err("briefs: failed to allocate allocator dirty-word map\n");
		vfree(alloc->l0);
		vfree(alloc->l1);
		vfree(alloc->l2);
		return -ENOMEM;
	}

	/*
	 * Reserve relative block 0.  The allocator API uses 0 as the ENOSPC
	 * sentinel: callers compare the returned block to 0 and treat it as
	 * "no space".  Make sure the bitmap never hands out block 0, so a
	 * genuine allocation of the first data block does not collide with that
	 * sentinel (generic/417: after freeing the trie root, the next create
	 * allocated data block 0 and trie_page_init returned -ENOSPC).
	 */
	if (alloc->block_count > 0)
		briefs_reserve_block(alloc, 0);

	return 0;

out_free_arrays:
	vfree(alloc->l0);
	vfree(alloc->l1);
	vfree(alloc->l2);
	return -EIO;
}

/*
 * Bit path for a data-relative block through the three allocator levels: bit
 * b2 of L2 word w2, bit b1 of L1 word w1, bit b0 of L0 word w0.  A set bit
 * means free at every level.
 */
struct briefs_bit_path {
	u64 w2, b2;
	u64 w1, b1;
	u64 w0, b0;
};

static struct briefs_bit_path briefs_bit_path(u64 block)
{
	struct briefs_bit_path p;

	p.w2 = block / 64;
	p.b2 = block % 64;
	p.w1 = p.w2 / 64;
	p.b1 = p.w2 % 64;
	p.w0 = p.w1 / 64;
	p.b0 = p.w1 % 64;
	return p;
}

/* Clear the parent's summary bit when an L1 word just became zero. */
static void briefs_propagate_l1_zero(struct briefs_alloc *alloc, u64 w1)
{
	alloc->l0[w1 / 64] &= ~(1ULL << (w1 % 64));
}

/*
 * Clear the L1/L0 summary bits for an L2 word that just became all-zero.
 * Caller holds alloc->lock and has already verified alloc->l2[w2] == 0.
 */
static void briefs_propagate_l2_zero(struct briefs_alloc *alloc, u64 w2)
{
	u64 w1 = w2 / 64;
	u64 b1 = w2 % 64;

	alloc->l1[w1] &= ~(1ULL << b1);
	if (alloc->l1[w1] == 0)
		briefs_propagate_l1_zero(alloc, w1);
}

/*
 * Set the L1/L0 summary bits for an L2 word that was all-zero and is no
 * longer.  Caller holds alloc->lock and has already set the L2 bit(s).
 */
static void briefs_propagate_l2_nonzero(struct briefs_alloc *alloc, u64 w2)
{
	u64 w1 = w2 / 64;
	u64 b1 = w2 % 64;

	alloc->l1[w1] |= (1ULL << b1);
	if (alloc->l1[w1] == (1ULL << b1))
		alloc->l0[w1 / 64] |= (1ULL << (w1 % 64));
}

/*
 * Data-class allocations must respect the metadata shield: the
 * effective free count is free_count - meta_shield, so a fs filled
 * to 100% stops at free_count == meta_shield, leaving the shielded
 * blocks free for metadata.  Metadata allocations (for_meta) bypass
 * the shield and draw from the full free_count (ENOSPC only at true
 * exhaustion).  The inode allocator carries meta_shield == 0, where
 * this is a no-op.  Single source for the three allocation entry
 * points (2026-12-06 audit: the computation had triplicated).
 */
static inline u64 alloc_data_avail(const struct briefs_alloc *alloc,
				   bool for_meta)
{
	if (for_meta)
		return alloc->free_count;
	if (alloc->free_count > alloc->meta_shield)
		return alloc->free_count - alloc->meta_shield;
	return 0;
}

/*
 * Allocate a single free block.
 * Returns data-relative block number, or 0 if no space.
 */
static u64 __briefs_alloc_block(struct briefs_alloc *alloc, bool for_meta)
{
	u64 w0, b0, w1_idx, l1_word, b1, w2_idx, l2_word, b2, block, i;
	struct briefs_sb_info *bsi = briefs_sb(alloc->sb);
	u64 avail;

	/* Count only data-block allocs here, not inode-number allocs (which also
	 * flow through this function via bsi->inode_alloc and are counted in
	 * briefs_alloc_inode). The pointer compare is short-circuited behind the
	 * debug flag, so there is no cost when -o debug is off. */
	if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG) && alloc == &bsi->alloc)
		atomic64_inc(&bsi->stats.data_alloc_calls);

	mutex_lock(&alloc->lock);
	/*
	 * Data allocations must respect the metadata shield: the effective free
	 * count is free_count - meta_shield, so a fs filled to 100% stops at
	 * free_count == meta_shield, leaving the shielded blocks for metadata.
	 * Metadata allocations (for_meta) bypass the shield and draw from the
	 * full free_count (ENOSPC only at true exhaustion).  The inode allocator
	 * (bsi->inode_alloc) has meta_shield == 0, so this is a no-op for it.
	 */
	avail = alloc_data_avail(alloc, for_meta);
	if (avail == 0 || !alloc->l0) {
		mutex_unlock(&alloc->lock);
		return 0;
	}

	/*
	 * Block 0 is the API's ENOSPC sentinel; never hand it out.  It may be
	 * left free by mkfs (which starts the bitmap at the first data block)
	 * or re-exposed by briefs_alloc_recompute_summaries after journal
	 * replay.  If it is free, reserve it now and continue searching for a
	 * real block.
	 */
	if (alloc->l2[0] & 1ULL) {
		alloc->l2[0] &= ~1ULL;
		alloc->free_count--;
		briefs_mark_l2_dirty(alloc, 0);
		if (alloc->l2[0] == 0)
			briefs_propagate_l2_zero(alloc, 0);
	}

	/* Next-fit: start the L0 scan at the rover and wrap around, so a
	 * mostly-allocated device doesn't rescans exhausted low L0 words every
	 * call.  The wrap visits every L0 word exactly once, so a free block is
	 * found iff one exists (coverage identical to scanning from 0). */
	for (i = 0; i < alloc->l0_words; i++) {
		w0 = (alloc->rover_w0 + i) % alloc->l0_words;
		if (alloc->l0[w0] == 0)
			continue;
		b0 = __builtin_ctzll(alloc->l0[w0]);

		w1_idx = w0 * 64 + b0;
		if (w1_idx >= alloc->l1_words) {
			mutex_unlock(&alloc->lock);
			return 0;
		}
		l1_word = alloc->l1[w1_idx];
		if (l1_word == 0) {
			briefs_propagate_l1_zero(alloc, w1_idx);
			continue;
		}
		b1 = __builtin_ctzll(l1_word);

		w2_idx = w1_idx * 64 + b1;
		if (w2_idx >= alloc->l2_words) {
			pr_err("briefs: alloc: w2_idx=%llu out of range (max=%llu)\n",
				w2_idx, alloc->l2_words);
			mutex_unlock(&alloc->lock);
			return 0;
		}
		l2_word = alloc->l2[w2_idx];
		if (l2_word == 0) {
			briefs_propagate_l2_zero(alloc, w2_idx);
			continue;
		}
		b2 = __builtin_ctzll(l2_word);

		block = w2_idx * 64 + b2;
		if (block >= alloc->block_count) {
			pr_err("briefs: alloc: block %llu out of range (max=%llu)\n",
				block, alloc->block_count);
			mutex_unlock(&alloc->lock);
			return 0;
		}

		/* Clear the bit */
		alloc->l2[w2_idx] &= ~(1ULL << b2);
		alloc->free_count--;
		briefs_mark_l2_dirty(alloc, w2_idx);

		/* Propagate upward if word went to zero */
		if (alloc->l2[w2_idx] == 0)
			briefs_propagate_l2_zero(alloc, w2_idx);

		alloc->rover_w0 = w0;
		mutex_unlock(&alloc->lock);
		return block;
	}

	pr_err("briefs: allocator returned 0 despite free_count=%llu\n", alloc->free_count);
	mutex_unlock(&alloc->lock);
	return 0;
}

/* Data allocation: respects meta_shield (ENOSPC at free_count == meta_shield). */
u64 briefs_alloc_block(struct briefs_alloc *alloc)
{
	return __briefs_alloc_block(alloc, false);
}

/* Metadata allocation: ignores meta_shield, draws from the full free_count. */
u64 briefs_alloc_block_meta(struct briefs_alloc *alloc)
{
	return __briefs_alloc_block(alloc, true);
}

static void briefs_propagate_l2_zero(struct briefs_alloc *alloc, u64 w2);

/*
 * briefs_alloc_block_high - allocate a single free block from the TOP of
 * the data region, scanning downward (top-down next-fit).
 *
 * Directory trie pages want a private allocation region.  Data runs
 * (briefs_alloc_blocks) grow upward from block 0 by first-fit, so a
 * low-address trie region is forced to share the data frontier: a
 * directory's pages interleave with file extents at 4K granularity and
 * nothing is adjacent (measured: 0 merged reads on a cold kernel-tree
 * walk).  Allocating trie singles from the top of the disk instead
 * gives them their own downward-growing frontier: a tar/cp stream
 * creates a directory's pages consecutively in time, so consecutive
 * top-down allocations come out contiguous, and each directory's trie
 * becomes one short contiguous run.  A cold traversal of such a trie
 * is a few merged 8-16K reads instead of one 4K read per page (the
 * trie-prefetch kworker in trie.c batches them under a plug).
 *
 * A downward rover keeps the scan O(1) in the common case: it stays on
 * the frontier word and takes its highest free bit, so sequential
 * allocations descend monotonically.  Freed blocks above the rover are
 * left for the global next-fit allocator to reuse.  The shield is
 * respected exactly like briefs_alloc_block; the data-allocation rover
 * is untouched.  Returns 0 when the scan reaches the bottom of the
 * region without finding a free block -- the caller falls back to
 * briefs_alloc_block, preserving today's behaviour.
 *
 * Allocation policy only: on-disk format, journal records (which carry
 * whatever block number was chosen) and fsck are unaffected.
 */
u64 briefs_alloc_block_high(struct briefs_alloc *alloc)
{
	struct briefs_sb_info *bsi = briefs_sb(alloc->sb);
	u64 w2, l2_word, b2, block, avail, valid_bits;

	mutex_lock(&alloc->lock);

	/* Same ENOSPC discipline as __briefs_alloc_block(for_meta=false):
	 * data-class allocations stop at the metadata shield. */
	avail = alloc_data_avail(alloc, false);
	if (avail == 0 || !alloc->l0) {
		mutex_unlock(&alloc->lock);
		return 0;
	}

	w2 = alloc->rover_w2_high;
	if (w2 == 0 || w2 >= alloc->l2_words)
		w2 = alloc->l2_words - 1;

	for (; w2 >= 1; w2--) {
		l2_word = alloc->l2[w2];
		if (!l2_word)
			continue;
		/* The top word may track bits past block_count (its
		 * valid prefix); never take those. */
		valid_bits = alloc->block_count - w2 * 64;
		if (valid_bits < 64)
			l2_word &= (1ULL << valid_bits) - 1;
		if (!l2_word)
			continue;
		b2 = 63 - __builtin_clzll(l2_word);
		block = w2 * 64 + b2;

		if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG) &&
		    alloc == &bsi->alloc)
			atomic64_inc(&bsi->stats.data_alloc_calls);

		alloc->l2[w2] &= ~(1ULL << b2);
		alloc->free_count--;
		briefs_mark_l2_dirty(alloc, w2);
		if (alloc->l2[w2] == 0)
			briefs_propagate_l2_zero(alloc, w2);

		alloc->rover_w2_high = w2;
		mutex_unlock(&alloc->lock);
		return block;
	}

	/* Region exhausted downward: reset the rover so later frees in the
	 * high region are retried after a remount or further allocations. */
	alloc->rover_w2_high = alloc->l2_words - 1;
	mutex_unlock(&alloc->lock);
	return 0;
}

/*
 * briefs_alloc_blocks - allocate a contiguous run of @n free blocks under one
 * alloc->lock.  Returns the starting data-relative block, or 0 on ENOSPC / no
 * contiguous run of length @n / @n == 0.  Block 0 is the failure sentinel
 * (inherited from briefs_alloc_block's convention; not fixed here).
 *
 * First-fit from the start of the bitmap: scan L2 words for a maximal run of
 * set (free) bits at least @n long, possibly spanning word boundaries.  The
 * last L2 word is masked to block_count bits so a run cannot run past the end.
 */
u64 briefs_alloc_blocks(struct briefs_alloc *alloc, u64 n)
{
	u64 w2, run_start = 0, run_len = 0, i;

	if (!alloc || !alloc->l0 || n == 0)
		return 0;

	{
		struct briefs_sb_info *bsi = briefs_sb(alloc->sb);
		if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG) && alloc == &bsi->alloc)
			atomic64_inc(&bsi->stats.data_alloc_calls);
	}

	mutex_lock(&alloc->lock);
	/*
	 * Data run allocation respects meta_shield like briefs_alloc_block: a run
	 * is a data allocation, so it must leave the shielded blocks for metadata.
	 * (briefs_alloc_blocks is only ever used for data, never metadata.)
	 */
	{
		u64 data_avail = alloc_data_avail(alloc, false);
		if (n > data_avail || n > alloc->block_count) {
			mutex_unlock(&alloc->lock);
			return 0;
		}
	}

	/* Reserve the data-relative block-0 sentinel so a contiguous run never
	 * starts there.  See briefs_alloc_block for the full rationale. */
	if (alloc->l2[0] & 1ULL) {
		alloc->l2[0] &= ~1ULL;
		alloc->free_count--;
		briefs_mark_l2_dirty(alloc, 0);
		if (alloc->l2[0] == 0)
			briefs_propagate_l2_zero(alloc, 0);
	}

	/*
	 * First-fit scan with a lower-bound hint: words below first_free_w2
	 * are known (observed under this lock) to be fully allocated, so start
	 * at the hint and skip the prefix instead of rescanning it on every
	 * call -- on a mostly-full device that prefix is most of the bitmap.
	 * The hint only ever advances across a contiguous observed-zero run
	 * (w2 == hint), so it can never skip a word with free bits, and frees
	 * lower it again; allocation order is identical to a scan from 0.
	 */
	/* Twin of briefs_trim_fs's maximal-run walker below (2026-12-06
	 * audit D3): same TrailingZeros64 scan and word-boundary masking;
	 * this copy starts at the allocation rover's first_free_w2 hint,
	 * which trim deliberately lacks -- trim must see every free run
	 * even below the rover.  Keep the bit-walk bodies in sync.
	 */
	for (w2 = alloc->first_free_w2; w2 < alloc->l2_words; w2++) {
		u64 word = alloc->l2[w2];
		u64 base = w2 * 64;
		u64 bits, b, s, cnt;

		/* mask trailing bits beyond block_count in the last word */
		if (w2 == alloc->l2_words - 1) {
			u64 rem = alloc->block_count % 64;
			if (rem != 0)
				word &= (1ULL << rem) - 1;
		}

		if (word == 0) {
			if (w2 == alloc->first_free_w2)
				alloc->first_free_w2++;
			run_len = 0;
			continue;
		}

		/* walk each maximal run of set bits within this word */
		bits = word;
		while (bits) {
			u64 shifted, inv;
			b = __builtin_ctzll(bits);
			s = base + b;
			/* count consecutive set bits from b within this word;
			 * ~0 when the run reaches bit 63 would make ctzll(0) UB,
			 * so fall back to (64 - b) in that all-ones case. */
			shifted = bits >> b;
			inv = ~shifted;
			cnt = inv ? __builtin_ctzll(inv) : (64 - b);
			if (run_len > 0 && s == run_start + run_len)
				run_len += cnt;		/* contiguous with prev word's run */
			else {
				run_start = s;
				run_len = cnt;
			}
			if (run_len >= n)
				goto found;
			/* Clear the consumed run bits.  When cnt == 64 the whole
			 * word is one run from bit b; bits below b are already 0
			 * (b = ctzll(bits)), so clearing the entire word is
			 * equivalent and avoids the (1ULL << 64) UB that would
			 * otherwise leave `bits' unchanged and spin forever. */
			if (cnt >= 64)
				bits = 0;
			else
				bits &= ~(((1ULL << cnt) - 1) << b);
		}
	}

	/* no contiguous run of length n */
	mutex_unlock(&alloc->lock);
	return 0;

found:
	/* clear the n bits */
	for (i = 0; i < n; i++) {
		u64 blk = run_start + i;
		alloc->l2[blk / 64] &= ~(1ULL << (blk % 64));
	}
	alloc->free_count -= n;
	{
		u64 w2_first = run_start / 64;
		u64 w2_last = (run_start + n - 1) / 64;

		for (w2 = w2_first; w2 <= w2_last; w2++)
			briefs_mark_l2_dirty(alloc, w2);
	}

	/* propagate L2 -> L1 -> L0 for every L2 word that became all-zero */
	{
		u64 w2_first = run_start / 64;
		u64 w2_last = (run_start + n - 1) / 64;
		for (w2 = w2_first; w2 <= w2_last; w2++)
			if (alloc->l2[w2] == 0)
				briefs_propagate_l2_zero(alloc, w2);
	}

	alloc->rover_w0 = run_start / (64 * 64 * 64);
	mutex_unlock(&alloc->lock);
	return run_start;
}

/*
 * Discard (TRIM) one maximal free run, clamped to the caller's request range
 * [start, end) (data-relative blocks).  Only the portion of the run that is
 * both free (it is -- the caller only passes free runs) and inside [start, end)
 * is discarded, and only if that clamped slice is at least @minlen blocks long.
 * FSTRIM must never touch in-use blocks; the bitmap walk that produces these
 * runs only visits set (free) bits, so this is safe.  Returns the sb_issue_discard
 * error (0 on success); the discarded byte count is added to *trimmed.
 */
static int briefs_trim_flush(struct super_block *sb,
			     struct briefs_superblock *bsb,
			     u64 run_start, u64 run_len,
			     u64 start, u64 end, u64 minlen, u64 *trimmed)
{
	u64 ds, de, len;
	int ret;

	if (run_len < minlen)
		return 0;
	ds = max(run_start, start);
	de = min(run_start + run_len, end);
	if (de <= ds)
		return 0;
	len = de - ds;
	if (len < minlen)
		return 0;

	ret = sb_issue_discard(sb, data_to_abs(bsb, ds), len, GFP_NOFS, 0);
	if (ret)
		return ret;
	*trimmed += len << sb->s_blocksize_bits;
	return 0;
}

/*
 * briefs_trim_fs - FITRIM handler over the data-block allocator.
 *
 * Walks the L2 leaf bitmap (read-only) for maximal free runs and issues
 * sb_issue_discard for each run (or the in-range slice of it) at least @minlen
 * blocks long.  range->start/len are byte offsets over the data region; they
 * are clamped to [0, block_count).  Validation mirrors ext4_trim_fs:
 *   - range->len < block_size, or start beyond EOF, or minlen absurd -> -EINVAL
 * The bitmap is not modified.  alloc->lock is held across the walk + discards
 * so a concurrent allocator cannot free a block we are about to discard (and
 * vice versa); FSTRIM is an admin-rate operation, not a hot path.  The actual
 * number of bytes discarded is returned in range->len.
 */
int briefs_trim_fs(struct super_block *sb, struct fstrim_range *range)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_alloc *alloc = &bsi->alloc;
	u64 max_blks = alloc->block_count;
	u64 start, end, minlen, trimmed = 0;
	u64 w2;
	int ret = 0;

	start = range->start >> sb->s_blocksize_bits;
	end = start + (range->len >> sb->s_blocksize_bits);
	minlen = range->minlen >> sb->s_blocksize_bits;

	if (range->len < sb->s_blocksize || start >= max_blks || minlen > max_blks)
		return -EINVAL;
	if (end > max_blks)
		end = max_blks;
	if (minlen == 0)
		minlen = 1;
	if (end <= start)
		goto out;

	mutex_lock(&alloc->lock);
	{
		u64 run_start = 0, run_len = 0;

		for (w2 = 0; w2 < alloc->l2_words; w2++) {
			u64 word = alloc->l2[w2];
			u64 base = w2 * 64;
			u64 bits, b, s, cnt;

			/* mask trailing bits beyond block_count in the last word */
			if (w2 == alloc->l2_words - 1) {
				u64 rem = alloc->block_count % 64;

				if (rem != 0)
					word &= (1ULL << rem) - 1;
			}

			if (word == 0) {
				ret = briefs_trim_flush(sb, bsi->sb, run_start,
							run_len, start, end,
							minlen, &trimmed);
				if (ret)
					goto unlock;
				run_len = 0;
				continue;
			}

			/* walk each maximal run of set bits within this word */
			bits = word;
			while (bits) {
				u64 shifted, inv;

				b = __builtin_ctzll(bits);
				s = base + b;
				shifted = bits >> b;
				inv = ~shifted;
				cnt = inv ? __builtin_ctzll(inv) : (64 - b);

				if (run_len > 0 && s == run_start + run_len)
					run_len += cnt;	/* contiguous with prev */
				else {
					ret = briefs_trim_flush(sb, bsi->sb,
							run_start, run_len,
							start, end, minlen,
							&trimmed);
					if (ret)
						goto unlock;
					run_start = s;
					run_len = cnt;
				}

				if (cnt >= 64)
					bits = 0;
				else
					bits &= ~(((1ULL << cnt) - 1) << b);
			}
		}
		ret = briefs_trim_flush(sb, bsi->sb, run_start, run_len, start,
					end, minlen, &trimmed);
	}
unlock:
	mutex_unlock(&alloc->lock);
out:
	range->len = trimmed;
	return ret;
}

/*
 * briefs_reserve_block - mark a specific block as allocated in the bitmap.
 * Used during journal replay to ensure bitmap consistency.
 */
void briefs_reserve_block(struct briefs_alloc *alloc, u64 rel_block)
{
	struct briefs_bit_path p;

	if (!alloc)
		return;
	mutex_lock(&alloc->lock);
	if (!alloc->l0 || rel_block >= alloc->block_count) {
		mutex_unlock(&alloc->lock);
		return;
	}

	p = briefs_bit_path(rel_block);

	/* If already allocated (bit already 0), nothing to do */
	if (!(alloc->l2[p.w2] & (1ULL << p.b2))) {
		mutex_unlock(&alloc->lock);
		return;
	}

	/* Clear the bit = mark allocated, update free count */
	alloc->l2[p.w2] &= ~(1ULL << p.b2);
	alloc->free_count--;
	briefs_mark_l2_dirty(alloc, p.w2);

	/* Propagate upward if word becomes all-zero */
	if (alloc->l2[p.w2] == 0)
		briefs_propagate_l2_zero(alloc, p.w2);
	mutex_unlock(&alloc->lock);
}

/* A data block that is being freed may still carry a dirty buffer_head in the
 * block-device buffer cache from a former metadata life -- e.g. an extent-btree
 * leaf node released by a truncate/punch tree rebuild, or a split rollback.
 * File data, by contrast, is cached in the address_space page cache, not the
 * buffer cache.  When such a block is reused as file data, a stale dirty
 * metadata buffer_head can write back AFTER the data writeback and clobber the
 * new data with the obsolete metadata content (observed under generic/551 as
 * extent-btree leaf magic "ERTB" appearing inside file data).  Dropping the
 * alias here ensures the obsolete content can never be written back to the
 * now-free block.
 *
 * Only the data-block allocator tracks device blocks; the inode allocator
 * reuses briefs_free_block() for inode *numbers*, which are not device blocks,
 * so the invalidation is gated on the data allocator.
 */
static void briefs_discard_data_buffer(struct briefs_alloc *alloc, u64 rel_block)
{
	struct briefs_sb_info *bsi = briefs_sb(alloc->sb);

	/*
	 * Check bsi->sb is non-NULL to avoid dereferencing NULL during
	 * teardown (generic/052 crash when inodes are evicted after
	 * briefs_put_super sets bsi->sb = NULL).
	 */
	if (bsi && bsi->sb && alloc == &bsi->alloc) {
		/*
		 * Drop any Phase-2 journal-owned pin on this block before
		 * invalidating the alias.  A pinned deferred-metadata buffer is
		 * NOT BH_Dirty, so clean_bdev_aliases() alone is a no-op against
		 * it; without untrack the pin (and the freed block's obsolete
		 * trie/btree content) survives the free and flush_owned() later
		 * writes it onto the block after it is reused as file data
		 * (TRNP/BTRE/ERTB magic in file data).  Keyed by absolute block.
		 */
		briefs_journal_untrack_bh(bsi->journal,
					   data_to_abs(bsi->sb, rel_block));
		clean_bdev_aliases(alloc->sb->s_bdev,
				   data_to_abs(bsi->sb, rel_block), 1);
	}
}

void briefs_free_block(struct briefs_alloc *alloc, u64 rel_block)
{
	struct briefs_bit_path p;
	struct briefs_sb_info *bsi;

	/*
	 * Early exit if allocator is being torn down or filesystem is shut down.
	 * This prevents NULL pointer dereference when inodes are evicted after
	 * briefs_put_super() has freed the allocator bitmaps (generic/052 crash).
	 */
	if (!alloc)
		return;
	bsi = briefs_sb(alloc->sb);
	if (!alloc->l0 || !alloc->l2)
		return;
	if (bsi && (bsi->mount_flags & BRIEFS_MF_SHUTDOWN))
		return;

	/* See briefs_alloc_block: count data frees only (inode frees are counted
	 * in briefs_free_inode_num). No cost when -o debug is off. */
	if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG) && alloc == &bsi->alloc)
		atomic64_inc(&bsi->stats.data_free_calls);

	mutex_lock(&alloc->lock);
	if (rel_block >= alloc->block_count) {
		mutex_unlock(&alloc->lock);
		return;
	}

	p = briefs_bit_path(rel_block);

	/* If already free, nothing to do */
	if (alloc->l2[p.w2] & (1ULL << p.b2)) {
		mutex_unlock(&alloc->lock);
		return;
	}

	alloc->l2[p.w2] |= (1ULL << p.b2);
	alloc->free_count++;
	briefs_mark_l2_dirty(alloc, p.w2);
	if (p.w2 < alloc->first_free_w2)
		alloc->first_free_w2 = p.w2;

	/* Propagate upward if word was all-zero */
	if (alloc->l2[p.w2] == (1ULL << p.b2))
		briefs_propagate_l2_nonzero(alloc, p.w2);
	mutex_unlock(&alloc->lock);

	briefs_discard_data_buffer(alloc, rel_block);
}

/*
 * briefs_free_blocks - free a contiguous run of @n blocks starting at
 * @rel_start (data-relative) under one alloc->lock acquisition.  The mirror of
 * briefs_alloc_blocks: sets the L2 bits, bumps free_count, and propagates L1/L0
 * upward for every L2 word that transitioned from fully-allocated (0) to having
 * at least one free bit.  Idempotent like briefs_free_block: a bit already free
 * is left untouched and not counted.  The run is clamped to [0, block_count), so
 * a corrupt extent pointing past the end frees only the in-range portion instead
 * of looping forever (the per-block path's 1M-cap-to-1 guard existed only to
 * bound that loop; this bulk path has no loop to bound).
 */
void briefs_free_blocks(struct briefs_alloc *alloc, u64 rel_start, u64 n)
{
	u64 end, w2, w2_first, w2_last, freed = 0;
	struct briefs_sb_info *bsi;

	/*
	 * Early exit if allocator is being torn down or filesystem is shut down.
	 * Prevents NULL pointer dereference during inode eviction after shutdown.
	 */
	if (!alloc || !alloc->l0 || !alloc->l2 || n == 0)
		return;

	bsi = briefs_sb(alloc->sb);
	if (bsi && (bsi->mount_flags & BRIEFS_MF_SHUTDOWN))
		return;

	if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG) && alloc == &bsi->alloc)
		atomic64_inc(&bsi->stats.data_free_calls);

	mutex_lock(&alloc->lock);

	if (rel_start >= alloc->block_count) {
		mutex_unlock(&alloc->lock);
		return;
	}
	end = rel_start + n;
	if (end > alloc->block_count || end < rel_start)	/* end < rel_start: overflow */
		end = alloc->block_count;
	if (end <= rel_start) {
		mutex_unlock(&alloc->lock);
		return;
	}

	w2_first = rel_start / 64;
	w2_last = (end - 1) / 64;

	for (w2 = w2_first; w2 <= w2_last; w2++) {
		u64 lo = w2 * 64;		/* first block in this word */
		u64 bit_lo = rel_start > lo ? rel_start - lo : 0;
		u64 bit_hi = end - lo;		/* exclusive; <= 64 */
		u64 mask, before;

		/* mask of bits [bit_lo, bit_hi) within this word */
		if (bit_hi >= 64)
			mask = ~0ULL << bit_lo;
		else
			mask = ((1ULL << bit_hi) - 1) & (~0ULL << bit_lo);

		before = alloc->l2[w2];

		/* count only blocks that were actually allocated (bit was 0) */
		freed += hweight64(~before & mask);

		alloc->l2[w2] |= mask;
		briefs_mark_l2_dirty(alloc, w2);
		if (w2 < alloc->first_free_w2)
			alloc->first_free_w2 = w2;

		/* propagate upward iff this word was fully allocated and is now
		 * not (mirrors briefs_free_block's == (1<<b2) check generalized
		 * to a multi-bit set). */
		if (before == 0 && alloc->l2[w2] != 0)
			briefs_propagate_l2_nonzero(alloc, w2);
	}

	alloc->free_count += freed;
	mutex_unlock(&alloc->lock);

	/* Same stale-buffer concern as briefs_free_block, applied to the whole
	 * freed run.  No-op for pure data-block runs (no buffer_heads); cleans
	 * any metadata aliases that happen to lie in the range.
	 */
	{
		struct briefs_sb_info *bsi = briefs_sb(alloc->sb);

		if (bsi && alloc == &bsi->alloc) {
			u64 abs_start = data_to_abs(bsi->sb, rel_start);
			u64 i;

			/*
			 * Drop Phase-2 pins on any block in this run before
			 * invalidating the aliases, mirroring the single-block path
			 * in briefs_discard_data_buffer().  Pure data runs are not
			 * pinned (Phase 2 pins deferred metadata only), so the
			 * untrack is usually a no-op; it covers a stale metadata
			 * alias that happens to lie in the range.
			 */
			for (i = 0; i < end - rel_start; i++)
				briefs_journal_untrack_bh(bsi->journal,
							  abs_start + i);
			clean_bdev_aliases(alloc->sb->s_bdev, abs_start,
					   end - rel_start);
		}
	}
}

/*
 * Unwritten-extent metadata reservation (ext4-style count-shield).
 *
 * briefs_fallocate reserves, for the unwritten blocks it creates, a worst-case
 * count of B+tree metadata blocks the eventual fragmentation of those blocks
 * could require (one extent per block -> leaves + internal nodes + spill).  The
 * reserve is held purely as a count in alloc->meta_shield, NOT as allocated
 * bitmap bits, so a fs later filled to 100% stops at free_count == meta_shield,
 * leaving the shielded blocks free for the metadata allocations the splits need
 * (briefs_alloc_block_meta bypasses the shield).  Reserved blocks are marked
 * allocated only when they become referenced B+tree nodes, so fsck never sees
 * allocated-but-unreferenced blocks (crossref.go's leaked-block check).
 *
 * Per-inode state (in-memory only): unwritten_res_blocks counts the unwritten
 * data blocks the reserve covers; meta_reserve is the count currently held in
 * the global shield for this inode.  Invariant: meta_shield == sum over inodes
 * of meta_reserve, and meta_reserve == briefs_meta_reserve_size(unwritten_res_blocks).
 * All three fields are protected by alloc->lock; raise/release/drop take it
 * internally.  raise is called from fallocate (no extent_lock held); release
 * from the conversion paths (extent_lock held -> alloc->lock, established order);
 * drop from evict/full-free (extent_lock held -> alloc->lock).
 */

/* Worst-case B+tree metadata blocks for @n unwritten data blocks: one extent
 * per block (every block written individually with gaps).  Over-reserves for
 * coarser write patterns; the surplus returns as the unwritten region converts.
 * +1 is safety slop. */
u64 briefs_meta_reserve_size(u64 n)
{
	u64 leaves, internals;

	if (n == 0)
		return 0;
	leaves = div_u64(n + BRIEFS_BTREE_LEAF_FANOUT - 1, BRIEFS_BTREE_LEAF_FANOUT);
	internals = div_u64(leaves + BRIEFS_BTREE_IDX_KEYS - 1, BRIEFS_BTREE_IDX_KEYS);
	return leaves + internals + 1;
}

/* Add @u_new unwritten blocks to @inode's reservation and raise the shield to
 * the new worst case.  No-op for @u_new == 0 (e.g. re-fallocate over already-
 * unwritten blocks).  Caller need not hold a lock. */
void briefs_raise_unwritten_reserve(struct inode *inode, u64 u_new)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_sb_info *bsi = briefs_sb(inode->i_sb);
	u64 new_r, delta;

	if (u_new == 0)
		return;
	mutex_lock(&bsi->alloc.lock);
	binfo->unwritten_res_blocks += u_new;
	new_r = briefs_meta_reserve_size(binfo->unwritten_res_blocks);
	delta = new_r - binfo->meta_reserve;	/* >= 0: reserve only grows here */
	bsi->alloc.meta_shield += delta;
	binfo->meta_reserve = new_r;
	mutex_unlock(&bsi->alloc.lock);
}

/* Account for @L blocks of @inode's unwritten region having been converted to
 * written: shrink the reservation to the new worst case and return the surplus
 * shield to the data pool.  @L is clamped to the tracked count so stale tracking
 * (e.g. after a punch that did not adjust the count) can never underflow. */
void briefs_release_unwritten_reserve(struct inode *inode, u64 L)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_sb_info *bsi = briefs_sb(inode->i_sb);
	u64 new_r, delta;

	if (L == 0 || binfo->meta_reserve == 0)
		return;
	mutex_lock(&bsi->alloc.lock);
	if (L > binfo->unwritten_res_blocks)
		L = binfo->unwritten_res_blocks;
	binfo->unwritten_res_blocks -= L;
	new_r = briefs_meta_reserve_size(binfo->unwritten_res_blocks);
	delta = binfo->meta_reserve - new_r;	/* >= 0: reserve only shrinks */
	bsi->alloc.meta_shield -= delta;
	binfo->meta_reserve = new_r;
	mutex_unlock(&bsi->alloc.lock);
}

/* Drop the entire reservation (evict / full extent free).  Caller need not hold
 * a lock. */
void briefs_drop_unwritten_reserve(struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_sb_info *bsi = briefs_sb(inode->i_sb);

	if (binfo->meta_reserve == 0)
		return;
	mutex_lock(&bsi->alloc.lock);
	bsi->alloc.meta_shield -= binfo->meta_reserve;
	binfo->meta_reserve = 0;
	binfo->unwritten_res_blocks = 0;
	mutex_unlock(&bsi->alloc.lock);
}

/*
 * Compute the on-disk block offset for a given level's nth block.
 */
static u64 alloc_level_block_offset(struct briefs_alloc *alloc, u64 words_per_block,
                                     u64 l0_blocks, u64 l1_blocks, int level, u64 block_idx)
{
	if (level == 0)
		return alloc->alloc_pool_start + 1 + block_idx;
	if (level == 1)
		return alloc->alloc_pool_start + 1 + l0_blocks + block_idx;
	return alloc->alloc_pool_start + 1 + l0_blocks + l1_blocks + block_idx;
}

/*
 * Sync one level of the in-memory bitmap pyramid back to disk.
 * array: level array to sync
 * words: number of u64 words in this level
 * level: 0, 1, or 2
 * Returns 0 on success, -EIO if a block read fails.
 */
static int briefs_alloc_sync_level(struct briefs_alloc *alloc, u64 *array,
                                    u64 words, int level,
                                    u64 words_per_block,
                                    u64 l0_blocks, u64 l1_blocks,
                                    struct briefs_meta_batch *mb)
{
	u64 level_blocks = (words + words_per_block - 1) / words_per_block;
	u64 i, j;

	for (i = 0; i < level_blocks; i++) {
		struct buffer_head *bh;
		u64 offset = alloc_level_block_offset(alloc, words_per_block, l0_blocks, l1_blocks, level, i);
		u64 start = i * words_per_block;
		u64 n = min_t(u64, words - start, words_per_block);
		bool dirty = false;

		bh = sb_bread(alloc->sb, offset);
		if (!bh) {
			pr_err("briefs: failed to read L%d block %llu during sync\n",
			       level, offset);
			return -EIO;
		}

		for (j = 0; j < n; j++) {
			__le64 *disk_word = (__le64 *)bh->b_data + j;
			__u64 cur = le64_to_cpu(*disk_word);

			if (cur != array[start + j]) {
				*disk_word = cpu_to_le64(array[start + j]);
				dirty = true;
			}
		}

		if (dirty) {
			/* Mark dirty and hand the reference to the batch,
			 * which submits without waiting so all changed
			 * bitmap blocks across the three levels write back
			 * in ~1 round trip instead of one each (the old
			 * per-block briefs_sync_write_buffer serial round
			 * trips dominated checkpoint cost).  The caller
			 * waits the batch before the header sync, so the
			 * on-disk ordering (bitmap before free_count) is
			 * preserved.
			 */
			mark_buffer_dirty(bh);
			briefs_meta_batch_add(mb, bh);
		} else {
			brelse(bh);
		}
	}
	return 0;
}

/*
 * Sync only the L2 blocks containing words the dirty-word map says changed
 * since the last successful sync (briefs_mark_l2_dirty).  Equivalent to
 * briefs_alloc_sync_level(level=2) -- the same words end up on disk -- minus
 * the per-checkpoint re-read of every clean bitmap block, which on a
 * mostly-free device is hundreds of block reads for a handful of changes.
 * Dirty bits are cleared as their words are copied into the block buffer;
 * if the batch write fails, briefs_alloc_sync re-marks the whole map so no
 * change is lost to a later "clean" sync.
 */
static int briefs_alloc_sync_level2_dirty(struct briefs_alloc *alloc,
					   u64 words_per_block,
					   u64 l0_blocks, u64 l1_blocks,
					   struct briefs_meta_batch *mb)
{
	u64 l2_blocks = (alloc->l2_words + words_per_block - 1) / words_per_block;
	unsigned long *block_dirty;
	u64 i, blk;
	int ret = 0;

	block_dirty = bitmap_zalloc(l2_blocks, GFP_KERNEL);
	if (!block_dirty)
		/* No scratch: fall back to the full scan (correct, slower). */
		return briefs_alloc_sync_level(alloc, alloc->l2, alloc->l2_words,
					       2, words_per_block, l0_blocks,
					       l1_blocks, mb);

	/* Fold the per-word dirty map into a per-block map. */
	for (i = 0; i < alloc->l2_dirty_words; i++) {
		u64 wm = alloc->l2_dirty[i];

		while (wm) {
			u64 w2 = i * 64 + __builtin_ctzll(wm);

			wm &= wm - 1;
			if (w2 < alloc->l2_words)
				set_bit(w2 / words_per_block, block_dirty);
		}
	}

	for_each_set_bit(blk, block_dirty, l2_blocks) {
		u64 first_word = blk * words_per_block;
		u64 n = min_t(u64, alloc->l2_words - first_word, words_per_block);
		struct buffer_head *bh;
		bool dirty = false;
		u64 j, offset;

		offset = alloc_level_block_offset(alloc, words_per_block,
						  l0_blocks, l1_blocks, 2,
						  blk);
		bh = sb_bread(alloc->sb, offset);
		if (!bh) {
			pr_err("briefs: failed to read L2 block %llu during sync\n",
			       offset);
			ret = -EIO;
			break;
		}

		for (j = 0; j < n; j++) {
			u64 w2 = first_word + j;
			u64 dw = alloc->l2_dirty[w2 >> 6];

			if (!(dw & (1ULL << (w2 & 63))))
				continue;
			((__le64 *)bh->b_data)[j] =
				cpu_to_le64(alloc->l2[w2]);
			alloc->l2_dirty[w2 >> 6] &= ~(1ULL << (w2 & 63));
			dirty = true;
		}

		if (dirty) {
			mark_buffer_dirty(bh);
			briefs_meta_batch_add(mb, bh);
		} else {
			brelse(bh);
		}
	}

	bitmap_free(block_dirty);
	return ret;
}

/*
 * Sync the in-memory bitmap back to disk.
 * Only writes blocks that have changed.
 */
int briefs_alloc_sync(struct briefs_alloc *alloc)
{
	u64 words_per_block;
	u64 l0_blocks, l1_blocks, l2_blocks;
	int ret;
	struct briefs_meta_batch mb;

	if (!alloc || !alloc->sb || !alloc->l0)
		return -EINVAL;
	mutex_lock(&alloc->lock);

	words_per_block = alloc->sb->s_blocksize / sizeof(u64);
	l0_blocks = (alloc->l0_words + words_per_block - 1) / words_per_block;
	l1_blocks = (alloc->l1_words + words_per_block - 1) / words_per_block;
	l2_blocks = (alloc->l2_words + words_per_block - 1) / words_per_block;

	pr_debug("briefs: syncing allocator: %llu+%llu+%llu blocks\n",
		l0_blocks, l1_blocks, l2_blocks);

	/* Sync levels 0-2 into one batched window (the level loop adds
	 * changed blocks without waiting; briefs_meta_batch_wait below drains
	 * them all, so the per-changed-block serial device round trips of the
	 * old per-block briefs_sync_write_buffer collapse into ~1).  The wait
	 * runs on every path so no buffer reference is leaked when a level
	 * loop fails mid-way.
	 */
	briefs_meta_batch_init(&mb, alloc->sb, "alloc bitmap sync");
	ret = briefs_alloc_sync_level(alloc, alloc->l0, alloc->l0_words, 0,
	                               words_per_block, l0_blocks, l1_blocks,
	                               &mb);
	if (!ret)
		ret = briefs_alloc_sync_level(alloc, alloc->l1, alloc->l1_words, 1,
		                               words_per_block, l0_blocks, l1_blocks,
		                               &mb);
	if (!ret) {
		/* Level 2 syncs only blocks with dirty words (see
		 * briefs_alloc_sync_level2_dirty); without the map fall back
		 * to the full compare-everything scan.
		 */
		if (alloc->l2_dirty)
			ret = briefs_alloc_sync_level2_dirty(alloc,
							     words_per_block,
							     l0_blocks, l1_blocks,
							     &mb);
		else
			ret = briefs_alloc_sync_level(alloc, alloc->l2,
						       alloc->l2_words, 2,
						       words_per_block, l0_blocks,
						       l1_blocks, &mb);
	}
	if (briefs_meta_batch_wait(&mb))
		ret = ret ?: -EIO;
	if (ret) {
		/* A failed sync may have cleared dirty bits for words staged
		 * into buffers whose write then failed; re-mark everything so
		 * the next sync resubmits them rather than trusting a
		 * "clean" map.
		 */
		if (alloc->l2_dirty)
			memset(alloc->l2_dirty, 0xff,
			       alloc->l2_dirty_words * sizeof(u64));
		mutex_unlock(&alloc->lock);
		return ret;
	}

	/* Update the header block's free_count */
	{
		struct buffer_head *bh = sb_bread(alloc->sb, alloc->alloc_pool_start);
		int err;
		if (bh) {
			struct alloc_pool_header *hdr = (struct alloc_pool_header *)bh->b_data;
			hdr->free_count = cpu_to_le64(alloc->free_count);
			err = briefs_sync_write_buffer(bh, alloc->sb,
						       "alloc header sync");
			brelse(bh);
			if (err) {
				mutex_unlock(&alloc->lock);
				return err;
			}
		}
	}

	pr_debug("briefs: allocator sync complete\n");
	mutex_unlock(&alloc->lock);
	return 0;
}

/*
 * Recompute L1/L0 summary levels and free_count from the L2 leaf bitmap.
 * Used after journal replay to ensure allocator headers are consistent with
 * the replayed leaf bitmap state.
 */
void briefs_alloc_recompute_summaries(struct briefs_alloc *alloc)
{
	u64 i;
	u64 l2_valid_bits;

	mutex_lock(&alloc->lock);
	if (!alloc || !alloc->l0 || !alloc->l1 || !alloc->l2) {
		mutex_unlock(&alloc->lock);
		return;
	}

	/*
	 * The caller treats the in-memory state as authoritative and the
	 * on-disk bitmap as arbitrary (journal replay applied records through
	 * the marking APIs, but the sentinel and trailing-mask edits below
	 * touch L2 words directly).  Mark every word dirty so the sync that
	 * follows rewrites the whole bitmap instead of trusting a clean map.
	 */
	if (alloc->l2_dirty)
		memset(alloc->l2_dirty, 0xff,
		       alloc->l2_dirty_words * sizeof(u64));

	/* Clear summary levels; they will be rebuilt from L2. */
	memset(alloc->l0, 0, alloc->l0_words * sizeof(u64));
	memset(alloc->l1, 0, alloc->l1_words * sizeof(u64));

	/*
	 * Mask trailing bits in the last L2 word that are beyond block_count.
	 * These bits are outside the tracked range and must not be counted.
	 */
	l2_valid_bits = alloc->block_count % 64;
	if (l2_valid_bits == 0)
		l2_valid_bits = 64;
	if (alloc->l2_words > 0) {
		u64 mask = (l2_valid_bits == 64) ? ~0ULL : ((1ULL << l2_valid_bits) - 1);
		alloc->l2[alloc->l2_words - 1] &= mask;
	}

	/*
	 * Block 0 is the API's ENOSPC sentinel; it must never be considered
	 * free even if the on-disk bitmap (or a freshly formatted filesystem)
	 * leaves L2 bit 0 set.  Reserve it now and skip it when counting.
	 */
	if (alloc->l2_words > 0 && (alloc->l2[0] & 1ULL)) {
		alloc->l2[0] &= ~1ULL;
		if (alloc->l2[0] == 0)
			briefs_propagate_l2_zero(alloc, 0);
	}

	alloc->free_count = 0;

	/* Rebuild L1/L0 and count free bits. */
	for (i = 0; i < alloc->l2_words; i++) {
		u64 word = alloc->l2[i];
		u64 l1_idx;

		alloc->free_count += hweight64(word);

		if (word == 0)
			continue;

		l1_idx = i / 64;
		if (l1_idx < alloc->l1_words)
			alloc->l1[l1_idx] |= (1ULL << (i % 64));
	}

	/* Rebuild L0 from L1. */
	for (i = 0; i < alloc->l1_words; i++) {
		u64 l0_idx;

		if (alloc->l1[i] == 0)
			continue;

		l0_idx = i / 64;
		if (l0_idx < alloc->l0_words)
			alloc->l0[l0_idx] |= (1ULL << (i % 64));
	}

	pr_debug("briefs: allocator recomputed: %llu free blocks\n", alloc->free_count);
	mutex_unlock(&alloc->lock);
}

/*
 * Cleanup allocator - free vmalloc'd arrays.
 *
 * Note: We validate pointers with is_vmalloc_addr() before vfree() because
 * in error paths or memory corruption scenarios, the pointers may contain
 * garbage values. vfree() on invalid addresses triggers kernel warnings.
 */
void briefs_alloc_cleanup(struct briefs_alloc *alloc)
{
	if (!alloc)
		return;

	if (alloc->l0 && is_vmalloc_addr(alloc->l0))
		vfree(alloc->l0);
	if (alloc->l1 && is_vmalloc_addr(alloc->l1))
		vfree(alloc->l1);
	if (alloc->l2 && is_vmalloc_addr(alloc->l2))
		vfree(alloc->l2);
	if (alloc->l2_dirty)
		kvfree(alloc->l2_dirty);
	alloc->l0 = NULL;
	alloc->l1 = NULL;
	alloc->l2 = NULL;
	alloc->l2_dirty = NULL;
	alloc->l2_dirty_words = 0;
	alloc->l0_words = 0;
	alloc->l1_words = 0;
	alloc->l2_words = 0;
	alloc->block_count = 0;
	alloc->free_count = 0;
}
