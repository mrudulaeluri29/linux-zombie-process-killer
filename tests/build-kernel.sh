#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Download and build the test kernel: a small virtme-ng configuration with
# KASAN, lockdep (PROVE_LOCKING, PROVE_RCU), DEBUG_ATOMIC_SLEEP and kmemleak,
# plus the module-build preparation needed to build out-of-tree modules.
#
#   tests/build-kernel.sh [directory, default .kernel]   -> prints the tree path
#
# Set KERNEL_VERSION to build another release, or KERNEL_DEBUG=0 for a
# configuration without the debugging options (used for benchmarks).
set -eu
VER=${KERNEL_VERSION:-7.3.9}
DEBUG=${KERNEL_DEBUG:-1}
DIR=${1:-.kernel}
MAJOR=${VER%%.*}
mkdir -p "$DIR"
TREE=$(cd "$DIR" && pwd)/linux-$VER
[ "$DEBUG" = 1 ] || TREE=$TREE-nodebug

if [ ! -f "$TREE/vmlinux" ]; then
	if [ ! -d "$TREE" ]; then
		mkdir -p "$TREE"
		curl -sSfL "https://cdn.kernel.org/pub/linux/kernel/v$MAJOR.x/linux-$VER.tar.xz" |
			tar -xJ -C "$TREE" --strip-components=1
	fi
	cd "$TREE"
	vng --kconfig >/dev/null
	./scripts/config -e MODULES -e MODULE_UNLOAD -e BLK_DEV -e SCSI_VIRTIO \
		-e BLK_DEV_SD -e VIRTIO_BLK -d WERROR -d DEBUG_INFO_BTF \
		-d DEBUG_INFO -e DEBUG_INFO_NONE
	if [ "$DEBUG" = 1 ]; then
		./scripts/config -e DEBUG_KERNEL -e KASAN -e KASAN_GENERIC \
			-e KASAN_INLINE -e PROVE_LOCKING -e PROVE_RCU \
			-e DEBUG_ATOMIC_SLEEP -e DEBUG_KMEMLEAK \
			-e DEBUG_KMEMLEAK_AUTO_SCAN -e DEBUG_LIST
	fi
	make olddefconfig >/dev/null
	make -j"$(nproc)" >/dev/null
	make -j"$(nproc)" modules_prepare >/dev/null
fi
echo "$TREE"
