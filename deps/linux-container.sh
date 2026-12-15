#!/bin/sh -e
root=$1
commit=$2
repository=$3

source=/cache/linux-$commit
build=/cache/build-$root

exec 9> /cache/lock
flock 9

if [ ! -e "$source/Makefile" ]; then
    [ -e /cache/linux.git ] || git init --quiet --bare /cache/linux.git
    git -c safe.directory='*' -C /cache/linux.git fetch --quiet --depth 1 "$repository" "$commit"
    rm -rf "$source.partial"
    mkdir "$source.partial"
    git -C /cache/linux.git archive --format=tar "$commit" | tar -x -C "$source.partial"
    ln -s /ish/drivers "$source.partial/drivers/ish"
    echo 'obj-y += ish/' >> "$source.partial/drivers/Makefile"
    mv "$source.partial" "$source"
fi

kbuild() {
    make -C "$source" O="$build" ARCH=ish LLVM=1 CLANG_TARGET_FLAGS_ish=aarch64-linux-gnu ISH_ROOT="$root" \
        KBUILD_BUILD_USER=ish KBUILD_BUILD_HOST=ish KBUILD_BUILD_VERSION=1 \
        KBUILD_BUILD_TIMESTAMP="$(date -u -r "$source/Makefile")" \
        -s -j"$(nproc)" "$@"
}

kbuild defconfig
kbuild vmlinux
cp "$build/vmlinux" /out/vmlinux
cp "$source/arch/ish/include/asm/host.h" /out/asm_host.h
