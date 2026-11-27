include $(TOPDIR)/rules.mk

PKG_NAME:=libva-drm
PKG_VERSION:=2.24.1
PKG_RELEASE:=1

PKG_SOURCE:=libva-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=https://github.com/intel/libva/archive/$(PKG_VERSION).tar.gz?
PKG_HASH:=0b4a3649ee8d683b9cce2ef094df4fb039d276c0cef7e49337c43d3b297b9f42
PKG_BUILD_DIR:=$(BUILD_DIR)/libva-$(PKG_VERSION)

PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=COPYING

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/meson.mk

define Package/libva-drm
  SECTION:=libs
  CATEGORY:=Libraries
  SUBMENU:=Video
  TITLE:=Video Acceleration API (DRM-only, minimal)
  URL:=https://intel.github.io/libva/
  DEPENDS:=+libdrm
endef

define Package/libva-drm/description
  Minimal DRM-only VA-API runtime library without Wayland or X11 dependencies,
  built for headless Intel VAAPI transcoding on N5105 KVM Hub.
endef

MESON_ARGS += \
	-Ddisable_drm=false \
	-Dwith_x11=no \
	-Dwith_glx=no \
	-Dwith_wayland=no \
	-Dwith_win32=no \
	-Dwith_legacy= \
	-Ddriverdir=/usr/lib/dri \
	-Denable_docs=false

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/va
	$(CP) $(PKG_INSTALL_DIR)/usr/include/va/*.h $(1)/usr/include/va/
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/libva*.so* $(1)/usr/lib/
	$(INSTALL_DIR) $(1)/usr/lib/pkgconfig
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/pkgconfig/libva*.pc $(1)/usr/lib/pkgconfig/
endef

define Package/libva-drm/install
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/libva*.so* $(1)/usr/lib/
endef

$(eval $(call BuildPackage,libva-drm))
