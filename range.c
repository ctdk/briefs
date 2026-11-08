// SPDX-License-Identifier: GPL-2.0-only OR MIT

/* Briefs file-range operations: punch, zero, collapse/insert, fallocate. */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/falloc.h>
#include <linux/slab.h>
#include <linux/sched/signal.h>
#include <linux/buffer_head.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/string.h>
#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"
#include "briefs_debug.h"
#include "briefs_iomap.h"

/*
 * briefs_zero_eof_tail - zero [eof, block_end) of the block containing @eof.
 *
 * Called when i_size is about to grow past a mid-block EOF (truncate-up, or a
 * write that jumps past EOF).  The tail [eof, block_end) is beyond the file's
 * valid data but inside the EOF block, which may carry mmap pollution (fsx -e
 * pollute_eofpage writes the fsx pattern into the page tail beyond EOF) or
 * stale data left over from a prior, smaller i_size.  Left unzeroed, that tail
 * leaks as valid data once i_size later grows past the block (generic/363: fsx
 * READ BAD DATA at the old EOF).
 *
 * Zero the pagecache folio's tail directly and leave it dirty; iomap writeback
 * (briefs_iomap_writepages -> briefs_writeback_ops) allocates the block, if not
 * already mapped, and persists the zeroed folio.  Assumes bs == PAGE_SIZE
 * (BrieFS 4K blocks on 4K pages); a cached folio is always uptodate.
 */
void briefs_zero_eof_tail(struct address_space *mapping, loff_t eof)
{
	unsigned int bs = i_blocksize(mapping->host);
	struct folio *folio;
	unsigned int off;

	if ((eof & (bs - 1)) == 0)
		return;		/* block-aligned EOF: no tail to zero */

	folio = __filemap_get_folio(mapping, eof >> PAGE_SHIFT, FGP_LOCK, GFP_NOFS);
	if (IS_ERR_OR_NULL(folio))
		return;		/* not cached: nothing dirty to persist.
				 * __filemap_get_folio returns ERR_PTR(-ENOENT), not
				 * NULL, when FGP_LOCK is set and the folio is absent. */
	if (folio_test_uptodate(folio)) {
		off = eof & (bs - 1);
		folio_zero_segment(folio, off, folio_size(folio));
		folio_mark_dirty(folio);
	}
	folio_unlock(folio);
	folio_put(folio);
}

/*
 * briefs_inline_zero - zero a byte range inside an inline-data inode's inline
 * area, clamped to the current size.
 */
void briefs_inline_zero(struct briefs_inode_info *binfo, loff_t from,
			loff_t to)
{
	struct inode *inode = &binfo->vfs_inode;

	from = max_t(loff_t, from, 0);
	to = min_t(loff_t, to, inode->i_size);
	if (from < to)
		memset(binfo->disk_inode.inline_data + from, 0, to - from);
}

/*
 * briefs_inline_set_size - resize an inline-data inode in place.
 *
 * Zeroes the bytes between the old and new size when shrinking, and, with
 * @zero_grow, when growing.  A size of 0 clears the inline-data flag and the
 * whole area.  Sets filesize/i_size and i_blocks (always 0 while inline).
 * The caller owns extent_lock and the write_begin/write_end pair.
 */
void briefs_inline_set_size(struct briefs_inode_info *binfo,
			     loff_t new_size, bool zero_grow)
{
	struct inode *inode = &binfo->vfs_inode;

	if (new_size < inode->i_size) {
		memset(binfo->disk_inode.inline_data + new_size, 0,
		       inode->i_size - new_size);
	} else if (new_size > inode->i_size && zero_grow) {
		memset(binfo->disk_inode.inline_data + inode->i_size, 0,
		       new_size - inode->i_size);
	}

	if (new_size == 0) {
		binfo->disk_inode.flags &= ~InodeFlagInlineData;
		memset(binfo->disk_inode.inline_data, 0,
		       sizeof(binfo->disk_inode.inline_data));
	}

	binfo->disk_inode.filesize = new_size;
	inode->i_size = new_size;
	inode->i_blocks = 0;
}

/*
 * briefs_block_mapped - return true if logical block @iblock already has a
 * physical mapping in the inode's extent index. O(log E) tree lookup (or inline
 * scan for inline-only inodes). Runs under fallocate's inode_lock but NOT
 * extent_lock, so trust_verified=false: the dispatcher takes extent_lock
 * shared around the whole descent and still verifies CRCs. A torn node can
 * no longer be observed; -EIO here means genuine on-disk corruption, which
 * surfaces as "not mapped" — conservative (fallocate may re-zero an
 * already-mapped block — harmless) rather than a false positive.
 */
static bool briefs_block_mapped(struct inode *inode, u64 iblock)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_extent ext;

	return briefs_inode_lookup_iblock(inode->i_sb, binfo, iblock, &ext,
					   false) == 0;
}

/*
 * briefs_zero_block_range - zero bytes [start, end) inside the physical data
 * block at @abs_block.  Used by punch-hole to zero the portion of a
 * partially-holed block that remains allocated.
 *
 * The zeroing goes through the block device with a synchronous READ + zero +
 * WRITE bio and never touches the bdev buffer cache.  This matters under the
 * iomap data path: file data lives in the inode page cache and direct-I/O
 * writes reach the disk via bios that bypass the buffer cache.  A data block
 * once sb_bread'd (by an earlier punch, or by the buffer_head fallback path)
 * stays cached in the bdev buffer cache with possibly-stale content; a later
 * DIO write to the reused block changes the disk under that cached buffer, so a
 * subsequent sb_bread here would hand back the stale buffer and
 * sync_dirty_buffer would write it back, clobbering the DIO-written data
 * (generic/091 and the rest of the fsx direct-I/O group).  Using our own bio
 * reads the current on-disk contents and writes the zeroed range back directly,
 * keeping data blocks out of the buffer cache entirely.
 *
 * The caller (punch-hole) is responsible for page-cache invalidation of the
 * logical range; this helper only touches the disk, mirroring the sb_bread
 * variant it replaces.
 *
 * The write-back bio is a plain REQ_OP_WRITE.  It needs no explicit
 * pre-flush or FUA for crash-replay ordering (generic/455): every
 * dm-log-writes carrier on this device is a flush BrieFS issued through
 * briefs_order_flush(), and those are serialized so their completions
 * cannot invert, which makes the log order of same-sector writes equal
 * their completion order.  Durability is also covered: the punch's own
 * journal records are only durable once briefs_journal_sync() commits
 * them, and that path's flush settles this image at the same time, so a
 * crash either loses both (replay reconstructs the pre-punch state) or
 * keeps both.
 */
