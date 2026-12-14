# edge-linux-min

面向低资源边缘设备的嵌入式 Linux 系统构建与裁剪（QEMU 验证）

用 Buildroot 从源码构建 ARM64 最小 Linux 系统，在 QEMU 上满足固定资源约束，并量化每一轮裁剪的代价与收益。

**当前状态**：仓库骨架完成，基线尚未测量（见 [docs/baseline.md](docs/baseline.md)）。

---

## 一、目标

### 底线（必须始终满足）

| 约束 | 目标 |
| --- | --- |
| 内存 | 128 MB 稳定运行，无 swap，MQTT 客户端常驻不 OOM |
| 启动 | ≤ 5 s 到可登录 |
| 功能 | MQTT 客户端完成端到端上报，断链能重连 |
| 可复现 | 固定 Buildroot 版本 + 脚本化构建环境 |

### 主指标（真正要打的分）

基线上底线已经全部满足（见 [docs/baseline.md](docs/baseline.md)），所以成绩由下面四项决定：

| 指标 | 基线 | 当前（v8） | 目标 | 主要手段 |
| --- | --- | --- | --- | --- |
| flash 总量（Image + rootfs 内容） | 16 980 KB | **4 429 KB（−73.9%）** | — | 综合指标，最能说明成果 |
| 内核镜像 | 12 926 KB | **3 738 KB（Image.gz）** | ≤ 6 500 KB ✅ | 子系统裁剪 + gzip 压缩（+96 KB 是 squashfs/initrd 实验能力） |
| rootfs 内容（内容合计） | 4 054 KB / 405 条目 | **691 KB / 201 条目** ✅ | ≤ 1 000 KB | musl + 全静态链接（删掉 867 KB 的 /lib） |
| 启动到 login（中位数） | 1 257 ms | **933 ms**（v8 干净构建） | ≤ 1 000 ms ✅ | 删 4 个无职责启动脚本 −74 ms；静态化后无动态加载器；窗口噪声 933–1 148 |
| 常驻内存 | 14.1 MB | **9.5 MB** | ≤ 16 MB（含 MQTT 常驻） | 静态化再省 0.5 MB ✅ |
| MQTT 端到端上报 | — | **200/200 条，0.129 ms/条** ✅ | 能上报 | 自研 13.5 KB 客户端，`./scripts/test-mqtt.sh` 取证 |
| MQTT 往返时延（空载） | — | **p50 0.33 ms / p95 0.52 ms** | — | 回环 RTT 测法，`./scripts/measure-rtt.sh` |
| MQTT 往返时延（饱和） | — | **p50 0.63 ms / p95 3.5 ms** | — | `LOAD=1`，排队分析见 [docs/latency.md](docs/latency.md) |

> 目标在 v3 之后重定过一次：原定「内容 ≤ 2 200 KB」被 musl 一次性打穿（1 322 KB），同时暴露出真正的大头是内核 Image（12.5 MB，占 flash 总量 90%）。**指标被超额完成时，应当重定靶子，而不是拿旧靶子邀功。**

> **不报 ext4 镜像大小**（60 MB 是配置里写死的分区尺寸，实际内容 4.68 MB，其余是空洞）。把它改小是配置修正，不是优化。

### 对比实验（第二组产出）

三组横向对比，每组给出体积 / 启动 / 内存 / 构建成本 / 适用场景：

| 维度 | 变体 | 预期结论 |
| --- | --- | --- |
| libc | glibc vs musl | musl 体积显著更小，但部分工具链行为差异需验证 |
| init | busybox init vs systemd | systemd 启动更慢、体积更大，但服务管理能力是真实需求 |
| 根文件系统 | ext4 vs squashfs+overlay vs initramfs | 体积 / 启动 / 可写性三者的取舍 |

> 没有约束和对比，这个项目就退化成「跟着教程跑一遍 make menuconfig」，失去全部价值。

## 二、测量口径（先读，再看数字）

所有数字都在 **QEMU 纯软件模拟（TCG）** 环境下测得。构建主机是 x86_64，KVM 只能加速同架构客户机，因此 ARM64 客户机**没有硬件加速可用**，实际速度显著低于同配置的真实开发板。

