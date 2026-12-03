/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#ifndef _BRIEFS_H
#define _BRIEFS_H

/* Compat umbrella, also force-included by the Makefile ahead of every
 * compilation unit; included here first so briefs.h is self-contained. */
#include "compat/compat.h"

#include <linux/fs.h>
#include <linux/fs_parser.h>
#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/blk_types.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/unaligned.h>
#include <linux/atomic.h>
#include <linux/list.h>
#include <linux/xarray.h>
#include <linux/kobject.h>
#include <linux/lockdep.h>
#include <linux/preempt.h>
#include "briefs_alloc.h"

#include "briefs_format.h"

/*
 * LOCK ORDERING (to prevent deadlocks):
 *
 * BrieFS uses multiple fine-grained locks. To prevent AB-BA deadlocks,
 * all code must acquire locks in this order:
 *
 *   1. inode_block_lock (per-inode-block RMW mutex array)
 *   2. trie_lock (per-directory trie mutation lock)
 *   3. extent_lock (per-inode extent tree rwsem: exclusive for all mutators,
 *      shared for the unlocked tree reads the extent.c dispatch layer issues
 *      with trust_verified=false)
 *   4. alloc->lock (global allocator bitmap lock)
 *   5. xattr_sem (per-inode xattr chain semaphore)
 *   6. j->write_lock (global journal write lock)
 *
 * Related ordering facts outside the chain:
 * - inode_lock / inode_lock_shared (VFS) is always OUTER to extent_lock
 *   (fallocate, truncate, punch, buffered write hold it around the exclusive
 *   takes); writeback and mmap write faults take extent_lock without it.
 * - filemap_invalidate_lock_shared (page_mkwrite) is outer to extent_lock.
 * - extent_lock is NOT reader-recursive: never issue a trust_verified=false
 *   tree read (which takes it shared) while holding it.
 * - The journal's btree drain (briefs_btree_drain) must stay lock-free: it
 *   runs under j->write_lock, and taking any per-inode extent_lock there
 *   would invert the extent_lock -> j->write_lock order above.  It reads
 *   nodes without CRC verification, so it is not a torn-read surface.
 *
 * Violations create deadlock risks:
 * - alloc->lock -> extent_lock: briefs_fallocate used to do this (FIXED)
 * - j->write_lock -> alloc->lock: checkpoint used to do this (FIXED)
 *
 * EXCEPTION: xattr path (briefs_xattr_set, briefs_xattr_free):
 *   The xattr code takes xattr_sem BEFORE alloc->lock when allocating
 *   or freeing xattr blocks. This is a deliberate inversion because:
 *   - The xattr chain must be modified atomically under xattr_sem
 *   - Block allocation is needed to build the new chain
 *   - No other code path takes alloc->lock then xattr_sem
 *   This is safe because no other code path acquires alloc->lock and
 *   then waits for xattr_sem: the allocator never calls into xattr.
 *   Accepted rather than refactored (round 5 candidate): the new
 *   chain's shape, and therefore its block count, is only known after
 *   the existing entries are loaded under xattr_sem, so hoisting the
 *   allocation would need a speculative reservation that is itself an
 *   alloc->lock acquisition.
 *
 * When writing new code that takes multiple locks, verify the order matches
 * the above. When in doubt, hold locks for the shortest time possible and
 * release before acquiring a "later" lock in the order.
 *
 * Lockdep annotations are used to detect violations at runtime.
 */

/*
 * Lockdep annotations for BrieFS locks.
 * These help detect lock ordering violations at runtime.
 */
#ifdef CONFIG_LOCKDEP
#define BRIEFS_LOCKDEP_ASSERT_TAKE(lock, held_lock) \
	lockdep_assert_not_held(&(held_lock))

/* Assert that trie_lock is taken before extent_lock */
#define BRIEFS_LOCKDEP_ASSERT_TRIE_BEFORE_EXTENT(binfo) \
	do { \
		if (debug_locks) \
			lockdep_assert_held(&(binfo)->trie_lock); \
	} while (0)

/* Assert that extent_lock is taken before alloc->lock */
#define BRIEFS_LOCKDEP_ASSERT_EXTENT_BEFORE_ALLOC() \
	do { \
		if (debug_locks) \
			lockdep_assert_held(&alloc->lock); \
	} while (0)
#else
#define BRIEFS_LOCKDEP_ASSERT_TAKE(lock, held_lock) do { } while (0)
#define BRIEFS_LOCKDEP_ASSERT_TRIE_BEFORE_EXTENT(binfo) do { } while (0)
#define BRIEFS_LOCKDEP_ASSERT_EXTENT_BEFORE_ALLOC() do { } while (0)
#endif


/* Deferred free list for trie nodes - avoids holding trie_lock across I/O */
struct trie_free_list {
	u64 *refs;      /* Array of node refs to free */
	int count;      /* Number of refs collected */
	int cap;        /* Current capacity */
};

/* Trie free list helpers - defined in trie.c */
void trie_free_list_init(struct trie_free_list *list);
int trie_free_list_add(struct trie_free_list *list, u64 ref);
void trie_free_list_destroy(struct super_block *sb,
                             struct trie_free_list *list);

/* Trie operations - directory trie node allocation (uses data block allocator) */
int briefs_trie_create_root(struct super_block *sb, struct briefs_inode *di);
int briefs_trie_lookup(struct super_block *sb, struct briefs_inode *di,
                       const char *name, int name_len, u64 *found_ino, u8 *found_type);
int briefs_trie_insert(struct super_block *sb, struct briefs_inode *di,
                       const char *name, int name_len, u64 ino, u8 type);
int briefs_trie_remove(struct super_block *sb, struct briefs_inode *di,
                       const char *name, int name_len,
                       struct trie_free_list *to_free);
void briefs_trie_free_all(struct super_block *sb, struct briefs_inode *di);

/* Packed trie page helpers (briefs_trie_page.c) */
struct buffer_head *briefs_trie_read_page(struct super_block *sb, u64 node_ref,
                                          struct briefs_trie_page **page,
                                          struct briefs_trie_node **node);
/* Read a node through a caller-held buffer reference, reusing it when the
 * page does not change (walk hops mostly stay on one clustered page; see
 * trie_page.c).  *cbh pins the target page; caller brelse()s it once.
 */
int briefs_trie_read_page_cached(struct super_block *sb, u64 node_ref,
				 struct buffer_head **cbh,
				 struct briefs_trie_page **page,
				 struct briefs_trie_node **node);
struct buffer_head *briefs_trie_get_page(struct super_block *sb, u64 node_ref,
                                          struct briefs_trie_page **page,
                                          struct briefs_trie_node **node);
/* Whole-directory trie prefetch worker concurrency (defined in trie.c;
 * consumed by fill_super when creating bsi->trie_prefetch_wq). */
extern unsigned int trie_prefetch_depth;

/* @hint_abs: cluster tag for the partial-page pool entry (the owning
 * directory's trie root block; 0 when unknown); fresh pages themselves
 * always come from the top-down trie region allocator. */
u64 briefs_trie_alloc_node(struct super_block *sb, size_t name_len,
                           u64 hint_abs);
void briefs_trie_free_node(struct super_block *sb, u64 node_ref);
int briefs_trie_node_store_name(struct super_block *sb, u64 node_ref,
                                const char *name, size_t name_len);
/* Replay-only: rebuild a trie root on the page the window's final snapshot
 * pins, claiming the pinned slot without zeroing (see briefs_journal.h's
 * replay_pin_map).  Returns 0; *@adopted says whether the page served.
 */
int briefs_trie_adopt_root(struct super_block *sb, u64 pin_ref, bool *adopted);
int briefs_trie_page_init(struct super_block *sb, u8 depth, u8 byte_val,
                          u8 node_type, u64 *out_ref, u64 hint_abs);
void briefs_trie_cleanup_state(struct super_block *sb);
/* @hint: cluster tag of the page (the owning directory's trie root
 * block; 0 when unknown) - node allocation prefers same-tag pages. */
void briefs_trie_page_add_partial(struct super_block *sb, u64 block, u64 hint);
bool briefs_trie_page_has_room(struct briefs_trie_page *page);
int briefs_trie_seed_pool(struct super_block *sb, u64 root_ref);
/* Replay-only: mark every trie-page block reachable from @root_ref in the
 * journal's replay_trie_excluded set (see briefs_journal.h).
 */
int briefs_trie_mark_referenced_blocks(struct super_block *sb, u64 root_ref);
/* Whole-directory trie prefetch (cold-walk cascade): blocking-read every
 * page reachable from @root_ref into the buffer cache on the per-sb
 * prefetch workqueue, off the readdir critical path.  Read-only and
 * validated like seed_pool; silently bounded. */
void briefs_trie_prefetch_dir_async(struct super_block *sb, u64 root_ref);
/* Same, keyed by inode number: the kworker resolves the trie root with a
 * blocking inode-block read (the readdir emit path cannot yet read it). */