static int briefs_zero_block_range(struct super_block *sb, u64 abs_block,
				   u32 start, u32 end)
{
	struct block_device *bdev = sb->s_bdev;
	u32 blocksize = sb->s_blocksize;
	sector_t sector = abs_block << (sb->s_blocksize_bits - SECTOR_SHIFT);
	struct page *page;
	struct bio *bio;
	int ret;

	if (start >= end)
		return 0;
	if (end > blocksize)
		return -EINVAL;

	page = alloc_page(GFP_NOFS);
	if (!page)
		return -ENOMEM;

	/* Read the current block contents fresh from disk. */
	bio = bio_alloc(bdev, 1, REQ_OP_READ, GFP_NOFS);
	if (!bio) {
		ret = -ENOMEM;
		goto out_page;
	}
	bio->bi_iter.bi_sector = sector;
	__bio_add_page(bio, page, blocksize, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	if (ret)
		goto out_page;

	/* Zero the requested sub-range and write the whole block back. */
	memset(page_address(page) + start, 0, end - start);

	bio = bio_alloc(bdev, 1, REQ_OP_WRITE, GFP_NOFS);
	if (!bio) {
		ret = -ENOMEM;
		goto out_page;
	}
	bio->bi_iter.bi_sector = sector;
	__bio_add_page(bio, page, blocksize, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);

out_page:
	put_page(page);
	return ret;
}

/*
 * briefs_zero_abs_unlocked - zero a sub-range of an absolute data block,
 * dropping extent_lock around the synchronous I/O.
 *
 * Caller holds extent_lock on entry and on return.  Punch must not hold it
 * across submit_bio_wait, or a concurrent punch waits on the lock while this
 * I/O blocks.
 */
static int briefs_zero_abs_unlocked(struct inode *inode,
				    struct briefs_inode_info *binfo,
				    u64 abs_block, u64 lblock,
				    u32 offset, u32 len)
{
	loff_t from = lblock << BRIEFS_BLOCK_SHIFT;
	int ret;

	up_write(&binfo->extent_lock);
	/*
	 * Make the on-disk image of this block authoritative before the
	 * read-modify-write below reads it.  The RMW zeroes whatever the disk
	 * holds, so a dirty folio for this block (buffered write not yet
	 * written back, or its writeback in flight) is newer than the disk:
	 * without this flush the RMW reads the stale pre-write image, zeroes
	 * it, and writes it back over the newer data -- invisible to buffered
	 * reads (they come from the folio) but the crash image is corrupt and
	 * journal replay reads the clobbered block (generic/455 md5 mismatch:
	 * the zero image lands in the log AFTER the data write it destroyed).
	 * The writeback goes through the iomap path, which reads the extent
	 * tree under extent_lock shared -- we are NOT holding it here.
	 */
	filemap_write_and_wait_range(inode->i_mapping, from,
				     from + BRIEFS_BLOCK_SIZE - 1);
	ret = briefs_zero_block_range(inode->i_sb, abs_block, offset, len);
	down_write(&binfo->extent_lock);
	return ret;
}

/*
 * briefs_zero_iblock_range - zero a sub-range of logical block @iblock.
 *
 * Looks the block up in the extent index (caller holds extent_lock) and
 * returns 0 whether it was mapped and zeroed or was already a hole; other
 * errors propagate.  The synchronous zero runs with extent_lock dropped.
 */
static int briefs_zero_iblock_range(struct inode *inode,
				    struct briefs_inode_info *binfo,
				    u64 iblock, u32 offset, u32 len)
{
	struct briefs_extent pext;
	int ret;

	u64 abs;

	ret = briefs_inode_lookup_iblock(inode->i_sb, binfo, iblock, &pext,
					 true);
	if (ret == -ENOENT)
		return 0;	/* hole: nothing to zero */
	if (ret)
		return ret;

	/* Never zero absolute block 0 (the superblock).  A valid data extent
	 * never computes to it, so a zero result means a corrupt index entry;
	 * skip the zeroing instead, as the master punch sites' ab != 0 guard
	 * did.
	 */
	abs = pext.phys + (iblock - pext.offset);
	if (abs == 0)
		return 0;
	return briefs_zero_abs_unlocked(inode, binfo, abs, iblock, offset, len);
}

/*
 * briefs_punch_clip - clip @ext to [start_blk, end_blk) and trim the
 * block-aligned interior.
 *
 * Returns false when @ext does not overlap the punch.  Otherwise *@free_start
 * and *@free_end bound the fully-punched interior: partially-punched boundary
 * blocks are left allocated (they are zeroed separately), so the range may be
 * empty when only boundary bytes are touched.  Shared by the build pass and
 * the free pass so both agree on what was removed.
 */
static bool briefs_punch_clip(const struct briefs_extent *ext, u64 start_blk,
			      u64 end_blk, bool need_partial_start,
			      bool need_partial_end, u64 *free_start,
			      u64 *free_end)
{
	u64 ext_end = ext->offset + ext->len;

	if (ext_end <= start_blk || ext->offset >= end_blk)
		return false;

	*free_start = max(ext->offset, start_blk);
	*free_end = min(ext_end, end_blk);

	if (need_partial_start && *free_start == start_blk &&
	    *free_start < *free_end)
		(*free_start)++;

	if (need_partial_end && *free_end == end_blk &&
	    *free_start < *free_end)
		(*free_end)--;

	return true;
}

/*
 * briefs_do_punch_hole - create a hole in a regular file.
 *
 * Caller must hold inode_lock.  The file size must not change.
 */
static long briefs_do_punch_hole(struct file *file, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	struct briefs_inode_info *binfo = briefs_i(inode);
	loff_t end = offset + len;
	u64 start_blk = offset >> BRIEFS_BLOCK_SHIFT;
	u64 end_blk = (end + BRIEFS_BLOCK_SIZE - 1) >> BRIEFS_BLOCK_SHIFT;
	struct briefs_extent *old_exts = NULL;
	struct briefs_extent *new_exts = NULL;
	int old_count, new_count = 0;
	bool changed = false;
	bool need_partial_start, need_partial_end;
	bool same_boundary_block;
	u32 partial_start_off, partial_end_off;
	int ret = 0;
	int i;
	u64 blocks_freed = 0;

	need_partial_start = (offset & (BRIEFS_BLOCK_SIZE - 1)) != 0;
	need_partial_end = (end & (BRIEFS_BLOCK_SIZE - 1)) != 0;
	partial_start_off = offset & (BRIEFS_BLOCK_SIZE - 1);
	partial_end_off = end & (BRIEFS_BLOCK_SIZE - 1);
	/*
	 * Single-block punch: both the start and end of the punch land inside
	 * the same block (start_blk == end_blk - 1, both ends partial).  In that
	 * case the boundary block is one and the same, so the punched portion is
	 * the sub-range [partial_start_off, partial_end_off) -- NOT the union of
	 * [partial_start_off, BLOCK_SIZE) and [0, partial_end_off), which would
	 * cover the whole block.  Zeroing the whole block here would destroy the
	 * data outside the (small) punched range; the page cache masks this at
	 * runtime, but after a crash/replay (page cache gone) the block reads back
	 * as all-zero -- generic/059.  Handle this case with a single surgical
	 * zero of [partial_start_off, partial_end_off).
	 */
	same_boundary_block = need_partial_start && need_partial_end &&
			      (start_blk == end_blk - 1);

	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		loff_t punch_start = max_t(loff_t, offset, 0);
		loff_t punch_end = min_t(loff_t, end, inode->i_size);


		if (punch_start < punch_end) {
			briefs_inline_zero(binfo, punch_start, punch_end);
			changed = true;
		}

		if (changed) {
			briefs_touch_inode(inode, &binfo->disk_inode, true);
			briefs_persist_and_journal_inode_warn(inode->i_sb, inode,
					&binfo->disk_inode);
		}
		goto out_update;
	}

	/* With delayed allocation (#6), freshly-written blocks may still be
	 * BH_Delay in the page cache and not yet present in the extent list.
	 * Punch consults the extent list to decide what to free/zero, so a
	 * delayed block in the punch range would be missed -- the hole would
	 * never be zeroed and its (still-dirty) page would be written back
	 * later with the original data, leaking it past the punch.  ext4 solves
	 * this by writing the range back first to convert delalloc to real
	 * extents; do the same.  inode_lock is held, which is fine: writeback
	 * takes only the allocator spinlock and extent_seq, not inode_lock.
	 */
	ret = filemap_write_and_wait_range(inode->i_mapping, offset, end - 1);
	if (ret)
		goto out_free;

	if (binfo->disk_inode.num_extents_total > INT_MAX / 2) {
		ret = -ENOMEM;
		goto out_free;
	}

	/*
	 * Collect+rebuild punch stand-in (formalized as delete_range + insert
	 * remainders in P4). fallocate holds inode_lock but NOT extent_lock, so
	 * take extent_lock around the collect+rebuild+free to serialize against
	 * concurrent get_block inserters. The writeback flush above ran before
	 * the lock (writeback calls get_block, which takes extent_lock -> would
	 * self-deadlock if we held it here).
	 */
	down_write(&binfo->extent_lock);

	if (binfo->disk_inode.flags & InodeFlagIndexed) {
		/*
		 * Tree-backed punch: delete the fully-punched interior blocks
		 * via briefs_btree_delete_range, then zero the partially-punched
		 * boundary blocks (which remain allocated as left/right
		 * straddlers). No collect+rebuild, no full tree teardown.
		 *
		 * The interior range is [start_blk, end_blk) with the boundary
		 * blocks excluded when the punch is not block-aligned: a partial
		 * start block (start_blk) and/or partial end block (end_blk-1)
		 * stay allocated and are zeroed in their punched portion only.
		 */
		u64 del_start = start_blk + (need_partial_start ? 1 : 0);
		u64 del_end = end_blk - (need_partial_end ? 1 : 0);
		u64 total_before = binfo->disk_inode.num_extents_total;


		if (total_before != 0) {
			bool del_modified = false;

			if (del_start < del_end) {
				ret = briefs_btree_delete_range(inode->i_sb,
								&binfo->disk_inode,
								del_start, del_end,
								&del_modified,
								&blocks_freed);
				if (ret)
					goto out_unlock;
			}

			/*
			 * Zero the partially-punched boundary blocks. They remain
			 * allocated (delete_range kept them as straddlers), so look
			 * them up and zero the punched portion. -ENOENT means the
			 * boundary was already a hole: nothing to zero.
			 *
			 * CRITICAL: We must NOT do synchronous I/O (briefs_zero_block_range
			 * does submit_bio_wait) while holding extent_lock, or concurrent
			 * punch operations will deadlock waiting for the lock while I/O
			 * blocks. Release the lock, do the I/O, then re-acquire and verify.
			 */
			if (same_boundary_block) {
				ret = briefs_zero_iblock_range(inode, binfo,
							       start_blk,
							       partial_start_off,
							       partial_end_off);
				if (ret)
					goto out_unlock;
				changed = true;
			} else {
			if (need_partial_start) {
				ret = briefs_zero_iblock_range(inode, binfo,
							       start_blk,
							       partial_start_off,
							       BRIEFS_BLOCK_SIZE);
				if (ret)
					goto out_unlock;
				changed = true;
			}
			if (need_partial_end) {
				ret = briefs_zero_iblock_range(inode, binfo,
							       end_blk - 1, 0,
							       partial_end_off);
				if (ret)
					goto out_unlock;
				changed = true;
			}
			}

			if (binfo->disk_inode.num_extents_total != total_before)
				changed = true;
			/* An extent split (interior blocks freed, a straddler
			 * kept) leaves num_extents_total unchanged, but the
			 * mapping DID change: the freed blocks are now holes and
			 * their (still-uptodate) pagecache pages hold pre-punch
			 * data. Without invalidating them, a later read returns
			 * that stale data (generic/522/616). del_modified reports
			 * the split; fold it into `changed` so both the
			 * pagecache invalidation and the mtime/ctime update run. */
			if (del_modified)
				changed = true;
		}
	} else {
	ret = briefs_collect_all_extents(inode->i_sb, &binfo->disk_inode,
					 &old_exts, &old_count);
	if (ret)
		goto out_unlock;
	if (old_count == 0)
		goto out_unlock;

	new_exts = kvmalloc_array(old_count * 2, sizeof(*new_exts), GFP_KERNEL);
	if (!new_exts) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	/*
	 * Build the new extent list and zero any partially-holed boundary
	 * blocks that remain allocated. Extents arrive already sorted by offset
	 * (the tree maintains order), so the resulting new_exts is sorted too.
	 */
	for (i = 0; i < old_count; i++) {
		struct briefs_extent ext = old_exts[i];
		u64 ext_end = ext.offset + ext.len;
		u64 free_start, free_end;

		if (!briefs_punch_clip(&ext, start_blk, end_blk,
				       need_partial_start, need_partial_end,
				       &free_start, &free_end)) {
			new_exts[new_count++] = ext;
			continue;
		}

		if (same_boundary_block) {
			/*
			 * Punch is wholly inside one block: zero only the
			 * sub-range [partial_start_off, partial_end_off), not
			 * the whole block.  See same_boundary_block comment above.
			 *
			 * CRITICAL: Release extent_lock around synchronous I/O.
			 */
			if (start_blk >= ext.offset && start_blk < ext_end) {
				ret = briefs_zero_abs_unlocked(inode, binfo,
						ext.phys + (start_blk - ext.offset),
						start_blk,
						partial_start_off,
						partial_end_off);
				if (ret)
					goto out_unlock;
				changed = true;
			}
		} else {
		if (need_partial_start && start_blk >= ext.offset &&
		    start_blk < ext_end) {
			ret = briefs_zero_abs_unlocked(inode, binfo,
					ext.phys + (start_blk - ext.offset),
					start_blk,
					partial_start_off, BRIEFS_BLOCK_SIZE);
			if (ret)
				goto out_unlock;
			changed = true;
		}

		if (need_partial_end && (end_blk - 1) >= ext.offset &&
		    (end_blk - 1) < ext_end) {
			ret = briefs_zero_abs_unlocked(inode, binfo,
					ext.phys + ((end_blk - 1) - ext.offset),
					end_blk - 1,
					0, partial_end_off);
			if (ret)
				goto out_unlock;
			changed = true;
		}
		}

		if (free_start > ext.offset) {
			struct briefs_extent left = ext;

			left.len = free_start - ext.offset;
			new_exts[new_count++] = left;
		}

		if (free_end < ext_end) {
			struct briefs_extent right = ext;

			right.offset = free_end;
			right.phys = ext.phys + (free_end - ext.offset);
			right.len = ext_end - free_end;
			new_exts[new_count++] = right;
		}

		if (free_start > ext.offset || free_end < ext_end)
			changed = true;
	}

	/*
	 * Rebuild the index from new_exts. Frees the old tree nodes, resets the
	 * inode, and re-inserts the kept extents (left/right remainders + the
	 * untouched extents). Kept extents' data blocks stay allocated and are
	 * re-referenced by the new index.
	 */
	ret = briefs_rebuild_extent_list(inode->i_sb, binfo, new_exts, new_count);
	if (ret)
		goto out_unlock;

	/*
	 * The inode now references only kept blocks.  It is safe to free the
	 * removed data blocks.  briefs_rebuild_extent_list already freed the
	 * old tree node blocks (the old chain blocks, in chain terms).
	 */
	u64 unwritten_freed = 0;
	for (i = 0; i < old_count; i++) {
		struct briefs_extent ext = old_exts[i];
		u64 free_start, free_end;

		if (!briefs_punch_clip(&ext, start_blk, end_blk,
				       need_partial_start, need_partial_end,
				       &free_start, &free_end))
			continue;

		if (free_start < free_end) {
			u64 free_phys = ext.phys + (free_start - ext.offset);
			u64 free_len = free_end - free_start;

			blocks_freed += free_len;
			if (ext.flags & BRIEFS_EXT_UNWRITTEN)
				unwritten_freed += free_len;
			briefs_journal_extent_free(bsi->journal, inode->i_ino,
						   free_start, free_phys,
						   free_len);
			briefs_free_blocks_range(bsi, free_phys, free_len);
			changed = true;
		}
	}
	/* Release the metadata reservation held for the unwritten blocks just
	 * freed.  No-op when none of the punched extents were unwritten. */
	briefs_release_unwritten_reserve(inode, unwritten_freed);
	} /* end inline-only punch */

	/* i_blocks is the sum of extent lengths in 512-byte sectors.  The punch
	 * only ever frees data blocks (never allocates), and blocks_freed is the
	 * exact count freed by the tree delete / inline rebuild above, so decrement
	 * in O(1) instead of a full O(E) briefs_compute_i_blocks walk.  A punch
	 * loop over a large file (generic/720) would otherwise be O(E^2). */
	inode->i_blocks -= blocks_freed * (BRIEFS_BLOCK_SIZE / 512);

	/*
	 * Update mtime/ctime BEFORE persisting+journaling the inode snapshot,
	 * so the journaled INODE_FULL (which is what replay restores) carries
	 * the new times.  Previously the time update ran in out_update AFTER the
	 * journal emit, so replay restored the pre-punch mtime/ctime -- and only
	 * ctime was bumped, never mtime (generic/059 "mtime did not increase").
	 * Hole punching changes both mtime and ctime.
	 */
	if (changed)
		briefs_touch_inode(inode, &binfo->disk_inode, true);

	briefs_persist_and_journal_inode_warn(inode->i_sb, inode,
			&binfo->disk_inode);

out_unlock:
	up_write(&binfo->extent_lock);

out_update:
	if (changed) {
		mark_inode_dirty(inode);
		truncate_pagecache_range(inode, offset, end - 1);
	}

out_free:
	kvfree(old_exts);
	kvfree(new_exts);
	inode_unlock(inode);
	if (ret == 0)
		ret = briefs_inode_sync(inode);
	return ret;
}

