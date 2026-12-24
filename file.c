/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Briefs VFS operations */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fsnotify.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/statfs.h>
#include <linux/slab.h>
#include <linux/sched/signal.h>
#include <linux/buffer_head.h>
#include <linux/seqlock.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/migrate.h>
#include <linux/fileattr.h>
#include <linux/posix_acl.h>
#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"
#include "briefs_debug.h"
#include "briefs_iomap.h"
#include "briefs_exchange.h"

/* Not declared in the headers on 6.12. */
extern void generic_fill_statx_attr(struct inode *inode, struct kstat *stat);

/* address_space_operations wrappers (kernel 6.12 folio-based APIs). */

/*
 * BrieFS regular-file data path: iomap.  Buffered read/write, writeback, and
 * folio reclaim all go through iomap (briefs_iomap_aops); no buffer_head ever
 * attaches to a data folio, so there is no iomap-read / buffer_head-write bio
 * mix on shared pages (the combination that crashed the kernel when only read
 * was moved to iomap).  Metadata stays on buffer_head regardless.
 */
const struct address_space_operations *briefs_get_file_aops(void)
{
	return &briefs_iomap_aops;
}

/* briefs_fsync - sync file data and metadata to disk */
int briefs_fsync(struct file *file, loff_t start, loff_t end, int datasync) {
	struct inode *inode = file->f_mapping->host;
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	int ret;

	/* A forced shutdown (XFS_IOC_GOINGDOWN, metadata write error, or block
	 * device removal) is a terminal error state, not a deliberate read-only
	 * transition.  fsync must return -EIO, matching XFS's xfs_file_fsync; the
	 * SB_RDONLY bit that briefs_force_shutdown also sets would otherwise let
	 * the journal-write path surface -EROFS (generic/623). */
	if (briefs_sb_shutdown(inode->i_sb))
		return -EIO;

	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;

	ret = sync_inode_metadata(inode, 1);
	if (ret)
		return ret;

	/* Phase 3a: Capture a fresh inode snapshot after data writeback completes
	 * so the JRN_INODE_FULL record reflects the current state (extent list +
	 * size), not any stale pending state. Queue it through the standard
	 * pending mechanism (briefs_journal_inode_full updates the slot under
	 * pending_snap_lock, superseding any stale snapshot, and drains this
	 * inode's dirtied B-tree index blocks first); the journal sync below
	 * flushes the whole pending queue at its entry, so this fsync's commit
	 * covers the snapshot. Writing the record directly here would race the
	 * pending-slot producers, leaving the slot stale and replaying a stale
	 * inode over this fsync's state.
	 */
	ret = briefs_journal_current_inode(bsi->journal, inode);
	if (ret)
		return ret;

	/*
	 * Flush the journal, then drain the journal-owned pinned metadata set.
	 * Both unconditionally.  The queued snapshot above is written into the
	 * ring by the sync's entry drain, so it is covered by this fsync's
	 * commit.  The old j->dirty gate was a race against a concurrent
	 * checkpoint: the record writes set j->dirty, but a checkpoint running
	 * between that write and the check clears it -- and the sync was
	 * skipped along with its metadata flush, returning with this fsync's
	 * pinned btree nodes and inode-table block still unwritten.  The
	 * checkpoint's SB write had meanwhile retired the covering records
	 * (log_end advanced past them), so the mark cut at this fsync's return
	 * shows a stale extent map next to an empty live journal range: replay
	 * cannot reconstruct the state the fsync promised (generic/455 md5
	 * mismatch).  An explicit flush_owned() is needed in addition to the
	 * sync because __briefs_journal_sync_locked() itself early-outs on
	 * !j->dirty.  Both calls are cheap no-ops when nothing is pending.
	 */
	if (bsi->journal) {
		ret = briefs_journal_sync(bsi->journal);
		if (ret)
			return ret;
		ret = briefs_journal_flush_owned(bsi->journal);
		if (ret)
			return ret;
	}

	/*
	 * Issue a drive-level flush.  In older kernels sync_blockdev() also did
	 * this, but since Linux 6.12 it only flushes the block device's page-cache
	 * mapping and no longer submits a REQ_PREFLUSH bio.  Without this explicit
	 * flush, volatile-cache devices (and the dm-log-writes test target, which
	 * only logs writes once a flush/FUA moves them out of its unflushed queue)
	 * can reorder or omit the data/metadata writes that fsync(2) is supposed
	 * to make durable, causing generic/455 crash-replay md5 mismatches.
	 * briefs_order_flush() serializes this with every other BrieFS flush so
	 * the replay log order cannot invert (generic/455).
	 */
	ret = briefs_order_flush(inode->i_sb);
	if (ret)
		return ret;

	return 0;
}
/* Open file */
int briefs_open(struct inode *inode, struct file *file) {
	pr_debug("briefs: open inode %lu\n", (unsigned long)inode->i_ino);

	/* Direct I/O is handled by the iter functions (briefs_read_iter /
	 * briefs_write_iter route IOCB_DIRECT to iomap_dio_rw); nothing to do
	 * here.  The aops .direct_IO is noop_direct_IO, only there so dentry_open()
	 * allows O_DIRECT opens; the iomap DIO path bypasses the aops
	 * write_begin/end.
	 *
	 * FMODE_NOWAIT: every blocking point in the read/write paths honors
	 * IOCB_NOWAIT (read: inode_trylock[_shared] + -EAGAIN; write: extent
	 * DIO trylocks, buffered/inline refuse with -EOPNOTSUPP), so the file
	 * may be declared nowait-capable.  Without this bit io_uring's
	 * io_file_supports_nowait() fails and every io_uring DIO request is
	 * punted to an io-wq worker instead of being submitted inline
	 * (ext4_file_open sets the same bit for the same reason).
	 */
	file->f_mode |= FMODE_NOWAIT;
	return 0;
}
/* Release file */
int briefs_release(struct inode *inode, struct file *file) {
	pr_debug("briefs: release inode %lu\n", (unsigned long)inode->i_ino);
	return 0;
}

/*
 * briefs_ioctl - file and directory ioctl handler.
 *
 * BrieFS carries no xfs-style extended inode attributes (xflags, extsize,
 * projid, CoW extent size), so the one ioctl userspace routinely issues that
 * we must answer is FS_IOC_FSGETXATTR: xfs_io(1)'s `stat` command issues it on
 * every stat call, and on ENOTTY prints "FS_IOC_GETXATTR: Inappropriate ioctl
 * for device" to stderr.  That stderr is not stripped by tests that filter
 * only stdout (generic/169's _show_wrote_and_stat_only, generic/420's
 * `grep -F stat.size`), so the error line leaks into the compared output and
 * fails tests whose data is otherwise correct.  Return a zeroed fsxattr so
 * xfs_io prints the (stdout, filtered) fsx fields and emits no error line.
 *
 * FS_IOC_{GET,SET}FLAGS and FS_IOC_FS{GET,SET}XATTR are now handled by the VFS
 * through inode_operations::fileattr_get / fileattr_set, so this handler also
 * answers BRIEFS_IOC_GOINGDOWN, FITRIM (no super_op trim hook; handled here),
 * and FS_IOC_{GET,SET}FSLABEL (the on-disk label lives in the superblock),
 * rejecting anything else with -ENOTTY.
 */
long briefs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct inode *inode = file_inode(file);
	u32 flags;
	int ret;

	switch (cmd) {
	case BRIEFS_IOC_GOINGDOWN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (get_user(flags, (__u32 __user *)arg))
			return -EFAULT;
		/*
		 * mnt_want_write_file() returns -EROFS on a read-only mount
		 * WITHOUT taking a writer ref.  Pair mnt_drop_write_file() only
		 * with a successful want_write -- an unbalanced drop corrupts
		 * the mount writer count and triggers WARN_ON(mnt_get_writers)
		 * at umount (generic/599).  Allow an idempotent shutdown on an
		 * already read-only filesystem by proceeding past the -EROFS.
		 */
		ret = mnt_want_write_file(file);
		if (ret && ret != -EROFS)
			return ret;
		if (!ret) {
			int r2 = briefs_shutdown(inode->i_sb, flags);
			mnt_drop_write_file(file);
			return r2;
		}
		return briefs_shutdown(inode->i_sb, flags);

	case FITRIM:
	{
		struct super_block *sb = inode->i_sb;
		struct briefs_sb_info *bsi = sb->s_fs_info;
		struct fstrim_range range;

		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (!bdev_max_discard_sectors(sb->s_bdev))
			return -EOPNOTSUPP;
		/*
		 * norecovery mounts skip journal replay and present possibly
		 * stale free-space metadata; discarding from that would free
		 * blocks still referenced by the unreplayed journal.  Refuse,
		 * mirroring ext4/xfs (generic/537).
		 */
		if (bsi->mount_flags & BRIEFS_MF_NORECOVERY)
			return -EROFS;
		if (copy_from_user(&range, (struct fstrim_range __user *)arg,
				   sizeof(range)))
			return -EFAULT;
		ret = briefs_trim_fs(sb, &range);
		if (ret)
			return ret;
		if (copy_to_user((struct fstrim_range __user *)arg, &range,
				 sizeof(range)))
			return -EFAULT;
		return 0;
	}

	case FS_IOC_GETFSLABEL:
	{
		struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
		char label[FSLABEL_MAX] = {};

		lock_buffer(bsi->sb_bh);
		memcpy(label, bsi->sb->label, sizeof(bsi->sb->label));
		unlock_buffer(bsi->sb_bh);
		/* label[64] is null-padded, not terminated; the zeroed 256-byte
		 * buffer guarantees termination for userspace. */
		if (copy_to_user((char __user *)arg, label, sizeof(label)))
			return -EFAULT;
		return 0;
	}

	case FS_IOC_SETFSLABEL:
	{
		struct super_block *sb = inode->i_sb;
		struct briefs_sb_info *bsi = sb->s_fs_info;
		char label[FSLABEL_MAX];
		size_t len;

		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (copy_from_user(label, (char __user *)arg, sizeof(label)))
			return -EFAULT;
		len = strnlen(label, sizeof(label));
		/* BrieFS stores the label in a fixed 64-byte, null-padded field
		 * (not null-terminated), so 64 chars is the most it can hold. */
		if (len > sizeof(bsi->sb->label))
			return -EINVAL;
		ret = mnt_want_write_file(file);
		if (ret)
			return ret;
		memset(label + len, 0, sizeof(label) - len);
		lock_buffer(bsi->sb_bh);
		memcpy(bsi->sb->label, label, sizeof(bsi->sb->label));
		unlock_buffer(bsi->sb_bh);
		briefs_sync_write_buffer(bsi->sb_bh, sb, "setlabel");
		mnt_drop_write_file(file);
		return 0;
	}

	case BRIEFS_IOC_EXCHANGE_RANGE:
		return briefs_ioc_exchange_range(file,
				(struct briefs_exchange_range __user *)arg);

	case BRIEFS_IOC_START_COMMIT:
		return briefs_ioc_start_commit(file,
				(struct briefs_commit_range __user *)arg);

	case BRIEFS_IOC_COMMIT_RANGE:
		return briefs_ioc_commit_range(file,
				(struct briefs_commit_range __user *)arg);

	case BRIEFS_IOC_SWAPEXT:
		return briefs_ioc_swapext(file,
				(struct briefs_swapext __user *)arg);

	default:
		return -ENOTTY;
	}
}

/*
 * briefs_fileattr_get - get user-visible inode flags (chattr/lsattr/statx).
 */
int briefs_fileattr_get(struct dentry *dentry, briefs_fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct briefs_inode_info *binfo = briefs_i(inode);
	u32 flags = binfo->disk_inode.user_flags & FS_COMMON_FL;

	if (!S_ISDIR(inode->i_mode))
		flags &= ~FS_DIRSYNC_FL;

	fileattr_fill_flags(fa, flags);
	fileattr_fill_xflags(fa, briefs_user_flags_to_xflags(flags));
	fa->fsx_extsize = 0;
	fa->fsx_nextents = binfo->disk_inode.num_extents_total;
	fa->fsx_projid = 0;
	fa->fsx_cowextsize = 0;
	return 0;
}

/*
 * briefs_fileattr_set - set user-visible inode flags (chattr/lsattr/statx).
 */
int briefs_fileattr_set(struct mnt_idmap *idmap, struct dentry *dentry,
                        briefs_fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	struct briefs_inode_info *binfo = briefs_i(inode);
	u32 old_flags, new_flags, changed;
	unsigned int new_iflags;
	int ret;

	old_flags = binfo->disk_inode.user_flags;

	if (fa->flags_valid) {
		if (fa->flags & ~FS_COMMON_FL)
			return -EOPNOTSUPP;
		new_flags = (old_flags & ~FS_COMMON_FL) | (fa->flags & FS_COMMON_FL);
	} else if (fa->fsx_valid) {
		if (fa->fsx_xflags & ~BRIEFS_XFLAG_SUPPORTED)
			return -EOPNOTSUPP;
		if (fa->fsx_extsize != 0 || fa->fsx_projid != 0 ||
		    fa->fsx_cowextsize != 0)
			return -EOPNOTSUPP;
		new_flags = (old_flags & ~FS_COMMON_FL) |
			    briefs_xflags_to_user_flags(fa->fsx_xflags);
	} else {
		return -EOPNOTSUPP;
	}

	/* DIRSYNC only valid on directories. */
	if ((new_flags & FS_DIRSYNC_FL) && !S_ISDIR(inode->i_mode))
		return -EINVAL;

	/* When setting immutable on a regular file, flush dirty data and DIO
	 * first so mmap pages become readonly and cannot be written around the
	 * flag. */
	if (S_ISREG(inode->i_mode) && !(old_flags & FS_IMMUTABLE_FL) &&
	    (new_flags & FS_IMMUTABLE_FL)) {
		inode_dio_wait(inode);
		ret = filemap_write_and_wait(inode->i_mapping);
		if (ret)
			return ret;
	}

	changed = old_flags ^ new_flags;
	if (!changed)
		return 0;

	binfo->disk_inode.user_flags = new_flags;

	new_iflags = briefs_user_flags_to_iflags(new_flags);
	inode_set_flags(inode, new_iflags,
			S_SYNC | S_APPEND | S_IMMUTABLE | S_NOATIME | S_DIRSYNC);

	inode_set_ctime_to_ts(inode, current_time(inode));
	mark_inode_dirty(inode);

	/* Journal a full snapshot so the change survives crash+replay. */
	ret = briefs_journal_current_inode(bsi->journal, inode);
	if (ret) {
		/* Roll back on journal failure so in-memory and on-disk match. */
		binfo->disk_inode.user_flags = old_flags;
		briefs_apply_inode_flags(inode);
		return ret;
	}

	ret = briefs_inode_sync(inode);
	return ret;
}

/*
 * briefs_inode_sync - flush metadata + journal + drive for IS_SYNC inodes.
 *
 * Phase 3a: Also flushes the inode's pending journal snapshot (if any) before
 * syncing the journal, ensuring deferred JRN_INODE_FULL records are written.
 */
int briefs_inode_sync(struct inode *inode)
{
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	int ret;

	ret = sync_inode_metadata(inode, 1);
	if (ret)
		return ret;

	if (!IS_SYNC(inode) && !IS_DIRSYNC(inode))
		return 0;

	/* Phase 3a: Flush this inode's pending journal snapshot before syncing. */
	ret = briefs_flush_inode_pending_journal_snapshot(bsi->journal, inode);
	if (ret)
		return ret;

	ret = briefs_journal_sync(bsi->journal);
	if (ret)
		return ret;

	return briefs_order_flush(inode->i_sb);
}

/*
 * briefs_promote_inline_data - convert an inline-data inode to extent-backed.
 *
 * Allocates a single data block, copies the existing inline content into it,
 * and updates the inode to reference the block with an inline extent.  The
 * caller must hold inode_lock and should invalidate the page cache if any
 * inline folios may be present.
 */
int briefs_promote_inline_data(struct inode *inode)
{
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	struct briefs_inode_info *binfo = briefs_i(inode);
	u64 old_size = inode->i_size;
	u64 rel, phys;
	int err;
	struct buffer_head *bh;

	if (!(binfo->disk_inode.flags & InodeFlagInlineData))
		return 0;

	/* Empty inline file: just clear the flag, let the write path allocate. */
	if (old_size == 0) {
		briefs_extent_write_begin(binfo);
		binfo->disk_inode.flags &= ~InodeFlagInlineData;
		briefs_extent_write_end(binfo);
		return 0;
	}

	rel = briefs_alloc_block(&bsi->alloc);
	if (rel == 0)
		return -ENOSPC;
	phys = data_to_abs(bsi->sb, rel);

	bh = sb_bread(inode->i_sb, phys);
	if (!bh) {
		briefs_free_block(&bsi->alloc, rel);
		return -EIO;
	}
	memset(bh->b_data, 0, inode->i_sb->s_blocksize);
	memcpy(bh->b_data, binfo->disk_inode.inline_data, old_size);
	err = briefs_sync_write_buffer(bh, inode->i_sb, "promote inline data");
	brelse(bh);
	if (err) {
		briefs_free_block(&bsi->alloc, rel);
		return err;
	}

	briefs_extent_write_begin(binfo);
	binfo->disk_inode.flags &= ~InodeFlagInlineData;
	memset(binfo->disk_inode.inline_extents, 0,
	       sizeof(binfo->disk_inode.inline_extents));
	binfo->disk_inode.inline_extents[0].offset = 0;
	binfo->disk_inode.inline_extents[0].phys = phys;
	binfo->disk_inode.inline_extents[0].len = 1;
	binfo->disk_inode.inline_extents[0].flags = 0;
	binfo->disk_inode.num_extents_inline = 1;
	binfo->disk_inode.num_extents_total = 1;
	binfo->disk_inode.extent_inline_base = 0;
	/* Promotion bypasses briefs_btree_insert_locked, so update the tail cache
	 * here: the promoted extent is {offset 0, len 1} -> end 1. */
	if (binfo->cached_max_end < 1)
		binfo->cached_max_end = 1;
	briefs_extent_write_end(binfo);

	inode->i_blocks = (BRIEFS_BLOCK_SIZE / 512);

	briefs_journal_extent_alloc(bsi->journal, inode->i_ino, 0, phys, 1, 0);
	briefs_journal_current_inode(bsi->journal, inode);
	err = briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
					&binfo->disk_inode, false, briefs_i(inode));
	if (err)
		return err;

	pr_debug("briefs: promoted inline inode %lu to block %llu\n",
		 (unsigned long)inode->i_ino, phys);
	return 0;
}

/*
 * briefs_read_iter - read from a regular file.
 *
 * Inline-data inodes are served directly from the inode without touching the
 * page cache.  Extent-backed files fall back to the generic page-cache path.
 */
ssize_t briefs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct briefs_inode_info *binfo = briefs_i(inode);

	/* After a forced shutdown (e.g. the block device was removed under the
	 * mount) reads must return -EIO even when the page is still cached,
	 * mirroring ext4_file_read_iter; the SB_RDONLY bit alone would let the
	 * cached page be served (generic/730). */
	if (unlikely(briefs_sb_shutdown(inode->i_sb)))
		return -EIO;

	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		size_t count = iov_iter_count(to);
		loff_t pos = iocb->ki_pos;
		size_t available;
		size_t copied;
		u8 tmp[BRIEFS_INODE_INLINE_DATA_SIZE];

		/* IOCB_NOWAIT must not queue behind a writer (FMODE_NOWAIT was
		 * declared at open, so io_uring submits these inline). */
		if (iocb->ki_flags & IOCB_NOWAIT) {
			if (!inode_trylock(inode))
				return -EAGAIN;
		} else {
			inode_lock(inode);
		}
		if (pos >= inode->i_size) {
			inode_unlock(inode);
			return 0;
		}
		available = inode->i_size - pos;
		copied = min(count, available);

		memcpy(tmp, binfo->disk_inode.inline_data + pos, copied);
		if (copy_to_iter(tmp, copied, to) != copied) {
			inode_unlock(inode);
			return -EFAULT;
		}
		iocb->ki_pos += copied;
		inode_unlock(inode);
		/* Inline reads bypass generic_file_read_iter, which would otherwise
		 * call file_accessed() for us.  Without this the VFS i_atime is never
		 * updated for inline-data reads (generic/003 atime check failures). */
		file_accessed(iocb->ki_filp);
		return copied;
	}

	/* Direct reads bypass the page cache.  Take the inode lock shared to
	 * exclude concurrent writers (which hold it exclusive); iomap_dio_rw
	 * manages the inode_dio count itself.  No dops: reads need no completion
	 * work.  Inline-data inodes stay on the inline bypass above (their data
	 * lives in the inode block, so a "direct" read is just the memcpy there).
	 *
	 * RWF_NOWAIT / IOCB_NOWAIT (io_uring sets it for every non-blocking
	 * submission attempt) must not queue behind a writer: trylock and
	 * return -EAGAIN so the submitter retries or punts, exactly like
	 * ext4_dio_read_iter.  Without this, a -EAGAIN from iomap internals
	 * (IOMAP_NOWAIT mappings) could never be avoided up front and the
	 * whole read would block the io_uring submitter thread.
	 */
	if (iocb->ki_flags & IOCB_DIRECT) {
		ssize_t ret;

		if (iocb->ki_flags & IOCB_NOWAIT) {
			if (!inode_trylock_shared(inode))
				return -EAGAIN;
		} else {
			inode_lock_shared(inode);
		}
		ret = iomap_dio_rw(iocb, to, &briefs_iomap_ops, NULL, 0, NULL, 0);
		inode_unlock_shared(inode);
		return ret;
	}

	/*
	 * Buffered reads go through the page cache.  Take the inode lock shared
	 * to exclude concurrent writers, which hold it exclusive
	 * (briefs_dio_write and briefs_iomap_buffered_write): without this a
	 * buffered read can race a DIO write to the same range, readahead a
	 * folio into the write range after the iomap core's best-effort
	 * post-write invalidate, and later serve pre-write bytes (generic/209:
	 * aio-dio-invalidate-readahead).  The iomap core's post-write invalidate
	 * is explicitly best-effort ("if it fails, tough"), so coherence with a
	 * racing DIO write rests on this lock, not on that invalidation.  This
	 * mirrors the direct-read branch above and completes BrieFS's
	 * writers-exclusive / readers-shared inode_lock model.
	 */
	{
		ssize_t ret;

		/* Same NOWAIT contract as the direct-read branch above: refuse
		 * to queue behind a writer (ext4_buffered_read_iter does the
		 * same trylock dance for its buffered reads). */
		if (iocb->ki_flags & IOCB_NOWAIT) {
			if (!inode_trylock_shared(inode))
				return -EAGAIN;
		} else {
			inode_lock_shared(inode);
		}
		ret = generic_file_read_iter(iocb, to);
		inode_unlock_shared(inode);
		return ret;
	}
}

/*
 * briefs_iomap_buffered_write - extent-backed buffered write via iomap.
 *
 * Mirrors generic_file_write_iter / __generic_file_write_iter but drives the
 * page-cache copy through iomap_file_buffered_write (briefs_write_iomap_ops,
 * which allocates on a miss and converts unwritten extents in place) instead of
 * generic_perform_write -> aops.write_begin.  generic_write_checks handles
 * O_APPEND / O_TRUNC / RLIMIT_FSIZE (SIGXFSZ) / s_maxbytes exactly as the
 * buffer_head path does through generic_file_write_iter; file_update_time +
 * file_remove_privs supply the mtime/ctime/priv updates that the buffer_head
 * path got from __generic_file_write_iter (generic/003/313/423/755).  iomap
 * updates i_size itself; generic_write_sync honours IOCB_SYNC.  The inode lock
 * is taken here (the inline section above already released it).
 */
static ssize_t briefs_iomap_buffered_write(struct kiocb *iocb,
					    struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t old_size;
	ssize_t ret;

	/* No non-blocking implementation exists for the buffered path
	 * (page-cache copy + time/priv updates under the inode lock);
	 * refuse like ext4_buffered_write_iter.  briefs_write_iter screens
	 * NOWAIT writes out before dispatching here; this is defense for any
	 * other caller. */
	if (iocb->ki_flags & IOCB_NOWAIT)
		return -EOPNOTSUPP;

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out_unlock;
	/* Zero the tail of the old EOF block before a write that jumps past EOF
	 * (pos > i_size).  That tail [i_size, block_end) is beyond the file's
	 * valid data but inside the already-allocated EOF block, so it may hold
	 * bytes written by an mmap store past EOF (fsx -e pollute_eofpage) or
	 * stale content from a prior smaller i_size.  iomap's __iomap_write_begin
	 * only zeroes IOMAP_F_NEW / unwritten / hole blocks, and this block is
	 * none of those, so the stale tail would leak as valid data once iomap
	 * extends i_size past it (generic/363: fsx READ BAD DATA at the old EOF).
	 * briefs_zero_eof_tail zeroes the cached folio's tail directly
	 * (path-agnostic pagecache manipulation, no buffer_heads).  Only the
	 * partial old-EOF block needs this; the write itself covers the new EOF
	 * block (iomap zeroes an IOMAP_F_NEW tail), and whole-block gaps in
	 * [old_size, pos) read as holes.  Inline-data inodes never reach here.
	 */
	if (iocb->ki_pos > i_size_read(inode))
		briefs_zero_eof_tail(inode->i_mapping, i_size_read(inode));
	ret = file_remove_privs(iocb->ki_filp);
	if (ret)
		goto out_unlock;
	ret = file_update_time(iocb->ki_filp);
	if (ret)
		goto out_unlock;
	old_size = i_size_read(inode);
	ret = briefs_compat_file_buffered_write(iocb, from,
						&briefs_write_iomap_ops);
	/*
	 * iomap_file_buffered_write grows i_size but does not always mark the
	 * inode dirty (e.g., when the write lands in an already-allocated run and
	 * file_update_time decided no cmtime update was needed).  If the write
	 * extended the file, force a dirty so briefs_write_inode() will persist
	 * the new size for sync+shutdown durability (generic/048).
	 */
	if (ret > 0 && i_size_read(inode) > old_size)
		mark_inode_dirty(inode);
out_unlock:
	inode_unlock(inode);
	if (ret > 0)
		ret = generic_write_sync(iocb, ret);
	return ret;
}

/*
 * briefs_dio_write - extent-backed direct-I/O write.
 *
 * Mirrors briefs_iomap_buffered_write's checks (generic_write_checks for
 * O_APPEND / O_TRUNC / RLIMIT_FSIZE / s_maxbytes; file_remove_privs +
 * file_update_time for the metadata the buffer_head path got from
 * __generic_file_write_iter) but drives iomap_dio_rw instead of the page-cache
 * copy.  briefs_write_iomap_ops is reused: begin allocates on a write miss
 * (returning IOMAP_F_NEW, whose head/tail iomap_dio zeroes) and converts an
 * unwritten extent in place, so a DIO write that extends the file allocates the
 * new blocks directly written (no delalloc, no unwritten conversion needed in
 * end_io).  briefs_dio_write_ops.end_io updates i_size on a file-extending
 * write.  -ENOTBLK means the page cache could not be invalidated (the range is
 * mmap'd); the caller falls back to briefs_iomap_buffered_write.  inline-data
 * inodes never reach here (the inline section in briefs_write_iter handles
 * them, and they are already effectively direct).
 */
static ssize_t briefs_dio_write(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	unsigned int dio_flags = 0;
	ssize_t ret;

	/* IOCB_NOWAIT: refuse to queue behind a concurrent writer instead of
	 * blocking the submitter (ext4_dio_write_iter does the same). */
	if (iocb->ki_flags & IOCB_NOWAIT) {
		if (!inode_trylock(inode))
			return -EAGAIN;
	} else {
		inode_lock(inode);
	}
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out_unlock;
	/* Unaligned direct writes (a sub-block head or tail) must be serialized
	 * against concurrent direct writes.  iomap zeroes the IOMAP_F_NEW head/tail
	 * of a partial block (need_zeroout) and, for a write at/ past i_size, the
	 * tail beyond the write; that zero bio is submitted as part of this DIO.
	 * If a concurrent writer maps the same block first, the first writer sees
	 * IOMAP_F_NEW and zeroes the partial edge while the second (hitting the
	 * now-existing extent) does a sub-block bio with no zero -- and the first
	 * writer's zero bio can land AFTER the second's full write, clobbering it
	 * (generic/551: overlapping AIO DIO writes, zero window exactly at a
	 * concurrent unaligned write's end-of-block).  Drain outstanding DIO first
	 * so unaligned DIO cannot overlap another in-flight DIO, as XFS does for
	 * unaligned_io.  Aligned full-block DIO need not drain: briefs sizes each
	 * allocated extent to the write's full-block count, so no IOMAP_F_NEW tail
	 * extends past the write, and full-block writes have no edge to zero (last
	 * writer wins per block).
	 *
	 * The drain alone is not enough: it only serializes against DIO
	 * submitted before us, while an unaligned AIO returns from iomap_dio_rw
	 * at bio submission and the aligned writer above skips the drain -- its
	 * write can then land before our still-in-flight edge-zero bio
	 * (generic/538: a zero window at the unaligned write's head).
	 * IOMAP_DIO_FORCE_WAIT makes the whole DIO, zero bios included, complete
	 * before inode_unlock drops the submission lock, which is exactly how
	 * XFS serializes unaligned DIO.  RWF_NOWAIT may neither drain nor wait,
	 * and an unaligned write needs both, so fail it with -EAGAIN rather
	 * than run racy (XFS does the same for extending unaligned writes).
	 */
	if (iocb->ki_pos & (BRIEFS_BLOCK_SIZE - 1) ||
	    iov_iter_count(from) & (BRIEFS_BLOCK_SIZE - 1)) {
		if (iocb->ki_flags & IOCB_NOWAIT) {
			ret = -EAGAIN;
			goto out_unlock;
		}
		inode_dio_wait(inode);
		dio_flags = IOMAP_DIO_FORCE_WAIT;
	}
	ret = file_remove_privs(iocb->ki_filp);
	if (ret)
		goto out_unlock;
	ret = file_update_time(iocb->ki_filp);
	if (ret)
		goto out_unlock;
	/*
	 * DIO write coherence with concurrent buffered reads is handled on the
	 * read side: briefs_read_iter takes inode_lock shared, so a buffered
	 * read (and its readahead) cannot run against this range while we hold
	 * inode_lock exclusive here.  The iomap core's own pre/post-write
	 * pagecache invalidate is best-effort by design, so the lock -- not that
	 * invalidation -- is what makes generic/209 deterministic.
	 */
	ret = iomap_dio_rw(iocb, from, &briefs_write_iomap_ops,
			   &briefs_dio_write_ops, dio_flags, NULL, 0);
out_unlock:
	inode_unlock(inode);
	if (ret > 0)
		ret = generic_write_sync(iocb, ret);
	return ret;
}

/*
 * briefs_write_iter - write to a regular file.
 *
 * Small writes that fit inside the 256-byte inline region are stored directly
 * in the inode.  Larger writes promote the inode to extent-backed and then use
 * the generic page-cache path.
 */
ssize_t briefs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct briefs_inode_info *binfo = briefs_i(inode);
	loff_t pos = iocb->ki_pos;
	size_t count = iov_iter_count(from);
	size_t total_size;
	int ret;

	if (count == 0)
		return 0;

	/* O_APPEND writes start at the current end of file. */
	if (iocb->ki_flags & IOCB_APPEND)
		pos = inode->i_size;

	total_size = pos + count;

	/*
	 * RWF_NOWAIT / IOCB_NOWAIT must never block on the inode lock or on
	 * metadata writes.  FMODE_NOWAIT was declared at open, so io_uring
	 * submits these inline: every blocking path has to refuse instead.
	 * Only the extent-backed DIO path has a non-blocking implementation
	 * (inode_trylock in briefs_dio_write).  The buffered path has none --
	 * ext4 returns -EOPNOTSUPP from ext4_buffered_write_iter -- and the
	 * inline/promote section below allocates, journals, and truncates, so
	 * both refuse the same way.  Skipping the locked pre-section is safe:
	 * it only exists for the inline path, and briefs_dio_write does its
	 * own file_remove_privs (killpriv-on-modify, generic/093).
	 */
	if (iocb->ki_flags & IOCB_NOWAIT) {
		if (!(iocb->ki_flags & IOCB_DIRECT) ||
		    (binfo->disk_inode.flags & InodeFlagInlineData) ||
		    inode->i_size == 0)
			return -EOPNOTSUPP;
		return briefs_dio_write(iocb, from);
	}

	inode_lock(inode);

	/* The inline-data path bypasses briefs_iomap_buffered_write (which
	 * calls file_remove_privs for the extent-backed path), so strip
	 * suid/sgid and clear security.capability here.  Without this an
	 * append to a small inline file carrying capabilities leaves the cap
	 * xattr in place (generic/093: append must clear capabilities).
	 * Under inode_lock, as file_remove_privs' notify_change requires;
	 * the promote/extent path below re-calls it as a harmless no-op.
	 */
	ret = file_remove_privs(iocb->ki_filp);
	if (ret) {
		inode_unlock(inode);
		return ret;
	}

	if ((binfo->disk_inode.flags & InodeFlagInlineData) || inode->i_size == 0) {
		if (total_size <= BRIEFS_INODE_INLINE_DATA_SIZE) {
			u8 tmp[BRIEFS_INODE_INLINE_DATA_SIZE];

			if (copy_from_iter(tmp, count, from) != count) {
				inode_unlock(inode);
				return -EFAULT;
			}
			memcpy(binfo->disk_inode.inline_data + pos, tmp, count);

			briefs_extent_write_begin(binfo);
			binfo->disk_inode.flags |= InodeFlagInlineData;
			if (total_size > inode->i_size) {
				inode->i_size = total_size;
				binfo->disk_inode.filesize = total_size;
			}
			briefs_extent_write_end(binfo);

			inode->i_blocks = 0;
			/* Inline writes bypass generic_file_write_iter, whose
			 * file_update_time() would otherwise set i_mtime/i_ctime.  Set
			 * them here so a following write_inode persists the change via
			 * briefs_sync_inode_times() (generic/003 mtime/ctime checks). */
			briefs_touch_inode(inode, &binfo->disk_inode, true);
			mark_inode_dirty(inode);

			iocb->ki_pos += count;
			inode_unlock(inode);
			return generic_write_sync(iocb, count);
		}

		/* Write exceeds inline capacity: promote the inode first. */
		ret = briefs_promote_inline_data(inode);
		if (ret) {
			inode_unlock(inode);
			return ret;
		}
		truncate_inode_pages(inode->i_mapping, 0);
	}

	inode_unlock(inode);
	/* Direct writes bypass the page cache.  On -ENOTBLK (page cache could not
	 * be invalidated, e.g. the range is mmap'd) fall back to the buffered path,
	 * as the iomap DIO callers (zonefs/gfs2) do.  generic_write_checks truncates
	 * `from` rather than advancing it, so a -ENOTBLK fallback to
	 * briefs_iomap_buffered_write re-checks idempotently and writes the same
	 * (truncated) range.
	 */
	if (iocb->ki_flags & IOCB_DIRECT) {
		ssize_t ret = briefs_dio_write(iocb, from);

		if (ret != -ENOTBLK)
			return ret;
		/* Fall back to buffered I/O. */
	}
	return briefs_iomap_buffered_write(iocb, from);
}

/*
 * briefs_setattr_copy_tail - apply a non-size setattr and make it durable.
 *
 * Copies the VFS attributes, recomputes an access ACL's mask on a mode change,
 * mirrors the VFS-derived fields and timestamps into the in-memory disk inode
 * (so a later journal snapshot cannot resurrect stale values), and writes the
 * inode back.
 */
static int briefs_setattr_copy_tail(struct mnt_idmap *idmap,
				    struct dentry *dentry,
				    struct inode *inode,
				    struct briefs_inode_info *binfo,
				    struct iattr *attr)
{
	int ret;

	setattr_copy(idmap, inode, attr);
	if (attr->ia_valid & ATTR_MODE) {
		ret = posix_acl_chmod(idmap, dentry, inode->i_mode);
		if (ret)
			return ret;
	}
	briefs_sync_inode_fields(inode, &binfo->disk_inode);
	briefs_sync_inode_times(inode, &binfo->disk_inode);
	mark_inode_dirty(inode);
	return briefs_inode_sync(inode);
}

/*
 * briefs_truncate_inline - grow or shrink an inline-data inode in place.
 *
 * With @grow and a size beyond the inline region, promotes to an
 * extent-backed file; otherwise resizes the inline bytes.  Persists and
 * journals the inode.  Caller holds extent_lock and still releases it.
 */
static int briefs_truncate_inline(struct inode *inode,
				  struct briefs_inode_info *binfo,
				  loff_t new_size, bool grow)
{
	struct super_block *sb = inode->i_sb;
	int ret;

	if (grow && new_size > BRIEFS_INODE_INLINE_DATA_SIZE) {
		ret = briefs_promote_inline_data(inode);
		if (ret)
			return ret;
		binfo->disk_inode.filesize = new_size;
		inode->i_size = new_size;
		inode->i_blocks = (BRIEFS_BLOCK_SIZE / 512);
	} else {
		briefs_extent_write_begin(binfo);
		briefs_inline_set_size(binfo, new_size, true);
		briefs_extent_write_end(binfo);
	}
	briefs_persist_and_journal_inode_warn(sb, inode, &binfo->disk_inode);
	return 0;
}

/*
 * briefs_truncate_extents - drop every extent at/after @trunc_block.
 *
 * Tree-backed inodes use a range delete; inline-only inodes collect, clip,
 * free and rebuild.  Caller holds extent_lock.
 */
static int briefs_truncate_extents(struct inode *inode,
				   struct briefs_inode_info *binfo,
				   u64 trunc_block)
{
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	int ret;

	if (binfo->disk_inode.num_extents_total == 0)
		return 0;

	if (binfo->disk_inode.flags & InodeFlagIndexed) {
		bool trunc_modified;
		u64 trunc_freed;

		return briefs_btree_delete_range(inode->i_sb, &binfo->disk_inode,
						 trunc_block, U64_MAX,
						 &trunc_modified, &trunc_freed);
	}

	{
		struct briefs_extent *old, *kept;
		int n_ext, n_kept = 0, j;
		u64 unwritten_freed = 0;

		ret = briefs_collect_all_extents(inode->i_sb, &binfo->disk_inode,
						 &old, &n_ext);
		if (ret)
			return ret;

		kept = kvmalloc_array(n_ext ? n_ext : 1, sizeof(*kept),
				      GFP_KERNEL);
		if (!kept) {
			kvfree(old);
			return -ENOMEM;
		}

		for (j = 0; j < n_ext; j++) {
			struct briefs_extent *e = &old[j];
			u64 ext_start = e->offset;
			u64 ext_end = e->offset + e->len;

			if (ext_end <= trunc_block) {
				/* Entirely before truncation - keep whole. */
				kept[n_kept++] = *e;
			} else if (ext_start < trunc_block) {
				/* Straddler - keep the head, free the tail. */
				u64 keep_len = trunc_block - ext_start;
				u64 free_phys = e->phys + keep_len;
				u64 free_len = e->len - keep_len;

				if (e->flags & BRIEFS_EXT_UNWRITTEN)
					unwritten_freed += free_len;
				briefs_journal_extent_free(bsi->journal,
							   inode->i_ino,
							   e->offset + keep_len,
							   free_phys, free_len);
				briefs_free_blocks_range(bsi, free_phys, free_len);

				kept[n_kept].offset = e->offset;
				kept[n_kept].phys = e->phys;
				kept[n_kept].len = keep_len;
				kept[n_kept].flags = e->flags;
				n_kept++;
			} else {
				/* Entirely at/after truncation - drop, free data. */
				if (e->flags & BRIEFS_EXT_UNWRITTEN)
					unwritten_freed += e->len;
				briefs_journal_extent_free(bsi->journal,
							   inode->i_ino,
							   e->offset, e->phys,
							   e->len);
				briefs_free_blocks_range(bsi, e->phys, e->len);
			}
		}

		/*
		 * Release the metadata reservation held for the unwritten blocks
		 * just freed.  No-op when none of the truncated extents were
		 * unwritten.
		 */
		briefs_release_unwritten_reserve(inode, unwritten_freed);

		/*
		 * Rebuild the index from the kept extents. Frees old tree nodes
		 * (none for inline-only), resets the inode, re-inserts kept
		 * (raising cached_max_end).
		 */
		ret = briefs_rebuild_extent_list(inode->i_sb, binfo, kept, n_kept);
		kvfree(kept);
		kvfree(old);
	}
	return ret;
}

/* briefs_setattr - set file attributes (truncate support).
 * Frees data blocks on truncation, updates the inode on disk.
 */
int briefs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
                   struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct briefs_sb_info *bsi = inode->i_sb->s_fs_info;
	u64 new_size, old_size, trunc_block;
	int ret;

	/*
	 * Validate the attribute change.  notify_change() calls this
	 * ->setattr directly and does NOT run setattr_prepare() for us, so the
	 * permission checks other filesystems inherit from it are ours to do:
	 *
	 *  - utime(2) semantics (generic/087): setting a *specific* timestamp
	 *    (ATTR_ATIME_SET / ATTR_MTIME_SET) requires the caller be the owner
	 *    or hold CAP_FOWNER; only setting the *current* time
	 *    (ATTR_ATIME / ATTR_MTIME) is permitted by write permission alone.
	 *    Without this check a non-owner with write access wrongly succeeds
	 *    at setting an arbitrary timestamp.
	 *  - size limits (generic/394): setattr_prepare()->inode_newsize_ok()
	 *    enforces RLIMIT_FSIZE / s_maxbytes on a grow, sending SIGXFSZ +
	 *    -EFBIG (this supersedes the explicit inode_newsize_ok() that was
	 *    here before).
	 *  - chown/chmod/setgid-strip POSIX permission rules.
	 *
	 * setattr_prepare() only validates; it applies nothing, so the size and
	 * out_copy paths below remain unchanged.  notify_change() holds
	 * inode_lock across ->setattr (do_truncate() for size), which
	 * inode_permission() inside inode_change_ok() is safe under.
	 */
	ret = setattr_prepare(idmap, dentry, attr);
	if (ret)
		return ret;

	/* Only handle size changes here. */
	if (!(attr->ia_valid & ATTR_SIZE))
		goto out_copy;

	new_size = attr->ia_size;
	old_size = inode->i_size;

	if (new_size == old_size) {
		/*
		 * Truncate to the current i_size.  ext4 still runs ext4_truncate()
		 * in this case (ia_size == oldsize) to release any preallocated
		 * blocks past i_size; do the same so a fallocate-then-truncate-to-
		 * i_size trims the preallocated tail (generic/092).  cached_max_end
		 * is an overstatement of the highest extent end (>= the real max,
		 * never under), so if it does not exceed trunc_block there is
		 * definitely nothing past i_size and this is a true no-op -- take
		 * the lightweight out_copy path.  Otherwise fall through to the
		 * shrink free-path below; its pagecache steps are guarded by
		 * (new_size < old_size) and so are skipped for the equal case,
		 * leaving just the extent-free past trunc_block.
		 */
		trunc_block = (new_size + BRIEFS_BLOCK_SIZE - 1) / BRIEFS_BLOCK_SIZE;
		if (binfo->disk_inode.num_extents_total == 0 ||
		    binfo->cached_max_end <= trunc_block)
			goto out_copy;
	}

	/*
	 * Direct-I/O writes hold inode_lock only across SUBMISSION: for an
	 * async iocb (libaio/io_uring) iomap_dio_rw returns -EIOCBQUEUED once
	 * the bios are queued, briefs_dio_write then drops inode_lock, and
	 * the write bios keep flying with no lock held.  notify_change()
	 * serializes US against new submissions via this inode_lock, but not
	 * against those completions -- so at this point a truncate's freed
	 * blocks can still have write bios in flight.  Freeing such a block
	 * (briefs_btree_delete_range below) hands it straight back to the
	 * allocator, the next allocation on ANY inode reuses it (data block,
	 * unwritten extent, btree node), and the stale bio lands on the new
	 * owner, clobbering it.  Drain outstanding DIO before any size
	 * mutation, as ext4_truncate() and xfs_setattr_size() both do.
	 * (generic/299: fallocate/truncate loop concurrent with random
	 * aio-dio corrupted a *different* file's verified data.)
	 */
	inode_dio_wait(inode);

	/* notify_change() translates the ATTR_KILL_SUID / ATTR_KILL_SGID bits
	 * that do_truncate() adds (via dentry_needs_remove_privs) into ATTR_MODE
	 * with the setid bits cleared before calling ->setattr.  The size-change
	 * paths below all return directly and never reach the out_copy
	 * setattr_copy() epilogue, so apply the stripped mode here and mirror it
	 * into the disk inode -- every truncate path persists/journals
	 * &binfo->disk_inode, so they all pick up the new mode.  Without this a
	 * truncate of a setid file by an unprivileged (non-CAP_FSETID) caller
	 * leaves the setid bits set (generic/193).  For a privileged caller
	 * dentry_needs_remove_privs() returns 0, ATTR_MODE is absent, and the
	 * mode is untouched.  Capability clearing on truncate is handled earlier
	 * by notify_change()'s security_inode_killpriv() (ATTR_KILL_PRIV), not
	 * here.  The equal-size no-op case above jumped to out_copy, whose
	 * setattr_copy() applies ATTR_MODE itself.
	 */
	if (attr->ia_valid & ATTR_MODE) {
		inode->i_mode = attr->ia_mode;
		binfo->disk_inode.filemode = inode->i_mode;
	}

	/* A size change updates mtime and ctime.  notify_change() populates
	 * attr->ia_mtime/ia_ctime but, for a plain truncate, does NOT set the
	 * ATTR_MTIME/ATTR_CTIME bits in ia_valid, so setattr_copy() (in the
	 * out_copy epilogue, which these truncate paths bypass) would skip
	 * them.  Set both to the same current_time() so ctime==mtime (the
	 * ctime>=mtime invariant generic/423 checks) and mirror them into the
	 * disk inode once here — every truncate path below persists/journals
	 * &binfo->disk_inode, so they all pick up the new times.  This is the
	 * generic/313 "update timestamps on truncate" expectation (cf. btrfs
	 * 3972f26). */
	briefs_touch_inode(inode, &binfo->disk_inode, true);

	if (new_size < old_size)
		briefs_stat_inc(bsi, truncate_calls);

	/*
	 * Truncate the pagecache beyond the new size BEFORE taking extent_lock.
	 * truncate_setsize() -> truncate_pagecache() waits for any in-flight
	 * writeback on the pages it drops; meanwhile ->writepages
	 * (briefs_iomap_writepages -> briefs_writeback_ops ->
	 * briefs_append_extent_nojournal) acquires extent_lock to map blocks.
	 * Holding extent_lock across that wait deadlocks writeback against
	 * truncate (AB-BA): the writeback of the very pages truncate is waiting
	 * on blocks on the lock truncate holds.  This is the generic/074 mmap
	 * hang (kworker flush wedged in briefs_append_extent_nojournal, fstest
	 * wedged in truncate_pagecache).
	 *
	 * Doing this first is also the correct block-freeing order: by the time
	 * we drop extent_lock below and free the backing extents' data blocks,
	 * their in-flight writeback has already completed, so no bio targets a
	 * block we are about to free.  Inline-data truncates manage their bytes
	 * directly (no pagecache wait under the lock), so they stay under
	 * extent_lock below as before and skip this pre-lock step.
	 */
	if (new_size < old_size &&
	    !(binfo->disk_inode.flags & InodeFlagInlineData)) {
		/* Zero and dirty the tail of the block containing new_size so the
		 * stale bytes [new_size, end-of-block) persist as zeros on disk.
		 * truncate_setsize() below zeroes that tail in the pagecache but
		 * does NOT mark it dirty, so without this the retained tail block
		 * keeps its pre-truncate data on disk; a later file extension that
		 * spans the old EOF then reads back that stale content
		 * (generic/363 EOF-pollution: TRUNCATE DOWN then WRITE-HOLE leaves
		 * the gap non-zero).  iomap_truncate_page handles this without
		 * attaching buffer_heads to the data folio; a buffer_head on a data
		 * folio is fatal here (iomap's iomap_set_range_uptodate reads
		 * folio->private as a struct iomap_folio_state and spins on that
		 * memory as ifs->state_lock -> soft lockup + IPI freeze, generic/075
		 * fsx truncate-then-write).  Called before extent_lock and without
		 * waiting on writeback (unlike truncate_setsize's truncate_pagecache),
		 * so there is no AB-BA with the writeback path described below. */
		{
			bool did_zero = false;

			/* Use the READ ops, not the write ops.  A write begin would
			 * CONVERT an unwritten EOF block to mapped (it clears
			 * BRIEFS_EXT_UNWRITTEN and splits the extent) yet still
			 * report the block to the iomap core as IOMAP_UNWRITTEN (the
			 * stale pre-conversion extent copy).  iomap_zero_iter treats
			 * IOMAP_UNWRITTEN as "already zero" and skips the zero-write
			 * entirely, so the conversion would flip the block to mapped
			 * on disk WITHOUT ever writing the zeros -- exposing the
			 * un-zeroed fallocate-time stale data on the next read
			 * (generic/363: punch -> fallocate-unwritten -> truncate-down
			 * into the unwritten EOF block -> mapread returns stale).
			 *
			 * The read ops report an unwritten block truthfully, so
			 * iomap_zero_iter no-ops (correct: an unwritten block reads
			 * back as zeros) and the block stays unwritten -- no stale
			 * disk is ever exposed.  A mapped EOF block still reports
			 * IOMAP_MAPPED and takes the zero-write path exactly as before
			 * (the tail is zeroed and dirtied for writeback); a hole
			 * no-ops.  The read ops never enter locked_create, so no
			 * extent_lock is taken here, preserving the no-AB-BA ordering
			 * with the writeback path explained above.
			 */
			ret = briefs_compat_truncate_page(inode, new_size,
							   &did_zero,
							   &briefs_iomap_ops);
			if (ret)
				return ret;
		}
		truncate_setsize(inode, new_size);
	}

	/* Symmetric zeroing for a GROW (truncate-up): zero+dirty the tail of the
	 * block containing old_size, [old_size, block_end).  That tail is beyond
	 * the old EOF but inside the EOF block, so it may hold bytes written by an
	 * mmap store past EOF (fsx -e EOF pollution) or stale content from a prior
	 * smaller i_size; once truncate_setsize grows i_size past the block,
	 * writeback's [i_size,block_end) zeroing no longer covers it and the stale
	 * tail leaks as valid data (generic/363).  briefs_zero_eof_tail zeroes the
	 * cached folio's tail directly (path-agnostic pagecache manipulation, no
	 * buffer_heads).  Inline-data grows manage their bytes directly under
	 * extent_lock below, so they are excluded.  Pre-extent_lock: this helper
	 * takes no locks and waits on no writeback.  Only the partial old-EOF block
	 * needs this; whole-block gaps in [old_size,new_size) read as zeros. */
	if (new_size > old_size &&
	    !(binfo->disk_inode.flags & InodeFlagInlineData) &&
	    (old_size & (BRIEFS_BLOCK_SIZE - 1)))
		briefs_zero_eof_tail(inode->i_mapping, old_size);

	/*
	 * From this point on we may manipulate the extent list or the chain
	 * blocks that back it.  Hold the per-inode extent lock to serialize
	 * with concurrent appends (briefs_append_extent) and with writeback
	 * that maps blocks through the extent list.
	 */
	down_write(&binfo->extent_lock);

	/*
	 * Growing an inline-data inode: zero-fill the gap and, if the new
	 * size exceeds the inline region, promote to an extent-backed file.
	 */
	if (new_size > old_size &&
	    (binfo->disk_inode.flags & InodeFlagInlineData)) {
		ret = briefs_truncate_inline(inode, binfo, new_size, true);
		if (ret)
			goto out_unlock;
		up_write(&binfo->extent_lock);
		return briefs_inode_sync(inode);
	}

	/* Extending an extent-backed file: the new range [old_size, new_size) is
	 * a hole that reads as zeros — no extents are allocated.  Grow i_size,
	 * persist the new size, and journal an inode snapshot so a crash after a
	 * following fsync (which advances journal_log_end past this record)
	 * recovers the extended size.  This mirrors what the shrinking path below
	 * does.  Without it, the old code fell through to out_copy, whose
	 * setattr_copy() does NOT set i_size (by kernel contract size must be set
	 * via truncate_setsize()), so i_size stayed at the pre-extend value and the
	 * fsync journaled the stale size — generic/101 (truncate-down then -up then
	 * fsync) recovered the pre-extend size.
	 *
	 * truncate_setsize() for a grow does not wait on pagecache writeback (no
	 * pages beyond the new size to drop), so unlike the shrinking
	 * truncate_setsize() above (which runs before extent_lock to avoid the
	 * writeback AB-BA of generic/074) this is safe under the lock.
	 */
	if (new_size > old_size) {
		truncate_setsize(inode, new_size);
		binfo->disk_inode.filesize = new_size;
		briefs_persist_and_journal_inode_warn(inode->i_sb, inode,
				&binfo->disk_inode);
		up_write(&binfo->extent_lock);
		mark_inode_dirty(inode);
		ret = briefs_inode_sync(inode);
		return ret;
	}

	pr_debug("briefs: setattr truncate ino=%lu %llu -> %llu\n",
		(unsigned long)inode->i_ino, old_size, new_size);

	/* Inline-data truncate is handled separately. */
	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		ret = briefs_truncate_inline(inode, binfo, new_size, false);
		if (ret)
			goto out_unlock;
		up_write(&binfo->extent_lock);
		return briefs_inode_sync(inode);
	}

	trunc_block = (new_size + BRIEFS_BLOCK_SIZE - 1) / BRIEFS_BLOCK_SIZE;

	/* Tree-backed: range delete; inline-only: collect/clip/free/rebuild. */
	ret = briefs_truncate_extents(inode, binfo, trunc_block);
	if (ret)
		goto out_unlock;

	/* Update inode metadata */
	inode->i_size = new_size;
	binfo->disk_inode.filesize = new_size;
	inode->i_blocks = briefs_compute_i_blocks(inode->i_sb,
						  &binfo->disk_inode);

	/* Persist the inode to disk */
	/* Persist + journal: replay restores the exact extent list and size,
	 * not just the freed bitmap bits. */
	briefs_persist_and_journal_inode_warn(inode->i_sb, inode,
			&binfo->disk_inode);

	up_write(&binfo->extent_lock);
	ret = briefs_inode_sync(inode);
	return ret;

out_unlock:
	up_write(&binfo->extent_lock);
out_copy:
	/* For non-size changes (chown/chmod/etc), copy attributes into the VFS
	 * inode AND mirror the VFS-derived fields into the in-memory disk inode.
	 * briefs_write_inode syncs uid/gid/mode/nlink into the on-disk buffer, but
	 * it does NOT write them back to binfo->disk_inode, so without this mirror
	 * any later operation that journals from binfo->disk_inode (a directory
	 * create/unlink/rename inside this inode, a punch, etc.) would emit a STALE
	 * uid/gid/mode/nlink -- and the last such journal record before a crash
	 * wins on replay, losing the chown (generic/547: a chown'd directory's
	 * uid/gid reverted to 0 after crash+replay because a later child create
	 * re-journaled the parent from the stale in-memory disk inode).
	 */
	return briefs_setattr_copy_tail(idmap, dentry, inode, binfo, attr);
}
/* briefs_getattr - get file attributes */
int briefs_getattr(struct mnt_idmap *idmap, const struct path *path,

                   struct kstat *stat, u32 request_mask, unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct briefs_inode_info *binfo = briefs_i(inode);
	u64 i_blocks;

	generic_fillattr(idmap, request_mask, inode, stat);
	generic_fill_statx_attr(inode, stat);

	if (binfo->disk_inode.user_flags & BRIEFS_USER_FLAG_NODUMP)
		stat->attributes |= STATX_ATTR_NODUMP;
	stat->attributes_mask |= STATX_ATTR_NODUMP;

	stat->btime.tv_sec = binfo->disk_inode.creation_time_sec;
	stat->btime.tv_nsec = binfo->disk_inode.creation_time_nsec;
	stat->result_mask |= STATX_BTIME;

	/* Inline-data files consume no data blocks. */
	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		i_blocks = 0;
	} else {
		/* Recompute i_blocks from all extents in a single in-order walk. */
		i_blocks = briefs_compute_i_blocks_unlocked(inode->i_sb, binfo);
	}
	inode->i_blocks = i_blocks;
	stat->blocks = i_blocks;
	return 0;
}

/* briefs_fiemap - report the file extent map (FS_IOC_FIEMAP).
 *
 * Delegates to iomap_fiemap, which walks briefs_iomap_ops and emits one
 * fiemap extent per iomap mapping, skipping holes (BrieFS has no hole extents:
 * punch-hole removes extents and frees their blocks, so holes are gaps in
 * logical coverage, implied by the gaps between emitted extents per the fiemap
 * spec).  iomap maps IOMAP_INLINE -> FIEMAP_EXTENT_DATA_INLINE and
 * IOMAP_UNWRITTEN -> FIEMAP_EXTENT_UNWRITTEN; FIEMAP_EXTENT_LAST is set by
 * iomap_fiemap itself on the final extent.
 *
 * The range flush before iomap_fiemap is the delayed-allocation case: written-
 * but-not-yet-written-back blocks are BH_Delay in the page cache and absent
 * from the extent list.  BrieFS has no extent-status tree (like ext4_es) to
 * synthesize DELALLOC extents, so we force writeback of the queried range
 * first and then report the now-allocated physical extents.  iomap_fiemap
 * re-runs fiemap_prep internally; that second call is harmless (len is already
 * clipped, and the incompat-flag check is idempotent).
 */
int briefs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo,
		  u64 start, u64 len)
{
	int ret;

	ret = fiemap_prep(inode, fieinfo, start, &len, 0);
	if (ret)
		return ret;

	ret = filemap_write_and_wait_range(inode->i_mapping, start,
					  start + len - 1);
	if (ret)
		return ret;

	return iomap_fiemap(inode, fieinfo, start, len, &briefs_iomap_ops);
}

/*
 * briefs_symlink - create a symbolic link.
 * Stores the symlink target path as file data using the normal
 * data block / extent mechanism.
 */
int briefs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			   struct dentry *dentry, const char *symname)
{
	struct briefs_sb_info *bsi = dir->i_sb->s_fs_info;
	struct inode *inode;
	int ret;
	size_t len = strlen(symname);

	pr_debug("briefs: symlink %pd -> %s in dir %lu\n", dentry, symname, (unsigned long)dir->i_ino);

	if (len == 0 || len > BRIEFS_NAME_LEN * 10)
		return -ENAMETOOLONG;

	inode = briefs_new_inode(idmap, dir, dentry, S_IFLNK | 0777, 0);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	/* Set the symlink size in the VFS and disk inode */
	inode->i_size = len;
	briefs_i(inode)->disk_inode.filesize = len;

	/*
	 * Store the symlink target.  Short targets (<= 256 bytes) are kept
	 * directly in the inode inline_data region; larger targets use a
	 * data block and extent as before.
	 */
	if (len > 0 && len <= BRIEFS_INODE_INLINE_DATA_SIZE) {
		struct briefs_inode_info *binfo = briefs_i(inode);

		memset(binfo->disk_inode.inline_data, 0,
		       sizeof(binfo->disk_inode.inline_data));
		memcpy(binfo->disk_inode.inline_data, symname, len);
		binfo->disk_inode.flags |= InodeFlagInlineData;
		inode->i_blocks = 0;

		/* Persist updated inode with inline target.  Stamper = the
		 * symlink's own binfo (see the new-inode persist comment in
		 * briefs_new_inode; the parent's counter here had the same
		 * refuse-every-record-at-replay effect).
		 */
		if (briefs_persist_disk_inode(dir->i_sb, inode->i_ino,
					      &binfo->disk_inode, false, binfo))
			pr_warn_ratelimited("briefs: inode %lu persist failed\n",
					    (unsigned long)inode->i_ino);
	} else if (len > BRIEFS_INODE_INLINE_DATA_SIZE) {
		struct buffer_head *bh;
		u64 rel = briefs_alloc_block(&bsi->alloc);
		if (rel == 0) {
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return -ENOSPC;
		}
		u64 phys = data_to_abs(bsi->sb, rel);

		bh = sb_bread(dir->i_sb, phys);
		if (!bh) {
			briefs_free_block(&bsi->alloc, rel);
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return -EIO;
		}
		memset(bh->b_data, 0, dir->i_sb->s_blocksize);
		memcpy(bh->b_data, symname, len);
		briefs_mark_buffer_dirty(bh, dir->i_sb);

		/*
		 * Journal the symlink target bytes so replay can restore them even
		 * if the data block was not flushed before a crash.
		 */
		ret = briefs_journal_symlink_data(bsi->journal, inode->i_ino, phys,
						symname, len);
		if (ret) {
			brelse(bh);
			briefs_free_block(&bsi->alloc, rel);
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return ret;
		}

		brelse(bh);

		struct briefs_extent ext;
		ext.offset = 0;
		ext.phys = phys;
		ext.len = 1;
		ext.flags = 0;
		ret = briefs_append_extent(dir->i_sb, &briefs_i(inode)->disk_inode, &ext);
		if (ret != 0) {
			briefs_free_block(&bsi->alloc, rel);
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return ret;
		}

		inode->i_blocks = (BRIEFS_BLOCK_SIZE / 512);
		briefs_i(inode)->disk_inode.num_extents_total = 1;
		briefs_i(inode)->disk_inode.num_extents_inline = 1;
		memcpy(&briefs_i(inode)->disk_inode.inline_extents[0], &ext, sizeof(ext));

		/* Persist updated inode with extent.  Stamper = own binfo
		 * (same fix as the inline arm above).
		 */
		if (briefs_persist_disk_inode(dir->i_sb, inode->i_ino,
					      &briefs_i(inode)->disk_inode, false, briefs_i(inode)))
			pr_warn_ratelimited("briefs: inode %lu persist failed\n",
					    (unsigned long)inode->i_ino);
	}

	ret = briefs_finish_create(dir, dentry, inode, 1);
	if (ret)
		return ret;

	d_instantiate(dentry, inode);

	pr_debug("briefs: symlink inode %lu -> %s added to dir\n", (unsigned long)inode->i_ino, symname);
	ret = briefs_inode_sync(dir);
	return ret;
}
/*
 * briefs_mknod - create a special file (block, char, fifo, socket).
 */
