################################################################################
# wb-report —— 边缘终端的最小 MQTT 3.1.1 发布端
#
# 源码在本仓库内（SITE_METHOD = local），不联网拉取，构建完全离线可复现。
# 用 generic-package 而不是 autotools/cmake：只有一个 .c 文件，直接编译即可，
# 引入一套构建系统只会增加构建时间和理解成本。
################################################################################

WB_REPORT_VERSION = 1.0
WB_REPORT_SITE = $(BR2_EXTERNAL_EDGE_MIN_PATH)/package/wb-report/src
WB_REPORT_SITE_METHOD = local
WB_REPORT_LICENSE = MIT
WB_REPORT_LICENSE_FILES = wb-report.c

# 编译：用 Buildroot 交叉工具链，带上目标 CFLAGS（-Os 由 Buildroot 决定）
# WB_REPORT_STATIC 用于静态链接对比实验：整个系统里只剩 busybox 与 wb-report
# 两个可执行文件，两者都静态化之后 /lib 才能整目录删掉。
WB_REPORT_LINK_FLAGS = $(if $(BR2_PACKAGE_WB_REPORT_STATIC),-static,)

define WB_REPORT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) $(WB_REPORT_LINK_FLAGS) \
		-o $(@D)/wb-report $(@D)/wb-report.c
endef

define WB_REPORT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/wb-report $(TARGET_DIR)/usr/bin/wb-report
endef

$(eval $(generic-package))
