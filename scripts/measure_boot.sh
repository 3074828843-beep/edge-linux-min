#!/usr/bin/env bash
# 测量启动时间：QEMU 进程创建 → 串口出现 login: 提示。
# 多次运行取统计值；单次明细与原始串口日志全部留档。
set -euo pipefail
source "$(dirname "$0")/lib.sh"

RUNS=${RUNS:-5}          # 有效测量次数
WARMUP=${WARMUP:-1}      # 预热次数（丢弃），排除首次读镜像的冷缓存影响
MEM_MB=${MEM_MB:-128}
SMP=${SMP:-1}
KIND=$(rootfs_kind)
TAG=${TAG:-$(short_tag)}

require_cmd python3
require_cmd "$QEMU_BIN"
require_images
[[ -f $(rootfs_path) ]] || die "找不到根文件系统 $(rootfs_path)"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
: > "$TMP/totals.txt"

CSV=$LOGS_DIR/boot-timings.csv
if [[ ! -f $CSV ]]; then
    printf 'timestamp,tag,accel,mem_mb,smp,rootfs_kind,run,total_ms,kernel_ms,userspace_ms,log\n' > "$CSV"
fi

ACCEL=$(guest_accel)
QEMU_VER=$(qemu_version)
log "启动时间测量 | QEMU $QEMU_VER ($QEMU_BIN) | 加速 $ACCEL | ${MEM_MB}M / ${SMP}核 / $KIND"
info "预热 $WARMUP 次（丢弃）+ 有效 $RUNS 次"
if [[ $ACCEL == tcg ]]; then
    warn "TCG 软件模拟：绝对时间不可与实板比较，只用于同机相对对比"
fi

# 返回 0 表示成功，1 表示本次失败（不中断整体测量）
run_once() {
    local i=$1 counted=$2 json="$TMP/run-$i.json" slog="$LOGS_DIR/boot-$TAG-run$i.log"
    if ! python3 "$ROOT/scripts/qemu_session.py" boot \
            --images "$IMAGES_DIR" --mem "$MEM_MB" --smp "$SMP" --kind "$KIND" \
            --log "$slog" --json "$json" --quiet >/dev/null; then
        warn "第 $i 次测量失败，串口日志见 $slog"
        return 1
    fi

    local vals total kernel user
    vals=$(python3 -c 'import json,sys
d=json.load(open(sys.argv[1]))
print(d["total_ms"], d["kernel_ms"] if d["kernel_ms"] is not None else -1)' "$json")
    total=${vals%% *}
    kernel=${vals##* }
    if (( kernel < 0 )); then
        user=0
        printf '  第 %s 次: 总计 %d ms（内核时间戳缺失，未拆分）\n' "$i" "$total"
    else
        user=$(( total - kernel ))
        printf '  第 %s 次: 总计 %d ms（内核约 %d ms，剩余约 %d ms）\n' "$i" "$total" "$kernel" "$user"
    fi

    printf '%s,%s,%s,%s,%s,%s,%s,%d,%d,%d,%s\n' \
        "$(date -Iseconds)" "$TAG" "$ACCEL" "$MEM_MB" "$SMP" "$KIND" "$i" \
        "$total" "$kernel" "$user" "$(basename "$slog")" >> "$CSV"

    if [[ $counted == yes ]]; then
        printf '%d\n' "$total" >> "$TMP/totals.txt"
    fi
    return 0
}

for ((i = 1; i <= WARMUP; i++)); do
    printf '预热 %d/%d（不计入统计）\n' "$i" "$WARMUP"
    run_once "w$i" no || true
done

ok=0
for ((i = 1; i <= RUNS; i++)); do
    if run_once "$i" yes; then
        ok=$((ok + 1))
    fi
done

(( ok > 0 )) || die "全部测量失败，先确认 ./scripts/run.sh 能正常启动"
(( ok == RUNS )) || warn "有效样本 $ok/$RUNS"

sort -n "$TMP/totals.txt" -o "$TMP/totals.txt"
# awk 的 printf 必须带换行：否则 read 在 EOF 处返回 1，配合 set -e 会静默退出。
read -r min median max mean < <(awk '{a[NR] = $1; s += $1} END {
    n = NR
    m = (n % 2) ? a[(n + 1) / 2] : (a[n / 2] + a[n / 2 + 1]) / 2
    printf "%d %d %d %d\n", a[1], m, a[n], s / n
}' "$TMP/totals.txt")

printf '\n'
log "启动时间（到 login:）"
printf '  min %d ms | median %d ms | max %d ms | mean %d ms\n' "$min" "$median" "$max" "$mean"
spread=$(( max - min ))
if (( spread * 10 > median * 3 )); then
    warn "离散度 $spread ms 超过中位数的 30%，测量噪声偏大：增加 RUNS，或确认机器上没有其他重负载任务"
fi

# 供 collect_baseline.sh 消费的汇总行
printf '%s,%s,%s,%s,%s,%d,%d,%d,%d,%d\n' \
    "$(date -Iseconds)" "$TAG" "$ACCEL" "$MEM_MB" "$KIND" "$ok" "$min" "$median" "$max" "$mean" \
    > "$LOGS_DIR/boot-summary.csv"
printf 'tag,accel,mem_mb,rootfs_kind,samples,min_ms,median_ms,max_ms,mean_ms\n' > "$TMP/hdr"
cat "$TMP/hdr" "$LOGS_DIR/boot-summary.csv" > "$TMP/sum" && mv "$TMP/sum" "$LOGS_DIR/boot-summary.csv"

info "明细: $CSV"
info "原始串口日志: $LOGS_DIR/boot-$TAG-run*.log"
printf '\nMEDIAN_MS=%d\n' "$median"
