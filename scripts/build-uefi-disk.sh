#!/bin/bash
#
# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.
#
# Usage: build-uefi-disk.sh <loader.img> <disk.img> <out.raw>
#
# Build a raw disk that UEFI firmware boots OSv/aarch64 from, for example to
# register as an EC2 machine image.  The disk has an MBR with two partitions:
#
#   1. an EFI System Partition holding <loader.img> as \EFI\BOOT\BOOTAA64.EFI,
#      the path firmware boots when it has no boot entry of its own;
#   2. the OSv file system partition of <disk.img> (as the build makes it),
#      copied unchanged.
#
# OSv reads MBR partition tables only, and names partition 2 /dev/vblk0.1,
# the device --rootfs mounts, so the kernel finds its root exactly as it does
# on the build's own disk.img.  The command line is the one stored in
# <loader.img> (scripts/imgedit.py setargs).
#
# Needs sfdisk, mkfs.vfat and mtools; no root privileges or loop devices.
set -eu
kernel=${1:?usage: $0 <loader.img> <disk.img> <out.raw>}
src=${2:?usage: $0 <loader.img> <disk.img> <out.raw>}
out=${3:?usage: $0 <loader.img> <disk.img> <out.raw>}

magic=$(dd if="$kernel" bs=2 count=1 2>/dev/null)
if [ "$magic" != "MZ" ]; then
    echo "$0: $kernel is not an EFI image (no MZ header)" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -f "$tmp"/raw "$tmp"/esp; rmdir "$tmp"' EXIT
qemu-img convert -O raw "$src" "$tmp/raw"

# The OSv partition: the last entry of the source's MBR, in 512-byte sectors.
read -r p_start p_size < <(sfdisk -d "$tmp/raw" |
    sed -n 's/.*start= *\([0-9]*\), *size= *\([0-9]*\).*/\1 \2/p' | tail -1)
if [ -z "${p_size:-}" ]; then
    echo "$0: $src has no partition table" >&2
    exit 1
fi

# FAT32 needs at least 33 MiB; leave room for the kernel and FAT overhead.
esp_mib=$(( ($(stat -c %s "$kernel") >> 20) + 40 ))
esp_start=2048
esp_size=$(( esp_mib * 2048 ))
osv_start=$(( (esp_start + esp_size + 2047) / 2048 * 2048 ))
total=$(( (osv_start + p_size + 2047) / 2048 * 2048 ))

rm -f "$out"
truncate -s $(( total * 512 )) "$out"
sfdisk --quiet --label dos "$out" <<PARTS
start=$esp_start, size=$esp_size, type=ef, bootable
start=$osv_start, size=$p_size, type=83
PARTS

truncate -s $(( esp_size * 512 )) "$tmp/esp"
mkfs.vfat -F 32 -n OSVESP "$tmp/esp" > /dev/null
mmd -i "$tmp/esp" ::/EFI ::/EFI/BOOT
mcopy -i "$tmp/esp" "$kernel" ::/EFI/BOOT/BOOTAA64.EFI
dd if="$tmp/esp" of="$out" bs=512 seek=$esp_start conv=notrunc status=none
dd if="$tmp/raw" of="$out" bs=512 skip="$p_start" seek=$osv_start count="$p_size" \
    conv=notrunc,sparse status=none
echo "$0: wrote $out: ESP $esp_mib MiB, OSv partition $p_size sectors at $osv_start"
