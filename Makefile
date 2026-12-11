# 薄封装：真正的逻辑都在 scripts/ 里，便于单独调试与复用。
SHELL := /bin/bash

.DEFAULT_GOAL := help

.PHONY: help env build run menu baseline boot mem save-defconfig clean mrproper

help: ## 显示可用目标
	@grep -hE '^[a-z-]+:.*?## ' $(MAKEFILE_LIST) \
		| awk -F':.*?## ' '{printf "  \033[36m%-16s\033[0m %s\n", $$1, $$2}'

env: ## 宿主环境自检
	@./scripts/env_check.sh

build: ## 拉取固定版本 Buildroot 并构建
	@./scripts/build.sh

run: ## 交互式启动 QEMU（Ctrl-A X 退出）
	@./scripts/run.sh

menu: ## 打开 menuconfig（改完记得跑 make save-defconfig）
	@. ./scripts/lib.sh && make -C "$$BUILDROOT_DIR" O="$$OUT_DIR" \
		BR2_EXTERNAL="$$ROOT" BR2_DL_DIR="$$BR2_DL_DIR" menuconfig

save-defconfig: ## 把当前 .config 存回 configs/ 并命名，作为可复现的输入
	@. ./scripts/lib.sh && \
		mkdir -p configs && \
		make -C "$$BUILDROOT_DIR" O="$$OUT_DIR" BR2_EXTERNAL="$$ROOT" \
			savedefconfig && \
		cp "$$OUT_DIR/defconfig" "configs/$${NAME:-edge_min_aarch64_defconfig}" && \
		echo "已写入 configs/$${NAME:-edge_min_aarch64_defconfig}（提交它，不要提交 output/.config）"

baseline: ## 采集基线：体积 + 启动时间 + 常驻内存
	@./scripts/collect_baseline.sh

boot: ## 仅测启动时间
	@./scripts/measure_boot.sh

mem: ## 仅测常驻内存
	@./scripts/measure_mem.sh

clean: ## 删除构建产物（保留下载缓存，重编译不用重新下载）
	@. ./scripts/lib.sh && make -C "$$BUILDROOT_DIR" O="$$OUT_DIR" clean

mrproper: ## 彻底清理（.config 一并删除）
	@. ./scripts/lib.sh && make -C "$$BUILDROOT_DIR" O="$$OUT_DIR" mrproper
