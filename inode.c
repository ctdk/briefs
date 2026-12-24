/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Briefs inode lifecycle operations */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/statfs.h>
#include <linux/slab.h>
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/seqlock.h>
#include <linux/pagemap.h>
#include <linux/random.h>
#include <linux/posix_acl.h>
#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"
#include "briefs_debug.h"

/*
 * Read the on-disk inode block for a given inode number.
 * Returns a buffer_head with a pointer to the inode in *di, or an
 * ERR_PTR on failure.  The caller must brelse() the buffer head.
 */
struct buffer_head *briefs_read_inode_block(struct super_block *sb, u64 ino,
                                             struct briefs_disk_inode **di)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 table_block, index, slot_off;
	struct buffer_head *bh;

	if (!bsi || !bsi->sb)
		return ERR_PTR(-EIO);

	/* ino == 0 would wrap index to ~0ULL; a corrupt dir entry pointing
	 * at a garbage ino yields an inode block past the device end, which
	 * sb_bread() would busy-loop on unkillably (see briefs_trie_read_page()).
	 * Reject before the read.
	 */
	if (ino == 0)
		return ERR_PTR(-EINVAL);

	table_block = briefs_inode_table_block(bsi->sb, ino,
					       sb->s_blocksize / BRIEFS_INODE_SIZE,
					       &index);
	slot_off = (index % (sb->s_blocksize / BRIEFS_INODE_SIZE)) * BRIEFS_INODE_SIZE;

	if (!briefs_block_in_range(sb, table_block)) {
		pr_err("briefs: inode %llu maps to out-of-range block\n", ino);
		return ERR_PTR(-EIO);
	}

	bh = sb_bread(sb, table_block);
	if (!bh) {
		pr_err("briefs: failed to read inode block for ino %llu\n", ino);
		return ERR_PTR(-EIO);
	}

	/*
	 * sb_bread() returns a cached buffer WITHOUT waiting when it is already
	 * uptodate, so a block whose previous writeback is still in flight can be
	 * handed back locked and (apparently) uptodate.  Wait for that writeback
	 * to finish first.  If it failed, end_buffer_async_write() cleared
	 * BH_Uptodate and set BH_Write_EIO; reading b_data or re-dirtying such a
	 * buffer races that failed write and trips the
	 * WARN_ON_ONCE(!buffer_uptodate) in mark_buffer_dirty() (generic/753
	 * dm-error, where two inodes sharing a 4K inode block race writeback).
	 * Quiesce the buffer and surface -EIO so callers propagate the error
	 * instead of persisting into / re-dirtying a stale buffer; writeback
	 * retries once the device is healthy again.
	 */
	wait_on_buffer(bh);
	if (briefs_check_meta_write_error(bh)) {
		brelse(bh);
		return ERR_PTR(-EIO);
	}

	*di = (struct briefs_disk_inode *)(bh->b_data + slot_off);
	return bh;
}

/*
 * Speculative readahead of the on-disk inode block for @ino.  A directory
 * walk (fts/find) reads a directory's entries and then opens each listed
 * subdirectory; by the time the Nth subdirectory is actually opened, the
 * walk has usually spent a long time in earlier siblings' subtrees, so a
 * readahead issued at dirent-emit time hides the inode-block read entirely.
 * Read-only and race-free: it populates the same buffer a later
 * briefs_read_inode_block() would hit.
 */
void briefs_readahead_inode(struct super_block *sb, u64 ino)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 table_block;

	if (!bsi || !bsi->sb || ino == 0)
		return;

	table_block = briefs_inode_table_block(bsi->sb, ino,
					       sb->s_blocksize / BRIEFS_INODE_SIZE,
					       NULL);

	if (briefs_block_in_range(sb, table_block))
		sb_breadahead(sb, table_block);
}

/*
 * Speculative trie-root readahead for a directory inode whose inode block
 * is expected to already sit in the buffer cache.  briefs_readdir() emits
 * a subdirectory's dirent and then (same getdents call, at return) calls
 * this for it: by then the readahead issued at emit time
 * (briefs_readahead_inode) has usually completed, so the block is warm and
 * the dir_trie_root reference can be read out of it without any I/O.  The
 * subdirectory's first readdir then finds its trie root page already in
 * flight instead of paying a cold serialized read.
 *
 * Never issues I/O of its own beyond the readahead itself: sb_getblk()
 * only maps the buffer, and a not-uptodate buffer (readahead still in
 * flight, or the entry was not prefetched) is skipped -- the iget-time
 * trie-root readahead in briefs_read_and_fill_inode() covers that case.
 * Reading a torn/stale dir_trie_root under a concurrent creator is
 * harmless: at worst a stale page is readahead'd.
 */
void briefs_readahead_dir_trie_root(struct super_block *sb, u64 ino)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_disk_inode *di;
	struct buffer_head *bh;
	u64 table_block, index, slot_off, root;

	if (!bsi || !bsi->sb || ino == 0)
		return;

	table_block = briefs_inode_table_block(bsi->sb, ino,
					       sb->s_blocksize / BRIEFS_INODE_SIZE,
					       &index);
	slot_off = (index % (sb->s_blocksize / BRIEFS_INODE_SIZE)) * BRIEFS_INODE_SIZE;

	if (!briefs_block_in_range(sb, table_block))
		return;

	bh = sb_getblk(sb, table_block);
	if (!bh)
		return;

	if (buffer_uptodate(bh)) {
		di = (struct briefs_disk_inode *)(bh->b_data + slot_off);
		root = le64_to_cpu(di->dir_trie_root);
		if (root != 0 &&
		    TRIE_REF_SLOT(root) < TRIE_SLOTS_PER_BLOCK &&
		    briefs_block_in_range(sb, TRIE_REF_BLOCK(root)))
			sb_breadahead(sb, TRIE_REF_BLOCK(root));
		/* No cascade here: the readdir emit path already queued a
		 * whole-directory prefetch for every subdirectory (see
		 * briefs_trie_prefetch_ino_async); this probe only gives
		 * the walker's immediate descent a head start on the root
		 * page when the inode block read finished in time. */
	}
	brelse(bh);
}

/*
 * Blocking counterpart of briefs_readahead_dir_trie_root: read the
 * on-disk inode block for @ino and return its dir_trie_root reference
 * (0 on any failure, which cancels that directory's prefetch).  Used
 * only by the trie-prefetch kworker, which runs off the readdir
 * critical path; the readdir emit path has only readahead'd the inode
 * block and so cannot read dir_trie_root itself yet.
 */
u64 briefs_load_dir_trie_root(struct super_block *sb, u64 ino)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_disk_inode *di;
	struct buffer_head *bh;
	u64 table_block, index, slot_off, root;

	if (!bsi || !bsi->sb || ino == 0)
		return 0;

	table_block = briefs_inode_table_block(bsi->sb, ino,
					       sb->s_blocksize / BRIEFS_INODE_SIZE,
					       &index);
	slot_off = (index % (sb->s_blocksize / BRIEFS_INODE_SIZE)) * BRIEFS_INODE_SIZE;

	if (!briefs_block_in_range(sb, table_block))
		return 0;

	bh = sb_bread(sb, table_block);
	if (!bh)
		return 0;

	di = (struct briefs_disk_inode *)(bh->b_data + slot_off);
	root = le64_to_cpu(di->dir_trie_root);
	brelse(bh);

	if (root == 0 ||
	    TRIE_REF_SLOT(root) >= TRIE_SLOTS_PER_BLOCK ||
	    !briefs_block_in_range(sb, TRIE_REF_BLOCK(root)))
		return 0;
	return root;
}

