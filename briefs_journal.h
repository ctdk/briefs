/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#ifndef _BRIEFS_JOURNAL_H
#define _BRIEFS_JOURNAL_H

#include "briefs.h"
#include <linux/blkdev.h>
#include <linux/mutex.h>
#include <linux/hashtable.h>

/* Journal constants */
#define JOURNAL_BLOCK_SIZE 4096

/*
 * Journal ring size bounds.  The on-disk superblock carries the actual size
 * (journal_blocks); these constants document the expected range and provide
 * a floor for validation at mount time.  mkfs.briefs scales the default with
 * volume size: max(64, total_blocks / 4096), capped at 4096 (16 MiB).
 */
#define BRIEFS_MIN_JOURNAL_BLOCKS 4
#define BRIEFS_MAX_JOURNAL_BLOCKS 65536

/* Journal context */
struct briefs_journal {
	struct briefs_superblock *sb;     /* on-disk superblock pointer */
	struct super_block *vfs_sb;       /* VFS super_block for buffer cache I/O */
	unsigned char *cur_block;         /* current journal block buffer (4096 bytes) */
	struct journal_block_header *cur_hdr; /* cast to block header */
	u64 write_offset;                 /* byte offset for next record in cur_block */
	u64 write_pos;                    /* current journal block number on disk */
	u64 synced_pos;                   /* blocks before this (since last sync) are durably on disk */
	u64 write_count;                  /* total ring steps taken by write_pos (monotonic, in-memory) */
	u64 committed_count;              /* write_count value reflected in sb journal_log_end (monotonic, in-memory) */
	u64 journal_start;                /* first journal block */
	u64 journal_end;                  /* last journal block */
	u64 checkpoint_block;             /* checkpoint area (last journal block) */
	u64 checkpoint_seq;               /* current checkpoint sequence */
	u32 records_since_checkpoint;      /* records written since last checkpoint */
	bool dirty;                       /* has uncommitted changes */
	bool in_checkpoint;               /* recursion guard for sync back-pressure */
	/*
	 * Serializes all journal writers.  briefs_journal_write_record(),
	 * _sync() and _checkpoint() mutate shared ring state (write_pos,
	 * write_offset, cur_block, journal_log_start, records_since_checkpoint)
	 * that has no other protection: concurrent syscalls from separate
	 * directories (no shared VFS dir i_rwsem) used to race on write_pos and
	 * all hit the back-pressure checkpoint at once, each resetting
	 * log_start=log_end=write_pos while others advanced write_pos past it ->
	 * livelock (CPU-burning, no progress).  The lock is taken once at the
	 * outermost public entry; internal call chains (write_record ->
	 * checkpoint -> sync -> periodic checkpoint) use the __*_locked()
	 * helpers so the mutex is never re-acquired.  All callers are in
	 * sleepable context (the journal paths only ever read
	 * bsi->alloc.free_count, never acquire alloc->lock), so the lock order
	 * alloc->lock -> write_lock is never inverted.  Critical sections sleep
	 * (sync_dirty_buffer, sb_bread, GFP_KERNEL), so this is a mutex, not a
	 * spinlock.
	 */
	struct mutex write_lock;

	/*
	 * Pending-snapshot queue (Phase 3a write batching).  Inodes whose
	 * briefs_journal_inode_full() call was deferred into the per-inode
	 * pending slot (struct briefs_inode_info->pending_journal_snapshot)
	 * wait here until a journal sync entry drains them.  The drain is
	 * not optional polish: metadata ops journal their low-level records
	 * (extent alloc/free, xattr data) IMMEDIATELY and defer only the
	 * JRN_INODE_FULL snapshot, so an fsync of a DIFFERENT file can commit
	 * a window holding the op's immediate records without the snapshot
	 * -- replay then rebuilds the inode from stale state and resurrects
	 * freed xattr chains (the generic/066 family).  Every sync entry
	 * therefore flushes the whole queue before its own commit logic.
	 *
	 * Nodes are the inodes' embedded pending_snap_list members; the
	 * slot contents, the has_pending flag, list membership and the
	 * counter below are all owned by pending_snap_lock.  Producers
	 * (journal_inode_full) and the dequeue side (sync-entry flush,
	 * single-inode flush, briefs_free_inode) serialize on that
	 * spinlock, so the copy-out critical section can safely touch the
	 * inode's slot without holding a reference: an inode can only be
	 * freed after free_inode takes the same lock.  The sleeping record
	 * writes happen after the lock is dropped, from local copies.
	 */
	struct list_head pending_snapshots;	/* see pending_snap_lock */
	spinlock_t pending_snap_lock;		/* guards the queue + inode slots */
	u32 pending_snap_count;			/* queue depth, under the lock */

