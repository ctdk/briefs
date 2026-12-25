// SPDX-License-Identifier: GPL-2.0-only OR MIT

/* Briefs journal replay: parse the ring and re-derive the on-disk state. */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>

#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"
#include "briefs_debug.h"
#include "journal_internal.h"

/**********************************************************************
 * Replay helpers — operate on raw disk blocks, no VFS inode context.
 **********************************************************************/

/*
 * Read an on-disk inode by inode number.
 * Returns a pointer into the buffer (caller must brelse the bh).
 */

/*
 * Replay a JRN_DIR_UPDATE record (op=0 = add, op=1 = delete).
 * Returns 0 on success or if inode was freed (skippable).
 * Returns -EIO on real I/O errors (caller should fail mount).
 */
static int replay_dir_update(struct super_block *sb, struct jrn_dir_update *rec)
{
	struct inode *parent;
	struct briefs_inode_info *binfo;
	int ret;
	u64 parent_ino = le64_to_cpu(rec->parent_ino);
	u64 child_ino = le64_to_cpu(rec->child_ino);
	u32 name_len = le32_to_cpu(rec->name_len);

	pr_debug("briefs: replay dir_update parent=%llu child=%llu op=%u name=%.*s\n",
		 parent_ino, child_ino, rec->op,
		 name_len < 64 ? (int)name_len : 64, rec->name);

	parent = briefs_iget(sb, parent_ino);
	if (IS_ERR(parent)) {
		ret = PTR_ERR(parent);
		/* -EINVAL means inode magic was 0 (freed inode) - skippable.
		 * -EIO or other errors mean real I/O failure - should fail mount. */
		if (ret == -EINVAL) {
			pr_debug("briefs: replay skipping freed parent inode %llu\n",
				parent_ino);
			return 0;
		}
		pr_err("briefs: replay failed to iget parent inode %llu (err=%d)\n",
			parent_ino, ret);
		return ret;
	}

	binfo = briefs_i(parent);
	mutex_lock(&binfo->trie_lock);

	/*
	 * Seed this directory's partial-page pool from its on-disk trie once,
	 * the first time replay touches it.  The pool is otherwise built lazily
	 * by live trie mutations and starts empty on the freshly-iget'd inode,
	 * which makes replay over-allocate trie pages (page_init where live
	 * reused a free slot) and -ENOSPC on a full fs (generic/475).  Seeding
	 * from the on-disk trie reproduces live's pool state at the last sync
	 * point so replay's reuse-vs-alloc decisions match live.  Only while
	 * in_replay is set; the live post-mount path keeps the pool lazy.
	 */
	{
		struct briefs_journal *j = briefs_sb(sb)->journal;

		if (j && j->in_replay && !binfo->trie_pool_seeded) {
			if (!TRIE_REF_IS_NULL(binfo->disk_inode.dir_trie_root)) {
				int sret = briefs_trie_seed_pool(sb,
						binfo->disk_inode.dir_trie_root);
				if (sret) {
					pr_err("briefs: replay pool seed for ino %llu failed: %d\n",
						parent_ino, sret);
					mutex_unlock(&binfo->trie_lock);
					iput(parent);
					return sret;
				}
			}
			binfo->trie_pool_seeded = true;
		}
	}

	if (rec->op == 0) {
		/* Add directory entry.  The d_type is carried in the record (set at
		 * create/link/rename time from the child's i_mode) so we do NOT iget()
		 * the child here: iget()ing the child during replay would load it into
		 * the VFS inode cache with whatever on-disk state is current at this
		 * point in the replay, and a later JRN_INODE_FULL for the same inode
		 * updates the on-disk block but not the cached inode — leaving a stale
		 * cached inode (e.g. size 0) that post-mount reads would use.  The
		 * child's inode block itself is reconstructed by replay_inode_full(). */
		u8 ftype = rec->ftype;

		ret = briefs_trie_insert(sb, &binfo->disk_inode,
						 rec->name, name_len,
						 child_ino, ftype);
		if (ret == -EEXIST) {
			ret = 0;
		}
	} else {
		/* Delete directory entry */
		{
			struct trie_free_list to_free;
			trie_free_list_init(&to_free);
			ret = briefs_trie_remove(sb, &binfo->disk_inode, rec->name, name_len, &to_free);
			trie_free_list_destroy(sb, &to_free);
		}
		if (ret == -ENOENT) {
			ret = 0;
		}
	}

	/* Persist the parent disk inode so the replayed directory trie root reaches
	 * the inode block.  Otherwise the in-memory trie mutation is lost when the
	 * inode is iput() after replay, leaving post-mount lookups unable to find the
	 * entry (generic/737 O_DIRECT+NOLOGFLUSH shutdown loses a file). */
	if (!ret) {
		struct briefs_inode_info *pbinfo = briefs_i(parent);

		pr_debug("briefs: replay dir_update %s ino=%llu name=%.*s ret=%d trie_root=%llu\n",
			 rec->op == 0 ? "add" : "del", parent_ino,
			 name_len < 64 ? (int)name_len : 64, rec->name, ret,
			 (unsigned long long)pbinfo->disk_inode.dir_trie_root);
		int pret = briefs_persist_disk_inode(sb, parent_ino, &binfo->disk_inode,
						       false, binfo);
		if (pret) {
			pr_err("briefs: replay failed to persist parent inode %llu: %d\n",
			       parent_ino, pret);
			ret = pret;
		}
	}

	mutex_unlock(&binfo->trie_lock);
	iput(parent);
	return ret;
}

/*
 * replay_read_inode - read an inode slot for a replay record.
 *
 * Returns 0 with *bh pinned and *di pointing at the slot, 1 when the slot is
 * free (magic 0, zeroed by briefs_free_inode_num) and the record must be
 * skipped, or a negative errno on I/O failure or corruption.
 *
 * briefs_read_inode_block() validates the inode number's range but not the
 * slot's magic; that check lives in briefs_read_and_fill_inode() on the iget
 * path.  Replay reads the slot directly, so it must check here: applying a
 * record to a released slot resurrects a freed inode.  A non-zero magic other
 * than INOD is on-disk corruption and aborts the mount like an I/O error.
 */
static int replay_read_inode(struct super_block *sb, u64 ino,
			     struct buffer_head **bh,
			     struct briefs_disk_inode **di)
{
	u64 magic;
	int err;

	*bh = briefs_read_inode_block(sb, ino, di);
	if (IS_ERR(*bh)) {
		err = PTR_ERR(*bh);
		*bh = NULL;
		if (err == -EINVAL) {
			/* ino == 0: no inode slot can exist for this record. */
			pr_err("briefs: replay record for invalid inode 0\n");
			return -EIO;
		}
		pr_err("briefs: replay failed to read inode block for %llu (err=%d)\n",
		       ino, err);
		return err;
	}

	magic = le64_to_cpu((*di)->magic);
	if (magic == 0) {
		pr_debug("briefs: replay skipping freed inode %llu\n", ino);
		brelse(*bh);
		*bh = NULL;
		return 1;
	}
	if (magic != _BRIEFS_INODE_MAGIC) {
		pr_err("briefs: replay invalid inode magic for %llu: 0x%llx\n",
		       ino, (unsigned long long)magic);
		brelse(*bh);
		*bh = NULL;
		return -EIO;
	}

	return 0;
}

/*
 * Replay a JRN_INODE_UPDATE record.
 * Writes the recorded inode state back to the on-disk inode block.
 * Returns 0 on success, -EIO on I/O error.
 */
