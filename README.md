# T60 — ZTE ZX279131 (T60G / T66G, 板型 131G) 的 OpenWrt/ZWRT 移植

把 [ZWRT](https://github.com/1948067484/ZWRT)（ImmortalWrt + Linux 7.3 fork）的 aarch64 目标
扩出一个 `zx279131` 子目标，目标是让这台 ZX279131 光猫在开源固件下 **PON 能注册、能上网**。

路线：**不碰原厂系统的提权**，直接以 ZWRT 里现成的 `zx279133` 子目标为模板建 `zx279131`。

## 硬件事实（原厂系统实测，不是猜的）

| 项 | 值 | 来源 |
|---|---|---|
| 整机型号 / 板型 | `T66G` / `ZTE 131G`，compatible `zte,131g` | 原厂 DT `/proc/device-tree` |
| SoC | ZX279131，**2×Cortex-A53 (AArch64)**，CPU part `0xd03` | `uname -a` = `Linux zxic 4.1.25 aarch64`；`/proc/cpuinfo` |
| RAM | 512 MB @ `0x80000000`（bootargs `mem=512M`） | bootargs |
| NAND | 256 MB，denali，`0x01000000` / `0x01080000` | `/proc/mtd` |
| UART | `0x10d0d000`，SPI 12，`ttyAMA0,115200n8` | 原厂 DT |
| PON | `pon@10e00000` 五窗：sys_ctrl `0x10e00000` / top_crm `0x10e10000` / pin_mux `0x10e20000` / ncs_pll `0x10e30000` / **pon_serdes `0x10e40000`**，另 `pon_base 0x17000000`（16 MiB，XMAC+GMAC） | 原厂 DT + F7610U 逆向 |
| 以太网 | `ethernet@18000000`：PP `0x18000000` + SW `0x1a000000` + MDIO `0x14f01000` | 原厂 DT |
| 4GE PHY | RTL8372N 交换机，SMI 地址 `0x1d`，PHY 地址 `0xb–0xe`（**provisional，未上板验证**） | 推断 |
| 光模块 | BOSA `GN28L95` @ i2c `0x51`，GPIO 47(rx-los)/48(tx-power)/45(ben) | 丝印 + 逆向 |
| 原厂 PON 实测 | RX −23.4 dBm / TX −6.9 dBm / 3.41 V / 31.5 ℃ / LosInfo=0 / LoidState=0（未认证） | 原厂 Web |

关键纠错记录：ZX279131 的 `0x16000000` 是 **USB3 控制器**，不是 PON SerDes —— 早期照抄 ZX279133
的 `0x16000000` 是这块板长期 `rx_active=0 / xgtc_sync=hunt / onu_state=O1` 的直接原因之一。

## 当前状态

- `target/linux/zte/zx279131/`（target.mk、config-7.3、base-files）、`zx279131-t60g.dts`、
  `zx279131-t60g-diag.dts`、`zx279131-f7010u.dts`、`image/pon-onus.mk` 里的 `Device/zte_t60g`
  profile：**已有骨架**。
- `patches-7.3/420-net-zx279133-pon.patch`：`is_zx279131` 分支保留（SerDes 窗口/ PLL 窗口），
  但 of_match 里 `"zte,zx279131-pon"` 已删除 —— 131 不再走 133 驱动（133 驱动依赖 NPPT，131 没有 NPPT）。
- `patches-7.3/440-net-zx279131-pon.patch`：**新增独立 131 XPON 驱动**
  `drivers/net/ethernet/zte/zx279131-pon.c`（约 1650 行，从零写，不依赖 133 NPPT/NPU 栈）：
  top_crm PLL（仅 +0x40/+0x4c）、131 SerDes 24 字默认表 + 字段序列、XMAC XGPON 初始化
  （mac mode 3 / PLOAM_CFG 0x20 / SnAlloc 0x5947c / Profile 表 0x59890 / EqD 0x59410），
  轮询 PLOAM 状态机 O1→O3→O4→O5（SN/REG_ID + AES-CMAC MIC、Ranging、ACK、Assign_Alloc-ID、
  Deactivate、Disable_Serial_Number），netdev `pon0` + `/sys/class/net/pon0/xpon/*` + debugfs。
  寄存器语义来自 6.18.52 `zx279131-xpon.ko` 反汇编。
- `zx279131-t60g.dts`：`&nppt`、`&pon_serdes`、`&xpcs1` 改 `disabled`，新增根级节点
  `pon@17000000`（compatible `zte,zx279131-pon`，7 窗 reg，`GIC_SPI 23`，`pon_ben_pins`）；
  `zx279131-t60g-diag.dts` 同步加同一节点。
- `package/kernel/linux/modules/zte-zx279131.mk`：`kmod-zte-zx279131-pon`（FILES
  `zx279131-pon.ko`，AutoLoad 32）；`Device/zte_t60g` 的 `DEVICE_PACKAGES` 与 `configs/t60g.config`
  已加入该包；CI 把该 mk 拷进 ZWRT `package/kernel/linux/modules/`。
- `zx279131/config-7.3` 增加 `CONFIG_ZTE_ZX279131_PON=m`。
- 已做的静态验证：`zx279131-pon.c` 用 aarch64 gcc 14.3 交叉编译（W=1）零告警；
  `zx279131-t60g.dtb` / `-diag.dtb` 用内核 7.3.7 dtc 编译通过；440 补丁 `patch --dry-run` 通过。
  **尚未上板、尚未全量构建。**
- 镜像只出 **initramfs FIT**（`IMAGES :=` 为空、DTS 里 `&nand status="disabled"`）：RAM 启动，
  断电回原厂，不写 NAND。
- 完整固件构建在本地编译机（4 核 / 5.8 G，Debian 13）跑 `make -j4`，产物目标
  `bin/targets/zte/zx279131/`。**首次全量构建尚未出产物。**

## 未验证 / 已知风险

1. 新 131 驱动的 XMAC 寄存器偏移取自 133 同 IP 驱动 + 6.18.52 ko 反汇编，是否与 7.3.7 实机逐位一致未上板验证。
2. PON 中断号：原厂 DT 给 `SPI 23`，厂商 F7610U DT 给 `SPI 37`，两者矛盾，未裁定（当前 DT 用 23）。
3. v0.1 只做到 PLOAM 注册到 O5；OMCI（omci0）/ GEM 数据面 / VLAN / PPPoE 尚未实现（计划 v0.2）。
4. 4GE 的 RTL8372N SMI/PHY 地址是猜的，从未上板扫描。
5. 光模块 frontend 节点（GN28L95 @ `0x51` + GPIO 47/48/45）尚未按 131 写进 DTS。
6. LOID / 宽带账号未提供，OLT 侧是否放行未知；原厂 `LoidState=0` 的解释仍悬空。
7. SN/REG_ID 默认由 module param `sn=` / `regid=` 或 DT `zte,serial-number` / `zte,registration-id` 提供，板子实际值未确认。

## 构建

### 云端（GitHub Actions）

`.github/workflows/build-t60g.yml`：Actions → **Build ImmortalWrt/ZWRT (ZTE ZX279131 T60G)** →
Run workflow。跑完自动出 initramfs FIT，可勾选直接发 Release。上游 commit 通过 `zwrt_ref`
输入固定（默认 `5093e54`，与本地编译机一致），`dl/` 与 ccache 走 Actions 缓存，第二次起快很多。

### 本地

```bash
# 在 ZWRT 树里覆盖本仓库的 target/linux/zte
git clone https://github.com/1948067484/ZWRT.git
cd ZWRT && git checkout 5093e54
rm -rf target/linux/zte && cp -a /path/to/T60/target/linux/zte target/linux/
cp /path/to/T60/configs/t60g.config .config
./scripts/feeds update -a && ./scripts/feeds install -a
make defconfig && make -j$(nproc)
# 产物：bin/targets/zte/zx279131/*-initramfs.itb
```

## 目录

```
target/linux/zte/         # 子目标、DTS、PON 补丁、image profile
configs/t60g.config       # 已验证可 defconfig 的完整 .config
scripts/apply_131_pon.py  # 把 131 的 PON 改动以幂等方式写回上游补丁/DTS
docs/                     # 逆向笔记、调试记录、PON uapi 头
```

## 参考

- 同 SoC 的 PonWRT 固件逆向（F7610U/F4610U，compatible `zte,zx279131`）：`zx279131-xpon.ko`
  反汇编 + `board.dtb`，给出 `pon@10e00000` 的 7 段 reg 与 `ethernet@18000000` 的真实布局。
- 原厂全片备份 268,435,456 B（mtd0），保留用于回滚。
