#!/bin/sh -e
deps=$(cd "$(dirname "$0")" && pwd)
ish=$(dirname "$deps")
drivers=$ish/linux/kernel/drivers
root=$1
output=$(cd "$2" && pwd)

set -- --volume ish-linux:/cache --volume "$deps":/ish/deps:ro --volume "$drivers":/ish/drivers:ro \
    --volume "$output":/out
if [ -e "$deps/linux/.git" ]; then
    commit=$(git -C "$deps/linux" rev-parse HEAD)
    repository=/ish/linux.git
    set -- "$@" --volume "$(git -C "$deps/linux" rev-parse --absolute-git-dir)":$repository:ro
else
    commit=$(git -C "$ish" rev-parse :deps/linux)
    repository=$(git config --file "$ish/.gitmodules" submodule.deps/linux.url)
fi

stamp=$( (echo "$root $commit"
    find "$drivers" "$deps/linux-build.sh" "$deps/linux-container.sh" "$deps/linux.Dockerfile" -type f |
        LC_ALL=C sort | xargs shasum -a 256) | shasum -a 256)
if [ -e "$output/vmlinux" ] && [ "$(cat "$output/vmlinux.stamp" 2>/dev/null)" = "$stamp" ]; then
    exit 0
fi

docker build --quiet --tag ish-linux - < "$deps/linux.Dockerfile" > /dev/null
docker run --rm "$@" ish-linux /ish/deps/linux-container.sh "$root" "$commit" "$repository"
echo "$stamp" > "$output/vmlinux.stamp"
