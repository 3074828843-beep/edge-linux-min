# board/qemu-aarch64/overlay

Buildroot 的 `BR2_ROOTFS_OVERLAY` 会把这里的目录树**覆盖**到根文件系统上。用途：

- 放自启动脚本：`etc/init.d/S50mqtt`（S 后两位数字决定启动顺序）
- 放配置文件：`etc/mosquitto.conf`、`etc/network/interfaces`
- 放测量辅助脚本：`usr/bin/wb-report`

## 使用方式

在 defconfig 里指定（绝对路径，或用 `$(BR2_EXTERNAL_EDGE_MIN_PATH)` 前缀）：

```
BR2_ROOTFS_OVERLAY="$(BR2_EXTERNAL_EDGE_MIN_PATH)/board/qemu-aarch64/overlay"
```

## 注意

1. overlay 里的文件权限会被保留，脚本进仓库前先 `chmod +x`，否则在目标系统里没有执行权限。
2. 不要在这里放体积大的文件——它直接加到镜像里，会和「最小系统」的目标打架。
3. 启动脚本必须能容忍失败：初始化顺序调整阶段，MQTT 服务端可能还没起来，脚本要在失败后重试而不是直接退出（`while ! ... ; do sleep 1; done`）。