这带来两个后果，报告里必须写清：

1. **绝对值不代表实板**。5 秒是在比实板慢数倍的模拟器里达成的，实板只会更快，但这个推论需要对照实验支撑（见路线图第 3 周）。
2. **可比较的是相对变化**。同一台机器、同一 QEMU 版本、同一参数下的优化前后对比是可靠的，跨机器对比不可靠。

启动时间的计时边界：从 `qemu-system-aarch64` 进程创建开始，到串口出现 `login:` 为止。包含 QEMU 自身启动开销与内核启动，不含人工登录耗时。内核态耗时另行从 `printk` 时间戳中单独提取，用于分析各阶段占比。

## 三、环境要求

- 构建主机：Linux，本项目实测环境为 **WSL 3.0.5 + Ubuntu 24.04（noble）**
- 宿主依赖：`bc binutils build-essential bzip2 cpio file flex bison g++ gawk git libncurses-dev libssl-dev patch perl python3 rsync unzip wget`
- Buildroot：**2026.02.x LTS**（版本由 `buildroot.version` 固定，脚本首次运行自动解析最新补丁版并写回）
- QEMU：`qemu-system-aarch64`（Ubuntu 包 `qemu-system-arm`），实测 8.2.2

自检：

```bash
./scripts/env_check.sh
```

### 为什么不用 `wsl --install -d Ubuntu`

该命令需要先拉取发行版清单（`DistributionInfo.json`，托管在 GitHub raw），国内网络经常直接 `WININET_E_CONNECTION_RESET`，装完 WSL 本体却装不上发行版。本项目改用官方 base rootfs 导入，不依赖任何在线清单：

```bash
# Windows 侧，下载约 29 MB
curl.exe -L -o C:\WSL\_dl\ubuntu-base.tar.gz ^
  https://mirrors.tuna.tsinghua.edu.cn/ubuntu-cdimage/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz
wsl --import Ubuntu-24.04 C:\WSL\Ubuntu-24.04 C:\WSL\_dl\ubuntu-base.tar.gz --version 2

# 在 WSL 内以 root 执行一次性配置（换源、装依赖、建普通用户、设默认用户）
wsl -d Ubuntu-24.04 -u root -- bash /mnt/c/Users/30748/projects/edge-linux-min/scripts/provision-wsl.sh
wsl --shutdown
```

`provision-wsl.sh` 幂等，可重复执行。它建的用户默认叫 `dev`，免密 `sudo`（个人开发机的常规取舍，需要密码就 `sudo passwd dev` 并删掉 `/etc/sudoers.d/90-dev-nopasswd`）。

### WSL 下的两个坑（务必先处理）

1. **不要在 `/mnt/c` 上构建**。WSL2 访问 Windows 盘走 drvfs，创建数万个小文件时元数据开销极大，全量构建会慢 2–3 倍。仓库本身留在 Windows 盘便于编辑和 git 没问题，把构建输出挪到 WSL 原生文件系统：

   ```bash
   echo 'export OUT_DIR=$HOME/work/output' >> ~/.bashrc
   ```

   下载缓存同理，默认已指向 `~/work/dl`。

2. **行尾必须是 LF**。Windows 端编辑器若存成 CRLF，脚本会报 `bash\r: No such file or directory`。仓库已在 `.gitattributes` 里强制 `*.sh text eol=lf`，克隆后不会出问题；但如果你在 Windows 上直接新建脚本文件，先确认用 LF 保存。

## 四、快速开始

```bash
# 1. 自检宿主环境
./scripts/env_check.sh

# 2. 首次构建基线（约 20–40 分钟，含交叉工具链，需联网）
./scripts/build.sh

# 3. 交互式启动（Ctrl-A X 退出）
./scripts/run.sh

# 4. 采集基线数据：镜像体积 / 启动时间 / 常驻内存
./scripts/collect_baseline.sh

# 5. 验证功能底线：MQTT 端到端上报（需要宿主装 mosquitto）
sudo apt install -y mosquitto mosquitto-clients
ROUND=v6 ./scripts/test-mqtt.sh
```

