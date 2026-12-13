/*
 * wb-report —— 边缘终端的最小 MQTT 3.1.1 发布端
 *
 * 为什么自己写而不装 mosquitto-clients：
 *   mosquitto 客户端链接 libmosquitto → libssl → libcrypto，仅 libssl+libcrypto
 *   就给根文件系统增加约 1 MB，等于把前面三次裁剪的成果全部吐回去。
 *   本项目只需要「连上 broker、发一条消息、断开」，MQTT 3.1.1 里对应
 *   CONNECT / CONNACK / PUBLISH(QoS0) / DISCONNECT 四种报文，一百多行足够。
 *
 * 支持的报文（3.1.1 规范）：
 *   CONNECT   固定头 0x10 + 剩余长度；可变头 "MQTT"/level 4/clean session/keepalive
 *   CONNACK   固定头 0x20 + 剩余长度 2 + 会话标志 + 返回码
 *   PUBLISH   固定头 0x30（QoS0、无保留）+ 主题 + 载荷
 *   DISCONNECT 0xE0 0x00
 *
 * 用法：
 *   wb-report -h <broker> [-p 1883] [-t topic] [-m message] [-n 次数] [-c 客户端ID]
 * 退出码：0 成功，非 0 失败（便于脚本判断）。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 1883
#define DEFAULT_TOPIC "edge/demo"
#define DEFAULT_MSG "hello from edge-linux-min"
#define DEFAULT_CLIENT "wb-report"
#define MAX_PACKET 512

/* MQTT 剩余长度是 7 位一组的变长整数，最多 4 字节 */
static int put_varint(unsigned char *buf, size_t value)
{
    int n = 0;
    do {
        unsigned char byte = (unsigned char)(value % 128);
        value /= 128;
        if (value > 0)
            byte |= 0x80;
        buf[n++] = byte;
    } while (value > 0 && n < 4);
    return n;
}

static int put_str(unsigned char *buf, const char *s)
{
    size_t len = strlen(s);
    buf[0] = (unsigned char)(len >> 8);
    buf[1] = (unsigned char)(len & 0xff);
    memcpy(buf + 2, s, len);
    return (int)len + 2;
}

static int send_all(int fd, const unsigned char *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, (size_t)(len - sent));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        sent += (int)n;
    }
    return 0;
}

static int read_all(int fd, unsigned char *buf, int len)
{
    int got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, (size_t)(len - got));
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -1;
        }
        got += (int)n;
    }
    return 0;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void die(const char *what)
{
    fprintf(stderr, "wb-report: %s: %s\n", what, strerror(errno));
    exit(1);
}

int main(int argc, char **argv)
{
    const char *host = NULL, *topic = DEFAULT_TOPIC, *msg = DEFAULT_MSG;
    const char *client_id = DEFAULT_CLIENT;
    int port = DEFAULT_PORT, count = 1, interval_ms = 0, opt;

    while ((opt = getopt(argc, argv, "h:p:t:m:n:i:c:")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 't': topic = optarg; break;
        case 'm': msg = optarg; break;
        case 'n': count = atoi(optarg); break;
        case 'i': interval_ms = atoi(optarg); break;
        case 'c': client_id = optarg; break;
        default:
            fprintf(stderr, "用法: wb-report -h <broker> [-p 端口] [-t 主题] [-m 消息] [-n 次数] [-i 间隔ms] [-c 客户端ID]\n");
            return 2;
        }
    }
    if (!host) {
        fprintf(stderr, "wb-report: 缺少 -h <broker 地址>\n");
        return 2;
    }
    if (count < 1)
        count = 1;

    signal(SIGPIPE, SIG_IGN);

    /* ---- 解析与连接 ---- */
    struct addrinfo hints, *res = NULL;
    char portstr[8];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%d", port);
    int rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "wb-report: 解析 %s 失败: %s\n", host, gai_strerror(rc));
        return 1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0)
        die("连接失败");

    /* 单条小报文，禁用 Nagle 以免每条都等 40ms 确认 */
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    /* ---- CONNECT ---- */
    unsigned char pkt[MAX_PACKET];
    size_t body_len = 10 + 2 + strlen(client_id);
    int pos = 0;
    pkt[pos++] = 0x10;                       /* CONNECT */
    pos += put_varint(pkt + pos, body_len);
    pos += put_str(pkt + pos, "MQTT");       /* 协议名 */
    pkt[pos++] = 0x04;                       /* 协议级别 3.1.1 */
    pkt[pos++] = 0x02;                       /* clean session */
    pkt[pos++] = 0x00;                       /* keepalive = 60s */
    pkt[pos++] = 60;
    pos += put_str(pkt + pos, client_id);
    if (send_all(fd, pkt, pos) < 0)
        die("发送 CONNECT 失败");

    /* ---- CONNACK：4 字节，最后一个是返回码 ---- */
    unsigned char ack[4];
    if (read_all(fd, ack, 4) < 0)
        die("读取 CONNACK 失败");
    if (ack[0] != 0x20) {
        fprintf(stderr, "wb-report: 期望 CONNACK(0x20)，收到 0x%02x\n", ack[0]);
        return 1;
    }
    if (ack[3] != 0x00) {
        fprintf(stderr, "wb-report: 连接被拒绝，返回码 %d\n", ack[3]);
        return 1;
    }

    /* ---- PUBLISH（QoS0） ---- */
    double t0 = now_ms();
    for (int i = 0; i < count; i++) {
        size_t topic_len = strlen(topic);
        size_t payload_len = strlen(msg);
        size_t remain = 2 + topic_len + payload_len;
        if (remain + 8 > MAX_PACKET) {
            fprintf(stderr, "wb-report: 主题+消息过长\n");
            return 1;
        }

        char seq[32];
        const char *payload = msg;
        if (count > 1) {
            /* 多条时把序号拼进载荷，便于在订阅端确认顺序与丢包 */
            snprintf(seq, sizeof(seq), "%s #%d", msg, i + 1);
            payload = seq;
            payload_len = strlen(payload);
            remain = 2 + topic_len + payload_len;
        }

        pos = 0;
        pkt[pos++] = 0x30;                    /* PUBLISH, QoS0, retain=0 */
        pos += put_varint(pkt + pos, remain);
        pos += put_str(pkt + pos, topic);
        memcpy(pkt + pos, payload, payload_len);
        pos += (int)payload_len;

        if (send_all(fd, pkt, pos) < 0)
            die("发送 PUBLISH 失败");

        if (interval_ms > 0 && i + 1 < count)
            usleep((useconds_t)interval_ms * 1000);
    }
    double elapsed = now_ms() - t0;

    /* ---- DISCONNECT ---- */
    unsigned char bye[2] = {0xE0, 0x00};
    send_all(fd, bye, 2);
    close(fd);

    printf("connected %s:%d as %s\n", host, port, client_id);
    printf("published %d message(s) to \"%s\" in %.1f ms (%.3f ms/msg)\n",
           count, topic, elapsed, elapsed / count);
    return 0;
}
