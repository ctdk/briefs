/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/* Briefs superblock lifecycle operations */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/statfs.h>
#include <linux/slab.h>
#include <linux/percpu.h>
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/seqlock.h>
#include <linux/pagemap.h>
#include <linux/fs_context.h>
#include <linux/workqueue.h>
#include <linux/fs_parser.h>
#include <linux/string.h>
#include "briefs.h"
#include "briefs_alloc.h"
#include "briefs_journal.h"

/*
 * briefs_sync_fs - sync the filesystem (called by sync(2), syncfs(2), umount).
 * Flushes the journal to ensure crash-recovery ordering is up to date, then
 * writes back every tracked dirty metadata block per-buffer via
 * briefs_journal_flush_owned().
 *
 * The flush_owned() call is the umount interception point: the VFS invokes
 * ->sync_fs BEFORE its own sync_blockdev() in sync_filesystem(), so BrieFS
 * syncs+quiesces its metadata first.  On a failing device (dm-error) a
 * deferred-dirty metadata buffer is quiesced once (BH_Dirty/BH_Write_EIO
 * cleared) instead of being re-submitted and redirtied forever by the VFS
 * sync_blockdev() -- that loop is the generic/475 umount hang.  briefs_journal
 * _sync() already drains the owned set internally, so this is usually a no-op
 * walk; it exists to catch anything dirtied during/after the journal sync and
 * to be the explicit pre-VFS-quiesce barrier.
 */
int briefs_sync_fs(struct super_block *sb, int wait)
{
	struct briefs_sb_info *bsi = sb->s_fs_info;
	int ret = 0;

	/*
	 * Re-run the writeback wait before draining.  sync_filesystem
	 * calls sync_inodes_sb() before ->sync_fs, but its wait
	 * (wait_sb_inodes) deliberately does not wait for writeback that
	 * STARTS after it splices the superblock's writeback list: a few
	 * inodes can still be mid-writeback when the sync reaches the
	 * drain.  Their pending slots hold creation-time snapshots, and
	 * the drain would journal those stale images as the newest record
	 * for the inode -- while the stragglers' writeback then persists
	 * the fresh direct slot, which the stale record clobbers at
	 * replay (generic/048/049 residual race: a contiguous run of
	 * tail files restored at their creation size).  A second
	 * sync_inodes_sb() pass catches the stragglers (their writeback
	 * is on the sb list by now, so the new splice covers them), so
	 * the drain below captures every inode's post-writeback state.
	 * The pass is cheap when nothing is under writeback: the list is
	 * clean and it returns without I/O.  Only on the wait=1 call
	 * (the one sync_filesystem issues after its own sync_inodes_sb);
	 * the wait=0 call runs before the first writeback pass, so
	 * re-waiting there is pointless.
	 */
	if (wait && !sb_rdonly(sb))
		sync_inodes_sb(sb);

	/*
	 * Always enter the journal sync.  Its pending-snapshot drain runs
	 * before the ring-dirty check by design, and briefs_write_inode()
	 * queues a snapshot without dirtying the ring.  Gating on j->dirty let
	 * a syncfs with a clean ring skip the drain, losing the tail inode
	 * snapshots queued by the just-completed inode writeback
	 * (generic/048/049).
	 */
	if (bsi->journal)
		ret = briefs_journal_sync(bsi->journal);
	if (bsi->journal) {
		int r2 = briefs_journal_flush_owned(bsi->journal);

		if (ret == 0)
			ret = r2;
	}
	return ret;
}

/*
 * briefs_freeze_fs / briefs_thaw_fs - VFS freeze/thaw hooks.
 *
 * The VFS generic freeze_super() does the writer-freeze dance
 * (SB_FREEZE_WRITE -> SB_FREEZE_TRANS -> SB_FREEZE_COMPLETE, blocking new
 * writers and waiting on in-flight ones) and calls ->freeze_fs once writers
 * are quiesced; thaw_super() calls ->thaw_fs before unblocking writers.
 * FIFREEZE/FITHAW return -EOPNOTSUPP up front unless the superblock provides
 * at least one of ->freeze_fs / ->freeze_super (fs/ioctl.c), so a hook must
 * exist for the ioctls to be accepted at all.
 *
 * The only BrieFS-specific work at freeze time is flushing the journal so the
 * on-disk crash-recovery state is current while the fs is frozen -- exactly
 * what briefs_sync_fs(sb, 1) does. Nothing BrieFS-specific is needed on thaw
 * (the journal is not suspended and writers simply resume), so unfreeze_fs
 * mirrors sync_fs for symmetry and as a forward-looking hook.
 */
int briefs_freeze_fs(struct super_block *sb)
{
	return briefs_sync_fs(sb, 1);
}

int briefs_unfreeze_fs(struct super_block *sb)
{
	return briefs_sync_fs(sb, 1);
}
/* briefs_fill_super - entry point for mount */
/* Keeping things simple, at least at first. Cribbing off of xiafs_fill_super
 * since it's reasonably simple but gets the job done. */
/*
 * Clean up the journal attached to a briefs_sb_info during mount error paths.
 */
static void briefs_cleanup_bsi_journal(struct briefs_sb_info *bsi)
{
	if (!bsi || !bsi->journal)
		return;

	briefs_journal_cleanup(bsi->journal);
	kfree(bsi->journal);
	bsi->journal = NULL;
}

