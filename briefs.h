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

/* BrieFS magic number */
#define _BRIEFS_SUPER_MAGIC 0x504C434E /* "PLCN" */
#define _BRIEFS_INODE_MAGIC 0x494E4F44  /* "INOD" */

/* Define the number of reserved/padding bytes in the superblock */
#define _BRIEFS_SUPER_RESERVED 648

#define _BRIEFS_ROOT_INO 1
#define _BRIEFS_BAD_INO  2

/* Default values */
#define BRIEFS_BLOCK_SIZE 4096
#define BRIEFS_BLOCK_SHIFT 12
#define BRIEFS_INODE_SIZE 512
#define BRIEFS_INODE_INLINE_DATA_SIZE 256
#define BRIEFS_NAME_LEN 255
#define BRIEFS_DELALLOC_RUN_MAX 256	/* max blocks per coalesced write run */
#define BRIEFS_INODE_BLOCK_LOCKS 64	/* hash buckets for inode-block RMW locks */
#define BRIEFS_BTREE_ERROR_LIMIT 100	/* circuit breaker: max btree checksum errors before RO remount */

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
 *   This is safe as long as no other code acquires xattr_sem then
 *   waits for alloc->lock while holding another lock in the chain.
 *   TODO: refactor xattr to allocate blocks before taking xattr_sem.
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

/* Semantic versioning, yo.  Keep in lockstep with the same three
 * numbers in briefs-utils' briefs/briefs.go (BrieFSPatchVersion etc.):
 * mkfs stamps them into the superblock, and only the minor is
 * enforced anywhere (mount gate in super.c, ReadSuperblock in utils)
 * -- the major and patch are declaration-only.
 */
#define _BRIEFS_MAJOR_VER 0
#define _BRIEFS_MINOR_VER 9
#define _BRIEFS_PATCH_VER 7

/* Journal magic */
#define JOURNAL_MAGIC 0x4A4E4C5A  /* "JNLZ" */
#define CHECKPOINT_MAGIC 0x43485053  /* "CHPS" */

/* Journal record types */
enum journal_record_type {
	JRN_NONE = 0,
	JRN_EXTENT_ALLOC,
	JRN_EXTENT_FREE,
	JRN_INODE_UPDATE,
	JRN_INODE_ALLOC,
	JRN_INODE_FREE,
	JRN_TRIE_ALLOC,
	JRN_DIR_UPDATE,
	JRN_CHECKPOINT,
	JRN_INODE_FULL,
	JRN_SYMLINK_DATA,
	JRN_XATTR_DATA,
	JRN_END,
};

/* Journal record header (16 bytes) */
struct journal_record_hdr {
	__le32 type;          /* enum journal_record_type */
	__le32 flags;         /* JRN_FLAG_* */
	__le32 data_len;      /* bytes of data following header */
	__le32 checksum;      /* crc32c of type + flags + data_len + data */
};

/* Record data structures (on-disk, little endian) */

/* JRN_EXTENT_ALLOC */
struct jrn_extent_alloc {
	__le64 ino;           /* inode being modified */
	__le64 offset;        /* logical block offset */
	__le64 length;        /* number of blocks allocated */
	__le64 phys_start;    /* starting physical block */
	__le32 extent_index;  /* which extent slot this affects */
	__u8 reserved[44];    /* padding to 64 bytes */
};

/* JRN_EXTENT_FREE */
struct jrn_extent_free {
	__le64 ino;           /* inode being modified */
	__le64 offset;        /* logical block offset */
	__le64 phys_start;    /* starting physical block */
	__le64 length;        /* number of blocks freed */
	__u8 reserved[48];    /* padding to 64 bytes */
};

/* JRN_INODE_UPDATE */
struct jrn_inode_update {
	__le64 ino;           /* inode being modified */
	__le32 mode;
	__le32 nlink;
	__le32 uid;
	__le32 gid;
	__le64 size;
	__le64 atime_sec;
	__le64 atime_nsec;
	__le64 mtime_sec;
	__le64 mtime_nsec;
	__le64 ctime_sec;
	__le64 ctime_nsec;
	__le32 flags;
	__le32 reserved;
	__le64 generation;     /* inode generation; guard against replay on a reused inode slot */
};

/* JRN_INODE_ALLOC */
struct jrn_inode_alloc {
	__le64 ino;           /* inode number being allocated */
	__le32 mode;
	__le32 nlink;
	__le32 uid;
	__le32 gid;
	__le32 reserved1;
	__le64 reserved2;
};

/* JRN_INODE_FREE */
struct jrn_inode_free {
	__le64 ino;           /* inode being freed */
	__le32 reserved[3];
	__le64 reserved2;
};

/* JRN_TRIE_ALLOC - log allocation/free of a packed directory-trie page */
struct jrn_trie_alloc {
	__le64 block;      /* absolute data block used as a trie page */
	__le32 op;         /* 0 = allocated, 1 = freed */
	__le32 reserved;
};

/* JRN_DIR_UPDATE */
struct jrn_dir_update {
	__le64 parent_ino;
	__le64 child_ino;
	__le32 name_len;
	__u8 name[255];
	__u8 op;              /* 0 = add, 1 = delete */
	__u8 ftype;           /* d_type (DT_* >> 12 form: 4=dir, 8=reg, 10=lnk, ...) for op=0 */
	__u8 reserved[1];
};

/* JRN_INODE_FULL - complete 512-byte on-disk inode snapshot */
struct jrn_inode_full {
	__le64 ino;               /* inode number */
	__u8 inode_data[512];     /* raw little-endian disk inode */
	__u8 reserved[40];        /* padding to 560 bytes */
};

