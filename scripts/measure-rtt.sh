#!/usr/bin/env bash
# MQTT 端到端往返时延测量（客户机 → broker → 宿主回显端 → 客户机）
#
# 为什么要回环：单向时延需要两端时钟同步，而 QEMU 客户机与宿主没有 NTP。
# 用「发一条、等回显」测 RTT，全程只用客户机的单调时钟，绕开时钟同步问题。
# 单向时延 ≈ RTT / 2（含 broker 转发与回显端处理）。
#
# 用法：
#   ROUND=v6 ./scripts/measure-rtt.sh              # 空载
#   ROUND=v6 LOAD=1 ./scripts/measure-rtt.sh       # 后台灌流量，观察排队
#   COUNT=200 INTERVAL=0 ./scripts/measure-rtt.sh
set -euo pipefail
source "$(dirname "$0")/lib.sh"

COUNT=${COUNT:-200}
INTERVAL=${INTERVAL:-0}
LOAD=${LOAD:-0}
REQ_TOPIC=${REQ_TOPIC:-edge/ping}
REP_TOPIC=${REP_TOPIC:-edge/pong}
FLOOD=${FLOOD:-20000}
PORT=${PORT:-1883}
HOST_FROM_GUEST=${HOST_FROM_GUEST:-10.0.2.2}

require_cmd python3
require_cmd mosquitto
require_images

TMP=$(mktemp -d)
BROKER_PID=""
ECHO_PID=""
cleanup() {
    [[ -n $ECHO_PID ]] && kill "$ECHO_PID" 2>/dev/null || true
    [[ -n $BROKER_PID ]] && kill "$BROKER_PID" 2>/dev/null || true
    rm -rf "$TMP"
}
trap cleanup EXIT

log "RTT 测量 | 客户机 → $HOST_FROM_GUEST:$PORT → 宿主回显 | n=$COUNT 间隔=${INTERVAL}ms 负载=$LOAD"

printf 'listener %s 0.0.0.0\nallow_anonymous true\n' "$PORT" > "$TMP/mosquitto.conf"
mosquitto -c "$TMP/mosquitto.conf" > "$TMP/broker.log" 2>&1 &
BROKER_PID=$!
sleep 1

python3 "$ROOT/scripts/mqtt_echo.py" --host 127.0.0.1 --port "$PORT" \
    --req "$REQ_TOPIC" --rep "$REP_TOPIC" > "$TMP/echo.log" 2>&1 &
ECHO_PID=$!
sleep 1
grep -q "就绪" "$TMP/echo.log" || { cat "$TMP/echo.log"; die "回显端未就绪"; }

PING="wb-report -c ping -h $HOST_FROM_GUEST -p $PORT -P -t $REQ_TOPIC -r $REP_TOPIC -n $COUNT -i $INTERVAL"

if [[ $LOAD == 1 ]]; then
    # 后台开环灌流量，前台测 ping；两者用不同 client id，否则后连的会把前者踢下线
    CMD="wb-report -c flood -h $HOST_FROM_GUEST -p $PORT -t edge/flood -m x -n $FLOOD >/dev/null 2>&1 & sleep 0.15; $PING; sleep 3"
else
    CMD="$PING"
fi

python3 "$ROOT/scripts/qemu_session.py" run \
    --images "$IMAGES_DIR" --log "$TMP/serial.log" --json "$TMP/run.json" --quiet \
    --cmd "$CMD" >/dev/null

python3 - "$TMP/run.json" "$LOAD" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
load = sys.argv[2] == "1"
line = next((l for r in d["results"] for l in r["output"].splitlines()
             if l.startswith("rtt_ms")), None)
if not line:
    print("未取得 rtt 结果，检查串口日志")
    raise SystemExit(1)
print(("负载" if load else "空载") + "：" + line)
PY

ok "RTT 测量完成"
