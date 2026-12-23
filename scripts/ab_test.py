#!/usr/bin/env python3
"""A/B 双槽 OTA 测试矩阵（覆盖：正常升级 / 坏镜像拒绝 / 启动失败回滚 / 断电注入）

用法：
  OUT_DIR=~/work/output-ab ./scripts/ab_test.py
  ./scripts/ab_test.py --images ~/work/output-ab/images --only normal

每个场景都在一份全新复制的 sdcard-ab.img 上跑（互不影响），串口日志落在 logs/ab/。
宿主侧自起 mosquitto 与 http.server；客户机通过 QEMU user 网 10.0.2.2 访问。

断电注入的做法：wb-ota 内置 5 个故障注入点（WB_OTA_FAULT 环境变量触发，
到点原地挂起），测试脚本看到串口出现 "FAULT" 后对 QEMU 进程 SIGKILL——
QEMU 磁盘参数是 cache=directsync，已 flush 的写真正落盘，等价于此刻拔电。
"""
from __future__ import annotations

import argparse
import dataclasses
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from qemu_session import QemuSession  # noqa: E402

QemuSession.ECHO = False


class Failed(Exception):
    """场景内某条断言失败：中止本场景，记录后继续下一个场景。"""


@dataclasses.dataclass
class Boot:
    kind: str            # ok / fail（QEMU 因 reset 提前退出）/ timeout
    ms: int | None
    lines: list
    session: object | None


def text_of(lines):
    return "\n".join(l for _, l in lines)