	/*
	 * Serializes briefs_journal_flush_owned() calls.  The owned-set drain is a
	 * HANDOFF: flush A can drain a buffer that fsync B pinned moments earlier,
	 * and B's own (later) flush then finds the owned set empty and returns
	 * instantly -- without B's fsync being ordered against A's still-in-flight
	 * write of the stolen buffer.  On a write-ordering-sensitive target (the
	 * dm-log-writes replay of generic/455) the stolen buffer's write reaches
	 * the log AFTER B's fsync returned and its mark was cut, so the replay at
	 * the mark sees pre-fsync metadata while the journal records covering it
	 * are already committed (or checkpoint-retired): stale inode table, empty
	 * or short files, md5 mismatch.  Holding this mutex across the whole
	 * drain -> PASS 1 -> PASS 2 wait makes the thief's write complete before
	 * the victim's flush drains (an empty drain after waiting on the mutex is
	 * then safe: anything stolen from us is already durable).  Never taken
	 * while holding write_lock and never acquired inside flush_owned's
	 * critical section, so no lock-order cycle with write_lock exists.
	 */
	struct mutex flush_lock;

	/*
	 * Serializes every device cache flush BrieFS issues
	 * (briefs_order_flush()).  Crash-replay logging (dm-log-writes in
	 * generic/455) assigns each plain data write the log slot of the first
	 * flush that maps after the write completes, and splices the whole
	 * captured batch into the log at that flush's COMPLETION.  Two
	 * independent flushes can therefore invert through the lower stack
	 * (dm-thin, virtio, host cache), stranding an older write to a
	 * rewritten sector (superblock, journal ring, inode table, punch zero
	 * image, freed-then-reallocated data block) in a batch that reaches
	 * the log AFTER later images of the same sector -- replay then applies
	 * stale content and the md5 comparison fails.  Issuing each flush only
	 * after the previous one completed makes completion order equal issue
	 * order, which makes the log order of same-sector writes equal their
	 * device completion order regardless of stack reordering.  This is the
	 * discipline jbd2 gets naturally from serialized commits; BrieFS
	 * issues flushes from several unlocked paths (fsync, sync_fs, exchange,
	 * directory sync, shutdown), so they need one common serialization
	 * point.  Leaf lock: taken by no other BrieFS code path.
	 */
	struct mutex flush_order_lock;

	/*
	 * Replay context.  Set only while briefs_journal_replay() is re-deriving
	 * directory tries (pass-1 reservation + pass-2 apply), i.e. single-threaded
	 * at mount before the fs is writable.  Gating alloc/replay behaviour on
	 * this flag keeps the live (post-mount) hot path untouched.
	 */
	bool in_replay;

