# 裁剪决策表

> **这是本项目的作品本体，不是镜像。**
> 镜像谁都能下一个，但「哪一项为什么砍、砍了省多少、砍完坏了什么」只有做过的人知道。
> 面试官问的每一个「为什么」都应该能在这里直接查到答案。

## 填写规则

1. **一次只改一类**。同时改包、内核、init，省下来的量无法归因，等于白测。
2. **每行必须有验证**。砍完要能给出「功能还在」或「功能确实不需要」的证据，不能只写「应该没影响」。
3. **体积数据从同一条命令取**：`stat -c %s output/images/rootfs.ext4`（或 `rootfs.cpio`）。不要用 `du -sh`（块对齐会让小差异归零）。
4. **省的量写绝对值（KB）和相对值（%）**，不要只写「明显变小」。
5. **被否决的裁剪也要记**（见第二节）。这比记录成功的裁剪更能体现判断力——面试官会问「你为什么没砍 XXX」。
6. 每行对应一次提交，`提交` 列写短哈希，能相互印证。
7. **区分「优化」和「配置修正」**。把 `BR2_TARGET_ROOTFS_EXT2_SIZE` 从 60M 改成 8M，省下 52MB 是账面幻觉——那 52MB 本来就是空洞。这类改动单独归到第二节，不许混进优化收益里算百分比。
8. 体积主指标用 **rootfs 内容（tar 未压缩）+ 文件数**，不用 ext4 镜像大小。

## 一、已执行的裁剪
### 第 1 轮：包裁剪（BusyBox applet）

通过 `BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES` 叠加 `board/qemu-aarch64/busybox/v2-no-unused-applets.config`，分 8 组关闭约 120 个配置项。

| # | 改动 | 具体配置项 | Image KB | 内容 KB | 变化 | 条目 | 生效 applet | 影响的功能 | 为什么可以砍 | 验证 | 提交 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1.1 | BusyBox 去掉 8 组无关 applet | 压缩归档 / 文件系统制作 / 控制台键盘 / 编辑器调试 / 网络客户端 / 用户管理 / 数学编码 / 硬件总线 | 12 542（不变） | 3 644 → 3 272 | −372 KB（−10.2%） | 377 → 222 | 278 → 123 | `vi` `tar` `wget` `telnet` `nslookup` `i2c*` `passwd` `su` `bc` `sha*sum` 等 155 个命令 | 设备只做「联网 + MQTT 上报」；这些是开发期工具，或依赖本设备不存在的硬件（I2C/PCI/USB） | `vi`/`tar` 报 `applet not found`；`udhcpc` 拿到 10.0.2.15；`free`/`ps`/`df`/`uname` 正常 | — |

**本轮结论**

1. **收益 100% 来自单个二进制**。内容合计降 372 KB，BusyBox 自身从 798 KB 降到 426 KB（−47%），两个数字完全相等。其余变化都是条目数。
2. **条目 377 → 222 看着吓人，实际几乎不省空间**。减少的 155 个条目全是 applet 软链，每个几十字节。条目数真正的意义是**攻击面与维护面**（少 155 个可执行入口），不是体积。报告里要把这两个概念分开说，否则会被问穿。
3. **保留清单是显式的**。片段文件开头写明了「故意保留」的名单和理由（init/mdev/udhcpc/README 自证命令/init 脚本框架），任何人想删清单里的东西，必须先读到那段说明。

**代价**：设备内没有编辑器、没有解压工具、没有网络下载工具、没有调试器。现场排障只能靠串口日志 + 从宿主侧介入。对「镜像固化、无人值守」的场景成立；对需要现场登录改配置的场景不成立。

**未做但可做的下一步**：`FEATURE_*` 选项精简（如 `FEATURE_LS_COLOR`、`FEATURE_FIND_EXEC`、`FEATURE_TAR_*` 已随 applet 消失，但保留的 applet 仍带着一堆可选特性）。预计再省 50–80 KB，收益递减，留到有余力时做。

### 第 1 轮之二：C 库替换（glibc → musl）

一行配置 `BR2_TOOLCHAIN_BUILDROOT_MUSL=y`，代价是整条工具链重编（本轮干净构建 21 分钟）。

| 项 | v2（glibc） | v3（musl） | 变化 |
| --- | --- | --- | --- |
| 内容合计 | 3 272 KB | **1 322 KB** | −1 950 KB（−59.6%） |
| 条目 | 222 | 211 | −11 |
| libc 相关文件合计 | 2 768 KB | 865 KB | −1 903 KB |
| Image | 12 542 KB | 12 542 KB | 0（与内核无关） |
| 启动中位数 | 1 337 ms（1 328 / 1 346） | 1 216 ms（1 216 / 1 216） | −121 ms（−9.1%） |
| 常驻内存 | 13.9 MB | 12.9 MB | −1.0 MB |

**libc 那一堆到底省在哪：**

