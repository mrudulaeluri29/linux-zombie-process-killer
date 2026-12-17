#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Runs inside the test VM as root. Measures the time from loading the module
# to the last zombie being reaped, for 100 and 1,000 zombies and 1, 2, 4 and
# 8 consumers (buffer size 16, one producer), three runs each; prints the
# median in milliseconds.
set -eu
TEST_UID=1500
SIZE=${SIZE:-16}
cd "$(dirname "$0")/.."
printf '%-8s %-10s %12s %s\n' zombies consumers median_ms runs_ms
for n in 100 1000; do
	for cons in 1 2 4 8; do
		runs=""
		for r in 1 2 3; do
			out=$(./tests/mkzombies "$n" "$TEST_UID" 120 \
				"insmod ./producer_consumer.ko prod=1 cons=$cons size=$SIZE uid=$TEST_UID")
			echo "$out" | grep -q "reaped=$n " || { echo "run failed: $out"; exit 1; }
			ms=$(echo "$out" | sed -n 's/.*elapsed_ms=\([0-9.]*\).*/\1/p')
			runs="$runs $ms"
			timeout 30 rmmod producer_consumer
		done
		med=$(echo $runs | tr ' ' '\n' | sort -n | sed -n 2p)
		printf '%-8s %-10s %12s %s\n' "$n" "$cons" "$med" "$runs"
	done
done
