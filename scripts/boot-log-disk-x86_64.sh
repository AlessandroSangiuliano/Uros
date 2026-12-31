#!/usr/bin/env bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# boot-log-disk-x86_64.sh -- the bundle for a real machine that keeps its boot
# log on a disk (#915), booted in QEMU on three AHCI disks laid out as
# lapsus's: one with two NTFS partitions; one with an ext4 and a swap, as the
# Linux that runs there; and one with the volume that the build names,
# UROS_LOG_VOLUME, an ext2 made as lapsus's was (filetype alone).  No partition is
# of Uros's type, that one neither, so that nothing but the manifests' line for it by
# its name lets it be written (#967).
# The image is make-baremetal-x86_64.sh --log's with -b, so the machine
# restarts after the boot's final census and qemu leaves (-no-reboot).
#
# The verdict is the boot's and the disks':
#   - disk_test's count, all arms passed: every disk is served and read back, and
#     of the partitions the log's alone is had to be written;
#   - the NTFS and the Linux disk byte for byte what they were before the boot,
#     an oracle no part of the system under test computes;
#   - the log partition read back as Linux would read it: e2fsck -fn finds no
#     error, and /log/boot-1.txt -- the partition's /boot-1.txt, as it is
#     mounted at /log -- is there with bootlog's head and the boot's own lines
#     in it (disk_test's count).
#
# Usage:  scripts/boot-log-disk-x86_64.sh [-o DIR] [--kvm|--tcg] [-smp N]
#             [--ports A,B,C] [--boots N] [BUDGET]
#   -o DIR   where the image, the disks and the log go (a NEW directory;
#            default: the build's log-disk/<date-time>; as a Script: of
#            ablate.sh the log and what is read off the disks go beside the
#            arm's log, and the image and the disks to the default)
#   --ports  the AHCI ports of the three disks, in order (default 0,1,2);
#            lapsus has them on 0, 3 and 5, with the ports between empty
#   --boots  boots one after another on the same disks (default 1): the Nth
#            must leave /log/boot-N.txt and every earlier file as it was
#   --kvm    under KVM; the default is TCG
#   --tcg    under TCG, said: ablate.sh says it of a TCG arm (#1118)
#   -smp N   processors (default 4)
#   BUDGET   seconds the boot may take before -b restarts it (default 600)
#
# The build is UROS_BUILD_DIR when set, else uros/build-x86_64.
#
# Exit status: 0 passed · 1 a WRONG, a disk written that must not be, or no
# verdict · 2 the run could not be made: the command line, a tool, a file, a
# qemu that did not start, or another run on this machine (ablate.sh reads 2
# so).
#
# It takes the lock that every x86-64 run shares before it makes anything, and
# gives it back once its qemu has gone, however it ends (#1120): it took none,
# and its boot and a run-x86_64.sh beside it measured each other.

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${UROS_BUILD_DIR:-$REPO/uros/build-x86_64}
OUT=""
KVM=0
SMP=4
BUDGET=600
PORTS=0,1,2
BOOTS=1

while [ $# -gt 0 ]; do
	case "$1" in
	-o)	OUT=${2:?-o needs a directory}; shift 2 ;;
	--kvm)	KVM=1; shift ;;
	--tcg)	KVM=0; shift ;;
	-smp)	SMP=${2:?-smp needs a number}; shift 2 ;;
	--ports) PORTS=${2:?--ports needs three port numbers}; shift 2 ;;
	--boots) BOOTS=${2:?--boots needs a number}; shift 2 ;;
	[0-9]*)	BUDGET=$1; shift ;;
	*)	echo "usage: $0 [-o DIR] [--kvm] [-smp N] [--ports A,B,C] [--boots N] [BUDGET]" >&2; exit 2 ;;
	esac