/*
 * Detect and clear a failed synchronous metadata-buffer write, returning true
 * if the just-completed sync_dirty_buffer() reported an I/O error.
 *
 * Several BrieFS metadata sync_dirty_buffer() sites run OUTSIDE the
 * sync_blockdev() that the fsync/checkpoint paths use, so a write failure on a
 * failing device (dm-error sudden death, dm-thin pool exhaustion, a failing
 * loop backing store) would otherwise go unchecked: the buffer is left dirty
 * with BH_Write_EIO pending, pdflush later re-writes stale content to the
 * block, and the next mark_buffer_dirty() trips the kernel write-error WARN.
 * Mirroring the generic/347 fix in briefs_trie_page_init(), clear BH_Dirty and
 * BH_Write_EIO so the buffer is quiesced, and let the caller unwind (abort the
 * checkpoint/fsync, free the just-allocated block, or warn-and-continue per its
 * own contract).  Returns true iff the buffer had a write error.
 */
bool briefs_check_meta_write_error(struct buffer_head *bh)
{
	if (!bh || !buffer_write_io_error(bh))
		return false;
	clear_buffer_dirty(bh);
	clear_buffer_write_io_error(bh);
	return true;
}

/*
 * briefs_sb_shutdown - true if the filesystem has been shut down (by error
 * path or by an explicit XFS_IOC_GOINGDOWN ioctl).
 */
bool briefs_sb_shutdown(struct super_block *sb)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);

	return bsi && (bsi->mount_flags & BRIEFS_MF_SHUTDOWN);
}

/*
 * briefs_force_shutdown - common shutdown transition.
 *
 * Sets the shutdown flag and makes the superblock read-only. Idempotent.
 * Caller must ensure it is safe to touch sb->s_flags (process context, not
 * inside a transaction-spinlock region).
 */
void briefs_force_shutdown(struct super_block *sb, const char *why)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);

	if (!bsi)
		return;

	if (bsi->mount_flags & BRIEFS_MF_SHUTDOWN)
		return;

	if (sb_rdonly(sb))
		goto set_flag;

	bsi->mount_flags |= BRIEFS_MF_SHUTDOWN;
	pr_crit("briefs: Remounting filesystem read-only due to %s\n", why);
	sb->s_flags |= SB_RDONLY;
	return;

set_flag:
	bsi->mount_flags |= BRIEFS_MF_SHUTDOWN;
}

/*
 * briefs_shutdown - handle an explicit XFS_IOC_GOINGDOWN ioctl.
 *
 * Implements the three XFS shutdown flags:
 *   XFS_FSOP_GOING_FLAGS_DEFAULT    (0): freeze bdev, shutdown, thaw
 *   XFS_FSOP_GOING_FLAGS_LOGFLUSH   (1): flush journal records, then shutdown
 *   XFS_FSOP_GOING_FLAGS_NOLOGFLUSH (2): shutdown immediately
 *
 * LOGFLUSH must flush pending journal records *without* checkpointing, so
 * tests that expect replay (generic/052) still see log_start < log_end on the
 * next mount. NOLOGFLUSH/DEFAULT leave the journal as-is and simply stop new
 * metadata writes.
 */
int briefs_shutdown(struct super_block *sb, u32 flags)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);
	int ret = 0;

	if (!bsi)
		return -EINVAL;

	if (bsi->mount_flags & BRIEFS_MF_SHUTDOWN)
		return 0;

	switch (flags) {
	case XFS_FSOP_GOING_FLAGS_DEFAULT:
		ret = bdev_freeze(sb->s_bdev);
		if (ret)
			return ret;
		briefs_force_shutdown(sb, "explicit shutdown ioctl");
		bdev_thaw(sb->s_bdev);
		break;

	case XFS_FSOP_GOING_FLAGS_LOGFLUSH:
		if (bsi->journal) {
			ret = briefs_journal_sync_no_checkpoint(bsi->journal);
			if (ret)
				return ret;
			ret = briefs_order_flush(sb);
			if (ret)
				return ret;
		}
		briefs_force_shutdown(sb, "explicit shutdown ioctl (log flush)");
		break;

	case XFS_FSOP_GOING_FLAGS_NOLOGFLUSH:
		briefs_force_shutdown(sb, "explicit shutdown ioctl (no log flush)");
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

/*
 * briefs_handle_meta_write_error - react to a detected metadata write error.
 *
 * This is the central chokepoint for the errors= mount option. Callers that
 * detect a write error via briefs_check_meta_write_error() pass their context
 * string here. We log the error, mark the filesystem as having seen an error,
 * and then either continue, remount read-only, or panic, depending on the
 * mount option.
 *
 * For errors=remount-ro, we prefer to force the superblock read-only now when
 * called from process context outside the journal write_lock. Some callers
 * (journal sync/checkpoint) hold j->write_lock and cannot safely take VFS
 * locks; they set BRIEFS_MF_SHUTDOWN and return -EIO, and a later process
 * context path will perform the VFS transition.
 *
 * Note: this helper intentionally does not take or release @bh; callers have
 * already cleared its dirty/EIO state via briefs_check_meta_write_error().
 */
void briefs_handle_meta_write_error(struct super_block *sb, const char *ctx)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);
	unsigned long flags;

	if (!bsi)
		return;

	flags = bsi->mount_flags;
	bsi->mount_flags |= BRIEFS_MF_ERROR_FS;

	pr_err("briefs: metadata write error (%s)\n", ctx);

	if (flags & BRIEFS_MF_ERRORS_PANIC) {
		panic("BrieFS (device %s): panic forced after %s error\n",
		      sb->s_id, ctx);
	}

	if (flags & BRIEFS_MF_ERRORS_CONT)
		return;

	/* Default and explicit errors=remount-ro: set shutdown flag. If we are
	 * already read-only there is nothing more to do.
	 */
	if (sb_rdonly(sb))
		return;

	briefs_force_shutdown(sb, ctx);
}

/*
 * briefs_inode_rmw_begin - begin an inode-block read-modify-write.
 *
 * Waits for any in-flight writeback and rejects a buffer whose writeback
 * failed (BH_Uptodate cleared).  Returns 0 with the buffer still locked on
 * success, so the caller can apply its update under the lock; unlocks and
 * reports -EIO on failure.  @inode is optional: the persist path has no inode
 * to mark AS_EIO, while write_inode does.
 */
static int briefs_inode_rmw_begin(struct super_block *sb, struct inode *inode,
				  struct buffer_head *bh, const char *ctx)
{
	lock_buffer(bh);
	if (buffer_uptodate(bh))
		return 0;
	unlock_buffer(bh);
	briefs_check_meta_write_error(bh);
	briefs_handle_meta_write_error(sb, ctx);
	if (inode)
		mapping_set_error(inode->i_mapping, -EIO);
	return -EIO;
}

/*
 * Persist a complete struct briefs_inode to disk for the given inode number.
 * If sync is true, also sync the buffer to ensure durability (used during
 * journal replay).  Returns 0 on success, negative errno on error.
 */
int briefs_persist_disk_inode(struct super_block *sb, u64 ino,
			       const struct briefs_inode *src, bool sync,
			       struct briefs_inode_info *stamper)
{
	struct briefs_disk_inode *di;
	struct buffer_head *bh;
	struct mutex *block_lock = briefs_inode_block_lock(sb, ino);
	int ret = 0;

	/*
	 * Serialize with write_inode() and other persist_disk_inode() callers on
	 * the same shared 4K inode block.  briefs_write_inode() snapshots and copies
	 * back a private inode copy; overlapping RMW cycles must not interleave.
	 */
	mutex_lock(block_lock);

	bh = briefs_read_inode_block(sb, ino, &di);
	if (IS_ERR(bh)) {
		ret = PTR_ERR(bh);
		goto out_unlock;
	}