/* Teardown stages for briefs_teardown_bsi(); applied in this order. */
#define BRIEFS_TD_WQ		(1u << 0)
#define BRIEFS_TD_JOURNAL	(1u << 1)
#define BRIEFS_TD_ALLOC		(1u << 2)
#define BRIEFS_TD_SB_BH		(1u << 3)
#define BRIEFS_TD_PCPU		(1u << 4)
#define BRIEFS_TD_ALL		(BRIEFS_TD_WQ | BRIEFS_TD_JOURNAL | \
				 BRIEFS_TD_ALLOC | BRIEFS_TD_SB_BH | \
				 BRIEFS_TD_PCPU)

/*
 * briefs_teardown_bsi - release a subset of the per-superblock resources.
 *
 * Stages are applied in a fixed order (workqueue, journal, allocators,
 * superblock buffer, per-cpu stats) so put_super and fill_super's error path
 * cannot drift.  The trie-prefetch workqueue must go first: its workers read
 * trie pages through the superblock.  Every stage tolerates partially
 * initialized state and is idempotent.
 */
static void briefs_teardown_bsi(struct briefs_sb_info *bsi, unsigned int stages)
{
	if (!bsi)
		return;

	if (stages & BRIEFS_TD_WQ) {
		if (bsi->trie_prefetch_wq) {
			destroy_workqueue(bsi->trie_prefetch_wq);
			bsi->trie_prefetch_wq = NULL;
		}
	}
	if (stages & BRIEFS_TD_JOURNAL)
		briefs_cleanup_bsi_journal(bsi);
	if (stages & BRIEFS_TD_ALLOC) {
		if (bsi->alloc.l0)
			briefs_alloc_cleanup(&bsi->alloc);
		if (bsi->inode_alloc.l0)
			briefs_alloc_cleanup(&bsi->inode_alloc);
	}
	if (stages & BRIEFS_TD_SB_BH) {
		if (bsi->sb_bh) {
			brelse(bsi->sb_bh);
			bsi->sb_bh = NULL;
			bsi->sb = NULL;
		}
	}
	if (stages & BRIEFS_TD_PCPU) {
		free_percpu(bsi->verify_stats);
		bsi->verify_stats = NULL;
	}
}

/* ---- fs_context-based mount option handling ----------------------------- */

/* Per-mount parsed options carried through fs_context (initial mount and
 * reconfigure). */
struct briefs_fs_context {
	unsigned long mount_flags;	/* BRIEFS_MF_* */
};

enum {
	Opt_debug,
	Opt_norecovery,
	Opt_errors,
};

static const struct constant_table briefs_param_errors[] = {
	{"continue",   BRIEFS_ERRORS_CONTINUE},
	{"remount-ro", BRIEFS_ERRORS_RO},
	{"panic",      BRIEFS_ERRORS_PANIC},
	{}
};

const struct fs_parameter_spec briefs_param_spec[] = {
	fsparam_flag_no("debug", Opt_debug),
	fsparam_flag_no("norecovery", Opt_norecovery),
	fsparam_enum("errors", Opt_errors, briefs_param_errors),
	{}
};

/*
 * briefs_error_policy_name - return the current errors= value for show_options.
 */
const char *briefs_error_policy_name(struct super_block *sb)
{
	struct briefs_sb_info *bsi = briefs_sb(sb);

	if (bsi->mount_flags & BRIEFS_MF_ERRORS_PANIC)
		return "panic";
	if (bsi->mount_flags & BRIEFS_MF_ERRORS_CONT)
		return "continue";
	return "remount-ro";
}

static void briefs_free_fc(struct fs_context *fc)
{
	kfree(fc->fs_private);
}

/*
 * Parse one mount option. Unknown tokens are rejected during remount so users
 * get feedback on typos, but warned-and-ignored during initial mount so future
 * or VFS-injected options do not break mounting.
 */
static int briefs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct briefs_fs_context *ctx = fc->fs_private;
	struct fs_parse_result result;
	int opt;

	opt = fs_parse(fc, briefs_param_spec, param, &result);
	if (opt < 0) {
		/* The VFS passes the source device as a parameter named "source";
		 * let it handle that before we decide whether to reject unknowns. */
		if (strcmp(param->key, "source") == 0)
			return -ENOPARAM;
		if (fc->purpose == FS_CONTEXT_FOR_RECONFIGURE)
			return opt;
		pr_warn("briefs: unknown mount option \"%s\" ignored\n", param->key);
		return 0;
	}

	switch (opt) {
	case Opt_debug:
		if (result.negated)
			ctx->mount_flags &= ~BRIEFS_MF_DEBUG;
		else
			ctx->mount_flags |= BRIEFS_MF_DEBUG;
		break;
	case Opt_norecovery:
		if (result.negated)
			ctx->mount_flags &= ~BRIEFS_MF_NORECOVERY;
		else
			ctx->mount_flags |= BRIEFS_MF_NORECOVERY;
		break;
	case Opt_errors:
		ctx->mount_flags &= ~(BRIEFS_MF_ERRORS_CONT | BRIEFS_MF_ERRORS_PANIC);
		switch (result.uint_32) {
		case BRIEFS_ERRORS_CONTINUE:
			ctx->mount_flags |= BRIEFS_MF_ERRORS_CONT;
			break;
		case BRIEFS_ERRORS_PANIC:
			ctx->mount_flags |= BRIEFS_MF_ERRORS_PANIC;
			break;
		case BRIEFS_ERRORS_RO:
		default:
			/* default is remount-ro; leave both bits clear */
			break;
		}
		break;
	default:
		/* fs_parse only returns known opts; unreachable */
		return -EINVAL;
	}
	return 0;
}

static int briefs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, briefs_fill_super);
}

