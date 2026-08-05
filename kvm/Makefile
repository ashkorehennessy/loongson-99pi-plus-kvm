include $(TOPDIR)/rules.mk

PKG_NAME:=loongson-kvm
PKG_VERSION:=0.1.0
PKG_RELEASE:=21

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=OpenAI Codex <codex@openai.com>

include $(INCLUDE_DIR)/package.mk

define Package/loongson-kvm
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=99Pi Plus KVM bridge and web UI
  DEPENDS:=+libwebsockets-full +ustreamer
endef

define Package/loongson-kvm/description
  WebSocket-to-CH9329/ESP32 UART KVM bridge for the Loongson 2K0300 99Pi Plus.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -I$(PKG_BUILD_DIR) \
		-o $(PKG_BUILD_DIR)/kvm-daemon \
		$(PKG_BUILD_DIR)/main.c \
		$(TARGET_LDFLAGS) -lwebsockets -lpthread
endef

define Package/loongson-kvm/conffiles
/etc/config/kvm
endef

define Package/loongson-kvm/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/kvm-daemon $(1)/usr/sbin/kvm-daemon
	$(INSTALL_BIN) ./files/usr/sbin/kvm-video-profile $(1)/usr/sbin/kvm-video-profile

	$(INSTALL_DIR) $(1)/www/kvm
	$(CP) ./files/www/kvm/* $(1)/www/kvm/

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/kvm $(1)/etc/config/kvm

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/kvm $(1)/etc/init.d/kvm
	$(INSTALL_BIN) ./files/etc/init.d/kvm-video $(1)/etc/init.d/kvm-video
endef

define Package/loongson-kvm/postinst
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ]; then
	/etc/init.d/kvm enabled || /etc/init.d/kvm enable
	/etc/init.d/kvm-video enabled || /etc/init.d/kvm-video enable
fi
exit 0
endef

$(eval $(call BuildPackage,loongson-kvm))
