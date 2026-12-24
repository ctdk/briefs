/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Briefs extent and block management */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/statfs.h>
#include <linux/slab.h>
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/seqlock.h>
#include <linux/pagemap.h>
#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"
#include "briefs_xattr.h"

/*
 * Data region start: the allocator trie uses data-relative block numbers
 * with block 0 being the first data block on disk.  Convert to absolute
 * block numbers for sb_bread/sb_getblk using this helper.
 */
/*
 * Free a contiguous run of data blocks.  Delegates to briefs_free_blocks, which
 * sets the bits and propagates the summary levels under a single alloc->lock
 * acquisition (the per-block loop took the lock once per block).  The run is
 * clamped to the device end inside briefs_free_blocks, so a corrupt extent
 * length can't free past block_count; there is no loop here to bound, hence no
 * 1M-cap-to-1 guard (that guard only existed to stop the old per-block loop).
 */
void briefs_free_blocks_range(struct briefs_sb_info *bsi, u64 phys_start, u64 len)
{
	u64 rel_start;

	/*
	 * Don't free blocks if filesystem is shut down or being torn down.
	 * Prevents NULL pointer dereference during shutdown/umount (generic/052).
	 */
	if (bsi->mount_flags & BRIEFS_MF_SHUTDOWN)
		return;
	if (!bsi->sb)
		return;

	rel_start = abs_to_data(bsi->sb, phys_start);

	briefs_free_blocks(&bsi->alloc, rel_start, len);
}

/*
 * Snapshot the indexed tree's root block under the seqcount.  Shared by
 * the lookup and lower-bound query paths (2026-12-24 audit: the do/while
 * root snapshot had duplicated); the caller owns the extent read lock
 * around the tree walk that uses it.
 */
static u64 extent_snapshot_root(struct briefs_inode_info *binfo)
{
	u64 base;
	unsigned int seq;

	do {
		seq = read_seqcount_begin(&binfo->extent_seq);
		base = binfo->disk_inode.extent_inline_base;
	} while (read_seqcount_retry(&binfo->extent_seq, seq));
	return base;
}

/*
 * Snapshot up to 8 inline extents under the seqcount; returns the count
 * copied into @snap.  Shared by the lookup and lower-bound query paths
 * (the copy loop had duplicated verbatim).
 */
static int extent_snapshot_inline(struct briefs_inode_info *binfo,
				  struct briefs_extent snap[8])
{
	unsigned int seq;
	int n, k;

	do {
		seq = read_seqcount_begin(&binfo->extent_seq);
		n = binfo->disk_inode.num_extents_inline;
		if (n > 8)
			n = 8;
		for (k = 0; k < n; k++)
			snap[k] = binfo->disk_inode.inline_extents[k];
	} while (read_seqcount_retry(&binfo->extent_seq, seq));
	return n;
}

/*
 * briefs_read_extent - read an INLINE extent by logical index.
 *
 * After the B+ tree conversion this only serves the symlink paths (journal
 * replay of symlink data, and briefs_get_link), which always read index 0 of
 * a single inline extent (symlinks are never tree-backed). Tree-backed and
 * chain-backed extent access goes through briefs_btree_lookup /
 * briefs_btree_for_each_extent instead. Any idx >= num_extents_inline returns
 * -ENOENT.
 */
