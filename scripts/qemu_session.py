#!/usr/bin/env python3
"""与 QEMU 客户机串口交互的最小会话工具。

为什么需要它：`-serial stdio` 配合 `sleep N` 发送命令的写法，在软件模拟（TCG）
下时序完全不可控——慢一点就发早了，字符被 tty 丢掉，测出来的内存或启动时间是错的。
本脚本用 unix socket 作串口后端，可以「等到某行输出出现」再发送，并给每行输出
打上相对启动时刻的毫秒时间戳。

子命令
  boot   启动到登录提示即停止，报告耗时（启动时间测量）
  run    启动、以 root 登录、依次执行命令、收集输出、关机

示例
  python3 scripts/qemu_session.py boot --images output/images --json /tmp/b.json
  python3 scripts/qemu_session.py run  --images output/images \
      --cmd 'free -m' --cmd 'cat /proc/meminfo'
"""

from __future__ import annotations

import argparse
import codecs
import json
import os
import re
import select
import socket
import subprocess
import sys
import tempfile
import time
import shutil

PRINTK_RX = re.compile(r"^\[\s*(\d+\.\d+)\]")


class QemuSession:
    ECHO = True   # 是否把串口输出实时打到 stdout

    def __init__(self, images, mem=128, smp=1, kind="ext4", timeout=90.0,
                 extra_append="", echo=None, boot="kernel"):
        """boot="kernel"：QEMU -kernel 直接引导（v0–v8 旧模式）；
        boot="uboot" ：-bios u-boot.bin 引导，U-Boot 从 sdcard-ab.img 的 A/B 槽里
                       读内核与 rootfs（A/B 分支模式，不再传 -kernel / -append）。"""
        self.images = os.path.abspath(images)
        self.mem = mem
        self.smp = smp
        self.kind = kind
        self.timeout = timeout
        self.extra_append = extra_append
        self.echo = QemuSession.ECHO if echo is None else echo
        self.boot = boot

        self.kernel = os.path.join(self.images, self._kernel_name())
        self.rootfs = os.path.join(self.images, self._rootfs_name(kind))
        self.disk = os.path.join(self.images, "sdcard-ab.img")
        self.uboot = os.path.join(self.images, "u-boot.bin")

        self.accel = self._detect_accel()
        self.proc = None
        self.conn = None
        self.srv = None
        self.sockdir = None
        self.buf = ""
        # 增量解码器：UTF-8 多字节字符可能被串口 split 在两次 read 之间，
        # 每次 recv 单独 decode(errors='replace') 会把这类字符变成 U+FFFD
        self._decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.t0 = 0.0
        self.lines = []          # [(ms, text)]
        self.stderr_path = None

    # ---------- 环境探测 ----------

    @staticmethod
    def _detect_accel():
        """目标架构 aarch64 能否用 KVM：只有 aarch64 宿主才行，x86 宿主永远 TCG。"""
        if os.uname().machine in ("aarch64", "arm64") and os.access("/dev/kvm", os.W_OK):
            return "kvm"
        return "tcg"

    def _rootfs_name(self, kind):
        """三种根文件系统形态，对应不同的 QEMU 挂载方式：
        ext4      块设备，可写，需 root=/dev/vda rw
        squashfs  块设备，只读，需 rootfstype=squashfs；要可写必须再叠一层 overlay
        initramfs 内核加载进内存，不挂块设备，连 root= 都不需要
        """
        if kind == "squashfs":
            return "rootfs.squashfs"
        if kind == "initramfs":
            for name in ("rootfs.cpio.gz", "rootfs.cpio"):
                if os.path.isfile(os.path.join(self.images, name)):
                    return name
            return "rootfs.cpio.gz"
        return "rootfs.ext4"

    def _kernel_name(self):
        """内核镜像可能是 Image 或 Image.gz（BR2_LINUX_KERNEL_IMAGEGZ）。
        QEMU 的 arm64 引导代码能解压 gzip 内核，两种都直接 -kernel 引导。"""
        explicit = os.environ.get("KERNEL_NAME")
        if explicit:
            return explicit
        if os.path.isfile(os.path.join(self.images, "Image.gz")):
            return "Image.gz"
        return "Image"

    @staticmethod
    def _qemu_bin():
        """优先 Buildroot 产出的 host-qemu（版本随项目锁定、自带 ROM），
        其次系统 PATH 里的 qemu-system-aarch64。"""
        explicit = os.environ.get("QEMU_BIN")
        if explicit:
            return explicit
        out_dir = os.environ.get("OUT_DIR")
        if out_dir:
            cand = os.path.join(out_dir, "host", "bin", "qemu-system-aarch64")
            if os.access(cand, os.X_OK):
                return cand
        return "qemu-system-aarch64"

    def command(self, serial_path):
        if self.boot == "uboot":
            # 引导链：QEMU -bios u-boot.bin → U-Boot 读 p1 的 boot.scr 选槽 → booti
            # 槽里的 /boot/Image.gz。磁盘用 virtio-mmio（U-Boot qemu_arm64 只认 mmio），
            # cache=directsync 让 guest 的 flush 真正落到镜像文件——默认 writeback 会把
            # 写留在宿主 page cache，kill -9 QEMU 不等于断电，回滚测试会全假通过。
            cmd = [
                self._qemu_bin(),
                "-M", "virt",
                "-m", f"{self.mem}M",
                "-smp", str(self.smp),
                "-bios", self.uboot,
                "-display", "none",
                "-monitor", "none",
                "-no-reboot",
                "-serial", f"unix:{serial_path}",
                "-drive", f"file={self.disk},format=raw,if=none,id=hd0,cache=directsync",
                "-device", "virtio-blk-device,drive=hd0",
                "-netdev", "user,id=n0",
                "-device", "virtio-net-device,netdev=n0",
            ]
            if self.accel == "kvm":
                cmd += ["-enable-kvm", "-cpu", "host"]
            else:
                cmd += ["-cpu", "cortex-a53"]
            return cmd

        cmd = [
            self._qemu_bin(),
            "-M", "virt",
            "-m", f"{self.mem}M",
            "-smp", str(self.smp),
            "-kernel", self.kernel,
            "-display", "none",
            "-monitor", "none",
            "-no-reboot",
            "-serial", f"unix:{serial_path}",
        ]
        if self.accel == "kvm":
            cmd += ["-enable-kvm", "-cpu", "host"]
        else:
            cmd += ["-cpu", "cortex-a53"]

        append = "console=ttyAMA0 printk.time=1"
        if self.kind == "ext4":
            cmd += ["-drive", f"file={self.rootfs},format=raw,if=virtio"]
            append = "root=/dev/vda rw " + append
        elif self.kind == "squashfs":
            # 只读根：squashfs 不支持原地写，rw 挂载会直接失败
            cmd += ["-drive", f"file={self.rootfs},format=raw,if=virtio"]
            append = "root=/dev/vda ro rootfstype=squashfs " + append
        else:
            cmd += ["-initrd", self.rootfs]
        if self.extra_append:
            append += " " + self.extra_append
        cmd += ["-append", append]
        return cmd

    # ---------- 生命周期 ----------

    def start(self):
        if self.boot == "uboot":
            for path, what in ((self.uboot, "U-Boot u-boot.bin"), (self.disk, "A/B 整盘 sdcard-ab.img")):
                if not os.path.isfile(path):
                    raise SystemExit(f"找不到{what}: {path}（先运行 DEFCONFIG=edge_min_aarch64_ab_defconfig ./scripts/build.sh）")
        else:
            for path, what in ((self.kernel, "内核 Image"), (self.rootfs, f"根文件系统 {self.kind}")):
                if not os.path.isfile(path):
                    raise SystemExit(f"找不到{what}: {path}（先运行 ./scripts/build.sh）")

        self.sockdir = tempfile.mkdtemp(prefix="qemu-serial-")
        sockpath = os.path.join(self.sockdir, "s")
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(sockpath)          # unix socket 路径上限 108 字符，故用 /tmp 短路径
        self.srv.listen(1)
        self.srv.settimeout(self.timeout)

        self.stderr_path = os.path.join(self.sockdir, "qemu.stderr")
        errf = open(self.stderr_path, "wb")
        self.t0 = time.monotonic()
        self.proc = subprocess.Popen(
            self.command(sockpath), stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=errf)
        try:
            self.conn, _ = self.srv.accept()
        except socket.timeout:
            self._dump_stderr()
            raise SystemExit("QEMU 未在超时内连接串口 socket，检查 QEMU 是否可用")
        self.conn.setblocking(False)
        return self

    def close(self):
        for obj, meth in ((self.conn, "close"), (self.srv, "close")):
            try:
                getattr(obj, meth)()
            except Exception:
                pass
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.sockdir:
            shutil.rmtree(self.sockdir, ignore_errors=True)

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.close()
        return False

    def _dump_stderr(self):
        try:
            with open(self.stderr_path, "r", errors="replace") as f:
                tail = f.read()[-2000:]
            if tail.strip():
                print("--- QEMU stderr ---\n" + tail, file=sys.stderr)
        except OSError:
            pass

    # ---------- IO ----------

    def _elapsed_ms(self):
        return int((time.monotonic() - self.t0) * 1000)

    def _pump(self, deadline):
        """读一次可用数据，返回本次新产生的完整行 [(ms, text)]。"""
        remain = max(0.0, deadline - time.monotonic())
        try:
            ready, _, _ = select.select([self.conn], [], [], min(remain, 0.02))
        except (OSError, ValueError):
            return []
        if not ready:
            return []
        try:
            data = self.conn.recv(65536)
        except (BlockingIOError, InterruptedError):
            return []
        except OSError:
            return []
        if not data:
            return []

        self.buf += self._decoder.decode(data)
        fresh = []
        while True:
            idx = self.buf.find("\n")
            if idx < 0:
                break
            line = self.buf[:idx].rstrip("\r")
            self.buf = self.buf[idx + 1:]
            ms = self._elapsed_ms()
            fresh.append((ms, line))
        self.lines.extend(fresh)
        return fresh

    def wait_for(self, pattern, timeout=None):
        """等到输出中出现 pattern。返回 (ms, 匹配到的行)；超时返回 (None, None)。

        注意尾部缓冲：串口登录提示形如 "buildroot login: "，后面没有换行，
        只按「完整行」匹配会永远等不到。所以每轮还要检查未成行的残留缓冲。
        """
        rx = re.compile(pattern)
        deadline = time.monotonic() + (timeout if timeout is not None else self.timeout)
        while time.monotonic() < deadline:
            fresh = self._pump(deadline)
            for ms, line in fresh:
                if self.echo:
                    print(f"{ms:8d} ms | {line}")
                if rx.search(line):
                    return ms, line
            if self.buf and rx.search(self.buf):
                ms = self._elapsed_ms()
                if self.echo:
                    print(f"{ms:8d} ms | {self.buf}")
                return ms, self.buf
            if self.proc.poll() is not None:
                # 进程已退出，把残留读干净
                for ms, line in self._pump(time.monotonic() + 0.2):
                    if self.echo:
                        print(f"{ms:8d} ms | {line}")
                self._dump_stderr()
                raise SystemExit(f"QEMU 提前退出（返回码 {self.proc.returncode}）")
        return None, None

    def send(self, text):
        if not text.endswith("\n"):
            text += "\n"
        self.conn.sendall(text.encode())

    def text(self):
        return "\n".join(line for _, line in self.lines)

    def kernel_last_ts_ms(self):
        """取内核 printk 的最后一个时间戳（毫秒）。内核日志停止打印的时刻≈用户态接管。"""
        last = None
        for _, line in self.lines:
            m = PRINTK_RX.match(line)
            if m:
                last = float(m.group(1))
        return int(last * 1000) if last is not None else None

    # ---------- 语义动作 ----------

    def wait_login(self, timeout=None):
        return self.wait_for(r"login:", timeout)

    def login_root(self, timeout=30.0):
        self.send("root")
        ms, line = self.wait_for(r"(Password:|# )", timeout)
        if ms is None:
            raise SystemExit("登录失败：既未出现密码提示，也未出现 shell 提示符")
        if "Password:" in line:
            self.send("")
            self.wait_for(r"# ", timeout)
        # 关掉 tty 回显：否则我们发送的命令行本身会混进采集结果，
        # 后续按标记解析时容易把回显当成输出。顺带验证 shell 真的能执行命令。
        self.send("stty -echo 2>/dev/null; echo __WB_SHELL_OK__")
        ms, _ = self.wait_for("__WB_SHELL_OK__", timeout)
        if ms is None:
            raise SystemExit("shell 无响应（登录成功但执行不了命令）")
        return True

    def run_cmd(self, cmd, timeout=30.0):
        """在客户机 shell 中执行命令，返回 (输出文本, 返回码)。"""
        begin, end = "__WB_B__", "__WB_E__"
        self.send(f"echo {begin}; {cmd}; echo {end}$?")
        ms, _ = self.wait_for(begin, timeout)
        if ms is None:
            raise SystemExit(f"命令无响应: {cmd}")
        deadline = time.monotonic() + timeout
        captured, rc = [], None
        while time.monotonic() < deadline:
            fresh = self._pump(deadline)
            for _, line in fresh:
                if self.echo:
                    print(f"          | {line}")
                m = re.match(rf"^{end}(\d+)$", line)
                if m:
                    rc = int(m.group(1))
                    break
                captured.append(line)
            if rc is not None:
                break
        if rc is None:
            raise SystemExit(f"命令未结束: {cmd}")
        return "\n".join(captured).strip("\n"), rc

    # ---------- 输出 ----------

    def save_log(self, path):
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            for ms, line in self.lines:
                f.write(f"{ms:8d} ms | {line}\n")
        return path


