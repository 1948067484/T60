# T60G `gpondrv.ko` 反推初步

## 1. 文件本身不是黑盒

`t60g_initramfs_root/kmodule/gpondrv.ko`

- ELF64，AArch64，relocatable
- **not stripped，带完整 `.debug_info` / `.debug_line` / `.symtab`**
- 编译环境：GNU C89 5.3.1，Linux 4.1.25，`-Os`
- 原源码路径：
  - `/disk2/raoshuifa/B07_sdk_0312/sdk/cmcc_sdk/kmodule/gpondrv/main/gpondrv_main.c`
  - `.../gpondrv/main/gpondrv_public.c`
  - `.../gpondrv/product/zte9131XX/gpondrv_private.c`
  - `.../gpondrv/product/zte9131XX/gpondrv_zte_adapter.c`
  - 头文件：`gpondrv_common.h`、`gpondrv_io.h`、`gpondrv_private.h`、`gpondrv_public.h`、`gpondrv_zte_adapter.h`

这意味着可以用 DWARF 还原结构体、函数原型、行号和大部分变量名，不需要纯靠 Ghidra 猜。

## 2. 已确认的关键符号

- `gpondrv_devReg` → `__register_chrdev(0x66, 0, 0x100, ...)`
  - 字符设备 major = **102**
  - 设备名可从 `.rodata` 还原
- `gpondrv_devIoctl`：
  - 用户态传入结构体大小 = **0x78（120 字节）**
  - 命令号位于结构体偏移 **0x2c（44）**
  - 通过 `gpondrv_private_fuc_table` / `gpondrv_public_fuc_table` 查表分派
- `gpondrv_initModule` 顺序：
  1. `gpondrv_devReg`
  2. `private_pdt_init`
  3. `public_interface_init`
  4. 创建 `gpondrv_task_thread`
- `public_interface_init` 注册命令号 **0..28**（缺 15、26 的顺序特殊），对应 `gpondrvCfg*Adapter` / `gpondrvGet*Adapter`

## 3. 重要结论：`gpondrv.ko` 是协议/适配层，不是寄存器驱动

`modinfo` 依赖：

- `zte_xgpon`
- `bspdriver`

真正的 PON 寄存器/SerDes/GPIO 初始化在：

- `kmodule/zte_xgpon.ko`（not stripped，源码路径 `.../xgmac/core/source/stack.c`）
- `kmodule/bspdriver.ko`（not stripped，源码路径 `.../bspdriver/source/module-gpio.c`）

所以反推顺序应是：

1. `gpondrv.ko`：还原 UAPI（120 字节结构、命令 0..28、Tcont/Gem/Laser/O7/OMCI 语义）
2. `zte_xgpon.ko`：还原寄存器读写、初始化序列、中断、SerDes
3. `bspdriver.ko`：还原 GPIO/复位/时钟
4. 映射到 ZWRT `npu-pon.c` 的 `zte_pon_config` / `/dev/zte-pon` ioctl

## 4. 已还原的 ioctl 结构

`S_GpondrvArgs` 总大小 **120 字节**：

```c
typedef struct S_GpondrvArgs {
    E_GponFuncType m_funcType;      /* +0：0=GET，1=SET */
    unsigned int m_gponFuncMacro;   /* +4：命令号 */
    S_GponCommonArgs m_args;        /* +8：112 字节 union */
} S_GpondrvArgs;
```

`S_GponCommonArgs` 是 union：

```c
typedef union S_GponCommonArgs {
    S_GponPublicIfArgs m_publicArgs;   /* 104 字节 */
    S_GponPrivateIfArgs m_privateArgs; /* 112 字节 */
} S_GponCommonArgs;
```

已确认的公共命令号：

