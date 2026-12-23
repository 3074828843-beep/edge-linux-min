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
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 1883
#define DEFAULT_TOPIC "edge/demo"
#define DEFAULT_MSG "hello from edge-linux-min"
#define DEFAULT_CLIENT "wb-report"
#define MAX_PACKET 512
/* A/B 确认标记：U-Boot 启动脚本靠 p1 FAT 上的 slot_a.ok / slot_b.ok 判断槽已确认。
 * 只有上报成功后才创建，因此确认判据是「系统真的能干活」而不是「内核起来了」。 */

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

/* 读一个完整 MQTT 报文：首字节 + 变长剩余长度 + 载荷。
 * 返回报文总长（含首字节），失败返回 -1，超时返回 -2。 */
static int read_packet(int fd, unsigned char *buf, int cap)
{
    if (read_all(fd, buf, 1) < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;

    size_t remain = 0;
    int shift = 0, pos = 1;
    for (;;) {
        unsigned char b;
        if (read_all(fd, &b, 1) < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
        buf[pos++] = b;
        remain |= (size_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            break;
        shift += 7;
        if (shift > 21 || pos >= cap)
            return -1;
    }
    if ((int)(pos + remain) > cap)
        return -1;
    if (remain > 0 && read_all(fd, buf + pos, (int)remain) < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
    return pos + (int)remain;
}

static void die(const char *what)
{
    fprintf(stderr, "wb-report: %s: %s\n", what, strerror(errno));
    exit(1);
}

/* 从 /proc/cmdline 的 root=/dev/vda2|vda3 推出：
 *   bootdev = 同盘第 1 分区（/dev/vda1，p1 FAT）
 *   slot    = 'a' 或 'b'（当前运行槽） */
static int current_boot_part(char *bootdev, size_t cap, char *slot)
{
    char cmd[1024];
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n;
    const char *p;
    size_t len;

    if (fd < 0)
        return -1;
    n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    cmd[n] = '\0';
    p = strstr(cmd, "root=");
    if (!p)
        return -1;
    p += 5;
    len = 0;
    while (p[len] && p[len] != ' ' && p[len] != '\n' && len < 63)
        len++;
    if (len < 2 || len + 2 > cap)
        return -1;
    if (p[len - 1] != '2' && p[len - 1] != '3')
        return -1;
    memcpy(bootdev, p, len - 1);
    bootdev[len - 1] = '1';
    bootdev[len] = '\0';
    *slot = (p[len - 1] == '2') ? 'a' : 'b';
    return 0;
}

/* 写 A/B 确认标记：在 p1 FAT 上创建 slot_a.ok 或 slot_b.ok。返回 0 成功，-1 失败。
 *
 * 为什么放 p1 FAT 而不是槽内 rootfs：U-Boot 的 ext4 驱动不回放 ext4 journal——
 * 断电后内核能靠日志恢复出文件，U-Boot 读到的还是旧状态（测试里抓到过）。
 * p1 FAT 没有日志；bootloader 能看到的状态统一放 p1。
 * fsync + sync 必须做：确认后掉电若标记丢了，下次启动会被当成没确认，
 * 重试 3 次后把已经好好的槽回滚掉。 */
static int mark_confirmed(void)
{
    char bootdev[64], path[128], slot;
    int fd, dfd;

    if (current_boot_part(bootdev, sizeof(bootdev), &slot) != 0) {
        fprintf(stderr, "wb-report: 无法从 /proc/cmdline 判断当前槽位\n");
        return -1;
    }
    mkdir("/mnt", 0755);
    mkdir("/mnt/boot", 0755);
    if (mount(bootdev, "/mnt/boot", "vfat", 0, "iocharset=iso8859-1") != 0 && errno != EBUSY) {
        fprintf(stderr, "wb-report: 挂载 %s 失败: %s\n", bootdev, strerror(errno));
        return -1;
    }
    snprintf(path, sizeof(path), "/mnt/boot/slot_%c.ok", slot);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "wb-report: 创建确认标记 %s 失败: %s\n", path, strerror(errno));
        umount("/mnt/boot");
        return -1;
    }
    if (write(fd, "ok\n", 3) != 3 || fsync(fd) != 0) {
        fprintf(stderr, "wb-report: 写确认标记 %s 失败: %s\n", path, strerror(errno));
        close(fd);
        umount("/mnt/boot");
        return -1;
    }
    close(fd);
    dfd = open("/mnt/boot", O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    sync();
    umount("/mnt/boot");
    return 0;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    const char *host = NULL, *topic = DEFAULT_TOPIC, *msg = DEFAULT_MSG;
    const char *client_id = DEFAULT_CLIENT, *reply_topic = NULL;
    int port = DEFAULT_PORT, count = 1, interval_ms = 0, ping = 0, confirm = 0, opt;

    while ((opt = getopt(argc, argv, "h:p:t:m:n:i:c:Pr:C")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 't': topic = optarg; break;
        case 'm': msg = optarg; break;
        case 'n': count = atoi(optarg); break;
        case 'i': interval_ms = atoi(optarg); break;
        case 'c': client_id = optarg; break;
        case 'P': ping = 1; break;
        case 'r': reply_topic = optarg; break;
        case 'C': confirm = 1; break;
        default:
            fprintf(stderr, "用法: wb-report -h <broker> [-p 端口] [-t 主题] [-m 消息] [-n 次数] [-i 间隔ms] [-c 客户端ID]\n"
                            "      wb-report -h <broker> -P [-t 请求主题] [-r 回显主题] [-n 次数] [-i 间隔ms]  # 测 RTT\n");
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

    /* ---- ping 模式：测 MQTT 层端到端往返时延 ---- */
    if (ping) {
        if (!reply_topic)
            reply_topic = "edge/pong";

        /* SUBSCRIBE：固定头 0x82，载荷 = 报文ID(2) + 主题(2+n) + QoS(1) */
        size_t sbody = 2 + 2 + strlen(reply_topic) + 1;
        pos = 0;
        pkt[pos++] = 0x82;
        pos += put_varint(pkt + pos, sbody);
        pkt[pos++] = 0x00;
        pkt[pos++] = 0x01;
        pos += put_str(pkt + pos, reply_topic);
        pkt[pos++] = 0x00;
        if (send_all(fd, pkt, pos) < 0)
            die("发送 SUBSCRIBE 失败");

        unsigned char suback[16];
        int sn = read_packet(fd, suback, sizeof(suback));
        if (sn < 0 || suback[0] != 0x90) {
            fprintf(stderr, "wb-report: SUBACK 异常\n");
            return 1;
        }

        /* 回显超时 5 秒：超时计为丢包，不无限等 */
        struct timeval tv;
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        double *samples = calloc((size_t)count, sizeof(double));
        if (!samples)
            die("内存不足");
        int got = 0, lost = 0;

        for (int i = 0; i < count; i++) {
            char payload[32];
            snprintf(payload, sizeof(payload), "ping-%d", i + 1);

            size_t premain = 2 + strlen(topic) + strlen(payload);
            pos = 0;
            pkt[pos++] = 0x30;
            pos += put_varint(pkt + pos, premain);
            pos += put_str(pkt + pos, topic);
            memcpy(pkt + pos, payload, strlen(payload));
            pos += (int)strlen(payload);

            double t0 = now_ms();
            if (send_all(fd, pkt, pos) < 0)
                die("发送 ping 失败");

            unsigned char rx[MAX_PACKET];
            int answered = 0;
            for (;;) {
                int len = read_packet(fd, rx, sizeof(rx));
                if (len < 0) {          /* 超时或断开 */
                    lost++;
                    break;
                }
                if ((rx[0] & 0xf0) == 0x30) {   /* PUBLISH */
                    samples[got++] = now_ms() - t0;
                    answered = 1;
                    break;
                }
                /* 其它报文（PINGRESP 等）直接丢弃 */
            }
            if (!answered && got > 0 && lost > 0)
                ;   /* 已在上面计数 */

            if (interval_ms > 0 && i + 1 < count) {
                struct timespec ts = {0, (long)interval_ms * 1000000L};
                nanosleep(&ts, NULL);
            }
        }

        printf("connected %s:%d as %s\n", host, port, client_id);
        if (got == 0) {
            printf("ping: 0/%d 收到回显（检查 broker 侧回显端是否在跑）\n", count);
            return 1;
        }
        qsort(samples, (size_t)got, sizeof(double), cmp_double);
        double sum = 0;
        for (int i = 0; i < got; i++)
            sum += samples[i];
        printf("rtt_ms n=%d lost=%d min=%.3f p50=%.3f p95=%.3f max=%.3f mean=%.3f\n",
               got, lost, samples[0],
               samples[(int)(got * 0.50)], samples[(int)(got * 0.95) > got - 1 ? got - 1 : (int)(got * 0.95)],
               samples[got - 1], sum / got);
        free(samples);
        unsigned char fin[2] = {0xE0, 0x00};
        send_all(fd, fin, 2);
        close(fd);
        if (confirm) {
            if (mark_confirmed() != 0)
                return 1;
            printf("confirmed: p1 slot marker written\n");
        }
        return 0;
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
    if (confirm) {
        if (mark_confirmed() != 0)
            return 1;
        printf("confirmed: p1 slot marker written\n");
    }
    return 0;
}
