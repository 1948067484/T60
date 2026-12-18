# SPDX-License-Identifier: GPL-2.0-only
#
# ZX279133 / ZX279132 XGPON / 10G-EPON ONU & Gateway Devices
# (SoC-level NPU flowtable offload, unified NPU-SQM + 32 MiB se-ddr, BTTL SEC/TRNG,
# and CPUFreq are enabled across all PON ONUs; experimental_sqm defaults to 0 so
# untouched installs stay on verified flat single-queue Q0 wire-speed fastpath)
#
# "Add DTS & Run" workflow for new ZX279133 / ZX279132 PON ONUs:
#   1. Add target/linux/zte/files/arch/arm64/boot/dts/zte/zx279133-<slug>.dts
#      (#include "zx279133-xgpon-onu.dtsi") declaring only board-specific 2.5G
#      PHY, optical BOSA GPIOs/pads, LEDs, and flash partition map.
#   2. Add a `define Device/<vendor>_<model>` block below inheriting:
#        - `$(Device/zte-xgpon-onu-zxboot-ubi)` for stock `zxboot` `kernel1`
#          pure-FIT slot (0x99999999 header, rootfs_size=0) + shared `linux,ubi`
#          (`ubi0:rootfs` + `ubi0:rootfs_data` via sysupgrade-tar) boards like SG350H,
#        - `$(Device/zte-xgpon-onu-zxboot)` for legacy single-slot `kernel1`
#          (0x99999999 FIT+SquashFS + dedicated overlay UBI) boards, or
#        - `$(Device/zte-xgpon-onu-nand-ubi)` for standard OpenWrt raw `kernel`
#          + shared `linux,ubi` (sysupgrade-tar) boards like F7005MV3 / G7615
#          and the ZTE G7615AV5 (ZX279133 FTTR master, Combo PON).

ZTE_ONU_COMMON_PACKAGES := \
	kmod-gpio-button-hotplug \
	kmod-zte-direct-ge kmod-zte-npu-pon \
	zte-pon-tools luci-app-zte-pon luci-i18n-zte-pon-zh-cn \
	npu-qos sqm-npu-policy luci-app-zte-sqm luci-i18n-zte-sqm-zh-cn \
	kmod-usb-core kmod-usb-storage kmod-usb-storage-uas kmod-loop \
	dnsmasq ip-full ip-bridge mdio-tools i2c-tools \
	firewall4 nftables-json \
	kmod-usb-ledtrig-usbport \
	luci-base luci-mod-admin-full luci-app-firewall luci-theme-bootstrap luci-theme-design \
	luci-proto-ipv6 luci-proto-ppp ppp ppp-mod-pppoe \
	odhcp6c odhcpd-ipv6only \
	dropbear uhttpd uhttpd-mod-ubus openssh-sftp-server \
	mtd ubi-utils nand-utils

# Pure shared PON ONU base (SoC NPU/SQM/PON packages + FIT kernel/initramfs).
define Device/zte-xgpon-onu
  DEVICE_VENDOR := ZTE
  DEVICE_DTS_DIR := $(DTS_DIR)/zte
  # Separate FIT initramfs for safe RAM boot; pure kernel FIT for flash.
  KERNEL_INITRAMFS = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES := $(ZTE_ONU_COMMON_PACKAGES)
  IMAGES := sysupgrade.bin
endef

# Stock zxboot kernel1 (0x99999999 FIT+SquashFS + dedicated overlay UBI).
define Device/zte-xgpon-onu-zxboot
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := conf@00080002
  IMAGE/sysupgrade.bin := append-kernel | zte-onu-firmware 0x2000000
endef

# Stock zxboot kernel1 pure-FIT slot (32 MiB @ 0x2200000, 31.5 MiB usable after
# 4 bad-block spares, rootfs_size=0) + concatenated 211 MiB shared dynamic UBI
# (`ubi0:rootfs` SquashFS + `ubi0:rootfs_data` UBIFS overlay via sysupgrade-tar).
define Device/zte-xgpon-onu-zxboot-ubi
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := conf@00080002
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | zte-onu-kernel-slot 0x2000000
  KERNEL_SIZE := 32256k
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

# Standard OpenWrt NAND/SPI-NAND (raw kernel + shared linux,ubi sysupgrade-tar).
define Device/zte-xgpon-onu-nand-ubi
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 8192k
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

define Device/star_sg350h
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := STAR
  DEVICE_MODEL := SG350H
  DEVICE_DTS := zx279133-star-sg350h
  SUPPORTED_DEVICES += star,sg350h zte,sg351-sg350-v1.1 zte,zxslc-sg351-sg350-v1_1
endef
TARGET_DEVICES += star_sg350h