/*
 * briefs_zero_alloc_hole - allocate fresh unwritten blocks for the hole
 * [h_start, h_end) and append the resulting extent(s) to @new (advancing
 * *@n_new), recording each allocation in @allocd (advancing *@n_allocd) so
 * the caller can free them on a later failure.  *@added accumulates the
 * newly-unwritten block count for the meta_shield reserve.  Caller holds
 * extent_lock; briefs_alloc_blocks/briefs_alloc_block take alloc->lock under
 * it (the established extent_lock -> alloc->lock order).  Returns 0 or
 * -ENOSPC (the recorded allocations are the caller's to free on error).
 */
static int briefs_zero_alloc_hole(struct briefs_sb_info *bsi,
				  struct briefs_extent *new, int *n_new,
				  struct briefs_extent *allocd, int *n_allocd,
				  u64 h_start, u64 h_end, u64 *added)
{
	u64 seg = h_end - h_start;
	u64 rel, phys;
	int i;

	/* Prefer one contiguous run so rebuild can keep a single extent. */
	rel = briefs_alloc_blocks(&bsi->alloc, seg);
	if (rel != 0) {
		phys = data_to_abs(bsi->sb, rel);
		new[*n_new].offset = h_start;
		new[*n_new].phys = phys;
		new[*n_new].len = seg;
		new[*n_new].flags = BRIEFS_EXT_UNWRITTEN;
		new[*n_new].pad = 0;
		(*n_new)++;
		allocd[*n_allocd].offset = h_start;
		allocd[*n_allocd].phys = phys;
		allocd[*n_allocd].len = seg;
		(*n_allocd)++;
		*added += seg;
		return 0;
	}

	/* No contiguous run of seg fit: fall back to per-block allocation. */
	for (i = 0; i < seg; i++) {
		rel = briefs_alloc_block(&bsi->alloc);
		if (rel == 0)
			return -ENOSPC;
		phys = data_to_abs(bsi->sb, rel);
		new[*n_new].offset = h_start + i;
		new[*n_new].phys = phys;
		new[*n_new].len = 1;
		new[*n_new].flags = BRIEFS_EXT_UNWRITTEN;
		new[*n_new].pad = 0;
		(*n_new)++;
		allocd[*n_allocd].offset = h_start + i;
		allocd[*n_allocd].phys = phys;
		allocd[*n_allocd].len = 1;
		(*n_allocd)++;
		(*added)++;
	}
	return 0;
}