	/*
	 * Pool of data-relative block numbers collected from JRN_TRIE_ALLOC records
	 * during replay pass-1 (journal order: [log_start,S] synced blocks first,
	 * (S,log_end] unsynced blocks last).  Pass-2's briefs_trie_page_init() pops
	 * from here instead of calling briefs_alloc_block(), so re-derivation reuses
	 * the blocks the journal already recorded as trie pages rather than
	 * re-allocating fresh ones (which -ENOSPC's on a full fs -- generic/475).
	 *
	 * Consumed LIFO (tail-first): the unsynced-tail blocks are ORPHANS (page
	 * content synced by briefs_trie_page_init() but parent-slot link not, so
	 * unreferenced by the on-disk trie) and land last in journal order, so
	 * popping the tail reuses orphans.  Re-derivation only page_inits for
	 * unsynced records (synced ones hit -EEXIST), so it must reuse orphans, not
	 * the referenced [log_start,S] blocks (overwriting a referenced block would
	 * clobber a -EEXIST record's page).  Seeding + unbounded scan keep the
	 * page_init count M <= the orphan count, so we stop before reaching
	 * referenced blocks; if M exceeds that the pool empties and page_init falls
	 * back to briefs_alloc_block(), which can only pick non-referenced free
	 * blocks.  Block NUMBER need not match the live path's assignment because
	 * each re-derived trie is self-consistent (parent child-pointers reference
	 * whatever block page_init returned).  Unpopped entries are trie pages
	 * already on disk (correctly left reserved/allocated); only the list nodes
	 * are freed after pass-2.
	 */
	struct list_head replay_trie_blocks;

	/*
	 * Replay pass-1 collection: every distinct dir_trie_root that appears
	 * in a JRN_INODE_FULL record (list of struct briefs_replay_trie_root)
	 * and the exclusion set of trie-page blocks reachable from those roots
	 * at crash time (replay_trie_excluded, xarray keyed by absolute block
	 * number; the stored marker is the tagged owning ino, never 0 and
	 * never NULL/XA_ZERO_ENTRY).  Populated between pass-1 and pass-2 by
	 * walking the crash-time tries read-only.  The pass-2 pool pop skips
	 * every marked block: zeroing one would corrupt the directory whose
	 * snapshot or crash-time trie points at it (generic/335 family --
	 * cross-directory rename window, cyclic sibling chain, lost
	 * directory).  When the pool holds only marked blocks it returns
	 * -ENOENT and briefs_trie_page_init() falls back to
	 * briefs_alloc_block(), which pass-1's reservations guarantee cannot
	 * alias anything.  Valid only while in_replay is set.
	 */
	struct list_head replay_trie_roots;
	struct xarray replay_trie_excluded;

	/*
	 * Replay pass-1 pin map: ino -> that directory's FINAL dir_trie_root
	 * from the last JRN_INODE_FULL in journal order (last-wins, and a
	 * final NULL root WINS -- an emptied directory pins NULL; its earlier
	 * roots are stale).  Pass-2's briefs_trie_create_root() uses it to
	 * ADOPT the pinned page when a re-derivation rebuilds an empty trie:
	 * claim a free slot on the crash-time page and place the new root
	 * node there WITHOUT zeroing, so the rebuilt trie lands exactly
	 * where the window's restore will re-point dir_trie_root.  Building
	 * anywhere else leaves the restored ref aimed at the old page's
	 * stale content (generic/392: rm + fresh create across a forced
	 * shutdown -> cyclic trie -> fsynced file lost).  Adoption must not
	 * zero: re-derivation packs nodes into other directories' pages
	 * with room (the hint tag is preferential, not exclusive), so any
	 * pop-and-zero of a "looked free" page can destroy nodes placed
	 * there earlier in the same replay (generic/336).  Valid only while
	 * in_replay is set.
	 */
	DECLARE_HASHTABLE(replay_pin_map, 6);

	/*
	 * Replay pass-1 map: ino -> that inode's final xattr_offset, taken from
	 * the last JRN_INODE_FULL for the inode in journal order (last-wins).  Pass-2
	 * replay_xattr_data() restores a JRN_XATTR_DATA block only when the owning
	 * inode's final xattr_offset still points at it.  A freed xattr block has a
	 * later JRN_INODE_FULL clearing xattr_offset to 0, so its stale content
	 * record is skipped instead of clobbering the block after it was freed and
	 * reused for another inode's data (the generic/547 deferred-free/reuse
	 * family -- file data blocks have no replayed content record, but xattr
	 * blocks uniquely do).  Populated/valid only while in_replay is set.
	 */
	DECLARE_HASHTABLE(replay_xattr_final, 8);

