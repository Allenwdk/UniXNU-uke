#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

tests=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

"${CC:-clang}" -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    "$tests/../UkeSscPersist.c" "$tests/uke_ssc_persist_host.c" -o "$out/test"

registry="$out/root/sensors/registry"
mkdir -p "$registry/registry" "$out/root/other"
printf 'factory\n!' > "$registry/sns_reg_version"
touch "$out/root/other/foreign"
ln -s /other/foreign "$registry/registry/escape"
# Nonzero bytes force real data blocks and an indirect table in the ext2 image.
dd if=/dev/urandom of="$registry/registry/gyro.cal" bs=1024 count=256 status=none

truncate -s 32M "$out/legacy.img"
mke2fs -q -t ext2 -b 1024 -I 128 -d "$out/root" "$out/legacy.img"
"$out/test" "$out/legacy.img" legacy "$registry/registry/gyro.cal"

truncate -s 32M "$out/extents.img"
mke2fs -q -t ext4 -b 1024 -d "$out/root" "$out/extents.img"
{
    printf 'write /dev/null /sensors/registry/registry/fragmented\n'
    for ((i = 0; i < 192; i += 2)); do
        printf 'fallocate /sensors/registry/registry/fragmented %d %d\n' "$i" "$i"
    done
    printf 'set_inode_field /sensors/registry/registry/fragmented size 196608\n'
} | debugfs -w -f /dev/stdin "$out/extents.img" > "$out/debugfs.log" 2>&1
debugfs -R 'stat /sensors/registry/registry/fragmented' "$out/extents.img" 2>/dev/null |
    sed -n '/EXTENTS:/,$p' > "$out/extents-map"
rg -q 'ETB0' "$out/extents-map"
"$out/test" "$out/extents.img" extents "$registry/registry/gyro.cal"

if [[ $# -eq 1 ]]; then
    "$out/test" "$1" stock
fi
