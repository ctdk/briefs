#!/bin/bash
# BrieFS + xfstests VM setup. Run inside the dev VM (e.g. via
# `vagrant ssh -c 'sudo bash /vagrant/tests/xfstests/setup-vm.sh [xfstests-dir]'`).
#
# This is a one-shot (re-runnable) setup for the BrieFS side of xfstests phase 1:
#   1. build briefs_fs.ko in the VM (against the VM kernel headers) and install
#      it into /lib/modules/$(uname -r) + depmod, so `modprobe fs-briefs` works
#      and `mount -t briefs` auto-loads it (MODULE_ALIAS_FS("briefs")).
#   2. symlink mkfs.briefs / fsck.briefs into /usr/sbin so the util-linux
#      `fsck -t briefs` / `mkfs -t briefs` front-ends find them.
#   3. Use /dev/vdb and /dev/vdc if available, otherwise create loop-backed
#      image files for TEST_DEV / SCRATCH_DEV, and create mount points.
#   4. smoke-test: modprobe fs-briefs, mount, O_DIRECT rejected, fsck -n.
#
# Argument (optional): the xfstests checkout dir inside the VM (defaults to
# /xfstests, or whatever you synced the host /home/jeremy/src/xfstests-dev to).
set -euo pipefail

XFSTESTS_DIR="${1:-/xfstests}"
BRIEFS_SRC="/vagrant"
IMG_DIR="/var/lib/xfstests-briefs"
TEST_IMG="$IMG_DIR/test.img"
SCRATCH_IMG="$IMG_DIR/scratch.img"
LOGWRITES_IMG="$IMG_DIR/logwrites.img"
TEST_MNT="/mnt/briefs-test"
SCRATCH_MNT="/mnt/briefs-scratch"
# TEST_DEV is mounted once per ./check invocation and accumulates files/inodes
# across all tests.  Use a larger inode ratio so the fixed-size inode table does
# not run out during a full generic run, without wasting space on data blocks.
TEST_IMG_SIZE_MB=24576	# 24 GiB
TEST_IMG_INODE_RATIO=4	# one inode per 4 blocks (was default 8)
SCRATCH_IMG_SIZE_MB=16384	# 16 GiB
# Log-writes device needs to record every write to the scratch device.
LOGWRITES_IMG_SIZE_MB=$((SCRATCH_IMG_SIZE_MB * 2))	# 32 GiB

# Check if we have dedicated devices (/dev/vdb, /dev/vdc) or need loop images.
USE_DEDICATED=false
if [ -b /dev/vdb ] && [ -b /dev/vdc ]; then
	USE_DEDICATED=true
	echo "=== found dedicated devices /dev/vdb and /dev/vdc ==="
elif [ -b /dev/vdb1 ] && [ -b /dev/vdc1 ]; then
	USE_DEDICATED=true
	echo "=== found dedicated devices /dev/vdb1 and /dev/vdc1 ==="
fi

if [ "$(id -u)" -ne 0 ]; then
	echo "must run as root (try: sudo bash $0)" >&2
	exit 1
fi

# xfstests dependency packages.  A VM destroy+recreate reverts to the bare
# box image and loses everything installed by hand -- dbench was lost that
# way twice (the 10-26 7.3 round and the 12-05 gate), costing generic/241 a
# NOTRUN each time.  Keep this list to exactly what the full generic suite
# actually requires (verified 2026-12-05 against the packages present on the
# working VM; the not-run set is otherwise stable across recreations).
# Idempotent; a network-down VM only gets a warning (deps usually present).
XFSTESTS_DEPS="xfsprogs attr acl lvm2 thin-provisioning-tools dbench fio bc e2fsprogs sqlite3"
if ! apt-get install -y --no-install-recommends $XFSTESTS_DEPS >/dev/null 2>&1; then
	echo "  WARN: apt-get install of xfstests deps failed (network down?)" >&2
	echo "  WARN: ensure these are present: $XFSTESTS_DEPS" >&2
else
	echo "=== xfstests deps present/installed: $XFSTESTS_DEPS ==="
fi

