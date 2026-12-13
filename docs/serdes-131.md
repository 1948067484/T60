# ZX279131 PON SerDes：从 `zx279131-xpon.ko` 静态提取的初始化序列

来源：`f7610u-pon-analysis/zx279131-xpon.ko`（96,680 B，vermagic 6.18.52，未 strip），
`zx_xpon_hw_start_locked` @ `0x4fe4`，size 3832。用 capstone 5.0.7 反汇编 + ELF 重定位解析。

## 1. 结论先行

1. **131 的 SerDes 默认表是独立的 96 字节块**，位于 `.rodata+0x850`，由 `hw_start` 里
   `0x5320` 处的循环按 4 字节一次拷到 `pon_serdes_base + 0x00`（`cmp x0,#0x60` 为界）。
2. **这套值和 ZX279133 的 `zx279132_pon_gpon_profile` 不通用**。133 的 GPON 表首字是
   `0x2af8c874`，131 的表首字是 `0xe009fef5`；两者只有 `0x33333333 0x33333333 0x03?23333`
   这组尾部模式相近，说明是**同族但不同宏/不同速率的 SerDes**（131 是 2.5G GPON 单模，
   133 是 Combo 10G）。**照抄 133 的表必然点不亮**，必须整表替换。
3. **模式枚举已解码**：`zx_xpon_mode_name` 从 `.rodata+0x658` 取 7 个字符串指针，顺序为
   `gpon`, `xgpon`, `xgspon`, `epon-1g`, `epon-10g-1g`, `epon-10g-10g`, `?`。
   因此 `mode==3` 走的是 **epon-1g** 专用分支（`0x5d90`），**GPON 走的是 `0x5364` 起的通用分支**。

## 2. 96 字节默认表（GPON / 所有模式共用）

写到 `pon_serdes + 0x00 … 0x5c`，小端 u32：

```c
static const u32 zx279131_pon_serdes_default[24] = {
	0xe009fef5, 0x400019ff, 0x00001df0, 0x00003034,
	0x00000000, 0x118e2000, 0x00850231, 0x01a1e3e4,
	0xc8000002, 0x08570087, 0x00080000, 0x00000000,
	0x01212000, 0x00793f46, 0x00000000, 0x00000000,
	0x003c0000, 0xea00a013, 0x101038ca, 0x0005a088,
	0x33333333, 0x33333333, 0x03e23333, 0x00000000,
};
```

原始字节（用于核对）：

```
e0 09 fe f5 40 00 19 ff 00 00 1d f0 00 00 30 34
00 00 00 00 11 8e 20 00 00 85 02 31 01 a1 e3 e4
c8 00 00 02 08 57 00 87 00 08 00 00 00 00 00 00
01 21 20 00 00 79 3f 46 00 00 00 00 00 00 00 00
00 3c 00 00 ea 00 a0 13 10 10 38 ca 00 05 a0 88
33 33 33 33 33 33 33 33 03 e2 33 33 00 00 00 00
```

## 3. GPON 字段写序列

`serdes_write(pon, off, val, width, shift)` 本体在 `0x30c0`，语义已确认：

```c
old = readl(serdes + off);
mask = ((1u << width) - 1) << shift;
new  = (old & ~mask) | ((val << shift) & mask);
writel(new, serdes + off);
```

GPON（`mode != 3`）分支，`w3` 恒为 8，所以 **width 全是 8**：

| # | off | val | width | shift | 备注 |
|---|-----|-----|-------|-------|------|
| 1 | 0x30 | 0x00 | 8 | 0 | 拷表后先清 bit[1:0] |
| 2 | 0x00 | 0xf3 | 8 | 0 | |
| 3 | 0x08 | 0xd0 | 8 | 0 | |
| 4 | 0x14 | 0x8f | 8 | 16 | |
| 5 | 0x18 | 0x95 | 8 | 16 | |
| 6 | 0x1c | 0x14 | 8 | 0 | |
| 7 | 0x1c | 0xe0 | 8 | 8 | |
| 8 | 0x20 | 0x48 | 8 | 24 | |
| 9 | 0x24 | 0x09 | 8 | 0 | |
| 10 | 0x34 | 0x3d | 8 | 8 | |
| 11 | 0x4c | 0xa0 | 8 | 0 | |
| 12 | 0x4c | 0x00 | 8 | 24 | 最后清掉 bit[31:24] |

