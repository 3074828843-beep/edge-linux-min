# A/B 双槽 OTA 与启动回滚（v9 分支）

> 目标：把系统从「一次烧录、跑到底」升级成「双槽 + 状态机 + 失败自动回退」。
> 这层价值在**逻辑**（断电安全、校验、原子切换、回滚）而不是绝对性能数字——这些逻辑
> 迁到任何真实板子上都成立；但 QEMU 里的绝对时间/IO 行为不能外推实板。

## 一、它做了什么（一句话）

QEMU 不再用 `-kernel` 直接引导，而是 `-bios u-boot.bin` 走真实上电路径：
**U-Boot → boot.scr（选槽/计数/回滚）→ 槽内 /boot/Image.gz → rootfs(/dev/vda2|vda3)**。
升级时 `wb-ota` 把签名镜像写到未运行的槽，校验通过后改 U-Boot 环境变量切换；
新槽启动后要 MQTT 上报成功才写「确认标记」，否则启动 3 次失败自动回滚旧槽。

## 二、磁盘布局（GPT，sdcard-ab.img）

| 分区 | 内容 | 大小 | 说明 |
| --- | --- | --- | --- |
| p1 `boot` | FAT：`boot.scr`、`uboot-env.bin`、`slot_a.ok` / `slot_b.ok` | 2 MB | bootloader 可见状态全在这（env + 确认标记） |
| p2 `rootfs_a` | ext4：`/boot/Image.gz` + 完整 rootfs | 8 MB | A 槽（整包：内核+rootfs） |
| p3 `rootfs_b` | 同上 | 8 MB | B 槽 |

U-Boot 自身（`u-boot.bin`，1.44 MB）由 QEMU `-bios` 加载，不进磁盘；实板应烧进 flash 引导分区。

## 三、启动流程与状态机

U-Boot 环境变量（存 p1 FAT 的 `uboot-env.bin`，8 KB，CRC32 保护）：

| 变量 | 含义 |
| --- | --- |
| `active` | A 或 B，当前应启动的槽 |
| `tries` | 当前槽「未确认」状态下已尝试启动次数 |
| `limit` | 3，未确认时最多尝试次数，超过就回滚另一槽 |
| `bootdelay=0` | 无人值守设备不等「Hit any key」 |

启动脚本 `board/qemu-aarch64/uboot/boot.cmd` 的逻辑：

1. 按 `active` 选槽分区 p2/p3 与标记文件 `slot_a.ok`/`slot_b.ok`
2. 读 p1 上该槽标记：
   - 存在 → 已确认：`tries` 非 0 则清零，`saveenv`
   - 不存在 → 未确认：`tries+1`；若 `tries >= limit` 则 **回滚**到另一槽、`tries=0`
3. `load /boot/Image.gz` → `booti`（`fdtcontroladdr` 用 QEMU 传入的 DTB）
4. 装不出内核 → `reset`（QEMU `-no-reboot` 下退出 = 一次失败启动，下次启动继续计数）

确认判据 = **p1 FAT 上 `slot_x.ok` 存在**，由 `wb-report -C` 在 MQTT 上报成功后创建；
所以「已确认」的语义是「系统真的能干活」，而不是「内核起来了」。

### 为什么确认标记放 p1、不放槽内 rootfs（实测踩出来的）

最初标记是槽内 `/etc/slot_ok`。断电注入测试发现：断电后重启，内核能靠 ext4 journal
回放恢复出该文件（`EXT4-fs (vda2): recovery complete`），但 **U-Boot 的 ext4 驱动不回放
journal**，它读到的仍是旧状态 → 已确认的槽被判成未确认，反复计 tries 最终把好好的槽回滚掉。
p1 FAT 没有日志，U-Boot 与 Linux 看到同一份状态，所以 bootloader 可见状态统一放 p1。

### 状态迁移示例（回滚场景实测序列）

`A 已确认；升级到 B（B 内容空 ext4、签名合法）`

| 启动 # | 开工状态 | 脚本动作 | 结果 |
| --- | --- | --- | --- |
| 1 | active=B tries=0 | 未确认 → tries=1 | 空盘无内核 → reset 退出 |
| 2 | tries=1 | → tries=2 | reset 退出 |
| 3 | tries=2 | → tries=3 | reset 退出 |
| 4 | tries=3 ≥ limit | **ROLLBACK→A**，tries=0 | A 已确认 → 正常到登录 |