| 文件 | glibc | musl |
| --- | --- | --- |
| `libc.so` | 1 576 KB（`libc.so.6`） | **714 KB** |
| `libm.so` | 577 KB | 无（数学函数在 libc 内） |
| `libmvec.so` | 201 KB | 无（向量数学库是 glibc 特有） |
| `ld-linux-aarch64.so.1` | 197 KB 独立文件 | **0 字节软链**，加载器就是 `libc.so` 本身 |
| `libresolv.so` | 54 KB | 无（DNS 解析在 libc 内） |
| `libatomic` + `libgcc_s` | 163 KB | 151 KB |

三个关键点：

1. **省的最大一块不是「libc 更小」，而是「文件更少」**。glibc 把数学库、向量数学库、DNS 解析、动态加载器拆成独立 `.so`，musl 全部并进 `libc.so`。做体积预算时，**库的拆分粒度比库的实现更影响镜像大小**。
2. **启动快了 121 ms，原因可解释**：动态加载器少映射 4 个 `.so`、少做一批重定位。这不是玄学，是 `ldd` 数量的直接后果。
3. **这一轮改变了项目的主战场**。内容降到 1 322 KB 后，Image（12 542 KB）占了 flash 总量（内容 + Image ≈ 13.9 MB）的 **90%**。再往下抠 rootfs 收益已经很小，**下一步必须转向内核配置**。

**代价**：musl 不追求 glibc 的行为兼容——NSS（`/etc/nsswitch.conf` 那套）、`iconv` 字符集转换、部分 locale 行为、`malloc` 性能特征都不同。本项目只有 busybox + 一个上报程序，不受影响；但换成依赖第三方闭源 `.so` 的系统就必须谨慎，那些库通常只按 glibc 编译。

### 第 2 轮：内核裁剪

改动全部通过 `BR2_LINUX_KERNEL_CONFIG_FRAGMENT_FILES` 叠加，不修改上游 `board/qemu/aarch64-virt/linux.config`。

| # | 改动 | 具体配置项 | Image KB | 变化 | rootfs KB | 变化 | 文件数 | 影响的功能 | 为什么可以砍 | 验证 | 提交 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 2.1 | 去掉网桥集群 + EFI 变量文件系统 | `# CONFIG_BRIDGE is not set`<br>`# CONFIG_EFIVAR_FS is not set` | 12 926 → 12 926 | 0 | 4 690 → 4 320 | −370 KB (−7.9%) | 405 → 393 | 二层网桥转发、EFI 变量读写 | 单网口采集终端不做二层转发；QEMU virt 走设备树启动，无 UEFI 固件 | `.ko` 归零；能启动；`net/802/Makefile` 确认 psnap 随 LLC 一起消失 | — |
| 2.2 | 关闭整个模块机制 | `# CONFIG_MODULES is not set` | 12 926 → 12 542 | −384 KB (−3.0%) | 4 320 → 4 230 | −90 KB | 393 → 377 | 运行时加载驱动、`modprobe`/`insmod` | 固定功能设备，硬件不变；且 2.1 后已无任何 `.ko`，机制纯属开销 | 能启动；`ls /lib/modules` 为空 | — |

**这一轮的三个判断，比数字本身值钱：**

1. **先查依赖，再动手**。上游 `linux.config` 只写了 `BRIDGE=m`，实际产出 5 个 `.ko`。查 `net/bridge/Kconfig` 发现它 `select LLC, select STP`，再查 `net/802/Makefile` 发现 `psnap.o` 挂在 `CONFIG_LLC` 下——关一个 `BRIDGE` 带走四个文件。不查这一步，会误以为是「五个独立选项」。
2. **顺序决定成败**。如果先关 `CONFIG_MODULES` 再关 `BRIDGE`，kconfig 会把 `=m` 的 `BRIDGE` 钳成 `=y` 编进 Image——rootfs 省下的 370 KB 被搬进 Image，净收益接近零，还白丢动态加载能力。必须先清 `=m` 符号，再关机制。
3. **收益要算净额**。2.2 的 −384 KB 来自 Image（模块加载器 + 符号导出），不是 rootfs。本轮净收益：Image −384 KB、rootfs −460 KB、文件 −28。

**启动时间：没有可测变化，不予归因。**

| 项 | v0（干净构建） | v1 | 差 |
| --- | --- | --- | --- |
| 启动中位数 | 1 257 ms（1 253 / 1 261 两次） | 1 233 ms（1 240 / 1 226 两次） | −24 ms |
| 样本区间 | 1 223–1 340 ms | 1 202–1 281 ms | 重叠 |
| 内存 used | 14.1 / 14.2 MB | 14.2 / 14.4 MB | 无显著差异 |

两次测量交换顺序各测一遍（v0→v1→v1→v0），差异 24 ms 远小于样本极差（117 ms），不构成证据。

> **反例记录**：中途曾在原构建目录做「清空片段再恢复」的回退实验，得到 v1 启动 1 157 ms、比基线快 134 ms。事后证明是两件事叠加的假象——① 基线是 20 分钟前测的，宿主状态不同；② 原目录回退导致 rootfs 被上一轮残留污染（见 pitfalls 第 6、7 条）。**这两个教训比这一轮省下的 460 KB 更有价值。**