/* JRN_SYMLINK_DATA - inline symlink target bytes */
struct jrn_symlink_data {
	__le64 ino;           /* symlink inode */
	__le64 phys;          /* physical block holding the target */
	__le32 target_len;    /* number of target bytes that follow */
	__u8   target[];      /* symlink target bytes (no trailing NUL) */
};

/* JRN_XATTR_DATA - content of an inode's xattr block (crash-restore).
 *
 * xattr blocks hold user data that cannot be re-derived on journal replay
 * (unlike directory tries, which replay re-derives from JRN_DIR_UPDATE
 * records), so each block write logs its full content here.  Pass-1 reserves
 * the named data block (idempotent briefs_reserve_block); pass-2 writes
 * @used_size bytes of block content back to @phys_block, zeroes the tail, and
 * recomputes the block CRC (the on-disk CRC at offset 4080 lies beyond
 * @used_size, so it is not carried in the record).
 *
 * A journal record must fit within one 4096-byte journal block, so the total
 * record payload (this struct) is capped at 4064 bytes (4096 minus the 16-byte
 * block header and 16-byte record header).  With a 20-byte fixed prefix that
 * bounds @used_size to BRIEFS_XATTR_MAX_USED (4044); callers that would exceed
 * it return -ENOSPC/-ERANGE before logging.
 */
struct jrn_xattr_data {
	__le64 ino;           /* owning inode */
	__le64 phys_block;    /* absolute block holding the xattr block */
	__le32 used_size;     /* bytes of block content that follow (<=4044) */
	__u8   data[];        /* xattr block content [0,used_size) */
};

/* JRN_CHECKPOINT */
struct jrn_checkpoint {
	__le64 checkpoint_seq;
	__le32 record_count;
	__le32 reserved1;
	__le64 log_sequence_end;
	__le64 trie_root_node;
	__le64 free_data_count;
	__le64 free_inode_count;
	__le64 reserved2;
};

/* Compute CRC32C checksum (the frozen nonstandard variant -- see crc32c.c) */
__u32 briefs_crc32c(__u32 crc, const void *data, size_t len);
/* Build the slicing tables; called once from module init */
void briefs_crc32c_init(void);

/* Journal block header (16 bytes) */
struct journal_block_header {
	__le32 magic;         /* JOURNAL_MAGIC */
	__le32 block_seq;     /* monotonically increasing */
	__le32 record_count;  /* number of records in this block */
	__le32 reserved;
};

/* Journal block (one block on disk, includes header + records) */
struct journal_block {
	struct journal_block_header header;
	unsigned char records[];
};

/* Superblock - block 0, 4096 bytes */
struct briefs_superblock {
	__le64 magic;

	/* 8 byte version numbers is a bit ridiculous, but it makes memory
	 * alignment a lot easier. At least there's tons of extra space in the
	 * superblock for it.
	 */
	__le64 major_version;
	__le64 minor_version;
	__le64 patch_version;

	__le64 total_blocks;
	__le64 data_blocks;
	__le64 block_size;
	__le64 inode_size;
	__le64 blocks_per_group;
	__le64 inodes_per_group;
	__le64 fs_created;
	__le64 fs_last_mounted;
	__le64 fs_last_checkpoint;
	/* tracked by trie root free_count */
	__le64 free_data_blocks;
	__le64 free_inodes;
	__le64 root_inode_number;
	__le64 feature_compat;
	__le64 feature_ro_compat;
	__le64 feature_incompat;

	/* 128-bit uuid for this volume */
	__u8 uuid[16];

	/* The below is particularly subject to change */
	__le64 eat_offset;
	__le64 eat_blocks;
	__le64 trie_root_block;
	__le64 trie_blocks_used;
	__le64 trie_node_pool_start;
	__le64 trie_node_pool_size;
	__le64 inode_bitmap_offset;
	__le64 inode_bitmap_blocks;
	__le64 inode_table_offset;
	__le64 journal_offset;
	__le64 journal_blocks;
	__le64 checkpoint_seq;
	__le64 journal_log_start;
	__le64 journal_log_end;
	__le64 reserved_journal[4];

	/* utf8, null padded */
	unsigned char label[64];

	/* Superblock padding */
	unsigned char reserved[_BRIEFS_SUPER_RESERVED];
}; /* 1024 bytes */

/*
 * feature_incompat bits (superblock field feature_incompat at offset 144).
 * A clean break gates the on-disk format: mkfs sets the bits for the features
 * it writes; mount/fsck reject an image whose incompat bits are not all
 * understood. The v0.9.0 B+ tree extent index is the first one.
 */
#define BRIEFS_FEATURE_INCOMPAT_BTREE 0x0000000000000001ULL /* B+ tree extent index (v0.9.0) */

/* Extent entry - 32 bytes (in-memory, CPU endian) */
struct briefs_extent {
	__u64 offset;
	__u64 phys;
	__u64 len;
	__u32 flags;
	__u32 pad;
};

/* On-disk extent entry - 32 bytes (little endian) */
struct briefs_disk_extent {
	__le64 offset;
	__le64 phys;
	__le64 len;
	__le32 flags;
	__le32 pad;
};

/* Inode flags (internal state; not visible to chattr/lsattr) */
#define InodeFlagReserved    0x00000001
#define InodeFlagCompressed  0x00000002
#define InodeFlagIndexed     0x00000004
#define InodeFlagInlineData  0x00000008