	/*
	 * Hold the buffer lock across the modify+mark so a concurrent writeback
	 * of this shared 4K inode block cannot submit the buffer with partially
	 * modified contents.  Also catches a failed in-flight writeback
	 * (BH_Uptodate cleared, e.g. generic/753) and propagates -EIO instead of
	 * re-dirtying a broken buffer.
	 */
	ret = briefs_inode_rmw_begin(sb, NULL, bh, "persist disk inode");
	if (ret)
		goto out_release;
	briefs_cpu_inode_to_disk(src, di);
	/*
	 * Materialization stamp: this slot write is the newest durable
	 * copy of the inode's state, so it gets a stamp strictly higher
	 * than every earlier materialization of the same lineage --
	 * captures of journal records bump the same per-inode counter (see
	 * briefs_snapshot_disk_inode and the snapshot_seq comment in
	 * briefs_format.h), so replay can order records against slots and
	 * each other by stamp instead of by ring append order.
	 *
	 * The caller passes its own binfo: an ilookup() here DEADLOCKED
	 * (briefs_free_inode_data persists during evict, and ilookup waits
	 * on the very inode being evicted -- __wait_on_freeing_inode).
	 * @stamper is NULL only for persists that have no live inode:
	 * freeing a dead inode's slot (the image is zeroed and the
	 * generation guard already refuses stale records on freed slots)
	 * and replay-side bookkeeping -- where the slot's own stamp + 1
	 * stands in (a cacheless persist happens after the lineage's last
	 * stamped materialization, so slot+1 never understates).
	 */
	if (stamper) {
		u64 stamp;

		stamp = atomic64_inc_return(&stamper->snap_stamp);
		di->snapshot_seq = cpu_to_le64(stamp);
	} else {
		di->snapshot_seq =
			cpu_to_le64(le64_to_cpu(di->snapshot_seq) + 1);
	}
	if (sync) {
		/* synchronous write-through: mark + sync after unlocking the buffer
		 * (sync_dirty_buffer locks internally).  No pin/track -- the content
		 * is on disk before the caller publishes a pointer to it. */
		unlock_buffer(bh);
		if (briefs_sync_write_buffer(bh, sb, "persist disk inode")) {
			ret = -EIO;
			goto out_release;
		}
	} else {
		/* deferred: pin the buffer (no BH_Dirty -> no pdflush drift); the
		 * journal-owned flush writes it at the next checkpoint. */
		briefs_mark_buffer_dirty(bh, sb);
		unlock_buffer(bh);
		if (briefs_check_meta_write_error(bh)) {
			briefs_handle_meta_write_error(sb, "persist disk inode");
			ret = -EIO;
			goto out_release;
		}
	}

out_release:
	brelse(bh);
out_unlock:
	mutex_unlock(block_lock);
	return ret;
}

/*
 * Allocate a writable buffer_head for an on-disk block and zero it.
 * Returns the buffer head on success (caller must brelse), or NULL on error.
 * The buffer is made uptodate and pinned (not BH_Dirty, so pdflush cannot
 * write it before the checkpoint that commits the op using it); callers
 * fill it and brelse, dropping their own ref -- the pin survives until
 * briefs_journal_flush_owned().  During replay (no checkpoint cycle) the
 * pin wrapper falls back to mark_buffer_dirty so the end-of-replay
 * sync_blockdev persists it.
 */
struct buffer_head *briefs_get_zero_block(struct super_block *sb, u64 block)
{
	struct buffer_head *bh;

	bh = sb_getblk(sb, block);
	if (!bh)
		return NULL;

	/* sb_getblk may return an unmapped buffer on loop devices */
	if (!buffer_mapped(bh)) {
		bh->b_blocknr = block;
		set_buffer_mapped(bh);
	}

	/* A block reused here may still carry a dirty buffer_head in the
	 * block-device buffer cache from its former life -- e.g. an extent-btree
	 * node freed moments ago by a concurrent truncate/punch/split-rollback.
	 * briefs_free_block() drops that alias with clean_bdev_aliases(), but it
	 * does so *after* releasing the allocator mutex, so a concurrent allocator
	 * can hand the block to us first.  Without this wait, memset(bh->b_data)
	 * races the stale buffer's in-flight writeback bio (which references the
	 * same page) and produces a torn write to disk: a transient on-disk node
	 * with a bad checksum that btree_read_node() rejects as -EIO.  The correct
	 * content overwrites it on the next writeback (fsck after umount is clean),
	 * but a live read in the torn window fails -- observed under generic/299's
	 * heavy falloc/truncate/DIO churn as btree checksum mismatches and DIO
	 * stalls.  Waiting for writeback to settle, then discarding any remaining
	 * stale dirty state, closes the race at the single reuse chokepoint shared
	 * by every metadata-block allocation (btree, trie, xattr).  No fs lock is
	 * held across the wait: the buffer's writeback completion is a plain
	 * metadata buffer sync (no get_block, no extent_lock), so it cannot trip
	 * the mmap/writeback AB-BA of generic/074.
	 */
	wait_on_buffer(bh);
	clear_buffer_dirty(bh);

	/* The reused block's buffer may still carry BH_Verified from its former
	 * occupant; the memset below invalidates that content, so drop the bit
	 * too -- otherwise a later reader would skip the CRC on a node image
	 * that no longer matches the on-disk checksum.
	 */
	clear_buffer_verified(bh);

	memset(bh->b_data, 0, sb->s_blocksize);
	set_buffer_uptodate(bh);
	briefs_mark_buffer_dirty(bh, sb);
	return bh;
}

/*
 * Update a parent directory after adding or removing an entry.
 * size_delta is signed bytes to add to dir->i_size; link_delta is signed
 * number of links to add (positive) or remove (negative).  Journals and
 * persists the parent inode.
 *
 * This helper is transactional: if persistence fails, the VFS inode and the
 * cached disk_inode are left in their pre-update state.
 */
int briefs_update_parent_dir(struct inode *dir, struct briefs_sb_info *bsi,
                              ssize_t size_delta, int link_delta)
{
	struct briefs_inode_info *pbinfo = briefs_i(dir);
	u64 old_size = dir->i_size;
	u32 old_nlink = dir->i_nlink;
	u64 new_size;
	u32 new_nlink;
	int ret;

	if (size_delta < 0 && old_size < (size_t)(-size_delta))
		new_size = 0;
	else
		new_size = old_size + size_delta;

	new_nlink = old_nlink;
	if (link_delta > 0)
		new_nlink++;
	else if (link_delta < 0)
		new_nlink--;

	pbinfo->disk_inode.filesize = new_size;
	pbinfo->disk_inode.nlinks = new_nlink;

	/* A create/unlink/link/rename changes the directory's contents, so the
	 * directory's mtime/ctime must advance.  This helper persists directly
	 * and intentionally does NOT mark_inode_dirty() (see comment below), so
	 * briefs_write_inode() is never invoked for this path and the VFS
	 * i_mtime/i_ctime would never be mirrored into the on-disk inode.  Set
	 * the VFS times and sync them into disk_inode here before persisting
	 * (generic/003 parent-dir mtime/ctime checks). */
	{
		struct timespec64 now;

		now = current_time(dir);
		inode_set_mtime_to_ts(dir, now);
		inode_set_ctime_to_ts(dir, now);
		briefs_sync_inode_times(dir, &pbinfo->disk_inode);
	}

	/*
	 * Persist the directory inode into the bdev buffer cache.  The dirty
	 * buffer is written back by sync_blockdev() in the shutdown/umount path
	 * before the journal is checkpointed clean, so a NOLOGFLUSH shutdown sees
	 * the trie root on disk even though the journal records are not replayed
	 * (generic/417).  Synchronous writes here would make every create/unlink
	 * wait for disk, so leave the buffer dirty and let the normal metadata
	 * flush paths batch it.  briefs_update_parent_dir does not mark the inode
	 * dirty, so briefs_write_inode() is not called for this persistence path.
	 */
	ret = briefs_persist_and_journal_inode(dir->i_sb, dir,
					       &pbinfo->disk_inode, false);
	if (ret) {
		pbinfo->disk_inode.filesize = old_size;
		pbinfo->disk_inode.nlinks = old_nlink;
		return ret;
	}

	/* Commit the updates to VFS state only after successful persistence. */
	dir->i_size = new_size;
	set_nlink(dir, new_nlink);
	return 0;
}

