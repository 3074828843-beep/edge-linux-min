/*
 * wb-ota —— A/B 双槽升级客户端
 *
 * 流程（与启动脚本配合）：
 *   1. 由 /proc/cmdline 的 root= 反推当前跑的槽（A 或 B）与另一侧目标分区
 *   2. HTTP 下载 update.img（= 8MB rootfs 镜像 + 64 字节 Ed25519 签名），
 *      边下边写进目标槽，同时算 SHA256；写完 fsync
 *   3. 验签：Ed25519(sha256(镜像)) 用 /etc/ota.pub —— 失败则不改 active，退出非 0
 *   4. 挂 p1 FAT（/mnt/boot）改 bootloader 可见状态：
 *      - 删掉目标槽旧的确认标记 slot_x.ok（新内容必须重新走确认）
 *      - 原地改 U-Boot 环境文件 uboot-env.bin：active=<目标槽>、tries=0，
 *        重算 CRC32，写临时文件→fsync→rename
 *   5. 退出，由调用方 reboot
 *
 * 任何一步失败都不会碰正在运行的槽；目标槽内容作废可被下次升级重写。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ed25519.h"
#include "sha256.h"

#define SIG_LEN       64
#define ENV_FILE_SIZE 8192            /* 必须与 CONFIG_ENV_SIZE / ENVIMAGE_SIZE 一致 */
#define ENV_MOUNT     "/mnt/boot"
#define ENV_PATH      ENV_MOUNT "/uboot-env.bin"
#define ENV_TMP       ENV_MOUNT "/uboot-env.tmp"

/* ---------- 小工具 ---------- */

/* 故障注入测试点（仅测试用）：环境变量 WB_OTA_FAULT 命中该名字时原地挂起，
 * 由测试框架 kill -9 QEMU 来模拟「此刻拔电」。QEMU 侧磁盘用 cache=directsync，
 * 已完成的 flush 真正落盘，未完成的就是真断电后的状态。 */
