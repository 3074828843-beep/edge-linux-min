#!/usr/bin/env bash
# 在 WSL2 的 Ubuntu 内以 root 身份执行，把刚导入的裸 rootfs 配置成构建主机。
#
# 背景：本项目用 `wsl --import` 从 Ubuntu 官方 base rootfs 导入，而不是走
# `wsl --install -d Ubuntu`——后者依赖的发行版清单托管在 GitHub，在国内经常
# 直接 reset。导入方式不依赖任何在线清单，代价是要自己补用户和软件源。
#
# 用法（Windows PowerShell）:
#   wsl -d Ubuntu-24.04 -u root -- bash /mnt/c/Users/30748/projects/edge-linux-min/scripts/provision-wsl.sh
#
# 幂等：可重复执行。
set -euo pipefail

DEV_USER=${DEV_USER:-dev}
# 先用 http：裸 rootfs 里没有 ca-certificates，https 必然握手失败（先有鸡还是先有蛋）。
# apt 的包是用 GPG 签名校验的，不依赖 TLS，http 源在签名层面同样安全。
TSINGHUA_HTTP="http://mirrors.tuna.tsinghua.edu.cn/ubuntu"
TSINGHUA_HTTPS="https://mirrors.tuna.tsinghua.edu.cn/ubuntu"

export LANG=C.UTF-8

log() { printf '\033[34m[provision]\033[0m %s\n' "$*"; }

[[ $(id -u) -eq 0 ]] || { echo "必须以 root 执行"; exit 1; }

# ---------- 1. 软件源换清华镜像（先 http） ----------
# Ubuntu 24.04 用 deb822 格式（/etc/apt/sources.list.d/ubuntu.sources），
# 老格式（/etc/apt/sources.list）仍做兼容。
patch_sources() {
    local scheme=$1 f
    for f in /etc/apt/sources.list.d/ubuntu.sources /etc/apt/sources.list; do
        [[ -f $f ]] || continue
        sed -i -E "s#https?://(archive|security)\.ubuntu\.com/ubuntu/?#${scheme}/#g" "$f"
        sed -i -E "s#https?://mirrors\.tuna\.tsinghua\.edu\.cn/ubuntu#${scheme}#g" "$f"
    done
}

log "软件源 → 清华（http）"
patch_sources "$TSINGHUA_HTTP"

export DEBIAN_FRONTEND=noninteractive
log "apt update"
apt-get update -qq

# ---------- 2. 先补上 CA 证书，再切 https ----------
log "安装 ca-certificates"
apt-get install -y -qq --no-install-recommends ca-certificates
log "软件源 → 清华（https）"
patch_sources "$TSINGHUA_HTTPS"
apt-get update -qq

# ---------- 3. 必要的系统组件 ----------
log "安装构建依赖"
# tzdata/locales 在非交互模式下会卡住提问，先设好环境变量再装
ln -snf /usr/share/zoneinfo/Asia/Shanghai /etc/localtime 2>/dev/null || true
echo "Asia/Shanghai" > /etc/timezone
apt-get install -y -qq --no-install-recommends \
    locales sudo tzdata \
    build-essential git bc bison flex libncurses-dev libssl-dev \
    python3 rsync cpio unzip wget file patch gawk perl \
    qemu-system-arm mosquitto-clients

# ---------- 3. 构建依赖校验 ----------
# Buildroot 手册「Required packages」清单，缺一个都会在构建中途才炸。
log "校验 Buildroot 宿主依赖"
missing=()
for c in git make gcc g++ bc bison flex patch perl python3 cpio rsync unzip \
         wget file which sed tar gzip bzip2; do
    command -v "$c" >/dev/null 2>&1 || missing+=("$c")
done
for h in /usr/include/ncurses.h /usr/include/openssl/ssl.h; do
    [[ -f $h ]] || missing+=("$h")
done
if (( ${#missing[@]} > 0 )); then
    echo "仍缺: ${missing[*]}" >&2
    exit 1
fi
log "依赖齐全，qemu $(qemu-system-aarch64 --version | head -1 | awk '{print $4}')"

# ---------- 4. 建普通用户 ----------
# Buildroot 明确拒绝以 root 身份构建，必须有普通用户。
if id "$DEV_USER" >/dev/null 2>&1; then
    log "用户 $DEV_USER 已存在，跳过创建"
else
    log "创建用户 $DEV_USER（默认 shell bash，加入 sudo 组）"
    useradd -m -s /bin/bash -G sudo "$DEV_USER"
fi

# 免密 sudo。代价：本机任何进程都能提权。这是个人 WSL 开发机的常规取舍；
# 需要密码时删掉下面这个文件并 sudo passwd $DEV_USER 即可。
echo "$DEV_USER ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/90-"$DEV_USER"-nopasswd
chmod 0440 /etc/sudoers.d/90-"$DEV_USER"-nopasswd

# ---------- 5. WSL 默认用户与 interop ----------
# appendWindowsPath 默认 true，会把 C:\Program Files\... 追加进 Linux 的 PATH。
# Buildroot 检测到 PATH 含空格会直接拒绝构建（support/dependencies/dependencies.mk）。
if ! grep -q '^\[interop\]' /etc/wsl.conf 2>/dev/null; then
    log "关闭 Windows PATH 注入（appendWindowsPath=false）"
    cat >> /etc/wsl.conf <<'EOF'

[interop]
appendWindowsPath=false
EOF
fi

if ! grep -q '^\[user\]' /etc/wsl.conf 2>/dev/null; then
    log "写入 /etc/wsl.conf（默认用户 $DEV_USER）"
    cat >> /etc/wsl.conf <<EOF

[user]
default=$DEV_USER
EOF
fi

# ---------- 6. 构建输出放到 WSL 原生文件系统 ----------
# 仓库在 /mnt/c（Windows 盘），WSL 访问它走 drvfs，创建数万个小文件时极慢。
# 只把「输出目录」挪到 WSL 内部，源码与配置继续留在 Windows 盘便于编辑和 git。
DEV_HOME=$(getent passwd "$DEV_USER" | cut -d: -f6)
if ! grep -q 'OUT_DIR=' "$DEV_HOME/.bashrc" 2>/dev/null; then
    log "在 $DEV_USER 的 .bashrc 里设置 OUT_DIR"
    cat >> "$DEV_HOME/.bashrc" <<'EOF'

# edge-linux-min：构建输出放 WSL 原生文件系统，避免 /mnt/c 的 drvfs 开销
export OUT_DIR=$HOME/work/output
EOF
    chown "$DEV_USER:$DEV_USER" "$DEV_HOME/.bashrc"
fi

log "完成。回到 Windows 执行 wsl --shutdown 后用 'wsl -d Ubuntu-24.04' 进入，"
log "此时应为 $DEV_USER 身份，可用 sudo。"