static int replay_inode_update(struct super_block *sb, struct jrn_inode_update *rec,
				u32 rec_data_len)
{
	struct briefs_disk_inode *di;
	struct buffer_head *bh;
	int err;
	u64 ino = le64_to_cpu(rec->ino);
	u32 mode = le32_to_cpu(rec->mode);
	u32 nlink = le32_to_cpu(rec->nlink);
	u32 uid = le32_to_cpu(rec->uid);
	u32 gid = le32_to_cpu(rec->gid);
	u64 size = le64_to_cpu(rec->size);
	u64 atime_sec = le64_to_cpu(rec->atime_sec);
	u64 atime_nsec = le64_to_cpu(rec->atime_nsec);
	u64 mtime_sec = le64_to_cpu(rec->mtime_sec);
	u64 mtime_nsec = le64_to_cpu(rec->mtime_nsec);
	u64 ctime_sec = le64_to_cpu(rec->ctime_sec);
	u64 ctime_nsec = le64_to_cpu(rec->ctime_nsec);
	u32 flags = le32_to_cpu(rec->flags);

	err = replay_read_inode(sb, ino, &bh, &di);
	if (err > 0)	/* freed slot: the record is stale */
		return 0;
	if (err)
		return err;

	/* The on-disk slot is in use (magic INOD).  If this record carries a
	 * generation (newer journals) and it does not match the slot's, the slot
	 * has been freed and reallocated since this record was written; applying
	 * the stale metadata would clobber the new owner (generic/536).  Legacy
	 * records without the generation field are applied unchanged.
	 */
	if (rec_data_len >= offsetofend(struct jrn_inode_update, generation) &&
	    le64_to_cpu(rec->generation) != le64_to_cpu(di->generation)) {
		pr_debug("briefs: replay skipping stale inode_update %llu (rec gen %llu != slot gen %llu)\n",
			 ino, le64_to_cpu(rec->generation), le64_to_cpu(di->generation));
		brelse(bh);
		return 0;
	}

	di->inode_number = cpu_to_le64(ino);
	di->magic = cpu_to_le64(_BRIEFS_INODE_MAGIC);
	di->filemode = cpu_to_le32(mode);
	di->nlinks = cpu_to_le32(nlink);
	di->uid = cpu_to_le32(uid);
	di->gid = cpu_to_le32(gid);
	di->filesize = cpu_to_le64(size);
	di->atime_sec = cpu_to_le64(atime_sec);
	di->atime_nsec = cpu_to_le64(atime_nsec);
	di->mtime_sec = cpu_to_le64(mtime_sec);
	di->mtime_nsec = cpu_to_le64(mtime_nsec);
	di->ctime_sec = cpu_to_le64(ctime_sec);
	di->ctime_nsec = cpu_to_le64(ctime_nsec);
	di->flags = cpu_to_le32(flags);

	err = briefs_sync_write_buffer(bh, sb, "replay inode update");
	brelse(bh);
	if (err)
		return err;

	pr_debug("briefs: replay restored inode %llu (mode=%o nlink=%u size=%llu)\n",
		ino, mode, nlink, size);
	return 0;
}

/*
 * Replay a JRN_EXTENT_ALLOC record.
 * Marks the data blocks in the extent as allocated in the bitmap.
 */
static int replay_extent_alloc(struct super_block *sb, struct jrn_extent_alloc *rec)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 ino = le64_to_cpu(rec->ino);
	u64 length = le64_to_cpu(rec->length);
	u64 phys_start = le64_to_cpu(rec->phys_start);
	u64 b;

	for (b = 0; b < length; b++) {
		u64 abs_block = phys_start + b;
		u64 rel_block = abs_to_data(bsi->sb, abs_block);
		briefs_reserve_block(&bsi->alloc, rel_block);
	}

	pr_debug("briefs: replay reserved %llu data blocks at phys=%llu for ino=%llu\n",
		length, phys_start, ino);
	return 0;
}

/*
 * Replay a JRN_EXTENT_FREE record.
 * Marks the data blocks as free in the bitmap.
 */
static int replay_extent_free(struct super_block *sb, struct jrn_extent_free *rec)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 length = le64_to_cpu(rec->length);
	u64 phys_start = le64_to_cpu(rec->phys_start);

	briefs_free_blocks_range(bsi, phys_start, length);

	pr_debug("briefs: replay freed %llu data blocks at phys=%llu for ino=%llu\n",
		 length, phys_start, le64_to_cpu(rec->ino));
	return 0;
}

/*
 * Replay a JRN_TRIE_ALLOC record (op=0 = alloc, op=1 = free).
 * Updates the data allocator bitmap so that trie page blocks are not
 * reused for file data during recovery.
 */
static int replay_trie_alloc(struct super_block *sb, struct jrn_trie_alloc *rec,
			      bool collect)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 block = le64_to_cpu(rec->block);
	u32 op = le32_to_cpu(rec->op);

	if (op == 0) {
		u64 rel = abs_to_data(bsi->sb, block);
		briefs_reserve_block(&bsi->alloc, rel);
		/*
		 * In the pass-1 reservation pre-scan (collect == true, set from
		 * apply_record's reserve_only) also record the block in the
		 * replay pool so pass-2's briefs_trie_page_init() can reuse it
		 * instead of re-allocating (generic/475).  Pass-2 re-reserves
		 * idempotently but must NOT re-push (would duplicate and let a
		 * block be consumed twice).  The pool is consumed LIFO so the
		 * unsynced-tail (orphan) blocks are reused first; see
		 * briefs_journal_replay_pop_trie_block().
		 */
		if (collect) {
			struct briefs_replay_trie_block *rb =
				kmalloc(sizeof(*rb), GFP_KERNEL);
			if (!rb)
				return -ENOMEM;
			rb->rel = rel;
			list_add_tail(&rb->list, &bsi->journal->replay_trie_blocks);
		}
		pr_debug("briefs: replay reserved trie page block %llu\n", block);
	} else {
		briefs_free_blocks_range(bsi, block, 1);
		pr_debug("briefs: replay freed trie page block %llu\n", block);
	}
	return 0;
}

/*
 * Replay a JRN_INODE_FULL record.
 * Writes the embedded 512-byte on-disk inode back into the inode table.
 * Returns 0 on success, -EIO on I/O error.
 */
static int replay_inode_full(struct super_block *sb, struct jrn_inode_full *rec)
{
	struct briefs_disk_inode *di;
	struct buffer_head *bh;
	int err;
	u64 ino = le64_to_cpu(rec->ino);

	err = replay_read_inode(sb, ino, &bh, &di);
	if (err > 0)	/* freed slot: the record is stale */
		return 0;
	if (err)
		return err;

	/* The on-disk slot is in use (magic INOD).  If the snapshot's inode
	 * generation does not match the slot's, the slot has been freed and
	 * reallocated to a different inode since this record was written, and
	 * applying the stale snapshot would clobber the new owner (generic/536).
	 */
	{
		const struct briefs_disk_inode *snap =
			(const struct briefs_disk_inode *)rec->inode_data;
		u64 snap_gen = le64_to_cpu(snap->generation);

		if (snap_gen != le64_to_cpu(di->generation)) {
			pr_debug("briefs: replay skipping stale inode_full %llu (snap gen %llu != slot gen %llu)\n",
				 ino, snap_gen, le64_to_cpu(di->generation));
			brelse(bh);
			return 0;
		}
	}

	/*
	 * Snapshot-sequence guard: refuse an OLDER snapshot for a slot whose
	 * content is NEWER.  Every disk_inode mutation stamps the image under
	 * the extent_seq seqcount (briefs_extent_write_end), the counter is
	 * re-based above the on-disk stamp at inode load, and every journal
	 * record and persisted slot carries the image's stamp -- so stamps are
	 * comparable within an inode lineage across mounts.  Window-order
	 * replay applied records last-wins, which let a capture reordered
	 * behind a fresher record by the drain's mid-batch back-pressure
	 * barrier (the generic/455 two-drain interleave) restore stale size
	 * or extent state over the newer slot.  Equal stamps apply (same
	 * state, idempotent); both zero (pre-stamp image) apply (old
	 * behaviour preserved).
	 */
	{
		const struct briefs_disk_inode *snap =
			(const struct briefs_disk_inode *)rec->inode_data;
		u64 snap_seq = le64_to_cpu(snap->snapshot_seq);

		if (snap_seq != 0 &&
		    snap_seq < le64_to_cpu(di->snapshot_seq)) {
			pr_debug("briefs: replay skipping older inode_full %llu (snap seq %llu < slot seq %llu)\n",
				 ino, snap_seq, le64_to_cpu(di->snapshot_seq));
			brelse(bh);
			return 0;
		}
	}

	memcpy(di, rec->inode_data, sizeof(struct briefs_disk_inode));
	err = briefs_sync_write_buffer(bh, sb, "replay inode full");
	brelse(bh);
	if (err)
		return err;

	pr_debug("briefs: replay restored full inode %llu\n", ino);
	return 0;
}

/*
 * Replay a JRN_SYMLINK_DATA record.
 * Writes the inline target bytes back into the symlink data block if the
 * inode still exists and its first extent still points at the recorded block.
 */