def cmd_boot(args):
    with QemuSession(args.images, args.mem, args.smp, args.kind,
                     args.timeout, args.append, boot=args.boot) as s:
        ms, line = s.wait_login()
        if ms is None:
            s.save_log(args.log)
            raise SystemExit(f"超时 {args.timeout}s 未见登录提示；日志已存 {args.log}")
        total = ms
        kernel_ms = s.kernel_last_ts_ms()
        s.save_log(args.log)

    result = {
        "mode": "boot",
        "boot": args.boot,
        "accel": s.accel,
        "mem_mb": args.mem,
        "smp": args.smp,
        "rootfs_kind": args.kind,
        "total_ms": total,
        "kernel_ms": kernel_ms,
        "userspace_ms": (total - kernel_ms) if kernel_ms is not None else None,
        "matched": line.strip(),
        "log": os.path.abspath(args.log),
    }
    return result


def cmd_run(args):
    results = []
    with QemuSession(args.images, args.mem, args.smp, args.kind,
                     args.timeout, args.append, boot=args.boot) as s:
        ms, _ = s.wait_login()
        if ms is None:
            s.save_log(args.log)
            raise SystemExit(f"超时 {args.timeout}s 未见登录提示；日志已存 {args.log}")
        boot_ms = ms
        s.login_root()
        for cmd in args.cmd:
            out, rc = s.run_cmd(cmd)
            results.append({"cmd": cmd, "rc": rc, "output": out})
        try:
            s.send("poweroff -f")
            s.wait_for(r"reboot: Power down|Power down", timeout=15)
        except SystemExit:
            pass
        s.save_log(args.log)

    return {
        "mode": "run",
        "boot": args.boot,
        "accel": s.accel,
        "mem_mb": args.mem,
        "smp": args.smp,
        "rootfs_kind": args.kind,
        "boot_ms": boot_ms,
        "results": results,
        "log": os.path.abspath(args.log),
    }


