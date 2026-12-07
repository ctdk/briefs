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
#include "journal_internal.h"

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
 * its freshly kzalloc'd header starts at seq 0.  The previous header's seq
 * must be read BEFORE the memset below zeroes it, or every bump reads 0 and
 * the whole volume carries block_seq == 1 on disk (the on-disk field is
 * documented as monotonically increasing per ring block).
 */
static void journal_begin_block_locked(struct briefs_journal *j, bool bump_seq)
{
	u32 prev_seq = le32_to_cpu(j->cur_hdr->block_seq);

	memset(j->cur_block, 0, JOURNAL_BLOCK_SIZE);
	j->cur_hdr->magic = cpu_to_le32(JOURNAL_MAGIC);
	if (bump_seq)
		j->cur_hdr->block_seq = cpu_to_le32(prev_seq + 1);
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
int verify_record_checksum(struct journal_record_hdr *rh, const void *data)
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
void journal_refresh_free_counts(struct briefs_journal *j)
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
	 * briefs_journal_write_block() only marks it dirty.  A read failure
	 * here must abort the retire: falling through would persist the new
	 * boundaries anyway and void the exact guarantee this sync exists for.
	 */
	cpbh = sb_bread(j->vfs_sb, j->checkpoint_block);
	if (!cpbh) {
		pr_err("briefs: retire: checkpoint block %llu unreadable\n",
		       (unsigned long long)j->checkpoint_block);
		return -EIO;
	}
	if (buffer_dirty(cpbh)) {
		if (briefs_sync_dirty_buffer(cpbh, j->vfs_sb,
					      "checkpoint block sync")) {
			brelse(cpbh);
			return -EIO;
		}
	}
	brelse(cpbh);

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
	/*
	 * disk_inode.flags is flipped under extent_seq (the inline->tree
	 * spill sets InodeFlagIndexed inside the write section); read it
	 * with the retry discipline or a concurrent spill can journal the
	 * pre-spill flags and replay would clear the indexed bit off a
	 * tree-backed inode.
	 */
	{
		unsigned int seq;
		u32 flags;
		u64 generation;

		do {
			seq = read_seqcount_begin(&binfo->extent_seq);
			flags = binfo->disk_inode.flags;
			generation = binfo->disk_inode.generation;
		} while (read_seqcount_retry(&binfo->extent_seq, seq));
		rec.flags = cpu_to_le32(flags);
		rec.generation = cpu_to_le64(generation);
	}

	return briefs_journal_write_record(j, JRN_INODE_UPDATE, &rec, sizeof(rec));
}

/*
 * briefs_snapshot_disk_inode - copy the in-memory disk inode with the
 * extent_seq retry discipline.
 *
 * The extent fields are mutated under extent_seq, and the DIO end-io
 * unwritten conversion runs from a WORKQUEUE, so a snapshot taken on a
 * syscall path can race an in-progress write_seqcount section.  A plain
 * copy can tear into a half-updated image (e.g. num_extents_total from
 * before a rebuild next to num_extents_inline from inside it) that would
 * then be persisted AND journaled verbatim -- journal replay restores
 * the torn image and the file reads back as holes (generic/455 md5
 * mismatch after fsx punch/collapse/insert sequences).  Every extent
 * reader uses this retry loop; the journal snapshot paths must too.
 */
u64 briefs_snapshot_disk_inode(struct inode *vfs_inode,
			       struct briefs_inode *out)
{
	struct briefs_inode_info *binfo = briefs_i(vfs_inode);
	unsigned int seq;
	u64 stamp;

	do {
		seq = read_seqcount_begin(&binfo->extent_seq);
		*out = binfo->disk_inode;
	} while (read_seqcount_retry(&binfo->extent_seq, seq));