static int replay_symlink_data(struct super_block *sb, struct jrn_symlink_data *rec)
{
	struct inode *inode;
	struct briefs_inode_info *binfo;
	struct briefs_extent ext;
	struct buffer_head *bh;
	int err;
	u64 ino, phys;
	u32 len;

	ino = le64_to_cpu(rec->ino);
	phys = le64_to_cpu(rec->phys);
	len = le32_to_cpu(rec->target_len);

	if (len == 0 || len > BRIEFS_BLOCK_SIZE)
		return 0;

	inode = briefs_iget(sb, ino);
	if (IS_ERR(inode)) {
		pr_debug("briefs: symlink replay skipping freed inode %llu\n", ino);
		return 0;
	}

	if (!S_ISLNK(inode->i_mode)) {
		iput(inode);
		return 0;
	}

	binfo = briefs_i(inode);
	if (binfo->disk_inode.num_extents_total == 0 ||
	    briefs_read_extent(sb, &binfo->disk_inode, 0, &ext) != 0 ||
	    ext.phys != phys || ext.len == 0) {
		iput(inode);
		return 0;
	}

	bh = sb_bread(sb, phys);
	if (!bh) {
		iput(inode);
		return -EIO;
	}

	memset(bh->b_data, 0, sb->s_blocksize);
	memcpy(bh->b_data, rec->target, len);
	err = briefs_sync_write_buffer(bh, sb, "replay symlink data");
	brelse(bh);
	iput(inode);
	if (err)
		return err;

	pr_debug("briefs: replay restored symlink target ino=%llu phys=%llu len=%u\n",
		 ino, phys, len);
	return 0;
}

/*
 * The replay maps are single-threaded at mount and share one shape: an hlist
 * keyed by a u64 member.  DEFINE_REPLAY_HASH() emits a find and a
 * find-or-insert-zerod pair for one map; DEFINE_REPLAY_HASH_FREE() emits its
 * teardown.  Each map keeps only the accessor its callers need.
 */
#define DEFINE_REPLAY_HASH(name, field, entry, key_member)		\
static struct entry *replay_##name##_find(struct briefs_journal *j,	\
					  u64 key)			\
{									\
	struct entry *e;						\
									\
	hash_for_each_possible(j->field, e, node, key)			\
		if (e->key_member == key)				\
			return e;					\
	return NULL;							\
}									\
									\
static struct entry *replay_##name##_insert(struct briefs_journal *j,	\
					    u64 key)			\
{									\
	struct entry *e = replay_##name##_find(j, key);			\
									\
	if (e)								\
		return e;						\
	e = kmalloc(sizeof(*e), GFP_KERNEL);				\
	if (!e)								\
		return NULL;						\
	memset(e, 0, sizeof(*e));					\
	e->key_member = key;						\
	hash_add(j->field, &e->node, key);				\
	return e;							\
}

#define DEFINE_REPLAY_HASH_FREE(name, field, entry)			\
static void replay_##name##_free_all(struct briefs_journal *j)		\
{									\
	struct entry *e;						\
	struct hlist_node *tmp;						\
	int bkt;							\
									\
	hash_for_each_safe(j->field, bkt, tmp, e, node) {		\
		hash_del(&e->node);					\
		kfree(e);						\
	}								\
}

DEFINE_REPLAY_HASH(xattr_final, replay_xattr_final,
		   briefs_replay_xattr_final, ino)
DEFINE_REPLAY_HASH(xattr_next, replay_xattr_next,
		   briefs_replay_xattr_next, phys)
DEFINE_REPLAY_HASH(xattr_live, replay_xattr_live,
		   briefs_replay_xattr_live, phys)
DEFINE_REPLAY_HASH(pin_map, replay_pin_map, briefs_replay_pin, ino)
DEFINE_REPLAY_HASH(nlink_hash, replay_nlink_hash, briefs_replay_nlink, ino)

DEFINE_REPLAY_HASH_FREE(xattr_final, replay_xattr_final,
			briefs_replay_xattr_final)
DEFINE_REPLAY_HASH_FREE(xattr_next, replay_xattr_next,
			briefs_replay_xattr_next)
DEFINE_REPLAY_HASH_FREE(xattr_live, replay_xattr_live,
			briefs_replay_xattr_live)
DEFINE_REPLAY_HASH_FREE(pin_map, replay_pin_map, briefs_replay_pin)
DEFINE_REPLAY_HASH_FREE(nlink_hash, replay_nlink_hash, briefs_replay_nlink)

/*
 * Pass-1 helper: record @ino's final xattr_offset (last JRN_INODE_FULL in
 * journal order wins).  Called from apply_record() during the reservation
 * pre-scan so pass-2's replay_xattr_data() can decide whether a stale content
 * record still belongs to its owning inode.  Single-threaded at mount, no
 * locking.  Idempotent: a later record for the same ino overwrites the entry.
 */
static int replay_xattr_final_set(struct briefs_journal *j, u64 ino,
				  u64 xattr_offset, u64 stamp)
{
	struct briefs_replay_xattr_final *e = replay_xattr_final_insert(j, ino);

	if (!e)
		return -ENOMEM;
	/*
	 * Stamp-wins, not last-wins: replay_inode_full refuses an older
	 * snapshot (the snapshot_seq guard), so the pass-1 final must not
	 * be overwritten by a later-but-older record either.  Equal stamps
	 * overwrite (same state, idempotent); a ZERO stamp is unversioned
	 * and always wins (the FUSE bridge and pre-stamp kernels).
	 */
	if (stamp == 0 || stamp >= e->stamp) {
		e->xattr_offset = xattr_offset;
		e->stamp = stamp;
	}
	return 0;
}

/*
 * Pass-1 helper: collect one distinct dir_trie_root seen in a JRN_INODE_FULL
 * record.  After pass-1, briefs_journal_replay() walks each collected trie
 * read-only (crash-time pages, before any pass-2 mutation) and marks every
 * reachable block in replay_trie_excluded, so briefs_trie_page_init()'s pool
 * pop never hands a still-referenced block to re-derivation -- zeroing it
 * would corrupt the directory whose snapshot or crash-time trie points at it
 * (generic/335 family; see replay_trie_excluded).  Single-threaded at mount,
 * no locking.  Dedup by root_ref: drain batches repeat a directory's snapshot
 * many times over a window, and the walk only needs to run once per trie.
 * Returns 0 or -ENOMEM; a NULL root (empty directory / file inode) is a
 * no-op.
 */
static int replay_trie_root_add(struct briefs_journal *j, u64 root_ref)
{
	struct briefs_replay_trie_root *r;

	if (TRIE_REF_IS_NULL(root_ref))
		return 0;
	list_for_each_entry(r, &j->replay_trie_roots, list)
		if (r->root_ref == root_ref)
			return 0;
	r = kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->root_ref = root_ref;
	list_add_tail(&r->list, &j->replay_trie_roots);
	return 0;
}

/*
 * Pass-1 helper: record @ino's FINAL dir_trie_root for the pin map
 * (stamp-wins, NULL included -- an emptied directory pins NULL, and its
 * earlier roots are stale).  briefs_trie_create_root() adopts the pinned
 * page when the re-derivation rebuilds an empty trie (see
 * replay_pin_map in briefs_journal.h).
 */
static int replay_pin_set(struct briefs_journal *j, u64 ino, u64 root_ref,
			  u64 stamp)
{
	struct briefs_replay_pin *e = replay_pin_map_insert(j, ino);

	if (!e)
		return -ENOMEM;
	/*
	 * Stamp-wins, not last-wins: mirror replay_inode_full's
	 * snapshot_seq guard so the pin map never adopts an older
	 * record's trie root over a newer one.  A ZERO stamp is
	 * unversioned and always wins.
	 */
	if (stamp == 0 || stamp >= e->stamp) {
		e->root_ref = root_ref;
		e->stamp = stamp;
	}
	return 0;
}

/*
 * Pin-map lookup for briefs_trie_create_root(): the directory's final
 * dir_trie_root, or 0 when the directory has no snapshot in the window
 * or its final root is empty.
 */
u64 briefs_journal_replay_pin_get(struct briefs_journal *j, u64 ino)
{
	struct briefs_replay_pin *e = replay_pin_map_find(j, ino);

	return e ? e->root_ref : 0;
}