/* User-visible inode flags stored in disk_inode.user_flags.  These match the
 * standard FS_*_FL values from include/uapi/linux/fs.h so chattr/lsattr work
 * without translation at the UAPI boundary. */
#define BRIEFS_USER_FLAG_SYNC      FS_SYNC_FL      /* 0x00000008 */
#define BRIEFS_USER_FLAG_IMMUTABLE FS_IMMUTABLE_FL /* 0x00000010 */
#define BRIEFS_USER_FLAG_APPEND    FS_APPEND_FL    /* 0x00000020 */
#define BRIEFS_USER_FLAG_NODUMP    FS_NODUMP_FL    /* 0x00000040 */
#define BRIEFS_USER_FLAG_NOATIME   FS_NOATIME_FL   /* 0x00000080 */
#define BRIEFS_USER_FLAG_DIRSYNC   FS_DIRSYNC_FL   /* 0x00010000 */

#define BRIEFS_USER_FLAG_ALL \
	(BRIEFS_USER_FLAG_SYNC | BRIEFS_USER_FLAG_IMMUTABLE | \
	 BRIEFS_USER_FLAG_APPEND | BRIEFS_USER_FLAG_NODUMP | \
	 BRIEFS_USER_FLAG_NOATIME | BRIEFS_USER_FLAG_DIRSYNC)

#define BRIEFS_XFLAG_SUPPORTED \
	(FS_XFLAG_SYNC | FS_XFLAG_IMMUTABLE | FS_XFLAG_APPEND | \
	 FS_XFLAG_NODUMP | FS_XFLAG_NOATIME)

static inline u32 briefs_user_flags_to_xflags(u32 user_flags)
{
	u32 xflags = 0;

	if (user_flags & BRIEFS_USER_FLAG_SYNC)
		xflags |= FS_XFLAG_SYNC;
	if (user_flags & BRIEFS_USER_FLAG_IMMUTABLE)
		xflags |= FS_XFLAG_IMMUTABLE;
	if (user_flags & BRIEFS_USER_FLAG_APPEND)
		xflags |= FS_XFLAG_APPEND;
	if (user_flags & BRIEFS_USER_FLAG_NODUMP)
		xflags |= FS_XFLAG_NODUMP;
	if (user_flags & BRIEFS_USER_FLAG_NOATIME)
		xflags |= FS_XFLAG_NOATIME;
	return xflags;
}

static inline u32 briefs_xflags_to_user_flags(u32 xflags)
{
	u32 user_flags = 0;

	if (xflags & FS_XFLAG_SYNC)
		user_flags |= BRIEFS_USER_FLAG_SYNC;
	if (xflags & FS_XFLAG_IMMUTABLE)
		user_flags |= BRIEFS_USER_FLAG_IMMUTABLE;
	if (xflags & FS_XFLAG_APPEND)
		user_flags |= BRIEFS_USER_FLAG_APPEND;
	if (xflags & FS_XFLAG_NODUMP)
		user_flags |= BRIEFS_USER_FLAG_NODUMP;
	if (xflags & FS_XFLAG_NOATIME)
		user_flags |= BRIEFS_USER_FLAG_NOATIME;
	return user_flags;
}

/* briefs_extent / briefs_disk_extent .flags bits.  Currently only one is
 * defined: an extent allocated by fallocate() that has not yet been written
 * to.  Its blocks are zeroed on allocation, so reads return zeros and no
 * read-path change is needed, but the flag lets fiemap report the extent as
 * FIEMAP_EXTENT_UNWRITTEN.  A write into the extent converts it (clears the
 * bit) so a subsequent fiemap reports it as written data. */
#define BRIEFS_EXT_UNWRITTEN 0x00000001u

/* Inode - 512 bytes (in-memory, CPU endian) */
struct briefs_inode {
	__u64 inode_number;
	__u64 magic;
	__u32 filemode;
	__u32 uid;
	__u32 gid;
	__u32 _pad0;               /* explicit padding for u64 alignment */
	__u64 filesize;
	__u64 ctime_sec;
	__u64 ctime_nsec;
	__u64 atime_sec;
	__u64 atime_nsec;
	__u64 mtime_sec;
	__u64 mtime_nsec;
	__u64 creation_time_sec;
	__u64 creation_time_nsec;
	__u32 nlinks;
	__u32 num_extents_inline;
	__u64 extent_inline_base;
	__u64 num_extents_total; /* inline + overflow */
	union {
		struct briefs_extent inline_extents[8];
		__u8 inline_data[256];
	};
	__u64 xattr_offset;
	__u64 xattr_size;
	__u64 parent_inode;
	__u32 unused; 		   /* used to duplicate nlinks, renamed */
	__u32 flags;
	__u64 dir_trie_root;       /* packed trie node reference: (block << 6) | slot (dirs only) */
	__u64 rdev;                /* device number (block/char special files) */
	__u64 generation;         /* inode generation for stable NFS file handles */
	__u32 user_flags;         /* FS_*_FL bits visible to chattr/lsattr */
	__u8 reserved[68];        /* zero padded to 512 bytes */
};

/* On-disk inode - 512 bytes (little endian) */
struct briefs_disk_inode {
	__le64 inode_number;
	__le64 magic;
	__le32 filemode;
	__le32 uid;
	__le32 gid;
	__le32 _pad0;
	__le64 filesize;
	__le64 ctime_sec;
	__le64 ctime_nsec;
	__le64 atime_sec;
	__le64 atime_nsec;
	__le64 mtime_sec;
	__le64 mtime_nsec;
	__le64 creation_time_sec;
	__le64 creation_time_nsec;
	__le32 nlinks;
	__le32 num_extents_inline;
	__le64 extent_inline_base;
	__le64 num_extents_total;
	union {
		struct briefs_disk_extent inline_extents[8];
		__u8 inline_data[256];
	};
	__le64 xattr_offset;
	__le64 xattr_size;
	__le64 parent_inode;
	__le32 unused;
	__le32 flags;
	__le64 dir_trie_root;
	__le64 rdev;
	__le64 generation;
	__le32 user_flags;       /* FS_*_FL bits visible to chattr/lsattr */
	__u8 reserved[68];
};

