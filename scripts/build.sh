#!/usr/bin/env bash
# 拉取固定版本的 Buildroot 并构建。首次运行约 20–40 分钟（含交叉工具链）。
#
# 用法:
#   ./scripts/build.sh                       # 默认 defconfig
#   DEFCONFIG=edge_min_aarch64_defconfig ./scripts/build.sh
#   JOBS=8 ./scripts/build.sh                # 限制并行度（内存紧张时）
set -euo pipefail
source "$(dirname "$0")/lib.sh"

BUILDROOT_REPO=${BUILDROOT_REPO:-https://gitlab.com/buildroot.org/buildroot.git}
SERIES=${SERIES:-2026.02}
DEFCONFIG=${DEFCONFIG:-edge_min_aarch64_defconfig}
PIN_FILE=$ROOT/buildroot.version

# 下载优先源。各地网络对上游（cdn.kernel.org / gnu.org / sourceware）快慢差异极大，
# 实测本机 cdn.kernel.org 只有 193 KB/s，而 Buildroot 官方备份源有 14 MB/s。
# sources.buildroot.net 的目录布局正好符合 BR2_PRIMARY_SITE 的 <源>/<包名>/<文件> 约定。
# 置空则直连上游。
PRIMARY_SITE=${PRIMARY_SITE-https://sources.buildroot.net/}

# 版本解析：优先用 buildroot.version 里固定的标签；没有则解析该系列最新补丁版并写回。
# 固定补丁版是「可复现」的前提——同一标签在不同时间拉到的源码必须一致。
resolve_tag() {
    local pin
    pin=$(grep -E '^BUILDROOT_TAG=' "$PIN_FILE" 2>/dev/null | cut -d= -f2 | tr -d '[:space:]' || true)
    if [[ -n ${pin:-} ]]; then
        printf '%s' "$pin"
        return 0
    fi

    log "buildroot.version 未固定，从远端解析最新的 ${SERIES}.x 标签" >&2
    local tag
    tag=$(git ls-remote --tags --refs "$BUILDROOT_REPO" "refs/tags/${SERIES}.*" 2>/dev/null \
          | awk -F/ '{print $NF}' \
          | grep -E "^${SERIES//./\\.}\.[0-9]+$" \
          | sort -V | tail -1 || true)

    if [[ -z $tag ]]; then
        die "远端找不到 ${SERIES}.x 的标签。检查网络，或手动把 BUILDROOT_TAG=... 写进 buildroot.version"
    fi

    printf 'BUILDROOT_TAG=%s\n' "$tag" > "$PIN_FILE"
    log "已固定为 $tag（写入 buildroot.version，提交它）" >&2
    printf '%s' "$tag"
}

TAG=$(resolve_tag)
log "Buildroot 版本: $TAG"

# 拉源码。用浅克隆只取该标签，避免数 GB 历史。
mkdir -p "$(dirname "$BUILDROOT_DIR")" "$OUT_DIR" "$LOGS_DIR" "$BR2_DL_DIR"
if [[ ! -d $BUILDROOT_DIR/.git ]]; then
    log "克隆到 $BUILDROOT_DIR（浅克隆单标签）"
    git clone --branch "$TAG" --depth 1 "$BUILDROOT_REPO" "$BUILDROOT_DIR"
else
    local_head=$(git -C "$BUILDROOT_DIR" describe --tags --always 2>/dev/null || echo unknown)
    if [[ $local_head == "$TAG" ]]; then
        info "源码已就位，跳过拉取"
    else
        log "切换到 $TAG（当前 $local_head）"
        git -C "$BUILDROOT_DIR" fetch --depth 1 origin "refs/tags/$TAG:refs/tags/$TAG" 2>/dev/null || true
        git -C "$BUILDROOT_DIR" checkout -q "$TAG"
    fi
fi

BUILD_LOG=$LOGS_DIR/build-$(date +%Y%m%d-%H%M%S)-$TAG.log
log "构建日志: $BUILD_LOG"
info "并行度 -j$JOBS，输出目录 $OUT_DIR，下载缓存 $BR2_DL_DIR"

MK=(make -C "$BUILDROOT_DIR" O="$OUT_DIR" BR2_EXTERNAL="$ROOT" BR2_DL_DIR="$BR2_DL_DIR")

START=$(now_ms)
{
    log "生成 .config（$DEFCONFIG）"
    "${MK[@]}" "$DEFCONFIG"

    # BR2_PRIMARY_SITE 只在 .config 里生效，defconfig 生成后补写。
    # 写进 .config 而不是命令行覆盖，是为了让 savedefconfig 能把它固化进
    # configs/ 里的 defconfig，别人复现时拿到同样的行为。
    if [[ -n $PRIMARY_SITE ]]; then
        if grep -q '^BR2_PRIMARY_SITE=' "$OUT_DIR/.config"; then
            sed -i "s|^BR2_PRIMARY_SITE=.*|BR2_PRIMARY_SITE=\"$PRIMARY_SITE\"|" "$OUT_DIR/.config"
        else
            printf 'BR2_PRIMARY_SITE="%s"\n' "$PRIMARY_SITE" >> "$OUT_DIR/.config"
        fi
        info "下载优先源: $PRIMARY_SITE"
    fi

    log "开始编译"
    "${MK[@]}" -j"$JOBS"
} 2>&1 | tee "$BUILD_LOG"
ELAPSED=$(( ($(now_ms) - START) / 1000 ))

log "构建完成，耗时 $((ELAPSED / 60)) 分 $((ELAPSED % 60)) 秒"
info "镜像目录: $IMAGES_DIR"
image_sizes | while IFS=$'\t' read -r bytes name; do
    printf '    %-14s %10s B  (%s KB)\n' "$name" "$bytes" "$((bytes / 1024))"
done

cat <<'EOF'

下一步:
  ./scripts/run.sh               交互式启动，确认能登录
  ./scripts/collect_baseline.sh  采集基线数据（体积 / 启动 / 内存）

日志里出现 warning 是正常的（Buildroot 全量构建有数百条），
只有 "Error" 或 make 退出码非零才是失败。
EOF