| 命令 | 值 | 适配函数 |
|---|---:|---|
| `GPON_CONFIG_DEBUG` | 0 | `gpondrvDbgCtrl` |
| `GPON_CONFIG_TCONT` | 1 | `gpondrvCfgTcontAdapter` |
| `GPON_CONFIG_GEMPORT` | 2 | `gpondrvCfgGemportAdapter` |
| `GPON_CONFIG_GEMMAP` | 3 | `gpondrvCfgGemportMapAdapter` |
| `GPON_CONFIG_TCONT_QUEUE` | 4 | `gpondrvCfgTcontQueueAdapter` |
| `GPON_CONFIG_TCONTQUEUE_RATELIMIT` | 5 | `gpondrvCfgTcontqueueRatelimitAdapter` |
| `GPON_CONFIG_GEMENCRPT` | 6 | `gpondrvCfgGemportEncryptAdapter` |
| `GPON_GET_GEMENCRYPTKEY` | 7 | `gpondrvGetGemportKeyAdapter` |
| `GPON_CONFIG_GEMPORTKEY_AD` | 8 | `gpondrvCfgGemportAdkeyAdapter` |
| `GPON_GET_GEMPORTKEY_AD` | 9 | `gpondrvGetGemEncryptAdKeyAdapter` |
| `GPON_GET_GEMPORT_COUNTERS` | 10 | `gpondrvGetGemCounterAdapter` |
| `GPON_GET_FEC_COUNTERS` | 11 | `gpondrvGetFecCounterAdapter` |
| `GPON_CONFIG_1G_REGISTERINFO` | 12 | `gpondrvCfg1GRegInfoAdapter` |
| `GPON_CONFIG_XG_REGISTERINFO` | 13 | `gpondrvCfgXGRegInfoAdapter` |
| `GPON_GET_OPSTATE` | 14 | `gpondrvGetOpStateAdapter` |
| `GPON_GET_ONUID` | 15 | `gpondrvGetOnuIdAdapter` |
| `GPON_CONFIG_PONENABLE` | 16 | `gpondrvCfgPonEnaAdapter` |
| `GPON_CONFIG_SFSD` | 17 | `gpondrvCfgSfSdAdapter` |
| `GPON_CONFIG_LASER_ENABLE` | 18 | `gpondrvCfgLaserAdapter` |
| `GPON_CONFIG_CONTINUES_TRANSMITTING` | 19 | `gpondrvCfgCntnusTransmttngAdapter` |
| `GPON_GET_CONTINUES_TRANSMITTING` | 20 | `gpondrvGetCntnusTransmttngAdapter` |
| `GPON_CONFIG_O7_STATE` | 21 | `gpondrvCfgO7StateAdapter` |
| `GPON_CONFIG_MTU_SIZE` | 22 | `gpondrvCfgMtuAdapter` |
| `GPON_SET_REGISTER_VALUE` | 23 | `gpondrvCfgRegisterValueAdapter` |
| `GPON_GET_REGISTER_VALUE` | 24 | `gpondrvGetRegisterValueAdapter` |
| `GPON_GET_CHIPID` | 25 | `gpondrvGetChipIdAdapter` |
| `GPON_GET_LANUP_SELECT` | 26 | `gpondrvGetLanupSelectAdapter` |
| `GPON_POWER_CTRL` | 27 | `gpondrvSetPowerAdapter` |
| `GPON_LANUP_SELECT` | 28 | `gpondrvLanupSetAdapter` |
| `GPON_GET_RESPONSETIME` | 29 | `gpondrvGetOnuResponseTimeAdapter` |
| `GPON_GET_LOS_INFO` | 30 | `gpondrvGetLosInfoAdapter` |
| `GPON_SET_MUL_GEMPORT` | 31 | `gpondrvCfgMulGemportAdapter` |
| `GPON_CONFIG_BROADCAST_KEY` | 32 | `gpondrvCfgBroadcastKeyAdapter` |
| `GPON_SET_POWER_CONFIG` | 33 | `gpondrvPowerCfgAdapter` |
| `GPON_GET_POWER_CONFIG` | 34 | `gpondrvGetPowerAdapter` |
| `GPON_GET_PON_STAT` | 35 | `gpondrvGetPonStatAdapter` |
| `GPON_GET_ENCRYPT_STATE` | 36 | `gpondrvGetEncryptStateAdapter` |
| `GPON_GET_FEC_STATE` | 37 | `gpondrvGetFecStateAdapter` |

私有命令号（`GPON_PRIVATE_FUNC_*`，走 `gpondrv_private_fuc_table`）：

| 命令 | 值 |
|---|---:|
| `GPON_CONFIG_GEMPORT_ENABLE` | 39 |
| `GPON_GET_GEM_COUNTERS` | 40 |
| `GPON_GET_TCONT_COUNTERS` | 41 |
| `GPON_GET_PONDN_COUNTERS` | 42 |
| `GPON_GET_PONUP_COUNTERS` | 43 |
| `GPON_CONFIG_LONGLASER_SELFCHECK` | 44 |
| `GPON_GET_LONGLASER_SELFCHECK` | 45 |
| `GPON_CONFIG_TCONT_MAX` | 46 |
| `GPON_PRI_FUNC_SET_OMCIMSK` | 47 |
| `GPON_PRI_FUNC_SET_OMCIENSECURITY` | 48 |
| `XGPON_GET_TC_COUNTERS` | 49 |
| `XGPON_GET_DOWN_COUNTERS` | 50 |
| `XGPON_GET_UP_COUNTERS` | 51 |
| `GPON_GET_ONU_RESPONSETIME` | 52 |
| `GPON_GET_ONU_EQDELAY` | 53 |

