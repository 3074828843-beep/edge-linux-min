# 边缘终端最小 Linux 系统：裁剪、验证与量化

> 一句话：用 Buildroot 从零构建一个跑在 QEMU aarch64 上的边缘终端系统，
> 把 flash 占用从 16.9 MB 压到 4.4 MB（−73.9%），启动从 1.26 s 降到约 0.93 s，
> 常驻内存 9.5 MB，并能通过 MQTT 完成端到端上报。
> 另有 v9 分支把引导链换成 U-Boot，实现 A/B 双槽 OTA、验签、断电安全切换与失败回滚（72 条断言全过）。
> 全部改动以配置片段形式存放，构建可复现，数据可复测。

## 1. 问题与约束

目标不是「做一个小系统」，而是「在给定约束下做出一组可辩护的取舍」。三类约束：

| 约束 | 指标 | 为什么是它 |
| --- | --- | --- |
| 资源 | 128 MB 内存内稳定运行 | 低端 IoT 网关的典型配置 |
| 体积 | flash 占用尽可能小 | eMMC/NOR 成本直接跟容量走 |
| 时间 | 上电到可服务 ≤ 5 s | 工业现场的验收线，超过要写进工单解释 |
| 功能 | 能通过 MQTT 上报 | 没有这一条，前面三项都是在优化一个玩具 |

**功能是底线，其余三项是空间。** 功能不成立时，体积和启动数字再漂亮也没有意义。

## 2. 方法

### 2.1 可复现构建

- Buildroot 2026.02.3 + BR2_EXTERNAL 外置树，**上游一行不改**，所有裁剪以**配置片段**形式叠加
- 内核片段：`v1-no-unused-net` / `v4-hardware` / `v4b-software` / `v7-fs-experiment`
- BusyBox 片段：`v2-no-unused-applets`
- 每个片段头部写明「为什么砍、依据是什么」，而不是只写「砍了什么」

**为什么用片段而不是整份 config**：整份 config 有上千行，改一个选项要读全文件才知道前后关系；片段只记录差异，评审时一眼能看出「这个人动了什么、为什么」。

### 2.2 测量纪律

三条规则，每条都是踩过坑之后立的：

1. **每种配置用独立输出目录做干净构建**。Buildroot 不会删除「这次没有的文件」——`lib/modules` 残留在 v1、155 个 applet 软链残留在 v2，两次都是同一个根因。
2. **A/B 在同一时间窗口内交换顺序各测两轮**（A→B→B→A），每轮 7 次取中位数。跨天比较绝对值的误差可达 270 ms（宿主负载变化），只有同一窗口内的差值可信。
3. **口径统一且写在文档里**。镜像体积用「内容合计」（tar 内文件 size 之和），不用 tar 归档大小——归档每条目约 1.5 KB 头部开销，条目越多虚高越多（某轮归档掉 610 KB，真实内容只掉 372 KB）。

### 2.3 记录方式

`docs/decision-table.md` 记录每个改动的「依据 / 数据 / 代价」，`docs/pitfalls.md` 记录踩坑与根因，`docs/baseline.md` 记录逐轮数据，`docs/latency.md` 记录时延测量。**报告里的每个数字都能在这些文件里找到出处和复现命令。**

## 3. 结果

### 3.1 总览

| 指标 | 基线 | 最终 | 变化 |
| --- | --- | --- | --- |
| flash 总量（内核 + rootfs 内容） | 16 980 KB | **4 429 KB** | **−73.9%** |
| 内核镜像（Image.gz） | 12 926 KB | **3 738 KB** | −71.1% |
| rootfs 内容 | 4 054 KB / 405 条目 | **691 KB / 201 条目** | **−83.0% / −50.4%** |
| 启动到 login | 1 257 ms | **933 ms**（v8 干净构建） | −25.8% |
| 常驻内存 | 14.1 MB | **9.5 MB** | −32.6% |
| MQTT 上报 | 不可用 | **200/200 条，0.13 ms/条** | 功能达成 |
| MQTT 往返时延 | — | 空载 p95 **0.52 ms**；饱和 p95 **3.5 ms** | — |