void briefs_trie_prefetch_ino_async(struct super_block *sb, u64 ino);
int briefs_trie_update_entry(struct super_block *sb, struct briefs_inode *di,
                            const char *name, size_t name_len,
                            u64 new_ino, u8 new_type);

/* Checkpoint of a trie iterator's settled post-emit state (pending == false,
 * i.e. exactly the state from which briefs_trie_iter_next() yields the entry
 * named by emit_idx).  Valid only for the generation it was captured under;
 * cleared wholesale on gen mismatch.  refs[]/flags[] are separate
 * allocations sized exactly to sp so the copies stay FORTIFY-clean
 * (a flexible-array tail of mixed u64/u8 cannot be __counted_by). */
struct trie_ckpt {
	u64 emit_idx;
	u64 gen;
	int sp;
	u64 *refs;	/* kmalloc'd copy of stack[0..sp) */
	u8 *flags;	/* kmalloc'd copy of leaf_emitted[0..sp) */
};

/* One direct-mapped slot of the trie iterator's revisit table. */
struct trie_visit_slot {
	u64 ref;
	u32 visits;
	u32 pad;
};

/* Trie iterator for readdir - depth-first walk yielding leaves */
struct trie_iter {
	u64 *stack;
	u8 *leaf_emitted;
	int sp;
	int cap;
	/* Per-entry flag: 1 if this stack entry had its leaf emitted.
	 * Used so that when an INTERM+NODE_STATUS_LEAF node is re-pushed
	 * after emitting its own leaf, we can skip re-emission on re-visit.
	 * Only valid for entries where stack[i] != 0 (sp entries). */
	/* One-entry re-emit buffer: when dir_emit fails in briefs_readdir,
	 * the entry already consumed from the trie is saved here so it
	 * can be returned on the next briefs_trie_iter_next call. */
	bool pending;
	u64 pending_ino;
	u8 pending_type;
	u8 pending_name_buf[BRIEFS_NAME_LEN + 1];
	int pending_name_len;
	u64 gen;               /* generation of the trie when iterator was created */
	u64 emit_idx;          /* # real (non-dot) entries already emitted == index
				* of the next real entry the iterator will yield.
				* Used to detect a telldir/seekdir to a non-linear
				* ctx->pos and re-position the iterator. */
	u64 visited;           /* nodes read so far this iteration (cyclic-trie
				* backstop; see briefs_trie_iter_next)
				*/
	u64 visit_cap;         /* 0 = unset; lazily computed on first _next call */
	/* Ref-keyed revisit backstop (see trie_iter_note_visit in trie.c):
	 * a healthy walk segment visits any node ref at most 3 times, so a
	 * ref seen TRIE_REF_MAX_VISITS times is corrupt/cyclic trie
	 * amplification -- detected here in microseconds instead of
	 * burning down the fs-size-proportional visit_cap above (~66s on a
	 * large fs; the stack stays bounded during the burn, so the
	 * iterator-stack cap cannot catch it).  Lazily allocated once a
	 * walk segment exceeds TRIE_VISIT_ENGAGE node reads; dropped
	 * wherever iter->visited resets, since a seek or re-init
	 * legitimately revisits refs.
	 */
	struct trie_visit_slot *vslots;
	bool vtbl_failed;      /* table allocation failed: counting disabled */
	/* Checkpoints of the settled post-emit walk state, captured every
	 * ckpt_stride emitted entries so briefs_trie_iter_seek() can restore
	 * the nearest one below a seekdir target and skip < ckpt_stride
	 * entries instead of re-walking from the root.  Valid only for gen;
	 * cleared wholesale on a generation mismatch.  Recording is
	 * best-effort: on ENOMEM or a full budget seeks degrade to the old
	 * full-skip path. */
	struct trie_ckpt **ckpts;
	int ckpt_cnt;          /* number of live checkpoints (sorted by emit_idx) */
	int ckpt_cap;          /* allocated slots in ckpts[] */
	u64 ckpt_stride;       /* emit entries between checkpoints; doubles when
				* TRIE_CKPT_MAX / TRIE_CKPT_BUDGET is hit */
	size_t ckpt_bytes;     /* bytes currently held in checkpoint blobs */
};

struct trie_iter *briefs_trie_iter_alloc(void);
void briefs_trie_iter_free(struct trie_iter *iter);
void briefs_trie_iter_init(struct trie_iter *iter, struct briefs_inode *di, u64 gen);
int briefs_trie_iter_next(struct super_block *sb, struct trie_iter *iter, u64 current_gen, u64 *ino, u8 *type, char *name_buf, int *name_len);
void briefs_trie_ckpt_clear(struct trie_iter *iter);
void briefs_trie_ckpt_record(struct trie_iter *iter);
void briefs_trie_iter_seek(struct trie_iter *iter, struct super_block *sb,
			   struct briefs_inode *di, u64 current_gen, u64 target);

/*
 * Packed directory-trie entries store only a 2-byte little-endian length
 * prefix followed by the name bytes.  The constants below describe the
 * accounting used for directory size updates.
 */
#define BRIEFS_DIR_ENTRY_PREFIX_LEN 2

/* VFS inode type macros */
#define BRIEFS_S_IFMT   0170000  /* type of file */
#define BRIEFS_S_IFSOCK 0140000  /* socket */
#define BRIEFS_S_IFLNK  0120000  /* symbolic link */
#define BRIEFS_S_IFREG  0100000  /* regular file */
#define BRIEFS_S_IFBLK  0060000  /* block device */
#define BRIEFS_S_IFDIR  0040000  /* directory */
#define BRIEFS_S_IFCHR  0020000  /* character device */
#define BRIEFS_S_IFIFO  0010000  /* FIFO */

#define BRIEFS_S_ISOCK(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFSOCK)
#define BRIEFS_S_ISLNK(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFLNK)
#define BRIEFS_S_ISREG(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFREG)
#define BRIEFS_S_ISBLK(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFBLK)
#define BRIEFS_S_ISDIR(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFDIR)
#define BRIEFS_S_ISCHR(m)  (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFCHR)
#define BRIEFS_S_ISFIFO(m) (((m) & BRIEFS_S_IFMT) == BRIEFS_S_IFIFO)

/* VFS structures */

/* Per-mount flags set from mount options (briefs_super.c fs_context parser). */
#define BRIEFS_MF_DEBUG      0x1   /* -o debug: create the debugfs tree + count stats */
#define BRIEFS_MF_NORECOVERY 0x2   /* -o norecovery: skip journal replay; requires ro mount */
#define BRIEFS_MF_ERRORS_CONT  0x4   /* -o errors=continue */
#define BRIEFS_MF_ERRORS_PANIC 0x8   /* -o errors=panic */
#define BRIEFS_MF_ERROR_FS     0x10  /* filesystem has seen a metadata write error */
#define BRIEFS_MF_SHUTDOWN     0x20  /* filesystem is being/has been shut down */

/* Shutdown ioctl (XFS_IOC_GOINGDOWN / F2FS_IOC_SHUTDOWN) flags. */
#define BRIEFS_IOC_GOINGDOWN _IOR('X', 125, __u32)
#ifndef XFS_FSOP_GOING_FLAGS_DEFAULT
#define XFS_FSOP_GOING_FLAGS_DEFAULT    0x0
#endif
#ifndef XFS_FSOP_GOING_FLAGS_LOGFLUSH
#define XFS_FSOP_GOING_FLAGS_LOGFLUSH 0x1
#endif
#ifndef XFS_FSOP_GOING_FLAGS_NOLOGFLUSH
#define XFS_FSOP_GOING_FLAGS_NOLOGFLUSH 0x2
#endif

/* Values for the errors= mount option. Default (0) is remount-ro. */
enum briefs_errors_policy {
	BRIEFS_ERRORS_RO,
	BRIEFS_ERRORS_CONTINUE,
	BRIEFS_ERRORS_PANIC,
};

/*
 * Best-effort per-superblock operation counters. Only incremented when
 * BRIEFS_MF_DEBUG is set (via briefs_stat_inc, a no-op branch otherwise), so a
 * non-debug mount pays nothing. Reads are racy/indicative — fine for debugfs.
 */
struct briefs_stats {
	atomic64_t data_alloc_calls;
	atomic64_t data_free_calls;
	atomic64_t inode_alloc_calls;
	atomic64_t inode_free_calls;
	atomic64_t journal_records;
	atomic64_t journal_checkpoints;
	atomic64_t journal_replay_records;
	atomic64_t btree_splits;
	atomic64_t btree_extents_added;
	atomic64_t btree_extents_freed;
	atomic64_t dir_adds;
	atomic64_t dir_dels;
	atomic64_t truncate_calls;
	atomic64_t fallocate_calls;
	atomic64_t punch_holes;
};

