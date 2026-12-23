################################################################################
# wb-ota —— A/B 双槽 OTA 客户端
#
# 源码在本仓库内（SITE_METHOD = local），不联网拉取。
# 密码学（sha256/sha512/ed25519 验签）都是内置实现，见 src/ 头部说明。
################################################################################

WB_OTA_VERSION = 1.0
WB_OTA_SITE = $(BR2_EXTERNAL_EDGE_MIN_PATH)/package/wb-ota/src
WB_OTA_SITE_METHOD = local
WB_OTA_LICENSE = MIT
WB_OTA_LICENSE_FILES = wb-ota.c

WB_OTA_LINK_FLAGS = $(if $(BR2_PACKAGE_WB_OTA_STATIC),-static,)

define WB_OTA_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) $(WB_OTA_LINK_FLAGS) \
		-o $(@D)/wb-ota $(@D)/wb-ota.c $(@D)/sha256.c $(@D)/sha512.c $(@D)/ed25519.c
endef

define WB_OTA_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/wb-ota $(TARGET_DIR)/usr/bin/wb-ota
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_EDGE_MIN_PATH)/package/wb-ota/keys/ota.pub \
		$(TARGET_DIR)/etc/ota.pub
endef

$(eval $(generic-package))