	/*
	 * Materialization stamp: every capture of this image gets a
	 * strictly-increasing per-inode version, issued AFTER the content
	 * copy so the stamp never understates the content's recency (see
	 * the snapshot_seq comment in briefs_format.h).  Capture order is
	 * therefore stamp order, independent of the ring append order --
	 * which is what lets replay refuse an older capture that a
	 * mid-drain back-pressure barrier reordered behind a fresher one
	 * (the generic/455 two-drain interleave).
	 */
	stamp = atomic64_inc_return(&binfo->snap_stamp);
	WRITE_ONCE(out->snapshot_seq, stamp);
	return stamp;
}

/*
 * Persist a CPU inode to its on-disk block and journal a full on-disk snapshot
 * of it.  The snapshot is built and logged only when persist succeeded (a
 * persist failure leaves the on-disk inode unchanged, so logging a newer
 * snapshot would diverge it).
 */
int briefs_persist_and_journal_inode(struct super_block *sb,
				     struct inode *vfs_inode,
				     struct briefs_inode *di, bool sync)
{
	struct briefs_disk_inode disk_di;
	struct briefs_inode snap;
	int ret;

	/*
	 * Snapshot the live inode torn-safely.  Every caller passes
	 * &binfo->disk_inode (audited); a foreign buffer would indicate a
	 * new call pattern, so copy it as-is rather than silently drop its
	 * modifications.
	 */
	if (di == &briefs_i(vfs_inode)->disk_inode)
		briefs_snapshot_disk_inode(vfs_inode, &snap);
	else
		snap = *di;

	ret = briefs_persist_disk_inode(sb, vfs_inode->i_ino, &snap, sync,
					briefs_i(vfs_inode));
	if (ret)
		return ret;
	briefs_cpu_inode_to_disk(&snap, &disk_di);
	briefs_journal_inode_full(briefs_sb(sb)->journal, vfs_inode,
				  &disk_di);
	return 0;
}

/* The discard variant: persist + journal, warning (rate-limited) on error. */
void briefs_persist_and_journal_inode_warn(struct super_block *sb,
					   struct inode *vfs_inode,
					   struct briefs_inode *di)
{
	if (briefs_persist_and_journal_inode(sb, vfs_inode, di, false))
		pr_warn_ratelimited("briefs: inode %lu persist+journal failed\n",
				    (unsigned long)vfs_inode->i_ino);
}

/*
 * briefs_journal_current_inode - journal a full snapshot of @inode's
 * in-memory disk inode, writing the record to the ring IMMEDIATELY.
 *
 * This is the "journal me now, before the records that depend on me"
 * entry: the fsync path (whose mark contract requires this snapshot in
 * the committed window at fsync return, immune to pending-slot races)
 * and the metadata ops that journal their immediate records (DIR_ADD,
 * EXTENT_*, XATTR_DATA) after it, so the snapshot always precedes them
 * in ring order (the generic/640 family).  The capture is torn-safe
 * (extent_seq retry loop); briefs_btree_drain_dirty makes every index
 * block the snapshot references durable first.  Direct append makes the
 * record's ring position final at call time.
 *
 * After the direct append, the SAME fresh snapshot is stored through to
 * the pending slot.  The slot is deliberately not the primary path (a
 * concurrent writeback store between the queue and the drain could
 * clobber it, and the drain's batch write can be delayed past a
 * concurrent newer record by the ring-full back-pressure checkpoint,
 * generic/455) -- but leaving the slot untouched resurrects whatever it
 * already held: a pre-truncate snapshot left by an earlier writeback
 * store would be drained by the NEXT sync into a LATER ring position,
 * and replay (which walks the window in ring order) would apply that
 * stale snapshot over this fresh record (proven: 2026-11-08
 * generic/455 capture, fresh 217088 record at ring 51136, stale 262144
 * slot-drain record at 51138).  Storing through means a later drain
 * re-writes the SAME newest content -- one redundant fresh record,
 * never a regression.
 *
 * briefs_journal_write_record() takes write_lock itself; callers holding
 * extent_lock (the established extent_lock -> write_lock order) are
 * safe.  No-op for a NULL journal or one in replay.
 */