/* Per-CPU node-verification counters (-o debug observability, debugfs "stats"):
 * full = magic+CRC verifications performed, skip = reads served by the
 * BH_Verified memoization in btree_read_node().  Percpu because the skip
 * increment sits on the DIO read hot path; debugfs sums across CPUs.
 */
struct briefs_verify_stats {
	u64 full;
	u64 skip;
};

struct briefs_sb_info {
	__u64 data_blocks;
	__u64 free_data_blocks;
	__u64 num_inodes;
	__u64 free_inodes;
	struct briefs_superblock *sb;
	struct buffer_head *sb_bh;       /* superblock buffer_head, released on unmount */
	struct block_device *bdev;
	struct briefs_alloc alloc;          /* data block allocator (3-level bitmap pyramid) */
	struct briefs_alloc inode_alloc;    /* inode allocator (3-level bitmap pyramid) */
	struct briefs_journal *journal;  /* transaction journal (dynamically allocated) */
	struct list_head sb_list;        /* link on the global briefs_sb_list */
	unsigned long mount_flags;      /* BRIEFS_MF_* */
	struct briefs_stats stats;      /* -o debug counters */
	struct briefs_verify_stats __percpu *verify_stats; /* node-verify counters */
	struct dentry *debugfs_dir;     /* per-sb debugfs dir, NULL unless -o debug */
	struct kobject s_kobj;          /* per-sb sysfs kobject, embedded in bsi */
	u64 mount_jiffies;              /* time of mount, for debugfs/sysfs/proc */
	struct mutex inode_block_locks[BRIEFS_INODE_BLOCK_LOCKS]; /* serialize RMW on shared inode blocks */
	atomic_t btree_error_count;     /* circuit breaker for btree checksum errors */
	/* Whole-directory trie prefetch workqueue (cold-walk cascade; see
	 * briefs_trie_prefetch_dir_async in trie.c).  Allocated at mount,
	 * destroyed at put_super BEFORE any fs state teardown so its workers
	 * -- which blocking-read trie pages via the sb -- always complete
	 * first.  NULL when allocation failed or the sb is being torn down;
	 * every queueing site checks for NULL. */
	struct workqueue_struct *trie_prefetch_wq;
};

/* briefs_inode_info - our inode info */
struct briefs_inode_info {
	struct inode vfs_inode;
	struct briefs_inode disk_inode;
	u64 inode_number;
	seqcount_t extent_seq;   /* protects disk_inode extent fields */
	struct mutex trie_lock;    /* protects directory trie structure */
	/* Serializes extent-tree mutation (all mutators hold it exclusive) and,
	 * since it became an rwsem, also bounds lockless tree reads: the extent.c
	 * dispatch layer holds it shared around every trust_verified=false
	 * descent.
	 */
	struct rw_semaphore extent_lock;
	struct rw_semaphore xattr_sem;  /* serializes xattr block read/modify/free */
	u64 trie_gen;            /* generation counter for trie modifications */
	/*
	 * cached_max_end: running max of (extent.offset + extent.len) over all
	 * extents, in blocks. Protected by extent_seq (same as the disk_inode
	 * extent fields). 0 means "unknown/empty" -> briefs_get_block must NOT
	 * use the fast path. Overstatement is safe (fast path just fires less);
	 * understatement would make a mapped block look unmapped (read returns
	 * 0 = data loss), so it must be updated at every extent-growth site.
	 */
	u64 cached_max_end;
	/*
	 * Unwritten-extent metadata reservation (in-memory only, ext4-style count
	 * shield; see briefs_raise_unwritten_reserve in alloc.c).  Protected by
	 * bsi->alloc.lock.  unwritten_res_blocks counts the unwritten data blocks
	 * this reserve covers; meta_reserve is the count currently held in the
	 * global bsi->alloc.meta_shield for this inode.  Both 0 on a normal file
	 * with no outstanding fallocated unwritten extents.
	 */
	u64 unwritten_res_blocks;
	u64 meta_reserve;
	/*
	 * Set once the directory's partial-page pool has been seeded from the
	 * on-disk trie during journal replay, so we walk each dir's trie at most
	 * once. Only consulted while the journal's in_replay flag is set; ignored
	 * on the live (post-mount) path, which keeps the pool lazy as before.
	 */
	bool trie_pool_seeded;
	/*
	 * Pending journal snapshot for write batching (Phase 3a).
	 * When briefs_journal_inode_full() is called, the snapshot is copied here
	 * and has_pending_journal_snapshot is set, rather than immediately writing
	 * to the journal. The pending snapshot is flushed when this inode is
	 * fsynced with O_SYNC/DIRSYNC (briefs_journal_inode_sync()), when it is
	 * evicted, and -- critically -- at the top of every journal sync,
	 * which drains the whole queue (see struct briefs_journal's
	 * pending_snapshots list). Without the sync-entry flush, a snapshot
	 * queued by one inode's metadata op could sit unflushed while a
	 * DIFFERENT inode's fsync commits the op's other records
	 * (extent frees, xattr data); replay would then rebuild that window
	 * from a stale pre-op inode_full or none at all, resurrecting freed
	 * xattr chains (generic/066 family). This coalesces multiple
	 * JRN_INODE_FULL records for the same inode into one journal write.
	 *
	 * While the flag is set, pending_snap_list links this inode into the
	 * journal's pending_snapshots list. The slot, the flag and the list
	 * membership are all owned by the journal's pending_snap_lock: the
	 * sync-entry flush copies the snapshot and unlinks under that lock
	 * (so the inode cannot be freed underneath it -- briefs_free_inode
	 * takes the same lock) and only then writes the record, holding no
	 * inode pointer across the sleeping write.
	 */
	struct briefs_disk_inode pending_journal_snapshot;
	bool has_pending_journal_snapshot;
	struct list_head pending_snap_list;
	/*
	 * Materialization stamp counter (see the snapshot_seq comment in
	 * briefs_format.h): bumped once per journal capture
	 * (briefs_snapshot_disk_inode) and once per direct-slot persist
	 * (briefs_persist_disk_inode), so every durable copy of this
	 * inode's image carries a unique, strictly-increasing version.
	 * Rebased to the loaded image's stamp at read_inode; zero in
	 * freshly created inodes (their first materialization stamps 1).
	 */
	atomic64_t snap_stamp;
	/*
	 * Per-inode dirty-node tracking (P1): the set of this inode's B+tree
	 * node blocks dirtied since the last drain. btree_commit_node() records
	 * every node it dirties here, so briefs_journal_inode_full() can make
	 * its pre-snapshot drain touch exactly the dirtied blocks instead of
	 * walking the whole tree (the old O(E) briefs_btree_drain). Indices
	 * are node block numbers; entries are (void *)1 (the block number is
	 * the index). Guarded by btree_dirty_lock, which is a leaf lock taken
	 * under extent_lock (mutators) and under j->write_lock (the drain) --
	 * it must never acquire anything else. btree_dirty_degraded is set
	 * when an xa_store fails; the next drain then falls back to the
	 * conservative full-tree walk (the set may have lost entries), so the
	 * tracked set is always a superset of what the drain covers. Entries
	 * are cleared only by the drain, and the drain at evict guarantees a
	 * reloaded inode never sees dirty-but-undrained nodes from a previous
	 * incarnation.
	 */
	struct xarray btree_dirty_nodes;
	struct mutex btree_dirty_lock;
	bool btree_dirty_degraded;
};

/* yanked from the xiafs module, which in turn was yanked from minix */
static inline struct briefs_sb_info *briefs_sb(struct super_block *sb) {
	return sb->s_fs_info;
}

static inline struct briefs_inode_info *briefs_i(struct inode *inode) {
	return container_of(inode, struct briefs_inode_info, vfs_inode);
}

/*
 * extent_seq is a raw seqcount_t guarding the on-disk inode's in-memory extent
 * fields (inline array, flags, counts, cached_max_end). Writers mutate it from
 * process context under either inode_lock (inline-data paths) or extent_lock
 * (tree paths) -- two lock classes, so no single seqcount_mutex_t fits. A raw
 * seqcount writer must run with preemption disabled: under CONFIG_PROVE_LOCKING
 * write_seqcount_begin() asserts this (include/linux/seqlock.h
 * __seqprop_assert -> lockdep_assert_preemption_disabled). Every writer
 * critical section here is pure in-memory mutation (no sleeping), so wrap the
 * begin/end pair in preempt_disable/enable. Lockless readers (extent.c,
 * iomap.c) retry on the odd sequence exactly as before.
 */
static inline void briefs_extent_write_begin(struct briefs_inode_info *binfo)
{
	preempt_disable();
	write_seqcount_begin(&binfo->extent_seq);
}

static inline void briefs_extent_write_end(struct briefs_inode_info *binfo)
{
	write_seqcount_end(&binfo->extent_seq);
	preempt_enable();
}

