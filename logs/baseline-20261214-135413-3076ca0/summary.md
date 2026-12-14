### 基线快照 20261214-135413

| 项 | 值 | 采集口径 |
| --- | --- | --- |
| 提交 | `3076ca0` | git rev-parse --short |
| Buildroot | 2026.02.3 | buildroot.version |
| 内核 | Linux version 6.18.7 | strings Image |
| QEMU | 10.2.0 | qemu-system-aarch64 --version |
| 加速方式 | tcg | x86 宿主模拟 aarch64，无硬件加速 |
| 客户机内存 | 128 MB / 1 核 | qemu -m 128M -smp 1 |
| 根文件系统 | ext4 | — |
| 内核 Image | 3738 KB | stat |
| 根文件系统镜像 | 8192 KB | stat |
| 根文件系统内容 | 1330 KB / 208 个文件 | rootfs.tar 清单 |
| 启动到 login（中位数） | 1049 ms | measure_boot.sh，5 次有效样本 |
| 常驻内存 used | 10 MB (10364 kB) | MemTotal(118784 kB) - MemAvailable |

原始数据：`sizes.txt`、`boot.txt`、`mem.txt`；串口日志见 `logs/`。