static inline void briefs_disk_extent_to_cpu(const struct briefs_disk_extent *src,
                                              struct briefs_extent *dst)
{
	dst->offset = le64_to_cpu(src->offset);
	dst->phys = le64_to_cpu(src->phys);
	dst->len = le64_to_cpu(src->len);
	dst->flags = le32_to_cpu(src->flags);
	dst->pad = le32_to_cpu(src->pad);
}

static inline void briefs_cpu_extent_to_disk(const struct briefs_extent *src,
                                              struct briefs_disk_extent *dst)
{
	dst->offset = cpu_to_le64(src->offset);
	dst->phys = cpu_to_le64(src->phys);
	dst->len = cpu_to_le64(src->len);
	dst->flags = cpu_to_le32(src->flags);
	dst->pad = cpu_to_le32(src->pad);
}

static inline void briefs_disk_inode_to_cpu(const struct briefs_disk_inode *src,
                                             struct briefs_inode *dst)
{
	int i;

	dst->inode_number = le64_to_cpu(src->inode_number);
	dst->magic = le64_to_cpu(src->magic);
	dst->filemode = le32_to_cpu(src->filemode);
	dst->uid = le32_to_cpu(src->uid);
	dst->gid = le32_to_cpu(src->gid);
	dst->_pad0 = le32_to_cpu(src->_pad0);
	dst->filesize = le64_to_cpu(src->filesize);
	dst->ctime_sec = le64_to_cpu(src->ctime_sec);
	dst->ctime_nsec = le64_to_cpu(src->ctime_nsec);
	dst->atime_sec = le64_to_cpu(src->atime_sec);
	dst->atime_nsec = le64_to_cpu(src->atime_nsec);
	dst->mtime_sec = le64_to_cpu(src->mtime_sec);
	dst->mtime_nsec = le64_to_cpu(src->mtime_nsec);
	dst->creation_time_sec = le64_to_cpu(src->creation_time_sec);
	dst->creation_time_nsec = le64_to_cpu(src->creation_time_nsec);
	dst->nlinks = le32_to_cpu(src->nlinks);
	dst->num_extents_inline = le32_to_cpu(src->num_extents_inline);
	dst->extent_inline_base = le64_to_cpu(src->extent_inline_base);
	dst->num_extents_total = le64_to_cpu(src->num_extents_total);
	if (le32_to_cpu(src->flags) & InodeFlagInlineData)
		memcpy(dst->inline_data, src->inline_data, sizeof(dst->inline_data));
	else
		for (i = 0; i < 8; i++)
			briefs_disk_extent_to_cpu(&src->inline_extents[i], &dst->inline_extents[i]);
	dst->xattr_offset = le64_to_cpu(src->xattr_offset);
	dst->xattr_size = le64_to_cpu(src->xattr_size);
	dst->parent_inode = le64_to_cpu(src->parent_inode);
	dst->unused = le32_to_cpu(src->unused);
	dst->flags = le32_to_cpu(src->flags);
	dst->dir_trie_root = le64_to_cpu(src->dir_trie_root);
	dst->rdev = le64_to_cpu(src->rdev);
	dst->generation = le64_to_cpu(src->generation);
	dst->user_flags = le32_to_cpu(src->user_flags);
	memcpy(dst->reserved, src->reserved, sizeof(dst->reserved));
}

static inline void briefs_cpu_inode_to_disk(const struct briefs_inode *src,
                                             struct briefs_disk_inode *dst)
{
	int i;

	dst->inode_number = cpu_to_le64(src->inode_number);
	dst->magic = cpu_to_le64(src->magic);
	dst->filemode = cpu_to_le32(src->filemode);
	dst->uid = cpu_to_le32(src->uid);
	dst->gid = cpu_to_le32(src->gid);
	dst->_pad0 = cpu_to_le32(src->_pad0);
	dst->filesize = cpu_to_le64(src->filesize);
	dst->ctime_sec = cpu_to_le64(src->ctime_sec);
	dst->ctime_nsec = cpu_to_le64(src->ctime_nsec);
	dst->atime_sec = cpu_to_le64(src->atime_sec);
	dst->atime_nsec = cpu_to_le64(src->atime_nsec);
	dst->mtime_sec = cpu_to_le64(src->mtime_sec);
	dst->mtime_nsec = cpu_to_le64(src->mtime_nsec);
	dst->creation_time_sec = cpu_to_le64(src->creation_time_sec);
	dst->creation_time_nsec = cpu_to_le64(src->creation_time_nsec);
	dst->nlinks = cpu_to_le32(src->nlinks);
	dst->num_extents_inline = cpu_to_le32(src->num_extents_inline);
	dst->extent_inline_base = cpu_to_le64(src->extent_inline_base);
	dst->num_extents_total = cpu_to_le64(src->num_extents_total);
	if (src->flags & InodeFlagInlineData)
		memcpy(dst->inline_data, src->inline_data, sizeof(dst->inline_data));
	else
		for (i = 0; i < 8; i++)
			briefs_cpu_extent_to_disk(&src->inline_extents[i], &dst->inline_extents[i]);
	dst->xattr_offset = cpu_to_le64(src->xattr_offset);
	dst->xattr_size = cpu_to_le64(src->xattr_size);
	dst->parent_inode = cpu_to_le64(src->parent_inode);
	dst->unused = cpu_to_le32(src->unused);
	dst->flags = cpu_to_le32(src->flags);
	dst->dir_trie_root = cpu_to_le64(src->dir_trie_root);
	dst->rdev = cpu_to_le64(src->rdev);
	dst->generation = cpu_to_le64(src->generation);
	dst->user_flags = cpu_to_le32(src->user_flags);
	memcpy(dst->reserved, src->reserved, sizeof(dst->reserved));
}

