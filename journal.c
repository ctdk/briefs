/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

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

/*
 * Locking: the three public journal mutators (briefs_journal_write_record,
 * _sync, _checkpoint) each acquire j->write_lock and delegate to the
 * corresponding __*_locked() helper, which assumes the lock is already held.
 * This lets the internal call chain (write_record -> back-pressure checkpoint
 * -> sync -> periodic checkpoint) run under a single lock acquisition instead
 * of re-taking a non-recursive mutex and deadlocking.  All three helpers are
 * file-local.
 */
static int __briefs_journal_write_record_locked(struct briefs_journal *j,
	enum journal_record_type type, void *data, u32 data_len);
static int __briefs_journal_checkpoint_locked(struct briefs_journal *j);
static int __briefs_journal_sync_locked(struct briefs_journal *j, bool checkpoint);
static int __briefs_journal_flush_pending_locked(struct briefs_journal *j);

/*
 * briefs_order_flush - the single serialized path for every device cache
 * flush BrieFS issues.  See struct briefs_journal::flush_order_lock for the
 * full ordering argument (generic/455): each flush batch is spliced into the
 * crash-replay log at the flush's COMPLETION, so two independently issued
 * flushes can invert through the lower stack and strand an older write to a
 * rewritten sector behind a newer image of the same sector.  Issuing each
 * flush only after the previous one completed removes the inversion.  Every
 * flush site in BrieFS must go through here; never call blkdev_issue_flush()
 * directly.
 */
int briefs_order_flush(struct super_block *sb)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	struct briefs_journal *j = bsi ? bsi->journal : NULL;
	int ret;

	/*
	 * No journal: nothing rotates sectors through rapid rewrite, and there
	 * is no lock to serialize on.  A plain flush is fine.
	 */
	if (!j)
		return blkdev_issue_flush(sb->s_bdev);

	mutex_lock(&j->flush_order_lock);
	ret = blkdev_issue_flush(sb->s_bdev);
	mutex_unlock(&j->flush_order_lock);
	return ret;
}

/*
 * briefs_journal_track_bh - pin a deferred metadata buffer_head in the owned set.
 *
 * Called from briefs_mark_buffer_dirty() at dirty time (the deferred path).
 * Non-sleeping (owned_lock is a leaf spinlock; GFP_ATOMIC preserves the
 * "may run in any context" contract).  Dedups by block number: a block already
 * pinned is skipped (no double get_bh).  On a NEW block: get_bh(bh) raises
 * b_count so buffer_busy() makes try_to_free_buffers() refuse to evict the
 * folio (the buffer is modified but NOT BH_Dirty -- pdflush ignores it -- so
 * without the pin the VM could drop it and lose the un-committed change); the
 * pinned bh pointer is stored so the drain and PASS 1 of flush_owned can
 * mark+unpin it without a re-resolve.  The pointer is stable only WHILE
 * PINNED: flush_owned drops the pin in PASS 1 (before the sync write) so
 * pdflush can clean+reclaim the now-BH_Dirty buffer concurrently during the
 * sync (without this, the pin is held across the sync wait -- the
 * Phase-2 delta that hangs generic/676 under the full-suite loaded-cache
 * condition); PASS 2 then re-resolves via sb_bread(ob->block), since the
 * stored pointer can dangle once the unpinned buffer is evicted.  The pin is
 * dropped by briefs_journal_flush_owned() (or briefs_journal_cleanup()) via
 * brelse().  On kmalloc failure the buffer is not pinned -- it stays
 * uptodate in the page cache but is evictable; the consequence is a possible
 * drift gap if it is evicted before checkpoint, so we mark it dirty as a
 * fallback (pdflush will write it, no worse than today).
 */
void briefs_journal_track_bh(struct briefs_journal *j, struct buffer_head *bh)
{
	struct briefs_owned_block *ob;
	u64 block;

	if (!j || !bh)
		return;

	block = bh->b_blocknr;

	spin_lock(&j->owned_lock);
	hash_for_each_possible(j->owned_blocks, ob, node, block) {
		if (ob->block == block)
			goto out;		/* already pinned -- no double get_bh */
	}
	ob = kmalloc(sizeof(*ob), GFP_ATOMIC);
	if (ob) {
		get_bh(bh);			/* pin: prevent eviction of the not-dirty buffer */
		ob->block = block;
		ob->bh = bh;
		hash_add(j->owned_blocks, &ob->node, block);
	} else {
		/* ENOMEM: fall back to plain dirty so pdflush eventually writes it. */
		mark_buffer_dirty(bh);
	}
out:
	spin_unlock(&j->owned_lock);
}

/*
 * briefs_journal_untrack_bh - drop the Phase-2 pin on @block, if any.
 *
 * Counterpart to briefs_journal_track_bh(): removes the owned-set entry for the
 * given absolute block and brelse()s the track-time get_bh pin.  Called from
 * the allocator free path (briefs_discard_data_buffer) BEFORE a freed metadata
 * block returns to the free pool.  Without this the pin -- and the obsolete
 * trie/btree content the pinned buffer still carries -- survives the free, and
 * the next briefs_journal_flush_owned() writes that stale content onto the
 * block after it has been reused as a data extent, so file data reads back as
 * metadata magic (TRNP/BTRE/ERTB).  clean_bdev_aliases() alone cannot help: a
 * Phase-2 pinned buffer is NOT BH_Dirty, so clearing the dirty bit and waiting
 * on writeback is a no-op against it.  Pre-Phase-2 the buffer was BH_Dirty and
 * clean_bdev_aliases quiesced it; Phase 2 broke that precondition, and this
 * untrack restores it.
 *
 * brelse() under owned_lock mirrors the teardown drain in
 * briefs_journal_cleanup().  The pinned buffer is also held by the bdev page
 * cache, so dropping our pin does not free the buffer_head (it stays cached
 * until evicted, which the clean_bdev_aliases() call that follows in the free
 * path arranges).  No-op if the block was not pinned (a data block, an
 * already-flushed block, or a journaless mount with j == NULL).
 */
void briefs_journal_untrack_bh(struct briefs_journal *j, u64 block)
{
	struct briefs_owned_block *ob;
	struct hlist_node *tmp;

	if (!j)
		return;

	spin_lock(&j->owned_lock);
	hash_for_each_possible_safe(j->owned_blocks, ob, tmp, node, block) {
		if (ob->block == block) {
			hash_del(&ob->node);
			if (ob->bh)
				brelse(ob->bh);	/* drop the track-time get_bh pin */
			kfree(ob);
			break;
		}
	}
	spin_unlock(&j->owned_lock);
}


/*
 * briefs_mark_buffer_dirty - the deferred-metadata dirty-time attach point.
 *
 * In normal operation this PINS @bh (briefs_journal_track_bh -> get_bh) instead
 * of marking it dirty, so pdflush cannot write it between journal commits (no
 * metadata drift -- the generic/475 root cause).  During journal replay and on
 * journaless mounts there is no checkpoint cycle that would ever call
 * briefs_journal_flush_owned(), so a pinned buffer would never reach disk; fall
 * back to plain mark_buffer_dirty() there (replay persists via the end-of-replay
 * sync_blockdev).  Defined here rather than as a briefs.h inline because it
 * dereferences j->in_replay, and struct briefs_journal is opaque in briefs.h.
 */
void briefs_mark_buffer_dirty(struct buffer_head *bh, struct super_block *sb)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);
	struct briefs_journal *j = bsi->journal;

	if (!j || j->in_replay) {
		mark_buffer_dirty(bh);	/* replay/journaless: normal write-through */
		return;
	}
	briefs_journal_track_bh(j, bh);	/* get_bh pin + record; NO mark_buffer_dirty */
}

/*
 * briefs_journal_flush_owned - write back every pinned metadata buffer, drop
 * its pin, and free the tracking entries.
 *
 * Replaces the coarse looping sync_blockdev() at BrieFS's sync points.  The
 * owned set is DRAINED under owned_lock (concurrent dirtiers attach to the
 * now-empty table), then written in TWO passes.  The Phase-2 pin (get_bh, NOT
 * BH_Dirty) is held dirty-time->commit so pdflush cannot drift metadata
 * between journal commits (the generic/475 drift fix).  PASS 1 marks every
 * batch buffer dirty and DROPS its pin (brelse) BEFORE any sync wait, so the
 * buffers become BH_Dirty (pdflush-eligible -> cleaned+reclaimable
 * concurrently) and unpinned (reclaimable once clean).  This is the
 * generic/676 fix: Phase 2 is the only version that holds the get_bh pin
 * across the sync_dirty_buffer wait -- Phase 1 held no pin across the wait
 * and re-resolved each buffer via sb_bread(), and passed 676.  Holding the
 * pin across the wait keeps the owned buffers buffer_busy (so
 * try_to_free_buffers refuses to reclaim them) and NOT BH_Dirty (so pdflush
 * cannot clean them either) for the whole wait; under the full-suite
 * loaded-cache condition generic/676 (a 4000-file single-dir create) then
 * deadlocks -- silently and lockdep-quiet (a resource/reclaim stall, not a
 * lock inversion).  Dropping all pins before any sync wait restores the
 * Phase-1 discipline that passed 676.  PASS 2 re-resolves each buffer via
 * sb_bread() (the pin is gone, so the stored bh pointer can dangle once
 * pdflush cleans+evicts it -- exactly why Phase 1 tracked block numbers and
 * re-resolved) and syncs+quiesces each still-dirty buffer.  On a write error
 * briefs_sync_dirty_buffer() quiesces the buffer (clearing BH_Dirty/
 * BH_Write_EIO so it is not re-submitted and redirtied) and applies the
 * errors= policy.  This is the generic/475 umount-redirty-EIO fix -- unlike
 * sync_blockdev(), each buffer gets exactly one write and is then quiesced.
 * Returns 0 on success, -EIO if any metadata write failed.
 */