int briefs_read_extent(struct super_block *sb, struct briefs_inode *di,
                               int idx, struct briefs_extent *ext)
{
	struct briefs_inode_info *binfo;
	unsigned seq;

	if (idx < 0 || idx >= di->num_extents_inline)
		return -ENOENT;

	binfo = container_of(di, struct briefs_inode_info, disk_inode);

	do {
		seq = read_seqcount_begin(&binfo->extent_seq);
		*ext = di->inline_extents[idx];
	} while (read_seqcount_retry(&binfo->extent_seq, seq));
	return 0;
}
/*
 * briefs_inode_lookup_iblock - find the extent covering logical block @iblock.
 *
 * Dispatches on InodeFlagIndexed: tree-backed inodes descend the B+ tree from a
 * freshly-snapped root (O(log E)); inline-only inodes snapshot the inline array
 * under extent_seq and scan it (<=8 entries). @trust_verified selects the
 * locking contract: true means the caller holds extent_lock exclusive (the
 * dispatcher takes nothing); false means this function takes extent_lock
 * shared around the whole read, root snapshot included, so the tree cannot
 * change underneath.  Node verification is memoized via BH_Verified either
 * way (see btree_read_node).
 *
 * Do not pass false while holding extent_lock: the rwsem is not
 * reader-recursive and would self-deadlock.
 *
 * Returns 0 and fills *ext, -ENOENT if no extent covers @iblock, -EIO on a
 * read/checksum failure.
 */
int briefs_inode_lookup_iblock(struct super_block *sb,
			       struct briefs_inode_info *binfo,
			       u64 iblock, struct briefs_extent *ext,
			       bool trust_verified)
{
	struct briefs_inode *di = &binfo->disk_inode;

	if (di->flags & InodeFlagIndexed) {
		u64 base;
		int ret;

		if (!trust_verified)
			briefs_extent_read_lock(binfo);

		base = extent_snapshot_root(binfo);
		if (base == 0)
			ret = -ENOENT;
		else
			ret = briefs_btree_lookup(sb, base, iblock, ext,
						  trust_verified);

		if (!trust_verified)
			briefs_extent_read_unlock(binfo);
		return ret;
	}

	{
		struct briefs_extent snap[8];
		int n, k;

		n = extent_snapshot_inline(binfo, snap);

		for (k = 0; k < n; k++) {
			if (iblock >= snap[k].offset &&
			    iblock < snap[k].offset + snap[k].len) {
				*ext = snap[k];
				return 0;
			}
		}
		return -ENOENT;
	}
}

/*
 * briefs_next_extent - lower-bound: the first extent with offset > @iblock (the
 * extent that bounds a hole at @iblock on the right). Used by the iomap path to
 * bound a hole mapping so the iomap iterator advances past the whole hole in one
 * step instead of one block at a time (which on a query to s_maxbytes would soft-
 * lockup). Dispatches on InodeFlagIndexed: tree-backed inodes use
 * briefs_btree_next_extent (O(log E)); inline-only inodes scan the <=8-entry
 * inline array. Returns 0 + *ext, -ENOENT if no extent has offset > @iblock (the
 * hole runs to EOF / the query end), or -EIO. @trust_verified selects the
 * locking contract exactly like briefs_inode_lookup_iblock: true = caller
 * holds extent_lock exclusive; false = this function takes it shared around
 * the whole read, root snapshot included.
 */
int briefs_next_extent(struct super_block *sb, struct briefs_inode_info *binfo,
		       u64 iblock, struct briefs_extent *ext, bool trust_verified)
{
	struct briefs_inode *di = &binfo->disk_inode;

	if (di->flags & InodeFlagIndexed) {
		u64 base;
		int ret;

		if (!trust_verified)
			briefs_extent_read_lock(binfo);

		base = extent_snapshot_root(binfo);
		if (base == 0)
			ret = -ENOENT;
		else
			ret = briefs_btree_next_extent(sb, base, iblock, ext,
							trust_verified);

		if (!trust_verified)
			briefs_extent_read_unlock(binfo);
		return ret;
	}

	{
		struct briefs_extent snap[8];
		int n, k;
		u64 best_off = U64_MAX;
		int best = -1;

		n = extent_snapshot_inline(binfo, snap);

		for (k = 0; k < n; k++) {
			u64 off = snap[k].offset;

			if (off > iblock && off < best_off) {
				best_off = off;
				best = k;
			}
		}
		if (best < 0)
			return -ENOENT;
		*ext = snap[best];
		return 0;
	}
}