/*
 * Allocate a new inode number, journal the allocation, initialize the VFS and
 * on-disk inode, and persist it.  Does not add the directory entry or update
 * the parent — the caller must finish with briefs_finish_create().  Returns
 * the new inode, or an ERR_PTR on failure.
 */
struct inode *briefs_new_inode(struct mnt_idmap *idmap, struct inode *dir,
                                struct dentry *dentry, umode_t mode, dev_t rdev)
{
	struct briefs_sb_info *bsi = dir->i_sb->s_fs_info;
	struct inode *inode;
	struct briefs_inode_info *binfo;
	struct timespec64 now;
	u64 ino;
	int ret;
	bool is_dir = S_ISDIR(mode);

	/* Allocate new inode */
	ino = briefs_alloc_inode(dir->i_sb);
	if (ino == 0)
		return ERR_PTR(-ENOSPC);

	/* Log inode allocation */
	ret = briefs_journal_inode_alloc(bsi->journal, ino, mode, is_dir ? 2 : 1);
	if (ret)
		goto fail_inode;

	/* Create new inode — use iget_locked directly, skip disk read for new inodes */
	inode = iget_locked(dir->i_sb, ino);
	if (!inode) {
		ret = -ENOMEM;
		goto fail_inode;
	}

	if (!(briefs_compat_inode_state(inode) & I_NEW)) {
		/* Inode already in cache — shouldn't happen for fresh alloc */
		ret = -EEXIST;
		goto fail_iget;
	}

	binfo = briefs_i(inode);
	memset(&binfo->disk_inode, 0, sizeof(struct briefs_inode));
	binfo->inode_number = ino;

	/*
	 * Initialize ownership and mode the standard way.  inode_init_owner()
	 * applies the mount idmapping to the caller's fsuid/fsgid and, crucially,
	 * inherits the parent directory's group when the parent has S_ISGID set:
	 * a create in a setgid directory must take the directory's gid (not the
	 * caller's fsgid), and a new subdirectory inherits S_ISGID itself
	 * (generic/633, generic/696).  Using raw current_fsuid()/current_fsgid()
	 * here skipped both the idmapping and the setgid inheritance.
	 */
	inode_init_owner(idmap, inode, dir, mode);
	inode->i_size = 0;
	inode->i_blocks = briefs_compute_i_blocks_unlocked(dir->i_sb, binfo);
	set_nlink(inode, is_dir ? 2 : 1);

	now = current_time(inode);
	inode_set_atime_to_ts(inode, now);
	inode_set_mtime_to_ts(inode, now);
	inode_set_ctime_to_ts(inode, now);

	/* Inherit parent flags that traditionally propagate to children. */
	if (dir) {
		struct briefs_inode_info *pbinfo = briefs_i(dir);
		u32 inherit = BRIEFS_USER_FLAG_NODUMP | BRIEFS_USER_FLAG_NOATIME;

		binfo->disk_inode.user_flags |=
			pbinfo->disk_inode.user_flags & inherit;
	}

	/* Apply user-visible chattr flags to VFS inode flags. */
	briefs_apply_inode_flags(inode);

	/* Set up briefs_inode fields */
	binfo->disk_inode.inode_number = ino;
	binfo->disk_inode.magic = _BRIEFS_INODE_MAGIC;
	/* Mirror the authoritative VFS mode: inode_init_owner() may have added
	 * S_ISGID for a directory created in a setgid parent. */
	binfo->disk_inode.filemode = inode->i_mode;
	binfo->disk_inode.uid = from_kuid(&init_user_ns, inode->i_uid);
	binfo->disk_inode.gid = from_kgid(&init_user_ns, inode->i_gid);
	binfo->disk_inode.filesize = 0;
	binfo->disk_inode.nlinks = is_dir ? 2 : 1;
	binfo->disk_inode.num_extents_inline = 0;
	binfo->disk_inode.num_extents_total = 0;
	/*
	 * Assign a random generation for stable NFS file handles. Stored in
	 * the on-disk inode (low 32 bits) and mirrored to the VFS inode so
	 * export_operations can validate handles against inode reuse. The
	 * full 64-bit field is journaled verbatim via JRN_INODE_FULL.
	 */
	binfo->disk_inode.generation = get_random_u32();
	inode->i_generation = (u32)binfo->disk_inode.generation;
	briefs_set_new_inode_times(inode, &binfo->disk_inode);

	if (is_dir) {
		binfo->disk_inode.parent_inode = dir->i_ino;

		inode->i_op = &briefs_dir_inode_ops;
		inode->i_fop = &briefs_dir_operations;
	} else if (S_ISREG(mode)) {
		inode->i_op = &briefs_file_inode_ops;
		inode->i_fop = &briefs_file_operations;
		inode->i_mapping->a_ops = briefs_get_file_aops();
	} else if (S_ISLNK(mode)) {
		inode->i_op = &briefs_symlink_inode_ops;
	} else if (S_ISBLK(mode) || S_ISCHR(mode) ||
		   S_ISFIFO(mode) || S_ISSOCK(mode)) {
		init_special_inode(inode, mode, rdev);
		binfo->disk_inode.rdev = rdev;
		/* Special inodes still need setattr/getattr (chmod, statx): without
		 * an i_op the VFS falls back to simple_setattr for chmod and a
		 * stale/generic getattr, which mishandles BrieFS timestamps (e.g.
		 * fchmod after mknod left ctime behind mtime -> generic/423). */
		inode->i_op = &briefs_file_inode_ops;
	}

	unlock_new_inode(inode);

	/* Inherit ACLs from the parent directory's default ACL.  Placed after
	 * unlock_new_inode so the fail_iget cleanup (iput on an unlocked inode)
	 * is correct; the inode is not yet linked into any directory, so the
	 * brief unlocked window is not concurrently reachable.  May adjust
	 * inode->i_mode (default ACL mask) and persists the ACL xattrs + the
	 * (possibly adjusted) mode.  The persist below then writes the final
	 * mode idempotently. */
	ret = briefs_init_acl(inode, dir);
	if (ret)
		goto fail_iget;

	/* Persist the on-disk inode.  The stamper is the NEW inode's own
	 * binfo (the lineage being persisted): stamping with the parent's
	 * counter put the parent's (large) sequence into this slot while
	 * the new inode's own counter was still 0, so every journal record
	 * for it stamped 1,2,3... was "older than the slot" and refused at
	 * replay -- an fsync'd create/mkdir/symlink/link could lose its
	 * durable state (2026-12-06 audit, the 455 family).
	 */
	ret = briefs_persist_disk_inode(dir->i_sb, ino, &binfo->disk_inode, false, binfo);
	if (ret)
		goto fail_iget;

	return inode;

fail_iget:
	briefs_journal_inode_free(bsi->journal, ino);
	briefs_free_inode_num(dir->i_sb, ino);
	iput(inode);
	return ERR_PTR(ret);
fail_inode:
	briefs_journal_inode_free(bsi->journal, ino);
	briefs_free_inode_num(dir->i_sb, ino);
	return ERR_PTR(ret);
}

/*
 * Abort a partially completed create/symlink/mknod operation.
 * Must be called after briefs_new_inode() succeeded and before d_instantiate().
 * If dir_add_logged is true, the directory entry was already journaled and
 * will be removed from disk with a compensating JRN_DIR_DEL record.
 */