echo "=== building briefs_fs.ko in the VM ==="
cd "$BRIEFS_SRC"
make clean >/dev/null 2>&1 || true
make -j"$(nproc)" 2>&1 | tail -5
test -f briefs_fs.ko || { echo "build failed: no briefs_fs.ko" >&2; exit 1; }

echo "=== installing module into $(uname -r) module tree ==="
MODDIR="/lib/modules/$(uname -r)/extra/briefs"
mkdir -p "$MODDIR"
rmmod briefs_fs 2>/dev/null || true
install -m 644 briefs_fs.ko "$MODDIR/briefs_fs.ko"
depmod -a
echo "  installed: $MODDIR/briefs_fs.ko"
if ! modinfo briefs_fs >/dev/null 2>&1; then
	echo "  modinfo cannot find briefs_fs" >&2; exit 1
fi
echo "  alias: $(modinfo briefs_fs 2>/dev/null | grep -E 'alias:|filename:' | head -3 | tr '\n' ' ')"

echo "=== symlinking mkfs.briefs / fsck.briefs into /usr/sbin ==="
ln -sf /go/bin/mkfs.briefs /usr/sbin/mkfs.briefs
ln -sf /go/bin/fsck.briefs /usr/sbin/fsck.briefs
# Ensure the Go tools exist (built on the host, shared via /go).
for t in mkfs.briefs fsck.briefs; do
	if ! [ -x "/go/bin/$t" ]; then
		echo "  WARNING: /go/bin/$t missing (build briefs-utils on the host)" >&2
	fi
done

# Provision the xfstests QA users.  ~26 generic tests gate on _require_user /
# _require_group (common/rc), which need a "fsgqa" user (and some need a second
# "fsgqa2") that can run a command via su.  useradd -m creates the user plus a
# matching primary group, satisfying both _require_user and _require_group.
# Tests run ./check as root and chown a subdir/file to fsgqa before invoking it,
# so the mount points need no special ownership.  No fixed uid: xfstests derives
# high-offset uids from id -u fsgqa for idmapped/quota tests, so any uid works.
for qa_user in fsgqa fsgqa2; do
	if id "$qa_user" >/dev/null 2>&1; then
		echo "  $qa_user already exists ($(id -u "$qa_user"))"
	else
		useradd -m "$qa_user"
		echo "  created $qa_user ($(id -u "$qa_user"))"
	fi
done

if [ "$USE_DEDICATED" = true ]; then
	# Use dedicated devices with partitions.
	mkdir -p "$TEST_MNT" "$SCRATCH_MNT"

	# Determine if we use the raw device or partition based on what exists.
	if [ -b /dev/vdb1 ] && [ -b /dev/vdc1 ]; then
		TEST_DEV=/dev/vdb1
		SCRATCH_DEV=/dev/vdc1
		# For log-writes, we still need an image file since there's no dedicated device.
		mkdir -p "$IMG_DIR"
		truncate -s "${LOGWRITES_IMG_SIZE_MB}M" "$LOGWRITES_IMG"
		LOGWRITES_LOOP="$(losetup -f --show "$LOGWRITES_IMG")"
		parted -s "$LOGWRITES_LOOP" mklabel gpt >/dev/null 2>&1
		parted -s "$LOGWRITES_LOOP" mkpart primary 1MiB 100% >/dev/null 2>&1
		partx -u "$LOGWRITES_LOOP" 2>/dev/null || partprobe "$LOGWRITES_LOOP" 2>/dev/null || true
		sleep 1
		LOGWRITES_DEV="${LOGWRITES_LOOP}p1"
	else
		# Create partitions on /dev/vdb and /dev/vdc.
		echo "  creating partition tables on /dev/vdb and /dev/vdc..."
		for dev in /dev/vdb /dev/vdc; do
			# Wipe any existing partition table first
			wipefs -a "$dev" >/dev/null 2>&1 || true
			# Create fresh GPT label and single partition
			parted -s "$dev" mklabel gpt
			parted -s "$dev" mkpart primary 1MiB 100%
			# Force kernel to re-read partition table
			partx -a "$dev" || partprobe "$dev" || true
		done
		# Wait for udev to create partition devices
		for i in 1 2 3 4 5; do
			[ -b /dev/vdb1 ] && [ -b /dev/vdc1 ] && break
			sleep 1
		done
		TEST_DEV=/dev/vdb1
		SCRATCH_DEV=/dev/vdc1
		# For log-writes, we still need an image file.
		mkdir -p "$IMG_DIR"
		truncate -s "${LOGWRITES_IMG_SIZE_MB}M" "$LOGWRITES_IMG"
		LOGWRITES_LOOP="$(losetup -f --show "$LOGWRITES_IMG")"
		parted -s "$LOGWRITES_LOOP" mklabel gpt >/dev/null 2>&1
		parted -s "$LOGWRITES_LOOP" mkpart primary 1MiB 100% >/dev/null 2>&1
		partx -u "$LOGWRITES_LOOP" 2>/dev/null || partprobe "$LOGWRITES_LOOP" 2>/dev/null || true
		sleep 1
		LOGWRITES_DEV="${LOGWRITES_LOOP}p1"
	fi

	echo "  TEST_DEV=$TEST_DEV"
	echo "  SCRATCH_DEV=$SCRATCH_DEV"
	echo "  LOGWRITES_DEV=$LOGWRITES_DEV"
