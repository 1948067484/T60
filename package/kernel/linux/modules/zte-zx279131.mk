# SPDX-License-Identifier: GPL-2.0-only
#
# Standalone ZX279131 (T60G) XPON driver.  The 279131 has no NPPT/NPU
# block, so this module is self-contained (SerDes + XMAC + PLOAM).
define KernelPackage/zte-zx279131-pon
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279131 standalone XPON (T60G) driver
  DEPENDS:=@TARGET_zte_zx279131
  KCONFIG:=CONFIG_ZTE_ZX279131_PON=m
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/zte/zx279131-pon.ko
  AUTOLOAD:=$(call AutoLoad,32,zx279131-pon)
endef

define KernelPackage/zte-zx279131-pon/description
 Standalone XPON driver for the ZTE ZX279131 (T60G) built-in PON block:
 top_crm PLL bring-up, SerDes table, XMAC XGPON init and PLOAM state
 machine (O1 -> O3 -> O4 -> O5, SN/REG_ID, EqD, Assign_Alloc-ID).
endef

$(eval $(call KernelPackage,zte-zx279131-pon))
