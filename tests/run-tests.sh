#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runs inside the test VM as root. For several consumer counts and buffer
# sizes: create zombies owned by a test user, load the module, check that
# every zombie is reaped and none is consumed twice, and check that unload
# completes. Also checks parameter validation, unloading while work is
# pending, and the kernel log (KASAN, lockdep, RCU, sleeping in atomic) and
# kmemleak.
#
#   tests/run-tests.sh [zombies per run, default 200]
set -u
N=${1:-200}
TEST_UID=1500
cd "$(dirname "$0")/.."
MOD=./producer_consumer.ko
pass=0
fail=0

ok() { pass=$((pass + 1)); echo "ok $((pass + fail)) - $*"; }
not_ok() { fail=$((fail + 1)); echo "not ok $((pass + fail)) - $*"; }

mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
KMEMLEAK=/sys/kernel/debug/kmemleak
[ -w "$KMEMLEAK" ] && echo clear > "$KMEMLEAK"
dmesg -C

unload() {
	if timeout 30 rmmod producer_consumer; then
		return 0
	fi
	return 1
}

# Reaping: every zombie reaped, each consumed at most once, unload completes.
for cons in 1 2 4 8; do
	for size in 1 4 64; do
		params="prod=1 cons=$cons size=$size uid=$TEST_UID"
		dmesg -C
		out=$(./tests/mkzombies "$N" "$TEST_UID" 60 "insmod $MOD $params" 2>&1)
		echo "# $params: $out" | tail -1
		if echo "$out" | grep -q "reaped=$N "; then
			ok "$params: all $N zombies reaped"
		elif ! echo "$out" | grep -q "reaped="; then
			not_ok "$params: the test harness (a root process) was killed"
		else
			not_ok "$params: not every zombie was reaped ($(echo "$out" | tail -1))"
		fi
		dups=$(dmesg | sed -n 's/.*has consumed a zombie process with pid \([0-9]*\).*/\1/p' |
			sort | uniq -d | wc -l)
		if [ "$dups" -eq 0 ]; then
			ok "$params: no zombie consumed twice"
		else
			not_ok "$params: $dups zombies consumed more than once"
		fi
		if unload; then
			ok "$params: unload completes"
		else
			not_ok "$params: unload hung"
			break 2
		fi
	done
done

# Unload while zombies are still queued and the producer is blocked on a
# full buffer.
./tests/mkzombies 500 "$TEST_UID" 5 "insmod $MOD prod=1 cons=1 size=1 uid=$TEST_UID" >/dev/null 2>&1 &
for i in $(seq 100); do [ -d /sys/module/producer_consumer ] && break; sleep 0.1; done
sleep 0.2
if [ ! -d /sys/module/producer_consumer ]; then
	not_ok "unload while work is pending: module never loaded"
elif unload; then
	ok "unload while work is pending completes"
else
	not_ok "unload while work is pending hung"
fi
wait

# Safety: zombies whose parents are root must be left alone (only parents
# owned by the target user are signalled).
out=$(./tests/mkzombies -r 50 "$TEST_UID" 3 "insmod $MOD prod=1 cons=2 size=8 uid=$TEST_UID" 2>&1)
if echo "$out" | grep -q "reaped=0 "; then
	ok "parents owned by another user (root) are not signalled"
else
	not_ok "a root-owned parent was signalled ($(echo "$out" | tail -1))"
fi
unload || true

# Idle unload: nothing to do, consumers waiting on an empty buffer.
if insmod $MOD prod=2 cons=4 size=8 uid=$TEST_UID && sleep 1 && unload; then
	ok "load with 2 producers, idle, unload completes"
else
	not_ok "idle load/unload with 2 producers"
fi

# Parameter validation: each of these must be refused.
[ -d /sys/module/producer_consumer ] && unload
for params in "size=0 cons=1" "size=4 cons=0" "size=4 cons=1 prod=0" "size=-1 cons=1" "size=4 cons=-2"; do
	if insmod $MOD $params uid=$TEST_UID 2>/dev/null; then
		not_ok "insmod $params was accepted"
		unload
	else
		ok "insmod $params is refused"
	fi
done

if [ -w "$KMEMLEAK" ]; then
	sleep 6; echo scan > "$KMEMLEAK"; sleep 6; echo scan > "$KMEMLEAK"
	leaks=$(grep -c '^unreferenced object' "$KMEMLEAK")
	if [ "$leaks" -eq 0 ]; then
		ok "kmemleak: no leaks"
	else
		cat "$KMEMLEAK"
		not_ok "kmemleak: $leaks unreferenced objects"
	fi
fi

dmesg > /tmp/dmesg.txt
pattern='BUG:|WARNING:|KASAN|UBSAN|possible circular locking|possible recursive locking|inconsistent lock state|sleeping function called from invalid context|suspicious RCU usage|INFO: task .* blocked|Oops|general protection fault'
splats=$(grep -cE "$pattern" /tmp/dmesg.txt)
if [ "$splats" -eq 0 ]; then
	ok "kernel log: no KASAN, lockdep, RCU or atomic-sleep reports"
else
	grep -E -A30 "$pattern" /tmp/dmesg.txt | head -200
	not_ok "kernel log: $splats reports"
fi

echo "1..$((pass + fail))"
echo "# passed $pass, failed $fail"
[ "$fail" -eq 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
[ "$fail" -eq 0 ]