done
IFS=, read -r P0 P1 P2 <<< "$PORTS"
for p in "$P0" "$P1" "$P2"; do
	case $p in
	[0-5]) ;;
	*)	echo "boot-log-disk: --ports wants three of ich9-ahci's ports 0..5, got $PORTS" >&2; exit 2 ;;
	esac
done
[ "$P0" != "$P1" ] && [ "$P0" != "$P2" ] && [ "$P1" != "$P2" ] ||
	{ echo "boot-log-disk: --ports names one port twice: $PORTS" >&2; exit 2; }

# #975: run as a Script: of ablate.sh, which names the arm's own log in
# UROS_X86_64_LOG (#591), what it says goes beside that log, where a sweep's job
# uploads it from.  The image and the disks, two hundred megabytes, stay in the
# arm's build, and go with it.
IMG=""
if [ -z "$OUT" ] && [ -n "${UROS_X86_64_LOG:-}" ]; then
	OUT=${UROS_X86_64_LOG%.log}-log-disk
	IMG=$BUILD/log-disk/$(date +%Y%m%d-%H%M%S)
fi

for cmd in qemu-system-x86_64 sfdisk mke2fs e2fsck debugfs truncate dd md5sum xorriso; do
	command -v "$cmd" >/dev/null || { echo "boot-log-disk: $cmd is missing" >&2; exit 2; }
done
. "$REPO/scripts/run-lock.sh"
QPID=""
finish() {
	if [ -n "$QPID" ]; then
		kill "$QPID" 2>/dev/null
		wait "$QPID" 2>/dev/null
	fi
	run_lock_give_back
}
run_lock_ends_with finish
run_lock_take boot-log-disk || exit 2

[ -n "$OUT" ] || OUT=$BUILD/log-disk/$(date +%Y%m%d-%H%M%S)
[ ! -e "$OUT" ] || { echo "boot-log-disk: $OUT already exists: give a new directory" >&2; exit 2; }
mkdir -p "$OUT" || exit 2
IMG=${IMG:-$OUT}
mkdir -p "$IMG" || exit 2

# The volume the build's log goes to: by a GPT's name, or by an MBR's signature and the
# partition's number, 1 on the disk made here.
VOLUME=$(sed -n 's/^UROS_LOG_VOLUME:STRING=//p' "$BUILD/CMakeCache.txt" 2>/dev/null)
case $VOLUME in
part:?*)	TABLE=gpt; NAME=${VOLUME#part:} ;;
partuuid:[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]-01)
		TABLE=dos; NAME=${VOLUME#partuuid:}; NAME=${NAME%-01} ;;
*)	echo "boot-log-disk: UROS_LOG_VOLUME in $BUILD/CMakeCache.txt is '$VOLUME', and a disk is made here for part:NAME and for partuuid:SIGNATURE-01" >&2
	exit 2 ;;
esac

# The image: the log bundle, -b with the budget as its deadline.
UROS_BUILD_DIR=$BUILD "$REPO/scripts/make-baremetal-x86_64.sh" --log \
	-o "$IMG/log.iso" --entry "-b reset_after=$BUDGET" > "$OUT/iso.txt" 2>&1 || {
	echo "boot-log-disk: the image could not be made, see $OUT/iso.txt" >&2; exit 2; }

SECT=512
START=2048
# part IMAGE SECTORS MKFS-ARGS... -- a partition's filesystem in a file of its own.
part() {
	local img=$1 sects=$2
	shift 2
	truncate -s $(( sects * SECT )) "$img" && mke2fs -q -F "$@" "$img"
}

# Disk 0, Windows's: two NTFS entries over zeros.
truncate -s 64M "$IMG/disk0-ntfs.img"
sfdisk --quiet "$IMG/disk0-ntfs.img" <<EOF || exit 2
label: dos
start=$START, size=40960, type=7
type=7
EOF