static void fault_point(const char *name)
{
    const char *f = getenv("WB_OTA_FAULT");
    if (f && strcmp(f, name) == 0) {
        printf("wb-ota: FAULT %s: paused for power-cut injection\n", name);
        fflush(stdout);
        for (;;)
            pause();
    }
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static uint32_t crc32_le(uint32_t crc, const uint8_t *p, size_t n)
{
    uint32_t c = crc ^ 0xffffffffu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return c ^ 0xffffffffu;
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---------- HTTP GET（够用即可：仅 HTTP/1.x + Content-Length） ---------- */

struct url_parts {
    char host[256];
    int  port;
    char path[512];
};

static int parse_url(const char *u, struct url_parts *o)
{
    const char *slash, *colon, *hostend;
    size_t hlen;

    if (strncmp(u, "http://", 7) != 0)
        return -1;
    u += 7;
    slash = strchr(u, '/');
    hostend = slash ? slash : u + strlen(u);
    colon = memchr(u, ':', (size_t)(hostend - u));
    hlen = colon ? (size_t)(colon - u) : (size_t)(hostend - u);
    if (hlen == 0 || hlen >= sizeof(o->host))
        return -1;
    memcpy(o->host, u, hlen);
    o->host[hlen] = '\0';
    o->port = colon ? atoi(colon + 1) : 80;
    snprintf(o->path, sizeof(o->path), "%s", slash ? slash : "/");
    return 0;
}

struct reader {
    int fd;
    uint8_t buf[8192];
    size_t pos, len;
};

static ssize_t rd_fill(struct reader *r)
{
    ssize_t n;
    if (r->pos < r->len)
        return (ssize_t)(r->len - r->pos);
    do {
        n = read(r->fd, r->buf, sizeof(r->buf));
    } while (n < 0 && errno == EINTR);
    if (n <= 0)
        return n;
    r->pos = 0;
    r->len = (size_t)n;
    return n;
}

/* 读一行（含 \n），超长返回 -1 */
static int rd_line(struct reader *r, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        if (r->pos >= r->len) {
            if (rd_fill(r) <= 0)
                return -1;
        }
        char ch = (char)r->buf[r->pos++];
        if (n + 1 >= cap)
            return -1;
        out[n++] = ch;
        if (ch == '\n') {
            out[n] = '\0';
            return (int)n;
        }
    }
}

static int rd_exact(struct reader *r, void *dst, size_t want)
{
    uint8_t *p = dst;
    while (want > 0) {
        if (r->pos >= r->len) {
            if (rd_fill(r) <= 0)
                return -1;
        }
        size_t avail = r->len - r->pos;
        size_t take = avail < want ? avail : want;
        memcpy(p, r->buf + r->pos, take);
        r->pos += take; p += take; want -= take;
    }
    return 0;
}

/* 下载 url 到 outfd 并算 payload 的 SHA256；末尾 64 字节作为签名单独返回。
 * expect_payload 为分区大小（字节），要求 Content-Length == expect_payload + 64。 */
static int http_download(const char *url, int outfd, uint64_t expect_payload,
                         uint8_t digest[32], uint8_t sig[SIG_LEN])
{
    struct url_parts up;
    struct addrinfo hints, *res = NULL;
    char portstr[8], req[800], line[1024];
    int fd = -1, rc = -1;
    struct reader r;
    uint64_t content_len = 0;
    int have_len = 0;

    if (parse_url(url, &up) != 0) {
        fprintf(stderr, "wb-ota: URL 非法（只支持 http://host[:port]/path）\n");
        return -1;
    }
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%d", up.port);
    if (getaddrinfo(up.host, portstr, &hints, &res) != 0 || !res) {
        fprintf(stderr, "wb-ota: 解析 %s 失败\n", up.host);
        return -1;
    }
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
    if (fd < 0) {
        fprintf(stderr, "wb-ota: 连接 %s:%d 失败: %s\n", up.host, up.port, strerror(errno));
        return -1;
    }

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: wb-ota\r\n\r\n",
             up.path, up.host);
    if (send_all(fd, req, strlen(req)) != 0) {
        fprintf(stderr, "wb-ota: 发送请求失败\n");
        goto out;
    }

    r.fd = fd; r.pos = r.len = 0;
    if (rd_line(&r, line, sizeof(line)) < 0 || strncmp(line, "HTTP/1.", 7) != 0) {
        fprintf(stderr, "wb-ota: 响应首行非法\n");
        goto out;
    }
    if (!strstr(line, " 200 ")) {
        fprintf(stderr, "wb-ota: 服务器返回非 200: %s", line);
        goto out;
    }
    for (;;) {
        if (rd_line(&r, line, sizeof(line)) < 0) {
            fprintf(stderr, "wb-ota: 读响应头失败\n");
            goto out;
        }
        if (line[0] == '\r' || line[0] == '\n')
            break;                          /* 头部结束 */
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            content_len = strtoull(line + 15, NULL, 10);
            have_len = 1;
        }
    }
    if (!have_len || content_len != expect_payload + SIG_LEN) {
        fprintf(stderr,
                "wb-ota: 镜像长度不符：服务器 %llu，期望 %llu（分区大小 %llu + 签名 %d）\n",
                (unsigned long long)content_len,
                (unsigned long long)(expect_payload + SIG_LEN),
                (unsigned long long)expect_payload, SIG_LEN);
        goto out;
    }

    /* 写目标分区 + 流式 SHA256（每 4KB 一块，不占内存） */
    sha256_ctx sh;
    sha256_init(&sh);
    uint8_t chunk[4096];
    uint64_t remain = expect_payload;
    uint64_t done = 0;
    int injected_mid = 0;
    while (remain > 0) {
        size_t want = remain < sizeof(chunk) ? (size_t)remain : sizeof(chunk);
        if (rd_exact(&r, chunk, want) != 0) {
            fprintf(stderr, "wb-ota: 下载中断（已收 %llu / %llu 字节）\n",
                    (unsigned long long)done, (unsigned long long)expect_payload);
            goto out;
        }
        sha256_update(&sh, chunk, want);
        if (write_all(outfd, chunk, want) != 0) {
            fprintf(stderr, "wb-ota: 写目标分区失败: %s\n", strerror(errno));
            goto out;
        }
        done += want;
        remain -= want;
        if (done >= (1u << 20) && !injected_mid) {
            injected_mid = 1;
            fault_point("download-mid");
        }
    }
    if (rd_exact(&r, sig, SIG_LEN) != 0) {
        fprintf(stderr, "wb-ota: 缺签名（只收到 %llu 字节）\n", (unsigned long long)done);
        goto out;
    }
    sha256_final(&sh, digest);
    rc = 0;

