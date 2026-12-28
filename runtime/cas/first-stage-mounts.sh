#!/bin/sh
# SPDX-License-Identifier: LicenseRef-MITNC-1.1
# Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE
# Source from the early init after /dev has been prepared.

cas_mount_once() {
    target=$1
    fs=$2
    if mountpoint -q "$target"; then
        # A different filesystem at this path must not count as ready.
        while read -r source path type options rest; do
            if [ "$path" = "$target" ] && [ "$type" = "$fs" ]; then
                return 0
            fi
        done </proc/mounts
        return 1
    fi
    shift 2
    mount -t "$fs" "$@" "$fs" "$target"
}

cas_prepare_early_mounts() {
    mkdir -p /proc /sys /dev/pts /tmp || return 1
    if ! mountpoint -q /proc; then
        mount -t proc proc /proc || return 1
    fi
    cas_mount_once /proc proc || return 1
    cas_mount_once /sys sysfs || return 1
    cas_mount_once /dev/pts devpts -o mode=0620,ptmxmode=0666 || return 1
    cas_mount_once /tmp tmpfs -o mode=0755 || return 1
}