/*
 * briefs_convert_unwritten_range - convert the unwritten blocks in
 * [start_blk, end_blk) of the extent covering @start_blk to written, splitting
 * the extent so any un-written prefix/suffix stays unwritten (and reads back as
 * zeros via IOMAP_UNWRITTEN).  Called by the iomap write path when a write
 * targets a previously-fallocated (unwritten) extent, so the written blocks
 * report as written data and the un-written wings keep returning zeros.
 *
 * BrieFS does NOT zero the data blocks of an unwritten extent at fallocate
 * time (that would be millions of synchronous writes -- it wedged generic/103).
 * Correctness therefore depends on the un-written blocks remaining reachable
 * only as IOMAP_UNWRITTEN: a partial write must NOT flip the whole extent to
 * written, or the un-zeroed blocks would read back as stale on-disk data
 * (generic/363/521/522/616).  This function splits the extent instead of
 * clearing the flag in place: the written sub-range becomes a written extent,
 * and each unwritten wing is re-inserted as its own unwritten extent.
 *
 * If the write covers the whole extent, the flag is cleared in place (no split,
 * no stale data, since every block is written).  Caller MUST hold
 * binfo->extent_lock.  Returns 0 if an extent covered @start_blk (converted or
 * already written), -ENOENT if none.
 *
 * For inline-only inodes the extents live in binfo->disk_inode.inline_extents[],
 * mutated under extent_seq and persisted by briefs_write_inode's INODE_FULL
 * snapshot (mark_inode_dirty schedules it).  For tree-backed inodes the leaf
 * record is shrunk on disk and the wings re-inserted
 * (briefs_btree_convert_unwritten_range).
 */
int briefs_convert_unwritten_range(struct inode *inode, u64 start_blk,
				   u64 end_blk)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_inode *di = &binfo->disk_inode;

	if (di->flags & InodeFlagIndexed)
		return briefs_btree_convert_unwritten_range(inode->i_sb, di,
							    start_blk, end_blk);

	{
		int k, n = di->num_extents_inline;

		if (n > 8)
			n = 8;
		for (k = 0; k < n; k++) {
			struct briefs_extent *e = &di->inline_extents[k];
			u64 off, phys, eend, cstart, cend;
			u32 eflags;

			if (!(start_blk >= e->offset &&
			      start_blk < e->offset + e->len)) {
				if (e->offset > start_blk)
					break;
				continue;
			}

			if (!(e->flags & BRIEFS_EXT_UNWRITTEN))
				return 0;		/* already written */

			off = e->offset;
			phys = e->phys;
			eend = e->offset + e->len;
			eflags = e->flags;

			cstart = start_blk;
			if (cstart < off)
				cstart = off;
			cend = end_blk;
			if (cend > eend)
				cend = eend;

			/*
			 * @converted is the count of blocks flipped unwritten->written
			 * (the written middle [cstart,cend); the wings stay unwritten).
			 * Release that many from the inode's metadata reservation: the
			 * unwritten region just shrank, so its worst-case metadata
			 * reserve shrinks too and the surplus shield returns to the data
			 * pool.  Skipped on the already-written path (converted == 0).
			 */
			if (cstart == off && cend == eend) {
				/* Whole extent written: clear the flag in place. */
				briefs_extent_write_begin(binfo);
				e->flags &= ~BRIEFS_EXT_UNWRITTEN;
				briefs_extent_write_end(binfo);
				mark_inode_dirty(inode);
				briefs_release_unwritten_reserve(inode, eend - off);
				return 0;
			}

			/* Shrink this slot to the written middle.  The wings are
			 * re-inserted as unwritten extents below; the insert
			 * path merges them with same-state neighbors and spills
			 * to the btree if the 8-slot inline array overflows.
			 */
			briefs_extent_write_begin(binfo);
			e->offset = cstart;
			e->phys = phys + (cstart - off);
			e->len = cend - cstart;
			e->flags = eflags & ~BRIEFS_EXT_UNWRITTEN;
			briefs_extent_write_end(binfo);
			mark_inode_dirty(inode);

			if (cstart > off) {
				struct briefs_extent prefix = {
					.offset = off,
					.phys = phys,
					.len = cstart - off,
					.flags = eflags,
				};
				int ret = briefs_btree_insert_locked(inode->i_sb,
								     di, &prefix);
				if (ret)
					return ret;
			}
			if (cend < eend) {
				struct briefs_extent suffix = {
					.offset = cend,
					.phys = phys + (cend - off),
					.len = eend - cend,
					.flags = eflags,
				};
				int ret = briefs_btree_insert_locked(inode->i_sb,
								     di, &suffix);
				if (ret)
					return ret;
			}
			briefs_release_unwritten_reserve(inode, cend - cstart);
			return 0;
		}
		return -ENOENT;
	}
}

