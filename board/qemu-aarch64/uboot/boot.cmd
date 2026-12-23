# SPDX-License-Identifier: GPL-2.0+
#
# A/B 选槽启动脚本（U-Boot hush 语法），由 host mkimage 编译为 boot.scr 放到 p1 FAT。
#
# 磁盘布局（GPT，见 board/qemu-aarch64/genimage-ab.cfg）
#   p1  boot    FAT   boot.scr + uboot-env.bin（U-Boot 环境变量）
#   p2  slot A  ext4  完整 rootfs，含 /boot/Image.gz
#   p3  slot B  ext4  同上
#
# 环境变量（存在 p1 的 uboot-env.bin，saveenv 原地重写）
#   active  A|B  当前应启动的槽
#   tries   n    当前槽「未确认」状态下已经尝试启动的次数
#   limit   n    未确认时允许的最大尝试次数，超过即回滚到另一槽
#
# 「已确认」的判据不是环境变量，而是 p1 FAT 上有没有该槽的标记文件
# slot_a.ok / slot_b.ok：只有系统起进用户态、MQTT 上报成功之后才由 wb-report -C 创建。
# 为什么不放在槽内 rootfs：U-Boot 的 ext4 驱动不会回放 ext4 journal——断电后
# Linux 能靠日志恢复出文件，但 U-Boot 读不到（实际测试抓到过）。p1 FAT 没有日志，
# U-Boot 与 Linux 看到的是同一份状态，bootloader 可见状态统一放 p1。

echo "=== wb-ab boot script ==="

# 缺省值：env 丢失/损坏（U-Boot 回退内置默认 env）时也能启动
if test -z "${active}"; then setenv active A; fi
if test -z "${tries}"; then setenv tries 0; fi
if test -z "${limit}"; then setenv limit 3; fi
if test -z "${marker_addr}"; then setenv marker_addr 0x43000000; fi
if test -z "${kernel_addr_r}"; then setenv kernel_addr_r 0x42000000; fi
if test -z "${kernel_comp_addr_r}"; then setenv kernel_comp_addr_r 0x44000000; fi
if test -z "${kernel_comp_size}"; then setenv kernel_comp_size 0x2000000; fi

# 槽 -> GPT 分区号 + p1 上的确认标记文件名
if test "${active}" = "A"; then
	setenv slot_part 2
	setenv mark slot_a.ok
else
	setenv slot_part 3
	setenv mark slot_b.ok
fi

# 1) 检查 p1 上的确认标记
if load virtio 0:1 ${marker_addr} ${mark}; then
	echo "wb-ab: slot ${active} (p${slot_part}) confirmed, tries=${tries}"
	if test "${tries}" != "0"; then
		setenv tries 0
		saveenv
	fi
else
	echo "wb-ab: slot ${active} (p${slot_part}) unconfirmed, tries=${tries}/${limit}"
	if test ${tries} -ge ${limit}; then
		if test "${active}" = "A"; then
			setenv active B
			setenv slot_part 3
			setenv mark slot_b.ok
		else
			setenv active A
			setenv slot_part 2
			setenv mark slot_a.ok
		fi
		setenv tries 0
		saveenv
		echo "wb-ab: ROLLBACK -> slot ${active} (p${slot_part})"
	else
		setexpr tries ${tries} + 1
		saveenv
	fi
fi

setenv bootargs "console=ttyAMA0 root=/dev/vda${slot_part} rw rootwait printk.time=1"
echo "wb-ab: boot slot ${active} (p${slot_part}) tries=${tries}"

# 2) 装内核并启动；装不出来就 reset，由下一次启动的计数逻辑处理
if load virtio 0:${slot_part} ${kernel_addr_r} /boot/Image.gz; then
	booti ${kernel_addr_r} - ${fdtcontroladdr}
else
	echo "wb-ab: load /boot/Image.gz failed from p${slot_part}, resetting"
	reset
fi