/*
 * Extract the next_block pointer from a JRN_XATTR_DATA content record.
 * v1 blocks have no next pointer; v2 blocks carry it when the record is
 * large enough to include the full v2 header.
 */
static u64 xattr_rec_next_block(const void *data, u32 used_size)
{
	const struct briefs_xattr_header *hdr = data;
	u32 version;

	if (used_size < sizeof(struct briefs_xattr_header))
		return 0;
	version = le32_to_cpu(hdr->version);
	if (version == 1)
		return 0;
	return le64_to_cpu(hdr->next_block);
}

static int replay_xattr_next_set(struct briefs_journal *j, u64 phys,
				 u64 next_block)
{
	struct briefs_replay_xattr_next *e = replay_xattr_next_insert(j, phys);

	if (!e)
		return -ENOMEM;
	e->next_block = next_block;
	return 0;
}

static u64 replay_xattr_next_get(struct briefs_journal *j, u64 phys)
{
	struct briefs_replay_xattr_next *e = replay_xattr_next_find(j, phys);

	return e ? e->next_block : 0;
}

static int replay_xattr_live_add(struct briefs_journal *j, u64 phys)
{
	return replay_xattr_live_insert(j, phys) ? 0 : -ENOMEM;
}

static bool replay_xattr_live_get(struct briefs_journal *j, u64 phys)
{
	return replay_xattr_live_find(j, phys) != NULL;
}

/*
 * After pass-1 has recorded each inode's final xattr head and captured the
 * next_block links from every JRN_XATTR_DATA record, walk the chains and
 * mark every block that the final on-disk inode will reference as live.
 * Pass-2 uses this set to decide which content records to restore.
 */
static int replay_build_xattr_live_set(struct super_block *sb)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_journal *j = bsi ? bsi->journal : NULL;
	struct briefs_replay_xattr_final *f;
	struct hlist_node *tmp;
	int bkt;

	if (!j)
		return 0;

	hash_init(j->replay_xattr_live);

	hash_for_each_safe(j->replay_xattr_final, bkt, tmp, f, node) {
		u64 block = f->xattr_offset;
		u32 visited = 0;

		while (block != 0) {
			int ret;

			if (++visited > BRIEFS_XATTR_MAX_CHAIN) {
				pr_warn("briefs: xattr live chain loop ino=%llu\n",
					f->ino);
				break;
			}
			ret = replay_xattr_live_add(j, block);
			if (ret)
				return ret;
			block = replay_xattr_next_get(j, block);
		}
	}
	return 0;
}

/*
 * Nlink-reconciliation helpers (generic/475). These run only during journal
 * replay, single-threaded at mount before the filesystem is writable.
 */

/* Return true if inode @ino is marked allocated in the replayed inode bitmap. */
static bool replay_inode_allocated(struct briefs_sb_info *bsi, u64 ino)
{
	struct briefs_alloc *alloc = &bsi->inode_alloc;
	u64 rel = ino - 1;
	u64 w2, b2;

	if (ino == 0 || !alloc->l2 || rel >= alloc->block_count)
		return false;

	w2 = rel / 64;
	b2 = rel % 64;
	return (alloc->l2[w2] & (1ULL << b2)) == 0; /* bit clear = allocated */
}

static struct briefs_replay_nlink *replay_nlink_find(struct briefs_journal *j, u64 ino)
{
	return replay_nlink_hash_find(j, ino);
}

static struct briefs_replay_nlink *replay_nlink_get(struct briefs_journal *j, u64 ino)
{
	return replay_nlink_hash_insert(j, ino);
}

static int replay_nlink_inc_link(struct briefs_journal *j, u64 ino)
{
	struct briefs_replay_nlink *e = replay_nlink_get(j, ino);

	if (!e)
		return -ENOMEM;
	e->link_count++;
	return 0;
}

static int replay_nlink_inc_subdir(struct briefs_journal *j, u64 ino)
{
	struct briefs_replay_nlink *e = replay_nlink_get(j, ino);

	if (!e)
		return -ENOMEM;
	e->subdir_count++;
	return 0;
}

/*
 * Replay a JRN_XATTR_DATA record.
 * Restores @used_size bytes of an inode's xattr block content at phys_block,
 * zeroes the tail [used_size, 4080), and recomputes the block CRC at offset
 * 4080 (the CRC is not carried in the record since it lives beyond used_size).
 *
 * The block is restored ONLY when it belongs to the owning inode's final
 * xattr chain: pass-1 builds a live set by walking the final head's
 * next_block links (replay_xattr_next/replay_xattr_live), and pass-2 checks
 * membership in that set.  A freed xattr block is absent (the final chain
 * no longer reaches it); if it was reused for another inode's data,
 * replaying the stale content here would clobber that data -- the
 * generic/547 deferred-free/reuse family (file data blocks carry no
 * replayed content record, but xattr blocks uniquely do).  Skipping the
 * restore leaves the reused block's on-disk content intact.
 */
static int replay_xattr_data(struct super_block *sb, struct jrn_xattr_data *rec)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct buffer_head *bh;
	int err;
	u64 phys, ino;
	u32 used;

	phys = le64_to_cpu(rec->phys_block);
	ino = le64_to_cpu(rec->ino);
	used = le32_to_cpu(rec->used_size);
	if (used == 0 || used > BRIEFS_XATTR_MAX_USED)
		return 0;

	/*
	 * Only restore a block that belongs to the owning inode's final xattr
	 * chain.  Blocks that were freed (xattr removed or chain rewritten) are
	 * no longer in the live set and may have been reused; restoring their
	 * stale content would clobber the new owner.
	 */
	if (!bsi->journal || !replay_xattr_live_get(bsi->journal, phys))
		return 0;

	bh = sb_bread(sb, phys);
	if (!bh) {
		pr_warn("briefs: xattr replay can't read block %llu (skip)\n", phys);
		return 0;
	}

	memcpy(bh->b_data, rec->data, used);
	memset(bh->b_data + used, 0, BRIEFS_BLOCK_SIZE - used);
	/* Recompute the CRC at offset 4080 over [0, 4080). */
	*(__le64 *)(bh->b_data + BRIEFS_BLOCK_SIZE - 2 * sizeof(__u64)) =
		cpu_to_le64(briefs_chain_checksum(bh->b_data));
	err = briefs_sync_write_buffer(bh, sb, "replay xattr data");
	brelse(bh);
	if (err)
		return err;

	pr_debug("briefs: replay restored xattr block ino=%llu phys=%llu used=%u\n",
		 ino, phys, used);
	return 0;
}

static int replay_inode_alloc(struct super_block *sb,
			      struct jrn_inode_alloc *rec)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 inum = le64_to_cpu(rec->ino);

	if (inum > 0)
		briefs_reserve_block(&bsi->inode_alloc, inum - 1);
	return 0;
}

static int replay_inode_free(struct super_block *sb,
			     struct jrn_inode_free *rec)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 inum = le64_to_cpu(rec->ino);

	if (inum > 0)
		briefs_free_block(&bsi->inode_alloc, inum - 1);
	return 0;
}

/*
 * Pass-1 records the inode's xattr_offset (stamp-wins) so pass-2's
 * replay_xattr_data() can skip stale content records for freed xattr blocks
 * (generic/547 deferred-free/reuse family).  Pass-2 applies the full inode
 * snapshot.
 */
static int replay_inode_full_pass(struct super_block *sb,
				  struct jrn_inode_full *rec,
				  bool reserve_only)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 ino = le64_to_cpu(rec->ino);
	const struct briefs_disk_inode *di =
		(const struct briefs_disk_inode *)rec->inode_data;
	u64 xo = le64_to_cpu(di->xattr_offset);
	int ret;

	if (!reserve_only)
		return replay_inode_full(sb, rec);

	if (!bsi->journal)
		return 0;

	replay_xattr_final_set(bsi->journal, ino, xo,
			       le64_to_cpu(di->snapshot_seq));
	/*
	 * Collect the snapshot's dir_trie_root so the pass boundary can mark its
	 * trie's blocks as off-limits for pool reuse (see replay_trie_excluded).
	 * Dedup by root ref: drain batches repeat a directory's snapshot many
	 * times over a window.
	 */
	ret = replay_trie_root_add(bsi->journal, le64_to_cpu(di->dir_trie_root));
	/*
	 * The pin map is stamp-wins per ino and records NULL finals too: an
	 * emptied directory pins NULL, and adopting its earlier root would aim
	 * the rebuilt trie at a stale page.
	 */
	if (!ret)
		ret = replay_pin_set(bsi->journal, ino,
				     le64_to_cpu(di->dir_trie_root),
				     le64_to_cpu(di->snapshot_seq));
	return ret;
}