/*
 * briefs_reconfigure - apply option changes on mount -o remount,...
 *
 * The VFS has already frozen writers and will apply sb_flags (e.g. SB_RDONLY)
 * after this returns. We must flush the journal before a read-only transition:
 * otherwise a subsequent crash sees an uncheckpointed journal and replay can
 * clobber live data blocks (the same failure mode as the clean-unmount replay
 * family fixed by f8ef293).
 */
static int briefs_reconfigure(struct fs_context *fc)
{
	struct super_block *sb = fc->root->d_sb;
	struct briefs_sb_info *bsi = briefs_sb(sb);
	struct briefs_fs_context *ctx = fc->fs_private;
	unsigned long old_flags, new_flags;
	bool going_ro;
	int ret;

	going_ro = (fc->sb_flags & SB_RDONLY) && !sb_rdonly(sb);

	/* Flush everything before changing state. */
	ret = sync_filesystem(sb);
	if (ret)
		return ret;

	/* On a read-only transition, checkpoint the journal so log_start catches
	 * up to log_end and the on-disk crash-recovery tail is clean. */
	if (going_ro && bsi->journal) {
		ret = briefs_journal_checkpoint(bsi->journal);
		if (ret) {
			pr_err("briefs: remount-ro checkpoint failed (err=%d); aborting remount\n",
			       ret);
			return ret;
		}
	}

	old_flags = bsi->mount_flags;
	new_flags = ctx->mount_flags;
	bsi->mount_flags = new_flags;

	/* norecovery only affects mount-time replay; do not allow toggling it
	 * on remount because it cannot be applied after the superblock is live. */
	if ((old_flags ^ new_flags) & BRIEFS_MF_NORECOVERY) {
		pr_warn("briefs: norecovery cannot be changed via remount\n");
		bsi->mount_flags = old_flags;
		return -EINVAL;
	}

	/* Toggle the debugfs tree if the debug option changed. */
	if ((old_flags ^ new_flags) & BRIEFS_MF_DEBUG) {
		if (new_flags & BRIEFS_MF_DEBUG)
			briefs_debugfs_add_sb(sb);
		else
			briefs_debugfs_remove_sb(sb);
	}

	return 0;
}

static const struct fs_context_operations briefs_context_ops = {
	.free		= briefs_free_fc,
	.parse_param	= briefs_parse_param,
	.get_tree	= briefs_get_tree,
	.reconfigure	= briefs_reconfigure,
};

int briefs_init_fs_context(struct fs_context *fc)
{
	struct briefs_fs_context *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	/* Seed remount context from the live superblock so unset options keep
	 * their current values and explicit toggles can clear them. */
	if (fc->purpose == FS_CONTEXT_FOR_RECONFIGURE) {
		struct super_block *sb = fc->root->d_sb;
		struct briefs_sb_info *bsi = briefs_sb(sb);

		ctx->mount_flags = bsi->mount_flags;
	}

	fc->fs_private = ctx;
	fc->ops = &briefs_context_ops;
	return 0;
}