## 5. 已还原的代表性结构

- `S_GponPonInterfaceDnCnt` 84 字节，就是 v6 页面 `RcvdGtcFrames`、`RcvdGemFrames`、`RcvdTotalOmciPkts`、`RcvdPloamMsgCounters` 的来源。
- `S_GponPonStat` 104 字节，包含 `m_TxEthPackets`、`m_RxEthPackets`、`m_RxFcsErrPackets`、`m_RxHecError`。
- `S_GponRegisterValue` 16 字节：`regaddr` + `regval`，这是 `GPON_SET_REGISTER_VALUE` / `GPON_GET_REGISTER_VALUE` 的直接寄存器通道。
- `S_GponTcontCfg`、`S_GponGemportCfg`、`S_GponGemMapCfg`、`S_GponTcontQueueCfg` 已还原，可直接映射到 ZWRT `zte_pon_config`。

## 6. 硬件层：zx_ponreg + zte_xgpon

### 6.1 zx_ponreg.ko 的字符设备

`zx_ponreg.ko` 是原厂 PON/XMAC/PP/SW 寄存器访问的中枢，不是纯 PON 驱动：

- 注册字符设备 major **222**，设备名 **`fpga`**
- `fpga_ioctl_param` 16 字节：
  - `ucReg` +0，u32
  - `usData` +4，u32
  - `num` +8，u32
  - `module` +12，u32
- ioctl：
  - cmd `0`：从 `ucReg` 开始连续读 `num` 个寄存器，逐个 `printk`
  - cmd `1`：写单个 `ucReg = usData`
  - cmd `3`：读单个寄存器并 `copy_to_user` 回 16 字节结构

`fpga_read_reg_one_module(reg, module)` 的 module 映射：

| module | 基址指针 | 说明 |
|---:|---|---|
| 0 | `pon_base` | PON/XMAC 寄存器块 |
| 1 | `pp_base` | PP 寄存器块 |
| 2 | `sw_base` | SW 寄存器块 |
| 3 | `top_crm_base` | TOP CRM |
| 4–6 | 无基址，直接 `reg * 4` 物理地址 | 调试/特殊访问 |

`fpga_read_reg(reg)` / `fpga_write_reg(reg, data)` 固定走 **module 0 = `pon_base`**；这正是 `zte_xgpon` 里 `Hal_ReadXmacReg`、`Hal_ReadPonGreg` 的底层。

### 6.2 zte_xgpon 的寄存器窗口

`fi_Configure_gmac_vir_remap` 的实际指令：

```c
gmac_base_addr = __ioremap(0x17040000, 0x40000, 0x6000000000707);
```

`Hal_ReadGmacReg(reg)` / `Hal_WriteGmacReg(reg, val)` 访问：

```c
gmac_base_addr[reg]        // reg 是 32 位字索引，不是字节偏移
```

`Hal_ReadXmacReg(reg)` / `Hal_WriteXmacReg(reg, val)` 走 `fpga_read_reg`，即 `pon_base[reg]`。`Hal_ReadPonGreg` / `Hal_WritePonGreg` 也走同一路径。

`tm.ko` 的 `tm_vir_addr_map` 进一步证明 PON 块内部偏移：

```c
pon_base_addr      = pon_base;        // +0x00000
pp_base_addr       = pp_base;
sw_base_addr       = sw_base;
pon_base + 0x40000;   // GMAC 窗口
pon_base + 0x80000;
pon_base + 0xC0000;
pon_base + 0x180000;
pon_base + 0x1C0000;
pon_base + 0x200000;
pon_base + 0x240000;
```

按 ZX279131 的常规布局，可高度推断：

| 块 | 推断基址 | 依据 |
|---|---:|---|
| PON/XMAC | `0x17000000` | `pon_base + 0x40000` 正好是 `fi_Configure_gmac_vir_remap` 的 `0x17040000` |
| PP | `0x17010000` | `pp_base` 与 PON 同窗口 |
| SW | `0x17020000` | `sw_base` 与 PON 同窗口 |
| GMAC | `0x17040000` | 已由 `__ioremap` 实证 |
| TOP CRM | `0x10e10000` | `zx279133.dtsi` 的 `topcrm` 地址 |

`pon_base` 的最终值仍需从原厂 `/proc/kallsyms` 或启动 printk 确认；上表是推断，不是已经实测的结论。

### 6.3 fi_Configure_Hw_Init 的初始化序列