	/*
	 * Replay pass-1 maps for chained xattr blocks.  JRN_XATTR_DATA records
	 * capture each block's next_block pointer; after pass-1 we walk from each
	 * inode's final xattr_offset head and mark every block in its chain as
	 * live.  Pass-2 only restores blocks in this set, so stale content records
	 * for freed/reused blocks are ignored (generic/547 deferred-free/reuse
	 * family, now extended to multi-block chains).
	 */
	DECLARE_HASHTABLE(replay_xattr_next, 8);
	DECLARE_HASHTABLE(replay_xattr_live, 8);

	/*
	 * Replay pass-3 map: ino -> accumulated link/subdir counts derived from
	 * the re-derived directory tries. Used by replay_reconcile_nlinks() to
	 * patch on-disk inode nlinks so they agree with the actual directory
	 * entries after a partial-tail crash (generic/475).
	 */
	DECLARE_HASHTABLE(replay_nlink_hash, 16);

	/*
	 * Journal-owned pinned metadata block set (Phase 2 of the journal-owned
	 * buffer-lifetimes work).  briefs_mark_buffer_dirty() pins each deferred
	 * metadata buffer_head here under owned_lock: get_bh() raises b_count so
	 * buffer_busy() makes try_to_free_buffers() refuse to evict it, and the
	 * wrapper does NOT call mark_buffer_dirty(), so the folio is never
	 * dirty-tagged on the bdev address_space and pdflush never writes it
	 * between commits (metadata drift eliminated).  briefs_journal_flush_owned()
	 * drains the set at checkpoint and writes the batch in TWO passes: PASS 1
	 * marks each buffer dirty + brelse()s the pin (so the now-BH_Dirty buffer
	 * is pdflush-eligible and reclaimable once cleaned -- the generic/676 fix;
	 * Phase 2 is the only version that holds the pin across the sync write,
	 * keeping the owned batch unreclaimable and pdflush-ineligible for the
	 * whole wait, which deadlocks 676 under the full-suite loaded-cache
	 * condition), and PASS 2 re-resolves each block via sb_bread() and
	 * syncs+quiesces it.
	 *
	 * The pin's lifetime is dirty-time->commit only.  Phase 1 tracked block
	 * NUMBERS (an unpinned bh pointer could dangle on eviction); Phase 2 pins
	 * (get_bh) the bh so the pointer is stable for the drain + PASS 1, but
	 * PASS 1 drops the pin before the sync write and PASS 2 re-resolves via
	 * sb_bread(ob->block) -- the stored bh can dangle once unpinned, as in
	 * Phase 1.  The get_bh pin on the existing bdev cache is a sufficient
	 * eviction control for the dirty-time->commit window; no BrieFS metadata
	 * address_space is required (the earlier "needs an address_space first"
	 * note was over-conservative -- buffer_busy() is the only eviction gate
	 * for def_blk_aops, which has no release_folio).
	 */
	spinlock_t owned_lock;
	DECLARE_HASHTABLE(owned_blocks, 9);
};

/*
 * One entry in the replay xattr-final map (above).  Lives only during replay.
 */
struct briefs_replay_xattr_final {
	struct hlist_node node;
	u64 ino;
	u64 xattr_offset;
};

/*
 * Replay-only map from a phys_block logged by JRN_XATTR_DATA to the
 * briefs_xattr_header.next_block recorded in that content record.
 */
struct briefs_replay_xattr_next {
	struct hlist_node node;
	u64 phys;
	u64 next_block;
};

/*
 * Replay-only set of physical xattr blocks that belong to an inode's final
 * chain (walked from replay_xattr_final via replay_xattr_next).
 */
struct briefs_replay_xattr_live {
	struct hlist_node node;
	u64 phys;
};

/*
 * One entry in the replay trie-block pool (above).  Lives only during replay.
 */
struct briefs_replay_trie_block {
	struct list_head list;
	u64 rel;		/* data-relative block number */
};

/*
 * One distinct dir_trie_root collected from a JRN_INODE_FULL record during
 * replay pass-1 (see replay_trie_roots above).  Lives only during replay.
 */