**代价**：关掉 `CONFIG_MODULES` 后，任何新硬件都需要重新编译内核，无法在运行时 `modprobe`。对通用开发板不可接受；只在「硬件固定、镜像固化」的量产设备上成立。

### 第 2 轮之二：内核子系统裁剪（v4）

上游 `linux.config` 只有 76 行，其余全是 Kconfig 默认值，结果是 1121 个 `=y` 符号、Image 12.5 MB，里面装着大量 x86/通用架构的遗留。

分成两个片段：`v4-hardware.config`（QEMU virt 上不存在的硬件）、`v4b-software.config`（业务用不到的软件框架）。

| 波次 | 砍掉的类 | Image | 变化 |
| --- | --- | --- | --- |
| v3 起点 | — | 12 542 KB | — |
| v4a 硬件 | ACPI / SCSI / ATA / USB / I2C / 输入 / HID / DRM / 温控 / hwmon | 10 558 KB | −1 984 KB |
| v4b 软件 | VT（连带 INPUT/SERIO）、CGROUPS、命名空间、SUSPEND/PM、PERF/KPROFILING/TASKSTATS/SECCOMP、SYSVIPC、THP、SWAP、COMPAT、VEXPRESS、SMMU、MAILBOX、TPM、FW_CFG、VSOCKETS、NET_SCHED、DUMMY/MACVLAN、FUSE/VIRTIO_FS、AIO/COREDUMP | **8 480 KB** | 再 −2 078 KB |

**合计 Image 12 542 → 8 480 KB（−32.4%），flash 总量（Image + rootfs 内容）13 865 → 9 803 KB（−29.3%）。**

**三个关键判断：**

1. **`CONFIG_PCI` 关不掉，而且不该硬关**。查 `/proc/interrupts` 发现 virtio 挂在 PCIe 上（`GICv2m-PCI-MSIX-0000:00:02.0`），`CONFIG_PCI=n` 会让磁盘和网卡一起消失。要关必须改 QEMU 命令行改用 virtio-mmio 设备，代价是启动命令不再通用。**结论：为省几百 KB 破坏通用启动方式，不值得。**
2. **`CONFIG_INPUT` 关不掉是因为 `VT` 在 `select` 它**。而 `VT` 的提示符被 `if EXPERT` 挡住，所以关闭顺序是：先 `CONFIG_EXPERT=y`，再 `# CONFIG_VT is not set`。串口控制台属于 TTY 不属于 VT，登录不受影响（已启动验证）。**这条再次印证 v1 的教训：先看依赖图，再动手。**
3. **不要用 `make localmodconfig` 这类自动工具**。它靠在运行系统里 `lsmod` 推断需求，QEMU 环境既无模块也无真实硬件枚举，自动生成会把 virtio 一起砍掉 → 直接 Kernel panic。固定功能设备的裁剪只能按「这台机器有什么」逐类判断。

**没达到原定 ≤6 500 KB 的原因**：剩下的是内核核心——内存管理、调度器、TCP/IP 栈、ext4、以及关不掉的 PCI/virtio。继续砍只能动 `KALLSYMS`（会让 oops 无法解析，排障成本上升，不划算）或 `SMP`（放弃多核，与后续压测冲突）。**收益已进入递减区，转压缩。**

### 第 2 轮之三：内核镜像压缩（v5）

| 项 | v4（未压缩 Image） | v5（Image.gz） | 变化 |
| --- | --- | --- | --- |
| 内核镜像 | 8 480 KB | **3 642 KB** | −4 838 KB（−57%） |
| rootfs 内容 | 1 322 KB | 1 322 KB | 0 |
| flash 总量 | 9 803 KB | **4 964 KB** | −49.4% |
| 启动中位数 | 1 119 / 1 104 ms | 1 118 / 1 167 ms | 无可测差异 |

**必须写进报告的限定**：QEMU 下压缩内核不增加启动时间，是因为 **QEMU 的 `-kernel` 加载器在宿主侧用原生代码解压**，客户机里根本没有解压动作。实板上由 bootloader 或内核自解压，这段代价才会出现，且与解压算法、flash 读取速度相关。**所以这个实验只能证明体积收益，不能证明「压缩不影响启动」——后者必须在实板或带自解压的引导流程里测。**

用 `BR2_LINUX_KERNEL_IMAGEGZ=y`（Buildroot 原生选项，产物直接落 `images/Image.gz`），不是手工拷贝——否则就不叫可复现构建。

> 踩坑：`BR2_LINUX_KERNEL_ZSTD/GZIP` 只影响 ARM32 的 `zImage`，对 arm64 的 `Image` 无效，改完产物不变。另外改这类 `BR2_LINUX_KERNEL_*` 选项**不会**自动重编内核（只有片段文件变化才会触发），必须显式 `make linux-rebuild`。

**这一轮的三个判断，比数字本身值钱：**