/*
 * briefs_do_zero_range - FALLOC_FL_ZERO_RANGE.  Zero the contents of
 * [offset, offset+len), matching ext4/xfs semantics (generic/009):
 *
 *   - byte-granular pagecache zeroing over [offset, min(end, i_size)) via
 *     iomap_zero_range with the read ops.  Written blocks are zeroed in
 *     place and stay "data"; holes/unwritten already read as zero.  This
 *     alone covers partial-block ranges, which must NOT convert to unwritten
 *     (generic/009 case 17: a partial-block zero keeps the block as "data").
 *     Past-EOF blocks are never touched by this pass -- they read as zero
 *     already, and 6.17+ iomap warns about zeroing folios beyond i_size.
 *
 *   - the block-aligned middle [ceil(offset), floor(end)) is converted to
 *     UNWRITTEN extents: written blocks have their flag flipped in place
 *     (the on-disk data is masked by IOMAP_UNWRITTEN, as on ext4 -- no free
 *     or realloc), and holes are allocated as fresh unwritten blocks.  fiemap
 *     then reports the zeroed region as "unwritten", not "hole".
 *
 * The conversion reuses the collect/rebuild frame (like punch and collapse):
 * collect the sorted extent set, build a new sorted set with in-range extents
 * flipped to unwritten and hole segments allocated as unwritten, and rebuild
 * (whose insert merges adjacent unwritten extents).  The pagecache for the
 * converted middle is then dropped so reads return the unwritten zeros rather
 * than the stale on-disk data they still occupy.  The unwritten reserve
 * (meta_shield) is raised for the newly-unwritten blocks so a later
 * partial-write conversion can allocate its split metadata.
 *
 * With !KEEP_SIZE the file may be extended to end; the extension is allocated
 * unwritten and reads as zero.  The caller (briefs_fallocate) holds inode_lock
 * and file_remove_privs has already run.
 */