## 四、升级流程（wb-ota）

`wb-ota`（自研，静态 97 KB，内置 SHA-256 / SHA-512 / Ed25519 验签，无外部依赖）：

1. 读 `/proc/cmdline` 的 `root=/dev/vdaN` 反推运行槽 → 目标 = 另一侧分区
2. HTTP GET `update.img`（8 MB 镜像 + 64 B Ed25519 签名），**边下边写目标分区、同时算 SHA256**；写完 `fsync`
3. 验签：`Ed25519(sha256(镜像))` 用 `/etc/ota.pub`（测试密钥在 `package/wb-ota/keys/`，非生产）
   - 失败：不改 `active`，退出非 0（目标槽内容作废，下次升级覆盖）
4. 挂 p1 FAT：删目标槽旧确认标记 → 改 `uboot-env.bin`（`active=目标`、`tries=0`，重算 CRC32，
   写临时文件→`fsync`→`rename` 覆盖→目录 fsync）
5. 退出，由调用方 reboot。新槽启动后未确认，最多试 3 次；MQTT 成功 `wb-report -C` 才确认

签名在宿主侧做：`./scripts/ota-sign.sh <rootfs.ext2> <update.img>`（openssl Ed25519）。
客户机里只有验签实现（签名不需要私钥，验签代码不到 10 KB）。

## 五、代价（相对 v8 基线）

| 指标 | v8（QEMU 直接 -kernel） | v9 A/B | 变化 |
| --- | --- | --- | --- |
| 单槽内容（Image.gz + rootfs） | 4 429 KB（3 738 + 691） | **4 572 KB**（3 783 + 789） | +143 KB（wb-ota 97 KB + vfat/NLS + 内核增量） |
| **flash 内容口径** | **4 429 KB** | **10 562 KB**（2×4 572 + U-Boot 1 407 + boot 11） | **+138%** |
| 分区口径（sdcard-ab.img） | — | **19 476 KB**（2M + 8M + 8M + GPT/对齐） | — |
| 启动到登录 | 933 ms（干净构建 5 样本） | **1 059–1 117 ms**（测试矩阵 7 次观测） | +0.13–0.18 s（含 U-Boot 阶段） |
| 常驻内存（MemTotal−MemAvailable） | 9.5 MB | **11.0 MB**（119 608−108 352 kB） | +1.5 MB |
| 升级耗时（8.39 MB，TCG） | — | **≈0.42 s**（下载+写+SHA256+Ed25519+改 env） | — |

说明：
- 「flash 内容口径」= 两槽内容 + U-Boot 二进制 + boot.scr + env；分区口径另含 ext4/分区空洞，
  两个数都写，不拿空洞当优化。
- 启动时间与 v8 不是同一引导链（多了 U-Boot 0.2–0.3 s），**不做严格同窗口 A/B**，只给观测范围。
- 内存比 v8 高是因为内核 vfat/NLS、wb-ota、镜像更大；`free` 显示 8 MB used（含 page cache 口径差）。

## 六、测试矩阵（`scripts/ab_test.py`，72/72 断言通过）

| 组 | 场景 | 断言数 | 关键点 |
| --- | --- | --- | --- |
| 1 正常升级 | A 确认 → wb-ota → 重启进 B → MQTT 确认 B → 重启 | 12 | 选槽、`root=/dev/vda3`、未确认→确认、tries 清零 |
| 2 坏镜像拒绝 | 错误密钥签名 / 载荷 1 bit 翻转 / 截断 | 11 | 全部 rc≠0；active 不被污染；之后正确镜像可覆盖重装 |
| 3 启动失败回滚 | 空 ext4 + 合法签名，3 次失败后回滚 | 16 | tries=1→2→3 持久化；第 4 次 ROLLBACK 到 A 并正常启动 |
| 4 断电注入 | 5 个时点 SIGKILL QEMU | 33 | 见下表 |

断电注入点（`WB_OTA_FAULT=<point>` 环境变量让 wb-ota 到点挂起，测试脚本看到串口
`FAULT` 行后 `kill -9` QEMU；磁盘用 `cache=directsync`，否则宿主 page cache 会把
未落盘的写「补上」，断电测试全假通过）：