1. **先查依赖，再动手**。上游 `linux.config` 只写了 `BRIDGE=m`，但实际产出 5 个 `.ko`。查 `net/bridge/Kconfig` 发现它 `select LLC, select STP`，再查 `net/802/Makefile` 发现 `psnap.o` 挂在 `CONFIG_LLC` 下——所以关一个 `BRIDGE` 带走四个文件。不查这一步，就会以为是「五个独立选项」。
2. **顺序决定成败**。如果先关 `CONFIG_MODULES` 再关 `BRIDGE`，kconfig 会把 `=m` 的 `BRIDGE` 钳成 `=y` 编进 Image——rootfs 省下的 360 KB 被搬进 Image，净收益接近零，还白丢动态加载能力。必须先清 `=m` 符号，再关机制。
3. **收益要算净额，不能只看一侧**。2.2 的 −384 KB 来自 Image（模块加载器 + 符号导出），不是 rootfs。真正的净收益是本轮 Image −384 KB、rootfs −450 KB、文件 −28。

**代价（必须写进报告的限制）**：关掉 `CONFIG_MODULES` 后，任何新硬件都需要重新编译内核，无法在运行时 `modprobe`。对通用开发板这是不可接受的取舍；只在「硬件固定、镜像固化」的量产设备上成立。

### 第 3 轮：init 与启动流程

| # | 改动 | 具体配置项 | 镜像 KB | 变化 | 启动 ms | 变化 | 内存 MB | 影响的功能 | 为什么可以砍 | 验证 | 提交 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 3.1 | | | | | | | | | | | |

### 第 4 轮：根文件系统形态

| # | 形态 | 镜像 KB | 启动 ms | 内存 MB | 特点 | 结论 | 提交 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 4.1 | ext4 | | | | 可写、可就地修改 | | |
| 4.2 | squashfs + overlay | | | | 只读压缩，体积小，需 overlay 才能写 | | |
| 4.3 | initramfs (cpio) | | | | 全内存运行，启动快但吃 RAM | | |

## 二、功能底线：MQTT 上报

体积和启动再漂亮，连不上 broker 就是个玩具。这一节记录功能线的取证。

### 客户端选型：自研 14 KB vs mosquitto-clients

| 方案 | 体积代价 | 依赖 | 结论 |
| --- | --- | --- | --- |
| `mosquitto-clients` | 约 1 MB+ | libmosquitto → libssl → libcrypto | **否决**：把前三轮裁掉的空间一次性吐回去 |
| 自研 `wb-report` | **13.5 KB** | 仅 libc（musl） | 采用 |

自研只实现 3.1.1 里的四种报文：`CONNECT` / `CONNACK` / `PUBLISH`(QoS0) / `DISCONNECT`。代码在本仓库 `package/wb-report/`，用 `SITE_METHOD = local` 从本仓库编译，不联网，构建可复现。

**为什么这是对的取舍**：边缘设备的客户端不该背一个通用 MQTT 生态。`mosquitto-clients` 带 TLS、WebSocket、QoS1/2、持久会话——本项目一条都用不上，却要为每个特性付出库依赖与安全面。**「功能下限刚好够用」比「功能齐全」更适合量产镜像。**

### 端到端验证结果

宿主 `mosquitto` 作 broker，QEMU 客户机通过 user 网络（客户机 10.0.2.15 → 宿主 10.0.2.2）上报：

| 项 | 结果 |
| --- | --- |
| 连接 | `connected 10.0.2.2:1883 as wb-report` |
| 单发 1 条 | 订阅端收到 1 条，`edge/demo hello-from-edge` |
| 批量 200 条 | 订阅端收到 **200 / 200**，无丢包 |
| 吞吐 | **0.129 ms/条 ≈ 7 700 条/秒**（QEMU 软件模拟，两次测量 0.13–0.17 ms/条） |
| 客户端体积 | 13.5 KB（动态链接 musl） |
| rootfs 增量 | 1 322 → 1 336 KB（+14 KB） |

复现命令：`ROUND=v6 ./scripts/test-mqtt.sh`（脚本会启 broker、挂订阅端、进客户机发消息、核对条数，失败返回非 0）。

### 已实现 / 未实现的边界（必须写进报告）

| 能力 | 状态 | 说明 |
| --- | --- | --- |
| CONNECT / PUBLISH QoS0 / DISCONNECT | ✅ | 本项目上报场景够用 |
| QoS1（至少一次） | ❌ | 需要报文 ID 与 PUBACK，丢包场景才需要 |
| 断线重连 | ❌ | 当前是「发完就退」，需要守护进程包装循环 |
| TLS | ❌ | 会引入 libssl，与最小化目标冲突；内网专线场景可接受 |
| 遗嘱消息 / 保留消息 | ❌ | 设备离线告警才需要 |

> **这条边界决定了它能上简历但不能直接上产线。** 面试被问「生产上够用吗」，正确答案是：作为上报端骨架够用，但必须补重连与 TLS，且 TLS 要选 mbedTLS 而不是 OpenSSL（体积差 3–5 倍）。

## 三、启动路径裁剪（v7）