static long briefs_do_zero_range(struct file *file, int mode, loff_t offset,
				 loff_t len)
{
	struct inode *inode = file_inode(file);
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct super_block *sb = inode->i_sb;
	struct briefs_sb_info *bsi = sb->s_fs_info;
	loff_t end = offset + len;
	loff_t z_end;
	loff_t old_size;
	u64 s_full, e_full;
	bool grew_size = false;
	int ret;

	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		if (end <= BRIEFS_INODE_INLINE_DATA_SIZE) {
			briefs_inline_zero(binfo, offset, end);
			if (!(mode & FALLOC_FL_KEEP_SIZE) && end > inode->i_size) {
				briefs_extent_write_begin(binfo);
				briefs_inline_set_size(binfo, end, false);
				briefs_extent_write_end(binfo);
				grew_size = true;
			}
			briefs_touch_inode(inode, &binfo->disk_inode, grew_size);
			briefs_persist_and_journal_inode_warn(sb, inode,
					&binfo->disk_inode);
			mark_inode_dirty(inode);
			inode_unlock(inode);
			return briefs_inode_sync(inode);
		}
		ret = briefs_promote_inline_data(inode);
		if (ret)
			goto out;
		truncate_inode_pages(inode->i_mapping, 0);
	}

	/* Flush delalloc so iomap_zero_range sees real mappings, not BH_Delay
	 * blocks absent from the extent list (same reason as punch). */
	ret = filemap_write_and_wait_range(inode->i_mapping, offset, end - 1);
	if (ret)
		goto out;

	/* Byte-granular zero of the pagecache over the whole range.  For
	 * written blocks this zeroes and dirties the folio; for holes/unwritten
	 * it is a no-op (they already read as zero).  This covers partial-block
	 * ranges, which stay "data" (generic/009 case 17).
	 *
	 * The range is clamped to i_size, like the inline path above: blocks
	 * past EOF are hole/unwritten and already read as zero, so zeroing
	 * them is a no-op that only dirties folios which would never write
	 * back -- which 6.17+ iomap_zero_iter WARNs about (generic/083,
	 * generic/269).  Under !KEEP_SIZE the growth past the old size is
	 * served by the unwritten conversion and the old-EOF tail zeroing
	 * below, not by this pass.
	 */
	z_end = min_t(loff_t, end, inode->i_size);
	if (offset < z_end) {
		ret = briefs_compat_zero_range(inode, offset, z_end - offset,
						NULL, &briefs_iomap_ops);
		if (ret)
			goto out;
	}

	/* Convert the block-aligned middle [s_full, e_full) to unwritten
	 * extents.  Partial head/tail blocks (when offset/end are not
	 * block-aligned) are excluded: they were zeroed in the pagecache above
	 * and keep their type. */
	s_full = (offset + BRIEFS_BLOCK_SIZE - 1) >> BRIEFS_BLOCK_SHIFT;
	e_full = end >> BRIEFS_BLOCK_SHIFT;
	if (s_full < e_full) {
		struct briefs_extent *old = NULL, *new = NULL, *allocd = NULL;
		int n_ext = 0, n_new = 0, n_allocd = 0, i;
		u64 cursor, added = 0;

		down_write(&binfo->extent_lock);
		ret = briefs_collect_all_extents(sb, &binfo->disk_inode,
						 &old, &n_ext);
		if (ret) {
			up_write(&binfo->extent_lock);
			goto out;
		}
		/* Upper bound: kept/flipped extents (<= 2 each from straddle
		 * splits) plus the hole segments we allocate (<= 1 extent per
		 * block in the per-block fallback). */
		new = kvmalloc_array((n_ext * 2) + (e_full - s_full) + 2,
				     sizeof(*new), GFP_KERNEL);
		allocd = kvmalloc_array((e_full - s_full) + 1,
					sizeof(*allocd), GFP_KERNEL);
		if (!new || !allocd) {
			ret = -ENOMEM;
			goto conv_fail;
		}

		cursor = s_full;
		for (i = 0; i < n_ext; i++) {
			struct briefs_extent e = old[i];
			u64 o = e.offset, ee = o + e.len;

			/* Hole before this extent, inside [s_full, e_full):
			 * allocate unwritten.  cursor is always >= s_full, so
			 * [cursor, min(o,e_full)) lies inside the range. */
			if (o > cursor) {
				u64 he = min_t(u64, o, e_full);

				if (cursor < he) {
					ret = briefs_zero_alloc_hole(bsi, new,
								 &n_new,
								 allocd,
								 &n_allocd,
								 cursor, he,
								 &added);
					if (ret)
						goto conv_fail;
				}
			}

			if (ee <= s_full) {
				/* Entirely before the range: keep as-is. */
				new[n_new++] = e;
			} else if (o >= e_full) {
				/* Entirely after the range: keep as-is. */
				new[n_new++] = e;
			} else {
				u64 ms, me;

				/* Prefix before the range: keep as-is. */
				if (o < s_full) {
					struct briefs_extent p = e;

					p.len = s_full - o;
					new[n_new++] = p;
				}
				/* In-range portion: flip to unwritten (same
				 * phys; the data is masked by IOMAP_UNWRITTEN,
				 * as on ext4). */
				ms = max_t(u64, o, s_full);
				me = min_t(u64, ee, e_full);
				new[n_new].offset = ms;
				new[n_new].phys = e.phys + (ms - o);
				new[n_new].len = me - ms;
				new[n_new].flags = BRIEFS_EXT_UNWRITTEN;
				new[n_new].pad = 0;
				n_new++;
				if (!(e.flags & BRIEFS_EXT_UNWRITTEN))
					added += me - ms;	/* data->unwritten */
				/* (unwritten->unwritten stays counted) */

				/* Suffix after the range: keep as-is. */
				if (ee > e_full) {
					struct briefs_extent s = e;

					s.offset = e_full;
					s.phys = e.phys + (e_full - o);
					s.len = ee - e_full;
					new[n_new++] = s;
				}
			}
			cursor = max_t(u64, cursor, min_t(u64, ee, e_full));
		}
		/* Trailing hole after the last extent, inside the range. */
		if (cursor < e_full) {
			ret = briefs_zero_alloc_hole(bsi, new, &n_new, allocd,
						     &n_allocd, cursor, e_full,
						     &added);
			if (ret)
				goto conv_fail;
		}

		ret = briefs_rebuild_extent_list(sb, binfo, new, n_new);
		if (ret)
			goto conv_fail;

		briefs_raise_unwritten_reserve(inode, added);
		kvfree(new);
		kvfree(old);
		kvfree(allocd);
		up_write(&binfo->extent_lock);

		/* Drop the pagecache for the converted middle: the in-range
		 * blocks are now unwritten (read as zero), so the stale on-disk
		 * data they still occupy must not be served from the cache. */
		truncate_inode_pages_range(inode->i_mapping,
					   s_full << BRIEFS_BLOCK_SHIFT,
					   (e_full << BRIEFS_BLOCK_SHIFT) - 1);
		goto converted;

conv_fail:
		/* Free the blocks allocated this call (no rebuild ran, so the
		 * extent index is unchanged) and release everything. */
		for (i = 0; i < n_allocd; i++)
			briefs_free_blocks_range(bsi, allocd[i].phys,
						 allocd[i].len);
		kvfree(new);
		kvfree(old);
		kvfree(allocd);
		up_write(&binfo->extent_lock);
		goto out;
	}
converted:
	old_size = inode->i_size;
	if (!(mode & FALLOC_FL_KEEP_SIZE) && end > inode->i_size) {
		/* Zero the old-EOF block's tail before i_size advances past it,
		 * so a mid-block EOF (possibly mmap-polluted) does not leak as
		 * valid data (generic/363).  Skip when the EOF block was just
		 * converted to unwritten: it already reads as zero, and
		 * dirtying its folio would let writeback flip it back to "data"
		 * (breaking the unwritten layout). */
		if ((old_size & (BRIEFS_BLOCK_SIZE - 1)) &&
		    (old_size >> BRIEFS_BLOCK_SHIFT) < s_full)
			briefs_zero_eof_tail(inode->i_mapping, old_size);
		briefs_extent_write_begin(binfo);
		inode->i_size = end;
		binfo->disk_inode.filesize = end;
		briefs_extent_write_end(binfo);
		grew_size = true;
	}

	inode->i_blocks = briefs_compute_i_blocks_unlocked(sb, binfo);
	briefs_touch_inode(inode, &binfo->disk_inode, grew_size);
	briefs_persist_and_journal_inode_warn(sb, inode, &binfo->disk_inode);
	mark_inode_dirty(inode);

out:
	inode_unlock(inode);
	if (ret == 0)
		ret = briefs_inode_sync(inode);
	return ret;
}

/*
 * briefs_shift_extents - shared collect/shift/rebuild core for collapse_range
 * and insert_range.  Both rewrite the extent index by collecting the sorted
 * extent set, transforming each extent's logical offset at/after the split
 * point @S, and rebuilding via briefs_rebuild_extent_list (which frees the old
 * tree nodes and re-inserts the kept extents).  Caller holds extent_lock.
 *
 * For collapse (@dir == -1, @L == len/blk): the middle [S, S+L) is removed --
 * its data blocks are freed (and journaled) and dropped from the index; every
 * extent at/after S+L shifts down by L; extents straddling S or S+L are split.
 *
 * For insert (@dir == +1, @L == len/blk): a hole [S, S+L) is opened; every
 * extent at/after S shifts up by L; an extent straddling S is split into a
 * prefix (kept) and a shifted suffix.  No blocks are freed or allocated (the
 * gap is a plain hole, which reads as zero).
 *
 * Returns 0 or -errno.  On collapse, *@unwritten_freed accumulates the count
 * of freed unwritten blocks so the caller can release the meta_shield reserve.
 */