int briefs_journal_current_inode(struct briefs_journal *j, struct inode *inode)
{
	struct briefs_inode snap;
	struct briefs_disk_inode disk_di;
	int ret;

	if (!j)
		return 0;
	if (j->in_replay)
		return 0;

	ret = briefs_btree_drain_dirty(briefs_i(inode), j->vfs_sb);
	if (ret)
		return ret;

	/*
	 * Capture, append, and store-through under one write_lock hold.
	 * The capture and the record append must be atomic with respect to
	 * each other: every INODE_FULL append serializes on j->write_lock,
	 * so ring position order is lock-acquisition order, and a capture
	 * taken before acquiring the lock can be appended after a
	 * concurrent writer already journaled the inode's newer state --
	 * a stale snapshot then occupies a LATER ring position than the
	 * fresh record, and replay's window-order last-wins restores the
	 * stale one (generic/455 residual, proven from two run-33
	 * captures).
	 *
	 * The store-through must ALSO stay inside the hold.  It re-queues
	 * this inode's slot with the just-journaled state, and the pending
	 * drain's round loop re-reads the queue each round precisely so
	 * it can pick up such re-queues and supersede any stale batch
	 * record a mid-batch back-pressure checkpoint (which releases
	 * write_lock in its barrier) let land after this fresh append.
	 * If the store-through ran after the unlock, the drain could slip
	 * its final count==0 check into that gap, exit, and leave the
	 * fresh slot unjournaled -- the stale record would stand last in
	 * the window (the run-33 shape: fresh at ring 51197, drain's
	 * stale capture at 51198, nothing after).
	 */
	mutex_lock(&j->write_lock);
	if (briefs_sb_shutdown(j->vfs_sb)) {
		mutex_unlock(&j->write_lock);
		return -EROFS;
	}
	briefs_snapshot_disk_inode(inode, &snap);
	briefs_cpu_inode_to_disk(&snap, &disk_di);
	ret = __briefs_journal_write_record_locked(j, JRN_INODE_FULL,
						   &disk_di,
						   sizeof(disk_di));
	if (!ret)
		ret = briefs_journal_inode_full(j, inode, &disk_di);
	mutex_unlock(&j->write_lock);

	return ret;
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
 * own_next == journal_log_start is the lap boundary: a full lap of forced
 * records sits below own_next and the [start, end) window convention cannot
 * represent it (start == end reads as empty).  Both the skip (which strands
 * the block the sync just forced, generic/455) and the log_end step-back
 * (which resurrects retired records) are wrong there; the boundary branch
 * below retires to own_next instead -- see its comment for the argument.
 */
static int journal_commit_tail_locked(struct briefs_journal *j, u64 own_next,
				      u64 own_count)
{
	u64 log_start = le64_to_cpu(j->sb->journal_log_start);
	int ret;

	/*
	 * A wider concurrent sync already committed past us (ring block
	 * numbers are not orderable; the monotonic own_count guards the
	 * tail against moving backwards).  Nothing of ours is unclaimed.
	 */
	if (own_count <= j->committed_count)
		return 0;

	if (own_next == log_start) {
		/*
		 * Lap boundary: the sync's final advance landed on
		 * journal_log_start, so a full lap of records sits below
		 * own_next and the window [log_start, own_next) would read as
		 * EMPTY -- the [start, end) convention cannot represent a
		 * whole-lap window.  Two arrival shapes reach this point:
		 * a checkpoint's internal sync (which runs after its own
		 * retire), and an fsync's own sync whose entry room check was
		 * suppressed because a concurrent checkpoint held
		 * in_checkpoint (proven: 2026-11-08 generic/455 capture, sb
		 * log_start=51197 log_end=51196, fresh snapshot durable at
		 * ring 51196 -- the block the sync just forced).
		 *
		 * Neither skipping nor stepping back is correct.  The skip
		 * strands the block the sync just forced: durable, below no
		 * retire boundary, undiscoverable -- the fsync returns success
		 * and the mark cut at its return replays a stale snapshot
		 * (generic/455).  Committing log_end = prev(own_next) instead
		 * excludes that very block and wraps the window around to
		 * resurrect the lap a retire may just have declared dead --
		 * replay rebuilds stale inodes over durable direct slots
		 * (same capture family; refuted 2026-11-08).
		 *
		 * Retire to own_next instead.  The boundary claim "everything
		 * below own_next is durable" is true by construction: every
		 * block of the lap below own_next was captured in some sync's
		 * force range, every such sync ran its metadata barrier, and
		 * this sync forced its own tail blocks -- the only effects
		 * not yet barrier-flushed are this sync's, whose caller has
		 * not returned yet, so losing them to a crash here is legal.
		 * The retire leaves an empty window, so replay stands on the
		 * direct slots, which the caller's post-commit metadata
		 * barrier and flush_owned() make current before the fsync
		 * returns.  This is the same retire a back-pressure
		 * checkpoint performs, just paced by the lap instead of the
		 * record count, and it releases write_lock nowhere (its block
		 * I/O runs under the lock like the tail's always has), so no
		 * concurrent commit can interleave with it.
		 */
		return briefs_journal_retire_locked(j, own_next, own_count);
	}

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

	if (!j->dirty) {
		pr_debug("briefs: sync early-out not-dirty write_pos=%llu synced_pos=%llu\n",
			 j->write_pos, j->synced_pos);
		return 0;
	}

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
	 *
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
 * free_inode serializes on the same lock.  The snapshot capture and the
 * record append then run under one j->write_lock hold, taken here (the
 * callers do NOT hold it); the inode pointer survives the sleep because the
 * caller holds an inode reference (evict, or an active write).
 *
 * LOCKING: taking write_lock here explicitly (instead of the
 * briefs_journal_write_record public entry) is what lets the CAPTURE move
 * inside the hold -- see the capture-site comment for why the
 * capture-then-wait-for-the-lock gap resurrected stale state
 * (generic/455).  This also keeps the O_SYNC metadata writes serialized
 * against concurrent journal writers (the 011 livelock family).  Also
 * tolerate a NULL journal (journaless mount): there is nothing to flush,
 * and the old code returned -EINVAL up the O_SYNC write path.
 */
int briefs_flush_inode_pending_journal_snapshot(struct briefs_journal *j,
                                                 struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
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

	/*
	 * Capture and append under one write_lock hold, NOT between the
	 * dequeue and the record write.  Every INODE_FULL append
	 * serializes on j->write_lock, so ring position order is
	 * lock-acquisition order; a capture parked here (the old code
	 * copied the snapshot under pending_snap_lock, dropped it, then
	 * took write_lock) can be appended after a concurrent writer
	 * already journaled the inode's newer state -- the stale snapshot
	 * then occupies a LATER ring position than the fresh record, and
	 * replay's window-order last-wins restores it over the fresh one
	 * (the generic/455 capture-then-wait gap).  Capturing the current
	 * disk_inode after taking write_lock also supersedes the slot
	 * copy wholesale: the slot always holds a past state, and the
	 * torn-safe seqcount capture is never worse (the
	 * generic/048/049 writeback-straggler stale-slot race).
	 *
	 * The caller (evict, IS_SYNC/IS_DIRSYNC inode sync) holds an
	 * inode reference, so the inode pointer survives the sleep on
	 * write_lock.
	 */
	{
		struct briefs_inode snap;
		struct briefs_disk_inode di;
		struct jrn_inode_full rec;
		int ret;

		mutex_lock(&j->write_lock);
		if (briefs_sb_shutdown(j->vfs_sb)) {
			mutex_unlock(&j->write_lock);
			return -EROFS;
		}
		memset(&rec, 0, sizeof(rec));
		rec.ino = cpu_to_le64(inode->i_ino);
		briefs_snapshot_disk_inode(inode, &snap);
		briefs_cpu_inode_to_disk(&snap, &di);
		memcpy(rec.inode_data, &di, sizeof(di));
		ret = __briefs_journal_write_record_locked(j, JRN_INODE_FULL,
							   &rec,
							   sizeof(rec));
		mutex_unlock(&j->write_lock);
		return ret;
	}
}

/*
 * Drain every queued pending snapshot, writing one JRN_INODE_FULL record
 * per inode. Must be called with j->write_lock held (mutex, so the record
 * writes may sleep); uses the _locked record writer directly.
 *
 * Two-phase batch, per iteration: (1) one pending_snap_lock critical
 * section unlinks the inodes and captures each one's CURRENT disk_inode
 * (torn-safe seqcount copy) into the batch -- the single critical section
 * is what makes it safe to touch the slots: producers and
 * briefs_free_inode serialize on the same spinlock, so every inode we
 * unlink is still alive -- (2) the lock dropped, write the records from
 * the local copies, holding no inode pointer across the sleeping writes.
 *
 * The capture takes the current disk_inode rather than the slot's stored
 * copy: the slot holds a past state (every store copies disk_inode at
 * store time), and journaling it let a stale record lose to its own
 * replay application over a newer direct slot (the generic/048/049
 * residual writeback-straggler race -- see the capture-site comment).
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
#define DRAIN_BATCH 64

	/*
	 * Chunked batch.  The scratch array is capped at DRAIN_BATCH (64
	 * entries, ~36 kB, order-3) and the loop re-reads the queue each
	 * round, so a 1000-snapshot queue takes ~16 small allocations
	 * instead of one contiguous ~556 kB order-8 kmalloc.  That single
	 * big allocation FAILED under memory fragmentation (generic/048
	 * residual, proven: an OOM dump immediately before a syncfs whose
	 * drain returned -ENOMEM with pending=1000, the test's sync
	 * ignoring the error, and the following godown losing every
	 * unjournaled snapshot -- a contiguous block was unavailable even
	 * with ~165 MB free).  A small GFP_NOFS allocation survives
	 * fragmentation and never re-enters the filesystem through
	 * reclaim while we hold j->write_lock.  Round bound 1024 covers
	 * a pathological queue of 64k snapshots; the queue is drained
	 * fully on the next sync entry at the latest, and an allocation
	 * failure still propagates as a hard error.
	 */
	for (round = 0; round < 1024; round++) {
		u32 count = READ_ONCE(j->pending_snap_count);
		u32 n = 0, k;

		if (count == 0)
			break;

		if (count > DRAIN_BATCH)
			count = DRAIN_BATCH;

		batch = kmalloc_array(count, sizeof(*batch), GFP_NOFS);
		if (!batch)
			return ret ? ret : -ENOMEM;

		spin_lock(&j->pending_snap_lock);
		while (n < count && !list_empty(&j->pending_snapshots)) {
			struct briefs_inode_info *binfo =
				list_first_entry(&j->pending_snapshots,
						 struct briefs_inode_info,
						 pending_snap_list);
			struct briefs_inode snap;
			struct briefs_disk_inode di;

			batch[n].ino = cpu_to_le64(binfo->vfs_inode.i_ino);
			/*
			 * Capture the CURRENT disk_inode, not the slot
			 * copy (generic/048/049 residual race): the slot
			 * holds a past state of disk_inode, and journaling
			 * it lets replay restore the stale image over a
			 * newer direct slot whenever the fresh store (a
			 * writeback straggler the sync wait did not cover)
			 * lands after this copy.  The capture is torn-safe
			 * and non-sleeping (seqcount retry), so it is safe
			 * under pending_snap_lock.  The index nodes the
			 * captured state references are journal-owned dirty
			 * buffers; every caller of this drain follows it
			 * with the metadata barrier (the sync flow's own
			 * journal_metadata_barrier_unlocked, the
			 * checkpoint's pre-retire barrier), which flushes
			 * the whole owned set before the sync returns --
			 * so the record never outlives its referenced
			 * nodes' durability.
			 */
			briefs_snapshot_disk_inode(&binfo->vfs_inode, &snap);
			briefs_cpu_inode_to_disk(&snap, &di);
			memcpy(batch[n].inode_data, &di, sizeof(di));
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