/*
 * Take extent_lock shared around a btree tree read. All node mutators hold the
 * lock exclusive, so a reader holding it shared can never observe a node
 * between the in-place b_data edit and btree_commit_node()'s checksum store,
 * and the root block cannot be freed and reused mid-descent. Do NOT call
 * while already holding the lock (shared or exclusive): the rwsem is not
 * reader-recursive and this self-deadlocks. trust_verified=false at the
 * extent.c dispatch layer is exactly the discriminator -- callers holding
 * extent_lock pass true and must not use these.
 */
static inline void briefs_extent_read_lock(struct briefs_inode_info *binfo)
{
	down_read(&binfo->extent_lock);
}

static inline void briefs_extent_read_unlock(struct briefs_inode_info *binfo)
{
	up_read(&binfo->extent_lock);
}

/*
 * Return the mutex that serializes read-modify-write cycles on the inode block
 * holding @ino.  BrieFS packs 8 inodes per 4K block; concurrent writeback of
 * different inodes in the same block must not interleave or the copy-back can
 * overwrite a sibling inode's slot (generic/048 sync+shutdown size bug).
 */
static inline struct mutex *briefs_inode_block_lock(struct super_block *sb,
                                                    u64 ino)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);
	u64 block = (ino - 1) / (sb->s_blocksize / BRIEFS_INODE_SIZE);
	return &bsi->inode_block_locks[block % BRIEFS_INODE_BLOCK_LOCKS];
}

/*
 * Data region base (absolute block of rel 0).  Derived from the
 * allocator pool position for every pre-resize image
 * (trie_node_pool_start + trie_blocks_used); the offline resize tool
 * relocates/rebuilds the pool, which would move the derived value, so
 * a resized volume carries an explicit data_region_start gated by
 * BRIEFS_FEATURE_INCOMPAT_DATA_START.  Zero = not present = derive.
 * Every extent phys, trie ref, and xattr block is absolute, so this
 * base must never move on an existing volume (resize-tool-plan.md).
 */
static inline u64 briefs_data_region_start(struct briefs_superblock *sb)
{
	u64 explicit_start = le64_to_cpu(sb->data_region_start);

	if (explicit_start)
		return explicit_start;
	return le64_to_cpu(sb->trie_node_pool_start) +
	       le64_to_cpu(sb->trie_blocks_used);
}

/* Convert data-relative block to absolute block number */
static inline u64 data_to_abs(struct briefs_superblock *sb, u64 rel_block)
{
	return briefs_data_region_start(sb) + rel_block;
}

/* Convert absolute block number back to data-relative */
static inline u64 abs_to_data(struct briefs_superblock *sb, u64 abs_block)
{
	return abs_block - briefs_data_region_start(sb);
}

/* Convenience: first block of the inode table on disk */
static inline u64 briefs_inode_table_start(struct briefs_superblock *sb)
{
	return le64_to_cpu(sb->inode_table_offset);
}

/*
 * Region 1's capacity in inodes: the table runs from
 * inode_table_offset up to eat_offset (the EAT block follows the
 * table in the mkfs layout; the EAT is dead metadata but its offset
 * is fixed, making the boundary a stable derivation with no extra
 * superblock field).
 */
static inline u64 briefs_inode_table_region1_count(struct briefs_superblock *sb,
						   u64 inodes_per_block)
{
	return (le64_to_cpu(sb->eat_offset) -
		le64_to_cpu(sb->inode_table_offset)) * inodes_per_block;
}

/*
 * Absolute inode-table block holding @ino, for the one- or two-arm
 * layout.  Region 1 (inos 1..S) is at inode_table_offset; when
 * inode_table_offset2 is set (BRIEFS_FEATURE_INCOMPAT_ITABLE2, the
 * resize tool's inode-map extension), inos beyond S live at the
 * second region: existing inodes keep their addresses, so NFS
 * generation-based handles stay valid.  The region-relative index
 * (what briefs_inode_block_lock hashes) is returned via @rel_index
 * when non-NULL; the lock hash is consistent within a region, and
 * cross-region sharing of one mutex is harmless false contention.
 */
static inline u64 briefs_inode_table_block(struct briefs_superblock *sb,
					   u64 ino, u64 inodes_per_block,
					   u64 *rel_index)
{
	u64 idx = ino - 1;
	u64 region1 = briefs_inode_table_region1_count(sb, inodes_per_block);

	if (sb->inode_table_offset2 && idx >= region1) {
		if (rel_index)
			*rel_index = idx - region1;
		return le64_to_cpu(sb->inode_table_offset2) +
		       (idx - region1) / inodes_per_block;
	}
	if (rel_index)
		*rel_index = idx;
	return le64_to_cpu(sb->inode_table_offset) + idx / inodes_per_block;
}

#ifdef __KERNEL__

/* Inode operations */
extern const struct inode_operations briefs_dir_inode_ops;
extern const struct inode_operations briefs_file_inode_ops;
extern const struct inode_operations briefs_symlink_inode_ops;

/* Extended-attribute handlers (user/trusted/security), wired to sb->s_xattr. */
extern const struct xattr_handler * const briefs_xattr_handlers[];

/* File operations */
extern const struct file_operations briefs_dir_operations;
extern const struct file_operations briefs_file_operations;

/* address_space_operations */
extern const struct address_space_operations briefs_iomap_aops;

/* Select the regular-file data-path aops (iomap). */
const struct address_space_operations *briefs_get_file_aops(void);

/* mmap: wires a custom vm_ops with .page_mkwrite. */
int briefs_file_mmap(struct file *file, struct vm_area_struct *vma);

/* super_operations */
extern const struct super_operations briefs_super_ops;
extern const struct export_operations briefs_export_ops;

/* Forward declarations for fs_context API. */
struct fs_context;
struct fs_parameter;
struct fs_parameter_spec;

extern const struct fs_parameter_spec briefs_param_spec[];

/* Fill superblock - entry point for mount */
int briefs_fill_super(struct super_block *sb, struct fs_context *fc);

/* fs_context lifecycle helpers (briefs_super.c). */
int briefs_init_fs_context(struct fs_context *fc);

/*
 * Observability surfaces (briefs_debug.c / briefs_sysfs.c / briefs_proc.c).
 *
 * debugfs: per-sb tree under /sys/kernel/debug/briefs/<s_id>/, gated to -o debug.
 * sysfs:   per-sb attrs under /sys/fs/briefs/<s_id>/, always on.
 * /proc:   /proc/fs/briefs/mounts index, always on.
 * Mount-option parsing (briefs_parse_param / briefs_init_fs_context) populates
 * bsi->mount_flags; briefs_show_options emits them. The per-sb list
 * (briefs_sb_list) lets /proc and the module enumerate live mounts.
 */
int briefs_show_options(struct seq_file *seq, struct dentry *root);

int briefs_debugfs_init(void);          /* module init: create /sys/kernel/debug/briefs */
void briefs_debugfs_exit(void);         /* module exit */
int briefs_debugfs_add_sb(struct super_block *sb);   /* fill_super: per-sb dir (if -o debug) */
void briefs_debugfs_remove_sb(struct super_block *sb); /* put_super: remove per-sb dir */

int briefs_sysfs_init(void);            /* module init: create /sys/fs/briefs kobj */
void briefs_sysfs_exit(void);           /* module exit */
int briefs_sysfs_add_sb(struct super_block *sb);    /* fill_super: per-sb kobj + attrs */
void briefs_sysfs_remove_sb(struct super_block *sb); /* put_super: remove per-sb kobj */

int briefs_proc_init(void);            /* module init: create /proc/fs/briefs/mounts */
void briefs_proc_exit(void);           /* module exit */

void briefs_sb_list_add(struct briefs_sb_info *bsi);   /* fill_super: link on global list */
void briefs_sb_list_del(struct briefs_sb_info *bsi);   /* put_super: unlink */

/* Partial directory-trie page count for the debugfs trie_pool file. */
unsigned int briefs_trie_pool_depth(struct super_block *sb);

/* Inode operation prototypes */
struct inode *briefs_iget(struct super_block *sb, u64 ino);
struct inode *briefs_iget_with_gen(struct super_block *sb, u64 ino, u32 gen);
struct inode *briefs_alloc_vfs_inode(struct super_block *sb);
void briefs_free_inode(struct inode *inode);
u64 briefs_alloc_inode(struct super_block *sb);
void briefs_free_inode_num(struct super_block *sb, u64 ino);
void briefs_free_inode_data(struct inode *inode);
int briefs_read_extent(struct super_block *sb, struct briefs_inode *di, int index, struct briefs_extent *ext);

/* Find the extent covering logical block @iblock. Dispatches on InodeFlagIndexed
 * (B+ tree lookup) vs inline-only (inline array scan). @trust_verified forwards
 * the locking contract: true = the caller holds extent_lock exclusive; false =
 * the extent.c dispatcher takes the lock shared around the descent.
 * Returns 0 and fills *ext, -ENOENT if no extent covers @iblock, -EIO on a
 * read/checksum failure. */