启动时间的瓶颈在用户态：内核阶段 441 ms（已随内核裁剪从 570 降下来），剩下 584 ms 全在 `/etc/init.d` 的脚本上。先测时间线，再决定删什么。

### 时间线（裁剪前，单次启动，毫秒为从 QEMU 启动算起）

| 时刻 | 事件 | 间隔 |
| --- | --- | --- |
| 491 | `Run /sbin/init as init process` | 内核阶段结束（236 ms 内核时间） |
| 572 | ext4 re-mount | **81 ms**：rcS 启动 + 第一个脚本 exec |
| 639 | `Saving 256 bits of creditable seed` | **67 ms**：S01seedrng |
| 683 | `Starting syslogd: OK` | **44 ms**：S01syslogd |
| 698 | `Starting klogd: OK` | 15 ms：S02klogd |
| 742 | `Running sysctl: OK` | **44 ms**：S02sysctl |
| 847 | `Starting network:` | **105 ms**：S11modules 的空转 + 脚本 fork |
| 953 | udhcpc 拿到租约 | **106 ms**：DHCP DISCOVER→OFFER→REQUEST→ACK |
| 963 | `Starting crond: OK` | 10 ms：S50crond |
| 1075 | `Welcome to Buildroot`（login 提示） | **112 ms**：getty + login 启动 |

### 删了什么，依据是什么

| 脚本 | 依据（可在 target 目录直接验证） | 实测代价 |
| --- | --- | --- |
| `S02sysctl` | `/etc/sysctl.d` 和 `/etc/sysctl.conf` **都不存在** → 没有任何配置可应用，只剩一次 fork + 目录遍历 | 44 ms |
| `S50crond` | `/etc/crontabs` **不存在** → 启一个永远没任务的守护进程，还常驻吃内存 | 10 ms |
| `S11modules` | 内核从 v1 起 `CONFIG_MODULES=n` → 脚本必然 `exit 0`，但仍 fork 一次 shell | ~20 ms（含在 105 ms 空档里） |
| `S01seedrng` | 无 TLS/加密；内核 256 ms 就打印 `crng init done`，`getrandom` 不会阻塞 → 没有使用者 | 67 ms |

**保留** `S01syslogd`、`S02klogd`（日志是唯一的现场排障手段）、`S40network`（网络是功能前提）。

### 结果

**同窗口 A/B（v6 保留 4 个脚本 vs v7 删除，交替各 7 次）**：

| 轮次 | v6（保留） | v7（删除） |
| --- | --- | --- |
| 第 1 轮 | 1 077 ms | 1 042 ms |
| 第 2 轮 | 1 148 ms | 1 033 ms |
| 平均 | 1 112 ms | **1 038 ms** |

**收益 ≈ −74 ms（−6.7%）。**

| 项 | 数值 |
| --- | --- |
| 内核阶段 | ~441 ms（不变） |
| 用户态 | ~585 ms → ~473 ms |
| rootfs 条目 | 212 → 208 |

**这里必须记录一个测量事故**：草稿目录曾测出 935 ms，干净构建随即测出 1 049 ms，相差 114 ms。查证后发现两边 `init.d` 内容完全一致——差值全部来自**宿主负载漂移**。同窗口交替复测后确认真实收益是 74 ms，不是 111 ms。

**教训**：跨窗口的绝对值一律不可引用。本项目所有「启动改善 X ms」的结论，只能来自同窗口 A/B 的差值；绝对中位数在 951–1 148 ms 之间随宿主状态浮动。**目标线「≤1 000 ms」因此只能算「边缘达成」：快窗口 951–1 000，慢窗口 1 080–1 148。**

**注意**：各项实测代价之和（44+10+20+67=141 ms）大于实测总收益（74 ms）。差额来自 fork 开销在 TCG 下的波动（±20 ms/次），以及删脚本后 rcS 循环体缩短带来的缓存行为变化。**分项是估算值，不能加总当结果报。**

### 代价（必须写进报告）

删掉 `S01seedrng` 后，设备失去**跨重启的熵累积**。当前系统不加密，无影响；**一旦加 TLS，必须把它加回来**——早期启动熵不足会让密钥生成质量下降，甚至阻塞在 `getrandom()`。这一条已写在 `post-build.sh` 的注释里，避免未来的人顺手又删一次。

### 还能再快吗

剩下的 473 ms 用户态里：DHCP 106 ms（协议本身的 2 个 RTT）、login 112 ms（getty + login 进程启动）、syslogd 44 ms、remount 81 ms。

- DHCP：可以改静态 IP，但会失去「插上就能用」的特性，属于用功能换时间，**不做**。
- login：可以改自动登录 shell，但那就不是「启动到 login」了，**指标定义会被污染，不做**。
- 再往下就只剩把 init 换成并行启动（自研 init 或多进程），收益 100 ms 量级，复杂度大幅上升——**在当前目标（≤1 000 ms）已满足时，不做**。

## 四、配置修正（不算优化）

账面收益大、实际价值为零的改动。记录在这里，避免它们污染优化百分比。