/*
 * Pass-1 reserves the xattr block (idempotent) so a later extent-alloc or trie
 * re-derivation can't reuse it while it is still referenced.  It also records
 * the block's next_block link so the live-chain set can be built before
 * pass-2.  Pass-2 restores the block content only when the owning inode's
 * final chain still contains it; otherwise the block was freed
 * (JRN_EXTENT_FREE) and may be reused, and restoring the stale content would
 * clobber the new owner (generic/547 deferred-free/reuse family).
 */
static int replay_xattr_data_pass(struct super_block *sb,
				  struct jrn_xattr_data *rec,
				  bool reserve_only)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u64 phys = le64_to_cpu(rec->phys_block);
	u32 used = le32_to_cpu(rec->used_size);
	int ret = 0;

	if (!reserve_only)
		return replay_xattr_data(sb, rec);

	if (phys != 0) {
		briefs_reserve_block(&bsi->alloc, abs_to_data(bsi->sb, phys));
		if (bsi->journal)
			ret = replay_xattr_next_set(bsi->journal, phys,
						    xattr_rec_next_block(rec->data,
									 used));
	}
	return ret;
}

/*
 * Mount/recovery: replay journal from last checkpoint.
 *
 * Apply one journal record.
 *
 * Pass-1 (reserve_only) only performs work that is safe before re-derivation
 * and never writes metadata: it reserves or frees allocator bits
 * (INODE_ALLOC/FREE, EXTENT_ALLOC/FREE, TRIE_ALLOC, XATTR_DATA's block) and
 * gathers pass-2 bookkeeping (INODE_FULL's final xattr chain tail, trie roots
 * and pins; XATTR_DATA's next-block links).  Pass-2 applies the metadata
 * writes (DIR_UPDATE, INODE_UPDATE, INODE_FULL, SYMLINK_DATA, XATTR_DATA).
 */
static int apply_record(struct super_block *sb, u32 rec_type, void *rec_data,
			u32 rec_data_len, bool reserve_only)
{
	switch (rec_type) {
	case JRN_DIR_UPDATE:
		return reserve_only ? 0 : replay_dir_update(sb, rec_data);
	case JRN_INODE_ALLOC:
		return replay_inode_alloc(sb, rec_data);
	case JRN_INODE_FREE:
		return replay_inode_free(sb, rec_data);
	case JRN_INODE_UPDATE:
		return reserve_only ? 0 :
		       replay_inode_update(sb, rec_data, rec_data_len);
	case JRN_EXTENT_ALLOC:
		/* reserves data blocks only; safe and idempotent in both passes */
		return replay_extent_alloc(sb, rec_data);
	case JRN_EXTENT_FREE:
		/* frees data blocks only; safe and idempotent in both passes */
		return replay_extent_free(sb, rec_data);
	case JRN_TRIE_ALLOC:
		/* reserves/frees the trie page block only; safe in both passes.
		 * The reserve_only flag also collects the block into the replay
		 * FIFO in pass 1 (pass 2 re-reserves idempotently).
		 */
		return replay_trie_alloc(sb, rec_data, reserve_only);
	case JRN_INODE_FULL:
		return replay_inode_full_pass(sb, rec_data, reserve_only);
	case JRN_SYMLINK_DATA:
		return reserve_only ? 0 : replay_symlink_data(sb, rec_data);
	case JRN_XATTR_DATA:
		return replay_xattr_data_pass(sb, rec_data, reserve_only);
	default:
		pr_debug("briefs: replay skipping unhandled record type=%u\n",
			 rec_type);
		return 0;
	}
}

/*
 * journal_parse_record - validate and locate one record inside a journal
 * block.
 *
 * Returns 1 for a JRN_CHECKPOINT marker (valid, but not applied), 0 when the
 * record validates and *@rec_type, *@rec_data, *@rec_data_len and *@rec_size
 * are filled in, or -EIO on a bad header, an overflow or a checksum mismatch.
 * @legacy_checksum_warned is the per-block one-shot warning flag.
 */
static int journal_parse_record(struct buffer_head *bh, u64 block, u64 rec_off,
				u32 index, bool *legacy_checksum_warned,
				u32 *rec_type, void **rec_data,
				u32 *rec_data_len, u32 *rec_size)
{
	struct journal_record_hdr *rh = (struct journal_record_hdr *)(bh->b_data + rec_off);
	u32 type = le32_to_cpu(rh->type);
	u32 data_len = le32_to_cpu(rh->data_len);
	void *data;

	if (type <= JRN_NONE || type >= JRN_END) {
		pr_warn("briefs: invalid record type=%u at block=%llu\n", type, block);
		return -EIO;
	}

	if (rec_off + sizeof(*rh) + data_len > JOURNAL_BLOCK_SIZE) {
		pr_err("briefs: journal record overflows block at block=%llu (rec_off=%llu data_len=%u)\n",
		       block, rec_off, data_len);
		return -EIO;
	}

	data = bh->b_data + rec_off + sizeof(*rh);

	if (le32_to_cpu(rh->checksum) == 0) {
		if (!*legacy_checksum_warned) {
			pr_warn("briefs: legacy journal record with no checksum at block=%llu; skipping CRC verification for this replay\n",
				block);
			*legacy_checksum_warned = true;
		}
	} else if (verify_record_checksum(rh, data) != 0) {
		pr_err("briefs: journal checksum mismatch at block=%llu record=%u type=%u\n",
		       block, index, type);
		return -EIO;
	}

	*rec_type = type;
	*rec_data = data;
	*rec_data_len = data_len;
	*rec_size = sizeof(*rh) + data_len;

	return type == JRN_CHECKPOINT ? 1 : 0;
}

/*
 * journal_apply_block - parse and apply every record in one validated block.
 *
 * Counters accumulate into @records and @errors.  Returns -EIO when a record
 * cannot be parsed; the caller owns @bh.
 */
static int journal_apply_block(struct super_block *sb, struct buffer_head *bh,
			       u64 block, bool reserve_only, u32 *records,
			       u32 *errors)
{
	struct journal_block_header *hdr = (struct journal_block_header *)bh->b_data;
	const char *pass = reserve_only ? "pass1" : "pass2";
	u64 rec_off = sizeof(struct journal_block_header);
	u32 rec_count = le32_to_cpu(hdr->record_count);
	bool legacy_checksum_warned = false;

	/*
	 * Evidence pass: per-block, unconditional.  block_seq is
	 * INFORMATIONAL here -- replay does not validate it (a window can
	 * legitimately mix blocks written by different mount sessions,
	 * whose per-session sequences restart; see
	 * journal_begin_block_locked).  A future stale-block detector would
	 * need cross-session seeding of the counter before it can reject
	 * on sequence grounds.
	 */
	pr_debug("briefs: replay %s block=%llu seq=%u recs=%u\n",
		 pass, (unsigned long long)block,
		 le32_to_cpu(hdr->block_seq), rec_count);
	for (u32 i = 0; i < rec_count && rec_off < JOURNAL_BLOCK_SIZE; i++) {
		u32 rec_type, rec_data_len, rec_size;
		void *rec_data;
		int ret;

		ret = journal_parse_record(bh, block, rec_off, i,
					   &legacy_checksum_warned, &rec_type,
					   &rec_data, &rec_data_len, &rec_size);
		if (ret < 0)
			return ret;
		if (ret > 0) {
			rec_off += rec_size;
			continue;
		}

		pr_debug("briefs: replay %s record type=%u len=%u block=%llu rec=%u\n",
			 pass, rec_type, rec_data_len, block, i);

		ret = apply_record(sb, rec_type, rec_data, rec_data_len,
				   reserve_only);
		if (ret) {
			/*
			 * -EINVAL/-ENOENT means freed inode - skippable,
			 * don't count as error.  -EIO or other errors mean
			 * real I/O failure - should fail mount.
			 */
			if (ret == -EINVAL || ret == -ENOENT) {
				/*
				 * Skippable - freed inode, already logged at
				 * debug level.  392 evidence pass:
				 * unconditional — a swallowed error here is
				 * invisible everywhere else.
				 */
				pr_info("briefs: replay skip type=%u block=%llu rec=%u ret=%d\n",
					rec_type, (unsigned long long)block, i,
					ret);
			} else {
				pr_err("briefs: replay FAILED for record type=%u: %d\n",
				       rec_type, ret);
				(*errors)++;
			}
		}
		(*records)++;
		rec_off += rec_size;
	}

	return 0;
}