/*
 * briefs_convert_unwritten_range_iter - convert every unwritten extent in
 * [start_blk, end_blk) to written, splitting each so un-written wings (and any
 * blocks past end_blk) stay unwritten and keep reading as zeros.
 *
 * briefs_convert_unwritten_range() converts only the single extent covering
 * @start_blk; the iomap write begin callback relies on the iomap iterator
 * calling it once per extent.  A direct-I/O write, however, completes with a
 * single end_io call for the whole DIO, so it knows only the overall range, not
 * the per-extent mappings.  This helper walks the whole range so end_io can
 * convert after a batched DIO write: it takes binfo->extent_lock internally and
 * advances block-by-block, skipping already-written extents and holes, and
 * converting each unwritten extent it finds (re-looking-up after each split to
 * discover where the converted middle ends, so an unwritten suffix within the
 * range is converted on the next iteration).
 *
 * Returns 0 on success, -EIO on a corrupt extent-tree read.
 */
int briefs_convert_unwritten_range_iter(struct inode *inode, u64 start_blk,
					 u64 end_blk)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct super_block *sb = inode->i_sb;
	int ret = 0;

	if (start_blk >= end_blk)
		return 0;

	down_write(&binfo->extent_lock);
	while (start_blk < end_blk) {
		struct briefs_extent ext;
		int lr;

		lr = briefs_inode_lookup_iblock(sb, binfo, start_blk, &ext, true);
		if (lr == -ENOENT) {
			struct briefs_extent next;

			/* Hole in the range: jump to the next extent, if any. */
			lr = briefs_next_extent(sb, binfo, start_blk, &next, true);
			if (lr == 0) {
				start_blk = next.offset;
				continue;
			}
			if (lr != -ENOENT)
				ret = lr;	/* -EIO */
			break;
		}
		if (lr) {
			ret = lr;		/* -EIO */
			break;
		}
		if (!(ext.flags & BRIEFS_EXT_UNWRITTEN)) {
			/* Already written: skip past it. */
			start_blk = ext.offset + ext.len;
			continue;
		}
		/* Unwritten: convert the [start_blk, end_blk) portion of this
		 * extent (split, wings stay unwritten). */
		lr = briefs_convert_unwritten_range(inode, start_blk, end_blk);
		if (lr && lr != -ENOENT) {
			ret = lr;		/* -EIO */
			break;
		}
		/* The extent covering start_blk is now a written middle
		 * [cstart, cend); re-lookup to find cend and advance past it.
		 * An unwritten suffix [cend, off+len) still inside the range is
		 * converted on the next iteration; one past end_blk is left
		 * unwritten (the DIO did not write it). */
		lr = briefs_inode_lookup_iblock(sb, binfo, start_blk, &ext, true);
		if (lr == 0)
			start_blk = ext.offset + ext.len;
		else {
			if (lr != -ENOENT)
				ret = lr;	/* -EIO */
			break;
		}
	}
	up_write(&binfo->extent_lock);
	return ret;
}

