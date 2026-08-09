include $(TOPDIR)/rules.mk

PKG_NAME:=loongson-kvm
PKG_VERSION:=0.3.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only AND LGPL-2.1-or-later
PKG_MAINTAINER:=OpenAI Codex <codex@openai.com>
PKG_BUILD_DEPENDS:=alsa-lib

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
	$(TARGET_CC) $(TARGET_CFLAGS) -I$(PKG_BUILD_DIR) \
		-o $(PKG_BUILD_DIR)/kvm-audio \
		$(PKG_BUILD_DIR)/audio.c \
		$(TARGET_LDFLAGS) -Wl,-rpath,/usr/lib/kvm \
		-lwebsockets -lasound -lpthread
endef

define Package/loongson-kvm/conffiles
/etc/config/kvm
endef

define Package/loongson-kvm/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/kvm-daemon $(1)/usr/sbin/kvm-daemon
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/kvm-audio $(1)/usr/sbin/kvm-audio
	$(INSTALL_BIN) ./files/usr/sbin/kvm-video-profile $(1)/usr/sbin/kvm-video-profile
	$(INSTALL_DIR) $(1)/usr/lib/kvm
	$(CP) $(STAGING_DIR)/usr/lib/libasound.so.2.0.0 $(1)/usr/lib/kvm/
	$(LN) libasound.so.2.0.0 $(1)/usr/lib/kvm/libasound.so.2
	$(INSTALL_CONF) ./files/usr/lib/kvm/alsa.conf $(1)/usr/lib/kvm/alsa.conf

	$(INSTALL_DIR) $(1)/www/kvm
	$(CP) ./files/www/kvm/* $(1)/www/kvm/

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/kvm $(1)/etc/config/kvm

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/kvm $(1)/etc/init.d/kvm
	$(INSTALL_BIN) ./files/etc/init.d/kvm-video $(1)/etc/init.d/kvm-video
endef

$(eval $(call BuildPackage,loongson-kvm))