struct briefs_replay_trie_root {
	struct list_head list;
	u64 root_ref;		/* on-disk trie ref, 0 = empty */
};

/*
 * One entry in the replay pin map above: the directory's FINAL
 * dir_trie_root (last-wins, NULL included).  Lives only during replay.
 */
struct briefs_replay_pin {
	struct hlist_node node;
	u64 ino;
	u64 root_ref;		/* on-disk trie ref, 0 = empty */
};

/*
 * One entry in the replay nlink-reconciliation map (above).  Lives only
 * during replay.  link_count counts directory entries across all dirs pointing
 * to ino; subdir_count counts how many child-directory entries exist inside
 * ino.
 */
struct briefs_replay_nlink {
	struct hlist_node node;
	u64 ino;
	u32 link_count;
	u32 subdir_count;
};

/*
 * One entry in the journal-owned pinned metadata block set (above).  The bh
 * is pinned via get_bh() at track time and unpinned (brelse) by
 * briefs_journal_flush_owned() after the in-place writeback, or by
 * briefs_journal_cleanup() on the no-checkpoint unmount path.  @block is kept
 * as the hash key (== bh->b_blocknr).
 */
struct briefs_owned_block {
	struct hlist_node node;
	u64 block;
	struct buffer_head *bh;	/* pinned via get_bh; stable until brelse */
};

/*
 * Checkpoint threshold — perform a checkpoint after this many records.
 * Increased from 1024 to 4096 to reduce checkpoint frequency under
 * heavy metadata workloads (generic/127 fsx stress). With a larger
 * default journal (auto-scaled up to 4096 blocks), we can safely
 * accumulate more records before checkpointing.
 */
#define JRN_CHECKPOINT_INTERVAL 4096

/* Initialize journal from superblock */
int briefs_journal_init(struct briefs_journal *j, struct briefs_superblock *sb);

/* Read a journal block from disk (returns buffer_head, caller must brelse) */
struct buffer_head *briefs_journal_read_block(struct briefs_journal *j, u64 block_offset);

/* Write a journal block to disk */
int briefs_journal_write_block(struct briefs_journal *j, u64 block_offset, unsigned char *data);

/* Write a record to the journal */
int briefs_journal_write_record(struct briefs_journal *j, enum journal_record_type type,
                                 void *data, u32 data_len);

/* Write a checkpoint */
int briefs_journal_checkpoint(struct briefs_journal *j);

/* True when the persisted journal window is empty (log_start == log_end):
 * the next mount replays nothing.  Callers quiesced (e.g. put_super) use
 * it to re-checkpoint until the on-disk journal is actually clean. */
bool briefs_journal_is_clean(struct briefs_journal *j);

/* Mount/recovery: replay journal from last checkpoint */
int briefs_journal_replay(struct briefs_journal *j);

/*
 * Pop the next data-relative trie-block number from the replay pool (LIFO:
 * unsynced-tail orphans first, own-ino blocks FIFO first -- see
 * replay_trie_owner).  Returns 0 and sets *@rel on success, -ENOENT
 * if the pool is empty (caller falls back to briefs_alloc_block).  Only
 * meaningful while in_replay is set.
 */
int briefs_journal_replay_pop_trie_block(struct briefs_journal *j, u64 *rel);

/*
 * Replay pin-map lookup: the directory's FINAL dir_trie_root collected
 * from the last JRN_INODE_FULL for @ino in journal order (0 = no entry
 * or a final empty root).  Only meaningful while in_replay is set; used
 * by briefs_trie_create_root() to adopt the pinned page instead of
 * building the rebuilt trie elsewhere (see replay_pin_map).
 */
u64 briefs_journal_replay_pin_get(struct briefs_journal *j, u64 ino);

/* Cleanup journal */
void briefs_journal_cleanup(struct briefs_journal *j);

/* Open journal */
int briefs_journal_open(struct briefs_journal *j, struct briefs_superblock *sb, struct super_block *vfs_sb);

