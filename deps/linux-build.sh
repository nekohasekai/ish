#!/bin/sh -e
deps=$(cd "$(dirname "$0")" && pwd)
ish=$(dirname "$deps")
source=$deps/linux
make=$1
hostcc=$2
root=$3
output=$(cd "$4" && pwd)
build=$output/linux

[ -e "$source/Makefile" ] || "$deps/clone-linux.sh"
ln -sfn "$ish/linux/kernel/drivers" "$source/drivers/ish"

kbuild() {
    "$make" -C "$source" O="$build" ARCH=ish CC=clang HOSTCC="$hostcc" ISH_ROOT="$root" \
        KBUILD_BUILD_USER=ish KBUILD_BUILD_HOST=ish KBUILD_BUILD_VERSION=1 \
        KBUILD_BUILD_TIMESTAMP="$(git -C "$source" log -1 --format=%cd)" \
        -s -j"$(sysctl -n hw.ncpu)" "$@"
}

kbuild defconfig
kbuild vmlinux
ln -f "$build/vmlinux" "$output/vmlinux.a"
cmp -s "$source/arch/ish/include/asm/host.h" "$output/asm_host.h" ||
    cp "$source/arch/ish/include/asm/host.h" "$output/asm_host.h"
