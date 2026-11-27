# SPDX-License-Identifier: Apache-2.0

include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI support for N5105 Cascade KVM Hub
LUCI_DESCRIPTION:=Configure and monitor the N5105 H.264 VAAPI Cascade KVM Hub.
LUCI_DEPENDS:=+loongson-kvm-hub
LUCI_MAINTAINER:=OpenAI Codex <codex@openai.com>

PKG_LICENSE:=Apache-2.0
PKG_MAINTAINER:=OpenAI Codex <codex@openai.com>
PKG_VERSION:=0.4.0
PKG_RELEASE:=1

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