/*
 * Collect+rebuild helpers, shared by truncate and punch hole (the P2
 * stand-ins for the P4 tree-range operations).
 *
 * briefs_collect_all_extents: walk the index in offset order (inline array or
 * B+ tree leaves via next_leaf) into a freshly kvmalloc'd array. Returns 0
 * with exts/n set (exts is NULL iff n == 0), or -ENOMEM/-EIO.
 */
struct briefs_fill_ctx {
	struct briefs_extent *arr;
	int n;
	int cap;
};

static int briefs_fill_cb(const struct briefs_extent *ext, void *ctx)
{
	struct briefs_fill_ctx *c = ctx;

	if (c->n == c->cap) {
		int new_cap = c->cap ? c->cap * 2 : 16;
		struct briefs_extent *grown =
			kvmalloc_array(new_cap, sizeof(*grown), GFP_KERNEL);

		if (!grown)
			return -ENOMEM;
		if (c->n)
			memcpy(grown, c->arr, c->n * sizeof(*grown));
		kvfree(c->arr);
		c->arr = grown;
		c->cap = new_cap;
	}
	c->arr[c->n++] = *ext;
	return 0;
}

/*
 * briefs_collect_all_extents - walk the index into a fresh array.
 *
 * The array is sized from num_extents_total (one walk instead of a count walk
 * followed by a fill walk); the callback grows it if a corrupt tree yields
 * more extents than the inode claims.  Returns 0 with exts/n set (exts is
 * NULL iff n == 0), or -ENOMEM/-EIO.
 */
int briefs_collect_all_extents(struct super_block *sb,
				      struct briefs_inode *di,
				      struct briefs_extent **exts, int *n)
{
	struct briefs_fill_ctx ctx;
	int ret;

	*exts = NULL;
	*n = 0;

	if (di->num_extents_total > INT_MAX / 2)
		return -ENOMEM;
	ctx.cap = (int)di->num_extents_total;
	ctx.arr = ctx.cap ?
		kvmalloc_array(ctx.cap, sizeof(*ctx.arr), GFP_KERNEL) : NULL;
	if (ctx.cap && !ctx.arr)
		return -ENOMEM;
	ctx.n = 0;

	ret = briefs_btree_for_each_extent(sb, di, briefs_fill_cb, &ctx);
	if (ret) {
		kvfree(ctx.arr);
		return ret;
	}
	if (ctx.n == 0) {
		kvfree(ctx.arr);
		return 0;
	}
	*exts = ctx.arr;
	*n = ctx.n;
	return 0;
}

/*
 * briefs_rebuild_extent_list - rebuild an inode's extent index from @exts[0..n-1]
 * (which MUST be sorted by offset and non-overlapping). Caller holds
 * extent_lock. Frees the old tree NODE blocks (the data blocks referenced by
 * kept extents are left allocated and re-inserted; the caller frees removed
 * data separately), resets the inode to empty inline-only, then re-inserts each
 * kept extent via the tree/inline mutator (which restores InodeFlagIndexed on
 * spill and raises cached_max_end). Returns 0 or -errno.
 */
int briefs_rebuild_extent_list(struct super_block *sb,
				       struct briefs_inode_info *binfo,
				       struct briefs_extent *exts, int n)
{
	struct briefs_inode *di = &binfo->disk_inode;
	int i, ret;

	/* Free old tree nodes (no-op for inline-only). Data blocks survive. */
	briefs_btree_free_nodes_only(sb, di);

	/* Reset to empty inline-only. */
	briefs_extent_reset_inline(binfo);