/* Sync dirty journal block to disk */
int briefs_journal_sync(struct briefs_journal *j);

/* Get next journal block */
u64 briefs_journal_next_block(struct briefs_journal *j, u64 cur);

/* Get previous journal block (for wrapping) */
u64 briefs_journal_prev_block(struct briefs_journal *j, u64 cur);

/* Write directory update to journal */
int briefs_journal_dir_update(struct briefs_journal *j, u64 parent_ino, u64 child_ino,
                              const char *name, size_t name_len, u8 op, u8 ftype);

/* Convenience wrappers for directory add/delete using a dentry */
static inline int briefs_journal_dir_add(struct briefs_journal *j, u64 parent_ino,
                                          u64 child_ino, struct dentry *dentry, u8 ftype)
{
	return briefs_journal_dir_update(j, parent_ino, child_ino,
					dentry->d_name.name, dentry->d_name.len, 0, ftype);
}

static inline int briefs_journal_dir_del(struct briefs_journal *j, u64 parent_ino,
                                          struct dentry *dentry)
{
	return briefs_journal_dir_update(j, parent_ino, 0,
					dentry->d_name.name, dentry->d_name.len, 1, 0);
}

/* Log a newly allocated inode */
int briefs_journal_inode_alloc(struct briefs_journal *j, u64 ino,
                                umode_t mode, u32 nlink);

/* Log freeing of an inode */
int briefs_journal_inode_free(struct briefs_journal *j, u64 ino);

/* Log extent allocation */
int briefs_journal_extent_alloc(struct briefs_journal *j, u64 ino,
				 u64 offset, u64 phys_start,
				 u64 length, int extent_index);

/* Log extent free */
int briefs_journal_extent_free(struct briefs_journal *j, u64 ino,
			       u64 offset, u64 phys_start, u64 length);

/* Log inode metadata update (nlink, mode, size, timestamps) */
int briefs_journal_inode_update(struct briefs_journal *j,
				struct inode *inode);

/* Log allocation/free of a packed directory-trie page */
int briefs_journal_trie_alloc(struct briefs_journal *j, u64 abs_block);
int briefs_journal_trie_free(struct briefs_journal *j, u64 abs_block);

/* Log a complete 512-byte on-disk inode snapshot.
 *
 * Phase 3a (per-inode journal batching): This function defers the journal
 * write by copying the snapshot to binfo->pending_journal_snapshot, setting
 * has_pending_journal_snapshot and queueing the inode on the journal's
 * pending_snapshots list. The actual journal write happens at the next
 * journal sync entry (which drains the whole queue -- every commit covers
 * every snapshot whose op records it covers), at the O_SYNC/DIRSYNC inode
 * sync (briefs_flush_inode_pending_journal_snapshot), at evict, or at the
 * DSYNC exchange path (briefs_flush_pending_journal_snapshots).
 */
int briefs_journal_inode_full(struct briefs_journal *j, struct inode *inode,
                              const struct briefs_disk_inode *di);

/*
 * briefs_persist_and_journal_inode - persist a CPU inode to its on-disk block
 * and journal a full on-disk snapshot of it.  Bundles the persist +
 * cpu_inode_to_disk + journal_inode_full sequence repeated at every inode
 * metadata write site.  Returns the persist error; the journal snapshot is
 * built and logged only when persist succeeded (a persist failure leaves the
 * on-disk inode unchanged, so logging a newer snapshot would diverge it).
 *
 * Callers that propagate the error use the return value; callers that
 * historically discarded it should still discard but pr_warn_ratelimited on a
 * nonzero return so a swallowed persist EIO is at least logged.  Sites that
 * must suppress journaling during replay (briefs_xattr_free / briefs_xattr_set,
 * which guard on !journal->in_replay) keep their own guard and are NOT routed
 * here -- the wrapper journals unconditionally.
 */