int briefs_inode_lookup_iblock(struct super_block *sb, struct briefs_inode_info *binfo,
			       u64 iblock, struct briefs_extent *ext, bool trust_verified);

/* Lower-bound: first extent with offset > @iblock (bounds a hole at @iblock on
 * the right). 0 + *ext, -ENOENT if none (hole to EOF), or -EIO. */
int briefs_next_extent(struct super_block *sb, struct briefs_inode_info *binfo,
		       u64 iblock, struct briefs_extent *ext, bool trust_verified);

/*
 * Collect the inode's whole extent index, in offset order, into a freshly
 * kvmalloc'd array (NULL iff *@n == 0).  Returns 0, -ENOMEM, or -EIO.
 */
int briefs_collect_all_extents(struct super_block *sb, struct briefs_inode *di,
			       struct briefs_extent **exts, int *n);

/*
 * Rebuild the extent index from @exts[0..n-1] (sorted, non-overlapping).
 * Frees the old tree NODE blocks; the referenced data blocks stay allocated.
 * Caller holds extent_lock.
 */
int briefs_rebuild_extent_list(struct super_block *sb,
			       struct briefs_inode_info *binfo,
			       struct briefs_extent *exts, int n);

/* Convert the unwritten blocks in [start_blk, end_blk) of the extent covering
 * @start_blk to written, splitting the extent so un-written wings stay unwritten
 * (read as zeros).  Caller holds binfo->extent_lock.  Returns 0 if an extent
 * covered @start_blk, -ENOENT otherwise.
 */
int briefs_convert_unwritten_range(struct inode *inode, u64 start_blk,
				   u64 end_blk);

/* Convert every unwritten extent in [start_blk, end_blk) to written (splitting
 * each so un-written wings stay unwritten).  Takes binfo->extent_lock
 * internally.  Use when only the overall range is known (e.g. DIO end_io);
 * briefs_convert_unwritten_range converts only the single covering extent.
 * Returns 0 or -EIO. */
int briefs_convert_unwritten_range_iter(struct inode *inode, u64 start_blk,
					u64 end_blk);

int briefs_append_extent(struct super_block *sb, struct briefs_inode *di, struct briefs_extent *ext);
int briefs_append_extent_nojournal(struct super_block *sb, struct briefs_inode *di,
                                    struct briefs_extent *ext);
void briefs_free_blocks_range(struct briefs_sb_info *bsi, u64 phys_start, u64 len);
int briefs_trim_fs(struct super_block *sb, struct fstrim_range *range);
int briefs_write_inode(struct inode *inode, struct writeback_control *wbc);
int briefs_inode_sync(struct inode *inode);
int briefs_promote_inline_data(struct inode *inode);
void briefs_zero_eof_tail(struct address_space *mapping, loff_t eof);
void briefs_inline_zero(struct briefs_inode_info *binfo, loff_t from,
			loff_t to);
void briefs_inline_set_size(struct briefs_inode_info *binfo,
			    loff_t new_size, bool zero_grow);

/*
 * Offset-keyed B+ tree extent index (briefs_btree.c).
 *
 * An inode is either inline-only (InodeFlagIndexed clear, extent_inline_base==0,
 * up to 8 extents kept sorted in inline_extents[]) or tree-backed (InodeFlagIndexed
 * set, extent_inline_base == root block, num_extents_inline==0, all extents live in
 * the leaves of a B+ tree keyed by briefs_disk_extent.offset). The 9th extent
 * spills inline->tree.
 *
 * All mutators require the caller to hold binfo->extent_lock exclusive; the
 * tree's root pointer (extent_inline_base) and the inline array are published
 * under binfo->extent_seq. Every split marks all affected node buffers dirty
 * BEFORE publishing a new root pointer, so the lock-free drain
 * (briefs_btree_drain) that runs before the JRN_INODE_FULL snapshot syncs a
 * complete, consistent tree.  Every tree READ is serialized against
 * mutators too: callers holding extent_lock pass trust_verified=true to the
 * extent.c dispatch layer; unlocked callers pass false and the dispatcher
 * takes the lock shared around the whole descent (root snapshot included).
 */

/* Lookup the extent covering logical block @iblock. Returns 0 and fills *ext,
 * -ENOENT if no extent covers it, -EIO on read/checksum failure. trust_verified
 * selects the locking contract: true = caller holds extent_lock exclusive;
 * false = the extent.c dispatcher holds the lock shared around the descent.
 * Node verification is memoized via BH_Verified either way.
 */
int briefs_btree_lookup(struct super_block *sb, u64 root_block, u64 iblock,
			struct briefs_extent *ext, bool trust_verified);

/* Lower-bound: find the first extent with offset > @iblock (the extent that
 * bounds a hole at @iblock on the right). Returns 0 + *ext, -ENOENT if none (hole
 * runs to EOF), or -EIO. trust_verified as in briefs_btree_lookup. */
int briefs_btree_next_extent(struct super_block *sb, u64 root_block, u64 iblock,
			     struct briefs_extent *ext, bool trust_verified);

/* Insert @ext into the index (caller holds extent_lock). Performs sorted insert
 * (inline or tree), merge-with-offset-neighbor, inline->tree spill, and B+ tree
 * split with root growth. Updates cached_max_end. Returns 0 or -errno. */
int briefs_btree_insert_locked(struct super_block *sb, struct briefs_inode *di,
				struct briefs_extent *ext);

/* Visit every extent in ascending offset order. For inline-only inodes walks the
 * inline array; for tree-backed inodes descends to the leftmost leaf and follows
 * next_leaf. Stops early if @cb returns negative. Returns 0 or -errno.
 * Caller holds extent_lock exclusive.
 */
int briefs_btree_for_each_extent(struct super_block *sb, struct briefs_inode *di,
				 int (*cb)(const struct briefs_extent *ext,
					   void *ctx),
				 void *ctx);

/* Same walk for callers NOT holding extent_lock (getattr, post-unlock i_blocks
 * recompute): takes the lock shared around the whole descent so the tree
 * cannot be mutated -- and no node freed and reused -- mid-walk. Callers
 * holding the lock use briefs_btree_for_each_extent directly (down_read on a
 * lock already held self-deadlocks). Takes the briefs_inode_info, not the
 * embedded disk inode, so the locked object and the walked image always match.
 */
int briefs_btree_walk_extents_unlocked(struct super_block *sb,
				       struct briefs_inode_info *binfo,
				       int (*cb)(const struct briefs_extent *ext,
						 void *ctx),
				       void *ctx);

/* briefs_sum_len_cb - for_each callback accumulating extent length (in blocks)
 * into the u64 @ctx points at. */
static inline int briefs_sum_len_cb(const struct briefs_extent *ext, void *ctx)
{
	u64 *blocks = ctx;
	*blocks += ext->len;
	return 0;
}

/*
 * briefs_compute_i_blocks - compute number of 512-byte sectors used by the
 * data blocks described by an inode's extents. Sums each extent's length in a
 * single in-order walk of the B+ tree (or the inline array for inline-only
 * inodes): O(E), no per-extent chain re-walk.  A static inline in the header so
 * the i_blocks recompute at every write/truncate/setattr site can be inlined.
 * Caller holds extent_lock exclusive.
 */
static inline u64 briefs_compute_i_blocks(struct super_block *sb,
                                           struct briefs_inode *di)
{
	struct { u64 blocks; } acc = { .blocks = 0 };

	briefs_btree_for_each_extent(sb, di, briefs_sum_len_cb, &acc);
	return acc.blocks * (BRIEFS_BLOCK_SIZE / 512);
}

/* Same, for callers NOT holding extent_lock (getattr, the i_blocks recompute
 * at sites that already dropped the lock, inode read paths): the walk takes
 * the lock shared.
 */
static inline u64 briefs_compute_i_blocks_unlocked(struct super_block *sb,
						   struct briefs_inode_info *binfo)
{
	struct { u64 blocks; } acc = { .blocks = 0 };

	briefs_btree_walk_extents_unlocked(sb, binfo, briefs_sum_len_cb, &acc);
	return acc.blocks * (BRIEFS_BLOCK_SIZE / 512);
}

/* Remove every extent overlapping [start,end) from a tree-backed inode, freeing
 * the data blocks in the overlap. Empty leaves are freed and dropped from their
 * parents (no rebalancing). An extent straddling @end is split: its head removed,
 * its tail [end, ...) re-inserted with data kept. Recomputes cached_max_end.
 * Caller holds extent_lock. No-op (returns 0) for inline-only inodes.
 * @modified is set true iff any extent overlapped [start,end) (a block was
 * freed or an extent split) -- the mapping changed even when num_extents_total
 * is unchanged (e.g. an interior split keeps the count). Must be non-NULL.
 * @blocks_freed (non-NULL) receives the total number of data blocks freed, so
 * the caller can decrement i_blocks in O(1) instead of a full O(E) recompute. */