void briefs_create_abort(struct super_block *sb, struct inode *dir,
                         struct inode *inode, const struct qstr *name,
                         bool dir_add_logged)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;

	if (name) {
		briefs_remove_dir_entry(dir, name->name, name->len);
		if (dir_add_logged)
			briefs_journal_dir_update(bsi->journal, dir->i_ino, 0,
						name->name, name->len, 1, 0);
	}

	/*
	 * Free the data/xattrs (free_inode_data flushes the xattr-cleared
	 * inode snapshot its xattr free queues) BEFORE logging
	 * JRN_INODE_FREE: replay applies ring records in order, and an
	 * INODE_FULL for the freed ino arriving after INODE_FREE would
	 * rewrite the on-disk slot of a freed inode number (replay_inode_full
	 * skips only magic-0/stale-generation slots; JRN_INODE_FREE frees
	 * just the bitmap bit).  JRN_INODE_FREE still precedes the actual
	 * number recycling in briefs_free_inode_num below.
	 */
	briefs_free_inode_data(inode);
	briefs_journal_inode_free(bsi->journal, inode->i_ino);
	briefs_free_inode_num(sb, inode->i_ino);
	iput(inode);
}

/*
 * Add a directory entry for a newly created inode and update the parent.
 * Returns 0 on success, negative errno on error.  On failure the inode is
 * rolled back and iput() is called, so the caller must not touch it again.
 */
int briefs_finish_create(struct inode *dir, struct dentry *dentry,
                          struct inode *inode, int link_delta)
{
	struct briefs_sb_info *bsi = dir->i_sb->s_fs_info;
	u8 ftype = (inode->i_mode & S_IFMT) >> 12;
	int ret;

	ret = briefs_add_dir_entry(dir, dentry->d_name.name, dentry->d_name.len,
				    inode->i_ino, ftype);
	if (ret) {
		pr_err("briefs: failed to add dir entry %pd: %d\n", dentry, ret);
		briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
		return ret;
	}

	/*
	 * Journal the new inode's full on-disk snapshot BEFORE the JRN_DIR_UPDATE
	 * that references it.  briefs_journal_sync() flushes only the journal
	 * region, not the bdev's inode/trie buffers, and briefs_persist_disk_inode()
	 * is sync=false, so the inode block written during create is not durable
	 * across a crash that hits before writeback.  The create path otherwise
	 * emits only JRN_INODE_ALLOC (whose replay merely reserves the inode
	 * number, ignoring the recorded mode) and a JRN_INODE_FULL for the parent
	 * directory; without this record, the next mount's replay leaves the new
	 * inode's block stale, so replay_dir_update()'s iget() of the inode (to
	 * read its file type) reads a stale/garbage mode and the directory entry is
	 * recorded with the wrong d_type.  Emitting it here (after the directory
	 * trie root is set for directories, and after inline/extent data is set
	 * for symlinks) captures the finalized inode; ordering it before
	 * JRN_DIR_UPDATE makes replay reconstruct the inode before it is iget()d.
	 * Replay is idempotent (replay_inode_full overwrites a fixed snapshot),
	 * so re-applying this when writeback also reached the block is harmless.
	 */
	{
		ret = briefs_journal_current_inode(bsi->journal, inode);
		if (ret) {
			pr_err("briefs: failed to journal new inode %lu: %d\n",
			       (unsigned long)inode->i_ino, ret);
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return ret;
		}
	}

	ret = briefs_journal_dir_add(bsi->journal, dir->i_ino, inode->i_ino, dentry, ftype);
	if (ret) {
		pr_err("briefs: failed to journal dir add %pd: %d\n", dentry, ret);
		briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
		return ret;
	}

	ret = briefs_update_parent_dir(dir, bsi,
					BRIEFS_DIR_ENTRY_PREFIX_LEN + dentry->d_name.len,
					link_delta);
	if (ret) {
		pr_err("briefs: failed to update parent dir after create: %d\n", ret);
		briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, true);
		return ret;
	}

	return 0;
}

/* briefs_write_inode - persist VFS inode to disk */
int briefs_write_inode(struct inode *inode, struct writeback_control *wbc) {
	struct briefs_sb_info *bsi;
	struct briefs_inode_info *binfo;
	struct briefs_disk_inode *disk_inode, local_di;
	struct buffer_head *bh;
	struct mutex *block_lock;
	unsigned seq;
	int ret = 0;

	if (!inode)
		return -EINVAL;

	bsi = inode->i_sb->s_fs_info;
	binfo = briefs_i(inode);
	block_lock = briefs_inode_block_lock(inode->i_sb, inode->i_ino);

	pr_debug("briefs: write_inode %lu\n", (unsigned long)inode->i_ino);

	/*
	 * Serialize read-modify-write cycles on the shared 4K inode block.
	 * BrieFS packs 8 inodes per block; without this serialization a writer
	 * that copies back its private snapshot between another writer's snapshot
	 * and copy-back can overwrite that sibling inode's slot, losing its size
	 * or extent updates (generic/048 sync+shutdown size bug).  The buffer
	 * lock alone cannot cover the whole RMW because journaling may trigger a
	 * checkpoint that calls sync_blockdev() and would deadlock waiting on
	 * the locked buffer.
	 */
	mutex_lock(block_lock);

	bh = briefs_read_inode_block(inode->i_sb, inode->i_ino, &disk_inode);
	if (IS_ERR(bh)) {
		ret = PTR_ERR(bh);
		goto out_unlock;
	}

	/*
	 * Snapshot the current on-disk inode slot under the buffer lock.  The
	 * shared block can have writeback submitted while we prepare our update;
	 * working on a private copy prevents a concurrent writeback from capturing
	 * a partially-modified buffer.
	 */
	ret = briefs_inode_rmw_begin(inode->i_sb, inode, bh, "write inode");
	if (ret)
		goto out_release;
	memcpy(&local_di, disk_inode, sizeof(local_di));
	unlock_buffer(bh);

	/* Sync VFS timestamp and size fields into in-memory copy first */
	briefs_sync_inode_times(inode, &binfo->disk_inode);
	binfo->disk_inode.filesize = inode->i_size;

	/*
	 * Copy in-memory disk_inode to the local on-disk copy, converting to
	 * little endian. Use a seqcount retry loop to ensure we don't persist
	 * a partially-updated extent list if briefs_append_extent or another
	 * extent writer is in progress concurrently.
	 */
	do {
		seq = read_seqcount_begin(&binfo->extent_seq);
		briefs_cpu_inode_to_disk(&binfo->disk_inode, &local_di);
		/* Update VFS-derived fields after the copy */
		local_di.filemode = cpu_to_le32(inode->i_mode);
		local_di.uid = cpu_to_le32(from_kuid(&init_user_ns, inode->i_uid));
		local_di.gid = cpu_to_le32(from_kgid(&init_user_ns, inode->i_gid));
		local_di.filesize = cpu_to_le64(inode->i_size);
		local_di.nlinks = cpu_to_le32(inode->i_nlink);
	} while (read_seqcount_retry(&binfo->extent_seq, seq));

	/* Mirror the VFS-derived fields back into the in-memory disk inode so
	 * binfo->disk_inode stays the source of truth.  Without this, a later
	 * operation that journals from binfo->disk_inode (dir create/unlink, punch,
	 * etc.) would emit stale uid/gid/mode/nlink captured before this chown/
	 * chmod, and the last journal record before a crash wins on replay
	 * (generic/547).  These fields are not extent-seq-protected, so a plain
	 * write outside the retry loop is safe; cpu_inode_to_disk above already
	 * snapshotted the extent fields under the seqcount.
	 */
	briefs_sync_inode_fields(inode, &binfo->disk_inode);

	/*
	 * Materialization stamp: this direct slot write is the newest
	 * durable copy of the inode's state, so it takes the next value of
	 * the same per-inode counter the journal captures use (see
	 * briefs_snapshot_disk_inode and the snapshot_seq comment in
	 * briefs_format.h).  write_inode writes the slot through its own
	 * RMW rather than briefs_persist_disk_inode, so it must stamp
	 * itself or the slot would read as older than every journal record
	 * and replay could regress it with a stale one.  Stamp the local
	 * copy AND mirror it back into the live disk_inode so the next
	 * capture's copy carries it too.
	 */
	{
		u64 stamp = atomic64_inc_return(&binfo->snap_stamp);

		local_di.snapshot_seq = cpu_to_le64(stamp);
		binfo->disk_inode.snapshot_seq = stamp;
	}

	/*
	 * Log the complete on-disk inode snapshot for crash recovery.
	 * This captures extent metadata, timestamps, mode, nlink, and the
	 * trie root in a single record.
	 *
	 * Journal a FRESH capture, not @local_di: a writeback thread can
	 * be delayed between the capture above and this store, and the
	 * delayed copy would then be journaled as a stale snapshot whose
	 * record lands after a newer one in the ring -- replay's
	 * last-wins restores the stale state over the durable fresh slot
	 * (generic/455).  A capture taken here, at store time, is
	 * current, so the pending queue can never write a stale record
	 * even when the writeback thread is delayed.  The VFS-derived
	 * fields are current in disk_inode here: the mirror above just
	 * synced them.
	 */
	{
		struct briefs_inode jsnap;
		struct briefs_disk_inode jdi;

		briefs_snapshot_disk_inode(inode, &jsnap);
		briefs_cpu_inode_to_disk(&jsnap, &jdi);
		briefs_journal_inode_full(bsi->journal, inode, &jdi);
	}

	/*
	 * Copy the finalized local snapshot into the shared buffer and re-dirty
	 * it.  Re-take the buffer lock so no new writeback of the block can be
	 * submitted between the copy and mark_buffer_dirty(), and so we can detect
	 * a concurrent failed writeback (end_buffer_async_write() cleared
	 * BH_Uptodate, e.g. generic/753 dm-error sudden death).  If the buffer is
	 * !uptodate, propagate -EIO instead of re-dirtying a broken buffer; the
	 * journal record above preserves the change for replay, and writeback
	 * retries once the device recovers.
	 */
	ret = briefs_inode_rmw_begin(inode->i_sb, inode, bh, "write inode");
	if (ret)
		goto out_release;
	memcpy(disk_inode, &local_di, sizeof(local_di));
	briefs_mark_buffer_dirty(bh, inode->i_sb);
	unlock_buffer(bh);

out_release:
	brelse(bh);
out_unlock:
	mutex_unlock(block_lock);
	return ret;
}
/* briefs_alloc_inode - allocate a VFS inode (called by VFS inode cache) */
struct inode *briefs_alloc_vfs_inode(struct super_block *sb) {
	struct briefs_inode_info *binfo;

