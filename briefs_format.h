/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _BRIEFS_FORMAT_H
#define _BRIEFS_FORMAT_H

#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/lockdep.h>

/* BrieFS magic number */
#define _BRIEFS_SUPER_MAGIC 0x504C434E /* "PLCN" */
#define _BRIEFS_INODE_MAGIC 0x494E4F44  /* "INOD" */

/* Define the number of reserved/padding bytes in the superblock */
#define _BRIEFS_SUPER_RESERVED 624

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

/* Semantic versioning, yo.  Keep in lockstep with the same three
 * numbers in briefs-utils' briefs/briefs.go (BrieFSPatchVersion etc.):
 * mkfs stamps them into the superblock, and only the minor is
 * enforced anywhere (mount gate in super.c, ReadSuperblock in utils)
 * -- the major and patch are declaration-only.
 */
#define _BRIEFS_MAJOR_VER 0
#define _BRIEFS_MINOR_VER 9
#define _BRIEFS_PATCH_VER 8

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
	/* monotonically increasing within a journal lifetime; restarts
	 * per mount session.  No consumer validates it today (replay logs
	 * it only); a stale-block detector would first need cross-session
	 * seeding.
	 */
	__le32 block_seq;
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

	/*
	 * Resize-extension fields (reserved for the offline resize tool,
	 * briefs-notes/resize-tool-plan.md).  Zero on every image written
	 * before the resize campaign: data_region_start==0 means derive
	 * it as trie_node_pool_start + trie_blocks_used (the original
	 * layout), and inode_table_offset2==0 means the single-arm inode
	 * table.  A nonzero data_region_start or inode_table_offset2 is
	 * gated by its feature_incompat bit below, so pre-campaign kernels
	 * refuse a resized image instead of deriving a stale layout.
	 */
	__le64 data_region_start;    /* absolute block: data region base */
	__le64 inode_table_offset2;  /* second inode table region (mode I) */
	__le64 resize_seq;           /* completed-resize counter (cosmetic) */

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
/* explicit data_region_start (resized volume) */
#define BRIEFS_FEATURE_INCOMPAT_DATA_START 0x0000000000000002ULL
/* inode table region 2 (resized volume) */
#define BRIEFS_FEATURE_INCOMPAT_ITABLE2 0x0000000000000004ULL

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
	__u32 _pad1;               /* mirror of the on-disk pad */
	__u64 snapshot_seq;       /* mirror of the on-disk stamp; see briefs_disk_inode */
	__u8 reserved[56];        /* zero padded to 512 bytes */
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
	/*
	 * The stamp and the padding below live INSIDE the old 68-byte
	 * reserved area, so every pre-existing field keeps its on-disk
	 * offset: user_flags stays at 440, and _pad1 (the old
	 * reserved[0..3]) keeps the u64 8-aligned at 448.  Images written
	 * by older kernels carry zeros here, which replay treats as the
	 * old apply-always behaviour; old kernels round-trip the bytes
	 * inside their opaque reserved copy.
	 *
	 * Snapshot sequence stamp: a strictly-increasing per-inode version
	 * issued at every MATERIALIZATION of this image -- each journal
	 * capture (briefs_snapshot_disk_inode) and each direct-slot persist
	 * (briefs_persist_disk_inode) bumps the same per-inode counter and
	 * stamps its copy after taking the content, so capture order is
	 * stamp order regardless of ring append order.  Replay compares a
	 * record's stamp against the on-disk slot's stamp and refuses an
	 * older capture (the generic/455 two-drain interleave).  The
	 * counter is re-based above the loaded image's stamp at read_inode
	 * and, for a cacheless persist, the slot's own stamp + 1 stands in.
	 */
	__le32 _pad1;
	__le64 snapshot_seq;
	__u8 reserved[56];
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
	dst->_pad1 = le32_to_cpu(src->_pad1);
	dst->snapshot_seq = le64_to_cpu(src->snapshot_seq);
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
	dst->_pad1 = cpu_to_le32(src->_pad1);
	dst->snapshot_seq = cpu_to_le64(src->snapshot_seq);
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


#endif /* _BRIEFS_FORMAT_H */