static int briefs_shift_extents(struct inode *inode, u64 S, u64 L, int dir,
				u64 *unwritten_freed)
{
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct super_block *sb = inode->i_sb;
	struct briefs_extent *old = NULL, *new = NULL;
	int old_n = 0, new_n = 0, i;
	int ret;

	ret = briefs_collect_all_extents(sb, &binfo->disk_inode, &old, &old_n);
	if (ret)
		return ret;
	if (old_n == 0)
		return 0;	/* nothing to shift; caller still adjusts i_size */

	new = kvmalloc_array(old_n * 2, sizeof(*new), GFP_KERNEL);
	if (!new) {
		kvfree(old);
		return -ENOMEM;
	}

	for (i = 0; i < old_n; i++) {
		struct briefs_extent e = old[i];
		u64 o = e.offset, eend = o + e.len;

		if (dir < 0) {
			/* collapse: remove [S, S+L), shift >= S+L down by L */
			if (eend <= S) {
				new[new_n++] = e;
			} else if (o >= S + L) {
				e.offset = o - L;
				new[new_n++] = e;
			} else if (o >= S && eend <= S + L) {
				/* wholly inside the removed range: free, drop */
				if (e.flags & BRIEFS_EXT_UNWRITTEN)
					*unwritten_freed += e.len;
				briefs_journal_extent_free(bsi->journal,
							   inode->i_ino, o,
							   e.phys, e.len);
				briefs_free_blocks_range(bsi, e.phys, e.len);
			} else {
				/* straddles S and/or S+L */
				u64 mid_start = max(o, S);
				u64 mid_end = min(eend, S + L);

				if (o < S) {
					struct briefs_extent left = e;

					left.len = S - o;
					new[new_n++] = left;
				}
				if (mid_start < mid_end) {
					u64 fp = e.phys + (mid_start - o);
					u64 fl = mid_end - mid_start;

					if (e.flags & BRIEFS_EXT_UNWRITTEN)
						*unwritten_freed += fl;
					briefs_journal_extent_free(bsi->journal,
								   inode->i_ino,
								   mid_start, fp, fl);
					briefs_free_blocks_range(bsi, fp, fl);
				}
				if (eend > S + L) {
					struct briefs_extent right = e;

					right.offset = S;	/* (S+L) - L */
					right.phys = e.phys + (S + L - o);
					right.len = eend - (S + L);
					new[new_n++] = right;
				}
			}
		} else {
			/* insert: open hole [S, S+L), shift >= S up by L */
			if (eend <= S) {
				new[new_n++] = e;
			} else if (o >= S) {
				e.offset = o + L;
				new[new_n++] = e;
			} else {
				/* straddles S: prefix kept, suffix shifted up */
				struct briefs_extent left = e;
				struct briefs_extent right = e;

				left.len = S - o;
				new[new_n++] = left;

				right.offset = S + L;
				right.phys = e.phys + (S - o);
				right.len = eend - S;
				new[new_n++] = right;
			}
		}
	}

	ret = briefs_rebuild_extent_list(sb, binfo, new, new_n);
	kvfree(old);
	kvfree(new);
	return ret;
}

/*
 * briefs_do_shift_range - FALLOC_FL_COLLAPSE_RANGE (@dir < 0) and
 * FALLOC_FL_INSERT_RANGE (@dir > 0).
 *
 * Collapse removes [offset, offset+len) and shifts the data after it down by
 * len (i_size -= len).  Insert opens a hole at offset and shifts the data
 * at/after it up by len (i_size += len); the hole reads as zero and no blocks
 * are allocated.
 *
 * Both require block-aligned offset/len, which the VFS does not enforce
 * (fsstress sends unaligned requests): shifting by a sub-block count would
 * corrupt the index.  Collapse must lie strictly inside EOF (offset+len <
 * i_size; reaching EOF is a truncate) or `i_size -= len` underflows -- the
 * huge size then trips pagecache_isize_extended's WARN_ON under a later
 * buffered write (generic/070).  Insert must start inside the file
 * (offset < i_size) or it would grow i_size over a range the shift never
 * touched.
 */
static long briefs_do_shift_range(struct file *file, loff_t offset, loff_t len,
				  int dir)
{
	struct inode *inode = file_inode(file);
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct super_block *sb = inode->i_sb;
	u64 S = offset >> BRIEFS_BLOCK_SHIFT;
	u64 L = len >> BRIEFS_BLOCK_SHIFT;
	u64 unwritten_freed = 0;
	int ret;

	if (!IS_ALIGNED(offset | len, BRIEFS_BLOCK_SIZE)) {
		ret = -EINVAL;
		goto out;
	}
	if (dir < 0) {
		if (offset + len >= i_size_read(inode)) {
			ret = -EINVAL;
			goto out;
		}
	} else if (offset >= i_size_read(inode)) {
		ret = -EINVAL;
		goto out;
	}

	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		ret = -EOPNOTSUPP;
		goto out;
	}

	ret = filemap_write_and_wait_range(inode->i_mapping, offset,
					   inode->i_size - 1);
	if (ret)
		goto out;

	down_write(&binfo->extent_lock);
	ret = briefs_shift_extents(inode, S, L, dir,
				   dir < 0 ? &unwritten_freed : NULL);
	if (ret) {
		up_write(&binfo->extent_lock);
		goto out;
	}
	if (dir < 0)
		briefs_release_unwritten_reserve(inode, unwritten_freed);
	up_write(&binfo->extent_lock);

	/* Pages at/after @offset now map to shifted/removed extents: drop them
	 * so reads repopulate from the new mapping. */
	truncate_inode_pages_range(inode->i_mapping, offset, (loff_t)-1);

	if (dir < 0)
		inode->i_size -= len;
	else
		inode->i_size += len;
	binfo->disk_inode.filesize = inode->i_size;
	inode->i_blocks = briefs_compute_i_blocks_unlocked(sb, binfo);
	briefs_touch_inode(inode, &binfo->disk_inode, true);
	briefs_persist_and_journal_inode_warn(sb, inode, &binfo->disk_inode);
	mark_inode_dirty(inode);

out:
	inode_unlock(inode);
	if (ret == 0)
		ret = briefs_inode_sync(inode);
	return ret;
}

/*
 * briefs_falloc_one - allocate one data block and record it as an unwritten
 * extent at logical block @iblock.  Returns 0 on success, -EEXIST if @iblock
 * is already mapped (concurrent mmap writer raced our unlocked check), or
 * another -errno.  The block is freed on every non-zero return.  Used by the
 * per-block retry path in briefs_fallocate() when a contiguous run insert
 * hit -EEXIST.  The caller holds inode_lock.
 */
static int briefs_falloc_one(struct inode *inode, struct briefs_inode_info *binfo,
			     struct briefs_sb_info *bsi, u64 iblock)
{
	struct briefs_extent ext;
	u64 rel, phys;
	int ret;

	rel = briefs_alloc_block(&bsi->alloc);
	if (rel == 0)
		return -ENOSPC;
	phys = data_to_abs(bsi->sb, rel);
	/* No zeroing: the block is recorded unwritten (reads as zero). */
	down_write(&binfo->extent_lock);
	ext.offset = iblock;
	ext.phys = phys;
	ext.len = 1;
	ext.flags = BRIEFS_EXT_UNWRITTEN;
	ret = briefs_btree_insert_locked(inode->i_sb, &binfo->disk_inode, &ext);
	up_write(&binfo->extent_lock);
	if (ret) {
		briefs_free_block(&bsi->alloc, rel);
		return ret;	/* -EEXIST or other -errno; block freed */
	}
	return 0;
}

/*
 * briefs_falloc_retry_blockwise - a contiguous-run insert hit -EEXIST because
 * a concurrent mmap writer mapped part of the run after our unlocked
 * briefs_block_mapped() check (mmap faults don't take inode_lock).  Free the
 * run and retry the slice one block at a time via briefs_falloc_one(), which
 * skips offsets that are now mapped on their own -EEXIST.  Returns the number
 * of blocks newly recorded (>= 0) or -errno.  The caller holds inode_lock.
 */