# CMDC HX5-9saLite (OEM board "F627"): same zxboot pure-FIT + shared-UBI layout
# as the SG350H, but its zxboot (V32.AA1.04) resolves the FIT configuration from
# the SOFT VID stored as "ZXICVID" at others+0x400000 (0x00180491) before
# falling back to #conf@133, so the configuration node must carry that VID
# instead of the SG350H's 0x00080002. The 2.5G port is a Realtek RTL8226 /
# RTL8221B (clause 45, MDIO1 address 5) rather than the SG350H's GPY211C.
define Device/cmdc_hx5-9salite
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := HX5-9saLite
  DEVICE_DTS := zx279133-cmdc-hx5-9salite
  DEVICE_DTS_CONFIG := conf@00180491
  SUPPORTED_DEVICES += cmdc,hx5-9salite
endef
TARGET_DEVICES += cmdc_hx5-9salite

define Device/zte_f7005mv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7005MV3
  DEVICE_DTS := zx279133-zte-f7005mv3
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES += zte,f7005mv3 zte,zxhn-f7005mv3
endef
TARGET_DEVICES += zte_f7005mv3

define Device/zte_g7615
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615
  DEVICE_DTS := zx279132-zte-g7615
  DEVICE_DTS_CONFIG := conf@132SG
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES += iperf3
  SUPPORTED_DEVICES += zte,g7615 zte,g7615-cu zte,g7615-ct
endef
TARGET_DEVICES += zte_g7615

# ZTE G7615AV5 - ZX279133 (vid=104), 512 MiB DDR3, 256 MiB SPI-NAND.
# Vendor backup proves an RTL8226B-class 2.5G PHY at MDIO0 PHY1 and a
# GN28L95 XG-PON BOSA, i.e. closer to F7005MV3 than to the SG350H design.
# Upstream optical is a COMBO PON (XG-PON + GPON): vendor boot configures both
# SerDes profiles then commits XG-PON. ZWRT has both profiles and defaults to
# xgpon via zte-pon-tools (/etc/config/pon); switchable to gpon via UCI.
# This is an FTTR master: a second, downstream optical port lives inside the
# ASIC as netdev "mini-olt" (PON1). ZWRT has no mini-OLT driver yet, so this
# profile brings up the upstream ONU side only; do not claim FTTR parity.
# Use the plain raw-kernel + shared-UBI flash scheme; the FIT is placed at
# the OEM kernel1 start (0x1700000) so the chainloader reads a bare FIT.
define Device/zte_g7615av5
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := G7615AV5
  DEVICE_DTS := zx279133-zte-g7615av5
  KERNEL_SIZE := 16384k
  # Only the board-level compatible: a SoC-level "zte,zx279133" here would
  # make this image acceptable on every other ZX279133 board.
  SUPPORTED_DEVICES += zte,g7615av5
endef
TARGET_DEVICES += zte_g7615av5

# ZTE ZXHN F7010U (ZX279131, 512 MiB DDR3, 256 MiB SPI-NAND)
# Boot-only bring-up profile: initramfs FIT + UART + SPI-NAND + MDIO.
# No 4GE/PON driver yet; do not flash this profile as a production image.
define Device/zte_f7010u
  $(Device/zte-xgpon-onu)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7010U
  DEVICE_DTS := zx279131-f7010u
  DEVICE_DTS_CONFIG := config-1
  KERNEL_INITRAMFS = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES := ip-full ethtool mdio-tools mtd ubi-utils nand-utils
  IMAGES :=
  SUPPORTED_DEVICES += zte,f7010u
endef
TARGET_DEVICES += zte_f7010u

# ZTE T60G (ZX279131, 512 MiB DDR3, 256 MiB NAND, 4GE + XGPON)
# Boot-only bring-up profile: initramfs FIT + UART + Denali NAND + MDIO.
# No 4GE/PON driver yet; do not flash this profile as a production image.
define Device/zte_t60g
  $(Device/zte-xgpon-onu)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := T60G
  DEVICE_DTS := zx279131-t60g
  DEVICE_DTS_CONFIG := config-1
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES := ip-full ethtool mdio-tools mtd ubi-utils nand-utils \
	kmod-zte-zx279131-pon luci-app-t60g-pon \
	luci-base luci-mod-admin-full luci-theme-design luci-theme-bootstrap \
	luci-i18n-base-zh-cn luci-app-firewall luci-i18n-firewall-zh-cn \
	luci-app-package-manager luci-i18n-package-manager-zh-cn \
	luci-proto-ipv6 luci-proto-ppp ppp ppp-mod-pppoe odhcp6c odhcpd-ipv6only \
	rpcd rpcd-mod-luci rpcd-mod-ucode rpcd-mod-file rpcd-mod-iwinfo \
	uhttpd uhttpd-mod-ubus dropbear firewall4 nftables-json dnsmasq
  IMAGES :=
  SUPPORTED_DEVICES += zte,t60g
endef
TARGET_DEVICES += zte_t60g
