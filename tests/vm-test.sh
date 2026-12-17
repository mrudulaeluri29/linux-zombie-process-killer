#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# One command: build the module and test tools against a kernel tree, boot
# that kernel in a virtme-ng VM, and run the tests (or the benchmark) there.
#
#   tests/vm-test.sh          # tests, on a freshly built debug kernel
#   tests/vm-test.sh bench    # benchmark (use a kernel without debugging)
#
# KDIR selects an already built kernel tree; without it, tests/build-kernel.sh
# downloads and builds the debug test kernel into .kernel/ first.    # timing
#
# Needs: virtme-ng (vng), qemu-system-x86_64, and ideally /dev/kvm.
set -eu
cd "$(dirname "$0")/.."
KDIR=${KDIR:-$(tests/build-kernel.sh)}
make KDIR="$KDIR"
cc -O2 -Wall -Wextra -o tests/mkzombies tests/mkzombies.c
if [ "${1:-test}" = bench ]; then
	CMD="tests/run-bench.sh"
else
	CMD="tests/run-tests.sh"
fi
vng --run "$KDIR" --memory 2G --cpus 4 --rwdir "$PWD" --exec "cd $PWD && $CMD"
