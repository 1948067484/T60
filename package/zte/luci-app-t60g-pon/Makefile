# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI Support for ZTE T60G (ZX279131) XG-PON (ZWRT PON UI)
LUCI_DEPENDS:=+luci-base +kmod-zte-zx279131-pon
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-t60g-pon
PKG_VERSION:=2.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature