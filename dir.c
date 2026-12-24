/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Briefs directory operations */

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
#include "briefs_debug.h"

/* Cap on the subdirectories a single getdents(2) call collects for the
 * end-of-call trie-root readahead pass.  A full 32K-byte getdents buffer
 * holds ~200+ dirents, so a large directory can overflow this; entries
 * beyond the cap fall back to the iget-time trie-root readahead. */
#define BRIEFS_READAHEAD_SUBDIRS	32

/*
 * briefs_dir_sync - make a directory mutation durable when required.
 *
 * The VFS only guarantees directory durability for DIRSYNC (or IS_SYNC)
 * directories.  For normal directories the journaled directory mutation and
 * the dirty trie/inode buffers are flushed later by the periodic journal
 * checkpoint, fsync(2), or the shutdown/umount path.  Forcing a journal sync
 * + drive flush on every create/unlink makes BrieFS far too slow for workloads
 * like generic/417 (200 creates/unlinks in 3 seconds).
 */
static int briefs_dir_sync(struct inode *dir)
{
	struct briefs_sb_info *bsi = briefs_sb(dir->i_sb);
	int ret;

	if (!IS_SYNC(dir) && !IS_DIRSYNC(dir))
		return 0;

	ret = sync_inode_metadata(dir, 1);
	if (ret)
		return ret;

	/*
	 * Sync the journal and drain the owned pinned-metadata set
	 * unconditionally.  Gating on j->dirty races a concurrent checkpoint,
	 * which can retire the covering records and clear the flag between
	 * this directory's mutation and the check -- the sync (and its
	 * metadata flush) would then be skipped, leaving pinned trie/inode
	 * buffers unwritten at a durability point.  __briefs_journal_sync_
	 * locked() early-outs on !j->dirty, so the explicit flush_owned() is
	 * needed for the drained-but-dirty-cleared case (same shape as
	 * briefs_fsync and briefs_sync_fs).
	 */
	if (bsi->journal) {
		ret = briefs_journal_sync(bsi->journal);
		if (ret)
			return ret;
		ret = briefs_journal_flush_owned(bsi->journal);
		if (ret)
			return ret;
	}

	return briefs_order_flush(dir->i_sb);
}

/*
 * briefs_rename_sync_dirs - flush the directories involved in a rename.
 */
static int briefs_rename_sync_dirs(struct inode *old_dir, struct inode *new_dir)
{
	int ret = briefs_dir_sync(old_dir);

	if (ret == 0 && old_dir != new_dir)
		ret = briefs_dir_sync(new_dir);
	return ret;
}

/* briefs_readdir - enumerate directory contents
 *
 * Offset scheme (mirrors libfs simple_offset so telldir/seekdir round-trip):
 *   offset 0 -> ".", offset 1 -> "..", offset 2+k -> real (k-th) entry.
 * ctx->pos is the offset of the next entry to read and dir_emit is passed
 * ctx->pos (this entry's offset).  Note that what userspace sees as record
 * N's d_off is record N+1's offset: filldir64 back-patches the previous
 * record's d_off with the offset of the entry it is currently filling
 * (fs/readdir.c), and the last record in the buffer gets the final
 * ctx->pos.  That back-patch is precisely what makes seekdir(d_off)
 * resume at entry N+1 (generic/257, generic/637).
 *
 * The persistent trie iterator caches its position as emit_idx (the index
 * of the next real entry it will yield); if a telldir/seekdir lands
 * ctx->pos away from the iterator, briefs_trie_iter_seek restores the
 * nearest recorded checkpoint and fast-forwards < ckpt_stride entries so
 * random seeks resume in bounded time instead of O(target) walks from the
 * root (generic/676). */
int briefs_readdir(struct file *file, struct dir_context *ctx) {
	struct inode *dir = file_inode(file);
	struct briefs_inode_info *binfo = briefs_i(dir);
	struct trie_iter *iter;
	u64 target;
	u64 subdirs[BRIEFS_READAHEAD_SUBDIRS];
	int n_subdirs = 0;
	int i;

	pr_debug("briefs: readdir offset=%llu (trie)\n", ctx->pos);

	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;

	/* Emit . and .. at offsets 0 and 1. */
	if (ctx->pos < 2) {
		if (!dir_emit_dots(file, ctx))
			return 0;	/* buffer full mid-dots; VFS retries */
		ctx->pos = 2;
	}

	/* Get or create the persistent trie iterator. */
	iter = file->private_data;
	if (!iter) {
		iter = briefs_trie_iter_alloc();
		if (!iter)
			return -ENOMEM;
		mutex_lock(&binfo->trie_lock);
		briefs_trie_iter_init(iter, &binfo->disk_inode, binfo->trie_gen);
		mutex_unlock(&binfo->trie_lock);
		file->private_data = iter;
	}

	/* Real entry index named by the current ctx->pos. */
	target = ctx->pos - 2;

	/* If the iterator is not positioned at `target` (telldir/seekdir to a
	 * non-linear offset, or a rewind), reposition it: restore the nearest
	 * checkpoint and fast-forward, or walk forward from the current
	 * position.  Also reposition when the cached iterator's generation is
	 * stale: rewinddir(3) lseeks to offset 0, so target == emit_idx == 0
	 * and the index check alone would skip the reposition, but the
	 * directory may have grown between the opendir(3) and the
	 * rewinddir(3) (each add/remove bumps binfo->trie_gen).  Reusing the
	 * stale iterator would then hit the gen mismatch in
	 * briefs_trie_iter_next (-ESTALE) and return a short read with no
	 * real entries (generic/471: POSIX requires that names added before
	 * rewinddir be returned by subsequent readdir). */
	if (target != iter->emit_idx || iter->gen != binfo->trie_gen) {
		mutex_lock(&binfo->trie_lock);
		/* binfo->trie_gen is read while holding trie_lock, matching the
		 * old re-init, so the seek never walks against a generation
		 * that mutated between the outer check and the lock. */
		briefs_trie_iter_seek(iter, dir->i_sb, &binfo->disk_inode,
				      binfo->trie_gen, target);
		mutex_unlock(&binfo->trie_lock);
	}

	/* Iterate the trie from the current iterator position */
	while (1) {
		char entry_name_buf[BRIEFS_NAME_LEN + 1];
		int entry_name_len;
		u64 entry_ino;
		u8 entry_type;

		mutex_lock(&binfo->trie_lock);
		if (briefs_trie_iter_next(dir->i_sb, iter, binfo->trie_gen, &entry_ino, &entry_type,
		                         entry_name_buf, &entry_name_len) != 0) {
			mutex_unlock(&binfo->trie_lock);
			break;
		}
		mutex_unlock(&binfo->trie_lock);

		unsigned int file_type = (entry_type << 12) & S_IFMT;

		if (!dir_emit(ctx, entry_name_buf, entry_name_len,
		              entry_ino, fs_umode_to_dtype(file_type))) {
			/* Buffer full - save this entry so briefs_trie_iter_next
			 * returns it on the next call (VFS retries with same ctx->pos
			 * and the trie iterator has already advanced past the entry).
			 * Do NOT advance ctx->pos/emit_idx: the entry was not emitted. */
			iter->pending = true;
			iter->pending_ino = entry_ino;
			iter->pending_type = entry_type;
			iter->pending_name_len = entry_name_len;
			memcpy(iter->pending_name_buf, entry_name_buf, entry_name_len);
			goto out;
		}

		ctx->pos++;
		iter->emit_idx++;
		briefs_trie_ckpt_record(iter);

		/* Directory walkers (fts/find, du, tar) open each listed
		 * subdirectory after they finish with earlier siblings'
		 * subtrees, so a readahead issued here hides that
		 * subdirectory's inode-block read behind the work still
		 * to come.  Files are skipped: they are not opened by a
		 * plain traversal, and their inode blocks warm on the
		 * lookup path if something stats them. */
		if (S_ISDIR(file_type)) {
			briefs_readahead_inode(dir->i_sb, entry_ino);
			/* Queue the whole-directory trie prefetch now, at the
			 * earliest moment the subdirectory is known.  The
			 * kworker resolves the trie root with its own
			 * blocking read (the inode-block readahead above is
			 * still in flight, so the readdir path itself cannot
			 * read dir_trie_root yet) and then walks the
			 * directory's trie into the buffer cache while the
			 * foreground walker is still working on earlier
			 * entries and siblings. */
			briefs_trie_prefetch_ino_async(dir->i_sb, entry_ino);
			/* Also remember the subdirectory: by the time this
			 * getdents call returns, the inode-block readahead
			 * above has usually completed, so the end-of-call
			 * pass can pull the dir_trie_root out of the (now
			 * cached) inode block and readahead the
			 * subdirectory's trie root page too. */
			if (n_subdirs < BRIEFS_READAHEAD_SUBDIRS)
				subdirs[n_subdirs++] = entry_ino;
		}
	}

	/* Second-stage readahead: probe the emitted subdirectories' inode
	 * blocks and, when the readahead from the emit loop has already
	 * landed, readahead their trie root pages.  Only warm blocks are
	 * used — sb_getblk + buffer_uptodate, never a blocking read — so
	 * this costs nothing on a cold cache beyond a handful of hash
	 * lookups.  Runs on both exit paths: the buffer-full case returns
	 * mid-loop, and those early subdirectories are the next ones the
	 * walker will descend into. */
out:
	for (i = 0; i < n_subdirs; i++)
		briefs_readahead_dir_trie_root(dir->i_sb, subdirs[i]);

	return 0;
}

/* Open directory — allocate and initialize a persistent trie iterator */
int briefs_dir_open(struct inode *inode, struct file *file) {
	struct briefs_inode_info *binfo;
	struct trie_iter *iter;

	pr_debug("briefs: dir_open inode %lu\n", (unsigned long)inode->i_ino);

	if (!S_ISDIR(inode->i_mode))
		return -ENOTDIR;

	iter = briefs_trie_iter_alloc();
	if (!iter)
		return -ENOMEM;

	binfo = briefs_i(inode);
	mutex_lock(&binfo->trie_lock);
	briefs_trie_iter_init(iter, &binfo->disk_inode, binfo->trie_gen);
	mutex_unlock(&binfo->trie_lock);
	file->private_data = iter;

	return 0;
}

/* Release directory — free the persistent trie iterator */
int briefs_dir_release(struct inode *inode, struct file *file) {
	pr_debug("briefs: dir_release inode %lu\n", (unsigned long)inode->i_ino);
	briefs_trie_iter_free(file->private_data);
	file->private_data = NULL;
	return 0;
}

/*
 * briefs_add_dir_entry - insert a directory entry into the directory trie.
 */
int briefs_add_dir_entry(struct inode *dir, const char *name, size_t name_len, u64 child_ino, u8 type) {
	struct briefs_inode_info *binfo;
	int ret;

	if (!dir || !name || name_len < 1 || name_len > BRIEFS_NAME_LEN)
		return -EINVAL;

	binfo = briefs_i(dir);
	mutex_lock(&binfo->trie_lock);

	if (binfo->disk_inode.dir_trie_root == 0) {
		ret = briefs_trie_create_root(dir->i_sb, &binfo->disk_inode);
		if (ret) {
			mutex_unlock(&binfo->trie_lock);
			return ret;
		}
		/*
		 * Pin the freshly allocated trie root in the journal BEFORE any
		 * JRN_DIR_UPDATE record that will insert into it.  Replay applies
		 * INODE_FULL records in journal order, and the DIR_UPDATE record
		 * does not carry the trie root -- replay derives it from the
		 * parent's most-recent INODE_FULL.  If the root is journaled only
		 * after the DIR_ADD (as update_parent_dir does later), then on
		 * replay the entry is inserted into the parent's previously
		 * journaled (stale) root and the later INODE_FULL then repoints
		 * the dir at the new root, orphaning the entry (generic/640: mkdir
		 * created+journaled a root it never persisted to the inode block,
		 * drop_caches lost it, and a later rename allocated a different
		 * root).  Replaying INODE_FULL is idempotent, so the redundant
		 * record later written by update_parent_dir() is harmless.
		 */
		briefs_journal_current_inode(briefs_sb(dir->i_sb)->journal, dir);
	}

	ret = briefs_trie_insert(dir->i_sb, &binfo->disk_inode,
				  name, name_len, child_ino, type);
	if (ret == -EEXIST) {
		/*
		 * Name already exists in the trie.  Update it in place with the
		 * new inode and file type rather than leaving the old pointer in
		 * place.  This prevents the directory entry from pointing at a
		 * freed/reused inode after an overwrite.
		 */
		ret = briefs_trie_update_entry(dir->i_sb, &binfo->disk_inode,
					       name, name_len, child_ino, type);
		if (ret == -ENOENT) {
			/*
			 * Fallback: the existing entry is a pure leaf that the
			 * update helper can't replace.  Remove it and re-insert.
			 */
			{
				struct trie_free_list to_free;
				trie_free_list_init(&to_free);
				ret = briefs_trie_remove(dir->i_sb, &binfo->disk_inode,
							 name, name_len, &to_free);
				trie_free_list_destroy(dir->i_sb, &to_free);
			}
			if (ret == 0) {
				ret = briefs_trie_insert(dir->i_sb, &binfo->disk_inode,
							 name, name_len, child_ino, type);
			}
		}
	}

	if (ret == 0) {
		binfo->trie_gen++;
		briefs_stat_inc(briefs_sb(dir->i_sb), dir_adds);
	}
	mutex_unlock(&binfo->trie_lock);
	return ret;
}

/*
 * briefs_remove_dir_entry - remove a directory entry from the trie.
 */
int briefs_remove_dir_entry(struct inode *dir, const char *name, size_t name_len)
{
	struct briefs_inode_info *binfo;
	struct trie_free_list to_free;
	int ret;

	if (!dir || !name || name_len < 1 || name_len > BRIEFS_NAME_LEN)
		return -EINVAL;

	binfo = briefs_i(dir);
	trie_free_list_init(&to_free);

	mutex_lock(&binfo->trie_lock);

	if (binfo->disk_inode.dir_trie_root == 0) {
		ret = -ENOENT;
		goto out_unlock;
	}

	ret = briefs_trie_remove(dir->i_sb, &binfo->disk_inode, name, name_len, &to_free);
	if (ret == 0) {
		binfo->trie_gen++;
		briefs_stat_inc(briefs_sb(dir->i_sb), dir_dels);
	}

out_unlock:
	mutex_unlock(&binfo->trie_lock);

	/* Free the collected nodes AFTER releasing trie_lock */
	if (to_free.count > 0) {
		trie_free_list_destroy(dir->i_sb, &to_free);
	}

	return ret;
}

/* briefs_lookup - find inode by name in directory trie */
struct dentry *briefs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags) {
	struct briefs_inode_info *binfo;
	const char *name;
	unsigned int name_len;
	u64 found_ino;
	u8 found_type;
	int ret;

	if (!dir || !S_ISDIR(dir->i_mode))
		return ERR_PTR(-ENOTDIR);

	name = dentry->d_name.name;
	name_len = dentry->d_name.len;

	pr_debug("briefs: trie lookup for %pd in dir inode %lu\n", dentry, (unsigned long)dir->i_ino);

	/* Check for . and .. */
	if (name_len == 1 && name[0] == '.') {
		igrab(dir);
		return d_splice_alias(dir, dentry);
	}
	if (name_len == 2 && name[0] == '.' && name[1] == '.') {
		if (dir->i_ino == _BRIEFS_ROOT_INO) {
			igrab(dir);
			return d_splice_alias(dir, dentry);
		}
		binfo = briefs_i(dir);
		if (binfo->disk_inode.parent_inode == 0)
			return ERR_PTR(-EIO);
		{
			struct inode *parent = briefs_iget(dir->i_sb, binfo->disk_inode.parent_inode);
			if (IS_ERR(parent))
				return ERR_CAST(parent);
			return d_splice_alias(parent, dentry);
		}
	}

	/* Search the directory trie */
	binfo = briefs_i(dir);
	mutex_lock(&binfo->trie_lock);
	ret = briefs_trie_lookup(dir->i_sb, &binfo->disk_inode, name, name_len, &found_ino, &found_type);
	mutex_unlock(&binfo->trie_lock);
	if (ret == -ENOENT)
		return NULL;
	if (ret != 0)
		return ERR_PTR(ret);

	{
		struct inode *inode = briefs_iget(dir->i_sb, found_ino);
		if (IS_ERR(inode))
			return ERR_CAST(inode);
		return d_splice_alias(inode, dentry);
	}
}

/* briefs_create - create a new file or directory
 *
 * Takes the post-v7.2 prototype: the VFS's bool excl parameter is gone
 * (the EEXIST check happens before ->create is invoked, so BrieFS never
 * consulted it); older kernels adapt via compat/compat-vfs-ops.h.
 */
int briefs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode) {
	struct inode *inode;
	int ret;
	bool is_dir = S_ISDIR(mode);

	pr_debug("briefs: create %pd (mode=%o) in dir %lu\n", dentry, mode, (unsigned long)dir->i_ino);

	inode = briefs_new_inode(idmap, dir, dentry, mode, 0);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	/* For directories: create the directory trie root */
	if (is_dir) {
		struct briefs_inode_info *binfo = briefs_i(inode);

		ret = briefs_trie_create_root(dir->i_sb, &binfo->disk_inode);
		if (ret) {
			/* -ENOSPC is an expected, user-visible outcome under space
			 * pressure (e.g. fsstress + ENOSPC hitters); logging it at
			 * err level floods dmesg and trips _check_dmesg.  Reserve the
			 * message for genuine filesystem errors.
			 */
			if (ret != -ENOSPC)
				pr_err("briefs: failed to create dir trie root for ino %lu (err %d)\n",
				       (unsigned long)inode->i_ino, ret);
			briefs_create_abort(dir->i_sb, dir, inode, &dentry->d_name, false);
			return ret;
		}

		pr_debug("briefs: created dir trie root block=%llu for inode %lu\n",
			binfo->disk_inode.dir_trie_root, (unsigned long)inode->i_ino);
	}

	ret = briefs_finish_create(dir, dentry, inode, is_dir ? 1 : 0);
	if (ret)
		return ret;

	d_instantiate(dentry, inode);

	pr_debug("briefs: created inode %lu, added to dir\n", (unsigned long)inode->i_ino);
	ret = briefs_dir_sync(dir);
	return ret;
}

/* briefs_mkdir - create a new directory
 *
 * Takes the post-v6.14 prototype (mkdir returns the dentry: ERR_PTR on
 * failure, NULL on success); older kernels adapt via
 * compat/compat-vfs-ops.h.
 */
struct dentry *briefs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode) {
	int err;

	/* Directories at least aren't getting the proper mode set. Let's do
	 * so now, although we may want to split directories and non-directories
	 * into their own functions. */
	mode |= S_IFDIR;
	if (dir->i_mode & S_ISGID)
		mode |= S_ISGID;

	pr_debug("briefs: mkdir %pd (mode=%o)\n", dentry, mode);
	err = briefs_create(idmap, dir, dentry, mode);
	return err ? ERR_PTR(err) : NULL;
}

/*
 * briefs_tmpfile - create an unlinked (O_TMPFILE) inode.
 *
 * briefs_new_inode() allocates and persists the inode with nlink=1 (and
 * inherits the parent's default ACL via briefs_init_acl, which generic/389
 * checks).  d_tmpfile() then drops the VFS i_nlink to 0 and instantiates the
 * tmpfile dentry; we mirror that into the on-disk inode and journal a full
 * snapshot so a crash leaves a recoverable nlink=0 unlinked inode.  There is
 * no on-disk orphan list: a tmpfile dropped without being linked is freed by
 * briefs_evict_inode() on last close (i_count->0, nlink==0), and a tmpfile
 * fsync'd then crashed (generic/509) is left for fsck.briefs to reclaim --
 * the test only checks the post-crash mount succeeds.  flink (linkat with
 * AT_EMPTY_PATH) later hard-links it through the existing briefs_link(), which
 * inc_nlink()s 0->1; the VFS marks the inode I_LINKABLE in vfs_tmpfile() so
 * may_linkat() permits that.
 */
int briefs_tmpfile(struct mnt_idmap *idmap, struct inode *dir,
		   struct file *file, umode_t mode)
{
	struct super_block *sb = dir->i_sb;
	struct briefs_inode_info *binfo;
	struct inode *inode;
	int ret;

	inode = briefs_new_inode(idmap, dir, NULL, mode, 0);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	binfo = briefs_i(inode);

	d_tmpfile(file, inode);
	binfo->disk_inode.nlinks = 0;
	mark_inode_dirty(inode);

	ret = briefs_persist_and_journal_inode(sb, inode, &binfo->disk_inode, false);
	if (ret)
		pr_warn_ratelimited("briefs: tmpfile persist failed ino %lu: %d\n",
				    (unsigned long)inode->i_ino, ret);

	return finish_open_simple(file, 0);
}

/*
 * briefs_unwind_new_entry - undo a just-created directory entry.
 *
 * The entry was added to @dir and @inode's nlink was bumped.  Roll both back
 * on disk: drop the link count, remove the entry, emit the compensating
 * journal record, and persist the restored inode.  The VFS still owns the
 * dentry, so only filesystem state is touched.
 */
static void briefs_unwind_new_entry(struct inode *dir, struct dentry *new_dentry,
				    struct inode *inode,
				    struct briefs_sb_info *bsi)
{
	struct briefs_inode_info *binfo = briefs_i(inode);

	drop_nlink(inode);
	binfo->disk_inode.nlinks = inode->i_nlink;
	briefs_remove_dir_entry(dir, new_dentry->d_name.name,
				new_dentry->d_name.len);
	briefs_journal_dir_del(bsi->journal, dir->i_ino, new_dentry);
	if (briefs_persist_disk_inode(dir->i_sb, inode->i_ino,
				      &binfo->disk_inode, false, binfo))
		pr_warn_ratelimited("briefs: inode %lu persist failed\n",
				    (unsigned long)inode->i_ino);
}

/*
 * briefs_link - create a hard link.
 *
 * Creates a new directory entry pointing at the same inode as old_dentry.
 * The source entry remains unchanged — the inode gains an additional link.
 */
int briefs_link(struct dentry *old_dentry, struct inode *dir,
			       struct dentry *new_dentry)
{
	struct inode *inode = d_inode(old_dentry);
	struct briefs_sb_info *bsi = dir->i_sb->s_fs_info;
	u8 ftype;
	int ret;

	pr_debug("briefs: link %pd -> %pd in dir %lu\n", old_dentry, new_dentry, (unsigned long)dir->i_ino);

	if (!inode)
		return -ENOENT;

	/* Hard links to directories are not permitted */
	if (S_ISDIR(inode->i_mode))
		return -EPERM;

	/* Add directory entry pointing at the existing inode */
	ftype = (inode->i_mode & S_IFMT) >> 12;
	ret = briefs_add_dir_entry(dir, new_dentry->d_name.name,
					   new_dentry->d_name.len, inode->i_ino, ftype);
	if (ret) {
		pr_err("briefs: link failed to add dir entry: %d\n", ret);
		return ret;
	}

	/* Log new entry creation only after the entry is on disk. */
	ret = briefs_journal_dir_add(bsi->journal, dir->i_ino, inode->i_ino, new_dentry, ftype);
	if (ret) {
		pr_err("briefs: link failed to journal dir add: %d\n", ret);
		briefs_remove_dir_entry(dir, new_dentry->d_name.name,
					new_dentry->d_name.len);
		return ret;
	}

	/* Increment nlink on the inode */
	inc_nlink(inode);

	/*
	 * vfs_link() does NOT bump ctime on the target inode -- the filesystem
	 * must, like ext2/ext4 (inode_set_ctime_current).  generic/236 checks
	 * that a newly-created hard link updates the target's ctime.  Set it
	 * before journaling/persisting so the disk_inode snapshot and the
	 * JRN_INODE_UPDATE record both carry the new ctime.
	 */
	{
		struct briefs_inode_info *binfo = briefs_i(inode);
		briefs_touch_inode(inode, &binfo->disk_inode, false);
		mark_inode_dirty(inode);
	}

	/* Journal the nlink change */
	briefs_journal_inode_update(bsi->journal, inode);

	/* Persist the target inode with updated nlink */
	{
		struct briefs_inode_info *binfo = briefs_i(inode);
		binfo->disk_inode.nlinks = inode->i_nlink;
		ret = briefs_persist_disk_inode(dir->i_sb, inode->i_ino,
					&binfo->disk_inode, false,
					binfo);
		if (ret) {
			pr_err("briefs: link failed to persist target inode: %d\n", ret);
			briefs_unwind_new_entry(dir, new_dentry, inode, bsi);
			return ret;
		}
	}

	/* Update and persist parent directory */
	ret = briefs_update_parent_dir(dir, bsi,
						BRIEFS_DIR_ENTRY_PREFIX_LEN + new_dentry->d_name.len,
						0);
	if (ret) {
		pr_err("briefs: link failed to update parent dir: %d\n", ret);
		briefs_unwind_new_entry(dir, new_dentry, inode, bsi);
		return ret;
	}

	ihold(inode);
	d_instantiate(new_dentry, inode);

	pr_debug("briefs: link inode %lu now has %u links\n", (unsigned long)inode->i_ino, inode->i_nlink);
	ret = briefs_dir_sync(dir);
	return ret;
}


/* briefs_empty_dir - check if a directory is empty by scanning the trie. Since
 * briefs does not store . or .. in the trie (dir_emit_dots handles those), any
 * entry present means that the directory is not empty. */
static int briefs_empty_dir(struct inode *inode, int *ret){
	struct briefs_inode_info *binfo;
	int res;

	binfo = briefs_i(inode);
	mutex_lock(&binfo->trie_lock);
	if (binfo->disk_inode.dir_trie_root != 0) {
		struct trie_iter *iter;
		char *entry_name_buf;
		int entry_name_len;
		u64 entry_ino;
		u8 entry_type;

		iter = briefs_trie_iter_alloc();
		if (!iter) {
			*ret = -ENOMEM;
			mutex_unlock(&binfo->trie_lock);
			return 0;
		}
		entry_name_buf = kmalloc(BRIEFS_NAME_LEN + 1, GFP_KERNEL);
		if (!entry_name_buf) {
			kfree(iter);
			*ret = -ENOMEM;
			mutex_unlock(&binfo->trie_lock);
			return 0;
		}

		briefs_trie_iter_init(iter, &binfo->disk_inode, binfo->trie_gen);
		res = briefs_trie_iter_next(inode->i_sb, iter, binfo->trie_gen,
									   &entry_ino, &entry_type,
									   entry_name_buf, &entry_name_len);

		/* for the love of all that is good, remove this as soon as it
		 * isn't needed.  %.*s: the trie iterator fills exactly
		 * entry_name_len bytes and does not NUL-terminate (2026-12-06
		 * audit: %s could walk past the buffer).
		 */
		pr_debug("briefs: rmdir found entry '%.*s'\n",
			 entry_name_len, entry_name_buf);

		kfree(entry_name_buf);
		briefs_trie_iter_free(iter);
		if (res == 0) {
			/* Found an entry — directory not empty */
			pr_debug("briefs: rmdir not empty (entry found)\n");
			*ret = -ENOTEMPTY;
			mutex_unlock(&binfo->trie_lock);
			return 0;
		}
	}
	mutex_unlock(&binfo->trie_lock);
	return 1;
}

/* briefs_unlink_common - common unlink/rmdir logic */
static int briefs_unlink_common(struct inode *dir, struct dentry *dentry) {
	struct briefs_sb_info *bsi;
	struct inode *inode;
	struct briefs_inode_info *binfo;
	unsigned int old_inode_nlink, old_dir_nlink;
	u8 ftype;
	int ret;

	pr_debug("briefs: common unlink/rmdir logic %pd\n", dentry);

	inode = d_inode(dentry);
	if (!inode)
		return -ENOENT;

	bsi = dir->i_sb->s_fs_info;
	ftype = (inode->i_mode & S_IFMT) >> 12;
	old_inode_nlink = inode->i_nlink;
	old_dir_nlink = dir->i_nlink;

	/* Remove the directory entry from the parent first. */
	ret = briefs_remove_dir_entry(dir, dentry->d_name.name, dentry->d_name.len);
	if (ret) {
		pr_debug("briefs: removing %pd failed\n", dentry);
		return ret;
	}

	/* Log directory entry deletion only after the trie is changed. */
	ret = briefs_journal_dir_del(bsi->journal, dir->i_ino, dentry);
	if (ret) {
		pr_debug("briefs: journaling %pd failed\n", dentry);
		goto restore_entry;
	}

	/*
	 * Drop nlink and mark inode dirty. The VFS will eventually evict
	 * this inode (when cache pressure occurs or on unmount), at which
	 * point briefs_evict_inode will free the data blocks and inode number.
	 *
	 * Without this mark_inode_dirty, the VFS might not write back the
	 * nlink=0 to disk or evict the inode promptly.
	 */
	if (S_ISDIR(inode->i_mode)) {
		drop_nlink(dir);
		clear_nlink(inode);
	} else {
		drop_nlink(inode);
	}

	/* Bump the target inode's ctime: an nlink drop / removal is a metadata
	 * change, so ctime must advance (generic/755; cf. btrfs 9b378f6a
	 * "update target inode's ctime on unlink").  briefs_journal_inode_update()
	 * below reads the timestamps straight from the VFS inode, so setting it
	 * here propagates to both the journal record and the later writeback. */
	inode_set_ctime_to_ts(inode, current_time(inode));
	mark_inode_dirty(inode);

	/* Journal the target inode nlink change */
	briefs_journal_inode_update(bsi->journal, inode);

	/* Update parent directory size and persist (nlink was already adjusted) */
	ret = briefs_update_parent_dir(dir, bsi,
					-(ssize_t)(BRIEFS_DIR_ENTRY_PREFIX_LEN + dentry->d_name.len),
					0);
	if (ret) {
		pr_err("briefs: failed to update parent dir after unlink: %d\n", ret);
		goto restore_nlink;
	}

	pr_debug("briefs: leaving common unlink/rmdir logic %pd\n", dentry);
	return 0;

restore_nlink:
	/* Restore nlink and persist so the inode matches the restored entry. */
	binfo = briefs_i(inode);
	if (S_ISDIR(inode->i_mode)) {
		set_nlink(dir, old_dir_nlink);
		set_nlink(inode, old_inode_nlink);
	} else {
		set_nlink(inode, old_inode_nlink);
	}
	binfo->disk_inode.nlinks = inode->i_nlink;
	if (briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
				      &binfo->disk_inode, false, briefs_i(inode)))
		pr_warn_ratelimited("briefs: inode %lu persist failed\n",
				    (unsigned long)inode->i_ino);

restore_entry:
	/* Restore the directory entry and emit a compensating journal record. */
	if (briefs_add_dir_entry(dir, dentry->d_name.name, dentry->d_name.len,
				 inode->i_ino, ftype) == 0)
		briefs_journal_dir_add(bsi->journal, dir->i_ino, inode->i_ino, dentry, ftype);

	return ret;
}

/* briefs_unlink - remove a directory entry */
int briefs_unlink(struct inode *dir, struct dentry *dentry) {
	struct inode *inode = d_inode(dentry);
	int ret;

	pr_debug("briefs: unlink %pd\n", dentry);

	if (!inode)
		return -ENOENT;

	/* POSIX: unlink on a directory must fail with EISDIR */
	if (S_ISDIR(inode->i_mode))
		return -EISDIR;

	ret = briefs_unlink_common(dir, dentry);

	pr_debug("briefs: unlinked %pd\n", dentry);
	if (ret == 0)
		ret = briefs_dir_sync(dir);
	return ret;
}

/* briefs_rmdir - remove a directory after checking that it's empty. */
int briefs_rmdir(struct inode *dir, struct dentry *dentry) {
	struct inode *inode = d_inode(dentry);
	int ret;

	pr_debug("briefs: rmdir %pd\n", dentry);

	if (!inode)
		return -ENOENT;

	if (!S_ISDIR(inode->i_mode))
		return -ENOTDIR;

	/* Check if the director is empty */
	if (!briefs_empty_dir(inode, &ret)) {
		return ret;
	}

	ret = briefs_unlink_common(dir, dentry);

	pr_debug("briefs: rmdir'd %pd\n", dentry);
	if (ret == 0)
		ret = briefs_dir_sync(dir);
	return ret;
}

/*
 * briefs_rename_exchange - implement RENAME_EXCHANGE: atomically swap two
 * directory entries so that old_name names new_dentry's inode and new_name
 * names old_dentry's inode.  Both entries must exist (the VFS checks this for
 * EXCHANGE).  No link counts change for non-directories; for a crossed
 * directory each side's parent_inode pointer and the parent ".." link counts
 * are updated.  Both moved inodes and both parent dirs get ctime (and mtime
 * for the dirs) advanced.
 *
 * The swap is journaled as four records (del old, add old->new, del new, add
 * new->old) rather than a single "repoint" op: replay_dir_update() maps
 * briefs_trie_insert's -EEXIST to 0 (leaving the old pointer in place), so an
 * insert-on-existing-name record would not re-point on replay.  Remove+add
 * re-derives the swap correctly.
 */
static int briefs_rename_exchange(struct inode *old_dir, struct dentry *old_dentry,
                                  struct inode *new_dir, struct dentry *new_dentry)
{
	struct briefs_sb_info *bsi = old_dir->i_sb->s_fs_info;
	struct inode *old_inode = d_inode(old_dentry);
	struct inode *new_inode = d_inode(new_dentry);
	struct briefs_inode_info *old_binfo = briefs_i(old_inode);
	struct briefs_inode_info *new_binfo = briefs_i(new_inode);
	const char *old_name = old_dentry->d_name.name;
	size_t old_len = old_dentry->d_name.len;
	const char *new_name = new_dentry->d_name.name;
	size_t new_len = new_dentry->d_name.len;
	u64 old_parent_saved = 0, new_parent_saved = 0;
	unsigned old_olddir_nlink = 0, old_newdir_nlink = 0;
	bool old_is_dir = S_ISDIR(old_inode->i_mode);
	bool new_is_dir = S_ISDIR(new_inode->i_mode);
	bool cross = (old_dir != new_dir);
	bool xch_changed = false;
	u8 old_ftype = (old_inode->i_mode & S_IFMT) >> 12;
	u8 new_ftype = (new_inode->i_mode & S_IFMT) >> 12;
	struct timespec64 now;
	int ret;

	/* Swap the trie entries: old_name -> new_inode, new_name -> old_inode. */
	ret = briefs_remove_dir_entry(old_dir, old_name, old_len);
	if (ret) goto fail;
	ret = briefs_journal_dir_update(bsi->journal, old_dir->i_ino, 0,
					old_name, old_len, 1, 0);
	if (ret) goto fail;
	ret = briefs_add_dir_entry(old_dir, old_name, old_len, new_inode->i_ino, new_ftype);
	if (ret) goto fail;
	ret = briefs_journal_dir_update(bsi->journal, old_dir->i_ino, new_inode->i_ino,
					old_name, old_len, 0, new_ftype);
	if (ret) goto fail;

	ret = briefs_remove_dir_entry(new_dir, new_name, new_len);
	if (ret) goto fail;
	ret = briefs_journal_dir_update(bsi->journal, new_dir->i_ino, 0,
					new_name, new_len, 1, 0);
	if (ret) goto fail;
	ret = briefs_add_dir_entry(new_dir, new_name, new_len, old_inode->i_ino, old_ftype);
	if (ret) goto fail;
	ret = briefs_journal_dir_update(bsi->journal, new_dir->i_ino, old_inode->i_ino,
					new_name, new_len, 0, old_ftype);
	if (ret) goto fail;

	/* Cross-directory directory moves: swap parent_inode + ".." link counts.
	 * If both are dirs, each parent loses one subdir link and gains one, so
	 * the net nlink change is zero (we still record the saved values to undo
	 * on failure).  Non-dir inodes carry no parent/link state. */
	if (cross) {
		old_olddir_nlink = old_dir->i_nlink;
		old_newdir_nlink = new_dir->i_nlink;
		old_parent_saved = old_binfo->disk_inode.parent_inode;
		new_parent_saved = new_binfo->disk_inode.parent_inode;
		if (old_is_dir) {
			old_binfo->disk_inode.parent_inode = new_dir->i_ino;
			drop_nlink(old_dir);
			inc_nlink(new_dir);
			xch_changed = true;
		}
		if (new_is_dir) {
			new_binfo->disk_inode.parent_inode = old_dir->i_ino;
			drop_nlink(new_dir);
			inc_nlink(old_dir);
			xch_changed = true;
		}
	}

	/* ctime on both moved inodes; mtime/ctime on both parent dirs. */
	now = current_time(old_inode);
	inode_set_ctime_to_ts(old_inode, now);
	briefs_sync_inode_times(old_inode, &old_binfo->disk_inode);
	ret = briefs_persist_disk_inode(old_inode->i_sb, old_inode->i_ino,
					&old_binfo->disk_inode, false, briefs_i(old_inode));
	if (ret) goto fail;
	briefs_journal_inode_update(bsi->journal, old_inode);
	mark_inode_dirty(old_inode);

	now = current_time(new_inode);
	inode_set_ctime_to_ts(new_inode, now);
	briefs_sync_inode_times(new_inode, &new_binfo->disk_inode);
	ret = briefs_persist_disk_inode(new_inode->i_sb, new_inode->i_ino,
					&new_binfo->disk_inode, false, briefs_i(new_inode));
	if (ret) goto fail;
	briefs_journal_inode_update(bsi->journal, new_inode);
	mark_inode_dirty(new_inode);

	ret = briefs_update_parent_dir(old_dir, bsi, 0, 0);
	if (ret) goto fail;
	if (cross) {
		ret = briefs_update_parent_dir(new_dir, bsi, 0, 0);
		if (ret) goto fail;
	}

	return briefs_rename_sync_dirs(old_dir, new_dir);

fail:
	/* Restore the pre-swap entries (idempotent: remove whatever sits at each
	 * name, then re-add the original pointer; -ENOENT/-EEXIST are absorbed by
	 * the helpers' update-in-place fallback) and the saved nlink/parent state. */
	briefs_remove_dir_entry(old_dir, old_name, old_len);
	briefs_journal_dir_update(bsi->journal, old_dir->i_ino, 0, old_name, old_len, 1, 0);
	briefs_add_dir_entry(old_dir, old_name, old_len, old_inode->i_ino, old_ftype);
	briefs_journal_dir_update(bsi->journal, old_dir->i_ino, old_inode->i_ino,
				  old_name, old_len, 0, old_ftype);
	briefs_remove_dir_entry(new_dir, new_name, new_len);
	briefs_journal_dir_update(bsi->journal, new_dir->i_ino, 0, new_name, new_len, 1, 0);
	briefs_add_dir_entry(new_dir, new_name, new_len, new_inode->i_ino, new_ftype);
	briefs_journal_dir_update(bsi->journal, new_dir->i_ino, new_inode->i_ino,
				  new_name, new_len, 0, new_ftype);

	if (xch_changed) {
		set_nlink(old_dir, old_olddir_nlink);
		set_nlink(new_dir, old_newdir_nlink);
		if (old_is_dir)
			old_binfo->disk_inode.parent_inode = old_parent_saved;
		if (new_is_dir)
			new_binfo->disk_inode.parent_inode = new_parent_saved;
	}
	return ret;
}

/*
 * briefs_repoint_dir_entry - update the inode and file type of an existing
 * directory entry IN PLACE, without removing and re-inserting it.  Unlike
 * briefs_add_dir_entry, this performs no trie allocation, so it cannot fail
 * ENOSPC and frees no trie page.  Used by briefs_rename_whiteout to repoint
 * the old entry at the whiteout inode (and to restore it back to the source
 * on rollback) without touching the block allocator.
 */
static int briefs_repoint_dir_entry(struct inode *dir, const char *name,
				     size_t name_len, u64 new_ino, u8 new_type)
{
	struct briefs_inode_info *binfo = briefs_i(dir);
	int ret;

	mutex_lock(&binfo->trie_lock);
	ret = briefs_trie_update_entry(dir->i_sb, &binfo->disk_inode,
				       name, name_len, new_ino, new_type);
	if (ret == 0)
		binfo->trie_gen++;
	mutex_unlock(&binfo->trie_lock);
	return ret;
}

/*
 * briefs_rename_replace_target - remove an existing destination entry.
 *
 * Shared by plain rename and RENAME_WHITEOUT.  Returns 0 when there was no
 * target or it was removed and accounted for.  On error, *target_removed says
 * whether the entry was already removed: if true the caller must run its
 * fail_target restore path; if false nothing was mutated and the caller can
 * return the error directly.  *old_target_ftype is set for the restore.
 */
static int briefs_rename_replace_target(struct inode *new_dir,
					struct dentry *new_dentry,
					struct briefs_sb_info *bsi,
					bool *target_removed,
					u8 *old_target_ftype)
{
	struct inode *old_target;
	struct briefs_inode_info *old_target_binfo = NULL;
	int ret;

	if (!d_really_is_positive(new_dentry))
		return 0;

	old_target = d_inode(new_dentry);
	if (old_target) {
		old_target_binfo = briefs_i(old_target);
		*old_target_ftype = (old_target->i_mode & S_IFMT) >> 12;
	}

	/*
	 * Renaming over an existing directory requires the target to be
	 * empty.  The VFS does NOT check this for ->rename (unlike rmdir),
	 * so the filesystem must; otherwise a non-empty target would be
	 * silently replaced and its children orphaned (generic/023:
	 * dire/tree and tree/tree must return -ENOTEMPTY).  Non-dir targets
	 * are always replaceable; dir-over-non-dir / non-dir-over-dir are
	 * already rejected as -ENOTDIR/-EISDIR by the VFS via may_delete.
	 */
	if (old_target && S_ISDIR(old_target->i_mode)) {
		int eret = 0;

		if (!briefs_empty_dir(old_target, &eret))
			return eret;	/* -ENOTEMPTY (or -ENOMEM) */
	}

	ret = briefs_remove_dir_entry(new_dir, new_dentry->d_name.name,
				      new_dentry->d_name.len);
	if (ret)
		return ret;
	*target_removed = true;

	ret = briefs_journal_dir_del(bsi->journal, new_dir->i_ino, new_dentry);
	if (ret)
		return ret;

	/*
	 * Drop the target's link count.  For non-directories this may bring
	 * nlink to 0, in which case the VFS will evict the inode and free its
	 * data.  For directories we also need to clear the parent's extra link.
	 * Note: the VFS has already checked that the target is empty for
	 * directory renames.
	 */
	if (old_target) {
		if (S_ISDIR(old_target->i_mode)) {
			drop_nlink(new_dir);
			clear_nlink(old_target);
		} else {
			drop_nlink(old_target);
			mark_inode_dirty(old_target);
		}
		old_target_binfo->disk_inode.nlinks = old_target->i_nlink;
		briefs_journal_inode_update(bsi->journal, old_target);
		ret = briefs_persist_disk_inode(old_target->i_sb,
						old_target->i_ino,
						&old_target_binfo->disk_inode,
						false, briefs_i(old_target));
		if (ret)
			return ret;
	}

	return briefs_update_parent_dir(new_dir, bsi, 0, 0);
}

/*
 * briefs_rename_move_parent - update cross-directory nlink/parent state.
 *
 * A directory moved to a different parent drops a link from the old parent,
 * gains one on the new, and records the new parent inode.  Returns 0 when the
 * rename is not cross-directory (with *changed left false).  On a persist
 * error *changed is already true, so the caller's fail path restores the
 * saved nlink/parent state.
 */
static int briefs_rename_move_parent(struct inode *old_dir,
				     struct inode *new_dir,
				     struct inode *inode,
				     struct briefs_sb_info *bsi,
				     struct briefs_inode_info **moved_binfo,
				     u64 *old_parent_ino, bool *changed)
{
	struct briefs_inode_info *binfo;
	int ret;

	if (old_dir == new_dir || !S_ISDIR(inode->i_mode))
		return 0;

	binfo = briefs_i(inode);
	*old_parent_ino = binfo->disk_inode.parent_inode;
	drop_nlink(old_dir);
	inc_nlink(new_dir);
	binfo->disk_inode.parent_inode = new_dir->i_ino;

	*moved_binfo = binfo;
	*changed = true;

	briefs_journal_inode_update(bsi->journal, old_dir);
	briefs_journal_inode_update(bsi->journal, new_dir);
	briefs_journal_inode_update(bsi->journal, inode);

	ret = briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
					&binfo->disk_inode, false, briefs_i(inode));
	return ret;
}

/*
 * briefs_rename_restore_parent - undo briefs_rename_move_parent().
 *
 * Restore the saved nlink counts and the moved inode's parent_inode, then
 * persist and journal the three inodes.  Called only when the move was
 * applied and a later step failed.
 */
static void briefs_rename_restore_parent(struct inode *old_dir,
					 struct inode *new_dir,
					 struct inode *inode,
					 struct briefs_sb_info *bsi,
					 struct briefs_inode_info *moved_binfo,
					 u64 old_parent_ino,
					 unsigned int old_olddir_nlink,
					 unsigned int old_newdir_nlink)
{
	set_nlink(old_dir, old_olddir_nlink);
	set_nlink(new_dir, old_newdir_nlink);
	moved_binfo->disk_inode.parent_inode = old_parent_ino;
	if (briefs_persist_disk_inode(inode->i_sb, inode->i_ino,
				      &moved_binfo->disk_inode, false, briefs_i(inode)))
		pr_warn_ratelimited("briefs: inode %lu persist failed\n",
				    (unsigned long)inode->i_ino);
	briefs_journal_inode_update(bsi->journal, old_dir);
	briefs_journal_inode_update(bsi->journal, new_dir);
	briefs_journal_inode_update(bsi->journal, inode);
}

/*
 * briefs_rename_touch_moved - advance and journal the moved inode's ctime.
 *
 * Renaming changes which directory entry points at @inode, so its ctime must
 * advance (POSIX; generic/003 ctime check).  Set the VFS time, mirror it into
 * the on-disk inode, persist, and journal a full snapshot so a crash recovers
 * the new ctime.
 */
static int briefs_rename_touch_moved(struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	int ret;

	briefs_touch_inode(inode, &binfo->disk_inode, false);
	ret = briefs_persist_and_journal_inode(inode->i_sb, inode,
					       &binfo->disk_inode, false);
	if (ret)
		return ret;
	mark_inode_dirty(inode);
	return 0;
}

