#!/bin/sh -e
cd "$(dirname "$0")/.."
path=deps/linux
git submodule init $path
git clone --depth 1 --sparse --branch "$(git config --file .gitmodules submodule.$path.branch)" \
    "$(git config submodule.$path.url)" $path
git -C $path sparse-checkout set --no-cone --stdin < deps/linux-sparse.txt
git config submodule.$path.update checkout
git submodule update --depth 1 $path