int briefs_mknod(struct mnt_idmap *idmap, struct inode *dir,
			 struct dentry *dentry, umode_t mode, dev_t rdev)
{
	struct inode *inode;
	int ret;

	pr_debug("briefs: mknod %pd (mode=%o, rdev=%u:%u) in dir %lu\n",
		 dentry, mode, MAJOR(rdev), MINOR(rdev), (unsigned long)dir->i_ino);

	inode = briefs_new_inode(idmap, dir, dentry, mode, rdev);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	ret = briefs_finish_create(dir, dentry, inode, 1);
	if (ret)
		return ret;

	d_instantiate(dentry, inode);

	pr_debug("briefs: mknod inode %lu (mode=%o) added to dir\n", (unsigned long)inode->i_ino, mode);
	ret = briefs_inode_sync(dir);
	return ret;
}
/*
 * briefs_get_link - read the symlink target path.
 * Called by the VFS when following a symlink.
 */
const char *briefs_get_link(struct dentry *dentry, struct inode *inode,
				    struct delayed_call *done)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	char *link;
	u64 copy_len;

	pr_debug("briefs: get_link inode=%lu\n", (unsigned long)inode->i_ino);

	if (!dentry)
		return ERR_PTR(-ECHILD);

	if (inode->i_size == 0)
		return ERR_PTR(-ENOENT);

	/* Allocate a kernel buffer for the target path */
	link = kmalloc(inode->i_size + 1, GFP_KERNEL);
	if (!link)
		return ERR_PTR(-ENOMEM);

	/* Read the target from inline data or the first extent.
	 * Corrupt-image hardening (2026-12-06 audit): the copy is clamped
	 * to the source region -- i_size sizes the destination, but a
	 * corrupt image claiming a size past the 256-byte inline region
	 * or past the single block behind the extent would overread the
	 * struct or the buffer head.  Legitimate targets always fit
	 * (<= 256 inline, < 4096 in one block).
	 */
	copy_len = inode->i_size;
	if (binfo->disk_inode.flags & InodeFlagInlineData) {
		copy_len = min_t(u64, copy_len, BRIEFS_INODE_INLINE_DATA_SIZE);
		memcpy(link, binfo->disk_inode.inline_data, copy_len);
		link[copy_len] = '\0';
	} else if (binfo->disk_inode.num_extents_total > 0) {
		struct briefs_extent ext;
		int ret;

		ret = briefs_read_extent(inode->i_sb, &binfo->disk_inode, 0, &ext);
		if (ret != 0) {
			kfree(link);
			return ERR_PTR(ret);
		}

		struct buffer_head *bh = sb_bread(inode->i_sb, ext.phys);
		if (!bh) {
			kfree(link);
			return ERR_PTR(-EIO);
		}

		copy_len = min_t(u64, copy_len, inode->i_sb->s_blocksize);
		memcpy(link, bh->b_data, copy_len);
		link[copy_len] = '\0';
		brelse(bh);
	} else {
		kfree(link);
		return ERR_PTR(-EIO);
	}

	set_delayed_call(done, kfree_link, link);
	return link;
}
/*
 * iomap address_space_operations for BrieFS regular files.
 *
 * Read, writeback, and folio reclaim all go through iomap; the buffered-write
 * path (briefs_write_iter -> briefs_iomap_buffered_write) calls
 * iomap_file_buffered_write directly, so this aops has no write_begin/write_end
 * and block_write_begin never attaches a buffer_head head to a data folio.  With
 * no buffer_heads on data folios, iomap-submitted read/write bios never race a
 * buffer_head completion handler on a shared page -- the mix that crashed the
 * kernel when only read was on iomap.  Metadata inodes use buffer_head via their
 * own paths; only regular-file data uses this.
 *
 * .bmap uses iomap_bmap (FIBMAP + the swapfile activation fallback);
 * .swap_activate wraps iomap_swapfile_activate.  .direct_IO is noop_direct_IO:
 * it is never called -- DIO is routed by briefs_read_iter/briefs_write_iter to
 * iomap_dio_rw directly, bypassing the aops write_begin/end -- but dentry_open()
 * gates O_DIRECT opens on a_ops->direct_IO being non-NULL (it sets
 * FMODE_CAN_ODIRECT from it, else returns -EINVAL), so the no-op must stay.
 */
static int briefs_iomap_read_folio(struct file *file, struct folio *folio)
{
	return briefs_compat_read_folio(folio, &briefs_iomap_ops);
}

static void briefs_iomap_readahead(struct readahead_control *rac)
{
	briefs_compat_readahead(rac, &briefs_iomap_ops);
}

static int briefs_iomap_writepages(struct address_space *mapping,
				   struct writeback_control *wbc)
{
	return briefs_compat_writepages(mapping, wbc, &briefs_writeback_ops);
}

/*
 * briefs_iomap_bmap - translate a logical file block to its physical device
 * block via the iomap extent map.  Used by FIBMAP and by the swapfile
 * activation fallback.  iomap_bmap walks briefs_iomap_ops (the read/report
 * translation) and returns the absolute physical block for a mapped block or 0
 * for a hole.
 */
static sector_t briefs_iomap_bmap(struct address_space *mapping, sector_t block)
{
	return iomap_bmap(mapping, block, &briefs_iomap_ops);
}

/*
 * briefs_iomap_swap_activate - activate a regular file as a swapfile via the
 * iomap extent map.  iomap_swapfile_activate walks the file with
 * briefs_iomap_ops (IOMAP_REPORT), rejecting holes, unwritten extents, inline
 * data, and delalloc -- a swapfile must be fully of mapped, written, contiguous
 * extents -- and builds the swap extent list the swap layer consumes.  The test
 * creates the swapfile by writing it out, so every block is MAPPED.  The extent
 * map is independent of the data read/write path.
 */
static int briefs_iomap_swap_activate(struct swap_info_struct *sis,
				      struct file *file, sector_t *span)
{
	return iomap_swapfile_activate(sis, file, span, &briefs_iomap_ops);
}

const struct address_space_operations briefs_iomap_aops = {
	.read_folio	= briefs_iomap_read_folio,
	.readahead	= briefs_iomap_readahead,
	.writepages	= briefs_iomap_writepages,
	.dirty_folio	= iomap_dirty_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.release_folio	= iomap_release_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
	.migrate_folio	= filemap_migrate_folio,
	.bmap		= briefs_iomap_bmap,
	.direct_IO	= noop_direct_IO,
	.swap_activate	= briefs_iomap_swap_activate,
};

/*
 * mmap write support via .page_mkwrite.
 *
 * A plain generic_file_mmap path (no .page_mkwrite) would let a write fault
 * into a hole read the folio (zero-filled by iomap_read_folio) and dirty the
 * PTE without ever allocating a block; the block would then be allocated
 * during ->writeback by briefs_writeback_map_blocks (write=true) -- i.e. the
 * writeback worker takes extent_lock, runs briefs_btree_insert_locked and
 * mark_inode_dirty, and reaches the journal, all from inside the writeback
 * path.  Under the fsx+mmap workload of generic/127 that writeback-time
 * allocation deadlocks (silent full freeze, no soft-lockup trace: both CPUs
 * stuck with IRQs disabled).
 *
 * iomap_page_mkwrite instead allocates the block at fault time -- in the
 * faulting task, through briefs_write_iomap_ops.begin -- and marks the folio
 * dirty, so by the time writeback runs the folio is already MAPPED and
 * briefs_writeback_map_blocks just returns the cached mapping (no allocation,
 * no extent_lock, no mark_inode_dirty, no journal) and writeback submits a
 * plain bio.  This is the zonefs pattern: sb_start_pagefault / file_update_time
 * / filemap_invalidate_lock_shared around iomap_page_mkwrite, with
 * filemap_fault + filemap_map_pages for read faults.
 */
static vm_fault_t briefs_vm_page_mkwrite(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	vm_fault_t ret;

	sb_start_pagefault(inode->i_sb);
	file_update_time(vmf->vma->vm_file);
	filemap_invalidate_lock_shared(inode->i_mapping);
	ret = briefs_compat_page_mkwrite(vmf, &briefs_write_iomap_ops);
	filemap_invalidate_unlock_shared(inode->i_mapping);
	sb_end_pagefault(inode->i_sb);
	return ret;
}

static const struct vm_operations_struct briefs_file_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= briefs_vm_page_mkwrite,
};

int briefs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	vma->vm_ops = &briefs_file_vm_ops;
	return 0;
}