int briefs_journal_flush_owned(struct briefs_journal *j)
{
	HLIST_HEAD(batch);
	struct briefs_owned_block *ob;
	struct hlist_node *tmp;
	int bkt;
	int ret = 0;

	if (!j || !j->vfs_sb)
		return 0;

	/*
	 * Serialize concurrent flushes across their whole drain -> PASS 1 ->
	 * PASS 2 wait (see struct briefs_journal.flush_lock).  The mutex MUST be
	 * taken before the drain: a buffer this fsync pinned may already sit in a
	 * concurrent flush's in-flight batch, and waiting for that flush to
	 * finish (submit + batch wait) is the only thing that makes its write
	 * durable before OUR fsync returns.  Draining first and checking for an
	 * empty set would silently skip exactly the stolen-buffer case that
	 * loses the generic/455 mark cut.
	 */
	mutex_lock(&j->flush_lock);

	/*
	 * Drain the owned set into a local list under owned_lock.  Concurrent
	 * briefs_journal_track_bh() callers now insert into the emptied table,
	 * so the drained batch is exactly the pre-flush set -- the equivalent of
	 * a table swap for an embedded DECLARE_HASHTABLE.
	 */
	spin_lock(&j->owned_lock);
	hash_for_each_safe(j->owned_blocks, bkt, tmp, ob, node) {
		hash_del(&ob->node);
		hlist_add_head(&ob->node, &batch);
	}
	spin_unlock(&j->owned_lock);

	/*
	 * Two-pass writeback of the drained batch.  The Phase-2 pin (get_bh +
	 * deliberately NOT BH_Dirty) is retained from dirty-time to THIS commit
	 * point so pdflush cannot drift metadata between journal commits (the
	 * generic/475 drift fix).  At the commit the journal records covering these
	 * buffers are already durable -- log_end is advanced BEFORE flush_owned in
	 * both callers (__briefs_journal_checkpoint_locked syncs records via
	 * __briefs_journal_sync_locked first; the fsync path advances
	 * journal_log_end at the call site before the flush_owned) -- so a pdflush
	 * write of this metadata now reflects state covered by committed records
	 * and replay re-derives it consistently: drift-safe.  The pin's job ends
	 * at the commit; holding it through the sync write is what caused
	 * generic/676 to hang.
	 *
	 * PASS 1 marks every batch buffer dirty and DROPS its track-time pin.
	 * Dropping ALL pins before any sync wait is the fix for the generic/676
	 * hang.  Phase 2 is the only version that holds the get_bh pin across the
	 * sync_dirty_buffer wait: the old single-pass held get_bh pins on
	 * buffers #2..#N while sync-writing #1.  A pinned buffer is buffer_busy()
	 * so try_to_free_buffers() refuses to reclaim it, and it is NOT BH_Dirty
	 * so pdflush cannot clean it either -- for the whole duration of the
	 * wait the owned batch is unreclaimable and pdflush-ineligible.  Under
	 * the full-suite loaded-cache condition generic/676 (a 4000-file
	 * single-dir create) then deadlocks: sync_dirty_buffer stalls (D-state,
	 * trie_lock held) and nothing on the owned batch can be reclaimed or
	 * cleaned to relieve the stall -- silently and lockdep-quiet (a
	 * resource/reclaim stall, not a lock inversion).  Phase 1 held no pin
	 * across the wait and re-resolved via sb_bread, and passed 676; dropping
	 * all pins before any sync wait restores that discipline.  After pass 1
	 * every batch buffer is BH_Dirty (pdflush-eligible -> cleaned+reclaimable
	 * concurrently) and unpinned (reclaimable once clean), so memory reclaims
	 * while one buffer sync-writes and the stall cannot take hold.
	 *
	 * PASS 2 re-resolves each buffer via sb_bread().  The pin is gone, so
	 * between the passes pdflush may clean a buffer and the VM may evict it;
	 * the stored ob->bh pointer can then dangle -- exactly why Phase 1
	 * tracked block NUMBERS and re-resolved with sb_bread.  A dirty buffer
	 * cannot be evicted unwritten (try_to_free_buffers refuses a
	 * dirty/buffer_busy folio), so pdflush must mark it clean (write
	 * complete) before the VM evicts: sb_bread either returns the
	 * still-cached buffer (dirty or clean, in both cases carrying our
	 * committed content) or re-reads the pdflush-written content from disk
	 * -- the change is preserved in every case.  A clean buffer is skipped
	 * via the buffer_dirty() guard; an in-flight write (BH_Dirty cleared,
	 * BH_Lock set) is also clean to the guard, but its durability is
	 * guaranteed by the committed journal records (replay re-derives the
	 * metadata) and, at unmount, by the briefs_order_flush() in
	 * briefs_put_super.  The buffer_uptodate() guard + EIO quiesce is
	 * preserved so the generic/475 umount-redirty-EIO hang stays fixed: each
	 * buffer gets exactly one sync write and is then quiesced.
	 */

	/* PASS 1: mark dirty + drop pin (make all pdflush-eligible, unpin all). */
	hlist_for_each_entry_safe(ob, tmp, &batch, node) {
		struct buffer_head *bh = ob->bh;

		if (bh) {
			/*
			 * A prior flush_owned (or a synchronous site) may have
			 * already tried to write this buffer and hit a failing
			 * device: the write completion (end_buffer_write_sync()
			 * on < 7.2, bh_end_write() on >= 7.2) clears
			 * BH_Uptodate on a
			 * lost write.  Calling mark_buffer_dirty() on a
			 * !uptodate buffer trips WARN_ON_ONCE(!buffer_uptodate)
			 * (fs/buffer.c) -- the non-allowlisted message that
			 * fails generic/475's _check_dmesg.  Record the error and
			 * leave it clean; pass 2's sb_bread re-reads the (stale)
			 * on-disk content and the buffer_dirty() guard skips the
			 * re-write.
			 */
			if (buffer_uptodate(bh))
				mark_buffer_dirty(bh);
			else
				ret = -EIO;
			brelse(bh);		/* drop the track-time get_bh pin */
			ob->bh = NULL;		/* dangles after brelse; pass 2 re-resolves */
		}
	}

	/* PASS 2: re-resolve via sb_bread (pin gone -> bh may be evicted) and
	 * sync+quiesce each still-dirty buffer.  The syncs are BATCHED
	 * (briefs_meta_batch): per-buffer briefs_sync_dirty_buffer serialized
	 * a full device round trip per owned buffer; submitting the window
	 * first and waiting once collapses that to ~1 round trip while the
	 * per-buffer semantics (one write, clean-buffer skip, quiesce-on-EIO
	 * through the chokepoint) are unchanged.  Ownership: add() takes the
	 * sb_bread reference (released in the wait stage, not here).
	 */
	{
		struct briefs_meta_batch mb;

		briefs_meta_batch_init(&mb, j->vfs_sb, "owned flush");
		hlist_for_each_entry_safe(ob, tmp, &batch, node) {
			struct buffer_head *bh = sb_bread(j->vfs_sb, ob->block);

			if (bh) {
				if (buffer_uptodate(bh)) {
					/*
					 * Wait out a concurrent pdflush write that may
					 * have grabbed the PASS 1-dirtied buffer and be
					 * mid-flight: the buffer shows clean to the
					 * dirty guard below, but our caller's sync
					 * contract requires the write COMPLETED here,
					 * not merely submitted.  On an idle buffer
					 * this is a no-op.
					 */
					wait_on_buffer(bh);
					briefs_meta_batch_add(&mb, bh);
				} else {
					ret = -EIO;	/* sb_bread read failure (expected on dm-error) */
					brelse(bh);
				}
			} else {
				ret = -EIO;
			}
			hlist_del(&ob->node);
			kfree(ob);
		}
		if (briefs_meta_batch_wait(&mb))
			ret = -EIO;
	}

	if (ret)
		briefs_handle_meta_write_error(j->vfs_sb, "owned flush");
	mutex_unlock(&j->flush_lock);
	return ret;
}

/*
 * journal_advance_write_pos_locked - step write_pos past the block just
 * flushed, skipping the reserved checkpoint block.
 *
 * write_count is the monotonic ring-step count used to order commits across
 * wrap-around, so the skipped checkpoint step counts too.
 */
static void journal_advance_write_pos_locked(struct briefs_journal *j)
{
	j->write_pos = briefs_journal_next_block(j, j->write_pos);
	j->write_count++;
	if (j->write_pos == j->checkpoint_block) {
		j->write_pos = briefs_journal_next_block(j, j->write_pos);
		j->write_count++;
	}
}

/*
 * journal_begin_block_locked - reset the current block buffer for reuse.
 *
 * @bump_seq advances block_seq for a reused block.  Journal init passes false:
 * its freshly kzalloc'd header starts at seq 0.
 */
static void journal_begin_block_locked(struct briefs_journal *j, bool bump_seq)
{
	memset(j->cur_block, 0, JOURNAL_BLOCK_SIZE);
	j->cur_hdr->magic = cpu_to_le32(JOURNAL_MAGIC);
	if (bump_seq)
		j->cur_hdr->block_seq =
			cpu_to_le32(le32_to_cpu(j->cur_hdr->block_seq) + 1);
	j->write_offset = sizeof(struct journal_block_header);
	j->dirty = false;
}

/*
 * Initialize journal from superblock
 */
int briefs_journal_init(struct briefs_journal *j, struct briefs_superblock *sb) {
	if (!j || !sb) return -EINVAL;

	memset(j, 0, sizeof(*j));
	mutex_init(&j->write_lock);
	mutex_init(&j->flush_lock);
	mutex_init(&j->flush_order_lock);
	spin_lock_init(&j->owned_lock);
	spin_lock_init(&j->pending_snap_lock);
	INIT_LIST_HEAD(&j->pending_snapshots);
	j->pending_snap_count = 0;
	hash_init(j->owned_blocks);
	j->sb = sb;
	j->journal_start = le64_to_cpu(sb->journal_offset);
	j->journal_end = le64_to_cpu(sb->journal_offset) + le64_to_cpu(sb->journal_blocks);
	j->checkpoint_block = le64_to_cpu(sb->journal_offset) +
		le64_to_cpu(sb->journal_blocks) - 1;
	j->checkpoint_seq = le64_to_cpu(sb->checkpoint_seq);
	j->write_pos = le64_to_cpu(sb->journal_log_start);
	j->synced_pos = j->write_pos;   /* nothing written yet -> nothing to sync */
	j->dirty = false;
	j->in_checkpoint = false;

	/* Validate journal geometry */
	if (j->journal_end <= j->journal_start) {
		pr_err("briefs: invalid journal geometry (start=%llu, end=%llu)\n",
			j->journal_start, j->journal_end);
		return -EINVAL;
	}

	/* Validate journal size */
	{
		u64 nblocks = le64_to_cpu(sb->journal_blocks);
		if (nblocks < BRIEFS_MIN_JOURNAL_BLOCKS) {
			pr_err("briefs: journal too small (%llu blocks, minimum %u)\n",
			       nblocks, BRIEFS_MIN_JOURNAL_BLOCKS);
			return -EINVAL;
		}
		if (nblocks > BRIEFS_MAX_JOURNAL_BLOCKS) {
			pr_err("briefs: journal too large (%llu blocks, maximum %u)\n",
			       nblocks, BRIEFS_MAX_JOURNAL_BLOCKS);
			return -EINVAL;
		}
	}

	/* Allocate 4096-byte block buffer */
	j->cur_block = kzalloc(JOURNAL_BLOCK_SIZE, GFP_KERNEL);
	if (!j->cur_block) return -ENOMEM;

	j->cur_hdr = (struct journal_block_header *)j->cur_block;
	journal_begin_block_locked(j, false);

	pr_debug("briefs: journal initialized (start=%llu, end=%llu, checkpoint=%llu)\n",
		j->journal_start, j->journal_end, j->checkpoint_block);

	return 0;
}

/*
 * Open journal
 */
int briefs_journal_open(struct briefs_journal *j, struct briefs_superblock *sb, struct super_block *vfs_sb) {
	int ret;

	ret = briefs_journal_init(j, sb);
	if (ret) return ret;

	j->vfs_sb = vfs_sb;
	return 0;
}

/*
 * Get next journal block (with wrapping)
 */
u64 briefs_journal_next_block(struct briefs_journal *j, u64 cur) {
	u64 next = cur + 1;
	if (next >= j->journal_end) {
		return j->journal_start;  /* wrap around */
	}
	return next;
}

/*
 * Get previous journal block (for reading backwards)
 */
u64 briefs_journal_prev_block(struct briefs_journal *j, u64 cur) {
	if (cur <= j->journal_start) {
		return j->journal_end - 1;  /* wrap around */
	}
	return cur - 1;
}

/*
 * Read a journal block from disk using the buffer cache.
 * Returns a buffer_head (caller must brelse), or NULL on error.
 */
struct buffer_head *briefs_journal_read_block(struct briefs_journal *j, u64 block_offset) {
	if (!j || !j->vfs_sb)
		return NULL;

	if (block_offset < j->journal_start || block_offset >= j->journal_end) {
		pr_err("briefs: journal read out of range (offset=%llu, range=[%llu,%llu))\n",
			block_offset, j->journal_start, j->journal_end);
		return NULL;
	}

