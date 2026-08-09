# SPDX-License-Identifier: Apache-2.0

include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI support for Loongson KVM
LUCI_DESCRIPTION:=Configure and monitor the 99Pi Plus KVM service.
LUCI_DEPENDS:=+loongson-kvm
LUCI_MAINTAINER:=OpenAI Codex <codex@openai.com>

PKG_LICENSE:=Apache-2.0
PKG_MAINTAINER:=OpenAI Codex <codex@openai.com>
PKG_VERSION:=0.3.0
PKG_RELEASE:=1

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
