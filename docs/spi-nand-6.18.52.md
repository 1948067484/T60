# 6.18.52 上 SPI NAND（ZX279131 SPIFC）probe 失败排查

板子跑的是 PonWrt 系的 6.18.52（aarch64，initramfs 根），PON 能到 O5、能收发 OMCI，
但 NAND 一直起不来，导致**没有任何持久化**：每次重启 `/etc/config`、`/tmp` 全部回到出厂状态。

## 现象

```
[    2.475539] zx279131-spifc 10d0f000.spi: FIFO timeout op=0x0f len=1
[    2.475574] spi-nand spi0.0: probe with driver spi-nand failed with error -110
[    2.475602] zx279131-spifc 10d0f000.spi: ZTE ZX279131 SPIFC registered
```

- `/proc/mtd` 只有表头，`/dev/mtd*` 不存在 → MTD 完全没注册
- `op=0x0f` 是 SPI NAND 的 **GET_FEATURE**，是 probe 阶段发的第一条命令，`len=1`
- `-110` = `-ETIMEDOUT`，命令发出去了但 FIFO 没拿到数据

## 已排除

| 项 | 结论 | 依据 |
|---|---|---|
| 时钟没使能 | **不是** | `/sys/kernel/debug/clk/clk_summary`：`spi_wclk 100 MHz`、`spi_pclk 166.5 MHz`，enable/prepare 计数均为 1 |
| 芯片/走线坏 | 大概率不是 | 这版系统本身就是 U-Boot 从 NAND 读起来引导的 |
| 模块参数可调 | **没有** | `zx279131-spifc` 是内建驱动，`/sys/module` 里没有它，无 parameters |

## 设备树现状（6.18.52 FIT 内嵌 DTB）

```
soc/spi@10d0f000                 compatible = "zte,zx279131-spifc", "zte,ZX279131-spifc"
                                 reg = <0x10d0f000 0x1000>
                                 clocks = <5 0x38>, <5 0x39>   // spi_wclk / spi_pclk
soc/spi@10d0f000/flash@0         compatible = "spi-nand"
                                 spi-max-frequency   = 25000000
                                 spi-rx-bus-width    = 2
                                 spi-tx-bus-width    = 1
```

`rx=2 / tx=1` 这种不对称配置是首要怀疑点：如果驱动把双线读套到 GET_FEATURE 这种
单字节读上，控制器会等多出来的时钟周期，表现正好是 FIFO 超时。

## 验证方案（未写 NAND，先 TFTP 引导）

把 FIT 内嵌 DTB 改两处，重算 `fdt-1` 的 crc32，TFTP 引导一次看 probe：

| 属性 | 原值 | 试验值 |
|---|---|---|
| `spi-max-frequency` | 25000000 | 10000000 |
| `spi-rx-bus-width` | 2 | 1 |

用 `scripts/patch_fit_dtb.py` 生成：

```
python3 scripts/patch_fit_dtb.py sgu_nand_working.bin fit_nandfix.itb \
    --fit-off 480 --node soc/spi@10d0f000/flash@0 \
    --set spi-max-frequency=u32:10000000 \
    --set spi-rx-bus-width=u32:1
```

产物 `fit_nandfix.itb` = 32,530,145 字节（原镜像 32,530,625 字节，FIT 从偏移 0x1E0 开始）。
**还没在板上引导验证过**，这一版只到"改好待测"。

## 如果降频+单线仍不过

那就不是时序余量问题，而是驱动本身（寄存器偏移、CS 控制、FIFO 回收逻辑）写错，
需要 6.18.52 那棵树的 `zx279131-spifc` 源码。U-Boot 能读同一个控制器，可以直接
对照 U-Boot 里的 spifc 实现来对寄存器。

## 关联的分区表（来自同一份 DTB）

| 分区 | 起始 | 大小 |
|---|---|---|
| bootrom | 0x0 | 0x20000 |
| u-boot | 0x20000 | 0xe0000 |
| others | 0x100000 | 0x80000 |
| parameter-tags | 0x180000 | 0x100000 |
| wlan | 0x280000 | 0x100000 |
| usercfg | 0x380000 | 0x200000 |
| middleware | 0x580000 | 0x100000 |
| kernel1 | 0x680000 | 0x3000000 |
| kernel2 / UBI | 0x3680000 | 余下 |