int briefs_fill_super(struct super_block *sb, struct fs_context *fc) {
	struct buffer_head *bh;
	struct briefs_superblock *bsb;
	struct inode *root_inode;
	struct briefs_sb_info *bsi;
	int ret = -EINVAL;

	pr_debug("briefs: fill_super enter\n");

	bsi = kzalloc(sizeof(struct briefs_sb_info), GFP_KERNEL);
	if (!bsi)
		return -ENOMEM;
	sb->s_fs_info = bsi;

	/* Node-verify counters (see btree_read_node); percpu, freed in
	 * briefs_put_super.  Must exist before any btree_read_node can run. */
	bsi->verify_stats = alloc_percpu(struct briefs_verify_stats);
	if (!bsi->verify_stats) {
		kfree(bsi);
		sb->s_fs_info = NULL;
		return -ENOMEM;
	}

	/* Whole-directory trie prefetch workqueue (cold-walk cascade; see
	 * briefs_trie_prefetch_dir_async in trie.c).  max_active is the
	 * module param trie_prefetch_depth (default 16): each worker issues
	 * one trie-page read at a time, so this bounds the prefetch read
	 * storm's queue depth.  Too high and a cache=none rotational-backed
	 * device thrashes, delaying the foreground walker's own demand
	 * reads behind speculative ones; too low and the cascade cannot
	 * keep ahead of the walk.  Drained by destroy_workqueue() at the
	 * top of put_super, which waits for in-flight workers before any
	 * fs state is torn down.  NULL on allocation failure: every
	 * queueing site checks and skips the cascade. */
	if (trie_prefetch_depth > 0)
		bsi->trie_prefetch_wq = alloc_workqueue("briefs_trie_prefetch",
							WQ_UNBOUND,
							trie_prefetch_depth);
	if (trie_prefetch_depth > 0 && !bsi->trie_prefetch_wq) {
		free_percpu(bsi->verify_stats);
		kfree(bsi);
		sb->s_fs_info = NULL;
		return -ENOMEM;
	}

	/* Mount options were parsed by the fs_context layer before fill_super. */
	bsi->mount_jiffies = get_jiffies_64();
	if (fc && fc->fs_private) {
		struct briefs_fs_context *ctx = fc->fs_private;
		bsi->mount_flags = ctx->mount_flags;
	}

	if (!sb_set_blocksize(sb, 4096)) {
		pr_err("briefs: blocksize too small\n");
		goto out_bad_hblock;
	}

	if (!(bh = sb_bread(sb, 0))) {
		pr_err("briefs: unable to read superblock\n");
		goto out_bad_sb;
	}

	bsb = (struct briefs_superblock *) bh->b_data;

	pr_debug("briefs: superblock magic=0x%016llx, inode_table_offset=%llu\n",
		 le64_to_cpu(bsb->magic), le64_to_cpu(bsb->inode_table_offset));

	sb->s_magic = le64_to_cpu(bsb->magic);

	if (sb->s_magic != _BRIEFS_SUPER_MAGIC) {
		pr_err("briefs: invalid magic\n");
		sb->s_dev = 0;
		ret = -EINVAL;
		goto out_no_fs;
	}

	/* On-disk format gate (clean break, v0.9.0 B+ tree extent index). */
	if (le64_to_cpu(bsb->minor_version) != _BRIEFS_MINOR_VER) {
		pr_err("briefs: incompatible on-disk minor version %llu (need %d)\n",
		       le64_to_cpu(bsb->minor_version), _BRIEFS_MINOR_VER);
		ret = -EINVAL;
		goto out_release;
	}
	if (!(le64_to_cpu(bsb->feature_incompat) & BRIEFS_FEATURE_INCOMPAT_BTREE)) {
		pr_err("briefs: image is not B-tree formatted (feature_incompat 0x%llx)\n",
		       le64_to_cpu(bsb->feature_incompat));
		ret = -EINVAL;
		goto out_release;
	}
	/*
	 * Geometry pin: this driver hardcodes 4096/512 (sb_set_blocksize
	 * and BRIEFS_INODE_SIZE) and never reads these superblock fields,
	 * while the Go tools compute the inode-table layout from them -- an
	 * image carrying other values would pass both gates and leave the
	 * two sides silently disagreeing about where every inode lives
	 * (2026-12-06 audit).  mkfs never writes anything else; refuse
	 * here rather than misaddress the table.
	 */
	if (le64_to_cpu(bsb->block_size) != BRIEFS_BLOCK_SIZE ||
	    le64_to_cpu(bsb->inode_size) != BRIEFS_INODE_SIZE) {
		pr_err("briefs: unsupported geometry: block_size %llu, inode_size %llu (must be %d/%d)\n",
		       le64_to_cpu(bsb->block_size), le64_to_cpu(bsb->inode_size),
		       BRIEFS_BLOCK_SIZE, BRIEFS_INODE_SIZE);
		ret = -EINVAL;
		goto out_release;
	}
	/*
	 * Feature gate (clean break).  BTREE is the v0.9.0 base; DATA_START
	 * and ITABLE2 are the resize-campaign bits (resize-tool-plan.md):
	 * set only by the offline resize tool, together with their
	 * explicit superblock fields.  A resized volume is refused by any
	 * kernel that does not know the bits -- it would derive a stale
	 * data region base or read the single-arm inode table.
	 */
	if (le64_to_cpu(bsb->feature_incompat) &
	    ~(BRIEFS_FEATURE_INCOMPAT_BTREE |
	      BRIEFS_FEATURE_INCOMPAT_DATA_START |
	      BRIEFS_FEATURE_INCOMPAT_ITABLE2)) {
		pr_err("briefs: unknown incompatible feature bits 0x%llx\n",
		       le64_to_cpu(bsb->feature_incompat) &
		       ~(BRIEFS_FEATURE_INCOMPAT_BTREE |
			 BRIEFS_FEATURE_INCOMPAT_DATA_START |
			 BRIEFS_FEATURE_INCOMPAT_ITABLE2));
		ret = -EINVAL;
		goto out_release;
	}

	/*
	 * Resize-extension field consistency: each bit must carry its
	 * explicit field (a bit without its field is a torn resize --
	 * refuse), and each field without its bit must be zero (an old
	 * kernel's derived layout is authoritative for its images).
	 */
	{
		u64 fin = le64_to_cpu(bsb->feature_incompat);
		u64 drs = le64_to_cpu(bsb->data_region_start);
		u64 it2 = le64_to_cpu(bsb->inode_table_offset2);

		if ((fin & BRIEFS_FEATURE_INCOMPAT_DATA_START) && !drs) {
			pr_err("briefs: DATA_START bit set but data_region_start is 0\n");
			ret = -EINVAL;
			goto out_release;
		}
		if (!(fin & BRIEFS_FEATURE_INCOMPAT_DATA_START) && drs) {
			pr_err("briefs: data_region_start set without the DATA_START bit\n");
			ret = -EINVAL;
			goto out_release;
		}
		if ((fin & BRIEFS_FEATURE_INCOMPAT_ITABLE2) && !it2) {
			pr_err("briefs: ITABLE2 bit set but inode_table_offset2 is 0\n");
			ret = -EINVAL;
			goto out_release;
		}
		if (!(fin & BRIEFS_FEATURE_INCOMPAT_ITABLE2) && it2) {
			pr_err("briefs: inode_table_offset2 set without the ITABLE2 bit\n");
			ret = -EINVAL;
			goto out_release;
		}
		if (drs && (drs < le64_to_cpu(bsb->eat_offset) ||
			    drs >= le64_to_cpu(bsb->total_blocks))) {
			pr_err("briefs: data_region_start %llu out of range\n", drs);
			ret = -EINVAL;
			goto out_release;
		}
		if (it2 && (it2 < le64_to_cpu(bsb->eat_offset) ||
			    it2 >= le64_to_cpu(bsb->total_blocks))) {
			pr_err("briefs: inode_table_offset2 %llu out of range\n", it2);
			ret = -EINVAL;
			goto out_release;
		}
	}

	bsi->sb_bh = bh;
	bsi->sb = bsb;

	/* Initialize per-inode-block RMW locks before any inode mutation. */
	{
		int i;
		for (i = 0; i < BRIEFS_INODE_BLOCK_LOCKS; i++)
			mutex_init(&bsi->inode_block_locks[i]);
	}

	/* Initialize data block allocator */
	ret = briefs_alloc_init(&bsi->alloc, sb, bsb);
	if (ret) {
		pr_err("briefs: failed to initialize data block allocator: %d\n", ret);
		goto out_no_root;
	}

	/* Initialize inode allocator */
	ret = briefs_alloc_init_at(&bsi->inode_alloc, sb,
	                           le64_to_cpu(bsb->inode_bitmap_offset));
	if (ret) {
		pr_err("briefs: failed to initialize inode allocator: %d\n", ret);
		goto out_no_root;
	}

	/* Initialize journal */
	bsi->journal = kzalloc(sizeof(struct briefs_journal), GFP_KERNEL);
	if (!bsi->journal) {
		ret = -ENOMEM;
		goto out_no_journal;
	}

	ret = briefs_journal_open(bsi->journal, bsb, sb);
	if (ret) {
		pr_err("briefs: failed to initialize journal: %d\n", ret);
		goto out_no_journal;
	}

	/*
	 * Install the super_operations and mark the superblock active BEFORE
	 * running journal replay.  Replay applies JRN_DIR_UPDATE / JRN_SYMLINK_DATA
	 * records by iget()/iput() of the affected inodes to read/modify their
	 * on-disk metadata.  iput_final() only takes its benign __inode_add_lru()
	 * early-return path (which simply caches the inode on the sb LRU, touching
	 * no other list) when (sb->s_flags & SB_ACTIVE); without SB_ACTIVE it instead
	 * falls into the evict branch, which runs inode_lru_list_del()/inode_sb_list_del()
	 * and destroy_inode() on every replayed inode.  Doing that alloc/evict/destroy
	 * cycling repeatedly (pre-SB_ACTIVE, before the inode cache is warm) corrupts
	 * the VFS inode lists: freshly-iget'd I_NEW inodes have i_lru/i_sb_list left at
	 * stale slab-reuse values (inode_init_always() does not initialize them; only the
	 * one-time slab ctor does), and evicting them trips list-debug BUGs ("next is
	 * NULL" / "next->prev should be X but was NULL").  Setting SB_ACTIVE here makes
	 * replay's iput()s cache inodes instead of evicting them, sidestepping the whole
	 * fragile pre-mount eviction path.  The VFS ORs SB_ACTIVE in again later; this
	 * is not undone on a clean mount.  s_op must be installed first so that any
	 * writeback during replay has a valid super_operations.
	 */
	sb->s_op = &briefs_super_ops;
	/* Enable NFS export with generation-based file handles. */
	sb->s_export_op = &briefs_export_ops;
	/*
	 * Publish the xattr handlers so the VFS resolves get/set/listxattr for
	 * the user/trusted/security namespaces through them.  This must be set
	 * before any inode is allocated: alloc_inode() auto-sets IOP_XATTR on
	 * every inode when sb->s_xattr is non-NULL (fs/inode.c), which gates
	 * xattr_resolve_name().  The .listxattr inode op (briefs_xattr_list)
	 * reads the on-disk xattr block directly.
	 */
	sb->s_xattr = briefs_xattr_handlers;
	sb->s_flags |= SB_ACTIVE;
	/* Enable POSIX ACL permission checking (IS_POSIXACL).  Must be set
	 * before any inode is allocated: generic_permission -> acl_permission
	 * -> .get_inode_acl is only reached when this flag is on.  ACLs are
	 * stored as system.posix_acl_access/_default xattrs; volumes without
	 * any ACL xattr fall back to plain mode permission. */
	sb->s_flags |= SB_POSIXACL;

#if BRIEFS_HAS_CGROUPWB_FIX
	/*
	 * Enable cgroup-aware writeback: per-inode wb ownership is
	 * charged to the dirtier's cgroup, making io.stat and
	 * generic/563 work.  Disabled before BRIEFS_HAS_CGROUPWB_FIX
	 * (see compat/compat.h): the stable trees carry only the v1
	 * wb-switch race fix (cba38ec4cbd3), which the 2026-10-07 gate
	 * round proved insufficient on 6.12.111 -- the cgwb-offline path
	 * UAF'd a freed BrieFS dir inode and wedged every umount; the
	 * per-sb isw drain rework is mainline 7.2+ only.  Must be set
	 * before any inode is allocated: journal replay below creates
	 * inodes and inode_cgwb_enabled() is consulted at inode
	 * creation.
	 */
	sb->s_iflags |= SB_I_CGROUPWB;
#endif

	/*
	 * Replay journal on mount (unless the user asked to skip it).
	 *
	 * If the underlying block device is read-only and the journal has records
	 * that need replay, refuse the mount.  A read-only device cannot durably
	 * write back the metadata buffers that replay mutates, so allowing replay
	 * would risk inconsistent state.  The caller can use -o norecovery,ro if
	 * they explicitly want to inspect the filesystem without replay.
	 */
	if (!(bsi->mount_flags & BRIEFS_MF_NORECOVERY)) {
		u64 log_start = le64_to_cpu(bsb->journal_log_start);
		u64 log_end = le64_to_cpu(bsb->journal_log_end);

		if (log_start != log_end && bdev_read_only(sb->s_bdev)) {
			pr_err("briefs: cannot mount dirty filesystem on read-only device\n");
			ret = -EROFS;
			goto out_no_journal;
		}
	}

	if (bsi->mount_flags & BRIEFS_MF_NORECOVERY) {
		if (!sb_rdonly(sb)) {
			pr_err("briefs: norecovery requires a read-only mount\n");
			ret = -EINVAL;
			goto out_no_journal;
		}
		pr_info("briefs: norecovery requested; skipping journal replay\n");
	} else {
		ret = briefs_journal_replay(bsi->journal);
		if (ret) {
			pr_err("briefs: journal replay failed: %d\n", ret);
			goto out_no_journal;
		}
	}

	/* BrieFS tracks file size, extent offsets/lengths, and extent counts in
	 * 64-bit fields throughout, so the only file-size gate is the VFS s_maxbytes
	 * default (MAX_NON_LFS, ~2 GiB).  Raise it to the page-cache ceiling; the
	 * allocator returns ENOSPC well before this binds. */
	sb->s_maxbytes = MAX_LFS_FILESIZE;

	/* On-disk timestamps are __le64 sec + __le64 nsec (briefs.h:314-321) and
	 * every conversion preserves nanoseconds, so match that granularity here.
	 * The inherited default (NSEC_PER_SEC = 1 s) truncates the generic VFS
	 * timestamp updates (atime/mtime/ctime via current_time()) to whole
	 * seconds; s_time_gran = 1 keeps sub-second resolution. All BrieFS time
	 * writes use current_time() (the same coarse clock the VFS uses in
	 * notify_change/file_update_time) so a BrieFS-set time can never run
	 * ahead of a later VFS-set time -- mixing current_time() (coarse) with
	 * ktime_get_real_ts64() (fine) let a post-create chmod record a ctime
	 * nominally before the fine-grained creation mtime (generic/423).
	 * ext4/xfs/btrfs/f2fs use the same value. */
	sb->s_time_gran = 1;

	/* Drop every inode the replay pass cached.
	 *
	 * Journal replay applies records in commit order, but a directory-add
	 * record (replay_dir_update) must iget() the *parent* to operate on its
	 * trie, and that iget happens BEFORE the parent's own inode_full/inode_update
	 * record is replayed.  The iget therefore reads the parent's pre-update
	 * on-disk state and caches it; the subsequent inode_full write updates the
	 * on-disk inode block (sync_dirty_buffer) but leaves the cached VFS inode
	 * stale -- most importantly nlinks, which the cached copy never sees
	 * bumped.  fill_super's briefs_iget(root) below would then return that stale
	 * cached root, and across crash-remount mkdir/rmdir cycles root's nlink
	 * never advanced (2->2->2->1->1->1->0), eventually hitting 0 on umount and
	 * freeing root's inode slot -> the shared inode-table block (ino 1/2/3)
	 * gets zeroed, and the next mount cannot iget root (generic/321 subtest 3).
	 *
	 * evict_inodes() is the standard umount-style sweep: it disposes every
	 * i_count==0, non-I_NEW inode on sb->s_inodes.  All replay-cached parents
	 * are unreferenced (replay_dir_update iput()s them) and not I_DIRTY (the
	 * replay path persists inode blocks via sync_dirty_buffer, not
	 * mark_inode_dirty), so eviction is lossless -- the synced inode blocks
	 * live in the block device's buffer cache, not the inode mappings, and the
	 * root iget below re-reads the now-correct nlinks.  SB_ACTIVE remains set;
	 * it only governed the during-replay iput() path (see the comment above),
	 * not this post-replay sweep.
	 */
	evict_inodes(sb);

	root_inode = briefs_iget(sb, _BRIEFS_ROOT_INO);
	if (IS_ERR(root_inode)) {
		pr_err("BrieFS: error getting root inode.\n");
		ret = PTR_ERR(root_inode);
		goto out_no_root;
	}

	ret = -ENOMEM;

	sb->s_root = d_make_root(root_inode);
	if (!sb->s_root) {
		pr_err("briefs: d_make_root failed\n");
		goto out_iput;
	}

	bsi->data_blocks = le64_to_cpu(bsb->data_blocks);
	bsi->free_data_blocks = le64_to_cpu(bsb->free_data_blocks);
	/* Compute inode counts from the inode allocator pyramid */
	bsi->num_inodes = bsi->inode_alloc.block_count;
	bsi->free_inodes = bsi->inode_alloc.free_count;

	/* Observability surfaces: register this sb on the global list (consumed
	 * by /proc/fs/briefs/mounts), add its per-sb sysfs attributes (always on),
	 * and — only under -o debug — its per-sb debugfs tree. All best-effort;
	 * the put_super teardown counterparts are guarded so a failed add is a
	 * no-op on remove. Done after d_make_root succeeds. */
	briefs_sb_list_add(bsi);
	briefs_sysfs_add_sb(sb);
	briefs_debugfs_add_sb(sb);

	pr_info("briefs: superblock loaded, mounting successful\n");

	if (!sb_rdonly(sb))
		briefs_mark_buffer_dirty(bh, sb);

	return 0;

	out_no_journal:
	pr_err("briefs: journal init failed.\n");
	goto out_release;

out_no_root:
	pr_err("briefs: get root inode failed.\n");
	goto out_release;

out_iput:
	iput(root_inode);
	goto out_release;

out_no_fs:
	pr_err("VFS: Can't find a BrieFS filesystem on device %s.\n", sb->s_id);

out_release:
	if (bsi)
		bsi->sb_bh = NULL;
	brelse(bh);
	goto out;

out_bad_hblock:
	ret = -EINVAL;
	pr_err("BrieFS: blocksize too small for device.\n");
	goto out;

out_bad_sb:
	/*
	 * sb_bread() of the superblock failed.  ret may be 0 here:
	 * briefs_parse_options() ran successfully and reset ret to 0, and the
	 * -EINVAL initializer at the top of fill_super was overwritten.  Without
	 * an explicit error here, fill_super returns 0 without ever setting
	 * sb->s_root, so mount_bdev() returns dget(NULL) == NULL -- a NULL
	 * root dentry.  legacy_get_tree() then dereferences root->d_sb and
	 * oopses (a superblock I/O error becomes a kernel NULL-deref instead
	 * of a clean -EIO mount failure).  Set the error explicitly.
	 */
	ret = -EIO;
	pr_err("BrieFS: unable to read superblock.\n");

out:
	briefs_teardown_bsi(bsi, BRIEFS_TD_ALL);
	sb->s_fs_info = NULL;
	kfree(bsi);
	pr_debug("briefs: fill_super returning %d\n", ret);
	return ret;
}