### 3.2 收益来自哪里（按贡献排序）

| 手段 | 收益 | 一句话原理 |
| --- | --- | --- |
| 内核镜像压缩（Image.gz） | −4 838 KB | 未压缩 Image 8.5 MB → 3.6 MB |
| glibc → musl | −1 950 KB | 不是「实现更小」，而是 glibc 把 libm/libmvec/libresolv/loader 拆成独立 `.so`（合计 1 029 KB），musl 全并进 `libc.so` |
| 全静态链接（删 /lib） | −639 KB | 两个静态二进制只带用到的 libc，864 KB 的 /lib 整目录消失 |
| 内核子系统裁剪 | −4 062 KB | 关掉 QEMU 上不存在的硬件（ACPI/SCSI/ATA/USB/DRM/输入）与业务用不到的框架（CGROUPS/PERF/SECCOMP/SYSVIPC…） |
| BusyBox applet 裁剪 | −372 KB | 278 → 123 个 applet，只留 init 链、网络、自证命令 |
| 启动脚本裁剪 | **−74 ms 启动** | 4 个脚本对应的配置目录都不存在，属纯开销 |

> 注：表中「−4 838 KB」等收益按各轮独立测量；内核镜像最终 3 738 KB 比 v6 的 3 642 KB 多 96 KB，是后来为根文件系统对比实验加上的 squashfs/initrd 支持，属实验能力而非回退。
| 分区尺寸修正 | −52 MB（账面） | 60 MB 空分区 → 8 MB；**这是配置修正，不算优化** |

## 4. 七个值得讲的决策

### 4.1 musl 换 glibc：省的是「文件数」不是「代码量」

glibc 把数学库、向量数学库、DNS 解析、动态加载器拆成 4 个独立 `.so`（合计 1 029 KB）；musl 全并进 `libc.so`，`ld-musl-aarch64.so.1` 只是指向它的 0 字节软链。启动也因此快 121 ms——要 mmap 的库从 8 个降到 3 个。

**通用结论：库的拆分粒度对镜像体积的影响，常常大于库的实现本身。**

### 4.2 systemd 被否掉，但不是因为「太重」

| 项 | busybox init | systemd |
| --- | --- | --- |
| rootfs | 3 285 KB | **43 401 KB（13.2×）** |
| 启动 | 1 071 ms | **7 245 ms（破 5 s 约束）** |
| 内存 | 12.0 MB | 26.0 MB |
| 分区 | 8 MB | 64 MB |

**准确判断**：本项目（单进程上报、8 MB 分区、5 s 内启动）选 busybox init；当服务超过 3 个、或需要自动重启与依赖排序时，systemd 才划算——自己拼这些能力，产出的一定是「一个更烂的、没人维护的 systemd」。

实验还有个隐藏前提：`BR2_INIT_SYSTEMD` 有 `depends on BR2_TOOLCHAIN_USES_GLIBC`，musl 下这个选项根本不存在，所以对比只能回到 glibc 做。

### 4.3 `CONFIG_PCI` 关不掉，而且不该硬关

本来打算砍掉整个 PCI 子系统。查 `/proc/interrupts` 发现 virtio 设备挂在 PCIe 上（`GICv2m-PCI-MSIX-0000:00:02.0`），`CONFIG_PCI=n` 会让磁盘和网卡一起消失。要关必须把 QEMU 改成 virtio-mmio 设备，代价是启动命令不再通用。

**为省几百 KB 破坏「一条命令就能启动验证」这个最重要的自证方式，不值得。**

同类：`CONFIG_INPUT` 关不掉是因为 `VT` 在 `select` 它，而 `VT` 的提示符被 `if EXPERT` 挡住——所以顺序必须是先 `CONFIG_EXPERT=y`，再 `# CONFIG_VT is not set`。**先读依赖图，再动手。**

### 4.4 MQTT 客户端自己写，13.5 KB

`mosquitto-clients` 链接 libmosquitto → libssl → libcrypto，光 ssl+crypto 约 1 MB，等于把前面四轮裁掉的体积全吐回去。