### 每轮裁剪必须用独立输出目录

```bash
ROUND=v1 ./scripts/build.sh          # 输出到 ~/work/output-v1
ROUND=v1 ./scripts/collect_baseline.sh
```

原因见 [docs/pitfalls.md](docs/pitfalls.md) 第 6 条：Buildroot 增量构建不会删除上一轮装进 `output/target/` 的文件。在同一目录里反复改配置再测，测到的是「历史并集」，不是当前配置。

代价是每轮多约 15 分钟构建和一倍磁盘（约 14 GB/轮）。换来的是测量可信、产物可并存、随时能重测。**这是本项目最容易翻车的地方，宁慢勿假。**

改配置：

```bash
make -C "$BUILDROOT_DIR" O="$PWD/output" BR2_EXTERNAL="$PWD" menuconfig
```

`BUILDROOT_DIR` 默认 `~/work/buildroot`，`BR2_DL_DIR` 默认 `~/work/dl`（下载缓存，多份构建目录共用，省数 GB 重复下载）。

## 五、目录结构

```
.
├── external.desc            # 本仓库作为 BR2_EXTERNAL 树的标识
├── external.mk
├── Config.in                # 自定义包的 Kconfig 入口（当前为空）
├── buildroot.version        # 固定的 Buildroot 标签（脚本首次运行写回）
├── configs/                 # 本项目 defconfig（从上游复制后修改）
├── board/qemu-aarch64/
│   └── overlay/             # 根文件系统 overlay：init 脚本、MQTT 客户端启动项
├── scripts/
│   ├── lib.sh               # 公共路径与函数
│   ├── provision-wsl.sh     # WSL 一次性配置：换源、依赖、普通用户、默认用户
│   ├── env_check.sh         # 宿主环境自检
│   ├── build.sh             # 解析版本 → 拉源码 → 构建（全量日志入 logs/）
│   ├── run.sh               # 交互式启动
│   ├── qemu_session.py      # 串口会话：按模式等待 + 打时间戳 + 发送命令
│   ├── measure_boot.sh      # 启动时间测量（多次取中位数）
│   ├── measure_mem.sh       # 常驻内存测量
│   └── collect_baseline.sh  # 汇总：体积 + 启动 + 内存
├── docs/
│   ├── baseline.md          # 基线数据表（所有对比的起点）
│   ├── decision-table.md    # 裁剪决策表 —— 本项目真正的作品本体
│   └── pitfalls.md          # 踩坑记录
├── logs/                    # 原始日志，随提交入库
└── output/                  # 构建产物（不入库）
```

## 六、三周路线图

| 阶段 | 目标 | 产出 |
| --- | --- | --- |
| 第 0 周 | 跑通基线，采集初始三项数据 | 基线数据表、首次提交 |
| 第 1 周 | 包裁剪 / 内核裁剪 / init 选择，三轮 | 裁剪决策表 v1 |
| 第 2 周 | 加 MQTT 端到端上报、启动优化、文件系统对比 | 决策表 v2、优化前后对比 |
| 第 3 周 | 录屏 + 在线 demo + 报告 + Release | 六项交付物齐备 |

## 七、已知限制

- QEMU 与实板差异：驱动模型、时钟、内存延迟、缓存层级均不同，绝对性能不可迁移。
- `virt` 机器无真实 bootloader 阶段，本项目不覆盖 U-Boot 移植。
- 无 swap、单核、128 MB 是人为压低的约束，真实产品不必如此苛刻。
- 在线 demo（ttyd）如开放公网终端，必须做命令白名单与只读沙箱，且必须同时提供录屏兜底。

## 八、红线

1. 不上传任何厂商资料（规格书、原理图、内部文档、BIOS）到公开仓库或公开报告。**这是法律问题。**
2. 不伪造项目归属。如实写「个人项目 / 自选课题」。
3. 不做一次性 push，迭代过程要留在提交历史里。

## 九、许可

代码与配置：MIT。文档：CC BY 4.0。