	binfo = alloc_inode_sb(sb, briefs_inode_cachep, GFP_KERNEL);
	if (!binfo)
		return NULL;

	/*
	 * Re-initialize the VFS inode's list_heads on every allocation.
	 * The slab ctor (briefs_init_once -> inode_init_once) zeroes these and
	 * runs INIT_LIST_HEAD on them, but slab constructors execute only when an
	 * object is first created in a fresh slab page, NOT when a freed slot is
	 * reused from the freelist.  A reused briefs_inode_info therefore carries
	 * stale i_lru/i_io_list/i_wb_list/i_sb_list from the previous occupant.
	 *
	 * During normal operation this is harmless: every inode is added to the
	 * superblock's inode LRU (which links i_lru) before it can be evicted, so
	 * iput_final never observes a stale i_lru.  But journal replay runs inside
	 * fill_super, BEFORE SB_ACTIVE is set.  iput_final() then cannot take its
	 * __inode_add_lru early-return path (which requires SB_ACTIVE) and instead
	 * falls into the evict branch:
	 *
	 *     if (!list_empty(&inode->i_lru)) inode_lru_list_del(inode);
	 *
	 * A stale i_lru (next != &i_lru) makes list_empty() return false, and
	 * list_lru_del() trips list-debug ("next is NULL" BUG) on the stale node.
	 * Re-initializing the list_heads here makes eviction of a freshly-iget'd
	 * inode during replay safe regardless of slab reuse state.  iget_locked()
	 * subsequently list_add()s i_sb_list onto sb->s_inodes, which overwrites
	 * the self-init cleanly (and the self-init avoids orphaning a stale node
	 * from some freed list).
	 */
	INIT_LIST_HEAD(&binfo->vfs_inode.i_lru);
	INIT_LIST_HEAD(&binfo->vfs_inode.i_io_list);
	INIT_LIST_HEAD(&binfo->vfs_inode.i_wb_list);
	INIT_LIST_HEAD(&binfo->vfs_inode.i_sb_list);

	seqcount_init(&binfo->extent_seq);
	mutex_init(&binfo->trie_lock);
	init_rwsem(&binfo->extent_lock);
	init_rwsem(&binfo->xattr_sem);
	mutex_init(&binfo->btree_dirty_lock);
	xa_init(&binfo->btree_dirty_nodes);
	binfo->btree_dirty_degraded = false;
	binfo->trie_gen = 0;
	/* Slab reuse: the materialization counter must start at 0 (the
	 * slab ctor does not zero briefs_inode_info; a stale counter would
	 * stamp journal captures out of order vs the loaded slot).  The
	 * read path re-bases it above the on-disk stamp.
	 */
	atomic64_set(&binfo->snap_stamp, 0);
	/*
	 * The slab ctor (briefs_init_once) only inits the VFS inode; it does not
	 * zero the rest of briefs_inode_info, so on slab reuse cached_max_end would
	 * be stale. 0 = unknown/empty -> briefs_get_block skips the fast path.
	 */
	binfo->cached_max_end = 0;
	/*
	 * Same slab-reuse hazard: the unwritten-extent metadata reservation
	 * fields must start at 0 (no outstanding fallocated unwritten extents).
	 * A stale non-zero meta_reserve would make briefs_drop_unwritten_reserve
	 * (called from briefs_free_inode_data on evict) subtract garbage from
	 * the global bsi->alloc.meta_shield, underflowing it to ~U64_MAX so every
	 * data allocation sees free_count <= meta_shield -> ENOSPC (generic/011,
	 * 032, 092, 521, 616).  See briefs_raise_unwritten_reserve in alloc.c.
	 */
	binfo->unwritten_res_blocks = 0;
	binfo->meta_reserve = 0;
	/*
	 * Same slab-reuse hazard: trie_pool_seeded must start false so the first
	 * replay_dir_update() for this dir seeds its partial-page pool.  A stale
	 * true value (left by a prior dir that was seeded) would skip seeding,
	 * leaving the pool empty and forcing re-derivation to page_init where the
	 * live path reused a free slot -> -ENOSPC on a full fs (generic/475).
	 */
	binfo->trie_pool_seeded = false;
	/*
	 * Same slab-reuse hazard: the pending-snapshot state must start clean.
	 * A stale has_pending_journal_snapshot=true from a previous occupant
	 * would make flush paths memcpy garbage from the stale slot into a
	 * JRN_INODE_FULL record, and a stale (non-self) pending_snap_list node
	 * would corrupt the journal's pending_snapshots list at the first
	 * list_add/list_del. Producers re-init the slot contents themselves;
	 * only the flag and the list node need zeroing here.
	 */
	binfo->has_pending_journal_snapshot = false;
	INIT_LIST_HEAD(&binfo->pending_snap_list);
	return &binfo->vfs_inode;
}
/* briefs_free_inode - free a VFS inode (called by VFS inode cache) */
void briefs_free_inode(struct inode *inode) {
	struct briefs_inode_info *binfo = briefs_i(inode);

	/*
	 * Deliberately does NOT touch the journal: this runs in the inode
	 * cache's RCU callback, which can outlive briefs_kill_sb's kfree of
	 * s_fs_info (mainline free_inode callbacks follow the same rule).
	 * The pending-snapshot lifecycle is handled entirely upstream of
	 * here: briefs_evict_inode -- which always runs before free_inode in
	 * the VFS dispose path -- dequeues and writes any pending snapshot,
	 * and the only no-evict destroy path (iget_failed) disposes inodes
	 * that were never handed to a producer and whose pending state was
	 * cleared by briefs_alloc_vfs_inode.
	 *
	 * Tripwire: a queued pending_snap_list node surviving to here means
	 * some producer journalized the inode AFTER the evict-time flush --
	 * the node is about be re-initialized by slab reuse while still linked
	 * in the journal's pending_snapshots list, and the next sync-entry
	 * drain will trip list-debug on it (the generic/066 umount BUG).
	 * Nothing here can fix it (the journal may already be freed); scream
	 * so the offending producer path is findable from dmesg.
	 */
	if (binfo->has_pending_journal_snapshot ||
	    !list_empty(&binfo->pending_snap_list))
		pr_emerg_ratelimited(
			"briefs: inode %lu freed with pending snapshot (flag=%d linked=%d)\n",
			(unsigned long)binfo->vfs_inode.i_ino,
			binfo->has_pending_journal_snapshot,
			!list_empty(&binfo->pending_snap_list));

	xa_destroy(&binfo->btree_dirty_nodes);
	mutex_destroy(&binfo->btree_dirty_lock);
	kmem_cache_free(briefs_inode_cachep, binfo);
}
/* briefs_iget - get an inode by number */
/*
 * briefs_read_and_fill_inode - read a freshly-allocated (I_NEW) inode from disk
 * and populate its VFS fields. Does not call unlock_new_inode; the caller owns
 * that. Returns 0 on success or a negative errno on failure.
 */