只实现 3.1.1 的四种报文（CONNECT/CONNACK/PUBLISH QoS0/DISCONNECT），13.5 KB，rootfs 只增 14 KB，实测 200/200 条无丢包、0.13 ms/条。

**边界必须写清楚**：无 QoS1、无重连、无 TLS、无遗嘱。生产要补重连，TLS 应选 mbedTLS 而非 OpenSSL（体积差 3–5 倍）。

### 4.5 启动时间：先测量再动手

不看时间线直接删脚本，是瞎猜。实测时间线（毫秒）：

```
491 init 启动
572 ext4 remount        ← 81 ms
639 S01seedrng          ← 67 ms  （删）
683 S01syslogd          ← 44 ms
698 S02klogd            ← 15 ms
742 S02sysctl           ← 44 ms  （删，/etc/sysctl.d 根本不存在）
847 S11modules 空转     ← 105 ms （删，内核无模块）
953 DHCP 完成           ← 106 ms
963 S50crond            ← 10 ms  （删，/etc/crontabs 不存在）
1075 login 提示         ← 112 ms
```

删 4 个脚本后同窗口 A/B：1 112 → **1 038 ms（−74 ms）**。

**这里有个测量事故值得单记**：草稿目录先测出 935 ms，干净构建随即测出 1 049 ms，差 114 ms。查证两边 `init.d` 完全一致，差值全部来自宿主负载漂移。同窗口交替复测后确认收益是 74 ms，不是 111 ms。**分项估算之和（141 ms）也大于实测（74 ms），分项只能当量级参考。**

代价：删掉 `S01seedrng` 后失去跨重启熵累积，**将来加 TLS 必须加回来**。

### 4.6 全静态链接：预判错了，实测赢了

动手前的判断写在片段注释里：静态链接会让每个二进制各带一份 libc，只有一个 busybox 的场景大概率打平甚至更差。**实测推翻了这个判断。**

| 项 | 动态 | 全静态 |
| --- | --- | --- |
| `busybox` | 425 KB | 581 KB |
| `wb-report` | 13 KB | 85 KB |
| `/lib` | **867 KB** | **0** |
| rootfs 内容 | 1 330 KB | **691 KB（−48%）** |
| 常驻内存 | 10.0 MB | **9.5 MB** |

**为什么**：musl 的 `libc.so` 是 714 KB，而 busybox 静态化只涨 156 KB——静态二进制各自只带用到的代码，动态方案却要为所有进程常驻一份完整的 libc。

**当时误判的直接原因**：我先用 `stat -L` 逐个累加 `/lib` 里的文件，把 `ld-musl-aarch64.so.1` 这个**指向 libc.so 的软链**又算了一次（714 KB），于是 `/lib` 被高估到 1.4 MB，静态看起来必亏。换成 `du`（不重复计算硬链接/软链）才得到 867 KB 的真值。**体积统计必须说清用的是哪个口径，否则结论会反向。**

**必须成套改**：只静态化 busybox、留下动态的 wb-report，`/lib` 删不掉，净值 **+156 KB（实测变差）**。两条开关必须同时开。

**防错**：`post-build.sh` 扫描所有可执行文件，确认没有动态链接的才删 `/lib`；将来加第 3 个动态程序时会告警并保留 libc——这类错只有上机才暴露，不能靠人记。

### 4.7 把 bootloader 拉进来：A/B 双槽、断电安全与回滚

v8 之前系统是「QEMU `-kernel` 直接引导、烧一次跑到底」。v9 分支换成真实上电路径
`-bios u-boot.bin → boot.scr → 槽内 Image.gz`，做了整包 A/B 双槽与状态机：