	return sb_bread(j->vfs_sb, block_offset);
}

/*
 * Write a journal block to the buffer cache.
 *
 * This path is hot during metadata-heavy workloads (untar creates thousands
 * of journal records).  We deliberately avoid sync_dirty_buffer() here and
 * rely on mark_buffer_dirty() so the block can be batched with other dirty
 * buffers and flushed by pdflush / explicit sync.  The journal is explicitly
 * flushed on fsync, syncfs, periodic checkpoint, and umount.
 */
int briefs_journal_write_block(struct briefs_journal *j, u64 block_offset, unsigned char *data) {
	struct buffer_head *bh;

	if (!j || !j->vfs_sb || !data) return -EINVAL;

	if (block_offset < j->journal_start || block_offset >= j->journal_end) {
		pr_err("briefs: journal write out of range (offset=%llu, range=[%llu,%llu))\n",
			block_offset, j->journal_start, j->journal_end);
		return -ERANGE;
	}

	bh = sb_getblk(j->vfs_sb, block_offset);
	if (!bh) {
		pr_err("briefs: sb_getblk failed for journal write at offset=%llu\n", block_offset);
		return -EIO;
	}

	/* sb_getblk may return an unmapped buffer on loop devices.
	 * Ensure the buffer is mapped before using it. */
	if (!buffer_mapped(bh)) {
		bh->b_blocknr = block_offset;
		set_buffer_mapped(bh);
	}

	memcpy(bh->b_data, data, JOURNAL_BLOCK_SIZE);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	brelse(bh);

	return 0;
}

/*
 * Compute CRC32C for a journal record.
 *
 * Computes a single chained CRC over type + flags + data_len + data.
 * The previous implementation XORed four separate CRCs; that was both
 * slower (four passes over the small header fields) and not a valid CRC.
 */
static u32 compute_record_checksum(enum journal_record_type type, u32 flags,
                                    u32 data_len, const void *data) {
	__le32 le_type = cpu_to_le32((u32)type);
	__le32 le_flags = cpu_to_le32(flags);
	__le32 le_data_len = cpu_to_le32(data_len);
	u32 crc;

	crc = briefs_crc32c(0, &le_type, sizeof(le_type));
	crc = briefs_crc32c(crc, &le_flags, sizeof(le_flags));
	crc = briefs_crc32c(crc, &le_data_len, sizeof(le_data_len));
	crc = briefs_crc32c(crc, data, data_len);
	return crc;
}

/*
 * journal_record_hdr_init - fill a record header and its checksum.
 *
 * Kept next to compute_record_checksum() so the fields stored in the header
 * and the values covered by the CRC cannot drift apart.
 */
static void journal_record_hdr_init(struct journal_record_hdr *hdr,
				    enum journal_record_type type,
				    u32 data_len, const void *data)
{
	hdr->type = cpu_to_le32((u32)type);
	hdr->flags = cpu_to_le32(0);
	hdr->data_len = cpu_to_le32(data_len);
	hdr->checksum = cpu_to_le32(compute_record_checksum(type, 0, data_len,
							    data));
}

/*
 * Verify a journal record checksum.
 * Returns 0 if the checksum is valid (or zero, meaning legacy/no checksum),
 * -EIO if it does not match.
 */
static int verify_record_checksum(struct journal_record_hdr *rh, const void *data)
{
	u32 computed, stored;

	stored = le32_to_cpu(rh->checksum);
	if (stored == 0)
		return 0; /* legacy record with no checksum */

	computed = compute_record_checksum(le32_to_cpu(rh->type),
					   le32_to_cpu(rh->flags),
					   le32_to_cpu(rh->data_len), data);
	if (computed != stored)
		return -EIO;

	return 0;
}

/*
 * Flush cur_block to disk at the current write position, advance write_pos
 * (skipping the checkpoint block), and reset cur_block to an empty block ready
 * for new records.  Sets j->dirty=false to mirror the post-flush state of
 * briefs_journal_sync(), so a back-pressure checkpoint triggered right after
 * this sees nothing pending and skips its internal sync (which would
 * otherwise re-trigger the periodic checkpoint and recurse).  The record
 * appended by the caller re-sets j->dirty=true at the bottom of
 * __briefs_journal_write_record_locked().
 *
 * Caller holds j->write_lock; this routine does NOT release it
 * (briefs_journal_write_block only marks the buffer dirty).  The back-pressure
 * ring-full checkpoint, which DOES release write_lock, is handled separately by
 * the caller so it never runs between a write_offset bounds check and the
 * record memcpy that depends on it.
 */
static int briefs_journal_flush_cur_block_locked(struct briefs_journal *j)
{
	int ret;

	ret = briefs_journal_write_block(j, j->write_pos, j->cur_block);
	if (ret)
		return ret;

	journal_advance_write_pos_locked(j);
	journal_begin_block_locked(j, true);
	return 0;
}

/*
 * Back-pressure room check (generic/320).  The caller has just flushed a
 * block and advanced j->write_pos, so write_pos == journal_log_start means
 * the ring has wrapped completely full.  Run checkpoints until the next
 * block advance is safe, and only then return -ENOSPC.
 *
 * Neither a one-shot checkpoint nor a bounded retry guarantees room: the
 * checkpoint releases j->write_lock while it drains (the AB-BA fix), and
 * concurrent journal writers refill the ring through that window -- the
 * 100-thread rm of generic/320 sustains a full 128-block lap per
 * checkpoint window, so the original one-shot re-check (and a 16x retry,
 * the first fix attempt) handed -ENOSPC straight back to unlink/create.
 * Wait like jbd2's log_wait_for_space() instead: each pass checkpoints
 * (retiring at least everything appended up to the moment it re-acquired
 * write_lock, so durable progress is monotonic), re-checks, and if the
 * ring is still full drops the lock and yields so the finite burst can
 * drain.  BRIEFS_JOURNAL_RING_WAIT bounds the total wait so a genuinely
 * sustained append rate can never wedge a writer here forever -- it gets
 * the old -ENOSPC, a minute later.
 */
#define BRIEFS_JOURNAL_RING_WAIT	(64 * HZ)

/*
 * briefs_journal_needs_room_locked - true when the next block flush would
 * collide with the oldest live record.  Used by the sync-entry back-pressure
 * test: write_pos sitting exactly on journal_log_start is a wrapped-full ring
 * (unless the live window is EMPTY -- a retire leaves log_start == log_end ==
 * write_pos, which must not re-trip), and next-block == journal_log_start is
 * the one-block-shy shape a multi-block append inside one sync reaches on
 * its second flush.
 */
static bool briefs_journal_needs_room_locked(struct briefs_journal *j)
{
	u64 log_start = le64_to_cpu(j->sb->journal_log_start);
	u64 log_end = le64_to_cpu(j->sb->journal_log_end);
	u64 nxt = briefs_journal_next_block(j, j->write_pos);

	if (nxt == j->checkpoint_block)
		nxt = briefs_journal_next_block(j, nxt);
	return (j->write_pos == log_start && log_end != log_start) ||
	       nxt == log_start;
}

static int briefs_journal_ring_room_locked(struct briefs_journal *j)
{
	unsigned long giveup = jiffies + BRIEFS_JOURNAL_RING_WAIT;
	u64 log_start = le64_to_cpu(j->sb->journal_log_start);

	if (j->write_pos != log_start)
		return 0;			/* ring is not wrapped-full */

	if (j->journal_end - j->journal_start < 2) {
		/* Only a degenerate 1-block ring stays collidable; refuse
		 * rather than corrupt the log. */
		pr_err("briefs: journal ring exhausted (size=%llu blocks)\n",
		       j->journal_end - j->journal_start);
		return -ENOSPC;
	}

	for (;;) {
		int ret;

		/*
		 * Never nest checkpoints (generic/269, generic/273).  While a
		 * checkpoint is in flight every other spawn site is guarded,
		 * and the in-flight one never blocks on ring room itself (its
		 * pending-records sync runs only after its retire, so room
		 * always exists before anything it appends), so its tail
		 * retire is guaranteed to free the ring.  Wait it out instead
		 * of spawning: the old unguarded spawn here recursed
		 * checkpoint -> sync -> write_record -> ring_room ->
		 * checkpoint once per lap-refill until the kernel stack guard
		 * page (the 2026-10-13 full-gate freeze under generic/273's
		 * 200-thread cp).
		 */
		if (j->in_checkpoint) {
			pr_warn_once("briefs: journal ring full inside in-flight checkpoint; waiting for its retire\n");
		} else {
			ret = __briefs_journal_checkpoint_locked(j);

			if (ret) {
				pr_err("briefs: journal back-pressure checkpoint failed: %d\n",
				       ret);
				return ret;
			}
		}
		/*
		 * A ring with >= 2 usable blocks whose next block advance is
		 * clear: journal_log_start was retired to the durable
		 * boundary, and write_pos no longer sits one block short of
		 * it.  Still collidable means concurrent writers refilled the
		 * ring during the checkpoint's write_lock release window.
		 */
		if (briefs_journal_next_block(j, j->write_pos) !=
		    le64_to_cpu(j->sb->journal_log_start))
			return 0;
		if (time_after(jiffies, giveup)) {
			pr_err("briefs: journal ring still full after %d seconds of back-pressure checkpoints (size=%llu blocks)\n",
			       BRIEFS_JOURNAL_RING_WAIT / HZ,
			       j->journal_end - j->journal_start);
			return -ENOSPC;
		}
		/*
		 * Still wrapped-full.  Yield the lock and sleep briefly so
		 * concurrent writers drain their burst, then re-check the
		 * cheap condition first -- another waiter's checkpoint may
		 * have freed the ring while we slept.
		 */
		mutex_unlock(&j->write_lock);
		schedule_timeout_interruptible(msecs_to_jiffies(20));
		mutex_lock(&j->write_lock);
		if (j->write_pos !=
		    le64_to_cpu(j->sb->journal_log_start))
			return 0;
	}
}

/*
 * Write a record to the journal.
 * Records are appended sequentially within the current block.
 * If a record doesn't fit, the current block is flushed to disk,
 * write_pos advances, and a new block is started.
 */