/*
 * Walk the journal from journal_log_start to journal_log_end once, applying
 * each record via apply_record().  When reserve_only is true this is the
 * reservation pre-scan; otherwise it is the full apply pass.  Returns 0 on
 * success or -EIO on an unreadable/corrupt journal block; *out_* accumulate
 * per-record counters.
 */
static int walk_journal(struct briefs_journal *j, struct super_block *sb,
			bool reserve_only, u32 *out_records, u32 *out_blocks,
			u32 *out_errors)
{
	u64 cur = le64_to_cpu(j->sb->journal_log_start);
	u64 end = le64_to_cpu(j->sb->journal_log_end);
	u32 records = 0, blocks = 0, errors = 0;

	while (cur != end) {
		struct journal_block_header *hdr;
		struct buffer_head *bh;
		u32 block_magic;
		int ret;

		/* The checkpoint block (journal_end - 1) is a reserved marker, not
		 * part of the replay-able record stream: the write path
		 * (briefs_journal_write_record / briefs_journal_sync) skips it when
		 * advancing write_pos, so ordinary records never land there -- only
		 * a single JRN_CHECKPOINT marker record does, and that is ignored
		 * during replay (journal_parse_record() reports it as skippable).
		 * When the live range wraps, next_block() lands on it mid-walk;
		 * reading and validating it as an ordinary record block fails
		 * whenever its on-disk content is stale from a prior mount (correct
		 * header magic, but a stale/garbage record type) -- the intermittent
		 * "invalid record type" replay failure.  Skip it here, mirroring the
		 * write path.  Neither log_start nor log_end can equal it (write_pos
		 * never advances onto it), so this only fires mid-traversal and
		 * never skips a real record block.
		 */
		if (cur == j->checkpoint_block) {
			cur = briefs_journal_next_block(j, cur);
			continue;
		}

		bh = briefs_journal_read_block(j, cur);
		if (!bh) {
			pr_err("briefs: journal replay failed at block=%llu\n", cur);
			return -EIO;
		}

		blocks++;

		hdr = (struct journal_block_header *)bh->b_data;
		block_magic = le32_to_cpu(hdr->magic);
		if (block_magic != JOURNAL_MAGIC && block_magic != CHECKPOINT_MAGIC) {
			pr_warn("briefs: invalid journal magic at block=%llu (got=0x%08x, expected=0x%08x)\n",
				cur, block_magic, JOURNAL_MAGIC);
			brelse(bh);
			break;
		}

		ret = journal_apply_block(sb, bh, cur, reserve_only, &records,
					  &errors);
		brelse(bh);
		if (ret)
			return ret;

		cur = briefs_journal_next_block(j, cur);
	}

	*out_records = records;
	*out_blocks = blocks;
	*out_errors = errors;
	return 0;
}

/*
 * Pop the next data-relative trie-block number from the replay trie-block
 * pool.  Returns 0 and sets *@rel on success, -ENOENT when empty.  Only
 * consumed from briefs_trie_page_init() while in_replay is set, i.e. during
 * the single-threaded replay at mount, so no locking is required.
 *
 * The pool is collected in journal order (pass-1 walks log_start->log_end):
 * blocks from records already synced onto the on-disk trie ([log_start, S])
 * are pushed FIRST, and blocks from the unsynced tail ((S, log_end]) -- whose
 * page content was synced by briefs_trie_page_init() but whose parent-slot
 * link was not -- are pushed LAST.  The unsynced-tail blocks are ORPHANS (on
 * disk but unreferenced); the synced blocks are REFERENCED by the on-disk
 * trie.  Re-derivation only page_inits for the unsynced records (the synced
 * ones hit -EEXIST), so it must reuse ORPHANS, not referenced blocks --
 * overwriting a referenced block would clobber a -EEXIST record's page.
 *
 * Popping LIFO (tail-first) yields the orphans (last-pushed) for the 475
 * reuse case.  The M <= N_tail bound above is NOT airtight, though: a record
 * can demand a page even though its effect was later REVERSED on disk (a
 * cross-directory rename deletes the entry an ADD re-derives, and live
 * persisted the post-rename state before the crash), so the on-disk parent
 * trie regresses and re-derivation re-creates a page live allocated in the
 * synced era -- with N_tail == 0 the pop reaches the referenced blocks and
 * briefs_trie_page_init() zeroes a live page (generic/335: the re-derived
 * a/b trie reuses the mv target directory's root page; the later INODE_FULL
 * restore points the target at the zeroed/dismantled page -> cyclic sibling
 * chain, nlink reconcile abort, directory lost).  Blocks marked in
 * replay_trie_excluded (reachable from any JRN_INODE_FULL dir_trie_root in
 * the window, walked at crash-time content between the passes) are therefore
 * skipped here and freed to the pool consumer; if only excluded blocks
 * remain, the pool returns -ENOENT and briefs_trie_page_init() falls back
 * to briefs_alloc_block(), which pass-1's reservations guarantee cannot
 * alias anything -- so no referenced block is ever clobbered.
 *
 * The directory whose restore pins one of those blocks does NOT need the
 * pop either: briefs_trie_create_root() adopts its pinned page (free-slot
 * claim, no zeroing) when the re-derivation rebuilds an empty trie, so the
 * rebuilt root lands exactly where the window's INODE_FULL restore will
 * re-point dir_trie_root (generic/392) without any zeroing that could hit
 * nodes re-derivation packed onto the same page (generic/336).
 */
int briefs_journal_replay_pop_trie_block(struct briefs_journal *j, u64 *rel)
{
	struct briefs_replay_trie_block *rb;

	while (!list_empty(&j->replay_trie_blocks)) {
		struct super_block *sb = j->vfs_sb;
		struct briefs_sb_info *bsi = sb ? sb->s_fs_info : NULL;

		rb = list_last_entry(&j->replay_trie_blocks,
				     struct briefs_replay_trie_block, list);
		*rel = rb->rel;
		list_del(&rb->list);
		kfree(rb);

		/*
		 * Skip blocks still referenced by a snapshot the window will
		 * restore or by the crash-time trie content: zeroing one
		 * would corrupt the directory that points at it.  The entry
		 * is consumed (the block stays reserved by pass-1; it is in
		 * use, not an orphan).
		 */
		if (bsi) {
			u64 abs = data_to_abs(bsi->sb, *rel);

			if (xa_load(&j->replay_trie_excluded, abs)) {
				pr_debug("briefs: replay pool pop skipping excluded trie block abs=%llu (rel=%llu)\n",
					 (unsigned long long)abs,
					 (unsigned long long)*rel);
				continue;
			}
			pr_debug("briefs: replay pool pop NOT excluded abs=%llu (rel=%llu)\n",
				 (unsigned long long)abs,
				 (unsigned long long)*rel);
		}
		return 0;
	}
	return -ENOENT;
}

/*
 * Replay pass-3: reconcile on-disk inode nlinks with the re-derived tries.
 *
 * Crash replay derives directory tries from JRN_DIR_UPDATE records but applies
 * inode nlink snapshots from JRN_INODE_FULL / JRN_INODE_UPDATE independently. A
 * sudden-death crash can leave a partial journal tail containing an
 * INODE_UPDATE that decremented nlinks without the matching DIR_DEL, so the
 * recovered filesystem has an inode with nlink == 0 while a directory entry still
 * names it. The next unlink of that name calls drop_nlink() on an already-zero
 * link count and trips the kernel WARNING that _check_dmesg catches
 * (generic/475).
 *
 * After pass-2 has re-derived all directory tries, walk every directory trie to
 * count, per inode, how many directory entries reference it (link_count) and
 * how many child-directory entries each directory contains (subdir_count).
 * Then patch every on-disk inode's nlinks to match:
 *   - directories: nlinks = 2 + subdir_count
 *   - non-directories: nlinks = link_count
 *
 * This is a pure recovery-time fix: no on-disk format change, no mkfs/fsck
 * updates.
 *
 * Walk errors are NOT tolerated: briefs_trie_iter_next() returns -ENOENT at
 * normal end-of-walk but -EIO/-ENOMEM on a corrupt (cyclic) or unreadable
 * trie.  A truncated walk yields partial counts, and patching from them
 * would write under-counted nlinks to the disk (generic/388's swallowed
 * -ENOMEM did exactly that).  On any walk error the reconcile is abandoned
 * and pass 3b never runs -- the mount proceeds with the nlinks exactly as
 * replay left them rather than with wrong values.
 */