`fi_Configure_Hw_Init` 在 `zte_xgpon` 加载时执行，关键写序列（`reg` 为 `Hal_ReadXmacReg` / `Hal_WriteXmacReg` 的字索引）：

| reg | 操作 | 说明 |
|---:|---|---|
| `0x16000` | 读-改-写，置位 `0x1F` | XMAC 低 5 位使能 |
| `0x6` | 读-改-写，低 4 位写 `pon_mode` | `fi_Configure_Pon_Mode` |
| `0x1610B` | 读-改-写，置位 `0x80000` | PON 控制 |
| `0x16100` | 读-改-写，置位 `0x8` | PON 控制 |
| `0x16600` | 读-改-写，置位 `0x10` | XMAC 配置 |
| `0x1689F` | 读-改-写，置位 `0x1` | XMAC 配置 |
| `0x1A` | 读-改-写，清 bit2、bit3 | XMAC 配置 |
| `0x9` | 读-改-写，清 bit0 | XMAC 配置 |
| `0x16001` | 读-改-写，置位 `0x1` | XMAC 使能 |
| `0x50040` | 写 `1` | PON 控制 |
| `0x500C0` | 写 `1` | PON 控制 |
| `0x16501` | 读-改-写，置 bit0、清 bit1 | PON MAC |
| `0x16402` | 读-改-写，低 14 位写 `8` | PON MAC |
| `0x3000A` | 读-改-写，置 bit0 | PON 控制 |
| `0x16635` | 读-改-写，置 bit0 | XMAC 配置 |

`fi_Configure_Pon_Mode(mode)` 的硬件动作：

- mode `3`（GPON）：写 `0x6` 低 4 位；写 `0x1688E = 0x20`；读 `0x1611D`，低 10 位写 `0x3FF`，再置高位 `0xFFC00`
- mode `7`（XGSPON）：写 `0x6` 低 4 位；写 `0x1688E = 0x5`；读 `0x1611D`，低 10 位写 `0x3FE`，再置高位 `0xFFC00`

`fi_Configure_Ponmac_Set_Upstream_Enable(0/1)`：

- 写 `0x16600`：清 bit1、置 bit0；或置 bit1、清 bit0
- 同时清/置 bit3
- 下游使能走 `0x16100` 的 bit0

`fi_Configure_Ponmac_Set_OnuState(state)` 用 `0x6500` 的低 5 位写状态；`state == 7` 时软件侧还写 `+0x2702` 的状态字节。

### 6.4 对 ZWRT npu-pon 的直接映射

原厂 `gpondrv` 的命令 23/24 `GPON_SET_REGISTER_VALUE` / `GPON_GET_REGISTER_VALUE`，本质就是 `S_GponRegisterValue { regaddr, regval }`，最终可以落到：

```c
/* T60G 适配层 */
static void t60g_pon_write(u32 reg, u32 val) {
    writel(val, pon_base + (reg << 2));
}

static u32 t60g_pon_read(u32 reg) {
    return readl(pon_base + (reg << 2));
}
```

其中 `pon_base` 应由 ZWRT 的 `ioremap(0x17000000, 0x100000)` 得到；GMAC 单独 `ioremap(0x17040000, 0x40000)`。不要把 `gpondrv` 的 120 字节 ioctl 原样搬进 ZWRT，而是把它拆成：

1. `zte_pon_config` 配置路径：Tcont/Gemport/GemMap/Queue
2. `zte_pon_regs` 调试路径：`GPON_GET/SET_REGISTER_VALUE`
3. `zte_pon_stat` 统计路径：`GET_PONDN_COUNTERS` / `GET_PONUP_COUNTERS` / `GET_PON_STAT`

## 7. 下一步

- 用 `vmlinux-to-elf` 或原厂 `/proc/kallsyms` 确认 `pon_base = 0x17000000`、`pp_base`、`sw_base`、`top_crm_base` 的最终值
- 继续反推 `fi_Configure_Ponmac_Set_Downstream_Enable`、`fi_Configure_Ponmac_Set_Sn`、`fi_Configure_Ponmac_Set_RegID` 的完整寄存器序列
- 反推 `bspdriver.ko` 的 GPIO/复位/时钟，尤其是 `zx_pon_clk_reset_init`
- 在 ZWRT `drivers/net/ethernet/zte/` 下新增 `npu-pon-t60g.c`，先做只读寄存器探测，再打开 PON 使能
- 上板顺序：只读 `pon_base`/`gmac_base` → 读 ChipID/ONU ID → 写 SN/RegID → 开 upstream/downstream → 观察 O1–O5
