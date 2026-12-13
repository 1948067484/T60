#!/usr/bin/env python3
"""Apply the ZX279131 (T60G) PON base-address adaptation to the ZWRT tree.

Edits:
  1. patches-7.3/420-net-zx279133-pon.patch
       - new bool is_zx279131
       - serdes ioremap 0x16000000 -> 0x10e40000 when compatible is zx279131
       - serdes PLL window 0x10e30000 for zx279131
       - of_match entry "zte,zx279131-pon"
  2. DTS zx279131-t60g.dts
       - pon_serdes reg moved to the 0x10e4_0000 window set
       - pon_port compatible lists zte,zx279131-pon first
       - PON interrupt per stock DT (SPI 23)
"""
import sys, pathlib

ROOT = pathlib.Path("/home/user/Doubao/chats/38457947624567554/ZWRT")
PATCH = ROOT / "target/linux/zte/patches-7.3/420-net-zx279133-pon.patch"
DTS = ROOT / "target/linux/zte/files/arch/arm64/boot/dts/zte/zx279131-t60g.dts"


def sub_once(text, old, new, label):
    n = text.count(old)
    if n != 1:
        sys.exit(f"[FAIL] {label}: expected 1 match, found {n}")
    return text.replace(old, new)


# ---------------- patch 420 ----------------
p = PATCH.read_text()

p = sub_once(
    p,
    "+\tbool is_zx279132;\n+\tbool use_hw_i2c0;\n",
    "+\tbool is_zx279132;\n+\tbool is_zx279131;\n+\tbool use_hw_i2c0;\n",
    "struct field",
)

p = sub_once(
    p,
    "+\tpon->topcrm_base = devm_ioremap(dev, 0x10e10000, 0x1000);\n"
    "+\tpon->pon_serdes_base = devm_ioremap(dev, 0x16000000, 0x10000);\n",
    "+\tpon->is_zx279131 = of_device_is_compatible(dev->of_node,\n"
    "+\t\t\t\t\t\t   \"zte,zx279131-pon\");\n"
    "+\n"
    "+\tpon->topcrm_base = devm_ioremap(dev, 0x10e10000, 0x1000);\n"
    "+\t/*\n"
    "+\t * ZX279131 keeps the PON SerDes in the 0x10e4_0000 window; the\n"
    "+\t * 0x1600_0000 window used by ZX279132/ZX279133 is the USB3\n"
    "+\t * controller on this SoC.\n"
    "+\t */\n"
    "+\tpon->pon_serdes_base = devm_ioremap(dev, pon->is_zx279131 ?\n"
    "+\t\t\t\t\t    0x10e40000 : 0x16000000, 0x10000);\n",
    "serdes ioremap",
)

p = sub_once(
    p,
    "+\tif (pon->is_zx279132) {\n+\t\tstruct device_node *i2c_np;\n",
    "+\tif (pon->is_zx279131) {\n"
    "+\t\tpon->pon_serdes_pll_base = devm_ioremap(dev, 0x10e30000, 0x10000);\n"
    "+\t\tif (!pon->pon_serdes_pll_base)\n"
    "+\t\t\treturn -ENOMEM;\n"
    "+\t}\n"
    "+\n"
    "+\tif (pon->is_zx279132) {\n+\t\tstruct device_node *i2c_np;\n",
    "serdes pll window",
)

p = sub_once(
    p,
    "+\t{ .compatible = \"zte,zx279132-pon\" },\n",
    "+\t{ .compatible = \"zte,zx279131-pon\" },\n"
    "+\t{ .compatible = \"zte,zx279132-pon\" },\n",
    "of_match",
)

if "+ static bool is_zx279131_used" in p:  # sanity noise guard
    sys.exit("[FAIL] unexpected marker")
PATCH.write_text(p)
print("[ok] patch 420 updated")

# ---------------- DTS ----------------
d = DTS.read_text()

d = sub_once(
    d,
    "&pon_serdes {\n\tstatus = \"okay\";\n};",
    "/*\n"
    " * ZX279131 PON SerDes lives in the 0x10e4_0000 window (sysctrl block),\n"
    " * not at 0x1600_0000 (that is USB3 on this SoC). PLL window 0x10e3_0000.\n"
    " */\n"
    "&pon_serdes {\n"
    "\treg = <0x0 0x10e40000 0x0 0x10000>,\n"
    "\t      <0x0 0x10e30000 0x0 0x10000>,\n"
    "\t      <0x0 0x10e100c0 0x0 0x8>;\n"
    "\tstatus = \"okay\";\n"
    "};",
    "pon_serdes reg",
)

d = sub_once(
    d,
    "\t\tcompatible = \"zte,zx279133-pon\", \"zte,zx279133-sg351-pon\";\n"
    "\t\tinterrupts = <GIC_SPI 6 IRQ_TYPE_LEVEL_HIGH>;",
    "\t\tcompatible = \"zte,zx279131-pon\", \"zte,zx279133-pon\",\n"
    "\t\t\t     \"zte,zx279133-sg351-pon\";\n"
    "\t\t/* Stock T66G device tree reports the PON IRQ as 0x17. */\n"
    "\t\tinterrupts = <GIC_SPI 23 IRQ_TYPE_LEVEL_HIGH>;",
    "pon_port compatible",
)

DTS.write_text(d)
print("[ok] t60g dts updated")