/*
 * briefs_rename_restore_target - re-add a replaced target after a failure.
 *
 * briefs_rename_replace_target() removed the destination entry; put it back
 * with the inode the dentry still references and journal the compensating
 * add.  A re-add failure is ignored, matching the historical rollback.
 */
static void briefs_rename_restore_target(struct inode *new_dir,
					 struct dentry *new_dentry,
					 struct briefs_sb_info *bsi,
					 bool target_removed,
					 u8 old_target_ftype)
{
	u64 target_ino;

	if (!target_removed)
		return;

	target_ino = new_dentry->d_inode ? new_dentry->d_inode->i_ino : 0;
	if (briefs_add_dir_entry(new_dir, new_dentry->d_name.name,
				 new_dentry->d_name.len, target_ino,
				 old_target_ftype) == 0)
		briefs_journal_dir_add(bsi->journal, new_dir->i_ino, target_ino,
				       new_dentry, old_target_ftype);
}

/*
 * briefs_rename_whiteout - RENAME_WHITEOUT with the in-place repoint ordering
 * from ext4 commit 6b4b8e6b4ad8 ("ext4: fix bug for rename with RENAME_WHITEOUT")
 * so the source cannot be lost under ENOSPC.
 *
 * Order:
 *   1. Remove an existing target (if any).  A failure here is before any
 *      source mutation, so the source is untouched (restore target + return).
 *   2. Allocate the whiteout inode -- the ENOSPC-prone step against the inode
 *      table.  Failure here aborts before the source entry is touched.
 *   3. Repoint the old entry to the whiteout IN PLACE.  No trie allocation,
 *      so this cannot fail ENOSPC and frees no trie page.
 *   4. Add the new entry pointing at the source inode -- the ENOSPC-prone trie
 *      step.  On failure, restore the old entry back to the source IN PLACE
 *      (again no allocation) and abort the whiteout; the source is intact and
 *      no rollback allocation is needed.
 *   5. Cross-dir nlink/parent, parent-dir mtimes, source ctime, whiteout inode
 *      snapshot.
 *
 * The old order (used by the former briefs_make_whiteout, called AFTER the
 * rename) removed the old entry, added the new entry, and only then created
 * the whiteout at the old name.  Under ENOSPC the rollback's re-add of the old
 * name could itself fail: briefs_trie_free_node() frees a trie page back to the
 * block allocator once it becomes empty, and the new entry's add could consume
 * that freed block, so the re-add had no free block and silently dropped the
 * source (generic/626).  Repointing in place never frees the old entry's page,
 * so the only allocation that can fail is the whiteout inode (step 2) and the
 * new-entry add (step 4) -- both performed before the source entry is mutated
 * or restored in place without allocation.
 *
 * Journal: the live repoint is recorded as a remove(old) + add(whiteout@old)
 * pair so crash replay re-derives old->whiteout.  A failed rename records the
 * compensating remove(whiteout@old) + add(source@old) so replay restores
 * old->source, plus inode_free(whiteout) so the whiteout inode is reclaimed.
 */
static int briefs_rename_whiteout(struct mnt_idmap *idmap,
				   struct inode *old_dir, struct dentry *old_dentry,
				   struct inode *new_dir, struct dentry *new_dentry,
				   struct inode *inode, u8 ftype)
{
	struct briefs_sb_info *bsi = old_dir->i_sb->s_fs_info;
	struct inode *whiteout_inode = NULL;
	struct briefs_inode_info *moved_binfo = NULL;
	unsigned int old_olddir_nlink = old_dir->i_nlink;
	unsigned int old_newdir_nlink = new_dir->i_nlink;
	u64 old_parent_ino = 0;
	u8 old_target_ftype = 0;
	const u8 whiteout_ftype = S_IFCHR >> 12;
	int ret;
	bool target_removed = false;
	bool old_repointed = false;
	bool new_added = false;
	bool crossdir_changed = false;

	/* 1. Replace an existing target.  Failure here is before any source
	 *    mutation, so the source is untouched. */
	ret = briefs_rename_replace_target(new_dir, new_dentry, bsi,
					   &target_removed,
					   &old_target_ftype);
	if (ret) {
		if (target_removed)
			goto fail_target;
		return ret;
	}

	/* 2. Allocate the whiteout inode before mutating the source entry. */
	whiteout_inode = briefs_new_inode(idmap, old_dir, old_dentry,
					  S_IFCHR | WHITEOUT_MODE, WHITEOUT_DEV);
	if (IS_ERR(whiteout_inode)) {
		ret = PTR_ERR(whiteout_inode);
		whiteout_inode = NULL;
		goto fail_target;
	}

	/* Journal the whiteout inode snapshot BEFORE any dir record that
	 * references it, so crash replay reconstructs the char-dev inode
	 * before a lookup can resolve the old name to it.  The whiteout's
	 * on-disk inode is stable after briefs_new_inode (no extents, no
	 * parent_inode for a chardev), so this snapshot is final. */
	ret = briefs_journal_current_inode(bsi->journal, whiteout_inode);
	if (ret)
		goto fail_whiteout_inode;

	/* 3. Repoint the old entry to the whiteout in place (no allocation). */
	ret = briefs_repoint_dir_entry(old_dir, old_dentry->d_name.name,
				       old_dentry->d_name.len,
				       whiteout_inode->i_ino, whiteout_ftype);
	if (ret)
		goto fail_whiteout_inode;
	old_repointed = true;
	/* Replay re-derives this as remove(source@old) + add(whiteout@old). */
	ret = briefs_journal_dir_del(bsi->journal, old_dir->i_ino, old_dentry);
	if (ret)
		goto fail;
	ret = briefs_journal_dir_update(bsi->journal, old_dir->i_ino,
					whiteout_inode->i_ino,
					old_dentry->d_name.name,
					old_dentry->d_name.len, 0, whiteout_ftype);
	if (ret)
		goto fail;

	/* 4. Add the new entry pointing at the source inode.  ENOSPC-prone; on
	 *    failure the fail path restores the old entry in place (no alloc). */
	ret = briefs_add_dir_entry(new_dir, new_dentry->d_name.name,
				   new_dentry->d_name.len, inode->i_ino, ftype);
	if (ret)
		goto fail;
	new_added = true;
	ret = briefs_journal_dir_add(bsi->journal, new_dir->i_ino, inode->i_ino,
				     new_dentry, ftype);
	if (ret)
		goto fail;

	/* 5. Cross-directory rename nlink/parent_inode. */
	ret = briefs_rename_move_parent(old_dir, new_dir, inode, bsi,
					&moved_binfo, &old_parent_ino,
					&crossdir_changed);
	if (ret)
		goto fail;

	ret = briefs_update_parent_dir(old_dir, bsi, 0, 0);
	if (ret)
		goto fail;
	if (old_dir != new_dir) {
		ret = briefs_update_parent_dir(new_dir, bsi, 0, 0);
		if (ret)
			goto fail;
	}

	/* Renaming moves which entry points at @inode, so its ctime advances. */
	ret = briefs_rename_touch_moved(inode);
	if (ret)
		goto fail;

	/* Parent-dir mtime/size for the new whiteout entry at the old name. */
	{
		ret = briefs_update_parent_dir(old_dir, bsi,
				BRIEFS_DIR_ENTRY_PREFIX_LEN + old_dentry->d_name.len, 0);
		if (ret)
			goto fail;
		mark_inode_dirty(whiteout_inode);
		/* nlink=1 keeps the whiteout inode resident on disk; drop our ref. */
		iput(whiteout_inode);
		whiteout_inode = NULL;
	}

