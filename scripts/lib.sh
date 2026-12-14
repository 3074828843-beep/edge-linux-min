#!/usr/bin/env bash
# 公共路径与工具函数。被其它脚本 source，不单独执行。
# 本文件不设置 set -e，由调用方决定错误处理策略。

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

# 输出目录解析顺序：显式 OUT_DIR > ROUND 推导 > 仓库内 output/
# ROUND 的存在是为了「每轮一个干净构建目录」：Buildroot 增量构建不会删除
# 上一轮装进 target/ 的文件，在同一目录里切配置会让测量结果变成「两轮并集」。
if [[ -z ${OUT_DIR:-} ]]; then
    if [[ -n ${ROUND:-} ]]; then
        OUT_DIR=$HOME/work/output-$ROUND
    else
        OUT_DIR=$ROOT/output
    fi
fi
IMAGES_DIR=${IMAGES_DIR:-$OUT_DIR/images}
LOGS_DIR=${LOGS_DIR:-$ROOT/logs}
BUILDROOT_DIR=${BUILDROOT_DIR:-$HOME/work/buildroot}
BR2_DL_DIR=${BR2_DL_DIR:-$HOME/work/dl}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
export ROOT OUT_DIR IMAGES_DIR LOGS_DIR BUILDROOT_DIR BR2_DL_DIR JOBS

log()  { printf '\033[34m[%s]\033[0m %s\n' "$(date +%H:%M:%S)" "$*"; }
info() { printf '\033[36m  -> %s\033[0m\n' "$*"; }
ok()   { printf '\033[32m[OK] %s\033[0m\n' "$*"; }
warn() { printf '\033[33m[WARN] %s\033[0m\n' "$*" >&2; }
die()  { printf '\033[31m[FAIL] %s\033[0m\n' "$*" >&2; exit 1; }

now_ms() { date +%s%3N; }

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "缺少命令: $1（见 ./scripts/env_check.sh）"
}

# 内核镜像文件名：可能是 Image（未压缩）或 Image.gz（BR2_LINUX_KERNEL_IMAGEGZ）
# QEMU 的 arm64 引导代码支持解压 gzip 内核，所以两种都能直接 -kernel 引导。
kernel_image() {
    if [[ -n ${KERNEL_NAME:-} ]]; then
        printf '%s' "$IMAGES_DIR/$KERNEL_NAME"
    elif [[ -f $IMAGES_DIR/Image.gz ]]; then
        printf '%s' "$IMAGES_DIR/Image.gz"
    else
        printf '%s' "$IMAGES_DIR/Image"
    fi
}

require_images() {
    local k; k=$(kernel_image)
    [[ -f $k ]] || die "找不到内核镜像（$k），请先运行 ./scripts/build.sh"
}

# QEMU 选择：优先用 Buildroot 随构建产出的 host-qemu。
# 理由：版本随 Buildroot 一起锁定（启动时间对 QEMU 版本敏感），
# 且自带全套 ROM 文件——系统包 qemu-system-arm 在 --no-install-recommends
# 安装时缺 efi-virtio.rom，会直接起不来。
if [[ -z ${QEMU_BIN:-} ]]; then
    if [[ -x $OUT_DIR/host/bin/qemu-system-aarch64 ]]; then
        QEMU_BIN=$OUT_DIR/host/bin/qemu-system-aarch64
    else
        QEMU_BIN=qemu-system-aarch64
    fi
fi
export QEMU_BIN

# 打印 QEMU 版本，测量结果里必须带上它
qemu_version() {
    "$QEMU_BIN" --version 2>/dev/null | head -1 | awk '{print $4}'
}

host_arch() { uname -m; }

# 目标架构为 aarch64 时能否使用 KVM。
# KVM 只能加速与宿主同架构的客户机：x86 宿主上模拟 aarch64 永远走 TCG。
guest_accel() {
    if [[ $(host_arch) == aarch64 && -w /dev/kvm ]]; then
        printf 'kvm'
    else
        printf 'tcg'
    fi
}

# 当前提交的短标识，用于给每份测量数据打标签
short_tag() {
    git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo nogit
}

# 根文件系统形态：ext4（块设备，可写）/ squashfs（块设备，只读）/ initramfs（内存）
rootfs_kind() { printf '%s' "${ROOTFS_KIND:-ext4}"; }

rootfs_path() {
    case $(rootfs_kind) in
        ext4)      printf '%s' "$IMAGES_DIR/rootfs.ext4" ;;
        squashfs)  printf '%s' "$IMAGES_DIR/rootfs.squashfs" ;;
        initramfs)
            if [[ -f $IMAGES_DIR/rootfs.cpio.gz ]]; then
                printf '%s' "$IMAGES_DIR/rootfs.cpio.gz"
            else
                printf '%s' "$IMAGES_DIR/rootfs.cpio"
            fi ;;
        *)    die "未知 ROOTFS_KIND=$(rootfs_kind)，只支持 ext4 / squashfs / initramfs" ;;
    esac
}

# 打印当前系统体积的组成部分（字节数 + 文件名）
# 用 stat -L 解引用符号链接：rootfs.ext4 通常是指向 rootfs.ext2 的软链，
# 不解引用只会得到一个「11 B 的镜像」这种荒谬数字。
image_sizes() {
    local f
    for f in "$IMAGES_DIR"/Image "$IMAGES_DIR"/Image.gz "$IMAGES_DIR"/rootfs.ext2 \
             "$IMAGES_DIR"/rootfs.ext4 "$IMAGES_DIR"/rootfs.cpio \
             "$IMAGES_DIR"/rootfs.squashfs "$IMAGES_DIR"/rootfs.tar; do
        [[ -e $f ]] || continue
        printf '%s\t%s\n' "$(stat -Lc %s "$f")" "$(basename "$f")"
    done
}