else
	echo "=== creating loop-backed test/scratch devices ==="
	mkdir -p "$IMG_DIR" "$TEST_MNT" "$SCRATCH_MNT"
	# Detach any old loops pointing at our images.
	for img in "$TEST_IMG" "$SCRATCH_IMG" "$LOGWRITES_IMG"; do
		lo="$(losetup -j "$img" 2>/dev/null | cut -d: -f1 || true)"
		[ -n "$lo" ] && losetup -d "$lo" 2>/dev/null || true
	done
	# (Re)create sparse images.
	truncate -s "${TEST_IMG_SIZE_MB}M" "$TEST_IMG"
	truncate -s "${SCRATCH_IMG_SIZE_MB}M" "$SCRATCH_IMG"
	truncate -s "${LOGWRITES_IMG_SIZE_MB}M" "$LOGWRITES_IMG"
	TEST_LOOP="$(losetup -f --show "$TEST_IMG")"
	SCRATCH_LOOP="$(losetup -f --show "$SCRATCH_IMG")"
	LOGWRITES_LOOP="$(losetup -f --show "$LOGWRITES_IMG")"

	# Create GPT partition tables and single partitions on each device.
	# This allows using /dev/loopXp1 devices instead of raw /dev/loopX,
	# which is more realistic and avoids issues with tools expecting partitions.
	echo "  creating partition tables..."
	for dev in "$TEST_LOOP" "$SCRATCH_LOOP" "$LOGWRITES_LOOP"; do
		# Create GPT label and single partition spanning the device
		parted -s "$dev" mklabel gpt >/dev/null 2>&1
		parted -s "$dev" mkpart primary 1MiB 100% >/dev/null 2>&1
		# Force kernel to re-read partition table
		partx -u "$dev" 2>/dev/null || partprobe "$dev" 2>/dev/null || true
	done
	# Give the kernel a moment to create the partition devices
	sleep 1

	TEST_DEV="${TEST_LOOP}p1"
	SCRATCH_DEV="${SCRATCH_LOOP}p1"
	LOGWRITES_DEV="${LOGWRITES_LOOP}p1"

	echo "  TEST_DEV=$TEST_DEV  (-> $TEST_IMG)"
	echo "  SCRATCH_DEV=$SCRATCH_DEV  (-> $SCRATCH_IMG)"
	echo "  LOGWRITES_DEV=$LOGWRITES_DEV  (-> $LOGWRITES_IMG)"
fi

echo "=== writing resolved config to $XFSTESTS_DIR/configs/briefs.config ==="
if [ -d "$XFSTESTS_DIR/configs" ]; then
	cat > "$XFSTESTS_DIR/configs/briefs.config" <<EOF