/*
 * Metadata-block checksum helpers (originally for the extent chain block;
 * now also cover the B+ tree node — see struct briefs_extent_btree_node).
 * The checksum covers bytes [0, block_size-16), i.e. the header and all
 * payload but not the 8-byte checksum field itself (nor the 8 bytes of
 * trailing padding). A stored value of zero is treated as legacy (no
 * checksum) and always verifies.
 */
static inline __u64 briefs_chain_checksum(const void *data)
{
	return (__u64)briefs_crc32c(0, data, BRIEFS_BLOCK_SIZE - 2 * sizeof(__u64));
}

static inline int briefs_verify_chain_checksum(const void *data, __le64 stored)
{
	__u64 cpu_stored = le64_to_cpu(stored);

	if (cpu_stored == 0)
		return 0; /* legacy block with no checksum */
	return (briefs_chain_checksum(data) == cpu_stored) ? 0 : -EIO;
}

/*
 * On-disk B+ tree extent index node — one block (4096 bytes).
 *
 * Replaces the flat singly-linked chain list (struct briefs_extent_chain,
 * now removed). The tree is keyed
 * by briefs_disk_extent.offset (logical offset in blocks); every entry is
 * maintained sorted by offset. Leaves carry the extent records; internal nodes
 * carry separator keys plus absolute child block pointers. next_leaf threads
 * the leaves for O(E) forward in-order traversal (fiemap, compute_i_blocks,
 * free_inode_data); there is no prev_leaf — no path iterates backward.
 *
 * The 8-byte checksum lives at offset 4080 and the 8 trailing bytes are slack,
 * identical to the chain block, so briefs_chain_checksum() (which CRC32C's
 * bytes [0, BLOCK_SIZE - 2*sizeof(u64)) = [0, 4080)) covers this node verbatim.
 * A magic distinguishes a B-tree node from a stray/freed block (the chain
 * block had none).
 *
 * An inode with <= 8 extents keeps them inline in the inode (no tree). On the
 * 9th extent the inode spills to a B-tree: the root leaf block is allocated,
 * the inline extents are copied in sorted, inline_extents[] is zeroed,
 * InodeFlagIndexed is set, and extent_inline_base becomes the root block.
 */
#define BRIEFS_BTREE_MAGIC   0x42545245u  /* "BTRE" */
#define BRIEFS_BTREE_LEAF    0x0001u      /* hdr.flags bit0: leaf vs internal */

struct briefs_btree_header {
	__le32 magic;      /* BRIEFS_BTREE_MAGIC */
	__le32 flags;      /* bit0 = BRIEFS_BTREE_LEAF */
	__le16 level;      /* 0 = leaf */
	__le16 num_keys;   /* leaf: #extent records; internal: #separator keys */
	__le64 next_leaf;  /* abs block of next leaf, 0 if none (leaf only) */
};                     /* 24 bytes (4 bytes padding before next_leaf) */

/* Payload = 4096 - 24 (header) - 16 (checksum + trailing slack) = 4056 bytes. */
#define BRIEFS_BTREE_LEAF_FANOUT 126   /* 126 * 32 = 4032; 24 bytes pad to 4056 */
struct briefs_btree_idx_entry {
	__le64 child;      /* absolute block number of child node */
	__le64 high_key;   /* keys in child[] are < high_key; 0 => +inf (rightmost) */
};                     /* 16 bytes */
#define BRIEFS_BTREE_IDX_KEYS 253       /* 253 * 16 = 4048; + 8 (trailing_child) = 4056 */

struct briefs_extent_btree_node {
	struct briefs_btree_header hdr;        /* 24 bytes */
	union {
		struct {
			struct briefs_disk_extent extents[BRIEFS_BTREE_LEAF_FANOUT]; /* 4032 */
			__u8 _pad[24];                                                /* 4056 */
		} leaf;
		struct {
			struct briefs_btree_idx_entry idx[BRIEFS_BTREE_IDX_KEYS];     /* 4048 */
			__le64 trailing_child;                                         /* 4056 */
		} internal;
	} u;                                    /* 4056 bytes */
	__le64 checksum;                        /* offset 4080 */
	__le64 _slack;                          /* offset 4088, not covered */
};                                          /* 4096 bytes */