class AbTest:
    def __init__(self, images_dir, http_port=8000, mqtt_port=1883):
        self.images = os.path.abspath(images_dir)
        self.pristine = os.path.join(self.images, "sdcard-ab.img")
        self.uboot = os.path.join(self.images, "u-boot.bin")
        self.rootfs = os.path.join(self.images, "rootfs.ext2")
        for p in (self.pristine, self.uboot, self.rootfs):
            if not os.path.isfile(p):
                raise SystemExit(f"缺少 A/B 构建产物: {p}（先跑 DEFCONFIG=edge_min_aarch64_ab_defconfig ROUND=ab ./scripts/build.sh）")
        self.http_port = http_port
        self.mqtt_port = mqtt_port
        self.work = tempfile.mkdtemp(prefix="ab-test-")
        self.serve = os.path.join(self.work, "serve")
        os.makedirs(self.serve)
        self.logdir = os.path.join(ROOT, "logs", "ab")
        os.makedirs(self.logdir, exist_ok=True)
        self.results = []
        self._logseq = {}
        self.mosq = None
        self.httpsrv = None

    # ---------- 断言 ----------

    def require(self, scen, cond, detail):
        ok = bool(cond)
        print(f"  [{'PASS' if ok else 'FAIL'}] {detail}")
        self.results.append((scen, ok, detail))
        if not ok:
            raise Failed(detail)

    # ---------- 宿主服务与测试素材 ----------

    def _sign(self, rootfs, name, key=None):
        out = os.path.join(self.serve, name)
        env = dict(os.environ)
        env["KEY"] = key or os.path.join(ROOT, "package/wb-ota/keys/ota.key")
        r = subprocess.run(["bash", os.path.join(ROOT, "scripts/ota-sign.sh"), rootfs, out],
                           env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if r.returncode != 0:
            raise SystemExit(f"ota-sign 失败（{name}）：\n{r.stdout}")
        return out

    def _wait_port(self, port, timeout=10.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    return
            except OSError:
                time.sleep(0.1)
        raise SystemExit(f"端口 {port} 未就绪")

    def setup(self):
        ok_img = self._sign(self.rootfs, "update-ok.img")
        # 1) 正确镜像、错误密钥签名
        wrong = os.path.join(self.work, "wrong.key")
        subprocess.run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", wrong],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self._sign(self.rootfs, "update-badsig.img", key=wrong)
        # 2) 正确签名、载荷被改 1 bit（模拟传输损坏/存储位翻转）
        data = bytearray(open(ok_img, "rb").read())
        data[1048576 + 123] ^= 0x01
        open(os.path.join(self.serve, "update-corrupt.img"), "wb").write(bytes(data))
        # 3) 被截断的镜像（Content-Length 不符）
        open(os.path.join(self.serve, "update-trunc.img"), "wb").write(bytes(data[: len(data) - 8192]))
        # 4) 签名正确但根本起不来的槽：8MB 空白 ext4
        empty = os.path.join(self.work, "empty.ext2")
        with open(empty, "wb") as f:
            f.truncate(8 * 1024 * 1024)
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "-F", empty], check=True)
        self._sign(empty, "update-nokernel.img")

        conf = os.path.join(self.work, "mosquitto.conf")
        with open(conf, "w") as f:
            f.write(f"listener {self.mqtt_port} 0.0.0.0\nallow_anonymous true\n")
        self.mosq = subprocess.Popen(["mosquitto", "-c", conf],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.httpsrv = subprocess.Popen(
            [sys.executable, "-m", "http.server", str(self.http_port),
             "--bind", "0.0.0.0", "--directory", self.serve],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self._wait_port(self.mqtt_port)
        self._wait_port(self.http_port)

    def teardown(self):
        for p in (self.mosq, self.httpsrv):
            if p and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
        shutil.rmtree(self.work, ignore_errors=True)

    # ---------- 会话辅助 ----------

    def _save(self, scen, lines):
        n = self._logseq.get(scen, 0) + 1
        self._logseq[scen] = n
        p = os.path.join(self.logdir, f"{scen}-{n}.log")
        with open(p, "w", encoding="utf-8") as f:
            for ms, l in lines:
                f.write(f"{ms:8d} ms | {l}\n")

    def fresh(self, name):
        d = os.path.join(self.work, name)
        os.makedirs(d, exist_ok=True)
        shutil.copyfile(self.pristine, os.path.join(d, "sdcard-ab.img"))
        ub = os.path.join(d, "u-boot.bin")
        if not os.path.lexists(ub):
            os.symlink(self.uboot, ub)
        return d

    def boot(self, imgdir, timeout=45, scen="x"):
        s = QemuSession(imgdir, timeout=timeout, boot="uboot", echo=False)
        s.start()
        try:
            ms, _ = s.wait_login(timeout)
            if ms is None:
                lines = list(s.lines)
                self._save(scen, lines)
                s.close()
                return Boot("timeout", None, lines, None)
            s.login_root(timeout=20)          # 登录 root 并关掉 tty 回显
        except SystemExit:
            lines = list(s.lines)
            self._save(scen, lines)
            s.close()
            return Boot("fail", None, lines, None)
        return Boot("ok", ms, s.lines, s)

    def shutdown(self, r, scen):
        s = r.session
        try:
            s.send("poweroff -f")
            s.wait_for(r"Power down", timeout=15)
        except SystemExit:
            pass
        self._save(scen, s.lines)
        s.close()
        r.session = None

    def guest_confirm(self, r, tag="hi"):
        out, rc = r.session.run_cmd(
            f"wb-report -h 10.0.2.2 -p {self.mqtt_port} -t edge/ab -m {tag} -n 1 -C", timeout=30)
        return rc == 0 and "confirmed:" in out, out

    def guest_ota(self, r, artifact, timeout=90, env_prefix=""):
        cmd = f"wb-ota -u http://10.0.2.2:{self.http_port}/{artifact}"
        if env_prefix:
            cmd = env_prefix + " " + cmd
        return r.session.run_cmd(cmd, timeout=timeout)

    def close_quiet(self, r):
        if r and r.session:
            try:
                r.session.close()
            except Exception:
                pass
            r.session = None

    # ---------- 场景 1：正常升级 ----------

    def scen_normal(self):
        scen = "normal"
        print("\n=== [1] 正常升级：A(确认) → OTA → B → MQTT 确认 → 重启 ===")
        img = self.fresh(scen)
        r = self.boot(img, scen=scen)
        try:
            self.require(scen, r.kind == "ok", "A 槽首次启动到登录")
            self.require(scen, "boot slot A (p2)" in text_of(r.lines), "启动脚本选了 A 槽")
            good, _ = self.guest_confirm(r, "A")
            self.require(scen, good, "A 槽 MQTT 上报成功并写确认标记")
            out, rc = self.guest_ota(r, "update-ok.img")
            self.require(scen, rc == 0 and "image verified" in out, "wb-ota：下载 + SHA256/Ed25519 验签 + 切换 env 成功")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            t = text_of(r.lines)
            self.require(scen, r.kind == "ok", "重启后新槽启动到登录")
            self.require(scen, "boot slot B (p3)" in t, "重启进入 B 槽")
            self.require(scen, "slot B (p3) unconfirmed" in t, "B 槽初始为未确认")
            out, _ = r.session.run_cmd("cat /proc/cmdline")
            self.require(scen, "root=/dev/vda3" in out, "kernel cmdline root=/dev/vda3")
            good, _ = self.guest_confirm(r, "B")
            self.require(scen, good, "B 槽 MQTT 上报成功并写确认标记")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            t = text_of(r.lines)
            self.require(scen, r.kind == "ok", "确认后再重启仍能启动")
            self.require(scen, "slot B (p3) confirmed" in t, "B 槽被识别为已确认")
            self.require(scen, "boot slot B (p3) tries=0" in t, "确认后 tries 清零")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

    # ---------- 场景 2：坏镜像被拒绝 ----------

    def scen_reject(self):
        scen = "reject"
        print("\n=== [2] 坏镜像拒绝：错误签名 / 载荷损坏 / 截断 ===")
        img = self.fresh(scen)
        r = self.boot(img, scen=scen)
        try:
            self.require(scen, r.kind == "ok", "A 槽能启动到登录")
            good, _ = self.guest_confirm(r, "A")
            self.require(scen, good, "先确认 A 槽")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            for art, err in (("update-badsig.img", "校验失败"),
                             ("update-corrupt.img", "校验失败"),
                             ("update-trunc.img", "长度不符")):
                out, rc = self.guest_ota(r, art)
                self.require(scen, rc != 0, f"{art}: wb-ota 返回非 0（rc={rc}）")
                self.require(scen, err in out, f"{art}: 报错含「{err}」" +
                             ("" if err in out else f"（实际输出：{' / '.join(out.strip().splitlines())[:220]}）"))
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            self.require(scen, r.kind == "ok" and "boot slot A (p2)" in text_of(r.lines),
                         "三次坏镜像之后重启仍从 A 槽启动（active 未被污染）")
            out, rc = self.guest_ota(r, "update-ok.img")
            self.require(scen, rc == 0 and "image verified" in out, "之后下发正确镜像升级成功（覆盖被污染的目标槽）")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            self.require(scen, r.kind == "ok" and "boot slot B (p3)" in text_of(r.lines),
                         "恢复后的升级重启进入 B 槽")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

    # ---------- 场景 3：签名合法但起不来 → 3 次后回滚 ----------

    def scen_rollback(self):
        scen = "rollback"
        print("\n=== [3] 启动失败回滚：新槽签名合法但起不来，3 次后回滚旧槽 ===")
        img = self.fresh(scen)
        r = self.boot(img, scen=scen)
        try:
            self.require(scen, r.kind == "ok", "A 槽能启动到登录")
            good, _ = self.guest_confirm(r, "A")
            self.require(scen, good, "先确认 A 槽")
            out, rc = self.guest_ota(r, "update-nokernel.img")
            self.require(scen, rc == 0, "下发「空白 ext4 + 合法签名」镜像：wb-ota 验签通过并切换")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

        for i in (1, 2, 3):
            r = self.boot(img, timeout=25, scen=scen)
            try:
                t = text_of(r.lines)
                self.require(scen, r.kind == "fail", f"第 {i} 次重启：B 槽起不来（U-Boot reset，QEMU 退出）")
                self.require(scen, "boot slot B (p3)" in t, f"第 {i} 次确实尝试 B 槽")
                self.require(scen, f"boot slot B (p3) tries={i}" in t, f"第 {i} 次 tries={i}（失败计数持久化）")
            finally:
                self.close_quiet(r)

        r = self.boot(img, scen=scen)
        try:
            t = text_of(r.lines)
            self.require(scen, r.kind == "ok", "第 4 次重启：回滚到旧槽并启动到登录")
            self.require(scen, "ROLLBACK -> slot A (p2)" in t, "启动脚本执行 ROLLBACK")
            self.require(scen, "boot slot A (p2)" in t, "启动的是旧槽 A")
            out, _ = r.session.run_cmd("cat /proc/cmdline")
            self.require(scen, "root=/dev/vda2" in out, "cmdline root=/dev/vda2")
            self.shutdown(r, scen)
        finally:
            self.close_quiet(r)

    # ---------- 场景 4：断电注入 ----------

    def scen_powercut(self):
        points = [("download-mid", "A"), ("after-write", "A"), ("after-verify", "A"),
                  ("env-tmp", "A"), ("after-env", "B")]
        for point, expect in points:
            scen = f"cut-{point}"
            print(f"\n=== [4] 断电注入：{point} ===")
            img = self.fresh(scen)
            r = self.boot(img, scen=scen)
            try:
                self.require(scen, r.kind == "ok", "A 槽能启动到登录")
                good, _ = self.guest_confirm(r, "pre")
                self.require(scen, good, "先确认 A 槽")
                r.session.send(f"WB_OTA_FAULT={point} wb-ota -u http://10.0.2.2:{self.http_port}/update-ok.img")
                ms, _ = r.session.wait_for(r"FAULT", timeout=60)
                self.require(scen, ms is not None, f"到达注入点 {point}（串口出现 FAULT）")
                # 此刻拔电
                os.kill(r.session.proc.pid, signal.SIGKILL)
                try:
                    r.session.proc.wait(timeout=10)
                except Exception:
                    pass
                self._save(scen, r.session.lines)
                self.close_quiet(r)
            finally:
                self.close_quiet(r)

            r = self.boot(img, timeout=45, scen=scen + "-after")
            try:
                t = text_of(r.lines)
                if expect == "A":
                    self.require(scen, r.kind == "ok", "拔电后重启能到登录")
                    self.require(scen, "boot slot A (p2)" in t, "重启仍从 A 槽启动（active 未变）")
                    self.require(scen, "slot A (p2) confirmed" in t, "A 槽确认标记仍在")
                    out, rc = self.guest_ota(r, "update-ok.img")
                    self.require(scen, rc == 0 and "image verified" in out, "拔电后重新下发正确镜像可成功")
                    self.shutdown(r, scen)
                else:
                    self.require(scen, r.kind == "ok", "env 切换完成后拔电：重启能到登录")
                    self.require(scen, "boot slot B (p3)" in t, "已切到新槽 B（rename 已生效）")
                    self.shutdown(r, scen)
            finally:
                self.close_quiet(r)

    # ---------- 运行 ----------

    def run(self, only=None):
        self.setup()
        try:
            scenes = {"normal": self.scen_normal, "reject": self.scen_reject,
                      "rollback": self.scen_rollback, "powercut": self.scen_powercut}
            for name, fn in scenes.items():
                if only and name not in only:
                    continue
                try:
                    fn()
                except Failed:
                    pass
        finally:
            self.teardown()
        print("\n================ 汇总 ================")
        by = {}
        for scen, ok, _ in self.results:
            base = scen.split("-")[0] if scen.startswith("cut-") else scen
            b = by.setdefault(base, [0, 0])
            b[0 if ok else 1] += 1
        total_fail = sum(1 for _, ok, _ in self.results if not ok)
        for name, fn in (("normal", "正常升级"), ("reject", "坏镜像拒绝"),
                         ("rollback", "启动失败回滚"), ("powercut", "断电注入")):
            if name in by:
                print(f"  {fn:<12} 通过 {by[name][0]:>2} 条, 失败 {by[name][1]:>2} 条")
        print(f"  串口日志: {self.logdir}")
        if total_fail:
            print(f"\n结果：失败 {total_fail} 条")
            return 1
        print(f"\n结果：全部通过（{len(self.results)} 条断言）")
        return 0


def main():
    ap = argparse.ArgumentParser(description="A/B OTA 测试矩阵")
    ap.add_argument("--images", default=os.path.join(os.environ.get("OUT_DIR", os.path.expanduser("~/work/output-ab")), "images"))
    ap.add_argument("--only", action="append", help="只跑指定场景：normal/reject/rollback/powercut（可多次）")
    ap.add_argument("--http-port", type=int, default=8000)
    ap.add_argument("--mqtt-port", type=int, default=1883)
    args = ap.parse_args()
    os.environ.setdefault("OUT_DIR", os.path.dirname(os.path.dirname(os.path.abspath(args.images))))
    t = AbTest(args.images, args.http_port, args.mqtt_port)
    sys.exit(t.run(set(args.only) if args.only else None))


if __name__ == "__main__":
    main()
