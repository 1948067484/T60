#!/usr/bin/env python3
"""把 ZX279131 的 PON SerDes 初始化（从 zx279131-xpon.ko 静态提取）写进 420 补丁。"""
import sys

P = "/home/user/Doubao/chats/38457947624567554/ZWRT/target/linux/zte/patches-7.3/420-net-zx279133-pon.patch"
s = open(P, encoding="utf-8").read()

NEW = r'''
+/*
+ * ZX279131 (ZTE T66G / 板型 131G) PON SerDes。
+ *
+ * 与 ZX279133 不是同一颗 SerDes 宏：131 是 2.5G GPON 单模，默认表只有 24 个
+ * word（96 字节），写完表后再按位域改 12 个字段；133 是 49 个 word 一把写完。
+ * 表值来自厂商 zx279131-xpon.ko 的 .rodata+0x850（zx_xpon_hw_start_locked 里
+ * @0x5320 的循环按 4 字节一次拷到 serdes+0x00..0x5c），不要拿 133 的表替换。
+ */
+static const u32 zx279131_pon_serdes_default[24] = {
+	0xe009fef5, 0x400019ff, 0x00001df0, 0x00003034,
+	0x00000000, 0x118e2000, 0x00850231, 0x01a1e3e4,
+	0xc8000002, 0x08570087, 0x00080000, 0x00000000,
+	0x01212000, 0x00793f46, 0x00000000, 0x00000000,
+	0x003c0000, 0xea00a013, 0x101038ca, 0x0005a088,
+	0x33333333, 0x33333333, 0x03e23333, 0x00000000,
+};
+
+/* 厂商 serdes_write(xpon, off, val, width, shift)，见 .ko 的 0x30c0 */
+static void zx279131_pon_serdes_write(struct zx279133_pon *pon, u32 off,
+				      u32 val, u32 width, u32 shift)
+{
+	u32 mask = ((1U << width) - 1U) << shift;
+	u32 old = readl(pon->pon_serdes_base + off);
+
+	writel((old & ~mask) | ((val << shift) & mask),
+	       pon->pon_serdes_base + off);
+}
+
+/*
+ * 131 没有独立的 SerDes PLL 窗口（133 的 0x16010000 在 131 上是别的功能），
+ * PLL 全部走 top_crm +0x40 / +0x4c。不要写 133 的 +0xc0 / +0xc4。
+ */
+static int zx279131_pon_pll_lock(struct zx279133_pon *pon)
+{
+	u32 val;
+	int ret;
+
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val | 0x00000140U, pon->topcrm_base + 0x40);
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val | 0x00000004U, pon->topcrm_base + 0x40);
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val & ~0x00000400U, pon->topcrm_base + 0x40);
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val | 0x00000800U, pon->topcrm_base + 0x40);
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val & ~0x00000800U, pon->topcrm_base + 0x40);
+	val = readl(pon->topcrm_base + 0x40);
+	writel(val | 0x00000800U, pon->topcrm_base + 0x40);
+
+	ret = readl_poll_timeout(pon->topcrm_base + 0x40, val,
+				 val & BIT(12), 100, 100000);
+	if (ret) {
+		dev_warn(pon->dev,
+			 "ZX279131 PON PLL ref_clk lock timeout (0x40=%#x)\n",
+			 val);
+		return ret;
+	}
+
+	val = readl(pon->topcrm_base + 0x4c);
+	writel(val & ~0x01000000U, pon->topcrm_base + 0x4c);
+	val = readl(pon->topcrm_base + 0x4c);
+	writel(val & ~0x00000100U, pon->topcrm_base + 0x4c);
+	val = readl(pon->topcrm_base + 0x4c);
+	writel(val | 0x01000000U, pon->topcrm_base + 0x4c);
+	return 0;
+}
+
+static int zx279131_pon_serdes_hw_init(struct zx279133_pon *pon)
+{
+	unsigned int i;
+
+	pon->serdes_sequence = "zx279131-gpon";
+	zx279131_pon_pll_lock(pon);
+
+	/* OEM 先读一次 serdes+0x34，再把 96 字节默认表整体铺进去 */
+	(void)readl(pon->pon_serdes_base + 0x34);
+	for (i = 0; i < ARRAY_SIZE(zx279131_pon_serdes_default); i++)
+		writel(zx279131_pon_serdes_default[i],
+		       pon->pon_serdes_base + i * 4);
+
+	/* GPON 字段序列（width 全部为 8），顺序不能换 */
+	zx279131_pon_serdes_write(pon, 0x30, 0x00, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x00, 0xf3, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x08, 0xd0, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x14, 0x8f, 8, 16);
+	zx279131_pon_serdes_write(pon, 0x18, 0x95, 8, 16);
+	zx279131_pon_serdes_write(pon, 0x1c, 0x14, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x1c, 0xe0, 8, 8);
+	zx279131_pon_serdes_write(pon, 0x20, 0x48, 8, 24);
+	zx279131_pon_serdes_write(pon, 0x24, 0x09, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x34, 0x3d, 8, 8);
+	zx279131_pon_serdes_write(pon, 0x4c, 0xa0, 8, 0);
+	zx279131_pon_serdes_write(pon, 0x4c, 0x00, 8, 24);
+
+	pon->first_pll_status = readl(pon->topcrm_base + 0x40);
+	return 0;
+}
+
'''.lstrip("\n")

anchor = "+static int zx279133_pon_hw_init(struct zx279133_pon *pon, u8 mode, bool force)\n"
assert s.count(anchor) == 1, "锚点不唯一"
if "zx279131_pon_serdes_default" not in s:
    s = s.replace(anchor, NEW + anchor)

old_hook = """+	if (pon->is_zx279132) {
+		zx279132_pon_serdes_hw_init(pon, mode, force);
+	} else {
"""
new_hook = """+	if (pon->is_zx279131) {
+		zx279131_pon_serdes_hw_init(pon);
+	} else if (pon->is_zx279132) {
+		zx279132_pon_serdes_hw_init(pon, mode, force);
+	} else {
"""
if new_hook not in s:
    assert s.count(old_hook) == 1, "hook 锚点不唯一"
    s = s.replace(old_hook, new_hook)

open(P, "w", encoding="utf-8").write(s)
print("patched:", P, len(s), "bytes")