之后读 `serdes+0x4c` 回读校验，再继续 PLL 与上下行使能。

> `mode==3`（epon-1g）分支只有第 2 条不同：变成 `(0x00, 0x08, 8, 16)`，其余 11 条一致。
> 说明 SerDes 的差异主要落在 `serdes+0x00` 的 bit[23:16]，其余是共用配置。

## 4. 与 ZWRT 133 驱动的差异清单

| 项 | ZX279133（现驱动） | ZX279131（本机） |
|---|---|---|
| SerDes 窗口 | `0x16000000` | `0x10e40000`（已改） |
| SerDes PLL 窗口 | `0x16010000` | **没有独立窗口**，131 用 `topcrm(0x10e10000)+0x40/0x4c` 做 PLL |
| 默认表 | 49 words，`0x00–0xc4` 一把写完 | 24 words 拷 `0x00–0x5c` + 12 条字段写 |
| topcrm 配置 | `+0x10`、`+0xc0`、`+0xc4`、`+0x0c` | 只有 `+0x40`、`+0x4c` |
| 复位脉冲 | `topcrm+0x70` bit0/bit1 | 同样有，`+0x70` bit0/1 各清一次再置 |
| PP 数据面 | `nppt@0x19000000` | `PP@0x18000000` + `SW@0x1a000000` |

**结论：不能把 131 当成“133 换地址”来处理。** SerDes 要换成 131 自己的表 + 序列，
topcrm 的 `+0xc0/+0xc4` 那套不能写（131 上是别的功能），PLL 走 `+0x40/+0x4c`。

## 5. 待接入的代码骨架（下一版固件用）

```c
static void zx279131_pon_serdes_write(struct zx279133_pon *pon, u32 off,
				      u32 val, u32 width, u32 shift)
{
	u32 old = readl(pon->pon_serdes_base + off);
	u32 mask = ((1u << width) - 1) << shift;

	writel((old & ~mask) | ((val << shift) & mask),
	       pon->pon_serdes_base + off);
}

static void zx279131_pon_serdes_init(struct zx279133_pon *pon)
{
	unsigned int i;

	/* PLL：topcrm +0x40 锁定，+0x4c 释放复位 */
	u32 v = readl(pon->topcrm_base + 0x40);
	writel(v | 0x00000140, pon->topcrm_base + 0x40);
	v = readl(pon->topcrm_base + 0x40);
	writel(v | 0x00000004, pon->topcrm_base + 0x40);
	v = readl(pon->topcrm_base + 0x40);
	writel(v & ~0x00000400, pon->topcrm_base + 0x40);
	/* toggle 0x800 两次，然后轮询 bit12 */
	...

	/* 96 字节默认表 */
	for (i = 0; i < ARRAY_SIZE(zx279131_pon_serdes_default); i++)
		writel(zx279131_pon_serdes_default[i],
		       pon->pon_serdes_base + i * 4);

	/* 12 条字段写（GPON） */
	zx279131_pon_serdes_write(pon, 0x30, 0x00, 8, 0);
	zx279131_pon_serdes_write(pon, 0x00, 0xf3, 8, 0);
	...
}
```

## 6. 复现方法

```bash
python3 ko_dis.py    # 找 96 字节拷贝循环与 .rodata 引用
python3 ko_seq.py    # 导出所有 serdes_write(off,val,width,shift) 调用
```

脚本在仓库外，按需可补进 `scripts/`。