	/* Re-insert kept extents in offset order. */
	for (i = 0; i < n; i++) {
		ret = briefs_btree_insert_locked(sb, di, &exts[i]);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * briefs_append_extent - insert an extent into the index and journal it.  This
 * is the entry point for callers that are not already holding the extent lock.
 * Returns 0 or -errno; on success logs a full inode snapshot so replay
 * restores the extent metadata exactly.  The lock/insert/unlock is shared with
 * briefs_append_extent_nojournal (which callers handling a batch of inserts use
 * to avoid one journal record per extent).
 */
int briefs_append_extent(struct super_block *sb, struct briefs_inode *di,
                         struct briefs_extent *ext)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_inode_info *binfo =
		container_of(di, struct briefs_inode_info, disk_inode);
	int ret;

	ret = briefs_append_extent_nojournal(sb, di, ext);
	if (ret)
		return ret;

	/* Log a full snapshot so replay restores extent metadata exactly. */
	briefs_journal_current_inode(bsi->journal, &binfo->vfs_inode);
	return 0;
}

/*
 * briefs_append_extent_nojournal - insert an extent without immediately
 * journaling.  The caller is responsible for logging a full inode snapshot
 * after a batch of inserts (e.g. briefs_fallocate).  Otherwise identical to
 * briefs_append_extent.
 */
int briefs_append_extent_nojournal(struct super_block *sb, struct briefs_inode *di,
                                    struct briefs_extent *ext)
{
	struct briefs_inode_info *binfo;
	int ret;

	binfo = container_of(di, struct briefs_inode_info, disk_inode);
	down_write(&binfo->extent_lock);
	ret = briefs_btree_insert_locked(sb, di, ext);
	up_write(&binfo->extent_lock);
	return ret;
}

/* briefs_sum_len_cb and briefs_compute_i_blocks now live in briefs.h as
 * static inlines (after the briefs_btree_for_each_extent declaration) so the
 * per-write/truncate i_blocks recompute can be inlined at the call sites. */



/* briefs_free_inode_data - free all data blocks owned by an inode */
void briefs_free_inode_data(struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;

	/*
	 * Free the xattr block (if any) before extents/trie -- clear the
	 * pointer first so replay never sees an inode pointing at a freed
	 * block, same invariant as the dir-trie free below.  No-op (and
	 * lock-free) when the inode has no xattrs.
	 */
	briefs_xattr_free(inode);

	/*
	 * briefs_xattr_free_block_locked journals the cleared-xattr_offset
	 * inode snapshot, which QUEUES this inode on the journal's pending
	 * list.  This inode is dying (nlink-0 evict or create-abort) and the
	 * evict path's pending-snapshot flush has already run, so leaving
	 * the re-queued node linked past clear_inode would free it with the
	 * node in the journal's pending_snapshots list -- the next
	 * sync-entry drain would trip list-debug on the reused slab node
	 * (the generic/066 umount BUG).  Flush it here instead: the record
	 * lands at this window position, before the extent/trie frees and
	 * free_inode_num's JRN_INODE_FREE, so replay never sees the inode
	 * pointing at the freed xattr chain.  On the live set/replace path
	 * (xattr.c) the same snapshot is intermediate and superseded by the
	 * caller's own final persist+journal, so it is not missed there.
	 */
	if (bsi->journal)
		briefs_flush_inode_pending_journal_snapshot(bsi->journal,
							    inode);

	/* For directories, free the trie instead of file extents */
	if (S_ISDIR(inode->i_mode)) {
		u64 old_root;

		mutex_lock(&binfo->trie_lock);

		old_root = binfo->disk_inode.dir_trie_root;

		/*
		 * Zero dir_trie_root and persist the cleared inode before freeing
		 * any trie pages.  This keeps the on-disk slot (which the 417
		 * NOLOGFLUSH shutdown path reads) consistent with the frees below.
		 *
		 * Persist ONLY: never briefs_journal_inode_full here.  This inode
		 * is dying (nlink 0 evict or create-abort): the evict path's
		 * pending-snapshot flush (briefs_evict_inode) has already run or
		 * will run before free_inode_num, so a snapshot queued here would
		 * either dangle past clear_inode -- the inode leaves memory with
		 * its pending_snap_list node still linked, and the journal's next
		 * sync-entry drain trips list-debug on the freed node (the
		 * generic/066 umount BUG) -- or, from the create-abort path,
		 * replay after this window's JRN_INODE_FREE, resurrecting the
		 * on-disk slot of a freed inode number (replay_inode_full skips
		 * only magic-0/stale-generation slots, and JRN_INODE_FREE frees
		 * just the bitmap bit).  The pre-fix code was equivalent: its
		 * deferred snapshot was a dead store in the dying inode's slot
		 * that no flush ever materialized.  The JRN_TRIE_FREE/EXTENT_FREE
		 * and JRN_INODE_FREE records below carry replay.
		 */
		binfo->disk_inode.dir_trie_root = 0;
		if (briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
					      &binfo->disk_inode, false, briefs_i(inode)))
			pr_warn_ratelimited("briefs: inode %lu persist failed\n",
					    (unsigned long)inode->i_ino);

		/*
		 * Free the trie pages using the saved root.  briefs_trie_free_all
		 * expects the root in disk_inode.dir_trie_root, so restore it
		 * temporarily and clear it again afterward.
		 */
		if (!TRIE_REF_IS_NULL(old_root)) {
			binfo->disk_inode.dir_trie_root = old_root;
			briefs_trie_free_all(inode->i_sb, &binfo->disk_inode);
			binfo->disk_inode.dir_trie_root = 0;
		}

		mutex_unlock(&binfo->trie_lock);
		return;
	}