/* briefs_put_super - cleanup superblock */
void briefs_put_super(struct super_block *sb) {
	struct briefs_sb_info *bsi = sb->s_fs_info;

	pr_debug("briefs: put_super enter\n");

	if (bsi) {
		/* Drain the trie-prefetch cascade FIRST: its workers
		 * blocking-read trie pages through the sb, so they must
		 * all complete before any teardown below. */
		briefs_teardown_bsi(bsi, BRIEFS_TD_WQ);

		/* Quiesce observability surfaces before tearing bsi down so no
		 * debugfs/sysfs/proc reader races with the journal/alloc/sb_bh
		 * cleanup below. sysfs kobject_del drains in-flight kernfs show
		 * ops (and blocks new ones); the debugfs dir and the /proc list
		 * entry are removed first. */
		briefs_debugfs_remove_sb(sb);
		if (!list_empty(&bsi->sb_list))
			briefs_sb_list_del(bsi);
		briefs_sysfs_remove_sb(sb);

		/*
		 * Write back all dirty metadata buffers before checkpointing the
		 * journal.  BrieFS metadata lives in the bdev buffer cache and is
		 * dirtied by briefs_persist_disk_inode() / briefs_mark_buffer_dirty();
		 * a journal record that references a metadata block is not truly
		 * durable until that block is also on disk.  If we checkpoint a
		 * clean journal while inode/trie buffers are still dirty, a later
		 * clean mount sees stale on-disk metadata and has no journal records
		 * left to replay (generic/417: directory root stale after a
		 * NOLOGFLUSH shutdown/umount/remount cycle).
		 *
		 * briefs_journal_flush_owned() writes each tracked block back
		 * per-buffer, loop-free with quiesce-on-EIO, instead of the looping
		 * sync_blockdev() -- a loop-free backstop for any late-dirtied buffer
		 * after sync_fs, and the generic/475 umount-redirty-EIO fix.  The
		 * always-checkpoint below follows.
		 */
		if (bsi->journal)
			briefs_journal_flush_owned(bsi->journal);

		/*
		 * Always checkpoint the journal before unmount.
		 *
		 * briefs_journal_sync() (called by sync(2)/syncfs(2) via
		 * briefs_sync_fs) flushes pending record buffers to disk and
		 * clears ->dirty, but it does NOT advance journal_log_start:
		 * only a checkpoint does that.  If we gate the unmount
		 * checkpoint on ->dirty, a workload that ran sync but not
		 * fsync leaves the journal with log_start < log_end and
		 * ->dirty == false, so this checkpoint is skipped and the
		 * uncheckpointed records survive into the next mount.  Remount
		 * then replays them, and replay_dir_update() ->
		 * briefs_trie_insert() -> briefs_trie_page_init() can allocate
		 * a fresh trie page out of a block the (stale, replay-rebuilt)
		 * allocator considers free but that is actually in use as file
		 * data -- briefs_trie_page_init() zeroes it and writes the
		 * TRNP magic, clobbering the file's data block.  generic/029,
		 * 030, and 032 all hit this on a clean unmount+remount (the
		 * file's block-at-offset-0 becomes a trie page; 030 subtest 3
		 * loses the whole file).  Dropping the ->dirty guard makes a
		 * clean unmount always advance log_start to log_end, so the
		 * journal is clean on disk and remount replays nothing.
		 * __briefs_journal_checkpoint_locked() is a no-op-plus-redundant
		 * checkpoint-block-write when the journal is already clean, so
		 * this is safe for the nothing-pending case.  This fixes the
		 * clean-unmount replay family only; the crash-replay family
		 * (generic/547 #2, dm-thin drop-writes) is separate and still
		 * needs defer-trie-free-until-checkpoint.
		 */
		if (bsi->journal) {
			/*
			 * Skip the unmount checkpoint when the filesystem was
			 * shut down (XFS_IOC_GOINGDOWN).  A forced shutdown
			 * deliberately leaves the journal dirty -- log_start <
			 * log_end after the LOGFLUSH path flushed its records
			 * without retiring them -- so the next mount replays it
			 * (generic/052: shutdown -> dirty log -> mount with
			 * replay -> clean log).  Checkpointing here would advance
			 * log_start to log_end and discard the exact records
			 * replay is meant to consume.  Clean unmounts do not set
			 * BRIEFS_MF_SHUTDOWN, so they still checkpoint; that is
			 * the f8ef293 fix for the generic/029/030/032
			 * clean-unmount replay clobber, unaffected here.  The
			 * metadata-buffer flush above (briefs_journal_flush_owned)
			 * and the superblock sync below still run, so on-disk
			 * metadata stays current (generic/417) and the dirty
			 * log_start/log_end are persisted for the next mount.
			 * Replay is idempotent, so re-applying records over
			 * already-flushed metadata is safe.
			 */
			if (!(bsi->mount_flags & BRIEFS_MF_SHUTDOWN)) {
				int ckret = briefs_journal_checkpoint(bsi->journal);

				/*
				 * One checkpoint call may not empty the
				 * journal: since the generic/273 reorder
				 * (retire before the pending-records sync),
				 * the checkpoint's own pending sync runs
				 * after its retire and can commit one more
				 * block past it -- typically the evict-time
				 * inode writeback records that arrive after
				 * sync_fs already ran (generic/052: shutdown
				 * -> mount with replay -> ls atime -> unmount
				 * left log_end = log_start + 1, a "dirty log"
				 * on a clean unmount whose record range then
				 * replays at the next mount exactly like the
				 * 029/030/032 family this checkpoint exists
				 * to prevent).  There are no concurrent
				 * journal writers under put_super, and every
				 * checkpoint call drains metadata and the
				 * allocator bitmaps before it retires, so
				 * re-checkpointing until the persisted window
				 * is empty converges in one extra call and
				 * never retires anything unflushed.
				 */
				if (!ckret) {
					int tries;

					for (tries = 0; tries < 4 && !ckret; tries++) {
						if (briefs_journal_is_clean(bsi->journal))
							break;
						ckret = briefs_journal_checkpoint(bsi->journal);
					}
					if (ckret || !briefs_journal_is_clean(bsi->journal))
						pr_err("briefs: journal still not clean after unmount checkpoints; next mount will replay\n");
				}

				if (ckret)
					pr_err("briefs: unmount checkpoint failed (err=%d); journal may replay on next mount\n",
					       ckret);
			}
		}

		/* Sync allocation trie to disk */
		pr_debug("briefs: syncing allocation trie\n");
		briefs_alloc_sync(&bsi->alloc);

		/*
		 * Persist superblock free counts. briefs_journal_sync_superblock
		 * refreshes them from the allocator state first.
		 */
		if (bsi->journal)
			briefs_journal_sync_superblock(bsi->journal);

		pr_debug("briefs: cleaning up journal\n");
		briefs_teardown_bsi(bsi, BRIEFS_TD_JOURNAL);

		pr_debug("briefs: syncing inode allocator\n");
		briefs_alloc_sync(&bsi->inode_alloc);

		/*
		 * Issue a drive-level flush so all metadata written during unmount
		 * is durable on the underlying block device.  In Linux 6.12
		 * sync_blockdev() no longer submits a REQ_PREFLUSH bio; without this
		 * explicit flush, volatile-cache devices and the dm-log-writes
		 * target used by generic/455 can leave the final unmount writes in
		 * their unflushed queue.  Those writes are then logged after the
		 * post-umount "end" mark, so replaying up to "end" omits them and
		 * the crash-replay md5 check fails.
		 */
		{
			int flush_ret = briefs_order_flush(sb);
			if (flush_ret)
				pr_err("briefs: unmount flush failed (err=%d)\n",
				       flush_ret);
		}

		/*
		 * Evict all remaining inodes BEFORE freeing allocator bitmaps.
		 * This prevents briefs_free_block() from being called after
		 * briefs_alloc_cleanup() has set l0/l1/l2 to NULL (generic/052 crash).
		 */
		pr_debug("briefs: evicting remaining inodes\n");
		evict_inodes(sb);

		pr_debug("briefs: calling alloc_cleanup\n");
		briefs_teardown_bsi(bsi, BRIEFS_TD_ALLOC);
		pr_debug("briefs: alloc_cleanup done\n");

		briefs_teardown_bsi(bsi, BRIEFS_TD_SB_BH);
		briefs_teardown_bsi(bsi, BRIEFS_TD_PCPU);
	}

	briefs_trie_cleanup_state(sb);

	pr_debug("briefs: put_super\n");
}
/* shamelessly yoinking from xiafs - incomplete */
int briefs_statfs(struct dentry *dentry, struct kstatfs *buf) {
	struct super_block *sb = dentry->d_sb;
	struct briefs_sb_info *sbi = briefs_sb(sb);
	u64 id = huge_encode_dev(sb->s_bdev->bd_dev);
	buf->f_type = sb->s_magic;
	buf->f_bsize = sb->s_blocksize;
	/*
	 * The allocator state is authoritative for free space; the superblock
	 * cached values may be stale between checkpoints.  f_bfree/f_bavail
	 * exclude meta_shield: those blocks are reserved for future B+tree
	 * metadata of outstanding unwritten-extent reservations (ext4-style),
	 * not available to data writers, so df reports the data-allocatable free.
	 */
	{
		u64 shield = sbi->alloc.meta_shield;
		u64 free_data = sbi->alloc.free_count > shield
			? sbi->alloc.free_count - shield : 0;

		buf->f_blocks = sbi->alloc.block_count;
		buf->f_bfree = free_data;
		buf->f_bavail = free_data;
	}
	buf->f_files = sbi->inode_alloc.block_count;
	buf->f_ffree = sbi->inode_alloc.free_count;
	buf->f_namelen = BRIEFS_NAME_LEN;
	buf->f_fsid.val[0] = (u32)id;
	buf->f_fsid.val[1] = (u32)(id >> 32);
	return 0;
}
/* briefs_umount_begin - called before unmount */
void briefs_umount_begin(struct super_block *sb) {
	pr_debug("briefs: umount_begin\n");
}
/* briefs_kill_sb - called when sb is being destroyed */
void briefs_kill_sb(struct super_block *sb) {
	struct briefs_sb_info *bsi = sb->s_fs_info;

	pr_debug("briefs: kill_sb\n");
	kill_block_super(sb);

	/* bsi was only ever freed on the fill_super failure path; every
	 * successful mount leaked one.  put_super has already run, so
	 * nothing else touches bsi past this point.  fill_super's error
	 * path NULLs s_fs_info before failing, so bsi is NULL for mounts
	 * that never came up.
	 */
	kfree(bsi);
}
