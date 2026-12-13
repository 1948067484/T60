# T60G 原厂备份

- 设备：锐捷 T60G / ZTE 131G，ZX279131，256MB NAND
- 备份时间：2026-12-04
- 入口：Telnet `192.168.1.1:23`，`admin` 登录后 `su` 到 root
- 方式：`cat /dev/mtdX \| base64`，本地解码保存

## 文件

- `t60g_mtd0_full.bin`：256MB 完整镜像，由 mtd1~mtd14 按分区顺序拼接
- `mtd1_u-boot.bin`：u-boot，2MB
- `mtd2_parameter_tags.bin`：parameter tags，4MB
- `mtd3_kernel0.bin`：kernel0，32MB
- `mtd4_middleware.bin`：middleware，4MB
- `mtd5_usercfg.bin`：usercfg，8MB
- `mtd6_kernel1.bin`：kernel1，32MB
- `mtd7_others.bin`：others，6MB
- `mtd8_wlan.bin`：wlan，4MB
- `mtd9_phoneapp.bin`：phoneapp，2MB
- `mtd10_osgi.bin`：osgi，30MB
- `mtd11_plugin_data.bin`：plugin_data，99MB
- `mtd12_osgi1.bin`：osgi1，30MB
- `mtd13_phoneapp1.bin`：phoneapp1，2MB
- `mtd14_GN25L95_datas.bin`：BOSA/光模块数据，1MB
- `t60g.fdt`：运行中的完整 DTB，12416 字节
- `proc_mtd.txt`、`proc_cmdline.txt`、`proc_version.txt`、`uname.txt`、`lsmod.txt`、`dmesg.txt`
- `SHA256SUMS.txt`：全部文件 SHA256

## 分区表（来自 /proc/mtd）

| MTD | 大小 | 名称 |
|---|---|---|
| mtd0 | 0x10000000 (256MB) | whole flash |
| mtd1 | 0x00200000 (2MB) | u-boot |
| mtd2 | 0x00400000 (4MB) | parameter tags |
| mtd3 | 0x02000000 (32MB) | kernel0 |
| mtd4 | 0x00400000 (4MB) | middleware |
| mtd5 | 0x00800000 (8MB) | usercfg |
| mtd6 | 0x02000000 (32MB) | kernel1 |
| mtd7 | 0x00600000 (6MB) | others |
| mtd8 | 0x00400000 (4MB) | wlan |
| mtd9 | 0x00200000 (2MB) | phoneapp |
| mtd10 | 0x01e00000 (30MB) | osgi |
| mtd11 | 0x06300000 (99MB) | plugin_data |
| mtd12 | 0x01e00000 (30MB) | osgi1 |
| mtd13 | 0x00200000 (2MB) | phoneapp1 |
| mtd14 | 0x00100000 (1MB) | GN25L95_datas |

## 重要说明

- 设备上没有 `dd`，所以不是直接读 `/dev/mtd0`；完整镜像是按 mtd1~mtd14 顺序拼接，拼接后正好 268435456 字节。
- 恢复前先核对 `SHA256SUMS.txt`，尤其是 `mtd1_u-boot.bin` 和 `t60g_mtd0_full.bin`。
- 不要先写 u-boot。写错 u-boot 或分区偏移会直接变砖；恢复整片 flash 前先确认 NAND 偏移和坏块处理方式。
- `t60g.fdt` 是运行中 DTB，可用于拆 T60G 的 PON/PP/SW/MDIO/BOSA 节点。
