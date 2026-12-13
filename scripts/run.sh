#!/usr/bin/env bash
# 交互式启动 QEMU。退出方式：Ctrl-A 然后按 X。
set -euo pipefail
source "$(dirname "$0")/lib.sh"

require_cmd "$QEMU_BIN"
require_images

MEM_MB=${MEM_MB:-128}
SMP=${SMP:-1}
ACCEL=$(guest_accel)
KIND=$(rootfs_kind)
ROOTFS=$(rootfs_path)
[[ -f $ROOTFS ]] || die "找不到根文件系统 $ROOTFS"

KERNEL=$(kernel_image)
QEMU_ARGS=(
    -M virt
    -m "${MEM_MB}M"
    -smp "$SMP"
    -kernel "$KERNEL"
    -nographic
    -no-reboot
)

if [[ $ACCEL == kvm ]]; then
    QEMU_ARGS+=(-enable-kvm -cpu host)
else
    QEMU_ARGS+=(-cpu cortex-a53)
fi

if [[ $KIND == ext4 ]]; then
    QEMU_ARGS+=(-drive "file=$ROOTFS,format=raw,if=virtio")
    QEMU_ARGS+=(-append "root=/dev/vda rw console=ttyAMA0 printk.time=1")
else
    QEMU_ARGS+=(-initrd "$ROOTFS")
    QEMU_ARGS+=(-append "console=ttyAMA0 printk.time=1")
fi

log "启动: 内存 ${MEM_MB}M / ${SMP} 核 / 加速 $ACCEL / 根文件系统 $KIND"
info "QEMU: $QEMU_BIN ($(qemu_version))"
info "登录用户 root（默认无密码）。退出 QEMU：Ctrl-A 再按 X"

exec "$QEMU_BIN" "${QEMU_ARGS[@]}"