out:
    close(fd);
    return rc;
}

/* ---------- U-Boot 环境文件编辑 ---------- */

/* 把 rootdev（如 /dev/vda2）同盘的第 1 个分区名拼出来：/dev/vda1 */
static int bootdev_from_root(const char *rootdev, char *out, size_t cap)
{
    size_t n = strlen(rootdev);
    while (n > 0 && rootdev[n - 1] >= '0' && rootdev[n - 1] <= '9')
        n--;
    if (n == 0 || n + 2 > cap)
        return -1;
    memcpy(out, rootdev, n);
    out[n] = '1';
    out[n + 1] = '\0';
    return 0;
}

/* 改写 env 里的 active / tries；重算 CRC；写临时文件 + fsync + rename。
 * 返回 0 成功。失败时原 env 文件保持不动（宁可不切换，也不能写出坏 env）。 */
static int edit_env(const char *rootdev, char new_active)
{
    char bootdev[64];
    uint8_t env[ENV_FILE_SIZE], nb[ENV_FILE_SIZE];
    int fd, rc = -1;
    ssize_t got;
    size_t w;

    if (bootdev_from_root(rootdev, bootdev, sizeof(bootdev)) != 0)
        return -1;

    mkdir("/mnt", 0755);
    mkdir(ENV_MOUNT, 0755);
    if (mount(bootdev, ENV_MOUNT, "vfat", 0, "iocharset=iso8859-1") != 0) {
        fprintf(stderr, "wb-ota: 挂载 %s 到 %s 失败: %s\n", bootdev, ENV_MOUNT, strerror(errno));
        return -1;
    }

    /* 目标槽即将写入新内容：删掉它旧的确认标记，新内容必须重新确认。
     * 时机：在改 env 之前；若此刻掉电，active 仍指向旧槽，无影响。 */
    {
        char mk[64];
        char lower = (new_active >= 'A' && new_active <= 'Z') ? (char)(new_active - 'A' + 'a') : new_active;
        snprintf(mk, sizeof(mk), "%s/slot_%c.ok", ENV_MOUNT, lower);
        if (unlink(mk) == 0)
            printf("wb-ota: removed stale marker slot_%c.ok\n", lower);
    }

    fd = open(ENV_PATH, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "wb-ota: 打开 %s 失败: %s\n", ENV_PATH, strerror(errno));
        goto out_umount;
    }
    got = read(fd, env, sizeof(env));
    close(fd);
    if (got != (ssize_t)sizeof(env)) {
        fprintf(stderr, "wb-ota: %s 大小 %zd != %d\n", ENV_PATH, got, (int)sizeof(env));
        goto out_umount;
    }
    if (crc32_le(0, env + 4, sizeof(env) - 4) != get_le32(env)) {
        fprintf(stderr, "wb-ota: 当前 env CRC 无效，拒绝在其上修改\n");
        goto out_umount;
    }

    /* 重建数据区：保留原有条目及顺序，替换 active= / tries=，缺失则追加 */
    memset(nb, 0, sizeof(nb));
    w = 4;                                  /* 前 4 字节留给 CRC */
    const uint8_t *p = env + 4, *end = env + sizeof(env);
    int seen_active = 0, seen_tries = 0;
    while (p < end && *p) {
        const char *e = (const char *)p;
        size_t elen = strnlen(e, (size_t)(end - p));
        if (elen == 0 || elen >= (size_t)(end - p))
            break;
        if (strncmp(e, "active=", 7) == 0) {
            if (w + 9 > sizeof(nb)) goto out_bad;
            w += (size_t)sprintf((char *)nb + w, "active=%c", new_active) + 1;
            seen_active = 1;
        } else if (strncmp(e, "tries=", 6) == 0) {
            if (w + 8 > sizeof(nb)) goto out_bad;
            w += (size_t)sprintf((char *)nb + w, "tries=0") + 1;
            seen_tries = 1;
        } else {
            if (w + elen + 1 > sizeof(nb)) goto out_bad;
            memcpy(nb + w, p, elen);
            w += elen;
            nb[w++] = '\0';
        }
        p += elen + 1;
    }
    if (!seen_active) {
        if (w + 9 > sizeof(nb)) goto out_bad;
        w += (size_t)sprintf((char *)nb + w, "active=%c", new_active) + 1;
    }
    if (!seen_tries) {
        if (w + 8 > sizeof(nb)) goto out_bad;
        w += (size_t)sprintf((char *)nb + w, "tries=0") + 1;
    }
    if (w + 1 > sizeof(nb)) goto out_bad;
    nb[w++] = '\0';                        /* 结束符（与 mkenvimage 一致：空前缀 + 尾零） */
    /* 剩余区域仿照 mkenvimage 填 0xFF */
    if (w < sizeof(nb))
        memset(nb + w, 0xff, sizeof(nb) - w);
    put_le32(nb, crc32_le(0, nb + 4, sizeof(nb) - 4));

    fd = open(ENV_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "wb-ota: 创建 %s 失败: %s\n", ENV_TMP, strerror(errno));
        goto out_umount;
    }
    if (write_all(fd, nb, sizeof(nb)) != 0 || fsync(fd) != 0) {
        fprintf(stderr, "wb-ota: 写 %s 失败: %s\n", ENV_TMP, strerror(errno));
        close(fd);
        unlink(ENV_TMP);
        goto out_umount;
    }
    close(fd);
    fault_point("env-tmp");
    /* rename 覆盖：要么旧 env 完整可见，要么新 env 完整可见 */
    if (rename(ENV_TMP, ENV_PATH) != 0) {
        fprintf(stderr, "wb-ota: rename %s -> %s 失败: %s\n", ENV_TMP, ENV_PATH, strerror(errno));
        unlink(ENV_TMP);
        goto out_umount;
    }
    {
        int dfd = open(ENV_MOUNT, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            fsync(dfd);
            close(dfd);
        }
    }
    sync();
    fault_point("after-env");
    rc = 0;
    goto out_umount;