static long briefs_falloc_retry_blockwise(struct inode *inode,
					  struct briefs_inode_info *binfo,
					  struct briefs_sb_info *bsi,
					  u64 rel_run, u64 want, u64 ibase)
{
	u64 j;
	long added = 0;

	for (j = 0; j < want; j++)
		briefs_free_block(&bsi->alloc, rel_run + j);
	for (j = 0; j < want; j++) {
		int r;

		if (fatal_signal_pending(current))
			return -EINTR;
		r = briefs_falloc_one(inode, binfo, bsi, ibase + j);
		if (r == -EEXIST)
			continue;
		if (r)
			return r;
		added++;
	}
	return added;
}

/*
 * briefs_fallocate - VFS fallocate implementation.
 *
 * Supports plain pre-allocation (mode == 0), FALLOC_FL_KEEP_SIZE,
 * FALLOC_FL_PUNCH_HOLE (with KEEP_SIZE), FALLOC_FL_ZERO_RANGE,
 * FALLOC_FL_COLLAPSE_RANGE, and FALLOC_FL_INSERT_RANGE.
 */
long briefs_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	struct briefs_inode_info *binfo = briefs_i(inode);
	loff_t end;
	u64 start_blk, end_blk, blk;
	u64 run_len, rel_run, phys_run;
	u64 j;
	u64 added_unwritten = 0;	/* unwritten data blocks added this call */
	struct briefs_extent ext;
	bool changed = false;
	bool grew_size = false;
	int ret = 0;

	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE |
		     FALLOC_FL_ZERO_RANGE | FALLOC_FL_COLLAPSE_RANGE |
		     FALLOC_FL_INSERT_RANGE))
		return -EOPNOTSUPP;

	if (offset < 0 || len <= 0)
		return -EINVAL;

	end = offset + len;
	if (end > inode->i_sb->s_maxbytes)
		return -EFBIG;

	if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE))
		return -EINVAL;

	inode_lock(inode);

	/*
	 * The VFS fallocate path (vfs_fallocate) does not strip suid/sgid or
	 * clear security.capability, so -- as ext4_fallocate does -- do it
	 * here before any allocation or punch.  An unprivileged
	 * (non-CAP_FSETID) caller's fallocate/punch of a setid file must
	 * clear the setid bits (generic/683/684), and any fallocate of a
	 * file carrying capabilities must clear them regardless of caller
	 * (generic/688).  Under inode_lock, as file_remove_privs' notify_change
	 * requires.
	 */
	ret = file_remove_privs(file);
	if (ret)
		goto out_unlock;

	/*
	 * Enforce RLIMIT_FSIZE on an allocation that grows i_size.  The VFS
	 * fallocate path does not run setattr_prepare() for us, so -- as in
	 * briefs_setattr() -- the ulimit check that other filesystems get via
	 * inode_newsize_ok() is ours to do.  inode_newsize_ok() sends SIGXFSZ
	 * and returns -EFBIG when end grows beyond RLIMIT_FSIZE
	 * (generic/228: fallocate past the FSIZE ulimit must fail with "File
	 * too large").  KEEP_SIZE and PUNCH_HOLE never grow i_size, so they
	 * are exempt.  The inode is now locked, as inode_newsize_ok() requires.
	 * INSERT_RANGE grows i_size by len (a new hole is punched at @offset and
	 * the tail shifts up), so it must clear the ulimit gate for i_size+len too;
	 * ZERO_RANGE without KEEP_SIZE can grow i_size to end (handled here as the
	 * generic !KEEP_SIZE case).  COLLAPSE_RANGE only shrinks i_size.
	 *
	 * Compute the new size with an overflow-safe comparison: i_size may sit
	 * at s_maxbytes (MAX_LFS_FILESIZE), so "i_size + len" would wrap to
	 * negative in signed loff_t and slip past inode_newsize_ok()'s
	 * s_maxbytes check (generic/485: insert past the FS max must fail with
	 * "File too large", the XFS signed-overflow regression).  Test len
	 * against the headroom (s_maxbytes - i_size) instead.
	 */
	if (mode & FALLOC_FL_INSERT_RANGE) {
		if (len > inode->i_sb->s_maxbytes - inode->i_size) {
			inode_unlock(inode);
			return -EFBIG;
		}
		ret = inode_newsize_ok(inode, inode->i_size + len);
		if (ret) {
			inode_unlock(inode);
			return ret;
		}
	} else if (!(mode & FALLOC_FL_KEEP_SIZE) && end > inode->i_size) {
		ret = inode_newsize_ok(inode, end);
		if (ret) {
			inode_unlock(inode);
			return ret;
		}
	}

	/*
	 * Punch/zero/collapse/insert detach blocks from the live mapping
	 * (freeing them, zeroing them, or shifting the ranges above them)
	 * while direct-I/O write bios may still be in flight: briefs_dio_write
	 * holds inode_lock only across submission, so an async iocb's bios
	 * complete after we acquired the lock.  Without the drain, a freed
	 * block is immediately reusable and the stale bio lands on its new
	 * owner (generic/299's fallocate/truncate-vs-aio-dio corruption, where
	 * fio's own 128k write buffer was found stamped across 19 recycled
	 * blocks of a different file; the deferred generic/617 punch-under-DIO
	 * flake is plausibly the same window); collapse/insert additionally
	 * shift blocks under in-flight bios, landing writes at the wrong
	 * offsets.  Drain outstanding DIO first, as ext4's punch/zero/collapse/
	 * insert paths all do.  Plain preallocation only adds unwritten extents
	 * and disturbs nothing in flight, so it does not drain.
	 */
	if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
		    FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE))
		inode_dio_wait(inode);

	if (mode & FALLOC_FL_PUNCH_HOLE) {
		briefs_stat_inc(bsi, punch_holes);
		ret = briefs_do_punch_hole(file, offset, len);
		return ret;
	}

	if (mode & FALLOC_FL_COLLAPSE_RANGE)
		return briefs_do_shift_range(file, offset, len, -1);

	if (mode & FALLOC_FL_INSERT_RANGE)
		return briefs_do_shift_range(file, offset, len, 1);

	if (mode & FALLOC_FL_ZERO_RANGE) {
		ret = briefs_do_zero_range(file, mode, offset, len);
		return ret;
	}

	briefs_stat_inc(bsi, fallocate_calls);

	/*
	 * Inline-data files don't consume real blocks.  If the requested range
	 * fits entirely inside the inline region we only need to possibly grow
	 * i_size.  Otherwise we must promote to an extent-backed file first.
	 */
	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		if (end <= BRIEFS_INODE_INLINE_DATA_SIZE) {
			if (!(mode & FALLOC_FL_KEEP_SIZE) && end > inode->i_size) {
				briefs_extent_write_begin(binfo);
				briefs_inline_set_size(binfo, end, false);
				briefs_extent_write_end(binfo);
				changed = true;
				grew_size = true;
			}
			goto out_update;
		}

		ret = briefs_promote_inline_data(inode);
		if (ret)
			goto out_unlock;
		truncate_inode_pages(inode->i_mapping, 0);
		changed = true;
	}

	/* Flush delayed allocation in the range before consulting the extent
	 * list: briefs_block_mapped() below skips blocks already in the list,
	 * but with #6 a written-but-unsynced block is BH_Delay and not yet in
	 * the list, so without this flush fallocate would allocate a *new*
	 * physical block for it while the delayed page is still bound for a
	 * different (later) allocation -- a double-alloc / data-placement
	 * mismatch.  Write the range back first so the skip logic sees reality.
	 */
	ret = filemap_write_and_wait_range(inode->i_mapping, offset, end - 1);
	if (ret)
		goto out_unlock;

	start_blk = offset >> BRIEFS_BLOCK_SHIFT;
	end_blk = (end + BRIEFS_BLOCK_SIZE - 1) >> BRIEFS_BLOCK_SHIFT;

	/*
	 * Pre-allocate blocks for the requested range.  Skip blocks already
	 * mapped; for each maximal run of unmapped blocks, try to allocate the
	 * whole run contiguously with one briefs_alloc_blocks() call and one
	 * extent append (its merge logic handles len=k).  If no contiguous run
	 * of that length fits (or run_len == 1), fall back to per-block
	 * allocation so fragmented fallocate still succeeds and we never
	 * regress on ENOSPC.
	 *
	 * LOCK ORDER FIX (deadlock prevention): We must take extent_lock BEFORE
	 * alloc->lock to match the global lock order (extent_lock -> alloc->lock
	 * -> j->write_lock). The old code called briefs_alloc_blocks() (takes
	 * alloc->lock) then briefs_append_extent_nojournal() (takes extent_lock),
	 * inverting the order used by briefs_iomap_begin_common and
	 * briefs_btree_insert_locked. Now we take extent_lock first, do an
	 * unlocked alloc->lock section for allocation, then insert under the
	 * held extent_lock.
	 */
	blk = start_blk;
	while (blk < end_blk) {
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto falloc_loop_done;
		}
		/* Unlocked check for already-mapped blocks (fast path). */
		if (briefs_block_mapped(inode, blk)) {
			blk++;
			continue;
		}
		/*
		 * Bound the hole at @blk in O(1) via the extent tree, not by scanning
		 * every block.  briefs_block_mapped() above already proved @blk is
		 * unmapped, so the hole runs from @blk to the next mapped extent's
		 * offset (or end_blk).  The old per-block scan did one unlocked
		 * briefs_block_mapped() lookup per block -- 16M lookups for a
		 * device-sized fallocate on an empty file (generic/299).
		 */
		{
			struct briefs_extent next_ext;
			u64 hole_end;

			if (briefs_next_extent(inode->i_sb, binfo, blk,
					      &next_ext, false) == 0)
				hole_end = next_ext.offset;
			else
				hole_end = end_blk;
			if (hole_end > end_blk)
				hole_end = end_blk;
			run_len = hole_end - blk;
		}

		/*
		 * Fill the hole with unwritten extents.  Try the whole run
		 * contiguously first; if it doesn't fit (fragmentation or a
		 * near-full device), halve the request and retry so we still
		 * allocate the largest contiguous runs that fit -- a few large
		 * extents, not run_len single-block extents.  The old
		 * one-block-at-a-time fallback built run_len single-block extents:
		 * for a device-sized fallocate that was 16M alloc+insert cycles
		 * under inode_lock (~77s), stalling concurrent DIO (generic/299).
		 *
		 * Recorded BRIEFS_EXT_UNWRITTEN so the iomap read path maps it to
		 * IOMAP_UNWRITTEN and returns zeros without reading these data
		 * blocks; a later write converts just the written blocks, splitting
		 * the extent so the un-written wings stay unwritten
		 * (briefs_convert_unwritten_range).  Do NOT zero the blocks here:
		 * zeroing does a synchronous sync_dirty_buffer per block, so a
		 * large fallocate issued millions of sync writes and ran for hours
		 * (generic/103: 100 GB fill), and the loop never checked
		 * fatal_signal_pending() so SIGKILL would not land.
		 */
		{
			u64 fill = 0;

			while (fill < run_len) {
				u64 want = run_len - fill;
				int r2;

				if (fatal_signal_pending(current)) {
					ret = -EINTR;
					goto falloc_loop_done;
				}
				/*
				 * Shrink want to the largest contiguous run
				 * that fits, halving on each failure.
				 */
				rel_run = 0;
				while (want >= 1) {
					rel_run = briefs_alloc_blocks(&bsi->alloc,
								want);
					if (rel_run != 0)
						break;
					if (want == 1)
						break;	/* ENOSPC: even 1 won't fit */
					want /= 2;
					if (want == 0)
						want = 1;
				}
				if (rel_run == 0) {
					ret = -ENOSPC;
					goto falloc_loop_done;
				}
				phys_run = data_to_abs(bsi->sb, rel_run);

				/* Take extent_lock BEFORE insert (lock order). */
				down_write(&binfo->extent_lock);
				ext.offset = blk + fill;
				ext.phys = phys_run;
				ext.len = want;
				ext.flags = BRIEFS_EXT_UNWRITTEN;
				r2 = briefs_btree_insert_locked(inode->i_sb,
							&binfo->disk_inode, &ext);
				up_write(&binfo->extent_lock);
				if (r2 == -EEXIST) {
					/*
					 * Concurrent mmap writer mapped part of
					 * this run.  Free it and retry this slice
					 * one block at a time, skipping offsets
					 * that are now mapped.  See
					 * briefs_falloc_retry_blockwise().
					 */
					long got = briefs_falloc_retry_blockwise(
						inode, binfo, bsi,
						rel_run, want, blk + fill);

					if (got < 0) {
						ret = got;
						goto falloc_loop_done;
					}
					added_unwritten += got;
					if (got)
						changed = true;
				} else if (r2) {
					for (j = 0; j < want; j++)
						briefs_free_block(&bsi->alloc,
								  rel_run + j);
					ret = r2;
					goto falloc_loop_done;
				} else {
					changed = true;
					added_unwritten += want;
				}
				fill += want;
			}
		}
		blk += run_len;
	}