	/*
	 * Inline-data files have no allocated data blocks to free.
	 * Persist only, no journal snapshot: dying inode (see the dir branch
	 * above for the dangling-node / replay-after-INODE_FREE analysis).
	 */
	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		briefs_extent_write_begin(binfo);
		binfo->disk_inode.flags &= ~InodeFlagInlineData;
		memset(binfo->disk_inode.inline_data, 0,
		       sizeof(binfo->disk_inode.inline_data));
		binfo->disk_inode.filesize = 0;
		briefs_extent_write_end(binfo);

		if (briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
					      &binfo->disk_inode, false, briefs_i(inode)))
			pr_warn_ratelimited("briefs: inode %lu persist failed\n",
					    (unsigned long)inode->i_ino);
		return;
	}

	/*
	 * Free every data block and every tree node block the inode owns.
	 * briefs_btree_free_all dispatches on InodeFlagIndexed (inline-only walks
	 * the inline array; tree-backed frees data extents at the leaves and all
	 * node blocks recursively) and journals each free. Both call sites (evict
	 * with nlink==0, create-abort) run after the page cache is drained, so no
	 * concurrent get_block can race the free; take extent_lock anyway to honor
	 * the tree mutators' lock contract.
	 */
	down_write(&binfo->extent_lock);
	briefs_btree_free_all(inode->i_sb, &binfo->disk_inode);

	/*
	 * Drop any outstanding unwritten-metadata reservation: the inode is
	 * losing all its extents (evict / create-abort), so its unwritten blocks
	 * are gone and the shielded count must return to the global pool.  Takes
	 * alloc->lock inside extent_lock (the established order).  No-op for a
	 * normal file with no reservation.
	 */
	briefs_drop_unwritten_reserve(inode);

	briefs_extent_write_begin(binfo);
	binfo->disk_inode.flags &= ~InodeFlagIndexed;
	binfo->disk_inode.num_extents_inline = 0;
	binfo->disk_inode.num_extents_total = 0;
	binfo->disk_inode.extent_inline_base = 0;
	memset(binfo->disk_inode.inline_extents, 0, sizeof(binfo->disk_inode.inline_extents));
	/* All extents freed -> invalidate the tail cache (0 = unknown). */
	binfo->cached_max_end = 0;
	briefs_extent_write_end(binfo);
	up_write(&binfo->extent_lock);

	/*
	 * No journal snapshot of the cleared inode: it is dying (see the dir
	 * branch above for the dangling-node / replay-after-INODE_FREE
	 * analysis).  Replay is carried by the JRN_EXTENT_FREE records
	 * briefs_btree_free_all journaled above plus free_inode_num's
	 * JRN_INODE_FREE; the on-disk slot is refreshed by free_inode_num's
	 * zero persist.
	 */
}
