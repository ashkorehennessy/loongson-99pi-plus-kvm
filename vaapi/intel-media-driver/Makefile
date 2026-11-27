include $(TOPDIR)/rules.mk

PKG_NAME:=intel-media-driver
PKG_VERSION:=26.2.4
PKG_RELEASE:=1

PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=https://github.com/intel/media-driver/archive/intel-media-$(PKG_VERSION).tar.gz?
PKG_HASH:=a23185fca05c8fa8bdec09ea9ee8a20361163c87035ec978de4e2bb048a55534
PKG_BUILD_DIR:=$(BUILD_DIR)/media-driver-intel-media-$(PKG_VERSION)

PKG_LICENSE:=MIT AND BSD-3-Clause
PKG_LICENSE_FILES:=LICENSE.md

CMAKE_BINARY_SUBDIR:=build

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/intel-media-driver
  SECTION:=libs
  CATEGORY:=Libraries
  SUBMENU:=Video
  TITLE:=Intel VAAPI Media Driver (iHD, Gen11/Jasper Lake)
  URL:=https://github.com/intel/media-driver
  DEPENDS:=@x86_64 +libva-drm +intel-gmmlib +libdrm +libdrm-intel +libpciaccess +libstdcpp
endef

define Package/intel-media-driver/description
  Intel Media Driver for VAAPI (iHD_drv_video.so), trimmed to Gen11
  (Ice Lake / Jasper Lake N5105) for fast builds and small router footprint.
endef

TARGET_CPPFLAGS += \
	-DGMM_LIB_DLL \
	-I$(STAGING_DIR)/usr/include/igdgmm \
	-I$(STAGING_DIR)/usr/include/igdgmm/GmmLib \
	-I$(STAGING_DIR)/usr/include/igdgmm/GmmLib/inc \
	-I$(STAGING_DIR)/usr/include/igdgmm/inc \
	-I$(STAGING_DIR)/usr/include/igdgmm/inc/common \
	-I$(STAGING_DIR)/usr/include/igdgmm/util

CMAKE_OPTIONS += \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_LIBDIR=lib \
	-DLIBVA_DRIVERS_PATH=/usr/lib/dri \
	-DBUILD_SHARED_LIBS=ON \
	-DINSTALL_DRIVER_SYSCONF=OFF \
	-DMEDIA_BUILD_FATAL_WARNINGS=OFF \
	-DMEDIA_RUN_TEST_SUITE=OFF \
	-DENABLE_KERNELS=ON \
	-DENABLE_NONFREE_KERNELS=ON \
	-DBUILD_CMRTLIB=OFF \
	-DGEN8=OFF \
	-DGEN9=OFF \
	-DGEN11=ON \
	-DGEN12=OFF \
	-DMTL=OFF \
	-DARL=OFF \
	-DBMG=OFF \
	-DLNL=OFF \
	-DNVL=OFF \
	-DCRI=OFF \
	-DPTL=OFF

define Package/intel-media-driver/install
	$(INSTALL_DIR) $(1)/usr/lib/dri
	$(INSTALL_BIN) $(PKG_INSTALL_DIR)/usr/lib/dri/iHD_drv_video.so $(1)/usr/lib/dri/
endef

$(eval $(call BuildPackage,intel-media-driver))