static int __briefs_journal_write_record_locked(struct briefs_journal *j,
                                 enum journal_record_type type,
                                 void *data, u32 data_len) {
	u32 total_size;
	u32 hdr_size = sizeof(struct journal_record_hdr);

	if (!j || !data || data_len == 0) return -EINVAL;

	if (type <= JRN_NONE || type >= JRN_END) {
		pr_err("briefs: invalid journal record type=%d\n", type);
		return -EINVAL;
	}

	briefs_stat_inc(briefs_sb(j->vfs_sb), journal_records);

	total_size = hdr_size + data_len;


	/* Check if record fits in remaining block space */
	if (j->write_offset + total_size > JOURNAL_BLOCK_SIZE) {
		/*
		 * Flush current block to disk and reset for new records.  This
		 * routine does NOT release j->write_lock, but the back-pressure
		 * checkpoint below DOES (to avoid an AB-BA deadlock with
		 * alloc->lock), which is why the bounds check that admitted us into
		 * this flush branch must be re-validated after it -- see the
		 * re-check loop below the ring-full block.
		 */
		int ret = briefs_journal_flush_cur_block_locked(j);

		if (ret)
			return ret;

		/*
		 * Back-pressure (0a): the live, un-checkpointed region is
		 * [journal_log_start, write_pos).  journal_log_start advances only
		 * at a checkpoint, and checkpoints otherwise fire solely on
		 * fsync/sync/umount (the periodic one lives inside
		 * briefs_journal_sync).  A metadata-heavy workload that does none of
		 * those can therefore fill the entire ring before any checkpoint
		 * retires records, and the next write would silently clobber the
		 * oldest un-checkpointed block -- broken replay / silent data loss.
		 *
		 * Having just advanced write_pos, write_pos == journal_log_start
		 * holds ONLY when the ring has wrapped completely full: in the
		 * empty state (right after a checkpoint, or at fresh mount)
		 * journal_log_start == write_pos but next_block(write_pos) !=
		 * write_pos, so the condition above is never taken there.  Force a
		 * checkpoint, which advances journal_log_start to write_pos and
		 * frees the ring, instead of overwriting live records.  This
		 * retires the same way the existing periodic checkpoint does.
		 *
		 * LOCK ORDER FIX: The checkpoint used to take alloc->lock (via
		 * briefs_alloc_sync) while holding j->write_lock, creating an
		 * AB-BA deadlock with callers holding alloc->lock. Now it
		 * releases j->write_lock before calling briefs_alloc_sync(),
		 * so it is safe to call from within any write_record caller
		 * (including under alloc->lock).
		 *
		 * briefs_journal_ring_room_locked() waits the concurrent-writer
		 * refill out with checkpoint + yield passes, and never nests
		 * while a checkpoint is already in flight.
		 */
		if (j->write_pos == le64_to_cpu(j->sb->journal_log_start)) {
			pr_debug("briefs: journal ring full (back-pressure), checkpointing at write_pos=%llu\n",
				j->write_pos);
			ret = briefs_journal_ring_room_locked(j);
			if (ret)
				return ret;
		}
		/*
		 * The back-pressure checkpoint above released j->write_lock while
		 * flushing metadata.  Concurrent journal writers may therefore have
		 * appended records to cur_block and advanced j->write_offset past
		 * the value our bounds check at the top of this flush branch saw (it
		 * was reset to the block-header size, then grown by other threads).
		 * Re-verify the record still fits; if the block filled while we were
		 * away, flush it again.  Between passes j->write_lock is only
		 * released inside the ring-room checkpoint, so each pass
		 * re-validates against whatever write_offset concurrent writers
		 * grew it to in that window -- closing the race that caused the
		 * kmalloc-4k slab-out-of-bounds in this function under concurrent
		 * fsstress (e.g. generic/411): the check saw a small write_offset,
		 * the lock-releasing checkpoint let another writer grow it, and
		 * the memcpy then ran past the 4096-byte cur_block.
		 *
		 * A single record always fits in an empty block (every record's
		 * data_len is <= JOURNAL_BLOCK_SIZE - 2 * sizeof(record header)),
		 * so against valid records this loop runs at most once per
		 * concurrent refill; the reflush bound keeps a hypothetical
		 * oversized record from spinning now that ring_room no longer
		 * fails it with -ENOSPC.
		 */
		{
			int reflushes = 0;

			while (j->write_offset + total_size > JOURNAL_BLOCK_SIZE) {
				if (++reflushes > 4) {
					pr_err("briefs: journal record (type=%d len=%u) does not fit in a block\n",
					       type, total_size);
					return -ENOSPC;
				}
				ret = briefs_journal_flush_cur_block_locked(j);
				if (ret)
					return ret;
				if (j->write_pos ==
				    le64_to_cpu(j->sb->journal_log_start)) {
					ret = briefs_journal_ring_room_locked(j);
					if (ret)
						return ret;
				}
			}
		}
	}

	/* Write record header */
	struct journal_record_hdr *hdr = (struct journal_record_hdr *)(j->cur_block + j->write_offset);

	journal_record_hdr_init(hdr, type, data_len, data);

	/* Copy record data after header */
	memcpy(j->cur_block + j->write_offset + hdr_size, data, data_len);

	/* Advance write offset */
	j->write_offset += total_size;
	j->cur_hdr->record_count = cpu_to_le32(le32_to_cpu(j->cur_hdr->record_count) + 1);
	j->dirty = true;
	j->records_since_checkpoint++;

	return 0;
}

/*
 * Public entry: serialize concurrent journal writers on j->write_lock, then
 * run the record append.  See struct briefs_journal.write_lock for why this
 * serialization is required (the 011 livelock).
 */
int briefs_journal_write_record(struct briefs_journal *j, enum journal_record_type type,
                                 void *data, u32 data_len) {
	int ret;
	if (!j) return -EINVAL;
	if (briefs_sb_shutdown(j->vfs_sb))
		return -EROFS;
	mutex_lock(&j->write_lock);
	if (briefs_sb_shutdown(j->vfs_sb)) {
		mutex_unlock(&j->write_lock);
		return -EROFS;
	}
	ret = __briefs_journal_write_record_locked(j, type, data, data_len);
	mutex_unlock(&j->write_lock);
	return ret;
}

/*
 * journal_refresh_free_counts - copy the allocator free counts into the
 * in-memory superblock.
 *
 * The allocator bitmaps are authoritative; the superblock's cached counts must
 * agree whenever it is checkpointed or persisted, or fsck reports a free-count
 * mismatch.  No-op before the sb_info is attached.
 */
static void journal_refresh_free_counts(struct briefs_journal *j)
{
	struct briefs_sb_info *bsi = j->vfs_sb->s_fs_info;

	if (!bsi)
		return;

	j->sb->free_data_blocks = cpu_to_le64(bsi->alloc.free_count);
	j->sb->free_inodes = cpu_to_le64(bsi->inode_alloc.free_count);
}

/*
 * briefs_journal_retire_locked - write a checkpoint record at the reserved
 * j->checkpoint_block and advance journal_log_start/journal_log_end to
 * @retire_pos, the durable boundary captured by the caller (never a live
 * tail).  Everything before the boundary is proven durable; everything after
 * it stays live and replayable until a later sync commits and a later
 * checkpoint retires past it.  The checkpoint record never passes through the
 * ring, so a retire itself needs no ring room -- the property that lets the
 * checkpoint retire early while the ring is still wrapped-full.
 *
 * Called under j->write_lock (its block I/O runs there, exactly like the
 * tail always has).  Does not touch j->dirty or records_since_checkpoint:
 * the pending block's records are beyond the boundary and still owed a
 * flush, so the checkpoint flow leaves both to its pending-records sync
 * and resets records_since_checkpoint only after that succeeds.
 */
static int briefs_journal_retire_locked(struct briefs_journal *j,
					u64 retire_pos, u64 retire_count)
{
	struct jrn_checkpoint cp;
	unsigned char *cp_buf;
	struct journal_record_hdr *rec_hdr;
	struct journal_block_header *cp_hdr;
	struct buffer_head *cpbh;
	int ret;

	/* Refresh superblock free counts from the authoritative allocator
	 * state before writing the checkpoint. */
	journal_refresh_free_counts(j);

	/* Create checkpoint record */
	memset(&cp, 0, sizeof(cp));
	cp.checkpoint_seq = cpu_to_le64(++j->checkpoint_seq);
	cp.record_count = cpu_to_le32(le32_to_cpu(j->cur_hdr->record_count));
	cp.log_sequence_end = cpu_to_le64(retire_pos);
	cp.trie_root_node = j->sb->trie_root_block;
	cp.free_data_count = j->sb->free_data_blocks;
	cp.free_inode_count = j->sb->free_inodes;

	/* Write checkpoint record into a fresh buffer */
	cp_buf = kzalloc(JOURNAL_BLOCK_SIZE, GFP_NOFS);
	if (!cp_buf) return -ENOMEM;

	cp_hdr = (struct journal_block_header *)cp_buf;
	cp_hdr->magic = cpu_to_le32(CHECKPOINT_MAGIC);
	cp_hdr->block_seq = j->cur_hdr->block_seq;
	cp_hdr->record_count = cpu_to_le32(1);

	rec_hdr = (struct journal_record_hdr *)(cp_buf + sizeof(struct journal_block_header));
	journal_record_hdr_init(rec_hdr, JRN_CHECKPOINT, sizeof(cp), &cp);

	memcpy(cp_buf + sizeof(struct journal_block_header) + sizeof(*rec_hdr), &cp, sizeof(cp));

	/* Write checkpoint block to disk */
	ret = briefs_journal_write_block(j, j->checkpoint_block, cp_buf);
	kfree(cp_buf);
	if (ret) {
		briefs_handle_meta_write_error(j->vfs_sb, "checkpoint write");
		return ret;
	}

	/*
	 * Force the checkpoint block to disk before the superblock records the
	 * new log boundaries below, so recovery never sees a superblock whose
	 * checkpoint_seq / log_end run past an unwritten checkpoint block.
	 * briefs_journal_write_block() only marks it dirty.
	 */
	cpbh = sb_bread(j->vfs_sb, j->checkpoint_block);
	if (cpbh) {
		if (buffer_dirty(cpbh)) {
			if (briefs_sync_dirty_buffer(cpbh, j->vfs_sb,
						      "checkpoint block sync")) {
				brelse(cpbh);
				return -EIO;
			}
		}
		brelse(cpbh);
	}

	pr_debug("briefs: checkpoint written (seq=%llu, records=%u, log_end=%llu)\n",
		j->checkpoint_seq, cp.record_count, retire_pos);

	j->sb->checkpoint_seq = cpu_to_le64(j->checkpoint_seq);
	j->sb->journal_log_start = cpu_to_le64(retire_pos);
	j->sb->journal_log_end = cpu_to_le64(retire_pos);
	/* Retire only to the durable boundary (retire_pos), not the live
	 * tail.  committed_count is the ring-step count at the same capture
	 * instant: a racing sync that captured a narrower range before the
	 * checkpoint and finishes its commit afterwards must not "advance"
	 * log_end past the checkpoint's (older) boundary; its records stay
	 * live and are committed by the next sync that captures past them. */
	j->committed_count = retire_count;

	/* Persist the updated superblock so free counts are not stale. */
	return briefs_journal_sync_superblock(j);
}

/*
 * journal_metadata_barrier_unlocked - drop write_lock, write back the
 * journal-owned metadata (and, when @sync_alloc, the allocator bitmaps),
 * then re-acquire write_lock.
 *
 * briefs_journal_flush_owned() writes each tracked block back per-buffer
 * (loop-free, quiesce-on-EIO) instead of the coarse looping sync_blockdev()
 * -- the targeted flush the old comment asked for, and the generic/475 fix:
 * a deferred-dirty buffer that hits a write error is quiesced once rather
 * than re-submitted and redirtied forever (umount hang).  It runs in two
 * passes (mark+unpin all, then sb_bread+sync+quiesce each) so the Phase-2
 * pin is dropped before the sync wait -- the Phase-2 delta that hangs
 * generic/676 under the full-suite loaded-cache condition (holding the pin
 * across the sync wait keeps the owned batch unreclaimable and
 * pdflush-ineligible for the whole wait).
 *
 * @sync_alloc additionally persists the allocator bitmaps while write_lock
 * is still released: briefs_alloc_sync() takes alloc->lock, and taking it
 * under write_lock is the AB-BA deadlock (LOCK ORDER FIX).  The bitmaps need
 * an explicit sync because briefs_alloc_sync() is the ONLY path that marks
 * the bitmap buffer_heads dirty -- the alloc/free hot paths mutate only the
 * in-memory l0/l1/l2 arrays -- so neither the owned-walk nor sync_blockdev()
 * reaches them.  Without it, a back-pressure checkpoint mid-burst advances
 * log_start past the JRN_TRIE_ALLOC/JRN_INODE_ALLOC records that recorded the
 * just-allocated blocks while the on-disk bitmap still fails to mark those
 * blocks allocated.  A crash then leaves a correct on-disk trie/inode state
 * beside a stale bitmap; journal replay rebuilds the allocator from that
 * stale bitmap plus the now-short live record range, treats the
 * checkpointed-away-but-still-in-use blocks as FREE, hands one out to a
 * replayed allocation, and briefs_trie_page_init() ZEROES an in-use trie page
 * -> mass directory-entry loss (generic/040/041 hardlink storm; same family
 * as the 547 #2 freed-trie-page-reuse path).
 *
 * Returns with write_lock held on every path.  A caller that is discarding
 * journal records must not proceed on failure: the metadata those records
 * reference is not durable.
 */