| 决策 | 结论 |
| --- | --- |
| A/B 槽 | 每槽 = 内核 + rootfs（8 MB ext4），p1 FAT 放 boot.scr / env / 槽确认标记 |
| 选槽与计数 | env 存 FAT（`ENV_IS_IN_FAT`），`active` + `tries/limit=3`；未确认计数满 3 次回滚另一槽 |
| 确认 | 新槽 MQTT 上报成功才由 `wb-report -C` 在 p1 写 `slot_x.ok`；`tries` 清零 |
| 升级 | `wb-ota`：HTTP 下载 8 MB → 写未运行槽 → `fsync` → SHA256+Ed25519 验签 → 删目标槽旧标记 → 改 env（临时文件+fsync+rename）→ reboot |
| 断电注入 | 5 个注入点 + `kill -9` QEMU（磁盘 `cache=directsync`）；任何时点断电都不会两槽皆失 |

**最值钱的发现**：断电注入第一次就没通过——确认标记在槽内 `/etc/slot_ok`，`fsync` 后拔电，
Linux 能靠 ext4 journal 回放恢复，**U-Boot 的 ext4 驱动却不回放 journal**，读不到文件，
把已确认的槽当未确认反复计 tries 最终回滚掉。修正：bootloader 可见状态全部放无日志的 p1 FAT。
**bootloader 读的是文件系统原始字节，不是内核眼里的文件。**

代价：flash 内容口径 4 429 → 10 562 KB（2 槽 + U-Boot 1 407 KB），启动 +0.13–0.18 s，内存 +1.5 MB。
测试矩阵 72 条断言（正常升级 12 / 坏镜像拒绝 11 / 回滚 16 / 断电注入 33）全部通过。
详见 [ab-ota.md](ab-ota.md)。

## 5. 测量结论的适用边界

这一节比结果更重要。所有数字都在 QEMU 下取得，存在系统性偏差：

| 偏差来源 | 影响 | 是否可外推 |
| --- | --- | --- |
| QEMU TCG 软件模拟（x86 模拟 aarch64） | CPU 类耗时放大 5–20 倍 | 绝对值不可，趋势可 |
| QEMU SLIRP 用户态网络 | 时延与抖动被放大 | 绝对值不可 |
| virtio-blk 在宿主内存 | 随机读近零延迟，squashfs「解压换 IO」代价被低估 | **结论可能反转** |
| QEMU `-kernel` 在宿主侧解压 gz | 压缩内核的启动代价被隐藏 | **不能声称「压缩不影响启动」** |

**因此本报告能主张的是「相对比较与取舍逻辑」，不是「在实板上的绝对性能」。** 要外推必须上实板复测，这一条已写进 `docs/latency.md` 与 `docs/decision-table.md`。

A/B 分支新增的边界：U-Boot 自身/boot.scr/env 未验签（不是完整 secure boot）；env 单份非冗余；HTTP 明文；`-bios` 加载与 kill-9 只是模拟掉电。逐条见 `docs/ab-ota.md` 第八节。

## 6. 复现

```bash
# 依赖：WSL2 + 已装 buildroot 2026.02.3 到 ~/work/buildroot
./scripts/env_check.sh                    # 环境自检
ROUND=v7 ./scripts/build.sh               # 干净构建（约 22 分钟）
ROUND=v7 ./scripts/collect_baseline.sh    # 体积 / 启动 / 内存
ROUND=v7 ./scripts/test-mqtt.sh           # 功能底线（需宿主装 mosquitto）
ROUND=v7 ./scripts/measure-rtt.sh         # 时延
ROUND=v7 LOAD=1 ./scripts/measure-rtt.sh  # 时延（饱和）
```

## 7. 没做的事，以及为什么

| 没做 | 原因 |
| --- | --- |
| 自研并行 init | 目标 ≤1 000 ms 已满足，复杂度不划算 |
| squashfs 作默认根 | 要可写必须叠 overlay，多一层 initramfs；当前 ext4 够用 |
| TLS | 会引入 mbedTLS（约 200–300 KB）并需要熵源，与「最小」冲突，属下一阶段 |
| 实板验证 | 手上只有 QEMU；报告已把「不可外推」的部分逐条标注 |

---

**数据出处**：`docs/baseline.md`（逐轮）、`docs/decision-table.md`（决策与依据）、`docs/pitfalls.md`（踩坑根因）、`docs/latency.md`（时延）、`logs/`（原始日志与 CSV）。