| # | 改动 | 账面变化 | 真实情况 | 提交 |
| --- | --- | --- | --- | --- |
| C.1 | `BR2_TARGET_ROOTFS_EXT2_SIZE` 60M → 8M | −52 MB | 那 52 MB 是空洞，不是内容。内容一直是 1.3 MB 量级，改的是分区尺寸这个数字 | `5a035e4` 起 |

## 五、被否决的裁剪（同样重要）

| 候选 | 预估收益 | 否决原因 | 代价 |
| --- | --- | --- | --- |
| 例：去掉 `busybox` 换 `toybox` | 体积 −300 KB | 工具行为差异大，调试脚本要重写；收益 < 1% | 一天返工，收益可忽略 |
| 例：内核去掉 `printk` | 体积 −40 KB | 失去启动时间分段依据，测量手段被自己砍掉 | 无法归因，项目核心数据作废 |

## 六、每轮小结（写结论，不写过程）

### 第 1 轮结论

- 砍掉的最大一块是 ___（___ KB，占总体积 ___%）。
- 收益递减点出现在 ___：再往下砍都是几十 KB 级别，不值得承担功能风险。
- 意外的发现：___（例如某个默认开启的包才是体积大头，与直觉相反）。

### 第 2 轮结论

-

### 第 3 轮结论

-

## 七、对比实验

三组横向对比。每组只改一个维度，其余配置完全一致，否则结论不可归因。

### 6.1 libc：glibc vs musl（已做，v3）

| 项 | glibc（v2） | musl（v3） | 变化 |
| --- | --- | --- | --- |
| rootfs 内容 | 3 272 KB | **1 322 KB** | −59.6% |
| libc 相关占用 | 2 768 KB | 865 KB | −68.7% |
| 启动 | 1 337 ms | **1 216 ms** | −9.1% |
| 内存 | 13.9 MB | **12.9 MB** | −7.2% |

结论：**体积收益来自「文件更少」而非「实现更小」**——glibc 把 libm/libmvec/libresolv/ld-linux 拆成独立 `.so`（合计 1 029 KB），musl 全并进 `libc.so`。详见第 2 轮之二。

### 6.2 init：busybox init vs systemd（已做）

**前置约束**：Buildroot 的 `BR2_INIT_SYSTEMD` 有 `depends on BR2_TOOLCHAIN_USES_GLIBC`，**musl 下这个选项根本不存在**。所以实验被迫回到 glibc，两侧都重编，只改 init 一个变量。

| 项 | busybox init（glibc） | systemd（glibc） | 倍数 |
| --- | --- | --- | --- |
| Image（gz） | 3 642 KB | 3 697 KB | +1.5%（init 不占内核） |
| rootfs 内容 | **3 285 KB** | **43 401 KB** | **13.2×** |
| 条目数 | 223 | 2 835 | 12.7× |
| 启动到 login（中位数） | **1 071 / 1 082 ms** | **7 245 / 7 266 ms** | **≈6.7×** |
| 常驻内存 | **12.0 MB** | **26.0 / 25.6 MB** | 2.2× |
| 分区尺寸需求 | 8 MB 够用 | **64 MB**（16 MB 装不下，实测报 `Could not allocate block`） | 8× |

**结论：在当前约束下 systemd 不可用，不是「贵一点」的问题。**

- 启动 7.2 s **直接打破 ≤5 s 这条硬约束**。系统判定为不满足，而不是「略慢」。
- 内存 26 MB 仍在 128 MB 内，但把余量从 11 倍压到 4.8 倍。
- rootfs 43 MB 意味着必须换 64 MB 分区，flash 成本翻 8 倍。

**但把 systemd 一票否决是错的判断。** 它的价值在别处：依赖图并行启动、服务崩溃自动重启、socket/logind 激活、`systemctl` 统一管理、journald 集中日志。当设备需要「同时跑 MQTT 上报 + OTA + 看门狗 + 多用户」且 flash ≥256 MB 时，自己写 init 脚本拼这些能力，产出的东西只会是「一个更烂的、没人维护的 systemd」。

正确的表述是：**本项目场景（单进程上报、flash 受限、5 s 启动）选 busybox init；服务超过 3 个或需要自动重启/依赖排序时，换 systemd 更划算。** 这个判断比「systemd 太重」有价值得多。

### 6.3 根文件系统形态（已做）

同一份 rootfs 内容（1 336 KB / 212 条目），三种打包与挂载方式，同一内核（含 squashfs 与 initrd 支持）、同 QEMU 参数。

| 形态 | 根镜像 | 内核 gz | 合计 | 启动中位数 | 内存 | 可写 |
| --- | --- | --- | --- | --- | --- | --- |
| ext4 | **8 192 KB**（分区）<br>实际内容 1 336 KB | 3 738 KB | 11 930 KB | 1 071 ms | 10.3 MB | 是 |
| squashfs | **756 KB** | 3 738 KB | **4 494 KB** | **988 ms** | 10.7 MB | 否（需 overlay） |
| initramfs | **749 KB**（cpio.gz） | 3 738 KB | 4 487 KB | **955 ms** | **12.5 MB** | 否（重启即丢） |