int briefs_btree_delete_range(struct super_block *sb, struct briefs_inode *di,
			      u64 start, u64 end, bool *modified,
			      u64 *blocks_freed);

/* Free every data block referenced by the inode's extents AND every tree node
 * block (leaves + internal levels). Caller holds extent_lock. */
void briefs_btree_free_all(struct super_block *sb, struct briefs_inode *di);

/* Free every B-tree NODE block (leaves + internal levels) but leave the data
 * extent blocks allocated, so a truncate/punch rebuild can re-insert the kept
 * extents. No-op for inline-only inodes. Caller holds extent_lock. */
void briefs_btree_free_nodes_only(struct super_block *sb, struct briefs_inode *di);

/* Lock-free (by necessity: runs under j->write_lock, where taking the
 * per-inode extent_lock would invert the extent_lock -> j->write_lock order):
 * sync every dirty B-tree node reachable from @root_block. Used by the
 * journal snapshot ordering (must run before JRN_INODE_FULL). Reads node
 * headers without CRC verification (not a torn-read surface). Bounded by
 * @max_nodes as a guard against corrupt/cyclic trees.
 * Returns 0 on success, -EIO if any node write failed. */
int briefs_btree_drain(struct super_block *sb, u64 root_block, u64 max_nodes);

/* Per-inode dirty-node tracking (P1): btree_commit_node() records each node
 * it dirties in binfo->btree_dirty_nodes. briefs_btree_drain_dirty() drains
 * exactly that set (walk-equivalent: sb_bread + write-error check, no sync --
 * durability comes from the journal's owned-buffer flush) and clears it, so
 * briefs_journal_inode_full() no longer walks the whole tree per snapshot.
 * The set is a superset tracker: every node the JRN_INODE_FULL snapshot can
 * reference was committed (and thus recorded) before the inode fields
 * pointing at it were published, so draining the set covers the snapshot.
 * A failed xa_store sets btree_dirty_degraded and the next drain falls back
 * to the conservative full-tree briefs_btree_drain() walk. An empty set means
 * no node has been dirtied since the last drain or since the inode was read
 * from disk -- both imply every node the snapshot references is already
 * durable. Called from briefs_journal_inode_full() (which may run under
 * j->write_lock) and from fsync; the per-inode lock is a leaf, so the
 * extent_lock -> j->write_lock order is untouched.
 * briefs_btree_drain_dirty() returns 0 on success, -EIO if a node read or a
 * previous writeback of a drained node failed.
 */
void briefs_btree_track_dirty(struct briefs_inode_info *binfo,
			      struct buffer_head *bh);
int briefs_btree_drain_dirty(struct briefs_inode_info *binfo,
			     struct super_block *sb);

/* Convert the unwritten blocks in [start_blk, end_blk) of the tree-backed
 * extent covering @start_blk to written, splitting the extent so un-written
 * wings stay unwritten.  The found leaf record is shrunk to the written middle
 * in place (no block free); the unwritten prefix/suffix are re-inserted via
 * briefs_btree_insert_locked().  Caller holds extent_lock.  Returns 0 if the
 * extent was found and converted, -ENOENT if no extent covers @start_blk, -EIO
 * on a read failure.  No-op (-ENOENT) for inline-only inodes (handled by the
 * caller).
 */
int briefs_btree_convert_unwritten_range(struct super_block *sb,
					  struct briefs_inode *di,
					  u64 start_blk, u64 end_blk);

/*
 * Unwritten-extent metadata reservation (ext4-style count-shield; alloc.c).
 * briefs_fallocate raises a worst-case metadata reserve for the unwritten
 * blocks it creates; the conversion path releases it as blocks convert; evict
 * drops it.  The reserve is a count held in bsi->alloc.meta_shield, never bitmap
 * bits, so fsck sees no allocated-but-unreferenced blocks.  See alloc.c.
 */
u64 briefs_meta_reserve_size(u64 n);
void briefs_raise_unwritten_reserve(struct inode *inode, u64 u_new);
void briefs_release_unwritten_reserve(struct inode *inode, u64 L);
void briefs_drop_unwritten_reserve(struct inode *inode);

/* Disk inode I/O helpers (briefs_inode.c) */
struct buffer_head *briefs_read_inode_block(struct super_block *sb, u64 ino,
                                             struct briefs_disk_inode **di);
void briefs_readahead_inode(struct super_block *sb, u64 ino);
void briefs_readahead_dir_trie_root(struct super_block *sb, u64 ino);
/* Blocking trie-root resolve for the prefetch kworker (returns 0 = none). */
u64 briefs_load_dir_trie_root(struct super_block *sb, u64 ino);
bool briefs_check_meta_write_error(struct buffer_head *bh);
void briefs_handle_meta_write_error(struct super_block *sb, const char *ctx);

/* Synchronously write back @bh and surface a metadata write error through the
 * central chokepoint: sync_dirty_buffer() + briefs_check_meta_write_error()
 * (which quiesces the buffer, clearing BH_Dirty/BH_Write_EIO so the next
 * mark_buffer_dirty() does not trip the kernel write-error WARN) +
 * briefs_handle_meta_write_error() (which logs and applies the errors= mount
 * policy).  Returns 0 on success, -EIO on a write error.  The wrapper does
 * NOT brelse(@bh): the caller owns the buffer lifetime and must release it on
 * both the success and error paths.  This is the single metadata write-back
 * chokepoint every caller should route through instead of an open-coded
 * sync_dirty_buffer() that silently ignores the write-error flag.
 */
static inline int briefs_sync_dirty_buffer(struct buffer_head *bh,
					    struct super_block *sb,
					    const char *ctx)
{
	sync_dirty_buffer(bh);
	if (briefs_check_meta_write_error(bh)) {
		briefs_handle_meta_write_error(sb, ctx);
		return -EIO;
	}
	return 0;
}

/*
 * Batched synchronous metadata write-back.  The commit paths (journal owned
 * set, journal block range, allocator bitmap) used to loop sb_bread +
 * briefs_sync_dirty_buffer, paying a full device round trip per buffer;
 * a checkpoint with N metadata buffers serialized N waits.  This batches
 * them: a bounded window of buffers is submitted, then waited on once, so
 * N buffers cost ~1 round trip (plus merged requests via the plug), not N.
 *
 * Per-buffer semantics are exactly briefs_sync_dirty_buffer's: the submit
 * stage replicates the submit half of __sync_dirty_buffer() (lock_buffer ->
 * test_clear_buffer_dirty -> briefs_compat_bh_write_submit(), the
 * version-appropriate submission); the wait stage is wait_on_buffer + the
 * briefs_check_meta_write_error() quiesce + briefs_handle_meta_write_error()
 * error chokepoint.  A buffer
 * found clean is not written at all (the one-write-per-buffer guarantee
 * of the generic/475 fix), an unmapped buffer fails like __sync_dirty_buffer
 * does, and a write error is reported once, after the window drains.
 *
 * Ownership contract: briefs_meta_batch_add() TAKES OVER the caller's
 * buffer reference (the sb_bread pin).  The caller must NOT brelse a
 * buffer it added -- the reference is released in the wait stage (clean
 * buffers are released immediately inside add).  The reference is held
 * across submit -> wait because the buffer stays locked while the write
 * is in flight (end_buffer_write_sync unlocks): __sync_dirty_buffer's contract
 * holds, and the in-flight buffer is buffer_busy by its own I/O rather
 * than by our pin -- the rest of a large dirty set stays unpinned and
 * pdflush-eligible while a window syncs, preserving the generic/676 fix
 * (which failed only when a large batch was pinned AND unwritten for the
 * whole wait).  Memory is bounded: a checkpoint with thousands of dirty
 * buffers flows through BRIEFS_META_BATCH_MAX-sized windows.
 *
 * The caller MUST call briefs_meta_batch_wait() exactly once before the
 * batch goes out of scope, on every path (success and error alike), or
 * the outstanding references leak.
 */
#define BRIEFS_META_BATCH_MAX 64

struct briefs_meta_batch {
	struct super_block *sb;
	const char *ctx;
	struct buffer_head *bhs[BRIEFS_META_BATCH_MAX];
	struct blk_plug plug;
	bool plugged;
	unsigned int n;
	int error;
};

static inline void briefs_meta_batch_init(struct briefs_meta_batch *b,
					  struct super_block *sb,
					  const char *ctx)
{
	b->sb = sb;
	b->ctx = ctx;
	b->n = 0;
	b->error = 0;
	b->plugged = false;
}

/* Wait stage: drain the window.  Flush the plug first so the submitted
 * bios reach the queue (adjacent blocks may merge), then wait on every
 * pending buffer, quiescing and reporting write errors through the
 * chokepoint.  Returns 0 on success, -EIO if any write failed (also
 * latched by add() itself).  Safe to call with an empty window.
 */