static int journal_metadata_barrier_unlocked(struct briefs_journal *j,
					     bool sync_alloc)
{
	struct briefs_sb_info *bsi;
	int ret;

	mutex_unlock(&j->write_lock);

	ret = briefs_journal_flush_owned(j);
	if (ret)
		goto out;

	if (!sync_alloc)
		goto out;

	bsi = j->vfs_sb->s_fs_info;
	if (bsi) {
		ret = briefs_alloc_sync(&bsi->alloc);
		if (ret)
			goto out;
		ret = briefs_alloc_sync(&bsi->inode_alloc);
	}

out:
	mutex_lock(&j->write_lock);
	return ret;
}

/*
 * Write a checkpoint
 */
static int __briefs_journal_checkpoint_locked(struct briefs_journal *j) {
	u64 retire_pos, retire_count;
	int ret = 0;

	if (!j) return -EINVAL;

	/*
	 * Re-entrancy guard (generic/269, generic/273).  in_checkpoint is
	 * journal state set here at entry and cleared on every exit, so every
	 * re-entrant path sees it: the sync-entry and sync-tail back-pressure
	 * spawns skip while it is set, and briefs_journal_ring_room_locked()
	 * waits for the in-flight checkpoint instead of spawning another one.
	 * The 269-era fix guarded only the two sync spawn sites; the generic/320
	 * wait loop added a third spawn inside ring_room outside the guard, and
	 * the old retire-after-sync flow relied on it -- under generic/273's
	 * 200-thread refill every nesting level re-spawned instead of
	 * unwinding and the recursion blew the kernel stack (2026-10-13
	 * full-gate freeze).  A re-entrant arrival must not spawn anything:
	 * the in-flight checkpoint retires the same records, so 0 is the
	 * truthful result.
	 */
	if (j->in_checkpoint) {
		pr_warn_once("briefs: nested checkpoint suppressed (in-flight checkpoint retires the same records)\n");
		return 0;
	}
	j->in_checkpoint = true;

	briefs_stat_inc(briefs_sb(j->vfs_sb), journal_checkpoints);

	/*
	 * Flush all dirty metadata buffers to disk BEFORE discarding the journal
	 * records that reference them: the records in [journal_log_start,
	 * retire_pos) are about to be discarded by setting log_start = log_end =
	 * retire_pos below.  briefs_write_inode() only briefs_mark_buffer_dirty()s
	 * the inode block -- it does NOT sync it, but the dirty block is now in
	 * the journal-owned set the barrier writes back.  The barrier also syncs
	 * the allocator bitmaps and releases write_lock across the wait so other
	 * threads can append records.
	 */
	ret = journal_metadata_barrier_unlocked(j, true);
	if (ret)
		goto out;

	/*
	 * Retire boundary: captured here, AFTER the write_lock-release
	 * window, from j->synced_pos -- the last journal-block boundary
	 * every prior sync forced durably (each of those syncs also flushed
	 * the owned metadata buffers its records reference before advancing
	 * it).  Capturing after the window matters: a concurrent sync may
	 * have committed and advanced synced_pos while write_lock was
	 * released above, and retiring to an entry-time boundary would
	 * regress journal_log_end below durable, discoverable records.
	 * It is deliberately NOT the live j->write_pos: records appended by
	 * concurrent writers during the window (their blocks unforced, their
	 * pinned buffers possibly attached after the drain) would be
	 * retired without being durable (generic/455).  They stay live and
	 * replayable, committed by the next sync and retired by the next
	 * checkpoint.
	 *
	 * Retire BEFORE the pending-records sync, not after it
	 * (generic/273).  The old flow re-synced the window's records here
	 * to extend the boundary over them, then retired last.  The sync
	 * must append records -- drained pending snapshots, flushed blocks
	 * -- to the ring, but a wrapped-full ring's only source of room is
	 * this retire, and the retire itself needs no room: the checkpoint
	 * record goes to the reserved j->checkpoint_block, never through
	 * the ring.  Retiring last made the re-sync ask ring_room for room
	 * mid-checkpoint, whose nested spawn recursed checkpoint -> sync ->
	 * write_record -> ring_room -> checkpoint once per lap-refill
	 * under generic/273's 200-thread cp until the kernel stack guard
	 * page (the 2026-10-13 full-gate freeze).  Retiring first frees
	 * the lap; the sync below then appends into it, and whatever it
	 * appends stays beyond the boundary for the next checkpoint.
	 */
	retire_pos = j->synced_pos;
	retire_count = j->write_count;

	ret = briefs_journal_retire_locked(j, retire_pos, retire_count);
	if (ret)
		goto out;

	/*
	 * Flush any pending records and commit them into the freed ring.
	 * They stay live beyond the retire boundary until the next
	 * checkpoint retires past them.  checkpoint must be false here: the
	 * periodic tail spawn fires on j->dirty state this checkpoint has
	 * not yet settled, and a nested spawn would be suppressed by the
	 * entry guard anyway.
	 */
	if (j->dirty) {
		ret = __briefs_journal_sync_locked(j, false);
		if (ret)
			goto out;
	}

	j->records_since_checkpoint = 0;
out:
	j->in_checkpoint = false;
	return ret;
}

/*
 * Public entry: take j->write_lock around the checkpoint.  Callers that
 * already hold the lock (the back-pressure path in write_record, the periodic
 * checkpoint in sync) call __briefs_journal_checkpoint_locked() directly.
 */
int briefs_journal_checkpoint(struct briefs_journal *j) {
	int ret;
	if (!j) return -EINVAL;
	mutex_lock(&j->write_lock);
	ret = __briefs_journal_checkpoint_locked(j);
	mutex_unlock(&j->write_lock);
	return ret;
}

/*
 * briefs_journal_is_clean - true when the persisted journal window is
 * empty (journal_log_start == journal_log_end): the next mount replays
 * nothing.  The in-memory sb mirrors disk here because every retire and
 * every commit point persists the superblock before returning.
 *
 * One checkpoint call does NOT guarantee this even on a quiesced fs:
 * the generic/273 reorder runs the checkpoint's pending-records sync
 * AFTER its retire, so records that arrive late (evict-time inode
 * writeback after sync_fs) are committed one block PAST the retire.
 * Mid-load that is normal -- live records are retired by the next
 * checkpoint -- but a terminal consumer (put_super) must re-checkpoint
 * until clean, or the unmount leaves un-replayed records behind
 * (generic/052, the 029/030/032 replay-clobber family).
 */
bool briefs_journal_is_clean(struct briefs_journal *j)
{
	if (!j || !j->sb)
		return true;
	return le64_to_cpu(j->sb->journal_log_start) ==
	       le64_to_cpu(j->sb->journal_log_end);
}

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
		int pret = briefs_persist_disk_inode(sb, parent_ino, &binfo->disk_inode, false);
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
 * briefs_journal_sync_superblock - persist the in-memory superblock fields
 * back to the on-disk superblock buffer.  Called after journal replay so a
 * second crash does not force redundant replay.
 */
