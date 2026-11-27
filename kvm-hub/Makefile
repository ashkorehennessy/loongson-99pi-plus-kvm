include $(TOPDIR)/rules.mk

PKG_NAME:=loongson-kvm-hub
PKG_VERSION:=0.4.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=OpenAI Codex <codex@openai.com>

include $(INCLUDE_DIR)/package.mk

define Package/loongson-kvm-hub
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=N5105 Cascade KVM Hub with Intel VAAPI H.264 transcoding
  DEPENDS:=@x86_64 +libwebsockets-full +kvm-ffmpeg-vaapi +intel-media-driver
endef

define Package/loongson-kvm-hub/description
  Cascade KVM gateway for N5105 OpenWrt/ImmortalWrt routers. Takes exclusive
  ownership of a Loongson 99Pi Plus edge node, hardware-transcodes its LAN
  MJPEG stream into low-latency fMP4 H.264 via Intel VAAPI, and proxies
  control and audio over a single WebSocket port.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) ../kvm/src/kvm_protocol.h $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) \
		-I$(PKG_BUILD_DIR) \
		-I$(STAGING_DIR)/usr/include/kvm-ffmpeg \
		-o $(PKG_BUILD_DIR)/kvm-hub \
		$(PKG_BUILD_DIR)/main.c \
		$(PKG_BUILD_DIR)/transcoder.c \
		$(TARGET_LDFLAGS) \
		-L$(STAGING_DIR)/usr/lib/kvm-hub \
		-Wl,-rpath,/usr/lib/kvm-hub \
		-lwebsockets -lavformat -lavcodec -lavfilter -lavutil -lswscale -lpthread
endef

define Package/loongson-kvm-hub/conffiles
/etc/config/kvm-hub
endef

define Package/loongson-kvm-hub/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/kvm-hub $(1)/usr/sbin/kvm-hub

	$(INSTALL_DIR) $(1)/www/kvm
	$(CP) ./files/www/kvm/* $(1)/www/kvm/

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/kvm-hub $(1)/etc/config/kvm-hub

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/kvm-hub $(1)/etc/init.d/kvm-hub
endef

$(eval $(call BuildPackage,loongson-kvm-hub))
