#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# A failed RWF_NOWAIT write must never be acknowledged with no bad block
# recorded: the legs would diverge silently.  raid1 and raid10 do not
# support REQ_NOWAIT, so the array does not advertise it and the kernel
# refuses an RWF_NOWAIT write before md sees it; a REQ_NOWAIT bio that
# does reach md gets the ordinary write-error handling.  A write that
# fails passes, and so does one acked with legB's range fenced; a write
# acked with no bad block fails, and so does a run where xfs_io never
# issued the write.
set -u
DIR="$(cd "$(dirname "$0")" && pwd)"
. "$DIR/lib.sh"
if [ -z "${P2P_IN_VM:-}" ]; then
	p2p_require_rig
	exec "$DIR/run_vm.sh" symmetric \
		env P2P_IN_VM=1 MS_MOD_DIR="${MS_MOD_DIR:-}" \
		MDADM="${MDADM:-}" MD_SUBSYS="${MD_SUBSYS:-}" \
		"$DIR/$(basename "$0")"
fi
p2p_require_root; p2p_require_rig
p2p_require_tool xfs_io
trap 'p2p_cleanup; dmsetup remove legB 2>/dev/null; rmmod dm_errstat 2>/dev/null; rmmod brd 2>/dev/null' EXIT
p2p_load_ms_modules
modprobe brd rd_nr=2 rd_size=32768
p2p_load_dm_errstat
dmsetup create legB --table "0 $(blockdev --getsz /dev/ram1) errstat /dev/ram1 p2pdma"
ARR="$(p2p_make_array 1 /dev/ram0 /dev/mapper/legB)"
RDB="$(p2p_rd_dir_for_dev "$ARR" /dev/mapper/legB)" || p2p_fail "cannot find legB's rdev sysfs dir"

dmsetup message legB 0 arm
out="$(xfs_io -d -c "pwrite -V 1 -N -S 0x5a 0 4096" "$ARR" 2>&1)"
dmsetup message legB 0 disarm

echo "xfs_io RWF_NOWAIT pwrite: $out"
echo "legB bad_blocks: $(cat "$RDB/bad_blocks" 2>/dev/null || echo '<unreadable>')"

case "$out" in
*"wrote 4096/4096 bytes"*)
	p2p_bb_nonempty "$RDB/bad_blocks" ||
		p2p_fail "RWF_NOWAIT write acked with no bad block on legB, whose write failed"
	p2p_pass "RWF_NOWAIT write acked with legB's failed range fenced"
	;;
"pwrite: "*)
	p2p_pass "RWF_NOWAIT write failed: ${out#pwrite: }"
	;;
esac
p2p_fail "xfs_io did not issue the RWF_NOWAIT write: $out"