falloc_loop_done:

	/*
	 * Reserve worst-case B+tree metadata for the unwritten blocks this
	 * fallocate added (ext4-style).  The reserve is a count held in
	 * bsi->alloc.meta_shield (not bitmap bits), so a later fill to 100%
	 * stops at free_count == meta_shield, leaving those blocks free for the
	 * splits that fragmenting this prealloc will need
	 * (briefs_alloc_block_meta bypasses the shield).  Raised after the loop
	 * so it covers exactly the blocks actually inserted as unwritten (a
	 * re-fallocate over already-unwritten blocks adds 0 -> no double-count).
	 * Raised even on partial/EINTR: the inserted unwritten blocks persist
	 * (journaled) and could be fragmented later, so they need the reserve.
	 */
	if (added_unwritten)
		briefs_raise_unwritten_reserve(inode, added_unwritten);

	if (!(mode & FALLOC_FL_KEEP_SIZE) && end > inode->i_size) {
		/* Zero the tail of the old-EOF block before growing i_size past
		 * it.  A mid-block EOF block is delalloc (BH_Delay, possibly
		 * mmap-polluted by fsx -e pollute_eofpage); left unzeroed, its
		 * stale tail persists and leaks as valid data once i_size
		 * advances past the block (generic/363: FALLOC PAST_EOF after a
		 * mid-block MAPWRITE).  filemap_write_and_wait_range above only
		 * flushed [offset,end); the old-EOF block lies before offset, so
		 * it is still a cached delayed folio here -- briefs_zero_eof_tail
		 * zeroes its tail directly. */
		if (inode->i_size & (BRIEFS_BLOCK_SIZE - 1))
			briefs_zero_eof_tail(inode->i_mapping, inode->i_size);
		inode->i_size = end;
		binfo->disk_inode.filesize = end;
		changed = true;
		grew_size = true;
	}

	inode->i_blocks = briefs_compute_i_blocks_unlocked(inode->i_sb, binfo);

	briefs_persist_and_journal_inode_warn(inode->i_sb, inode,
			&binfo->disk_inode);

out_update:
	if (changed) {
		briefs_touch_inode(inode, &binfo->disk_inode, grew_size);
		mark_inode_dirty(inode);
	}

out_unlock:
	inode_unlock(inode);
	if (ret == 0)
		ret = briefs_inode_sync(inode);
	return ret;
}
