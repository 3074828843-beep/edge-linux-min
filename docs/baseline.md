# 基线数据

> 所有对比的起点。这里只放**实测**数字，每个数字必须能追溯到 `logs/` 里的原始日志。
> 未测的写「待测」，不要写估计值——估计值一旦进表，后面所有百分比都是假的。

## 采集环境

| 项 | 值 | 来源 |
| --- | --- | --- |
| 构建主机 | Intel i7-14650HX / 16C24T / 15.6 GB / Windows 11 + WSL2（9 GB 上限，16 核） | `scripts/env_check.sh` |
| 构建系统 | Buildroot **2026.02.3**（LTS） | `buildroot.version` |
| 内核 | Linux **6.18.7**（`board/qemu/aarch64-virt/linux.config`，上游默认） | `strings Image` |
| QEMU | **10.2.0**，取自 Buildroot 产物 `output/host/bin/`（版本随项目锁定） | `qemu_version()` |
| 加速方式 | **TCG**（x86 宿主模拟 ARM64，无硬件加速） | `env_check.sh` 第 5 节 |
| 客户机 | 128 MB / 1 核 / 无 swap / ext4 根文件系统 | `-m 128M -smp 1` |

**环境说明（报告必写）**：ARM64 客户机在 x86 宿主上只能走 TCG 纯软件模拟。因此本项目的数字只用于**同机、同 QEMU、同参数下的相对对比**，不可与实板或他人机器比较。

> 修正一个事前误判：动工前预估 TCG 下启动会到 8–15 秒，实测只有 1.3 秒。原因是内核小、启动路径几乎不涉及密集计算，TCG 的翻译开销在「等 I/O 和延时」为主的流程里不构成瓶颈，再加上 QEMU 10.2 的 MTTCG 多线程翻译。教训：**模拟器的性能损失不能用「大概慢几倍」估计，必须实测。**

## 基线（v0：上游 `qemu_aarch64_virt_defconfig` + 仅开启 rootfs.tar）

| 指标 | 基线值 | 命令 | 原始日志 |
| --- | --- | --- | --- |
| 内核 Image（未压缩裸二进制） | **12 926 KB** | `stat -Lc %s images/Image` | `logs/baseline-*/sizes.txt` |
| 根文件系统镜像（ext4） | **61 440 KB** | `stat -Lc %s images/rootfs.ext4` | 同上 |
| 根文件系统内容（tar 未压缩） | **4 680 KB / 405 个文件** | `tar -tf images/rootfs.tar \| wc -l` | 同上 |
| 启动到 login（中位数） | **1 291 ms** | `./scripts/measure_boot.sh` | `logs/boot-*.log` |
| 　├ 内核阶段（至 `Run /sbin/init`） | 约 570 ms | printk 时间戳 | 同上 |
| 　└ 用户态（至 login 提示） | 约 720 ms | 总时间 − 内核阶段 | 同上 |
| 常驻内存 used | **14 364 kB（14.0 MB）** | `MemTotal − MemAvailable` | `logs/mem-*.log` |
| 　└ MemTotal | 114 748 kB | 128 MB 中内核自身占用约 13 MB | 同上 |
| 进程数 | 41 | `/proc/*/statm` 计数 | 同上 |

采集命令：`./scripts/collect_baseline.sh`（预热 1 次丢弃 + 有效 5 次取中位数）。

## 基线结论

### 1. 三项硬约束在未做任何裁剪的基线上已经全部满足

| 约束 | 目标 | 基线实测 | 余量 |
| --- | --- | --- | --- |
| 内存 | 128 MB 可稳定运行 | 14.0 MB used | 8 倍 |
| 启动 | ≤ 5 s 到可登录 | 1.291 s | 3.9 倍 |
| 功能 | MQTT 客户端可上报 | 未测（加包不影响前两项结论） | — |

原定叙事「从基线一路裁剪到满足 5 秒」**不成立**。上游 QEMU defconfig 本身就是玩具级最小系统，没有历史包袱可砍。继续按原计划做，只会得到一张「砍掉 60 MB 空白 padding」的假成绩单。

### 2. 体积构成（真实战场）

| 位置 | 占用 | 说明 |
| --- | --- | --- |
| `lib/libc.so.6` | 1 614 KB | glibc 动态库，单文件最大 |
| `lib/libm.so.6` + `libmvec.so.1` | 785 KB | 数学库；`libmvec` 是向量版本，MQTT 客户端用不到 |
| `bin/busybox` | 818 KB | 单二进制含全部 applet |
| `ld-linux-aarch64.so.1` | 202 KB | glibc 动态加载器 |
| `lib/modules/6.18.7/**/*.ko` | 约 400 KB | `bridge.ko`(284 KB)、`efivarfs`、`llc`、`psnap` 等与场景无关 |
| 其余（etc、脚本、配置） | 约 60 KB | 可忽略 |

四个可行杠杆：

- **glibc → musl**：`libc.so.6` + `ld-linux` + `libm` 合计约 2.6 MB，换 musl 后可压到 1 MB 以内。预计 rootfs 内容 4.68 MB → 2.2 MB。
- **内核模块裁剪**：`bridge`、`efivarfs`、`llc`、`802` 一串协议模块与「MQTT 上报」无关，预计省 400 KB 和上百个文件。
- **busybox applet 裁剪**：818 KB 里大量 applet 在这个系统里永远不会被调用。
- **内核 Image（12.9 MB）**：flash 占用最大的一块。上游 `linux.config` 已精简，逐项判断的收益上限约 6–7 MB。注意这是 ARM64 未压缩 Image；压缩成 `Image.gz` 能再省约 60%，但会影响启动时间——属于取舍，不是免费优化。

### 3. `61 440 KB 的 ext4 镜像`是假指标

`BR2_TARGET_ROOTFS_EXT2_SIZE="60M"` 是配置里写死的分区大小，实际内容只有 4.68 MB，其余是空洞。改成 8 MB 只需一行配置，不能算优化成果——**决策表里必须标注为「配置修正，非优化」**，否则整个体积叙事都是自欺欺人。

对外报体积一律用 **rootfs 内容（tar 未压缩）+ 文件数 + Image 大小**，不报 ext4 镜像大小。

## 逐轮对比

每轮裁剪后追加一行，数据来自同一条命令，不换口径。

| 轮次 | 提交 | Image KB | rootfs 内容 KB | 文件数 | 启动 ms | 内存 MB | 相对基线 | 结论 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| v0 基线 | — | 12 926 | 4 680 | 405 | 1 291 | 14.0 | — | 三项约束全部已满足 |
| v1 | | | | | | | | |

## 口径备忘

- 启动时间：`qemu-system-aarch64` 进程创建 → 串口出现 `login:`。含 QEMU 自身启动（约 150–200 ms）与内核启动，不含人工登录耗时。
- 内存：`MemTotal − MemAvailable`（`/proc/meminfo`）。无 swap，不存在换出部分。
- 每次测量先跑 1 次预热并丢弃，避免首次读镜像的冷缓存影响；有效样本 5 次取中位数，同时记录 min/max 暴露离散度。
- 本机实测离散度：min 1 283 / max 1 366 ms，波动 83 ms（约 6%），可接受。
