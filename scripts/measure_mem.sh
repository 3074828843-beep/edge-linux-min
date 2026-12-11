#!/usr/bin/env bash
# 测量常驻内存：客户机启动完成后的内存占用与进程分布。
#
# 口径（报告里必须写清，否则数字会被质疑）：
#   used_kb    = MemTotal - MemAvailable   内核视角的真实占用，对外引用这个
#   rss_sum_kb = 所有进程 statm 第 2 字段之和   含共享页重复计数，仅作辅助
# 目标系统无 swap，因此不存在被换出到磁盘的部分。
set -euo pipefail
source "$(dirname "$0")/lib.sh"

MEM_MB=${MEM_MB:-128}
SMP=${SMP:-1}
KIND=$(rootfs_kind)
TAG=${TAG:-$(short_tag)}

require_cmd python3
require_images
[[ -f $(rootfs_path) ]] || die "找不到根文件系统 $(rootfs_path)"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

JSON=$TMP/mem.json
SLOG=$LOGS_DIR/mem-$TAG.log

# 统计所有进程驻留页之和：statm 第 2 字段为常驻页数，页大小 4KB
RSS_CMD='s=0; n=0; for d in /proc/[0-9]*; do r=$(awk "{print \$2}" $d/statm 2>/dev/null); if [ -n "$r" ]; then s=$((s+r)); n=$((n+1)); fi; done; echo "SUM_RSS_KB=$((s*4))"; echo "PROC_COUNT=$n"'

log "内存测量 | ${MEM_MB}M / ${SMP}核 / $KIND"
python3 "$ROOT/scripts/qemu_session.py" run \
    --images "$IMAGES_DIR" --mem "$MEM_MB" --smp "$SMP" --kind "$KIND" \
    --log "$SLOG" --json "$JSON" --quiet \
    --cmd 'grep -E "^(MemTotal|MemFree|MemAvailable|Buffers|Cached|Slab|SReclaimable|SUnreclaim|KernelStack|PageTables):" /proc/meminfo' \
    --cmd 'free -m' \
    --cmd "$RSS_CMD" >/dev/null

CSV=$LOGS_DIR/mem-usage.csv
if [[ ! -f $CSV ]]; then
    printf 'tag,accel,mem_mb,smp,rootfs_kind,mem_total_kb,mem_available_kb,used_kb,rss_sum_kb,proc_count,log\n' > "$CSV"
fi

python3 - "$JSON" "$CSV" "$TAG" "$(guest_accel)" "$KIND" "$(basename "$SLOG")" "$TMP/result" <<'PY'
import json, re, sys

jpath, csv_path, tag, accel, kind, slog, result_path = sys.argv[1:8]
d = json.load(open(jpath))
out = {r["cmd"]: r["output"] for r in d["results"]}

meminfo_txt = next(v for k, v in out.items() if "meminfo" in k)
meminfo = {m.group(1): int(m.group(2))
           for m in re.finditer(r"^(\w+):\s+(\d+) kB", meminfo_txt, re.M)}

total = meminfo.get("MemTotal", 0)
avail = meminfo.get("MemAvailable", 0)
used = total - avail

rss_txt = next(v for k, v in out.items() if "SUM_RSS_KB" in v)
rss = int(re.search(r"SUM_RSS_KB=(\d+)", rss_txt).group(1))
procs = int(re.search(r"PROC_COUNT=(\d+)", rss_txt).group(1))

print()
print("内存构成（客户机视角）")
print(f"  MemTotal      {total:>7} kB  ({total / 1024:6.1f} MB)  内核可用总量，不是 128MB 上限")
print(f"  MemAvailable  {avail:>7} kB  ({avail / 1024:6.1f} MB)  还能分配出去的余量")
print(f"  used          {used:>7} kB  ({used / 1024:6.1f} MB)  = total - available ← 对外报这个")
for k in ("Slab", "SReclaimable", "SUnreclaim", "KernelStack", "PageTables", "Cached"):
    if k in meminfo:
        print(f"  {k:<13} {meminfo[k]:>7} kB  ({meminfo[k] / 1024:6.1f} MB)")
print(f"  进程数        {procs:>7}")
print(f"  RSS 合计      {rss:>7} kB  ({rss / 1024:6.1f} MB)  共享页重复计数，仅参考")
print()
print("free -m 原始输出：")
free_txt = next(v for k, v in out.items() if k.startswith("free"))
for line in free_txt.splitlines():
    print("  " + line)

with open(csv_path, "a") as f:
    f.write(f"{tag},{accel},{d['mem_mb']},{d['smp']},{kind},"
            f"{total},{avail},{used},{rss},{procs},{slog}\n")

with open(result_path, "w") as f:
    f.write(f"{total} {used}\n")
PY

read -r mem_total mem_used < "$TMP/result"
printf '\n'
log "结果"
printf '  MemTotal %d kB | used %d kB (%.1f MB)\n' "$mem_total" "$mem_used" \
    "$(awk -v v="$mem_used" 'BEGIN{print v/1024}')"
if (( mem_used * 100 > mem_total * 90 )); then
    warn "占用已超 MemTotal 的 90%%，128M 约束真正起作用了；再裁剪要警惕 OOM"
else
    info "还有余量：说明当前瓶颈不在内存，报告里不要声称「受内存限制」"
fi
info "明细: $CSV | 串口日志: $SLOG"