int briefs_journal_sync_superblock(struct briefs_journal *j)
{
	struct super_block *vfs_sb = j->vfs_sb;
	struct buffer_head *bh;
	struct briefs_superblock *disk_sb;
	int err;

	if (!vfs_sb)
		return -EINVAL;

	bh = sb_bread(vfs_sb, 0);
	if (!bh)
		return -EIO;

	disk_sb = (struct briefs_superblock *)bh->b_data;

	/*
	 * Refresh the free counts from the authoritative in-memory allocators
	 * before persisting.  The superblock's free_data_blocks / free_inodes are
	 * otherwise only refreshed inside briefs_journal_checkpoint() (and at the
	 * end of replay).  But on a clean unmount the VFS calls sync_fs() ->
	 * briefs_journal_sync() first, which clears j->dirty *without* writing a
	 * checkpoint whenever fewer than JRN_CHECKPOINT_INTERVAL records have
	 * accumulated; put_super() then sees a clean journal, skips its
	 * checkpoint, and calls us directly -- so without this refresh the
	 * on-disk superblock free counts would stay stale (whatever the last
	 * checkpoint wrote) while briefs_alloc_sync() writes the correct bitmap,
	 * and fsck would flag a free-count mismatch.  Refreshing here on every
	 * persist keeps the superblock consistent with the bitmap.  This mirrors
	 * the refresh already done in briefs_journal_replay() and checkpoint().
	 */
	journal_refresh_free_counts(j);

	disk_sb->checkpoint_seq = j->sb->checkpoint_seq;
	disk_sb->journal_log_start = j->sb->journal_log_start;
	disk_sb->journal_log_end = j->sb->journal_log_end;
	disk_sb->free_data_blocks = j->sb->free_data_blocks;
	disk_sb->free_inodes = j->sb->free_inodes;

	err = briefs_sync_write_buffer(bh, vfs_sb, "superblock sync");
	brelse(bh);
	return err;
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
				  u64 xattr_offset)
{
	struct briefs_replay_xattr_final *e = replay_xattr_final_insert(j, ino);

	if (!e)
		return -ENOMEM;
	e->xattr_offset = xattr_offset;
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
 * (last-wins, NULL included -- an emptied directory pins NULL, and its
 * earlier roots are stale).  briefs_trie_create_root() adopts the pinned
 * page when the re-derivation rebuilds an empty trie (see
 * replay_pin_map in briefs_journal.h).
 */
static int replay_pin_set(struct briefs_journal *j, u64 ino, u64 root_ref)
{
	struct briefs_replay_pin *e = replay_pin_map_insert(j, ino);

	if (!e)
		return -ENOMEM;
	e->root_ref = root_ref;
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
 * The block is restored ONLY when the owning inode's final xattr_offset (from
 * the pass-1 last-JRN_INODE_FULL map) still equals phys_block.  A freed xattr
 * block has a later JRN_INODE_FULL clearing xattr_offset to 0 (and a
 * JRN_EXTENT_FREE that frees it in pass-1); if it was then reused for another
 * inode's data, replaying the stale content here would clobber that data --
 * the generic/547 deferred-free/reuse family (file data blocks carry no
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
 * Pass-1 records the inode's xattr_offset (last-wins) so pass-2's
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

	replay_xattr_final_set(bsi->journal, ino, xo);
	/*
	 * Collect the snapshot's dir_trie_root so the pass boundary can mark its
	 * trie's blocks as off-limits for pool reuse (see replay_trie_excluded).
	 * Dedup by root ref: drain batches repeat a directory's snapshot many
	 * times over a window.
	 */
	ret = replay_trie_root_add(bsi->journal, le64_to_cpu(di->dir_trie_root));
	/*
	 * The pin map is last-wins per ino and records NULL finals too: an
	 * emptied directory pins NULL, and adopting its earlier root would aim
	 * the rebuilt trie at a stale page.
	 */
	if (!ret)
		ret = replay_pin_set(bsi->journal, ino,
				     le64_to_cpu(di->dir_trie_root));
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
	 * 392 evidence pass: per-block, unconditional.  block_seq must increase
	 * monotonically around the window; a stale (previous-lap) block breaks
	 * the sequence.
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

/*
 * Log a newly allocated inode.
 */
int briefs_journal_inode_alloc(struct briefs_journal *j, u64 ino,
				umode_t mode, u32 nlink)
{
	struct jrn_inode_alloc rec;

	if (!j)
		return 0;

	memset(&rec, 0, sizeof(rec));
	rec.ino = cpu_to_le64(ino);
	rec.mode = cpu_to_le32(mode & 07777);
	rec.nlink = cpu_to_le32(nlink);

	return briefs_journal_write_record(j, JRN_INODE_ALLOC, &rec, sizeof(rec));
}

/*
 * Log freeing of an inode.
 */
int briefs_journal_inode_free(struct briefs_journal *j, u64 ino)
{
	struct jrn_inode_free rec;

	if (!j)
		return 0;

	memset(&rec, 0, sizeof(rec));
	rec.ino = cpu_to_le64(ino);

	return briefs_journal_write_record(j, JRN_INODE_FREE, &rec, sizeof(rec));
}

/*
 * Log a directory entry change
 */
int briefs_journal_dir_update(struct briefs_journal *j, u64 parent_ino, u64 child_ino,
                              const char *name, size_t name_len, u8 op, u8 ftype)
{
	struct jrn_dir_update rec;

	if (!j || !name || name_len == 0 || name_len > 255)
		return -EINVAL;

	if (op > 1)
		return -EINVAL;


	memset(&rec, 0, sizeof(rec));
	rec.parent_ino = cpu_to_le64(parent_ino);
	rec.child_ino = cpu_to_le64(child_ino);
	rec.name_len = cpu_to_le32((u32)name_len);
	memcpy(rec.name, name, name_len);
	rec.op = op;
	rec.ftype = ftype;

	return briefs_journal_write_record(j, JRN_DIR_UPDATE, &rec, sizeof(rec));
}

/*
 * Log an extent allocation or extent append.
 * ino: the inode the extent belongs to
 * offset: logical block offset in the file
 * phys_start: starting physical block (absolute)
 * length: number of blocks
 * extent_index: which inline extent slot this affects, or -1 for chain
 */
int briefs_journal_extent_alloc(struct briefs_journal *j, u64 ino,
				 u64 offset, u64 phys_start,
				 u64 length, int extent_index)
{
	struct jrn_extent_alloc rec;

	if (!j) return 0; /* journal not active */

	memset(&rec, 0, sizeof(rec));
	rec.ino = cpu_to_le64(ino);
	rec.offset = cpu_to_le64(offset);
	rec.length = cpu_to_le64(length);
	rec.phys_start = cpu_to_le64(phys_start);
	rec.extent_index = cpu_to_le32((u32)extent_index);

	return briefs_journal_write_record(j, JRN_EXTENT_ALLOC, &rec, sizeof(rec));
}

/*
 * Log an extent free (block removal).
 */
int briefs_journal_extent_free(struct briefs_journal *j, u64 ino,
			       u64 offset, u64 phys_start, u64 length)
{
	struct jrn_extent_free rec;

	if (!j) return 0;

	memset(&rec, 0, sizeof(rec));
	rec.ino = cpu_to_le64(ino);
	rec.offset = cpu_to_le64(offset);
	rec.phys_start = cpu_to_le64(phys_start);
	rec.length = cpu_to_le64(length);

	return briefs_journal_write_record(j, JRN_EXTENT_FREE, &rec, sizeof(rec));
}

/*
 * Log an inode metadata update (mode, nlink, size, timestamps).
 * Reads the current state from binfo->disk_inode and writes a
 * JRN_INODE_UPDATE record.  Safe to call with NULL journal (no-op).
 */
int briefs_journal_inode_update(struct briefs_journal *j,
				 struct inode *inode)
{
	struct jrn_inode_update rec;
	struct briefs_inode_info *binfo;

	if (!j) return 0;

	binfo = briefs_i(inode);

	memset(&rec, 0, sizeof(rec));
	rec.ino = cpu_to_le64(inode->i_ino);
	rec.mode = cpu_to_le32(inode->i_mode);
	rec.nlink = cpu_to_le32(inode->i_nlink);
	rec.uid = cpu_to_le32(from_kuid(&init_user_ns, inode->i_uid));
	rec.gid = cpu_to_le32(from_kgid(&init_user_ns, inode->i_gid));
	rec.size = cpu_to_le64(inode->i_size);
	rec.atime_sec = cpu_to_le64(inode->i_atime_sec);
	rec.atime_nsec = cpu_to_le64(inode->i_atime_nsec);
	rec.mtime_sec = cpu_to_le64(inode->i_mtime_sec);
	rec.mtime_nsec = cpu_to_le64(inode->i_mtime_nsec);
	rec.ctime_sec = cpu_to_le64(inode->i_ctime_sec);
	rec.ctime_nsec = cpu_to_le64(inode->i_ctime_nsec);
	rec.flags = cpu_to_le32(le32_to_cpu(binfo->disk_inode.flags));
	rec.generation = cpu_to_le64(binfo->disk_inode.generation);

	return briefs_journal_write_record(j, JRN_INODE_UPDATE, &rec, sizeof(rec));
}

/*
 * Cleanup journal
 */
void briefs_journal_cleanup(struct briefs_journal *j) {
	struct briefs_owned_block *ob;
	struct hlist_node *tmp;
	int bkt;

	if (!j) return;

	/* Free any tracked pinned blocks left behind (e.g. error-path unmount
	 * that never reached a flush_owned).  Drop the get_bh pin taken at track
	 * time before reclaiming the entry, or the buffer_head refcount leaks.
	 * The buffers themselves stay in the page cache; only the pins and the
	 * tracking entries are reclaimed.
	 */
	spin_lock(&j->owned_lock);
	hash_for_each_safe(j->owned_blocks, bkt, tmp, ob, node) {
		hash_del(&ob->node);
		if (ob->bh)
			brelse(ob->bh);
		kfree(ob);
	}
	spin_unlock(&j->owned_lock);

	kfree(j->cur_block);
	j->cur_block = NULL;
	j->cur_hdr = NULL;

	mutex_destroy(&j->write_lock);
	mutex_destroy(&j->flush_lock);
	mutex_destroy(&j->flush_order_lock);
	memset(j, 0, sizeof(*j));
}

/*
 * journal_force_blocks_wait_unlocked - durably write the captured journal
 * range, dropping write_lock across the wait.
 *
 * Returns with write_lock held on every path.  -EIO means a block could not
 * be read or written; the caller must then leave synced_pos and the commit
 * point where they are.
 */
static int journal_force_blocks_wait_unlocked(struct briefs_journal *j,
					      u64 sync_start, u64 sync_end)
{
	struct briefs_meta_batch mb;
	u64 pos;
	bool io_err = false;

	mutex_unlock(&j->write_lock);

	briefs_meta_batch_init(&mb, j->vfs_sb, "journal sync block");
	for (pos = sync_start; ; pos = briefs_journal_next_block(j, pos)) {
		struct buffer_head *bh = sb_bread(j->vfs_sb, pos);

		if (!bh) {
			/*
			 * A failed read leaves the block's dirty buffer
			 * unwritten; treat it like a write failure so neither
			 * synced_pos nor the commit point advances past it.
			 */
			pr_err("briefs: journal block read failed at block=%llu during sync\n",
			       pos);
			io_err = true;
			break;
		}
		briefs_meta_batch_add(&mb, bh);
		if (pos == sync_end)
			break;
	}
	if (briefs_meta_batch_wait(&mb))
		io_err = true;

	mutex_lock(&j->write_lock);
	return io_err ? -EIO : 0;
}

/*
 * journal_commit_tail_locked - advance the durable journal tail to this
 * sync's own boundary.
 *
 * Only our own boundary (own_next), never the racing j->write_pos: blocks
 * flushed past our sync_end by a concurrent
 * briefs_journal_flush_cur_block_locked() have not been forced by any sync
 * yet, so committing to the current write_pos would make their records
 * discoverable while their blocks are still only in the buffer cache.  The
 * own_count vs committed_count comparison keeps the commit from moving
 * backwards when a wider concurrent sync has already committed past us (ring
 * block numbers are not orderable).  Replay is idempotent, so the caller's
 * metadata flush may safely run after this commit: a crash in between replays
 * the now-durable records and re-derives the on-disk state.
 *
 * own_next == journal_log_start is the transient inside a checkpoint's
 * internal sync (the back-pressure entry fires the checkpoint pre-advance
 * precisely so this is the only shape that reaches the commit point there):
 * the sync wrote and advanced onto the oldest live block, and committing
 * log_end = own_next would persist an EMPTY window -- clobbering the
 * discoverable tail of the previous lap if we crashed between this superblock
 * write and the retire moments later.  The retire's own superblock persist is
 * the authoritative one: it first flushes all owned metadata and the allocator
 * bitmaps (making the just-written block's records unnecessary), then sets
 * log_start = log_end = write_pos.  Skip the commit here so only the retire
 * ever moves the tail across a lap boundary.
 */
static int journal_commit_tail_locked(struct briefs_journal *j, u64 own_next,
				      u64 own_count)
{
	int ret;

	if (own_count <= j->committed_count ||
	    own_next == le64_to_cpu(j->sb->journal_log_start))
		return 0;

	j->sb->journal_log_end = cpu_to_le64(own_next);
	ret = briefs_journal_sync_superblock(j);
	if (ret) {
		pr_err("briefs: failed to persist journal tail after sync: %d\n", ret);
		return ret;
	}
	j->committed_count = own_count;
	return 0;
}

/*
 * journal_post_sync_checkpoints_locked - checkpoint after a completed sync
 * if the periodic threshold or ring back-pressure calls for one.
 *
 * Both checkpoints are best-effort: the records this sync wrote are already
 * durable, so a failure is logged and the sync still succeeds.
 */
static void journal_post_sync_checkpoints_locked(struct briefs_journal *j,
						 bool checkpoint)
{
	int ret;

	/*
	 * Periodic checkpoint: if we've accumulated enough records since
	 * the last checkpoint, flush one now.  This prevents the journal
	 * from growing unbounded between unmounts and limits replay time.
	 */
	if (checkpoint && j->records_since_checkpoint >= JRN_CHECKPOINT_INTERVAL) {
		ret = __briefs_journal_checkpoint_locked(j);
		if (ret)
			pr_warn("briefs: periodic checkpoint failed: %d\n", ret);
	}

	/*
	 * Back-pressure: if the next block to write would catch up to the
	 * oldest uncheckpointed block, force a checkpoint now to retire the
	 * tail before it is overwritten.  This protects records whose
	 * on-disk metadata has not yet been checkpointed (directory creates
	 * under a stream of O_SYNC writes -- generic/737).
	 */
	if (!j->in_checkpoint &&
	    briefs_journal_next_block(j, j->write_pos) ==
	    le64_to_cpu(j->sb->journal_log_start)) {
		pr_debug("briefs: journal ring full, back-pressure checkpoint at write_pos=%llu\n",
			 j->write_pos);
		ret = __briefs_journal_checkpoint_locked(j);
		if (ret)
			pr_warn("briefs: back-pressure checkpoint failed: %d\n", ret);
	}
}

/*
 * Sync dirty journal block to disk
 * Flushes the current block, advances write_pos.
 *
 * @checkpoint: when true, a periodic checkpoint may be emitted after the
 * sync; when false (shutdown LOGFLUSH path), the journal tail is advanced but
 * log_start is left untouched so replay still runs on the next mount.
 */
/*
 * __briefs_journal_sync_locked - flush dirty journal records to disk.
 *
 * Called under j->write_lock.  @checkpoint controls whether a periodic
 * checkpoint may be triggered after the sync.
 *
 * Ordering: the journal blocks in the sync range are durable-written BEFORE
 * the commit point (journal_log_end) is persisted, and the commit advances
 * only to this sync's own boundary (own_next) -- never to the racing
 * j->write_pos, which concurrent record appends may have pushed past
 * flush-on-full blocks that no sync has forced yet.  This guarantees the
 * crash-consistency contract a committed record implies: everything
 * journal_log_end makes discoverable to replay is already on disk
 * (generic/455).  Both the block force and the metadata flush run OUTSIDE
 * j->write_lock so other threads can write journal records concurrently.
 * This is safe because journal replay is idempotent: a crash after the commit
 * point but before the metadata flush lets the next mount replay the records
 * and re-derive the correct on-disk state (briefs_trie_insert tolerates
 * -EEXIST, replay_inode_full overwrites, *_alloc set bitmap bits).
 */
static int __briefs_journal_sync_locked(struct briefs_journal *j, bool checkpoint) {
	u64 sync_start, sync_end, own_next;
	u64 own_count;
	int ret;

	if (!j)
		return 0;

	/*
	 * Phase 3a queue drain (BEFORE the dirty check -- flushing pendings
	 * dirties the journal).  Metadata ops journal their immediate records
	 * (extent alloc/free, xattr data) as they go and defer only the
	 * JRN_INODE_FULL snapshot to the pending queue, so the ring can hold
	 * a committed window of immediate records whose snapshot is still
	 * queued: replay would rebuild that inode from stale pre-op state and
	 * resurrect freed xattr chains (the generic/066 family).  Draining
	 * here means EVERY commit -- the sync's own as well as any back-
	 * pressure checkpoint's internal one -- covers the snapshots of every
	 * op whose records it covers.  Skipped during replay (no producers).
	 * Reentrancy is safe: entries are unlinked as they are copied, so a
	 * checkpoint fired from inside a drain's record write re-drains only
	 * whatever producers queued in the meantime, never the batch in
	 * flight.
	 */
	if (!j->in_replay) {
		ret = __briefs_journal_flush_pending_locked(j);
		if (ret)
			return ret;
	}

	if (!j->dirty)
		return 0;

	/*
	 * Back-pressure: a long stream of fsyncs can advance write_pos around
	 * the ring while journal_log_start stays fixed.  If the current block
	 * we are about to write is also the oldest uncheckpointed block, or
	 * this sync's advance would land on it, force a checkpoint first to
	 * retire it; otherwise this sync would overwrite live records before
	 * they were checkpointed away.
	 *
	 * journal_log_start == journal_log_end (in-memory superblock fields)
	 * holds iff the replay window is EMPTY: a checkpoint retire sets both
	 * equal, sync commit points move only log_end, and replay cleanup
	 * sets log_start = log_end.  A genuinely wrapped-full ring always has
	 * a committed window, so the inequality tells empty from full without
	 * having to order raw ring positions.  Without it, every fsync after
	 * a checkpoint re-trips this test (retire leaves write_pos exactly on
	 * log_start with an empty window) and pays a whole-filesystem
	 * checkpoint per fsync.
	 *
	 * The nxt disjunct fires pre-advance: this sync's write_pos may sit on
	 * the block BEFORE journal_log_start, either because fresh mkfs aligns
	 * log_start on the journal start (so the previous position is the
	 * checkpoint block, which both advance paths skip past and write_pos
	 * can therefore never equal log_start from below), or because a
	 * writer-side flush_cur_block advance landed there.  If the sync then
	 * advanced and committed, it would persist log_end = own_next =
	 * log_start -- an EMPTY window overwriting the tail of the previous
	 * lap's live records, which replay would then silently skip.  Firing
	 * the checkpoint here instead lets its internal sync do that final
	 * write+advance as a transient that the retire heals in the same
	 * call (flush_owned, allocator sync, then log_start = log_end).
	 */
	if (!j->in_checkpoint && briefs_journal_needs_room_locked(j)) {
		pr_debug("briefs: journal ring full at sync start, back-pressure checkpoint at write_pos=%llu\n",
			 j->write_pos);
		ret = __briefs_journal_checkpoint_locked(j);
		if (ret)
			return ret;
		if (!j->dirty)
			return 0;
	}

	/*
	 * Capture the range of journal blocks to sync BEFORE advancing
	 * write_pos.  These are the blocks we must durably flush.
	 */
	sync_start = j->synced_pos;
	sync_end = j->write_pos;

	/* Write current block to disk */
	ret = briefs_journal_write_block(j, j->write_pos, j->cur_block);
	if (ret) {
		pr_err("briefs: journal sync failed (err=%d)\n", ret);
		return ret;
	}

	/* Advance write position, skipping the reserved checkpoint block. */
	journal_advance_write_pos_locked(j);

	/* The first journal block this sync has NOT taken responsibility for.
	 * Everything below own_next is either inside the range we are about to
	 * force ([sync_start..sync_end]) or was forced by an earlier sync whose
	 * heuristic already ran.  It MUST be captured here, under write_lock --
	 * by the time the force finishes, racing record appends may have filled
	 * whole further blocks via briefs_journal_flush_cur_block_locked()
	 * (mark-dirty only) and pushed j->write_pos past them; those blocks
	 * belong to whichever sync next captures them in its range, not to us.
	 * own_count is the monotonic ring-step count at that same instant, used
	 * below to keep the commit point from ever moving backwards on the
	 * wrap-around ring (raw block numbers cannot be compared directly). */
	own_next = j->write_pos;
	own_count = j->write_count;

	/* Reset for next block. */
	journal_begin_block_locked(j, true);

	/*
	 * Durable-write the journal blocks BEFORE the commit point.  The commit
	 * (superblock journal_log_end) is what makes a record discoverable to
	 * replay, so it must never reach disk ahead of the blocks it commits:
	 * a crash -- or, under concurrent fsyncs, a dm-log-writes mark cut by
	 * another process -- between the superblock write and the block writes
	 * would leave replay walking a live range whose tail blocks were never
	 * written (generic/455).  The force range was captured above and is
	 * stable: no other thread modifies already-written journal blocks.
	 * Release j->write_lock for the wait so other threads can append
	 * records while we wait for I/O.
	 */
	ret = journal_force_blocks_wait_unlocked(j, sync_start, sync_end);
	if (ret)
		return ret;

	ret = journal_commit_tail_locked(j, own_next, own_count);
	if (ret)
		return ret;

	/*
	 * Flush the dirty metadata buffers (inode blocks, trie pages, btree
	 * nodes) these records reference while write_lock is released, so other
	 * threads can append journal records during the wait.
	 */
	ret = journal_metadata_barrier_unlocked(j, false);
	if (ret) {
		pr_err("briefs: fsync metadata buffer write-out failed: %d\n", ret);
		return ret;
	}

	/*
	 * Advance synced_pos to the first block this sync did NOT force.
	 * Only own_next, never the racing j->write_pos: blocks flushed by a
	 * concurrent briefs_journal_flush_cur_block_locked() past our sync_end
	 * are still unclaimed -- no sync has captured them in a force range
	 * yet -- so skipping to write_pos would let the next sync start
	 * forcing past them and they would never reach disk (generic/455).
	 * The condition keeps the "don't move backwards" property: only a
	 * sync whose range started where synced_pos still stands may claim.
	 */
	if (j->synced_pos == sync_start ||
	    briefs_journal_next_block(j, j->synced_pos) == sync_start)
		j->synced_pos = own_next;

	pr_debug("briefs: journal synced, write_pos=%llu\n", j->write_pos);

	journal_post_sync_checkpoints_locked(j, checkpoint);

	return 0;
}

/*
 * Public entry: take j->write_lock around the sync.  Callers that already
 * hold the lock (the flush inside checkpoint, the fsync/sync_fs paths are the
 * public ones that go through here) call __briefs_journal_sync_locked()
 * directly.  The fsync(2) path (briefs_file.c) and sync_fs(2)/umount path
 * (briefs_super.c) arrive here without any other BrieFS lock held.
 *
 * Phase 3a: Before syncing, flush all pending inode snapshots to ensure
 * deferred JRN_INODE_FULL records are written.
 */
int briefs_journal_sync(struct briefs_journal *j) {
	int ret;
	if (!j) return 0;

	/* Phase 3a: Flush all pending inode snapshots before syncing journal.
	 * This is a no-op for now since we flush per-inode in briefs_inode_sync().
	 * A future implementation would maintain a list of inodes with pending
	 * snapshots and flush them all here. */

	mutex_lock(&j->write_lock);
	ret = __briefs_journal_sync_locked(j, true);
	mutex_unlock(&j->write_lock);
	return ret;
}

/*
 * Public entry: flush pending journal records to disk without checkpointing.
 * Used by the shutdown ioctl's LOGFLUSH path so that replay still runs on the
 * next mount (log_start < log_end) while all pending records are durable.
 */
int briefs_journal_sync_no_checkpoint(struct briefs_journal *j)
{
	int ret;
	if (!j) return 0;
	mutex_lock(&j->write_lock);
	ret = __briefs_journal_sync_locked(j, false);
	mutex_unlock(&j->write_lock);
	return ret;
}

/*
 * Log allocation of a packed directory-trie page.
 */
int briefs_journal_trie_alloc(struct briefs_journal *j, u64 abs_block)
{
	struct jrn_trie_alloc rec;

	if (!j)
		return 0;

	memset(&rec, 0, sizeof(rec));
	rec.block = cpu_to_le64(abs_block);
	rec.op = cpu_to_le32(0);

	return briefs_journal_write_record(j, JRN_TRIE_ALLOC, &rec, sizeof(rec));
}

/*
 * Log freeing of a packed directory-trie page.
 */
int briefs_journal_trie_free(struct briefs_journal *j, u64 abs_block)
{
	struct jrn_trie_alloc rec;

	if (!j)
		return 0;

	memset(&rec, 0, sizeof(rec));
	rec.block = cpu_to_le64(abs_block);
	rec.op = cpu_to_le32(1);

	return briefs_journal_write_record(j, JRN_TRIE_ALLOC, &rec, sizeof(rec));
}

/*
 * Log a complete 512-byte on-disk inode snapshot.
 *
 * Phase 3a (per-inode journal batching): Instead of immediately writing the
 * snapshot to the journal, we copy it to binfo->pending_journal_snapshot,
 * set has_pending_journal_snapshot = true and queue the inode on the
 * journal's pending_snapshots list. The actual journal write happens at the
 * next journal sync entry (which drains the whole queue), at
 * briefs_flush_inode_pending_journal_snapshot() (O_SYNC/DIRSYNC path, evict)
 * or at briefs_journal_sync() for fsync/syncfs. This coalesces multiple
 * JRN_INODE_FULL records for the same inode into a single journal write.
 */
int briefs_journal_inode_full(struct briefs_journal *j, struct inode *inode,
                              const struct briefs_disk_inode *di)
{
	struct briefs_inode_info *binfo = briefs_i(inode);

	if (!j)
		return 0;

	/*
	 * Never journal during replay: the ring is being read, and queueing
	 * an inode whose eviction may still happen inside replay would leave
	 * a dangling pending_snapshots node behind (the evict-path flush is
	 * itself replay-guarded), which the first post-replay sync drain
	 * would trip over. The old pre-queue code memcpy'd into the slot
	 * here harmlessly; a clean no-op is strictly safer. Replay constructs
	 * the on-disk state itself -- there is no snapshot to defer.
	 */
	if (j->in_replay)
		return 0;

	/*
	 * Make every B-tree index block the snapshot references durable before
	 * writing the JRN_INODE_FULL record (#3 ordered commit). The snapshot
	 * restores extent_inline_base + counts + flag, but NOT index-block
	 * contents, so a crash before this drain could leave the snapshot
	 * pointing at a stale/pre-modification index block.
	 *
	 * P1 dirty-node tracking: drain the per-inode set of tree blocks
	 * dirtied since the last drain instead of walking the whole tree (the
	 * old recursive briefs_btree_drain -- O(E) sb_breads per snapshot, so
	 * O(E^2) over a per-record-fsync file creation). Every node the
	 * snapshot references was btree_commit_node()'d (and thus tracked)
	 * before the inode fields pointing at it were published under
	 * extent_seq, so the tracked set is a superset of what the snapshot
	 * can reference; an empty set means nothing was dirtied since the
	 * last drain or since the inode was loaded from disk -- both imply
	 * every referenced node is already durable. Inline-only inodes and
	 * directories never accumulate entries, so the old InodeFlagIndexed
	 * guards are unnecessary. Degraded tracking (xa_store failure) falls
	 * back to the full walk inside briefs_btree_drain_dirty().
	 */
	{
		int err = briefs_btree_drain_dirty(binfo, j->vfs_sb);

		if (err)
			return err;
	}

	/*
	 * Phase 3a: Defer the journal write by storing the snapshot in the
	 * per-inode pending slot and queueing the inode on the journal's
	 * pending_snapshots list. The actual write happens at the next
	 * journal sync entry (which drains the whole queue -- see the
	 * pending_snapshots comment in struct briefs_journal), at
	 * O_SYNC/DIRSYNC inode sync, or at evict. Re-queueing an already
	 * queued inode just overwrites the slot: the latest snapshot wins.
	 */
	spin_lock(&j->pending_snap_lock);
	memcpy(&binfo->pending_journal_snapshot, di,
	       sizeof(struct briefs_disk_inode));
	binfo->has_pending_journal_snapshot = true;
	if (list_empty(&binfo->pending_snap_list)) {
		list_add_tail(&binfo->pending_snap_list,
			      &j->pending_snapshots);
		j->pending_snap_count++;
	}
	spin_unlock(&j->pending_snap_lock);

	return 0;
}

/*
 * Flush a specific inode's pending journal snapshot.
 * Called from briefs_inode_sync (the IS_SYNC/IS_DIRSYNC write path) and at
 * evict (so an inode leaving cache never leaves a stale snapshot behind).
 *
 * The dequeue runs under pending_snap_lock so it cannot race the sync-entry
 * flush or briefs_free_inode; the inode cannot be freed underneath us because
 * free_inode serializes on the same lock. The record write happens after the
 * lock is dropped, from the local copy, so no inode pointer survives into
 * the sleeping write.
 *
 * LOCKING FIX: this used to call __briefs_journal_write_record_locked()
 * directly, but its caller (briefs_inode_sync, the IS_SYNC/IS_DIRSYNC
 * write path) does NOT hold j->write_lock -- the "_locked" contract is
 * that the caller holds it (every other caller goes through
 * briefs_journal_write_record, the serialized public entry).  Take the
 * public entry here so O_SYNC metadata writes cannot interleave with a
 * concurrent journal writer (the 011 livelock family).  Also tolerate a
 * NULL journal (journaless mount): there is nothing to flush, and the
 * old code returned -EINVAL up the O_SYNC write path.
 */
int briefs_flush_inode_pending_journal_snapshot(struct briefs_journal *j,
                                                 struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	struct jrn_inode_full rec;
	bool pending = false;

	if (!j)
		return 0;

	spin_lock(&j->pending_snap_lock);
	if (binfo->has_pending_journal_snapshot) {
		/*
		 * During replay, DROP the queued entry instead of writing
		 * it: the ring is being read. Replay constructs the on-disk
		 * state itself, so there is no record to materialize -- and
		 * dequeueing (rather than leaving the entry queued) keeps a
		 * producer that slipped past the journal_inode_full replay
		 * guard from leaving a node dangling past the replayed
		 * inode's cache eviction.
		 */
		if (j->in_replay) {
			binfo->has_pending_journal_snapshot = false;
			if (!list_empty(&binfo->pending_snap_list)) {
				list_del_init(&binfo->pending_snap_list);
				j->pending_snap_count--;
			}
		} else {
			memset(&rec, 0, sizeof(rec));
			rec.ino = cpu_to_le64(inode->i_ino);
			memcpy(rec.inode_data, &binfo->pending_journal_snapshot,
			       sizeof(struct briefs_disk_inode));
			binfo->has_pending_journal_snapshot = false;
			if (!list_empty(&binfo->pending_snap_list)) {
				list_del_init(&binfo->pending_snap_list);
				j->pending_snap_count--;
			}
			pending = true;
		}
	}
	spin_unlock(&j->pending_snap_lock);

	if (!pending)
		return 0;

	return briefs_journal_write_record(j, JRN_INODE_FULL, &rec,
					    sizeof(rec));
}

/*
 * Drain every queued pending snapshot, writing one JRN_INODE_FULL record
 * per inode. Must be called with j->write_lock held (mutex, so the record
 * writes may sleep); uses the _locked record writer directly.
 *
 * Two-phase batch, per iteration: (1) one pending_snap_lock critical
 * section copies up to `count` snapshots out of their slots and unlinks
 * the inodes -- the single critical section is what makes it safe to touch
 * the slots: producers and briefs_free_inode serialize on the same
 * spinlock, so every inode we unlink is still alive. (2) the lock dropped,
 * write the records from the local copies, holding no inode pointer across
 * the sleeping writes.
 *
 * The loop picks up producers that raced in during phase 2 of the previous
 * iteration; it is bounded (a sustained producer storm must not livelock
 * the sync) and the queue is drained fully on the next sync entry at the
 * latest. Same loss-on-error semantics as the pre-existing single-inode
 * flush: a snapshot is cleared from its slot as it is copied, so if this
 * journal write fails the record is dropped and the error propagates -- a
 * failed sync promises no durability anyway.
 */
static int __briefs_journal_flush_pending_locked(struct briefs_journal *j)
{
	struct jrn_inode_full *batch;
	int ret = 0;
	int round;

	for (round = 0; round < 8; round++) {
		u32 count = READ_ONCE(j->pending_snap_count);
		u32 n = 0, k;

		if (count == 0)
			break;

		/* Cap the batch so the scratch array stays a modest kmalloc
		 * even for a pathological queue; whatever does not fit this
		 * round is picked up by the next round/next sync entry.
		 */
		if (count > 4096)
			count = 4096;

		batch = kmalloc_array(count, sizeof(*batch), GFP_KERNEL);
		if (!batch)
			return ret ? ret : -ENOMEM;

		spin_lock(&j->pending_snap_lock);
		while (n < count && !list_empty(&j->pending_snapshots)) {
			struct briefs_inode_info *binfo =
				list_first_entry(&j->pending_snapshots,
						 struct briefs_inode_info,
						 pending_snap_list);

			batch[n].ino = cpu_to_le64(binfo->vfs_inode.i_ino);
			memcpy(batch[n].inode_data,
			       &binfo->pending_journal_snapshot,
			       sizeof(struct briefs_disk_inode));
			memset(batch[n].reserved, 0,
			       sizeof(batch[n].reserved));
			binfo->has_pending_journal_snapshot = false;
			list_del_init(&binfo->pending_snap_list);
			j->pending_snap_count--;
			n++;
		}
		spin_unlock(&j->pending_snap_lock);

		for (k = 0; k < n; k++) {
			struct jrn_inode_full *rec = &batch[k];
			int err;

			err = __briefs_journal_write_record_locked(j, JRN_INODE_FULL,
								   rec, sizeof(*rec));

			if (err && !ret)
				ret = err;
		}
		kfree(batch);
		if (ret)
			return ret;
	}

	return ret;
}

/*
 * Flush pending inode snapshots to the journal: the whole queue, under the
 * journal's write serialization. This is the cross-inode drain -- an fsync
 * of file B commits file A's deferred snapshot alongside A's immediate
 * records, which is what keeps A's replay window self-consistent (the
 * generic/066 resurrect family). Called from the DSYNC exchange path, which
 * must not return until every snapshot whose op records are about to be
 * committed is in the ring.
 */
int briefs_flush_pending_journal_snapshots(struct briefs_journal *j,
                                            struct super_block *sb)
{
	int ret;

	if (!j)
		return 0;

	mutex_lock(&j->write_lock);
	ret = __briefs_journal_flush_pending_locked(j);
	mutex_unlock(&j->write_lock);

	return ret;
}

/*
 * Log symlink target content inline in the journal.
 */
int briefs_journal_symlink_data(struct briefs_journal *j, u64 ino,
                                u64 phys, const char *target,
                                size_t target_len)
{
	struct jrn_symlink_data *rec;
	size_t rec_size;
	int ret;

	if (!j || !target || target_len == 0 || target_len > BRIEFS_BLOCK_SIZE)
		return -EINVAL;

	rec_size = sizeof(struct jrn_symlink_data) + target_len;
	rec = kmalloc(rec_size, GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	rec->ino = cpu_to_le64(ino);
	rec->phys = cpu_to_le64(phys);
	rec->target_len = cpu_to_le32((u32)target_len);
	memcpy(rec->target, target, target_len);

	ret = briefs_journal_write_record(j, JRN_SYMLINK_DATA, rec, rec_size);
	kfree(rec);
	return ret;
}

/*
 * Log the content of an inode's xattr block so a crash can restore it.
 * Unlike directory-trie pages, an xattr block holds user data that cannot be
 * re-derived from other journal records, so its full content is carried here.
 * Pass-1 reserves phys_block; pass-2 writes @used_size bytes back to the block
 * and recomputes the block CRC (which lives at offset 4080, beyond used_size).
 *
 * The record must fit in one journal block, so @used_size is capped at
 * BRIEFS_XATTR_MAX_USED; callers enforce the cap before building the block.
 */
int briefs_journal_xattr_data(struct briefs_journal *j, u64 ino,
			      u64 phys_block, u32 used_size,
			      const void *block_data)
{
	struct jrn_xattr_data *rec;
	size_t rec_size;
	int ret;

	if (!j || !block_data)
		return -EINVAL;
	if (used_size == 0 || used_size > BRIEFS_XATTR_MAX_USED)
		return -EINVAL;

	/*
	 * offsetof(data) (==20), NOT sizeof (==24 due to __le64 alignment): the
	 * flex array sits right after used_size with no padding before it.
	 */
	rec_size = offsetof(struct jrn_xattr_data, data) + used_size;
	rec = kmalloc(rec_size, GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	rec->ino = cpu_to_le64(ino);
	rec->phys_block = cpu_to_le64(phys_block);
	rec->used_size = cpu_to_le32(used_size);
	memcpy(rec->data, block_data, used_size);

	ret = briefs_journal_write_record(j, JRN_XATTR_DATA, rec, rec_size);
	kfree(rec);
	return ret;
}
