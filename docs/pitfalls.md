# 踩坑记录

> 格式：现象 → 排查过程 → 根因 → 解决 → 教训。
> 「教训」那一栏是给面试准备的：被问「最大的坑是什么、怎么定位的」，答案直接从这里取。
> 同步在 GitHub Issues 建条目，本文件只留结论。

---

## 1. x86 宿主上 ARM64 客户机没有硬件加速

**现象**：`env_check.sh` 显示加速方式为 `tcg`。预期中的 5 秒启动，在软件模拟下可能明显更慢。

**排查**：`uname -m` 是 x86_64，`/dev/kvm` 即使存在也只能加速同架构客户机。

**根因**：KVM 是硬件虚拟化，虚拟机的指令集必须与宿主一致；跨架构只能靠 QEMU 的 TCG 动态翻译，逐条指令翻译执行。

**解决**：接受这一事实，把它写进测量口径：绝对值不可与实板比较，只做同机相对对比；第 3 周用 x86_64 + KVM 做对照，估算减速倍数。

**教训**：「在模拟器上测启动时间」这个说法本身不严谨，必须同时交代是否硬件加速，否则数字没有意义。

---

## 2. WorkBuddy 的命令安全策略拉黑了 wsl.exe

**现象**：调用 `wsl --status` 返回 `PROGRAM BLOCKED BY SECURITY POLICY`。

**根因**：安全中心 → 命令安全 → 程序黑名单里含 `wsl.exe`，沙箱内不允许启动。

**解决**：在安全中心移除该条目后重启会话；或在用户自己的终端里执行 WSL 相关命令，把输出贴回。

**教训**：工具链的第一道障碍往往不是技术问题而是权限策略。先跑环境自检，比先写代码省时间。

---

## 3. Windows 上编辑的 shell 脚本带 CRLF，在 Linux 里无法执行

**现象**：`./scripts/build.sh: /usr/bin/env: 'bash\r': No such file or directory`。

**根因**：Windows 端编辑器保存为 CRLF，Linux 把 `\r` 当作解释器名字的一部分。

**解决**：仓库根 `.gitattributes` 已强制 `* text=auto eol=lf` 和 `*.sh text eol=lf`。已污染的文件用 `sed -i 's/\r$//' 文件` 修复。

**教训**：跨系统项目应在第一次提交前就固定行尾，而不是出问题后逐个修。

---

## 4. 裸 rootfs 里没有 CA 证书，换 https 镜像源必然失败

**现象**：导入 Ubuntu base rootfs 后改软件源为 `https://mirrors.tuna.tsinghua.edu.cn/ubuntu`，`apt update` 报 `Certificate verification failed: The certificate is NOT trusted`，随后所有包 `no installation candidate`。

**根因**：base rootfs 为极致精简，不含 `ca-certificates`；而装 `ca-certificates` 又需要先能访问仓库。典型的先有鸡还是先有蛋。

**解决**：先用 `http` 源 `apt update && apt install ca-certificates`，再切回 `https`。apt 的包完整性由 GPG 签名校验，不依赖 TLS，http 源在签名层面等价安全。

**教训**：拿到最小系统第一件事是确认包管理器自身能用，再谈装别的。顺序错了会像「网络坏了」一样误导排查方向。

---

## 5. Git Bash 会把 `/mnt/c/...` 改写成 Windows 路径

**现象**：在 Git Bash 里执行 `wsl.exe -- bash /mnt/c/xxx/script.sh`，WSL 报 `No such file or directory`，路径里混进了 `C:/Users/.../PortableGit/mnt/c/...`。

**根因**：MSYS2 的路径自动转换把看起来像 Unix 的绝对路径映射到了 Git 安装目录下。

**解决**：执行前 `export MSYS_NO_PATHCONV=1`，或把路径写成 `//mnt/c/...`。

**教训**：跨 Windows/Linux 边界的命令行工具，路径是第一号不兼容源。

---

## 6. Buildroot 增量构建不会删掉上一轮装进 target/ 的文件，测量会被污染

**现象**：关掉 `CONFIG_MODULES` 后内核确实重编了（Image 12 926 → 12 542 KB），但 `rootfs.tar` 里的 `lib/modules/*` 元数据一个不少，文件数仍是 405。手工 `rm -rf output/target/lib/modules` 再生成 rootfs 才变成 377。

**根因**：`output/target/` 是所有包安装结果的合并目录。某个包在新配置下不再安装某些文件时，Buildroot 没有机制去删旧的——它是「叠加」而不是「同步」。做 A/B 回退时更严重：回退配置后，上一轮装的文件仍在，测出来的是「两轮并集」。

**解决**：每轮裁剪用**独立的输出目录**（`OUT_DIR=~/work/output-v1`、`output-v2`……），每次都是干净构建。代价是每轮多 15 分钟和一倍磁盘（约 14 GB），换来的是测量可信、产物可并存、随时可重测。

**教训**：「我以为改了配置」和「系统里确实是新配置」是两件事。任何对比实验前先确认被测量对象真的换掉了——`grep` 内核 `.config`、`tar -tf` 数文件，都是 10 秒能做完的验证，比事后返工便宜得多。

---

## 7. 原目录回退做对照实验，结果不可信

**现象**：为验证「v1 是否让启动变快」，把内核片段清空重建（阶段 A）再恢复重建（阶段 B），阶段 B 的 rootfs 又变回 4 680 KB / 405 文件，与阶段 A 完全相同。

**根因**：同坑 6，加上依赖 stamp 的时序问题——同一目录内来回切换配置，很难保证每次都是干净的完整构建。

**解决**：对照实验必须用两套独立的干净构建产物（不同 `OUT_DIR`），各自测完再比较。

**教训**：对照实验的可靠性取决于「除自变量外其他条件完全一致」。在同一个构建目录里来回切换，其他条件根本不一致。

---

## 8. 砍掉 busybox applet 后，旧的符号链接原地不动

**现象**：把 busybox 从 565 个符号裁到 317 个后，二进制从 798 KB 降到 426 KB，但 `target/bin`、`sbin` 里仍然有 278 个指向 busybox 的软链，`rootfs.tar` 的条目数一个没少（377）。在系统里敲 `vi` 报 `vi: applet not found`——链接还在，功能没了。

**根因**：同坑 6。符号链接是上一次安装时创建的独立文件，busybox 重装不会去删「这次没有的 applet」对应的链接。

**解决**：正式取证一律用干净构建（`ROUND=v2 ./scripts/build.sh`），它在空目录里重新安装，链接与 applet 表天然一致。草稿目录只用来快速验证「会不会崩」，不能用它的文件数当指标。

**教训**：这次是同一个坑的第二次出现，只是换了个包。这类问题值得写进检查清单：**任何「删了某个东西」的改动，都要问一句「还有谁引用它、引用物谁负责删」。**

---

## 9. 判断伸缩时，符号链接会骗人

**现象**：草稿目录里 `ls /bin | wc -l` 仍是 75，看起来「没删掉任何命令」。

**根因**：文件数统计不区分「有效链接」和「指向已不存在 applet 的链接」。symlink 本身占几十字节，所以体积降了、命令数却没变。

**解决**：验证裁剪是否生效，要用**行为**证明，不是数文件：

```bash
vi --help      # 期望 "vi: applet not found"
tar            # 期望 "tar: applet not found"
free -m        # 期望正常输出 ← 这个才说明保留的还有效
```

**教训**：「数量没变」不等于「没生效」，「数量变了」也不等于「功能还在」。两侧都要用可执行的行为验证。