static int briefs_read_and_fill_inode(struct inode *inode)
{
	struct briefs_inode_info *binfo;
	struct buffer_head *bh;
	struct briefs_disk_inode *disk_inode;
	struct briefs_inode cpu_di;
	struct super_block *sb = inode->i_sb;
	u64 ino = inode->i_ino;

	/* Read inode from disk */
	bh = briefs_read_inode_block(sb, ino, &disk_inode);
	if (IS_ERR(bh)) {
		pr_err("briefs: unable to read inode block for ino %llu\n", ino);
		return -EIO;
	}

	briefs_disk_inode_to_cpu(disk_inode, &cpu_di);

	if (cpu_di.magic != _BRIEFS_INODE_MAGIC) {
		/* magic == 0 means the inode number is free (the block was zeroed
		 * by briefs_free_inode_num). That is a legitimate condition for a
		 * stale NFS file handle, not corruption — stay silent. Only a
		 * nonzero-garbage magic indicates real on-disk corruption. */
		if (cpu_di.magic != 0)
			pr_err("briefs: invalid inode magic for ino %llu: 0x%08llx\n", ino, cpu_di.magic);
		brelse(bh);
		return -EINVAL;
	}

	/* Copy disk inode to VFS inode */
	binfo = briefs_i(inode);
	memcpy(&binfo->disk_inode, &cpu_di, sizeof(struct briefs_inode));
	binfo->inode_number = ino;

	/*
	 * Re-base the materialization counter at the loaded image's stamp
	 * so every in-mount capture/persist stamps strictly higher than
	 * anything already on disk or in the journal for this inode
	 * lineage (see the snapshot_seq comment in briefs_format.h).
	 */
	atomic64_set(&binfo->snap_stamp, cpu_di.snapshot_seq);

	/* Set VFS inode fields from disk inode */
	inode->i_mode = cpu_di.filemode;
	inode->i_uid = make_kuid(&init_user_ns, cpu_di.uid);
	inode->i_gid = make_kgid(&init_user_ns, cpu_di.gid);
	inode->i_size = cpu_di.filesize;
	inode->i_blocks = briefs_compute_i_blocks_unlocked(sb, binfo);

	set_nlink(inode, cpu_di.nlinks);

	/* Restore generation for NFS file-handle validation. */
	inode->i_generation = (u32)cpu_di.generation;

	inode->i_atime_sec = cpu_di.atime_sec;
	inode->i_atime_nsec = cpu_di.atime_nsec;
	inode->i_mtime_sec = cpu_di.mtime_sec;
	inode->i_mtime_nsec = cpu_di.mtime_nsec;
	inode->i_ctime_sec = cpu_di.ctime_sec;
	inode->i_ctime_nsec = cpu_di.ctime_nsec;

	/* Birth time for statx STATX_BTIME. */
	/* Apply user-visible chattr flags to VFS inode flags. */
	briefs_apply_inode_flags(inode);

	/* Set VFS operations based on inode type */
	if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &briefs_dir_inode_ops;
		inode->i_fop = &briefs_dir_operations;
		/* A freshly loaded directory is usually getdents()ed right
		 * after it is looked up; start reading its trie root page
		 * now so the first readdir does not stall on it cold, and
		 * schedule the whole-directory prefetch cascade in case the
		 * readdir pipeline never fired for this directory (direct
		 * open of a deep path, or a pipeline miss). */
		if (!TRIE_REF_IS_NULL(cpu_di.dir_trie_root) &&
		    briefs_block_in_range(sb, TRIE_REF_BLOCK(cpu_di.dir_trie_root))) {
			sb_breadahead(sb, TRIE_REF_BLOCK(cpu_di.dir_trie_root));
			briefs_trie_prefetch_dir_async(sb, cpu_di.dir_trie_root);
		}
	} else if (S_ISREG(inode->i_mode)) {
		inode->i_op = &briefs_file_inode_ops;
		inode->i_fop = &briefs_file_operations;
		inode->i_mapping->a_ops = briefs_get_file_aops();
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &briefs_symlink_inode_ops;
		/* no i_fop for symlinks */
	} else if (S_ISBLK(inode->i_mode) || S_ISCHR(inode->i_mode) ||
		   S_ISFIFO(inode->i_mode) || S_ISSOCK(inode->i_mode)) {
		init_special_inode(inode, inode->i_mode, cpu_di.rdev);
		inode->i_op = &briefs_file_inode_ops;
	}

	brelse(bh);
	return 0;
}

/*
 * iget5 callbacks for generation-checked inode lookup. iget5_locked, unlike
 * iget_locked, does NOT set inode->i_ino for us — the set callback must — so
 * we carry both the inode number and the desired generation through @data in
 * this small struct. Generation 0 means "wildcard" (do not validate), used by
 * internal callers that have no handle generation to check against. The struct
 * lives on the caller's stack; iget5_locked runs test/set synchronously, so it
 * is valid for the lifetime of the call.
 */
struct briefs_iget5_data {
	u64 ino;
	u32 gen;
};

static int briefs_iget5_test(struct inode *inode, void *data)
{
	struct briefs_iget5_data *d = data;

	if (d->gen == 0)
		return 1;
	return inode->i_generation == d->gen;
}

static int briefs_iget5_set(struct inode *inode, void *data)
{
	struct briefs_iget5_data *d = data;

	inode->i_ino = d->ino;
	return 0;
}

struct inode *briefs_iget(struct super_block *sb, u64 ino) {
	struct inode *inode;
	struct briefs_sb_info *bsi;

	pr_debug("briefs: iget inode %llu\n", ino);

	bsi = sb->s_fs_info;
	if (!bsi || !bsi->sb) {
		pr_err("briefs: no sb_info for ino %llu\n", ino);
		return ERR_PTR(-EIO);
	}

	/* iget_locked sets inode->i_ino from @ino for us, so the I_NEW read
	 * path sees the correct number. No generation check on this path. */
	inode = iget_locked(sb, ino);
	if (!inode) {
		pr_err("briefs: iget_locked failed\n");
		return ERR_PTR(-ENOMEM);
	}