/*
 * On-disk extended-attribute blocks — one or more chained 4096-byte blocks per
 * inode, allocated from the data block pool (bsi->alloc).  The first block is
 * referenced by the inode's xattr_offset (absolute block number) / xattr_size
 * (bytes used in the first block).  Both fields 0 means "no xattrs".
 * xattr_offset != 0 is the sole indicator (no InodeFlag bit is consumed),
 * mirroring how dir_trie_root / extent_inline_base signal their structures.
 *
 * Layout: a flat header at the start, a fixed-size entry array packed forward,
 * and the variable-length name/value bytes packed after the entry array
 * (4-byte aligned).  v2 adds next_block (chain link) and flags; a block with
 * BRIEFS_XATTR_FLAG_CONT holds raw value bytes and no entries.  The CRC32C at
 * offset 4080 covers [0, 4080), identical to the btree-node / chain-block
 * convention (briefs_chain_checksum); bytes [used_size, 4080) are zero
 * padding, [4088, 4096) are slack.
 *
 * Names are stored WITH their namespace prefix (e.g. "user.foo",
 * "trusted.bar", "security.baz") — simpler for listxattr and for fsck than an
 * index scheme.  A single name+value may span multiple blocks; setxattr
 * returns -ERANGE for one entry whose name alone cannot fit and -ENOSPC when
 * the assembled entry set or its continuation chain exceeds BRIEFS_XATTR_MAX_CHAIN.
 */
#define BRIEFS_XATTR_MAGIC   0x58415454u   /* "XATT" */
#define BRIEFS_XATTR_VERSION 2u

/* Internal xattr block flags (briefs_xattr_header.flags). */
#define BRIEFS_XATTR_FLAG_CONT 0x00000001u   /* block continues the previous value */

/*
 * Maximum bytes of xattr-block content the journal can carry in one record:
 * 4096 (journal block) - 16 (block header) - 16 (record header) - 20
 * (jrn_xattr_data fixed prefix) = 4044. xattr blocks may use no more than this
 * many bytes of header+entries+values, regardless of header version.
 */
#define BRIEFS_XATTR_MAX_USED 4044u

/* Don't let a single inode hold an unbounded xattr chain. */
#define BRIEFS_XATTR_MAX_CHAIN 1024u

/* A trie node's children are keyed by distinct byte values (0..255), so a
 * healthy sibling (first_child/next_sibling) chain is at most 256 nodes.  Cap
 * sibling-chain read walks at this small bound (4x headroom) so a stale
 * on-disk trie whose sibling graph has a back-edge (dm-error partial sync can
 * leave one) aborts with -EIO in microseconds instead of looping for minutes
 * under a device-scale cap (block_count * TRIE_SLOTS_PER_BLOCK, which is
 * billions on a large volume).  Never false-trips on a healthy trie.
 */
#define BRIEFS_TRIE_SIBLING_MAX 1024u

struct briefs_xattr_header {               /* v2: [0,32); v1: [0,16) */
	__le32 magic;                        /* BRIEFS_XATTR_MAGIC */
	__le32 version;                      /* BRIEFS_XATTR_VERSION */
	__le32 used_size;                    /* header + entries + values, <=4044 */
	__le32 entry_count;                  /* number of entries following */
	__le64 next_block;                   /* absolute block of next xattr block, 0=none */
	__le32 flags;                        /* BRIEFS_XATTR_FLAG_CONT */
	__le32 reserved;                     /* zero */
};

struct briefs_xattr_entry {                 /* 8 bytes */
	__le16 name_len;                     /* full name incl. prefix, no NUL */
	__le16 value_len;                     /* 0 => empty value */
	__le16 name_offset;                   /* from start of block */
	__le16 value_offset;                  /* from start of block, 0 if value_len==0 */
};

static inline u32 briefs_xattr_hdr_size(u32 version)
{
	return version == 1 ? 16u : (u32)sizeof(struct briefs_xattr_header);
}

/*
 * Per-buffer_head "CRC already verified" bit, allocated from BH_PrivateStart
 * (the first bit reserved for filesystems).  Once a chain block's magic + CRC
 * has been checked -- on any read path, locked or unlocked alike -- the
 * result is memoized here so cached re-reads skip the 4088-byte CRC32C: a
 * buffer pays for verification at most once per buffer_head lifetime.
 *
 * Protocol (the bit means: b_data holds a node image whose bytes [0,4080)
 * matched its checksum at last verify or commit):
 *
 *   Set: btree_read_node() after magic + CRC pass, and btree_commit_node()
 *        after writing the new checksum (the sole content finalizer).
 *
 *   Clear: buffer_head eviction -- b_state is zeroed on a fresh buffer_head,
 *        so a re-read after eviction re-verifies (the only window for a torn
 *        disk read) -- and briefs_get_zero_block() before memset, so a freed
 *        block reallocated as a fresh node never inherits a stale
 *        verification.
 *
 * Unlocked (extent_lock-shared) readers may set the bit: every in-place
 * editor holds extent_lock exclusive across its modify+commit, so a buffer
 * observed under the read lock always matches its checksum, and set_bit is
 * atomic.  Freed-block corpse buffers that still pass the CRC did so under
 * the always-verify code too (the check ran over the same cached bytes), so
 * memoization introduces no new hazard; node frees never edit content and no
 * kernel walk traverses next_leaf, so corpses are unreachable anyway.
 */
enum { BH_Verified = BH_PrivateStart };
BUFFER_FNS(Verified, verified)

/*
 * Per-buffer_head "pinned by the journal-owned set" bit (Phase 2 of the
 * journal-owned buffer-lifetimes work).  Set when briefs_mark_buffer_dirty()
 * pins a deferred metadata buffer (get_bh + briefs_journal_track_bh) instead
 * of marking it dirty, so pdflush cannot write it between commits.  Cleared
 * by briefs_journal_flush_owned() after the in-place writeback (or never set
 * on replay/journaless paths, which use plain mark_buffer_dirty).  Like
 * BH_Verified it lives in b_state, which is zeroed on a fresh buffer_head, so
 * it auto-clears if the (pinned, non-evictable) buffer is ever recreated.  The
 * actual eviction control is the get_bh refcount (buffer_busy -> refcount);
 * this bit is bookkeeping for assertions/debug only.
 */