static int replay_reconcile_nlinks(struct super_block *sb)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_journal *j = bsi ? bsi->journal : NULL;
	u64 ino, max_ino;
	u32 patched = 0;

	if (!bsi || !j)
		return -EINVAL;

	max_ino = bsi->inode_alloc.block_count;
	if (max_ino == 0)
		return 0;

	hash_init(j->replay_nlink_hash);

	/* Pass 3a: count entries and subdirectories from the re-derived tries. */
	for (ino = 1; ino <= max_ino; ino++) {
		struct briefs_disk_inode *di;
		struct buffer_head *bh;
		struct briefs_inode dir_di;
		struct trie_iter *iter;
		u64 child_ino;
		u8 ftype;
		char name_buf[BRIEFS_NAME_LEN + 1];
		int name_len;
		int walk_ret;

		if (!replay_inode_allocated(bsi, ino))
			continue;

		/*
		 * This pass is best-effort repair, not record application: a
		 * read failure leaves the on-disk nlinks unpatched and still
		 * mounts, matching the walk-failure branch below.  Do not turn
		 * this into a mount abort.
		 */
		bh = briefs_read_inode_block(sb, ino, &di);
		if (IS_ERR(bh)) {
			pr_warn("briefs: nlink reconcile: can't read inode %llu (skip)\n",
			        ino);
			continue;
		}

		if (le64_to_cpu(di->magic) != _BRIEFS_INODE_MAGIC ||
		    !BRIEFS_S_ISDIR(le32_to_cpu(di->filemode))) {
			brelse(bh);
			continue;
		}

		briefs_disk_inode_to_cpu(di, &dir_di);

		iter = briefs_trie_iter_alloc();
		if (!iter) {
			brelse(bh);
			replay_nlink_hash_free_all(j);
			return -ENOMEM;
		}

		briefs_trie_iter_init(iter, &dir_di, 0);
		while ((walk_ret = briefs_trie_iter_next(sb, iter, 0, &child_ino,
		                                        &ftype, name_buf,
		                                        &name_len)) == 0) {
			int ret;

			if (child_ino != 0 && replay_inode_allocated(bsi, child_ino)) {
				ret = replay_nlink_inc_link(j, child_ino);
				if (ret) {
					briefs_trie_iter_free(iter);
					brelse(bh);
					replay_nlink_hash_free_all(j);
					return ret;
				}
			}

			if (ftype == (S_IFDIR >> 12)) {
				ret = replay_nlink_inc_subdir(j, ino);
				if (ret) {
					briefs_trie_iter_free(iter);
					brelse(bh);
					replay_nlink_hash_free_all(j);
					return ret;
				}
			}
		}

		briefs_trie_iter_free(iter);
		brelse(bh);

		if (walk_ret != -ENOENT) {
			/*
			 * Corrupt/cyclic trie or an unreadable block: the
			 * counts are incomplete, so patching pass 3b below
			 * would write under-counted nlinks onto the disk.
			 * Leave every on-disk nlink as replay left it and
			 * skip the patching entirely; still return 0 so the
			 * mount can proceed (generic/388, generic/475).
			 */
			pr_err("briefs: nlink reconcile: directory %llu trie walk aborted (%d), leaving on-disk nlinks unpatched\n",
			       ino, walk_ret);
			replay_nlink_hash_free_all(j);
			return 0;
		}

		if ((ino & 4095) == 0)
			cond_resched();
	}

	/* Pass 3b: patch on-disk nlinks where they disagree with the counts. */
	for (ino = 1; ino <= max_ino; ino++) {
		struct briefs_disk_inode *di;
		struct buffer_head *bh;
		struct briefs_replay_nlink *e;
		u32 expected, old;
		int err = 0;

		if (!replay_inode_allocated(bsi, ino))
			continue;

		/* Same best-effort read policy as pass 3a. */
		bh = briefs_read_inode_block(sb, ino, &di);
		if (IS_ERR(bh))
			continue;

		if (le64_to_cpu(di->magic) != _BRIEFS_INODE_MAGIC) {
			brelse(bh);
			continue;
		}

		e = replay_nlink_find(j, ino);
		if (BRIEFS_S_ISDIR(le32_to_cpu(di->filemode))) {
			u32 subdirs = e ? e->subdir_count : 0;

			expected = 2 + subdirs;
		} else {
			expected = e ? e->link_count : 0;
		}

		old = le32_to_cpu(di->nlinks);
		if (old != expected) {
			di->nlinks = cpu_to_le32(expected);
			err = briefs_sync_write_buffer(bh, sb,
						      "replay nlink reconcile");
			if (!err) {
				patched++;
				pr_debug("briefs: replay reconciled nlink ino=%llu %u -> %u\n",
				         ino, old, expected);
			}
		}

		brelse(bh);
		if (err)
			return err;

		if ((ino & 4095) == 0)
			cond_resched();
	}

	replay_nlink_hash_free_all(j);

	pr_debug("briefs: replay reconciled nlinks for %u inodes\n", patched);
	return 0;
}

/*
 * Walks the journal from journal_log_start to journal_log_end and re-applies
 * each record.  After successful replay, the journal is marked clean.
 *
 * Three passes:
 *   (1) reservation pre-scan: marks every block/inode claimed by an ALLOC
 *       record (and frees every FREE record) so the in-memory allocators
 *       reflect the full post-crash allocation state BEFORE any directory-trie
 *       re-derivation runs;
 *   (2) apply pass: writes inode/symlink blocks and re-derives directory tries;
 *   (3) nlink reconciliation: recomputes on-disk nlinks from the re-derived
 *       tries so a partial-tail crash cannot leave an inode with nlink == 0
 *       while a directory entry still names it (generic/475).
 *
 * Without the pre-scan, re-derivation (replay_dir_update -> briefs_trie_insert)
 * could allocate a fresh trie page out of a block that a later JRN_EXTENT_ALLOC
 * record reserves for file data, aliasing a trie page onto file data
 * (generic/073 after the page_init sync).  briefs_reserve_block is idempotent,
 * so re-reserving in the apply pass is harmless.
 */