static inline int briefs_persist_and_journal_inode(struct super_block *sb,
						    struct inode *vfs_inode,
						    struct briefs_inode *di,
						    bool sync)
{
	struct briefs_disk_inode disk_di;
	int ret;

	ret = briefs_persist_disk_inode(sb, vfs_inode->i_ino, di, sync);
	if (ret)
		return ret;
	briefs_cpu_inode_to_disk(di, &disk_di);
	briefs_journal_inode_full(briefs_sb(sb)->journal, vfs_inode, &disk_di);
	return 0;
}

/*
 * briefs_persist_and_journal_inode_warn - the discard variant: persist + journal
 * the inode, and on a persist failure pr_warn_ratelimited rather than propagate
 * (the historical call sites swallowed the error).  Centralizes the warn so the
 * ~10 discard sites don't each open-code it.  Always async (sync=false): the
 * discard path is never a replay/sync persist.
 */
static inline void briefs_persist_and_journal_inode_warn(struct super_block *sb,
							  struct inode *vfs_inode,
							  struct briefs_inode *di)
{
	if (briefs_persist_and_journal_inode(sb, vfs_inode, di, false))
		pr_warn_ratelimited("briefs: inode %lu persist+journal failed\n",
				    (unsigned long)vfs_inode->i_ino);
}

/*
 * briefs_journal_current_inode - journal a full snapshot of @inode's in-memory
 * disk inode.
 *
 * Bundles the cpu_inode_to_disk + journal_inode_full pair every metadata
 * mutator uses.  briefs_journal_inode_full() ignores a NULL journal and an
 * in-replay journal, so callers need no guard.
 */
static inline int briefs_journal_current_inode(struct briefs_journal *j,
					       struct inode *inode)
{
	struct briefs_disk_inode disk_di;

	briefs_cpu_inode_to_disk(&briefs_i(inode)->disk_inode, &disk_di);
	return briefs_journal_inode_full(j, inode, &disk_di);
}

/* Flush pending inode snapshots to the journal. Called at syscall boundaries
 * (e.g., end of setattr, fallocate, punch_hole) and by briefs_journal_sync()
 * to ensure all pending snapshots are durable before returning.
 */
int briefs_flush_pending_journal_snapshots(struct briefs_journal *j,
                                            struct super_block *sb);

/* Flush a specific inode's pending journal snapshot.
 * Called at syscall boundaries to ensure the deferred JRN_INODE_FULL
 * record is written to the journal before the syscall returns.
 */
int briefs_flush_inode_pending_journal_snapshot(struct briefs_journal *j,
                                                 struct inode *inode);

/* Log symlink target content inline */
int briefs_journal_symlink_data(struct briefs_journal *j, u64 ino,
                                u64 phys, const char *target,
                                size_t target_len);

/* Log the content of an inode's xattr block (crash-restore). */
int briefs_journal_xattr_data(struct briefs_journal *j, u64 ino,
			      u64 phys_block, u32 used_size,
			      const void *block_data);

/* Persist in-memory superblock fields back to the on-disk superblock */
int briefs_journal_sync_superblock(struct briefs_journal *j);

/*
 * Pin @bh in the journal-owned pinned metadata set (get_bh + store the bh).
 * Cheap, non-sleeping (owned_lock is a leaf spinlock).  Dedups by block number:
 * a block already pinned is skipped (no double get_bh).  Declared here (not in
 * briefs.h) because it takes the journal directly; the briefs_mark_buffer_dirty()
 * inline in briefs.h forward-declares it too.
 */
void briefs_journal_track_bh(struct briefs_journal *j, struct buffer_head *bh);

void briefs_journal_untrack_bh(struct briefs_journal *j, u64 block);

/*
 * Write back every block in the owned set per-buffer via
 * briefs_sync_dirty_buffer (loop-free, quiesce-on-EIO) and free the entries.
 * Returns 0 on success, -EIO if any metadata write failed (the errors= policy
 * is applied via briefs_handle_meta_write_error).  Replaces the coarse looping
 * sync_blockdev() at BrieFS's sync points.
 */
int briefs_journal_flush_owned(struct briefs_journal *j);

#endif /* _BRIEFS_JOURNAL_H */
