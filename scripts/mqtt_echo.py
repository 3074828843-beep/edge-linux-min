#!/usr/bin/env python3
"""mqtt_echo.py —— 宿主侧的 MQTT 回显端（测量用，不进镜像）

作用：订阅一个请求主题，收到消息后把同样的载荷发到回显主题。
配合客户机的 `wb-report -P` 使用，构成 "发一条 → broker 转发 → 回显端回一条"
的闭环，从而在客户机侧用自己的单调时钟测出**端到端往返时延（RTT）**。

为什么不装 paho-mqtt：
  宿主环境没有 pip，而且这段逻辑只有 4 种报文（CONNECT/SUBSCRIBE/PUBLISH/
  DISCONNECT），用原始 socket 写反而省去依赖。测量工具不该引入额外依赖，
  否则「测不准」的原因里就多了一个黑盒。

用法：
  python3 scripts/mqtt_echo.py --host 127.0.0.1 --port 1883 \
      --req edge/ping --rep edge/pong
"""
import argparse
import socket
import sys


def encode_varint(value):
    out = bytearray()
    while True:
        byte = value % 128
        value //= 128
        if value:
            byte |= 0x80
        out.append(byte)
        if not value:
            return bytes(out)


def encode_str(text):
    raw = text.encode()
    return len(raw).to_bytes(2, "big") + raw


def read_exactly(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("连接被关闭")
        buf += chunk
    return buf


def read_packet(sock):
    """读一个完整 MQTT 报文，返回 (首字节, 全部字节, 载荷起始偏移)"""
    first = read_exactly(sock, 1)
    remain, shift, head = 0, 0, b""
    while True:
        byte = read_exactly(sock, 1)
        head += byte
        remain |= (byte[0] & 0x7F) << shift
        if not byte[0] & 0x80:
            break
        shift += 7
    body = read_exactly(sock, remain) if remain else b""
    return first[0], first + head + body, 1 + len(head)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=1883)
    ap.add_argument("--req", default="edge/ping")
    ap.add_argument("--rep", default="edge/pong")
    ap.add_argument("--client-id", default="mqtt-echo")
    args = ap.parse_args()

    sock = socket.create_connection((args.host, args.port), timeout=10)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    body = encode_str("MQTT") + bytes([0x04, 0x02, 0x00, 0x3C]) + encode_str(args.client_id)
    sock.sendall(bytes([0x10]) + encode_varint(len(body)) + body)
    kind, pkt, _ = read_packet(sock)
    if kind != 0x20 or pkt[-1] != 0:
        print(f"连接失败：0x{kind:02x} rc={pkt[-1]}", file=sys.stderr)
        return 1

    sbody = (1).to_bytes(2, "big") + encode_str(args.req) + b"\x00"
    sock.sendall(bytes([0x82]) + encode_varint(len(sbody)) + sbody)
    kind, pkt, _ = read_packet(sock)
    if kind != 0x90:
        print(f"订阅失败：0x{kind:02x}", file=sys.stderr)
        return 1

    print(f"回显端就绪 {args.req} → {args.rep}", file=sys.stderr, flush=True)
    handled = 0
    try:
        while True:
            kind, pkt, off = read_packet(sock)
            if (kind & 0xF0) != 0x30:
                continue
            topic_len = int.from_bytes(pkt[off:off + 2], "big")
            payload = pkt[off + 2 + topic_len:]
            pbody = encode_str(args.rep) + payload
            sock.sendall(bytes([0x30]) + encode_varint(len(pbody)) + pbody)
            handled += 1
    except (ConnectionError, KeyboardInterrupt, socket.timeout):
        pass
    finally:
        sock.close()
        print(f"回显端退出，共回显 {handled} 条", file=sys.stderr, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