static inline int briefs_meta_batch_wait(struct briefs_meta_batch *b)
{
	unsigned int i;
	int ret = b->error;

	if (b->plugged) {
		blk_finish_plug(&b->plug);
		b->plugged = false;
	}
	for (i = 0; i < b->n; i++) {
		struct buffer_head *bh = b->bhs[i];

		wait_on_buffer(bh);
		if (briefs_check_meta_write_error(bh))
			ret = -EIO;
		brelse(bh);
	}
	b->n = 0;
	b->error = 0;
	if (ret)
		briefs_handle_meta_write_error(b->sb, b->ctx);
	return ret;
}

/* Submit stage: one buffer, no wait.  Consumes the caller's reference in
 * every case (transferred to the window if submitted, released if clean).
 */
static inline void briefs_meta_batch_add(struct briefs_meta_batch *b,
					  struct buffer_head *bh)
{
	if (b->n == BRIEFS_META_BATCH_MAX)
		briefs_meta_batch_wait(b);

	lock_buffer(bh);
	if (test_clear_buffer_dirty(bh)) {
		if (!buffer_mapped(bh)) {
			/* Device hot-removed under us: fail the I/O like
			 * __sync_dirty_buffer does.  Nothing is pending on
			 * this buffer, so drop its reference right away. */
			unlock_buffer(bh);
			brelse(bh);
			b->error = -EIO;
			return;
		}
		if (!b->plugged) {
			blk_start_plug(&b->plug);
			b->plugged = true;
		}
		/* Submit through the compat wrapper: on < 7.2 this is the
		 * submit half of __sync_dirty_buffer() (its get_bh is
		 * dropped by end_buffer_write_sync, the b_end_io
		 * completion); on >= 7.2 it is bh_submit() with bh_end_write,
		 * which takes no reference of its own (see the refcount
		 * audit in compat/compat-buffer.h).  Either way the buffer
		 * stays locked until I/O completion, our transferred caller
		 * reference survives to the wait stage per
		 * __sync_dirty_buffer's contract, and a lost write marks
		 * BH_Write_EIO, which the wait stage's
		 * briefs_check_meta_write_error() quiesce is built for.
		 */
		briefs_compat_bh_write_submit(bh);
		b->bhs[b->n++] = bh;
	} else {
		/* Clean (pdflush won the race, or an earlier sync quiesced
		 * it): no write is submitted, so the one-write guarantee
		 * holds.  Drop the caller's reference now. */
		unlock_buffer(bh);
		brelse(bh);
	}
}

/* briefs_journal_track_bh() is defined in journal.c; see briefs_journal.h. */
struct briefs_journal;
void briefs_journal_track_bh(struct briefs_journal *j, struct buffer_head *bh);
void briefs_journal_untrack_bh(struct briefs_journal *j, u64 block);

/*
 * Pin a deferred metadata buffer_head instead of marking it dirty, so pdflush
 * cannot write it between journal commits (metadata drift eliminated).
 *
 * This is the dirty-time attach point for the journal-owned buffer-lifetimes
 * work (Phase 2).  Deferred metadata -- trie pages, btree nodes, directory
 * blocks, and new metadata born in briefs_get_zero_block() -- is modified
 * during an uncommitted op and must NOT reach disk until the checkpoint that
 * commits that op.  Calling mark_buffer_dirty() would folio-dirty the bdev
 * address_space (PAGECACHE_TAG_DIRTY + the bdev inode on the b_dirty list),
 * exposing the folio to pdflush; there is no kernel API to leave BH_Dirty but
 * hide the folio (A' was defeated by exactly this).  So this wrapper does NOT
 * mark the buffer dirty: it pins it via briefs_journal_track_bh() (get_bh ->
 * buffer_busy -> try_to_free_buffers refuses eviction) and records the pinned
 * bh in the owned set.  The buffer stays uptodate with the new content, not
 * BH_Dirty, and un-evictable for the dirty-time->commit window;
 * briefs_journal_flush_owned() drops the pin at the commit (marking the
 * buffer dirty so pdflush can clean+reclaim it concurrently during the sync
 * write -- the generic/676 fix; Phase 2 is the only version that holds the
 * pin across the sync write, keeping the owned batch unreclaimable and
 * pdflush-ineligible for the whole wait, which deadlocks 676 under the
 * full-suite loaded-cache condition) and then writes+quiesces it.  Every
 * BrieFS deferred metadata dirty site must route
 * through here; a missed site is a drift gap.
 *
 * Replay and journaless mounts have no checkpoint cycle (replay persists
 * synchronously via the end-of-replay sync_blockdev), so they fall back to
 * plain mark_buffer_dirty().  Non-sleeping: a spinlock + hashtable insert.
 *
 * Defined out-of-line rather than as an inline here: it dereferences
 * j->in_replay, and the journal struct is opaque from this header (the
 * journal header includes this one, so the full definition is not visible).
 */
void briefs_mark_buffer_dirty(struct buffer_head *bh, struct super_block *sb);

/*
 * Synchronous metadata write-through: mark @bh dirty and write it to disk
 * immediately (mark_buffer_dirty + briefs_sync_dirty_buffer), with NO pin and
 * NO journal-owned tracking.  Use this for metadata that must be on disk
 * before a pointer is published or before the journal tail advances (bitmap
 * alloc_sync, persist_disk_inode sync=true, promote-inline, xattr chain,
 * replay paths, the superblock, the trie-free empty page).  Such a buffer is
 * BH_Dirty only for the mark->sync window (synchronous, no pdflush drift
 * window); if the metadata's drift is tolerated by replay (inodes/xattrs are
 * re-derived from JRN_INODE_FULL/JRN_XATTR_DATA) this is correct and cheaper
 * than pinning.  Returns 0 on success, -EIO on a write error.
 */
static inline int briefs_sync_write_buffer(struct buffer_head *bh,
					    struct super_block *sb,
					    const char *ctx)
{
	mark_buffer_dirty(bh);
	return briefs_sync_dirty_buffer(bh, sb, ctx);
}

void briefs_force_shutdown(struct super_block *sb, const char *why);
bool briefs_sb_shutdown(struct super_block *sb);
int briefs_shutdown(struct super_block *sb, u32 flags);
const char *briefs_error_policy_name(struct super_block *sb);
int briefs_persist_disk_inode(struct super_block *sb, u64 ino,
			       const struct briefs_inode *src, bool sync,
			       struct briefs_inode_info *stamper);
struct buffer_head *briefs_get_zero_block(struct super_block *sb, u64 block);

/* Map on-disk user_flags to VFS inode flags. */
static inline unsigned int briefs_user_flags_to_iflags(u32 user_flags)
{
	unsigned int iflags = 0;

	if (user_flags & BRIEFS_USER_FLAG_SYNC)
		iflags |= S_SYNC;
	if (user_flags & BRIEFS_USER_FLAG_IMMUTABLE)
		iflags |= S_IMMUTABLE;
	if (user_flags & BRIEFS_USER_FLAG_APPEND)
		iflags |= S_APPEND;
	if (user_flags & BRIEFS_USER_FLAG_NOATIME)
		iflags |= S_NOATIME;
	if (user_flags & BRIEFS_USER_FLAG_DIRSYNC)
		iflags |= S_DIRSYNC;
	return iflags;
}

/* Map VFS inode flags back to on-disk user_flags. */
static inline u32 briefs_iflags_to_user_flags(unsigned int iflags)
{
	u32 user_flags = 0;

	if (iflags & S_SYNC)
		user_flags |= BRIEFS_USER_FLAG_SYNC;
	if (iflags & S_IMMUTABLE)
		user_flags |= BRIEFS_USER_FLAG_IMMUTABLE;
	if (iflags & S_APPEND)
		user_flags |= BRIEFS_USER_FLAG_APPEND;
	if (iflags & S_NOATIME)
		user_flags |= BRIEFS_USER_FLAG_NOATIME;
	if (iflags & S_DIRSYNC)
		user_flags |= BRIEFS_USER_FLAG_DIRSYNC;
	return user_flags;
}

/* Apply binfo->disk_inode.user_flags to inode->i_flags. */
static inline void briefs_apply_inode_flags(struct inode *inode)
{
	struct briefs_inode_info *binfo = briefs_i(inode);
	unsigned int iflags = briefs_user_flags_to_iflags(binfo->disk_inode.user_flags);

	inode_set_flags(inode, iflags,
			S_SYNC | S_APPEND | S_IMMUTABLE | S_NOATIME | S_DIRSYNC);
}

/* Mirror VFS timestamps into a disk inode */
static inline void briefs_sync_inode_times(struct inode *inode,
                                            struct briefs_inode *di)
{
	di->atime_sec = inode->i_atime_sec;
	di->atime_nsec = inode->i_atime_nsec;
	di->mtime_sec = inode->i_mtime_sec;
	di->mtime_nsec = inode->i_mtime_nsec;
	di->ctime_sec = inode->i_ctime_sec;
	di->ctime_nsec = inode->i_ctime_nsec;
}