	if (briefs_compat_inode_state(inode) & I_NEW) {
		int ret = briefs_read_and_fill_inode(inode);
		if (ret) {
			unlock_new_inode(inode);
			iput(inode);
			return ERR_PTR(ret);
		}
		unlock_new_inode(inode);
	}

	return inode;
}

/*
 * briefs_iget_with_gen - look up an inode by number, validating its generation
 * against @gen for NFS file-handle safety. If @gen is 0, behaves like
 * briefs_iget (no validation). A cached inode whose generation matches is
 * reused without a disk read; a mismatch (cached or freshly read from disk)
 * yields -ESTALE so stale handles are rejected rather than resolving to a
 * different file that reused the inode number.
 */
struct inode *briefs_iget_with_gen(struct super_block *sb, u64 ino, u32 gen)
{
	struct briefs_iget5_data data = { .ino = ino, .gen = gen };
	struct inode *inode;
	struct briefs_sb_info *bsi;
	int ret;

	bsi = sb->s_fs_info;
	if (!bsi || !bsi->sb) {
		pr_err("briefs: no sb_info for ino %llu\n", ino);
		return ERR_PTR(-EIO);
	}

	/*
	 * Reject a freed/invalid handle BEFORE iget5_locked() hashes a phantom
	 * VFS inode for it.  iget5_locked() inserts a newly-allocated inode into
	 * the inode hash before the caller fills it; if the fill then fails (the
	 * on-disk block was zeroed when the inode was freed, so the magic check
	 * in briefs_read_and_fill_inode() fails), the inode is left with the
	 * default i_nlink=1 (inode_init_always) and BrieFS's default
	 * generic_drop_inode (which only evicts i_nlink==0 or unhashed inodes)
	 * parks it on the LRU, still findable by iget_locked().  A subsequent
	 * briefs_alloc_inode() reuse of the freed number then collides with the
	 * phantom in briefs_new_inode()'s iget_locked() and returns a spurious
	 * -EEXIST — observed as rmdir of a directory whose NFS handle was
	 * encoded, followed by re-creation of the same name, failing with
	 * EEXIST while the on-disk trie is clean (generic/467).  Peeking the
	 * on-disk magic first returns -ESTALE without ever hashing a phantom.
	 *
	 * Only real file handles carry a generation to validate (gen != 0);
	 * internal callers pass gen == 0 with a trusted inode number and keep
	 * the existing path.  ino == 0 is never a valid inode number.
	 */
	if (gen != 0) {
		struct buffer_head *bh;
		struct briefs_disk_inode *di;
		struct briefs_inode cpu_di;

		if (ino == 0)
			return ERR_PTR(-ESTALE);
		bh = briefs_read_inode_block(sb, ino, &di);
		if (IS_ERR(bh))
			return ERR_PTR(-EIO);
		briefs_disk_inode_to_cpu(di, &cpu_di);
		brelse(bh);
		if (cpu_di.magic != _BRIEFS_INODE_MAGIC)
			return ERR_PTR(-ESTALE);
	}

	inode = iget5_locked(sb, ino, briefs_iget5_test, briefs_iget5_set, &data);
	if (!inode)
		return ERR_PTR(-ENOMEM);

	if (briefs_compat_inode_state(inode) & I_NEW) {
		ret = briefs_read_and_fill_inode(inode);
		if (ret) {
			unlock_new_inode(inode);
			iput(inode);
			return ERR_PTR(ret);
		}
		unlock_new_inode(inode);
	}

	/* Validate generation for both the cached-match and fresh-read paths.
	 * A mismatch means the inode number was reused after the handle was
	 * taken — reject it as stale. */
	if (gen != 0 && inode->i_generation != gen) {
		pr_warn("briefs: stale handle for ino %llu: gen %u != %u\n",
			ino, inode->i_generation, gen);
		iput(inode);
		return ERR_PTR(-ESTALE);
	}

	return inode;
}
/* briefs_evict_inode - cleanup inode on eviction */
void briefs_evict_inode(struct inode *inode) {
	pr_debug("briefs: evict_inode inode %lu\n", (unsigned long)inode->i_ino);

	/*
	 * P1 dirty-node tracking: drain any still-tracked dirty tree nodes
	 * before the inode leaves memory. The drain is what guarantees an
	 * empty set means "every referenced node is durable": without this,
	 * a node dirtied on an error path that never reached a
	 * briefs_journal_inode_full() drain could survive eviction in the
	 * journal-owned set, and a later iget of the same inode number
	 * would see a clean set while the journal still holds the unsynced
	 * buffer -- its next snapshot could then reference a block the
	 * drain skipped. Errors are ignored (the evict cannot fail); the
	 * buffer stays pinned in the journal-owned set, so a write failure
	 * still surfaces at flush_owned time.
	 */
	if (briefs_sb(inode->i_sb)->journal)
		briefs_btree_drain_dirty(briefs_i(inode), inode->i_sb);

	/*
	 * Flush any pending JRN_INODE_FULL snapshot before the inode leaves
	 * cache, and BEFORE free_inode_data journals the INODE_FREE/extent
	 * records: for a deleted inode the window must read
	 * [final snapshot ... INODE_FREE] in that order, so replay applies the
	 * snapshot and then removes the inode rather than resurrecting it from
	 * stale pre-op state (generic/066 family). For an evicted-but-still-
	 * linked inode this writes the snapshot its producer deferred, so a
	 * later sync cannot commit the op's immediate records without it.
	 * Errors are ignored like the drain above: the evict cannot fail, and
	 * a journal write failure is terminal for the fs anyway.
	 */
	if (briefs_sb(inode->i_sb)->journal) {
		struct briefs_journal *j = briefs_sb(inode->i_sb)->journal;

		briefs_flush_inode_pending_journal_snapshot(j, inode);
	}

	/*
	 * Truncate the page cache first — this releases all folios and
	 * their buffer_heads before we free the backing blocks.  The order
	 * matters: free_inode_data clears the block allocator's bits for
	 * the extents, and if buffer_heads still reference those blocks,
	 * a later reclaim of those stale folios will find
	 * use-after-freed buffer_head chains.
	 */
	truncate_inode_pages_final(&inode->i_data);

	/* When nlink drops to 0, free allocated blocks and the inode number */
	if (inode->i_nlink == 0) {
		briefs_free_inode_data(inode);
		briefs_free_inode_num(inode->i_sb, inode->i_ino);
	}
	clear_inode(inode);
}
/* briefs_alloc_inode - allocate a new inode number using the bitmap pyramid */
u64 briefs_alloc_inode(struct super_block *sb) {
	struct briefs_sb_info *bsi = sb->s_fs_info;

	briefs_stat_inc(bsi, inode_alloc_calls);
	u64 inum = briefs_alloc_block(&bsi->inode_alloc);
	if (inum == 0) {
		pr_err("briefs: no free inodes\n");
		return 0;
	}
	/* inum is 0-based index, convert to 1-based inode number */
	u64 ino = inum + 1;
	pr_debug("briefs: allocated inode %llu\n", ino);
	return ino;
}
void briefs_free_inode_num(struct super_block *sb, u64 ino) {
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_inode zero_di = {0};

	if (ino == 0)
		return;

	briefs_stat_inc(bsi, inode_free_calls);

	/*
	 * Zero out the inode on disk so fsck doesn't see a "free" inode with
	 * valid magic.  This is metadata bookkeeping, not a durability boundary,
	 * so just mark the buffer dirty and let the block cache write it back.
	 */
	briefs_persist_disk_inode(sb, ino, &zero_di, false, NULL);

	/*
	 * Log the inode free before recycling the number.  This lets replay free
	 * the inode bitmap bit even if the later zero/persist is lost.
	 */
	briefs_journal_inode_free(bsi->journal, ino);

	briefs_free_block(&bsi->inode_alloc, ino - 1);
	pr_debug("briefs: freed inode %llu\n", ino);
}
