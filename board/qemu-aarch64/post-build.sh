#!/usr/bin/env bash
# 构建后处理：删掉对本设备无意义的初始化脚本
#
# 依据（每条都能在 target 目录里验证，不是拍脑袋）：
#   1. /etc/sysctl.d 与 /etc/sysctl.conf 都不存在 → S02sysctl 没有任何配置可应用，
#      纯粹是一次 fork+exec+文件遍历。实测占用 44 ms。
#   2. /etc/crontabs 不存在 → S50crond 启的是一个永远没任务的守护进程，
#      既费启动时间（10 ms）又常驻占内存。本设备没有定时任务需求。
#   3. 内核从 v1 起就 CONFIG_MODULES=n → S11modules 永远走 exit 0，
#      但仍要 fork 一个 shell。删掉省一次进程创建。
#   4. S01seedrng 跨重启积累熵，只对「早期启动就要高质量随机数」的场景有意义。
#      本系统没有 TLS/加密，内核在 256 ms 就打印 "crng init done"，
#      getrandom 不会阻塞，这个脚本没有被使用者。实测 67 ms。
#      ⚠️ 后续如果加 TLS，必须把它加回来（熵不足会让密钥生成质量下降且可能阻塞）。
#
# 保留的：S01syslogd、S02klogd、S40network——都有实际职责。
#
# 这类「删脚本」的改动必须用启动验证兜底：删错任何一个，登录或网络就没了。
set -euo pipefail

TARGET_DIR=${1:?用法: post-build.sh <TARGET_DIR>}

for f in S01seedrng S02sysctl S11modules S50crond; do
    if [[ -e $TARGET_DIR/etc/init.d/$f ]]; then
        rm -f "$TARGET_DIR/etc/init.d/$f"
        echo "  post-build: 移除 $f"
    fi
done

# 全静态时删掉共享库与动态加载器。
#
# 条件是「扫一遍确认没有任何动态链接的可执行文件」，而不是「看某个开关」——
# 只要有漏网之鱼，删了 libc 就会在运行时炸开，这种错误只有在设备上才暴露。
# 当前系统只有 busybox 与 wb-report 两个可执行文件，静态化后 /lib 可整体清空。
if [[ -f $TARGET_DIR/bin/busybox ]] && file -b "$TARGET_DIR/bin/busybox" | grep -q "statically linked"; then
    dyn=0
    while IFS= read -r exe; do
        if file -b "$exe" | grep -q "dynamically linked"; then
            echo "  post-build: 仍有动态可执行文件：${exe#$TARGET_DIR}"
            dyn=$((dyn + 1))
        fi
    done < <(find "$TARGET_DIR/bin" "$TARGET_DIR/sbin" "$TARGET_DIR/usr/bin" "$TARGET_DIR/usr/sbin" -type f 2>/dev/null)
    if [[ $dyn -eq 0 ]]; then
        rm -f "$TARGET_DIR"/lib/libc.so* "$TARGET_DIR"/lib/ld-musl-* \
              "$TARGET_DIR"/lib/ld-linux-* "$TARGET_DIR"/lib/libgcc_s.so* \
              "$TARGET_DIR"/lib/libatomic.so*
        echo "  post-build: 全静态，已删除 libc / 动态加载器 / libgcc_s"
    fi
fi
