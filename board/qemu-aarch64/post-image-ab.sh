#!/usr/bin/env bash
# post-image：把 images/ 里的零散产物组装成可引导的 A/B 整盘镜像 sdcard-ab.img
#
# 输入（Buildroot 已经产好的）：
#   uboot-env.bin   host-uboot-tools ENVIMAGE 由 board/qemu-aarch64/uboot/env.txt 生成
#   boot.scr        host-uboot-tools BOOT_SCRIPT 由 board/qemu-aarch64/uboot/boot.cmd 生成
#   rootfs.ext2     已含 /boot/Image.gz（BR2_LINUX_KERNEL_INSTALL_TARGET=y）
#   u-boot.bin      QEMU 用 -bios 加载，不进磁盘（实板才需要写进 flash）
#
# 输出：
#   boot.vfat       p1 的内容
#   sdcard-ab.img   GPT 整盘：p1 boot / p2 slot A / p3 slot B
#
# 不直接套 support/scripts/genimage.sh 是因为我们的 BR2_EXTERNAL 在 buildroot 树外，
# 相对路径不可靠；这里只复用它的调用方式（同参数顺序），genimage 二进制用 HOST_DIR 里的。
set -euo pipefail

BOARD_DIR="$(cd "$(dirname "$0")" && pwd)"
export PATH="${HOST_DIR}/bin:${PATH}"

for f in uboot-env.bin boot.scr rootfs.ext2 u-boot.bin; do
	if [[ ! -f "${BINARIES_DIR}/${f}" ]]; then
		echo "post-image-ab: 缺少 ${BINARIES_DIR}/${f}" >&2
		exit 1
	fi
done

# 分区是 8M，rootfs.ext2 必须正好装得下；超出时 genimage 才会报错，提前给清楚信息
ROOTFS_SZ=$(stat -c %s "${BINARIES_DIR}/rootfs.ext2")
if (( ROOTFS_SZ > 8 * 1024 * 1024 )); then
	echo "post-image-ab: rootfs.ext2 ${ROOTFS_SZ} 字节超过 8M 分区，请调大 BR2_TARGET_ROOTFS_EXT2_SIZE 和 genimage-ab.cfg" >&2
	exit 1
fi

GENIMAGE_TMP="${BUILD_DIR}/genimage.tmp"
ROOTPATH_TMP="$(mktemp -d)"
trap 'rm -rf "${ROOTPATH_TMP}"' EXIT
rm -rf "${GENIMAGE_TMP}"

genimage \
	--rootpath "${ROOTPATH_TMP}" \
	--tmppath "${GENIMAGE_TMP}" \
	--inputpath "${BINARIES_DIR}" \
	--outputpath "${BINARIES_DIR}" \
	--config "${BOARD_DIR}/genimage-ab.cfg"

echo "post-image-ab: 生成 ${BINARIES_DIR}/sdcard-ab.img（p1 boot / p2 slot A / p3 slot B）"
