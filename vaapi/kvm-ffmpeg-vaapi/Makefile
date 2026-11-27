include $(TOPDIR)/rules.mk

PKG_NAME:=kvm-ffmpeg-vaapi
PKG_VERSION:=6.1.4
PKG_RELEASE:=1

PKG_SOURCE:=ffmpeg-$(PKG_VERSION).tar.xz
PKG_SOURCE_URL:=https://ffmpeg.org/releases/
PKG_HASH:=a231e3d5742c44b1cdaebfb98ad7b6200d12763e0b6db9e1e2c5891f2c083a18
PKG_BUILD_DIR:=$(BUILD_DIR)/kvm-ffmpeg-$(PKG_VERSION)

PKG_LICENSE:=LGPL-2.1-or-later
PKG_LICENSE_FILES:=COPYING.LGPLv2.1

include $(INCLUDE_DIR)/package.mk

define Package/kvm-ffmpeg-vaapi
  SECTION:=libs
  CATEGORY:=Libraries
  SUBMENU:=Video
  TITLE:=Private trimmed FFmpeg/libav with Intel VAAPI for KVM Hub
  URL:=https://ffmpeg.org/
  DEPENDS:=@x86_64 +libva-drm +libdrm +zlib +libpthread
endef

define Package/kvm-ffmpeg-vaapi/description
  Minimal private FFmpeg libraries and kvm-ffmpeg CLI installed under
  /usr/lib/kvm-hub, with MJPEG decode, VAAPI H.264 encode, and fMP4 muxing
  enabled without conflicting with OpenWrt system ffmpeg.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(TAR) -xf $(DL_DIR)/$(PKG_SOURCE) -C $(PKG_BUILD_DIR) --strip-components=1
endef

define Build/Configure
	( cd $(PKG_BUILD_DIR); \
	  PKG_CONFIG_PATH="$(STAGING_DIR)/usr/lib/pkgconfig:$(STAGING_DIR)/usr/share/pkgconfig" \
	  PKG_CONFIG_LIBDIR="$(STAGING_DIR)/usr/lib/pkgconfig:$(STAGING_DIR)/usr/share/pkgconfig" \
	  ./configure \
		--enable-cross-compile \
		--cross-prefix="$(TARGET_CROSS)" \
		--arch="$(ARCH)" \
		--target-os=linux \
		--prefix=/usr \
		--libdir=/usr/lib/kvm-hub \
		--shlibdir=/usr/lib/kvm-hub \
		--incdir=/usr/include/kvm-ffmpeg \
		--pkg-config=pkg-config \
		--cc="$(TARGET_CC)" \
		--cxx="$(TARGET_CXX)" \
		--ar="$(TARGET_AR)" \
		--ranlib="$(TARGET_RANLIB)" \
		--strip="$(TARGET_STRIP)" \
		--extra-cflags="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS)" \
		--extra-ldflags="$(TARGET_LDFLAGS) -Wl,-rpath,/usr/lib/kvm-hub" \
		--enable-shared \
		--disable-static \
		--disable-doc \
		--disable-debug \
		--disable-autodetect \
		--disable-programs \
		--enable-ffmpeg \
		--disable-everything \
		--disable-avdevice \
		--disable-swresample \
		--disable-postproc \
		--enable-avcodec \
		--enable-avformat \
		--enable-avutil \
		--enable-swscale \
		--enable-avfilter \
		--enable-network \
		--enable-zlib \
		--enable-vaapi \
		--enable-protocol=file,pipe,http,tcp \
		--enable-demuxer=mjpeg,mpjpeg,image2pipe \
		--enable-parser=mjpeg,h264 \
		--enable-decoder=mjpeg \
		--enable-hwaccel=mjpeg_vaapi \
		--enable-encoder=h264_vaapi \
		--enable-muxer=mp4,h264,null \
		--enable-bsf=h264_mp4toannexb,extract_extradata \
		--enable-filter=format,hwupload,scale,scale_vaapi,fps,null \
		--disable-x86asm \
	)
endef

define Build/Compile
	+$(MAKE) $(PKG_JOBS) -C $(PKG_BUILD_DIR)
	+$(MAKE) -C $(PKG_BUILD_DIR) DESTDIR="$(PKG_INSTALL_DIR)" install
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/kvm-ffmpeg
	$(CP) $(PKG_INSTALL_DIR)/usr/include/kvm-ffmpeg/* $(1)/usr/include/kvm-ffmpeg/
	$(INSTALL_DIR) $(1)/usr/lib/kvm-hub
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/kvm-hub/lib*.so* $(1)/usr/lib/kvm-hub/
	$(INSTALL_DIR) $(1)/usr/lib/kvm-hub/pkgconfig
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/kvm-hub/pkgconfig/*.pc $(1)/usr/lib/kvm-hub/pkgconfig/
endef

define Package/kvm-ffmpeg-vaapi/install
	$(INSTALL_DIR) $(1)/usr/lib/kvm-hub
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/kvm-hub/lib*.so* $(1)/usr/lib/kvm-hub/
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_INSTALL_DIR)/usr/bin/ffmpeg $(1)/usr/bin/kvm-ffmpeg
endef

$(eval $(call BuildPackage,kvm-ffmpeg-vaapi))
