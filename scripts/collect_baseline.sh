#!/usr/bin/env bash
# 一次性采集基线：镜像体积 + 启动时间 + 常驻内存，汇总成一段可直接贴进
# docs/baseline.md 的表格。每轮裁剪后重跑，对比同口径的三项数字。
set -euo pipefail
source "$(dirname "$0")/lib.sh"

TAG=${TAG:-$(short_tag)}
KIND=$(rootfs_kind)
require_images

STAMP=$(date +%Y%m%d-%H%M%S)
DIR=$LOGS_DIR/baseline-$STAMP-$TAG
mkdir -p "$DIR"

log "采集基线 | tag=$TAG | 加速 $(guest_accel) | 根文件系统 $KIND"
log "过程留档目录: $DIR"

# ---------- 1. 体积 ----------
{
    printf 'file\tbytes\tKB\n'
    image_sizes
} > "$DIR/sizes.txt"

KERNEL_IMG=$(kernel_image)
IMG_BYTES=$(stat -Lc %s "$KERNEL_IMG")
# 注意两点：
#  1) 不能用 | head -1 截断 strings 的长输出——SIGPIPE 会让 pipefail 判定整条赋值失败
#  2) grep -m1 已能停下，再多截一次会命中多行，表格里就会出现「版本\n未知」
KERNEL_VER=$( { [[ $KERNEL_IMG == *.gz ]] && zcat "$KERNEL_IMG" || cat "$KERNEL_IMG"; } 2>/dev/null \
    | strings | grep -m1 -oE 'Linux version [0-9][^ ]*' || true)
KERNEL_VER=${KERNEL_VER%%$'\n'*}
[[ -n $KERNEL_VER ]] || KERNEL_VER="Linux version 未知"

# 根文件系统未压缩体积与文件数。
# 体积用「内容合计」（tar 内所有文件 size 之和），不用 tar 归档大小——
# 归档每条目有约 1.5KB 头部开销，条目多的版本会虚高（见 docs/baseline.md 口径说明）。
ROOTFS_TAR="$IMAGES_DIR/rootfs.tar"
if [[ -f $ROOTFS_TAR ]]; then
    TAR_BYTES=$(tar -tvf "$ROOTFS_TAR" | awk '{s += $3} END {printf "%d", s}')
    TAR_FILES=$(tar -tf "$ROOTFS_TAR" | wc -l)
else
    TAR_BYTES=0
    TAR_FILES=0
fi

# rootfs.ext4 通常是指向 rootfs.ext2 的软链，必须 -L 解引用
ROOTFS_BYTES=$(stat -Lc %s "$(rootfs_path)")

# ---------- 2. 启动时间 ----------
log "测启动时间"
bash "$ROOT/scripts/measure_boot.sh" | tee "$DIR/boot.txt"

# ---------- 3. 内存 ----------
log "测常驻内存"
bash "$ROOT/scripts/measure_mem.sh" | tee "$DIR/mem.txt"

# ---------- 4. 汇总 ----------
BOOT_MED=$(awk -F, 'NR==2 {print $7}' "$LOGS_DIR/boot-summary.csv")
MEM_ROW=$(tail -1 "$LOGS_DIR/mem-usage.csv")
MEM_USED=$(printf '%s' "$MEM_ROW" | cut -d, -f8)
MEM_TOTAL=$(printf '%s' "$MEM_ROW" | cut -d, -f6)
ACCEL=$(guest_accel)
QEMU_VER=$(qemu_version)
BUILDROOT_TAG=$(grep -E '^BUILDROOT_TAG=' "$ROOT/buildroot.version" | cut -d= -f2)
GIT_TAG=$(short_tag)

cat > "$DIR/summary.md" <<EOF
### 基线快照 $STAMP

| 项 | 值 | 采集口径 |
| --- | --- | --- |
| 提交 | \`$GIT_TAG\` | git rev-parse --short |
| Buildroot | $BUILDROOT_TAG | buildroot.version |
| 内核 | $KERNEL_VER | strings Image |
| QEMU | $QEMU_VER | qemu-system-aarch64 --version |
| 加速方式 | $ACCEL | x86 宿主模拟 aarch64，无硬件加速 |
| 客户机内存 | 128 MB / 1 核 | qemu -m 128M -smp 1 |
| 根文件系统 | $KIND | — |
| 内核 Image | $((IMG_BYTES / 1024)) KB | stat |
| 根文件系统镜像 | $((ROOTFS_BYTES / 1024)) KB | stat |
| 根文件系统内容 | $((TAR_BYTES / 1024)) KB / $TAR_FILES 个文件 | rootfs.tar 清单 |
| 启动到 login（中位数） | $BOOT_MED ms | measure_boot.sh，$(awk -F, 'NR==2 {print $6}' "$LOGS_DIR/boot-summary.csv") 次有效样本 |
| 常驻内存 used | $((MEM_USED / 1024)) MB ($MEM_USED kB) | MemTotal($MEM_TOTAL kB) - MemAvailable |

原始数据：\`sizes.txt\`、\`boot.txt\`、\`mem.txt\`；串口日志见 \`logs/\`。
EOF

printf '\n'
log "基线汇总"
cat "$DIR/summary.md"
printf '\n'
log "把上面这段表格粘进 docs/baseline.md，并在表下写一句结论（哪一项离约束最近）。"
info "完整留档: $DIR"