out_bad:
    fprintf(stderr, "wb-ota: env 数据区溢出，拒绝写入\n");

out_umount:
    umount(ENV_MOUNT);
    return rc;
}

/* ---------- 入口 ---------- */

static int read_pubkey(const char *path, uint8_t pk[32])
{
    char buf[256];
    int fd = open(path, O_RDONLY);
    ssize_t n;
    if (fd < 0) {
        fprintf(stderr, "wb-ota: 打不开公钥 %s: %s\n", path, strerror(errno));
        return -1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 64) {
        fprintf(stderr, "wb-ota: 公钥文件过短\n");
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        int hi = hexval(buf[i * 2]), lo = hexval(buf[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            fprintf(stderr, "wb-ota: 公钥不是 hex\n");
            return -1;
        }
        pk[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

/* 从 /proc/cmdline 取 root= 的值；返回 0 成功 */
static int root_from_cmdline(char *out, size_t cap)
{
    char cmd[1024];
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n;
    if (fd < 0)
        return -1;
    n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    cmd[n] = '\0';
    char *p = strstr(cmd, "root=");
    if (!p)
        return -1;
    p += 5;
    size_t i = 0;
    while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < cap) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static void usage(void)
{
    fprintf(stderr,
            "用法: wb-ota -u <update.img 的 http URL> [-k /etc/ota.pub]\n"
            "  自动选择当前未运行的槽作为目标，写入并验签（SHA256 + Ed25519），\n"
            "  成功后把 U-Boot env 的 active 指向目标槽并清零 tries，之后 reboot 生效。\n");
}

int main(int argc, char **argv)
{
    const char *url = NULL, *pubpath = "/etc/ota.pub";
    int opt;

    while ((opt = getopt(argc, argv, "u:k:h")) != -1) {
        switch (opt) {
        case 'u': url = optarg; break;
        case 'k': pubpath = optarg; break;
        default: usage(); return 2;
        }
    }
    if (!url) {
        usage();
        return 2;
    }

    uint8_t pk[32];
    if (read_pubkey(pubpath, pk) != 0)
        return 1;

    char rootdev[64];
    if (root_from_cmdline(rootdev, sizeof(rootdev)) != 0) {
        fprintf(stderr, "wb-ota: 读不到 root= 启动参数\n");
        return 1;
    }
    size_t rlen = strlen(rootdev);
    char cur = rlen ? rootdev[rlen - 1] : '\0';
    if (cur != '2' && cur != '3') {
        fprintf(stderr, "wb-ota: 根分区 %s 不是预期的 /dev/vda2|vda3\n", rootdev);
        return 1;
    }
    char active_letter = (cur == '2') ? 'A' : 'B';
    char target_letter = (cur == '2') ? 'B' : 'A';
    char target_n = (cur == '2') ? '3' : '2';
    char targetdev[64];
    snprintf(targetdev, sizeof(targetdev), "%.*s%c", (int)(rlen - 1), rootdev, target_n);

    int tfd = open(targetdev, O_WRONLY);
    if (tfd < 0) {
        fprintf(stderr, "wb-ota: 打不开目标分区 %s: %s\n", targetdev, strerror(errno));
        return 1;
    }
    uint64_t part_size = 0;
    if (ioctl(tfd, BLKGETSIZE64, &part_size) != 0 || part_size < 512 * 1024) {
        fprintf(stderr, "wb-ota: 取 %s 分区大小失败\n", targetdev);
        close(tfd);
        return 1;
    }

    printf("wb-ota: running slot %c (%s) -> target %c (%s, %llu bytes)\n",
           active_letter, rootdev, target_letter, targetdev,
           (unsigned long long)part_size);
    printf("wb-ota: fetching %s\n", url);

    uint8_t digest[32], sig[SIG_LEN];
    int dl = http_download(url, tfd, part_size, digest, sig);
    if (fsync(tfd) != 0 && dl == 0)
        fprintf(stderr, "wb-ota: fsync 目标分区失败: %s\n", strerror(errno));
    close(tfd);
    if (dl != 0) {
        fprintf(stderr, "wb-ota: 下载失败，未切换槽位（active 仍为 %c）\n", active_letter);
        return 1;
    }
    fault_point("after-write");

    if (ed25519_verify(sig, digest, sizeof(digest), pk) != 0) {
        fprintf(stderr, "wb-ota: SHA256+Ed25519 校验失败，未切换槽位（active 仍为 %c）；\n"
                        "        目标槽 %s 内容已作废，重新下发正确镜像即可覆盖\n",
                active_letter, targetdev);
        return 1;
    }
    printf("wb-ota: image verified (sha256 + ed25519 ok), switching env -> active=%c tries=0\n",
           target_letter);

    fault_point("after-verify");
    if (edit_env(rootdev, target_letter) != 0) {
        fprintf(stderr, "wb-ota: 写 U-Boot 环境失败，未切换槽位（active 仍为 %c）\n", active_letter);
        return 1;
    }
    printf("wb-ota: staged slot %c; reboot to boot it (unconfirmed: up to 3 tries before rollback)\n",
           target_letter);
    return 0;
}