enum { BH_BriefsPinned = BH_PrivateStart + 1 };
BUFFER_FNS(BriefsPinned, briefs_pinned)

/* Function headers and the like */

/* Trie root block - first block in trie node pool */

/* Trie node/page magic values */
#define BRIEFS_TRIE_MAGIC      0x54524E20  /* "TRN " - legacy single-node blocks */
#define BRIEFS_TRIE_PAGE_MAGIC 0x54524E50  /* "TRNP" - packed multi-node pages */

/* Bitwise trie macros for directory trie */
#define TRIE_IS_LEAF(node) (((node)->node_type & NODE_TYPE_INTERM) == 0 || \
			((node)->node_type & NODE_STATUS_LEAF))

/* Trie node flags */
#define TRIE_FLAG_ROOT    0x00000001
#define TRIE_FLAG_NEW     0x00000002
#define TRIE_FLAG_DIRTY   0x00000004

/* Trie node types */
#define NODE_TYPE_FILE      0x01
#define NODE_TYPE_DIR       0x02
#define NODE_TYPE_INTERM    0x04
/*
 * NODE_STATUS_LEAF - this INTERM node also stores a leaf entry.
 * Set on NODE_TYPE_INTERM nodes whose name is a prefix of longer
 * names branching from this node (e.g. "file_1" when "file_10"
 * and "file_100" also exist).
 *
 * The file type (ftype) for leaf entries is stored in f_type, not in
 * node_type.  node_type is used purely for trie structure (INTERM, STATUS_LEAF).
 */
#define NODE_STATUS_LEAF    0x08

#define NODE_FLAG_DELETED   0x00000004
#define NODE_FLAG_ROOT      0x00000008

/*
 * Packed trie page layout (BrieFS >= 0.7.0).
 *
 * Directory trie nodes are packed into 4 KiB "pages" allocated from the
 * data-block allocator.  Each page holds up to TRIE_SLOTS_PER_BLOCK node
 * slots and a shared variable-length name heap.  Child/sibling links are
 * stored as 64-bit "node references" rather than block numbers.
 *
 * A node reference is encoded as:
 *   ref = (absolute_block_number << TRIE_SLOT_BITS) | slot_index
 * with ref == 0 meaning "null".  Slots are numbered 0..TRIE_SLOTS_PER_BLOCK-1
 * inside each page; slot 0 is the root node for that page.
 */
#define TRIE_SLOTS_PER_BLOCK 64
#define TRIE_SLOT_BITS 6
#define TRIE_SLOT_MASK ((1ULL << TRIE_SLOT_BITS) - 1)

#define TRIE_MAKE_REF(block, slot) (((u64)(block) << TRIE_SLOT_BITS) | ((slot) & TRIE_SLOT_MASK))
#define TRIE_REF_BLOCK(ref) ((ref) >> TRIE_SLOT_BITS)
#define TRIE_REF_SLOT(ref) ((ref) & TRIE_SLOT_MASK)
#define TRIE_REF_IS_NULL(ref) ((ref) == 0)

/*
 * Trie page header (20 bytes packed), followed immediately by the slot array.
 * Name data is stored in a heap that grows upward from the end of the block
 * toward the slot array.
 */
struct briefs_trie_page {
	__le32 magic;             /* BRIEFS_TRIE_PAGE_MAGIC */
	__le32 version;           /* 1 */
	__le16 live_count;        /* number of allocated slots */
	__le16 free_name_off;     /* bytes of name heap used, measured from
				   * the end of the block */
	__le64 free_slots;        /* bitmap of free slots (bit i == 1 -> free) */
} __attribute__((packed));

/*
 * Trie node slot (36 bytes packed).  One slot per directory trie node.
 * first_child and next_sibling are node references, not block numbers.
 */
struct briefs_trie_node {
	__le64 first_child;       /* node reference of first child */
	__le64 next_sibling;      /* node reference of next sibling */
	__le64 inode;             /* inode number (leaf entries) */
	__le16 name_len;          /* full name length + 2-byte prefix, or 0 if free */
	__le16 name_offset;       /* offset from block end to name bytes, or 0 if free */
	__u8  depth;              /* depth in trie (0 = root) */
	__u8  node_type;          /* NODE_TYPE_* */
	__u8  byte_val;           /* the byte value this node represents */
	__u8  f_type;             /* file type for leaf entries (S_IFMT >> 12) */
	__le16 flags;             /* NODE_FLAG_* */
	__le16 child_count;       /* number of children */
} __attribute__((packed));

/* Endian-aware accessors for packed trie page fields.
 * get_unaligned_leXX() already returns CPU-endian values and
 * put_unaligned_leXX() expects a CPU-endian value, so do not wrap
 * with extra leXX_to_cpu()/cpu_to_leXX() conversions.
 */
#define trie_page_magic(p)        get_unaligned_le32(&(p)->magic)
#define trie_page_version(p)      get_unaligned_le32(&(p)->version)
#define trie_page_live_count(p)   get_unaligned_le16(&(p)->live_count)
#define trie_page_free_name_off(p) get_unaligned_le16(&(p)->free_name_off)
#define trie_page_free_slots(p)   get_unaligned_le64(&(p)->free_slots)
#define trie_page_set_magic(p, v)       put_unaligned_le32((u32)(v), &(p)->magic)
#define trie_page_set_version(p, v)     put_unaligned_le32((u32)(v), &(p)->version)
#define trie_page_set_live_count(p, v)  put_unaligned_le16((u16)(v), &(p)->live_count)
#define trie_page_set_free_name_off(p, v) put_unaligned_le16((u16)(v), &(p)->free_name_off)
#define trie_page_set_free_slots(p, v)  put_unaligned_le64((u64)(v), &(p)->free_slots)