# Disk 1, the Linux that runs there: an ext4 root and a swap.
truncate -s 128M "$IMG/disk1-linux.img"
sfdisk --quiet "$IMG/disk1-linux.img" <<EOF || exit 2
label: dos
start=$START, size=196608, type=83
type=82
EOF
part "$IMG/root.part" 196608 -t ext4 -L linuxroot || exit 2
dd if="$IMG/root.part" of="$IMG/disk1-linux.img" bs=$SECT seek=$START conv=notrunc status=none

# Disk 2, the one with the log: a Linux partition, by the name that the build has.
truncate -s 65M "$IMG/disk2-log.img"
if [ $TABLE = gpt ]; then
	printf 'label: gpt\nstart=%s, size=%s, type=0fc63daf-8483-4772-8e79-3d69d8477de4, name="%s"\n' \
		$START $(( 64 * 2048 - START )) "$NAME"
else
	printf 'label: dos\nlabel-id: 0x%s\nstart=%s, size=%s, type=83\n' "$NAME" $START $(( 64 * 2048 - START ))
fi | sfdisk --quiet "$IMG/disk2-log.img" || exit 2
part "$IMG/log.part" $(( 64 * 2048 - START )) -t ext2 -b 4096 -I 256 -r 1 \
	-O none,filetype -L UROSLOG || exit 2
dd if="$IMG/log.part" of="$IMG/disk2-log.img" bs=$SECT seek=$START conv=notrunc status=none
rm -f "$IMG/root.part" "$IMG/log.part"

md5sum "$IMG"/disk*.img > "$OUT/md5-before.txt"

# Of the three disks, with every arm passed: the two numbers alike.
COUNT='^disk_test: 3 disk(s) of [0-9]* controller(s): \([0-9]*\) of \1 arms passed'
ACCEL="-accel tcg"
[ "$KVM" = 1 ] && ACCEL="-enable-kvm"
rc=0
say() { echo "boot-log-disk: $*" | tee -a "$OUT/verdict.txt"; }

