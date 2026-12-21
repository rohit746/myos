#!/usr/bin/env bash
# Run the host-side sanitizer tests (`make test-host`, test/host/host.h).
#
#   scripts/host-test.sh <test-host> <workdir>
#
# FAT volumes made by mkfs.fat are changed by the kernel's FAT driver, at
# random (mixed), until the disk is full, and until the root directory is.
# After each run fsck.fat must find nothing wrong, and both mtools and a
# fresh mount by the driver must see exactly the files that were written.
# Then come the damaged volumes, partition tables, archives, programs and
# packets, which must give errors and never a sanitizer report.
#
# Needs mkfs.fat and fsck.fat (dosfstools) and mcopy (mtools).

set -euo pipefail

bin=${1:?test-host path}
dir=${2:?work directory}

for tool in mkfs.fat fsck.fat mcopy; do
    command -v $tool >/dev/null || { echo "host-test: $tool not found (install dosfstools and mtools)"; exit 2; }
done
rm -rf "$dir"
mkdir -p "$dir"
export MTOOLS_SKIP_CHECK=1
# mtools needs a UTF-8 locale to convert file names.
export LC_ALL=C.UTF-8
[[ "$(uname -s)" == Darwin ]] && export LC_ALL=en_US.UTF-8

# make_volume <image> <sectors> <sector size> <mkfs.fat options>
make_volume() {
    dd if=/dev/zero of="$1" bs="$3" count=0 seek="$2" 2>/dev/null
    mkfs.fat -S "$3" -i 12345678 "${@:4}" "$1" >/dev/null
}

# stress <name> <mode> <make_volume arguments but the image>
stress() {
    local img="$dir/$1-$2.img" tree="$dir/$1-$2"
    make_volume "$img" "${@:3}"
    "$bin" fat-stress "$img" "$2" "$tree.want"
    fsck.fat -n "$img" >"$tree.fsck" 2>&1 || { echo "host-test: $1, $2: fsck.fat:"; cat "$tree.fsck"; exit 1; }
    mkdir "$tree.mtools"
    mcopy -s -n -i "$img" '::*' "$tree.mtools"
    diff -r "$tree.want" "$tree.mtools" || { echo "host-test: $1, $2: mtools sees other files"; exit 1; }
    "$bin" fat-tree "$img" "$tree.again"
    diff -r "$tree.want" "$tree.again" || { echo "host-test: $1, $2: a fresh mount sees other files"; exit 1; }
    rm -rf "$img" "$tree".{want,mtools,again}
    echo "  $1, $2: ok"
}

# damaged <name> <make_volume arguments but the image>
damaged() {
    make_volume "$dir/$1.img" "${@:2}"
    # The longest name FAT allows, which is more than the kernel's VFS does.
    mcopy -i "$dir/$1.img" "$0" "::$(printf '%0255d' 0)"
    "$bin" fat-seed "$dir/$1.img"
    echo "  $1:"
    "$bin" fat-damaged "$dir/$1.img"
}

fat12=(2880 512 -F 12)
fat16=(9000 512 -F 16 -s 2)
fat16_4k=(20000 4096 -F 16 -s 1)
fat32=(67000 512 -F 32 -s 1)

echo "host-test: FAT stress runs"
for mode in mixed full root; do
    stress fat12 $mode "${fat12[@]}"
    stress fat16 $mode "${fat16[@]}"
    stress fat32 $mode "${fat32[@]}"
done
stress fat16-4k mixed "${fat16_4k[@]}"

echo "host-test: damaged input"
damaged fat12 "${fat12[@]}"
damaged fat16 "${fat16[@]}"
damaged fat32 "${fat32[@]}"
for test in partitions initramfs elf net; do "$bin" $test; done
echo "host-test: PASS"
