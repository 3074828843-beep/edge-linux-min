#!/usr/bin/env bash
# MQTT 端到端验证：宿主 broker ← QEMU 客户机上报
#
# 这是「功能底线」的取证脚本。体积和启动数据再漂亮，如果连不上 broker、
# 发不出消息，整个系统就没达到可用状态。
#
# 依赖（宿主侧，仅测试用，不进镜像）：
#   sudo apt install -y mosquitto mosquitto-clients
#
# 用法：
#   ROUND=v6 ./scripts/test-mqtt.sh
#   OUT_DIR=~/work/output-v6 ./scripts/test-mqtt.sh
set -euo pipefail
source "$(dirname "$0")/lib.sh"

COUNT=${COUNT:-200}
TOPIC=${TOPIC:-edge/demo}
BENCH_TOPIC=${BENCH_TOPIC:-edge/bench}
HOST_FROM_GUEST=${HOST_FROM_GUEST:-10.0.2.2}   # QEMU user 网络里宿主的固定地址
PORT=${PORT:-1883}

require_cmd python3
require_cmd mosquitto
require_cmd mosquitto_sub
require_images

TMP=$(mktemp -d)
BROKER_PID=""
SUB_PID=""
cleanup() {
    [[ -n $SUB_PID ]] && kill "$SUB_PID" 2>/dev/null || true
    [[ -n $BROKER_PID ]] && kill "$BROKER_PID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT

log "MQTT 端到端验证 | 客户机 → $HOST_FROM_GUEST:$PORT | 单发 1 条 + 批量 $COUNT 条"

# broker 只监听测试端口，允许匿名（这是验证环境，不是生产配置）
cat > "$TMP/mosquitto.conf" <<EOF
listener $PORT 0.0.0.0
allow_anonymous true
EOF

mosquitto -c "$TMP/mosquitto.conf" > "$TMP/broker.log" 2>&1 &
BROKER_PID=$!
sleep 1
grep -q "Opening ipv4 listen socket" "$TMP/broker.log" || { cat "$TMP/broker.log"; die "broker 未监听 $PORT"; }

# QoS0 不重传，订阅端必须先就位
mosquitto_sub -h 127.0.0.1 -p "$PORT" -t 'edge/#' -v > "$TMP/sub.log" 2>&1 &
SUB_PID=$!
sleep 1

python3 "$ROOT/scripts/qemu_session.py" run \
    --images "$IMAGES_DIR" --log "$TMP/serial.log" --json "$TMP/run.json" --quiet \
    --cmd "wb-report -h $HOST_FROM_GUEST -p $PORT -t $TOPIC -m hello-from-edge -n 1" \
    --cmd "wb-report -h $HOST_FROM_GUEST -p $PORT -t $BENCH_TOPIC -m bench -n $COUNT" \
    >/dev/null

sleep 2
kill "$SUB_PID" 2>/dev/null || true
SUB_PID=""
kill "$BROKER_PID" 2>/dev/null || true
BROKER_PID=""

python3 - "$TMP/run.json" "$TMP/sub.log" "$COUNT" <<'PY'
import json, sys

run_json, sub_log, count = sys.argv[1], sys.argv[2], int(sys.argv[3])
d = json.load(open(run_json))
print("客户机侧：")
for r in d["results"]:
    ok = "OK " if r["rc"] == 0 else "FAIL"
    print(f"  [{ok}] {r['cmd']}")
    for line in r["output"].splitlines():
        if line.startswith(("connected", "published")):
            print("         " + line)

lines = [l for l in open(sub_log).read().splitlines() if l.strip()]
bench = [l for l in lines if l.startswith("edge/bench ")]
demo = [l for l in lines if l.startswith("edge/demo ")]

print()
print("订阅端收到：")
print(f"  {len(demo)} 条单发消息" + ("：" + demo[0] if demo else ""))
print(f"  {len(bench)} / {count} 条批量消息")

missing = count - len(bench)
failed = missing > 0 or not demo or any(r["rc"] != 0 for r in d["results"])
print()
if failed:
    print(f"结论：未通过（批量丢 {missing} 条）")
    sys.exit(1)
print("结论：通过 —— 客户机可以连上 broker 并完成上报")
PY

ok "功能底线验证通过"