# The boots, one after another on the same disks: the Nth leaves the Nth file,
# and every file an earlier boot left is byte for byte what it was (#915).
b=1
while [ $b -le "$BOOTS" ]; do
	LOG=$OUT/serial-$b.log
	# shellcheck disable=SC2086
	qemu-system-x86_64 -cpu max $ACCEL -smp "$SMP" -m 1G \
		-cdrom "$IMG/log.iso" -boot d \
		-device ich9-ahci,id=ahci0 \
		-drive if=none,id=d0,file="$IMG/disk0-ntfs.img",format=raw \
		-device ide-hd,drive=d0,bus=ahci0.$P0 \
		-drive if=none,id=d1,file="$IMG/disk1-linux.img",format=raw \
		-device ide-hd,drive=d1,bus=ahci0.$P1 \
		-drive if=none,id=d2,file="$IMG/disk2-log.img",format=raw \
		-device ide-hd,drive=d2,bus=ahci0.$P2 \
		-display none -monitor none -serial file:"$LOG" -no-reboot \
		> "$OUT/qemu-$b.out" 2>&1 &
	QPID=$!
	# -b restarts the machine after the census, or at BUDGET; a minute more for
	# the restart, and then qemu is stopped as a run that did not end.
	t0=$(date +%s)
	stopped=""
	while kill -0 "$QPID" 2>/dev/null; do
		if [ $(( $(date +%s) - t0 )) -gt $(( BUDGET + 60 )) ]; then
			kill "$QPID" 2>/dev/null
			stopped=1
			say "boot $b: qemu still running after $(( BUDGET + 60 )) s: stopped"
			break
		fi
		sleep 1
	done
	wait "$QPID" 2>/dev/null
	qrc=$?
	QPID=""
	# The guest's restart makes qemu exit 0.  Any other status is qemu's own,
	# and nothing was booted to be judged (#1120).
	if [ -z "$stopped" ] && [ "$qrc" != 0 ]; then
		say "boot $b: qemu ended by itself, exit $qrc, and nothing was asked: $(head -n 1 "$OUT/qemu-$b.out")"
		exit 2
	fi
	say "boot $b took $(( $(date +%s) - t0 )) s ($([ "$KVM" = 1 ] && echo KVM || echo TCG), -smp $SMP, disks on AHCI ports $PORTS)"

	grep -a -E '^disk_test: ' "$LOG" | tee -a "$OUT/verdict.txt"
	if grep -aq "$COUNT" "$LOG" && grep -aq '^disk_test: \[5\]' "$LOG"; then
		say "boot $b: disk_test passed all its arms, on the three disks"
	else
		say "WRONG -- boot $b: disk_test did not pass all its arms on three disks (or said nothing)"
		rc=1
	fi

	# The log partition as the boot left it, read as Linux would: e2fsck, and
	# the file bootlog made.  The partition is mounted AT /log, so bootlog's
	# /log/boot-N.txt is the partition's /boot-N.txt.
	dd if="$IMG/disk2-log.img" of="$IMG/log-after-$b" bs=$SECT skip=$START status=none
	e2fsck -fn "$IMG/log-after-$b" > "$OUT/e2fsck-$b.txt" 2>&1
	erc=$?
	if [ $erc -lt 4 ]; then
		say "boot $b: e2fsck -fn on the log partition: exit $erc, no error"
	else
		say "WRONG -- boot $b: e2fsck -fn on the log partition: exit $erc, see $OUT/e2fsck-$b.txt"
		rc=1
	fi
	debugfs -R 'ls -l /' "$IMG/log-after-$b" > "$OUT/log-ls-$b.txt" 2>/dev/null
	debugfs -R "cat /boot-$b.txt" "$IMG/log-after-$b" > "$OUT/boot-$b.txt" 2>/dev/null
	if grep -aq "^bootlog: boot $b, " "$OUT/boot-$b.txt" &&
	   grep -aq "$COUNT" "$OUT/boot-$b.txt"; then
		say "boot $b: /log/boot-$b.txt is on the disk, $(wc -c < "$OUT/boot-$b.txt") bytes, $(wc -l < "$OUT/boot-$b.txt") lines, with bootlog's head and disk_test's count"
	else
		say "WRONG -- boot $b: no /log/boot-$b.txt with bootlog's head and disk_test's count ($(wc -c < "$OUT/boot-$b.txt") bytes read)"
		rc=1
	fi
	k=1
	while [ $k -lt $b ]; do
		debugfs -R "cat /boot-$k.txt" "$IMG/log-after-$b" > "$OUT/boot-$k-after-$b.txt" 2>/dev/null
		if cmp -s "$OUT/boot-$k.txt" "$OUT/boot-$k-after-$b.txt"; then
			say "boot $b: /log/boot-$k.txt byte for byte as boot $k left it"
		else
			say "WRONG -- boot $b: /log/boot-$k.txt is not as boot $k left it"
			rc=1
		fi
		k=$(( k + 1 ))
	done
	b=$(( b + 1 ))
done

md5sum "$IMG"/disk*.img > "$OUT/md5-after.txt"
for d in disk0-ntfs disk1-linux; do
	if [ "$(grep "/$d.img" "$OUT/md5-before.txt" | cut -d' ' -f1)" = \
	     "$(grep "/$d.img" "$OUT/md5-after.txt" | cut -d' ' -f1)" ]; then
		say "$d.img byte for byte as before the first boot"
	else
		say "WRONG -- $d.img was written"
		rc=1
	fi
done
if [ "$(grep '/disk2-log.img' "$OUT/md5-before.txt" | cut -d' ' -f1)" = \
     "$(grep '/disk2-log.img' "$OUT/md5-after.txt" | cut -d' ' -f1)" ]; then
	say "disk2-log.img unchanged"
else
	say "disk2-log.img written"
fi
say "$([ $rc = 0 ] && echo PASSED || echo WRONG), in $OUT"
exit $rc