def main():
    ap = argparse.ArgumentParser(description="QEMU 串口会话工具（测量用）")
    ap.add_argument("mode", choices=["boot", "run"])
    ap.add_argument("--images", default="output/images", help="镜像目录")
    ap.add_argument("--mem", type=int, default=128, help="客户机内存 MB")
    ap.add_argument("--smp", type=int, default=1)
    ap.add_argument("--kind", choices=["ext4", "squashfs", "initramfs"], default="ext4")
    ap.add_argument("--boot", choices=["kernel", "uboot"], default="kernel",
                    help="kernel=QEMU 直接 -kernel；uboot=-bios u-boot.bin 走 A/B 槽")
    ap.add_argument("--timeout", type=float, default=90.0, help="单次等待上限（秒）")
    ap.add_argument("--append", default="", help="追加内核命令行")
    ap.add_argument("--cmd", action="append", default=[], help="run 模式下要执行的命令，可多次")
    ap.add_argument("--log", default="logs/serial.log", help="串口日志输出路径")
    ap.add_argument("--json", default="", help="结构化结果输出路径")
    ap.add_argument("--quiet", action="store_true", help="不回显串口输出")
    args = ap.parse_args()

    if args.mode == "run" and not args.cmd:
        ap.error("run 模式至少需要一个 --cmd")

    QemuSession.ECHO = not args.quiet

    try:
        result = cmd_boot(args) if args.mode == "boot" else cmd_run(args)
    except SystemExit:
        raise
    except KeyboardInterrupt:
        raise SystemExit("中断")

    if args.json:
        os.makedirs(os.path.dirname(os.path.abspath(args.json)), exist_ok=True)
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(result, f, ensure_ascii=False, indent=2)

    if args.mode == "boot":
        print(f"\n启动到登录提示: {result['total_ms']} ms"
              f"（加速方式 {result['accel']}，内核 {result['kernel_ms']} ms）")
    else:
        print("\n=== 命令结果 ===")
        for r in result["results"]:
            print(f"$ {r['cmd']}   [rc={r['rc']}]")
            print(r["output"])
            print()


if __name__ == "__main__":
    main()