| 注入点 | 位置 | 拔电后重启结果（实测） |
| --- | --- | --- |
| `download-mid` | 已写 1 MiB，下载中 | 仍启动 A（已确认）；重下发成功 |
| `after-write` | 目标槽写完+fsync，验签前 | 仍启动 A；重下发成功 |
| `after-verify` | 验签通过，改 env 前 | 仍启动 A；重下发成功 |
| `env-tmp` | 新 env 写完临时文件，rename 前 | 仍启动 A；旧 env 未损坏 |
| `after-env` | rename+fsync 完成 | 启动 B（新槽，tries=1） |

**任何时点断电都不会出现「两槽都不可用」**：env 切换前 active 指向旧槽；切换后新槽内容已
完整写完并验签（切换本身靠 rename + dir fsync 保证原子性）。

## 七、测试过程中抓到的真问题（都已修）

1. **U-Boot 不回放 ext4 journal** → 确认标记断电后消失（设计问题，见第三节）→ 标记移到 p1 FAT。
2. **ext4 新建文件只 fsync 文件不够**（确认标记还是 `/etc/slot_ok` 时）：目录项未落盘，
   掉电后文件丢失 → 加上了目录 fsync（最终方案已不需要）。
3. **Windows Python 改文件产生 CRLF**：`env.txt` 被写成 CRLF → 构建出 `active=A\r` →
   hush `test "${active}" = "A"` 静默判假 → 脚本走错分支（A 槽却用 p3）。
   教训：跨 OS 编辑后必须按字节检查 CRLF；报错是「谜之选错槽」，不是语法错误。
4. **串口日志 UTF-8 被 chunk 截断**：`data.decode(errors=replace)` 每次 recv 单独解，
   多字节中文被拆成 U+FFFD，断言匹配不上 → 改增量解码器。

## 八、已知限制（必须写进报告）

| 项 | 现状 | 生产要补 |
| --- | --- | --- |
| bootloader 自身完整性 | U-Boot / boot.scr / env **未验签** | 签名 FIT 或 verified boot；攻破 p1 即可绕过用户态验签 |
| env 冗余 | 单份 `uboot-env.bin`（CRC 保护）；写坏则退回内置默认 env（active=A） | `CONFIG_ENV_REDUNDANT` 双份 env |
| 下载 | HTTP 明文、无断点续传；中断后重跑覆盖目标槽 | HTTPS / 断点续传 / 重试退避 |
| 签名密钥 | 仓库内测试密钥（非生产） | 私钥入 HSM/离线、轮换公钥（本设计未做密钥轮换） |
| 分区空洞 | 槽 8 MB，内容 4.57 MB | 可按内容收紧或换 squashfs（会失去可写根） |
| QEMU 边界 | `-bios` 加载、virtio-mmio、kill-9+directsync 模拟掉电 | 实板需烧 bootloader 分区；真实 eMMC/SD 控制器缓存/坏块行为未覆盖 |
| 升级粒度 | 整包（内核+rootfs）切换，不能只升级 rootfs | 如需内核共享+A/B rootfs 是另一方案（flash 约 6.7 MB） |

## 九、复现

```bash
# 1. 干净构建（约 21 分钟，含 musl 工具链 + U-Boot 2026.01）
DEFCONFIG=edge_min_aarch64_ab_defconfig ROUND=abfinal ./scripts/build.sh

# 2. 测试矩阵（自起 mosquitto + http.server，约 3–5 分钟）
OUT_DIR=~/work/output-abfinal ./scripts/ab_test.py
# 或只跑一组：--only rollback / normal / reject / powercut

# 3. 手工体验
OUT_DIR=~/work/output-abfinal ./scripts/qemu_session.py boot --boot uboot \
    --images ~/work/output-abfinal/images --log logs/ab/manual.log
```

关键文件：
- `configs/edge_min_aarch64_ab_defconfig`：A/B 分支 defconfig（基于 v8，加 U-Boot / wb-ota / vfat）
- `board/qemu-aarch64/uboot/{boot.cmd,env.txt,qemu_arm64_ab.config}`：启动脚本、初始 env、U-Boot 片段
- `board/qemu-aarch64/{genimage-ab.cfg,post-image-ab.sh}`：GPT 整盘组装
- `package/wb-ota/`：OTA 客户端（含自研 SHA256/SHA512/Ed25519 验签）
- `scripts/{ota-sign.sh,ab_test.py}`：宿主签名工具与测试矩阵