	pr_debug("briefs: renamed (whiteout) %pd -> %pd\n", old_dentry, new_dentry);
	return briefs_rename_sync_dirs(old_dir, new_dir);

fail:
	/* Undo in reverse order.  Restore the old entry to the source IN PLACE
	 * first (overwriting the whiteout link) so aborting the whiteout inode
	 * leaves no dangling dir entry.  None of this allocates, so it cannot
	 * fail ENOSPC. */
	if (crossdir_changed)
		briefs_rename_restore_parent(old_dir, new_dir, inode, bsi,
					     moved_binfo, old_parent_ino,
					     old_olddir_nlink,
					     old_newdir_nlink);
	if (new_added) {
		briefs_remove_dir_entry(new_dir, new_dentry->d_name.name,
					new_dentry->d_name.len);
		briefs_journal_dir_del(bsi->journal, new_dir->i_ino, new_dentry);
	}
	if (old_repointed) {
		briefs_repoint_dir_entry(old_dir, old_dentry->d_name.name,
					 old_dentry->d_name.len,
					 inode->i_ino, ftype);
		briefs_journal_dir_del(bsi->journal, old_dir->i_ino, old_dentry);
		briefs_journal_dir_add(bsi->journal, old_dir->i_ino, inode->i_ino,
				      old_dentry, ftype);
	}
	if (whiteout_inode) {
		briefs_create_abort(old_dir->i_sb, old_dir, whiteout_inode,
				    NULL, false);
		whiteout_inode = NULL;
	}
	return ret;

fail_whiteout_inode:
	/* Repoint failed before the old entry was mutated.  Abort the whiteout
	 * and restore the target if one was removed. */
	briefs_create_abort(old_dir->i_sb, old_dir, whiteout_inode, NULL, false);
	whiteout_inode = NULL;
fail_target:
	briefs_rename_restore_target(new_dir, new_dentry, bsi,
				     target_removed, old_target_ftype);
	return ret;
}

/* briefs_rename - rename a directory entry */
int briefs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry,
                  struct inode *new_dir, struct dentry *new_dentry, unsigned int flags) {
	struct briefs_sb_info *bsi;
	struct inode *inode;
	struct briefs_inode_info *moved_binfo = NULL;
	unsigned int old_olddir_nlink, old_newdir_nlink;
	u64 old_parent_ino = 0;
	u8 ftype;
	int ret;
	bool old_removed = false;
	bool new_added = false;
	bool crossdir_changed = false;
	bool target_removed = false;
	u8 old_target_ftype = 0;

	pr_debug("briefs: rename %pd -> %pd\n", old_dentry, new_dentry);

	inode = d_inode(old_dentry);
	if (!inode)
		return -ENOENT;

	bsi = old_dir->i_sb->s_fs_info;
	ftype = (inode->i_mode & S_IFMT) >> 12;
	old_olddir_nlink = old_dir->i_nlink;
	old_newdir_nlink = new_dir->i_nlink;

	/* RENAME_EXCHANGE swaps the two entries rather than overwriting; the VFS
	 * rejects EXCHANGE combined with NOREPLACE/WHITEOUT, so handle it alone. */
	if (flags & RENAME_EXCHANGE)
		return briefs_rename_exchange(old_dir, old_dentry, new_dir, new_dentry);

	/* RENAME_WHITEOUT must allocate the whiteout inode and repoint the old
	 * entry to it BEFORE adding the new entry, so an ENOSPC aborts with the
	 * source intact (ext4 commit 6b4b8e6b4ad8).  Handle it in a dedicated
	 * helper; the plain-rename path below never sees RENAME_WHITEOUT. */
	if (flags & RENAME_WHITEOUT)
		return briefs_rename_whiteout(idmap, old_dir, old_dentry,
					       new_dir, new_dentry, inode, ftype);

	if (flags & RENAME_NOREPLACE) {
		if (d_really_is_positive(new_dentry))
			return -EEXIST;
	}

	/*
	 * If the target exists, we must remove it before adding the new name.
	 * The caller has already validated that the operation is permitted
	 * (directory targets are rejected by the VFS, etc.).
	 */
	ret = briefs_rename_replace_target(new_dir, new_dentry, bsi,
					   &target_removed,
					   &old_target_ftype);
	if (ret) {
		if (target_removed)
			goto fail_target;
		return ret;
	}

	/*
	 * Do NOT iput(old_target) here. The VFS owns that inode reference
	 * (new_dentry holds it) and drops it via dput -> __dentry_kill -> iput
	 * after ->rename returns, which is what drives eviction of the
	 * nlink==0 target. Calling iput ourselves is a double-put: it evicts
	 * the inode prematurely, and the VFS's later iput then hits
	 * BUG_ON(inode->i_state & I_CLEAR) in iput() (kernel BUG at
	 * fs/inode.c:1893), which is what crashed `make menuconfig` saves.
	 */

	/* Remove old entry first; only journal after the trie is changed. */
	ret = briefs_remove_dir_entry(old_dir, old_dentry->d_name.name, old_dentry->d_name.len);
	if (ret)
		return ret;
	old_removed = true;

	ret = briefs_journal_dir_del(bsi->journal, old_dir->i_ino, old_dentry);
	if (ret)
		goto fail;

	/* Add new entry; only journal after the trie is changed. */
	ret = briefs_add_dir_entry(new_dir, new_dentry->d_name.name, new_dentry->d_name.len,
				   inode->i_ino, ftype);
	if (ret)
		goto fail;
	new_added = true;

	ret = briefs_journal_dir_add(bsi->journal, new_dir->i_ino, inode->i_ino, new_dentry, ftype);
	if (ret)
		goto fail;

	/* Handle cross-directory rename: update nlink and parent_inode */
	ret = briefs_rename_move_parent(old_dir, new_dir, inode, bsi,
					&moved_binfo, &old_parent_ino,
					&crossdir_changed);
	if (ret)
		goto fail;

	/* Persist parent directory nlink changes */
	ret = briefs_update_parent_dir(old_dir, bsi, 0, 0);
	if (ret)
		goto fail;

	if (old_dir != new_dir) {
		ret = briefs_update_parent_dir(new_dir, bsi, 0, 0);
		if (ret)
			goto fail;
	}

	/* Renaming changes which directory entry points at @inode, so the moved
	 * inode's ctime must advance (POSIX; generic/003 ctime check).  Set the
	 * VFS time, mirror it into the on-disk inode, persist, and journal a full
	 * snapshot so a crash recovers the new ctime.  briefs_update_parent_dir
	 * above handled the directory mtimes; the inode itself still needs this. */
	ret = briefs_rename_touch_moved(inode);
	if (ret)
		goto fail;

	pr_debug("briefs: renamed %pd -> %pd\n", old_dentry, new_dentry);
	return briefs_rename_sync_dirs(old_dir, new_dir);

fail:
	/* Restore cross-directory nlink and parent_inode state. */
	if (crossdir_changed)
		briefs_rename_restore_parent(old_dir, new_dir, inode, bsi,
					     moved_binfo, old_parent_ino,
					     old_olddir_nlink,
					     old_newdir_nlink);

	/* Undo the new entry and its journal record. */
	if (new_added) {
		briefs_remove_dir_entry(new_dir, new_dentry->d_name.name, new_dentry->d_name.len);
		briefs_journal_dir_del(bsi->journal, new_dir->i_ino, new_dentry);
	}

	/* Restore the old entry and emit a compensating journal record. */
	if (old_removed) {
		if (briefs_add_dir_entry(old_dir, old_dentry->d_name.name, old_dentry->d_name.len,
					 inode->i_ino, ftype) == 0)
			briefs_journal_dir_add(bsi->journal, old_dir->i_ino, inode->i_ino, old_dentry, ftype);
	}

	return ret;

fail_target:
	if (target_removed) {
		if (briefs_add_dir_entry(new_dir, new_dentry->d_name.name, new_dentry->d_name.len,
					 new_dentry->d_inode ? new_dentry->d_inode->i_ino : 0,
					 old_target_ftype) == 0)
			briefs_journal_dir_add(bsi->journal, new_dir->i_ino,
					       new_dentry->d_inode ? new_dentry->d_inode->i_ino : 0,
					       new_dentry, old_target_ftype);
	}
	return ret;
}