int briefs_journal_replay(struct briefs_journal *j) {
	if (!j) return -EINVAL;

	if (le64_to_cpu(j->sb->journal_log_start) == le64_to_cpu(j->sb->journal_log_end)) {
		pr_info("briefs: journal is clean (no replay needed)\n");
		return 0;
	}

	pr_info("briefs: replaying journal (start=%llu, end=%llu)\n",
		le64_to_cpu(j->sb->journal_log_start),
		le64_to_cpu(j->sb->journal_log_end));

	struct super_block *sb = j->vfs_sb;
	struct briefs_sb_info *bsi = sb->s_fs_info;
	u32 pre_records = 0, pre_blocks = 0, pre_errors = 0;
	u32 records_replayed = 0, blocks_read = 0, errors = 0;
	int ret;

	/*
	 * Replay context: collect every JRN_TRIE_ALLOC block into a pool (pass-1,
	 * journal order) and have briefs_trie_page_init() reuse them during
	 * re-derivation (pass-2, LIFO so the unsynced-tail orphans are consumed
	 * first) instead of re-allocating, so a full-fs crash-replay no longer
	 * -ENOSPC's (generic/475).  Also gates the partial-page pool seeding in
	 * replay_dir_update() and the unbounded pool scan in
	 * briefs_trie_alloc_node().  Single-threaded at mount before the fs is
	 * writable, so the pool needs no locking.
	 */
	INIT_LIST_HEAD(&j->replay_trie_blocks);
	INIT_LIST_HEAD(&j->replay_trie_roots);
	xa_init(&j->replay_trie_excluded);
	hash_init(j->replay_pin_map);
	hash_init(j->replay_xattr_final);
	hash_init(j->replay_xattr_next);
	hash_init(j->replay_nlink_hash);
	j->in_replay = true;

	/* Pass 1: reserve/free all allocator blocks before re-derivation. */
	ret = walk_journal(j, sb, true, &pre_records, &pre_blocks, &pre_errors);
	if (ret)
		goto replay_done;
	if (pre_errors) {
		pr_err("briefs: journal reservation pre-scan reported %u errors\n", pre_errors);
		ret = -EIO;
		goto replay_done;
	}

	/*
	 * Build the set of xattr blocks that are still referenced by each
	 * inode's final chain, so pass-2 can skip stale content records for
	 * blocks that were freed and reused.
	 */
	ret = replay_build_xattr_live_set(sb);
	if (ret) {
		pr_err("briefs: journal replay failed to build xattr live set: %d\n", ret);
		goto replay_done;
	}

	/*
	 * Mark every trie-page block reachable from the JRN_INODE_FULL snapshots'
	 * dir_trie_roots as off-limits for the pass-2 pool pop.  The walk reads
	 * crash-time page content, which no pass-2 mutation has touched yet, so
	 * it sees exactly the references the restores and the crash-time tries
	 * will make: pass-1 has reserved every in-window allocation, and an
	 * in-window-allocated block can only be referenced via a trie mutation
	 * (whose directory necessarily has a snapshot in the window).  Skipped
	 * blocks free the pool to the fallback allocator instead of being
	 * zeroed over a live trie (generic/335 family); a directory whose
	 * restore pins a marked block gets it via ADOPTION in
	 * briefs_trie_create_root(), not via a pop (generic/392).  Walk
	 * failures abort marking for that trie only (corrupt content
	 * surfaces in pass-2 anyway).
	 */
	{
		struct briefs_replay_trie_root *r, *rtmp;
		u64 marked = 0;

		list_for_each_entry_safe(r, rtmp, &j->replay_trie_roots, list) {
			int mret = briefs_trie_mark_referenced_blocks(sb, r->root_ref);

			if (mret) {
				pr_warn("briefs: replay excluded-block marking for root %llu failed: %d\n",
					(unsigned long long)r->root_ref, mret);
			} else {
				marked++;
			}
			list_del(&r->list);
			kfree(r);
		}
		pr_debug("briefs: replay marked %llu snapshot tries' blocks excluded from pool reuse\n",
			 marked);
	}

	/* Pass 2: apply all records (writes + trie re-derivation). */
	ret = walk_journal(j, sb, false, &records_replayed, &blocks_read, &errors);
	if (ret)
		goto replay_done;

	/*
	 * Pass 3: nlink reconciliation. The re-derived tries are now authoritative
	 * for which directory entries exist; make on-disk nlinks agree with them so
	 * a partial-tail crash cannot leave an inode with nlink == 0 while a name
	 * still points to it (generic/475 drop_nlink underflow).
	 */
	ret = replay_reconcile_nlinks(sb);
	if (ret) {
		pr_err("briefs: nlink reconciliation failed: %d\n", ret);
		goto replay_done;
	}

	pr_info("briefs: journal replay complete (blocks=%u, records=%u, errors=%u)\n",
		blocks_read, records_replayed, errors);

	/* Record how many records we replayed (set once, at mount). */
	if (bsi && (bsi->mount_flags & BRIEFS_MF_DEBUG))
		atomic64_set(&bsi->stats.journal_replay_records, records_replayed);

	/*
	 * Replay only updated the leaf bitmaps.  Recompute the allocator summary
	 * levels from the leaves and persist them so the on-disk allocator is
	 * consistent with the replayed state.
	 */
	{
		struct briefs_sb_info *bsi = j->vfs_sb->s_fs_info;
		if (bsi) {
			int data_ret, inode_ret;

			briefs_alloc_recompute_summaries(&bsi->alloc);
			briefs_alloc_recompute_summaries(&bsi->inode_alloc);

			data_ret = briefs_alloc_sync(&bsi->alloc);
			if (data_ret)
				pr_err("briefs: failed to sync data allocator after replay: %d\n", data_ret);

			inode_ret = briefs_alloc_sync(&bsi->inode_alloc);
			if (inode_ret)
				pr_err("briefs: failed to sync inode allocator after replay: %d\n", inode_ret);
		}
	}

	/* Flush all replay-dirty metadata before marking the journal clean.  The
	 * apply pass writes directory trie pages, inode blocks, and allocator
	 * bitmaps; without a final flush those buffers can still be in the page
	 * cache when we advance log_start/log_end, so a NOLOGFLUSH shutdown right
	 * after replay would lose them. */
	if (j->vfs_sb && j->vfs_sb->s_bdev) {
		int flush_ret = sync_blockdev(j->vfs_sb->s_bdev);
		if (flush_ret)
			pr_err("briefs: failed to flush metadata after replay: %d\n", flush_ret);
	}

	/* Update superblock to mark journal clean */
	j->sb->journal_log_start = j->sb->journal_log_end;
	j->sb->checkpoint_seq = cpu_to_le64(le64_to_cpu(j->sb->checkpoint_seq) + 1);

	/* Replay cleared the live range (log_start = log_end), but j->write_pos
	 * / synced_pos were initialized in briefs_journal_init() from the OLD
	 * journal_log_start (now stale, pointing at a block behind the new
	 * log_start).  Without re-pointing them at the cleared log_end, the next
	 * briefs_journal_sync() writes its block at the stale write_pos -- a
	 * block now OUTSIDE [log_start, log_end) -- so the records it holds
	 * (e.g. the create/add entries written between mount and the first
	 * post-replay fsync) are orphaned from the replay range and silently
	 * lost on the next crash, even though they were fsync'd.  generic/321
	 * and generic/322 (rename + fsync, then dm-flakey crash) lost the
	 * renamed-into directory this way.  The cur_block was left empty by
	 * briefs_journal_init(), so only the position cursors need resetting. */
	j->write_pos = le64_to_cpu(j->sb->journal_log_end);
	j->synced_pos = j->write_pos;
	/* Fresh monotonic bookkeeping for the cleared journal: every future
	 * sync's ring-step count starts from zero, so the own_count vs
	 * committed_count comparison below is well-ordered from the first
	 * post-replay sync on. */
	j->write_count = 0;
	j->committed_count = 0;

	/*
	 * Replay may have changed the allocator free counts.  Copy the current
	 * allocator state into the superblock so the clean checkpoint reflects
	 * the true free space.
	 */
	journal_refresh_free_counts(j);

	/* Persist the clean superblock so a second crash skips replay. */
	{
		int sync_ret = briefs_journal_sync_superblock(j);
		if (sync_ret)
			pr_err("briefs: failed to sync superblock after replay: %d\n", sync_ret);
	}

	ret = errors ? -EIO : 0;

replay_done:
	/*
	 * Tear down the replay context regardless of outcome.  Leftover FIFO
	 * entries are trie pages already on disk and reserved by pass-1 (their
	 * correct allocated state), so only the list nodes are freed -- the
	 * blocks stay allocated.  Clearing in_replay re-enables the live
	 * (post-mount) alloc paths: briefs_trie_page_init() allocates normally
	 * and the pool scan reverts to its 64-entry bound.
	 */
	j->in_replay = false;
	while (!list_empty(&j->replay_trie_blocks)) {
		struct briefs_replay_trie_block *rb =
			list_first_entry(&j->replay_trie_blocks,
					 struct briefs_replay_trie_block, list);
		list_del(&rb->list);
		kfree(rb);
	}
	/* Any roots left un-walked (early error) still need freeing. */
	while (!list_empty(&j->replay_trie_roots)) {
		struct briefs_replay_trie_root *r =
			list_first_entry(&j->replay_trie_roots,
					 struct briefs_replay_trie_root, list);
		list_del(&r->list);
		kfree(r);
	}
	/* The owner map holds no allocations of its own. */
	xa_destroy(&j->replay_trie_excluded);
	/* Free the pass-1 xattr replay maps (blocks stay as pass-1 left them),
	 * the pass-1 pin map and the pass-3 nlink-reconciliation map.
	 */
	replay_xattr_final_free_all(j);
	replay_xattr_next_free_all(j);
	replay_xattr_live_free_all(j);
	replay_pin_map_free_all(j);
	replay_nlink_hash_free_all(j);
	return ret;
}