/* Endian-aware accessors for packed trie node fields */
#define trie_node_first_child(n)    get_unaligned_le64(&(n)->first_child)
#define trie_node_next_sibling(n)   get_unaligned_le64(&(n)->next_sibling)
#define trie_node_inode(n)          get_unaligned_le64(&(n)->inode)
#define trie_node_name_len(n)       get_unaligned_le16(&(n)->name_len)
#define trie_node_name_offset(n)    get_unaligned_le16(&(n)->name_offset)
#define trie_node_flags(n)          get_unaligned_le16(&(n)->flags)
#define trie_node_child_count(n)    get_unaligned_le16(&(n)->child_count)
#define trie_node_set_first_child(n, v)   put_unaligned_le64((u64)(v), &(n)->first_child)
#define trie_node_set_next_sibling(n, v)  put_unaligned_le64((u64)(v), &(n)->next_sibling)
#define trie_node_set_inode(n, v)         put_unaligned_le64((u64)(v), &(n)->inode)
#define trie_node_set_name_len(n, v)      put_unaligned_le16((u16)(v), &(n)->name_len)
#define trie_node_set_name_offset(n, v)   put_unaligned_le16((u16)(v), &(n)->name_offset)
#define trie_node_set_flags(n, v)         put_unaligned_le16((u16)(v), &(n)->flags)
#define trie_node_set_child_count(n, v)   put_unaligned_le16((u16)(v), &(n)->child_count)

/*
 * Helper to get/set the file type stored in f_type.
 * node_type is used for trie structure only (INTERM, STATUS_LEAF);
 * the actual file type (ftype from S_IFMT >> 12) lives here.
 */
#define TRIE_NODE_FTYPE(node) ((node)->f_type)
#define TRIE_SET_FTYPE(node, ftype) ((node)->f_type = (ftype))

/*
 * Pointer to the name bytes for a node slot.  The 2-byte little-endian
 * length prefix lives at (base - 2); the name bytes follow it.
 */
#define TRIE_NODE_NAME_BASE(page_base, node) \
	((void *)(page_base) + BRIEFS_BLOCK_SIZE - trie_node_name_offset(node) + 2)

/* Maximum inline name length a packed trie slot can hold */
#define TRIE_MAX_NAME_LEN BRIEFS_NAME_LEN

/*
 * Validate a trie node reference before dereferencing. Returns 0 if valid,
 * -EINVAL if the ref looks corrupted. Used to detect sibling chain corruption
 * that could cause infinite loops in trie traversal.
 */
static inline int briefs_validate_trie_ref(struct super_block *sb, u64 ref)
{
	u64 block, slot;

	if (TRIE_REF_IS_NULL(ref))
		return 0;

	block = TRIE_REF_BLOCK(ref);
	slot = TRIE_REF_SLOT(ref);

	/* Slot must be in valid range [1, TRIE_SLOTS_PER_BLOCK) */
	if (slot == 0 || slot >= TRIE_SLOTS_PER_BLOCK)
		return -EINVAL;

	/* Block must be within trie pool range */
	if (block >= sb->s_blocksize / sizeof(struct briefs_trie_node))
		return -EINVAL;

	return 0;
}

/*
 * Report whether a block number names a real block on the backing device.
 * A stale or corrupt on-disk pointer can name a block past the device end,
 * and sb_bread()/sb_getblk() of such a block busy-loop unkillably
 * (grow_buffers returns NULL and __bread_gfp retries forever with no
 * signal-check point), so every read of a block derived from on-disk
 * metadata must be gated by this check first. Returns true for an
 * in-range block, false for one at or past the device end.
 */
static inline bool briefs_block_in_range(struct super_block *sb, u64 block)
{
	return block < (bdev_nr_bytes(sb->s_bdev) >> sb->s_blocksize_bits);
}

/*
 * Legacy single-node-per-block layout is no longer supported as of BrieFS 0.7.0.
 * The old struct is preserved below for reference/debugging of legacy images.
 * Fields are marked __le* so any future legacy reader is architecture-safe.
 */
struct briefs_trie_node_legacy {
	__le32 magic;
	__le32 child_count;
	__le64 first_child;
	__le64 next_sibling;
	__u8  depth;
	__u8  node_type;
	__u8  byte_val;
	__u8  f_type;
	__u8  reserved[4];
	__le64 flags;
	__le64 inode;
	__le16 name_len;
	__le16 name_offset;
};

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

/* Convert data-relative block to absolute block number */
static inline u64 data_to_abs(struct briefs_superblock *sb, u64 rel_block)
{
	return le64_to_cpu(sb->trie_node_pool_start) +
	       le64_to_cpu(sb->trie_blocks_used) + rel_block;
}

/* Convert absolute block number back to data-relative */
static inline u64 abs_to_data(struct briefs_superblock *sb, u64 abs_block)
{
	return abs_block - (le64_to_cpu(sb->trie_node_pool_start) +
	                  le64_to_cpu(sb->trie_blocks_used));
}

/* Convenience: first block of the inode table on disk */
static inline u64 briefs_inode_table_start(struct briefs_superblock *sb)
{
	return le64_to_cpu(sb->inode_table_offset);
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
                               const struct briefs_inode *src, bool sync);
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