# Auto-generated by briefs setup-vm.sh (loops may change between runs).
[briefs]
export FSTYP=briefs
export TEST_DIR=$TEST_MNT
export SCRATCH_MNT=$SCRATCH_MNT
export TEST_DEV=$TEST_DEV
export SCRATCH_DEV=$SCRATCH_DEV
export LOGWRITES_DEV=$LOGWRITES_DEV
export MKFS_PROG=/go/bin/mkfs.briefs
# Dedicated prog var (mirrors MKFS_BTRFS_PROG / MKFS_BCACHEFS_PROG, etc.).
# common/config unconditionally resets MKFS_PROG="$(type -P mkfs)" (the generic
# util-linux mkfs -> mke2fs) when sourced, and each test runs in a child bash
# that re-sources common/rc -> common/config via _begin_fstest.  That clobbers
# the [briefs] MKFS_PROG override in the child, so any test calling _scratch_mkfs
# in its own body would mkfs the scratch dev as ext4 and then fail to mount -t
# briefs ("wrong fs type, bad superblock").  MKFS_BRIEFS_PROG is exported here
# and common/config never touches it, so the child inherits the real mkfs.briefs.
export MKFS_BRIEFS_PROG=/go/bin/mkfs.briefs
export FSCK_PROG=/go/bin/fsck.briefs
# mkfs.briefs refuses to overwrite a device whose first block is non-zero
# (i.e. one that already holds a filesystem -- its own or a foreign one;
# see generic/740) unless given --force/-f.  xfstests reformats the scratch
# device before every test, so every _scratch_mkfs/_test_mkfs must force.
# common/config does not reset MKFS_OPTIONS for briefs, so this survives
# into each test's child shell.
export MKFS_OPTIONS="-f"
# TEST_DEV is formatted once per ./check run, not between tests, and the full
# generic group can exhaust the default inode table.  Use a higher inode ratio
# there while keeping the default ratio on SCRATCH_DEV (reformatted per test).
export TEST_MKFS_OPTIONS="--inode-ratio $TEST_IMG_INODE_RATIO -f"
export MOUNT_OPTIONS=""
export FSCK_OPTIONS="-n"
EOF
	echo "  wrote $XFSTESTS_DIR/configs/briefs.config"
else
	echo "  WARNING: $XFSTESTS_DIR/configs not found; skip config rewrite" >&2
fi

echo "=== smoke test ==="
modprobe -r fs-briefs 2>/dev/null || true
modprobe fs-briefs && echo "  PASS: modprobe fs-briefs" || { echo "  FAIL: modprobe fs-briefs" >&2; exit 1; }
/go/bin/mkfs.briefs -f "$TEST_DEV" >/dev/null 2>&1 && echo "  PASS: mkfs" || { echo "  FAIL: mkfs" >&2; exit 1; }
mount -t briefs "$TEST_DEV" "$TEST_MNT" && echo "  PASS: mount -t briefs" || { echo "  FAIL: mount" >&2; exit 1; }
# O_DIRECT must be rejected at open (-EINVAL) so xfstests _require_odirect skips.
if xfs_io -d -f -c "pwrite -S 0x55 0 4k" "$TEST_MNT/odirect_test" >/dev/null 2>&1; then
	echo "  WARN: O_DIRECT open unexpectedly succeeded (reject patch not active?)" >&2
else
	echo "  PASS: O_DIRECT rejected at open (xfs_io -d failed as expected)"
fi
rm -f "$TEST_MNT/odirect_test"
umount "$TEST_MNT"
/go/bin/fsck.briefs -n "$TEST_DEV" >/dev/null 2>&1 && echo "  PASS: fsck -n (read-only)" || { echo "  FAIL: fsck -n" >&2; exit 1; }

echo
echo "=== setup complete ==="
echo "Next: from $XFSTESTS_DIR run:"
echo "  HOST_OPTIONS=configs/briefs.config ./check -s briefs -g generic"
echo "(xfstests userspace deps are installed above -- see XFSTESTS_DEPS)"
echo "NOTE: generic/704/730/731 (scsi_debug) may need 'sudo rmmod scsi_debug' before each run so the"
echo "      xfstests helper can load/unload the module itself."