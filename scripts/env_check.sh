#!/usr/bin/env bash
# 宿主环境自检。只读，不安装任何东西；缺依赖时打印对应的 apt 命令。
set -uo pipefail
source "$(dirname "$0")/lib.sh"

FAIL=0
ok()   { printf '  \033[32m[ OK ]\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m[FAIL]\033[0m %s\n' "$*"; FAIL=$((FAIL + 1)); }
warn() { printf '  \033[33m[WARN]\033[0m %s\n' "$*"; }

section() { printf '\n\033[1m%s\033[0m\n' "$*"; }

section "1. 运行平台"
printf '  %s %s\n' "$(uname -s)" "$(uname -r)"
printf '  架构: %s\n' "$(host_arch)"
if grep -qi microsoft /proc/version 2>/dev/null; then
    ok "运行于 WSL"
elif [[ $(uname -s) == Linux ]]; then
    ok "运行于 Linux"
else
    bad "不是 Linux。Buildroot 只能在 Linux 上构建（WSL2 视为 Linux）"
fi

if [[ $(id -u) -eq 0 ]]; then
    bad "当前是 root。Buildroot 拒绝以 root 身份构建，请用普通用户"
fi

# WSL 默认把 Windows 的 C:\Program Files\... 注入 PATH，其中的空格会让
# Buildroot 的 dependencies 检查直接失败。这类问题在构建第 5 秒才暴露，提前拦住。
if [[ $PATH == *" "* ]]; then
    bad "PATH 中含空格，Buildroot 会拒绝构建"
    printf '     修法: 在 /etc/wsl.conf 加 [interop] appendWindowsPath=false，然后 wsl --shutdown\n'
fi

section "2. 计算资源"
CORES=$(nproc)
MEM_GB=$(awk '/MemTotal/ {printf "%.1f", $2/1048576}' /proc/meminfo)
printf '  CPU 核数: %s\n  内存: %s GB\n' "$CORES" "$MEM_GB"
awk -v c="$CORES" -v m="$MEM_GB" 'BEGIN {
    if (c < 4) print "  \033[33m[WARN]\033[0m 核数偏少，全量构建可能要 1 小时以上";
    if (m < 7) print "  \033[33m[WARN]\033[0m 内存小于 8GB，并行度建议降到 -j4";
}'
FREE_GB=$(df -BG --output=avail "$HOME" 2>/dev/null | tail -1 | tr -dc '0-9')
printf '  可用磁盘（$HOME 所在分区）: %s GB\n' "${FREE_GB:-未知}"
if [[ -n ${FREE_GB:-} ]] && (( FREE_GB < 25 )); then
    warn "小于 25GB。一份完整构建含工具链约 10–15GB，多份对比实验会累加"
fi

section "3. 宿主依赖"
MISSING=()
# 注意：这里列的是「命令名」不是包名。findutils 包提供的命令是 find，
# 写包名会永远判失败。
for pkg in git make gcc g++ bc bison flex patch perl python3 \
           cpio rsync unzip wget file which sed tar gzip bzip2 find; do
    if command -v "$pkg" >/dev/null 2>&1; then
        ok "$pkg"
    else
        bad "$pkg"
        MISSING+=("$pkg")
    fi
done

# 头文件类依赖无法用 command -v 判断，直接查文件
for hdr in /usr/include/ncurses.h /usr/include/openssl/ssl.h; do
    if [[ -f $hdr ]]; then
        ok "$hdr"
    else
        bad "$hdr（需要 $( [[ $hdr == *ncurses* ]] && echo libncurses-dev || echo libssl-dev )）"
        MISSING+=("header:$hdr")
    fi
done

if (( ${#MISSING[@]} > 0 )); then
    printf '\n  缺失项。Ubuntu/Debian 一次性安装：\n'
    printf '  sudo apt update && sudo apt install -y \\\n'
    printf '    bc binutils build-essential bzip2 cpio file flex bison g++ gawk \\\n'
    printf '    git gzip libncurses-dev libssl-dev make patch perl python3 \\\n'
    printf '    rsync unzip wget\n'
fi

section "4. QEMU"
if command -v "$QEMU_BIN" >/dev/null 2>&1 || [[ -x $QEMU_BIN ]]; then
    ok "qemu-system-aarch64 $(qemu_version)"
    info "使用 $QEMU_BIN"
    if [[ $QEMU_BIN == "$OUT_DIR/host/bin/"* ]]; then
        info "来自 Buildroot 构建产物，版本随项目锁定（推荐）"
    else
        warn "来自系统包，版本不受项目控制；启动时间对比跨版本时不可靠"
        warn "系统包在 --no-install-recommends 安装下常缺 efi-virtio.rom，若启动报错装 ipxe-qemu"
    fi
else
    bad "未找到 qemu-system-aarch64。构建后会自动产出 host-qemu；或 sudo apt install qemu-system-arm"
fi

section "5. 加速能力（影响启动时间数字的含义）"
ACCEL=$(guest_accel)
if [[ $ACCEL == kvm ]]; then
    ok "目标架构可用 KVM 硬件加速"
else
    warn "目标架构 aarch64 走 TCG 纯软件模拟"
    printf '     原因: 宿主架构为 %s，KVM 只能加速同架构客户机。\n' "$(host_arch)"
    printf '     影响: 启动时间绝对值显著高于实板；可用于同机相对对比，不可跨机对比。\n'
    printf '     处理: 报告中标明模拟环境，并用对照实验估算减速倍数（见 README 第二节）。\n'
fi

section "6. 固定版本"
PIN=$(grep -E '^BUILDROOT_TAG=.+' "$ROOT/buildroot.version" 2>/dev/null | cut -d= -f2 | tr -d '[:space:]')
if [[ -n ${PIN:-} ]]; then
    ok "Buildroot 固定为 $PIN"
else
    warn "尚未固定。scripts/build.sh 首次运行会解析最新的 2026.02.x 标签并写回 buildroot.version"
fi

section "7. 客户端工具（第 2 周起需要）"
for pkg in mosquitto_pub mosquitto_sub; do
    if command -v "$pkg" >/dev/null 2>&1; then ok "$pkg"; else warn "$pkg 未安装（第 2 周做 MQTT 联调时需要，Ubuntu 包名 mosquitto-clients）"; fi
done

printf '\n'
if (( FAIL > 0 )); then
    printf '\033[31m%d 项未通过，先解决再构建。\033[0m\n' "$FAIL"
    exit 1
fi
printf '\033[32m环境检查通过。\033[0m\n'
