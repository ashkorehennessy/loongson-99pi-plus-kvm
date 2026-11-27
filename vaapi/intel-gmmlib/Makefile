include $(TOPDIR)/rules.mk

PKG_NAME:=intel-gmmlib
PKG_VERSION:=22.10.1
PKG_RELEASE:=1

PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=https://github.com/intel/gmmlib/archive/intel-gmmlib-$(PKG_VERSION).tar.gz?
PKG_HASH:=33ebb6e65a2617c59f95a9e70ce0cbeca098316cd265345a0f4db5b381f1024c
PKG_BUILD_DIR:=$(BUILD_DIR)/gmmlib-intel-gmmlib-$(PKG_VERSION)

PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=LICENSE.md

CMAKE_BINARY_SUBDIR:=build

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/intel-gmmlib
  SECTION:=libs
  CATEGORY:=Libraries
  SUBMENU:=Video
  TITLE:=Intel Graphics Memory Management Library
  URL:=https://github.com/intel/gmmlib
  DEPENDS:=@x86_64 +libstdcpp
endef

define Package/intel-gmmlib/description
  Device-specific buffer management library for Intel Graphics Runtime and
  Intel Media Driver (VAAPI iHD).
endef

CMAKE_OPTIONS += \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_LIBDIR=lib \
	-DBUILD_SHARED_LIBS=ON \
	-DRUN_TEST_SUITE=OFF \
	-DBUILD_TYPE=Release

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include
	$(CP) $(PKG_INSTALL_DIR)/usr/include/igdgmm $(1)/usr/include/
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/libigdgmm.so* $(1)/usr/lib/
	$(INSTALL_DIR) $(1)/usr/lib/pkgconfig
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/pkgconfig/igdgmm.pc $(1)/usr/lib/pkgconfig/
endef

define Package/intel-gmmlib/install
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/libigdgmm.so* $(1)/usr/lib/
endef

$(eval $(call BuildPackage,intel-gmmlib))