/*
 * briefs_touch_inode - advance ctime (and optionally mtime) through the VFS
 * setters, then mirror the result into the on-disk inode.
 *
 * Used by metadata-only updates (punch, truncate, fallocate, rename, xattr)
 * so the journaled snapshot and the persisted inode carry the new times.
 */
static inline void briefs_touch_inode(struct inode *inode,
				     struct briefs_inode *di, bool set_mtime)
{
	struct timespec64 now = current_time(inode);

	if (set_mtime)
		inode_set_mtime_to_ts(inode, now);
	inode_set_ctime_to_ts(inode, now);
	briefs_sync_inode_times(inode, di);
}

/* Mirror VFS timestamps into a brand new disk inode. This sets
 * creation_time_sec and creation_time_nsec, unlike briefs_sync_inode_times. */
static inline void briefs_set_new_inode_times(struct inode *inode,
                                            struct briefs_inode *di)
{
	briefs_sync_inode_times(inode, di);
	di->creation_time_sec = inode->i_ctime_sec;
	di->creation_time_nsec = inode->i_ctime_nsec;
}

/* Mirror the VFS-derived non-timestamp fields (mode/uid/gid/nlinks) into the
 * in-memory CPU-endian disk inode.  Used after a setattr (chown/chmod/etc)
 * or write_inode so a later operation that journals from binfo->disk_inode
 * emits the current values, not stale ones (generic/547: a chown'd directory's
 * uid/gid reverted to 0 after crash+replay because a later child create
 * re-journaled the parent from the stale in-memory disk inode).  filesize is
 * NOT mirrored here: it is extent-seqcount-protected and updated separately at
 * the write/truncate sites.
 */
static inline void briefs_sync_inode_fields(struct inode *inode,
                                            struct briefs_inode *di)
{
	di->filemode = inode->i_mode;
	di->uid = from_kuid(&init_user_ns, inode->i_uid);
	di->gid = from_kgid(&init_user_ns, inode->i_gid);
	di->nlinks = inode->i_nlink;
}

/* Update a parent directory after adding/removing an entry */
int briefs_update_parent_dir(struct inode *dir, struct briefs_sb_info *bsi,
                              ssize_t size_delta, int link_delta);

/* New inode creation helpers (briefs_inode.c) */
struct inode *briefs_new_inode(struct mnt_idmap *idmap, struct inode *dir,
                                struct dentry *dentry, umode_t mode, dev_t rdev);
int briefs_finish_create(struct inode *dir, struct dentry *dentry,
                          struct inode *inode, int link_delta);
void briefs_create_abort(struct super_block *sb, struct inode *dir,
                        struct inode *inode, const struct qstr *name,
                        bool dir_add_logged);

/* Inode slab cache (defined in briefs.c) */
extern struct kmem_cache *briefs_inode_cachep;

/* Add a directory entry to a parent directory */
int briefs_add_dir_entry(struct inode *dir, const char *name, size_t name_len, u64 child_ino, u8 type);

/* Remove a directory entry from a parent directory */
int briefs_remove_dir_entry(struct inode *dir, const char *name, size_t name_len);
void briefs_evict_inode(struct inode *inode);
void briefs_umount_begin(struct super_block *sb);
int briefs_sync_fs(struct super_block *sb, int wait);
int briefs_freeze_fs(struct super_block *sb);
int briefs_unfreeze_fs(struct super_block *sb);
int briefs_dir_open(struct inode *inode, struct file *file);
int briefs_dir_release(struct inode *inode, struct file *file);

/* Inode operations */
int briefs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode);
struct dentry *briefs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags);
struct dentry *briefs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode);
int briefs_unlink(struct inode *dir, struct dentry *dentry);
int briefs_rmdir(struct inode *dir, struct dentry *dentry);
int briefs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry,
                  struct inode *new_dir, struct dentry *new_dentry, unsigned int flags);
int briefs_link(struct dentry *old_dentry, struct inode *dir, struct dentry *new_dentry);
int briefs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, const char *symname);
int briefs_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev);
int briefs_tmpfile(struct mnt_idmap *idmap, struct inode *dir, struct file *file, umode_t mode);
const char *briefs_get_link(struct dentry *dentry, struct inode *inode, struct delayed_call *done);

/* File operations */
long briefs_fallocate(struct file *file, int mode, loff_t offset, loff_t len);

/* chattr / lsattr inode flags (briefs_fileattr is the compat typedef for
 * struct fileattr / struct file_kattr, see compat/compat-fileattr.h) */
int briefs_fileattr_get(struct dentry *dentry, briefs_fileattr *fa);
int briefs_fileattr_set(struct mnt_idmap *idmap, struct dentry *dentry,
                        briefs_fileattr *fa);

/* File operations */
ssize_t briefs_read_iter(struct kiocb *iocb, struct iov_iter *to);
ssize_t briefs_write_iter(struct kiocb *iocb, struct iov_iter *from);
int briefs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
                   struct iattr *attr);
int briefs_getattr(struct mnt_idmap *idmap, const struct path *path,
                   struct kstat *stat, u32 request_mask, unsigned int query_flags);

/* POSIX ACLs (stored as system.posix_acl_access/_default xattrs). */
struct posix_acl;
struct posix_acl *briefs_get_acl(struct inode *inode, int type, bool rcu);
int briefs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry,
                   struct posix_acl *acl, int type);
int briefs_init_acl(struct inode *inode, struct inode *dir);
int briefs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo,
                  u64 start, u64 len);
int briefs_fsync(struct file *file, loff_t start, loff_t end, int datasync);
int briefs_open(struct inode *inode, struct file *file);
int briefs_release(struct inode *inode, struct file *file);
long briefs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

/* Journal helpers */
int briefs_journal_sync_no_checkpoint(struct briefs_journal *j);

/* Serialized device cache flush (ordering fix for generic/455). */
int briefs_order_flush(struct super_block *sb);

/* Directory operations */
int briefs_readdir(struct file *file, struct dir_context *ctx);

/* Superblock operations */
int briefs_statfs(struct dentry *dentry, struct kstatfs *buf);
void briefs_put_super(struct super_block *sb);
void briefs_kill_sb(struct super_block *sb);

/* Compile-time assertions for on-disk structure sizes.
 * These sizes must match the Go briefs-utils on-disk layout exactly.
 */
static inline void briefs_build_bug_on_sizes(void)
{
	BUILD_BUG_ON(sizeof(struct briefs_superblock) != 1024);
	BUILD_BUG_ON(sizeof(struct briefs_inode) != 512);
	BUILD_BUG_ON(sizeof(struct briefs_disk_inode) != 512);
	BUILD_BUG_ON(sizeof(struct briefs_extent) != 32);
	BUILD_BUG_ON(sizeof(struct briefs_disk_extent) != 32);
	BUILD_BUG_ON(sizeof(struct briefs_extent_btree_node) != 4096);
	BUILD_BUG_ON(offsetof(struct briefs_extent_btree_node, checksum) != 4080);
	BUILD_BUG_ON(sizeof(struct alloc_pool_header) != 48);
	BUILD_BUG_ON(sizeof(struct briefs_trie_page) != 20);
	BUILD_BUG_ON(sizeof(struct briefs_trie_node) != 36);
	BUILD_BUG_ON(sizeof(struct journal_block_header) != 16);
	BUILD_BUG_ON(sizeof(struct journal_record_hdr) != 16);
	BUILD_BUG_ON(sizeof(struct jrn_checkpoint) != 56);
	BUILD_BUG_ON(sizeof(struct jrn_dir_update) != 280);
	BUILD_BUG_ON(sizeof(struct jrn_inode_update) != 96);
	BUILD_BUG_ON(sizeof(struct jrn_extent_alloc) != 80);
	BUILD_BUG_ON(sizeof(struct jrn_extent_free) != 80);
	BUILD_BUG_ON(sizeof(struct jrn_inode_alloc) != 40);
	BUILD_BUG_ON(sizeof(struct jrn_trie_alloc) != 16);
	BUILD_BUG_ON(sizeof(struct jrn_inode_free) != 32);
	BUILD_BUG_ON(sizeof(struct jrn_inode_full) != 560);
	/*
	 * jrn_xattr_data has __le64 members -> 8-byte struct alignment, so
	 * sizeof rounds up to 24; the fixed prefix is the offset of data (20).
	 */
	BUILD_BUG_ON(offsetof(struct jrn_xattr_data, data) != 20);
	BUILD_BUG_ON(sizeof(struct briefs_xattr_header) != 32);
	BUILD_BUG_ON(sizeof(struct briefs_xattr_entry) != 8);
	/* A full xattr-block content record must fit in one journal block. */
	BUILD_BUG_ON(offsetof(struct jrn_xattr_data, data) + BRIEFS_XATTR_MAX_USED > 4064);
}

#endif /* __KERNEL__ */

#endif /* _BRIEFS_H */