**三个数字背后的机制：**

1. **squashfs 把 1 336 KB 内容压到 756 KB（43% 压缩率）**，而 ext4 要占满 8 MB 分区。flash 占用差 10 倍——**这是本项目里单项收益最大的一处，比前面所有裁剪加起来都大**（此前从 16 980 KB 降到 4 978 KB，改成 squashfs 再降到 4 494 KB，但省的是分区而非内容）。
2. **squashfs 启动比 ext4 快 83 ms**：不用 mount ext4、不用 journal 恢复、不用 inode 表扫描。只读根在启动路径上天然更短。
3. **initramfs 启动最快（955 ms）但内存最贵（+2.2 MB）**：整个 rootfs 解压进 RAM，`MemAvailable` 直接少 2 MB。128 MB 设备上不算致命，但这 2 MB 是拿内存换 flash。

**判断（这才是要写进报告的）：**

| 场景 | 选择 | 理由 |
| --- | --- | --- |
| 只读固件 + 断电频繁 | **squashfs** | 分区 1/10、启动最快、RAM 几乎不增；坏块/断电不会损坏根 |
| 需要保存配置/日志 | squashfs + overlay（upper 放 tmpfs 或独立小分区） | 上层可写、下层只读，代价是多一层 initramfs 与 overlay 挂载 |
| 无块设备 / 极小系统 | initramfs | 不需要存储介质，但内存翻倍、重启丢数据 |
| 当前项目默认 | **ext4 + 8 MB** | 图省事：MQTT 上报要写配置与日志，直接可写最省工程成本 |

**QEMU 验证的边界**：QEMU 的 virtio-blk 在宿主内存里，随机读几乎零延迟。实板上 eMMC/NAND 的随机读要几十到几百微秒，squashfs 每次读都要解压，**这个 CPU 换 IO 的代价在 QEMU 里被系统性低估**。要下结论必须在实板测。

> 实验用的内核片段 `v7-fs-experiment.config`（SQUASHFS + BLK_DEV_INITRD）属于「为实验加的能力」。如果最终不选 squashfs/initramfs，这段必须删掉——留在镜像里的实验能力是净负担。

> 每组结束后把结论写成一句话，放进 `docs/baseline.md` 的逐轮对比表。

### 6.4 链接方式：动态 vs 全静态（已做，**已采纳为默认**）

**预期先写在这里，因为它是错的**：静态链接会让每个二进制各带一份 libc，只有一个 busybox 的场景下大概率打平甚至更差。实测推翻了它。

| 项 | 动态（v7） | 全静态（v8） | 变化 |
| --- | --- | --- | --- |
| `busybox` | 425 KB | 581 KB | +156 KB |
| `wb-report` | 13 KB | 85 KB | +72 KB |
| `/lib`（libc.so + ld-musl + libgcc_s + libatomic） | **867 KB** | **0** | −867 KB |
| rootfs 内容 | 1 330 KB / 208 条目 | **691 KB / 201 条目** | **−639 KB（−48%）** |
| initramfs（cpio） | 1 358 KB | **719 KB** | −639 KB（−47%） |
| squashfs | 756 KB | **392 KB** | −364 KB（−48%） |
| 常驻内存 | 10.0–10.1 MB | **9.5 MB** | −0.5 MB |
| 启动（同窗口 A/B） | 1 065 / 1 171 ms | 1 048 / 1 049 ms | 差值在噪声内，**不宣称** |

**为什么反直觉：**

1. musl 的 `libc.so` 是 **714 KB**，但 busybox 静态化只涨 **156 KB**——两个静态二进制各自只带「自己用到的」libc 代码，而动态方案必须为所有进程常驻一份**完整**的 libc。
2. `ld-musl-aarch64.so.1` 并不是独立文件，是指向 `libc.so` 的软链（`stat -L` 会重复计数，`du` 不会）。**列体积时若用 `stat -L` 逐个累加，会凭空多算 714 KB**——这就是我第一次误判「静态会亏」的直接原因。
3. 静态化对 initramfs 收益最大（−47%），因为 cpio 不压缩、字面字节全部计入。

**必须成套改**：只把 busybox 静态化、`wb-report` 仍动态，`/lib` 就删不掉，净值 **+156 KB（实测变差）**。所以 `v8-static.config`（busybox `CONFIG_STATIC=y`）与 `BR2_PACKAGE_WB_REPORT_STATIC=y` 必须同时开。

**代价**：不能 dlopen；libc 安全更新要重链二进制（本项目整镜像重编是常态）；两进程无法共享 libc 物理页（全系统只有 2 个可执行文件，无影响）。

**防错机制**：`post-build.sh` 不是看开关，而是**扫描所有可执行文件**，确认没有任何动态链接的才删 `/lib`。一旦将来加的第 3 个程序是动态的，它会打印告警并保留 libc——这种错只有上机才会暴露，不能靠人记。

### 6.5 对比实验结果汇总

| 对比 | 结论 | 采纳 |
| --- | --- | --- |
| glibc vs musl | musl 内容 −59.6%，启动 −9.1%，内存 −1 MB | ✅ musl |
| busybox init vs systemd | systemd 启动 7.2 s（破 5 s 约束）、rootfs 13.2× | ✅ busybox init |
| ext4 vs squashfs vs initramfs | squashfs 分区 1/10、启动快 83 ms；initramfs 最快但吃 2.2 MB 内存 | ✅ 默认 ext4，只读场景推荐 squashfs |
| 动态 vs 全静态 | 静态内容 −48%、内存 −0.5 MB、启动差值在噪声内 | ✅ 全静态 |

## 八、依赖关系怎么查（方法，不是结论）

面试高频问题「你怎么知道砍这个不会连带坏别的」，答案要具体：

```bash
# 1. 看某个包被谁选中（Buildroot 的 Config.in 里 select/depends on 关系）
grep -rn "select BR2_PACKAGE_OPENSSL" buildroot/package/*/Config.in

# 2. 看最终 rootfs 里到底有哪些文件、各占多大
tar -tvf output/images/rootfs.tar | sort -k3 -n | tail -30

# 3. 按目录统计体积占用
tar -tf output/images/rootfs.tar | cut -d/ -f1-2 | sort | uniq -c | sort -rn | head

# 4. 确认某功能是否真的不再被需要：在系统内找引用
grep -r "python" output/target/etc/ 2>/dev/null

# 5. 内核侧：某个 CONFIG 被谁依赖
grep -n "CONFIG_USB_SUPPORT" output/build/linux-*/.config
```

> 关键在**能说出「我用什么命令确认的」**，而不是「我记得应该没关系」。

---

## 九、A/B 双槽 OTA 分支（v9）的决策

完整设计、实测数据与边界见 [ab-ota.md](ab-ota.md)。这里只记决策与依据：

| # | 决策 | 选了什么 | 依据 | 代价 / 限制 |
| --- | --- | --- | --- | --- |
| 9.1 | bootloader | U-Boot 2026.01 `qemu_arm64_defconfig`，`-bios` 加载 | 贴近嵌入式实际引导链；体积 1.4 MB；`boot.scr` + `booti` 机制成熟。备选 EDK2+GRUB 太大、离嵌入式更远 | 增加 1.4 MB flash 与约 0.2–0.3 s 启动 |
| 9.2 | env 存哪 | p1 FAT 上的 `uboot-env.bin`（`ENV_IS_IN_FAT`） | 上游 defconfig 把 env 放 flash 0x4000000，QEMU virt 无可写 pflash，`saveenv` 必失败 | 需 vfat 内核支持（+几十 KB） |
| 9.3 | A/B 范围 | 整包：每槽 = 内核 + rootfs | 内核也能 OTA 才是完整固件 A/B | flash 约 10.5 MB（v8 的 2.4 倍）；只做 rootfs A/B 约 6.7 MB 但内核不能升级 |
| 9.4 | 状态存储 | 8 KB env 文件（CRC32 保护），不用 4 KB 裸分区 | U-Boot 没有对 virtio 裸分区的读写命令，env 必须有文件系统后端 | 每次 `saveenv` 重写 8 KB（FAT） |
| 9.5 | 确认标记 | p1 FAT 上的 `slot_a.ok` / `slot_b.ok`，不用槽内 `/etc/slot_ok` | **U-Boot 的 ext4 驱动不回放 journal**：断电后内核能恢复文件，U-Boot 读不到（实测抓到） | 标记需与 env 同处 p1，切换槽位时由 wb-ota 删除目标槽旧标记 |
| 9.6 | 确认判据 | MQTT 上报成功才算确认（`wb-report -C` 写标记） | 「已确认」= 系统真的能干活，不是内核起来了 | 新槽若无 MQTT 网络会 3 次后被回滚——这是有意设计，需知晓 |
| 9.7 | 验签 | 用户态 wb-ota 内置 SHA256 + Ed25519 验签（自研，无密码库） | 目标系统 musl 全静态，无 openssl；验签代码 <10 KB；可覆盖整槽 rootfs，不只是内核 | U-Boot 自身 / boot.scr / env 未验签，不是完整 secure boot（见 ab-ota 第八节） |
| 9.8 | 断电注入 | `cache=directsync` + `WB_OTA_FAULT` 5 个注入点 + `kill -9` QEMU | 默认 writeback 会把未落盘写留在宿主 page cache，断电测试会全假通过 | 仍是「模拟」掉电，不覆盖真实存储控制器缓存/坏块 |
| 9.9 | 被否决：仅 rootfs A/B（内核共享） | 否决 | flash 省 3.8 MB，但内核不能随包升级；且 A/B 的核心卖点是整包原子升级 | — |
| 9.10 | 被否决：确认标记放 env 变量 | 否决 | 每次启动确认要重写 env；且把「系统能干活」与「bootloader 状态」耦合在一起；文件存在性读取更简单 | — |
