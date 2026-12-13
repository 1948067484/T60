/*
 * T60G (ZX279131) PON UAPI / 寄存器窗口
 *
 * 来源：
 *   - gpondrv.ko DWARF（S_GpondrvArgs / 命令表 / 结构体）
 *   - zx_ponreg.ko DWARF（fpga_ioctl_param / fpga_ioctl）
 *   - zte_xgpon.ko 反汇编（fi_Configure_gmac_vir_remap / fi_Configure_Hw_Init）
 *
 * 注意：
 *   T60G_PON_BASE 是按 pon_base + 0x40000 == 0x17040000 推断的，
 *   最终值必须用原厂 /proc/kallsyms 或启动 printk 确认后再用于写操作。
 */

#ifndef __T60G_PON_UAPI_H__
#define __T60G_PON_UAPI_H__

#include <stdint.h>

/* zx_ponreg.ko：字符设备 major 222，设备名 "fpga" */
#define FPGA_DEV_MAJOR          222

/* fpga_ioctl 命令 */
#define FPGA_IOC_READ_BLOCK     0
#define FPGA_IOC_WRITE_ONE      1
#define FPGA_IOC_READ_ONE       3

/* fpga_ioctl_param，16 字节 */
struct fpga_ioctl_param {
    uint32_t ucReg;   /* +0  ：起始寄存器 / 单个寄存器 */
    uint32_t usData;  /* +4  ：写入值 / 读回值 */
    uint32_t num;     /* +8  ：连续读个数 */
    uint32_t module;  /* +12 ：0=PON, 1=PP, 2=SW, 3=TOPCRM, 4..6=直接物理 */
};

/* module 编号 */
#define FPGA_MODULE_PON         0
#define FPGA_MODULE_PP          1
#define FPGA_MODULE_SW          2
#define FPGA_MODULE_TOPCRM      3

/* ---- 地址窗口 ---- */

/* 已由 zte_xgpon.ko 的 __ioremap 实证 */
#define T60G_GMAC_BASE          0x17040000UL
#define T60G_GMAC_SIZE          0x00040000UL

/* zx279133.dtsi 的 topcrm 地址；T60G 是否完全一致需确认 */
#define T60G_TOPCRM_BASE        0x10E10000UL

/* 推断值，未实测确认 */
#define T60G_PON_BASE           0x17000000UL
#define T60G_PON_SIZE           0x00100000UL

/* ---- XMAC / PON 关键寄存器索引（Hal_ReadXmacReg / Hal_WriteXmacReg） ---- */

#define T60G_XMAC_CFG0          0x16000U
#define T60G_XMAC_CFG1          0x16001U
#define T60G_XMAC_PON_CTRL0     0x16100U
#define T60G_XMAC_PON_CTRL1     0x1610BU
#define T60G_XMAC_PON_MODE_STAT 0x1611DU
#define T60G_XMAC_PON_MAC0      0x16402U
#define T60G_XMAC_PON_MAC1      0x16500U
#define T60G_XMAC_PON_MAC2      0x16501U
#define T60G_XMAC_PON_MAC3      0x16600U
#define T60G_XMAC_PON_MAC4      0x16635U
#define T60G_XMAC_PON_MAC5      0x1688EU
#define T60G_XMAC_PON_MAC6      0x1689FU
#define T60G_XMAC_PON_CTRL2     0x3000AU
#define T60G_XMAC_PON_CTRL3     0x50040U
#define T60G_XMAC_PON_CTRL4     0x500C0U

/* 低层访问：reg 是 32 位字索引，不是字节偏移 */
static inline uint32_t t60g_pon_read(const volatile void *base, uint32_t reg)
{
    return *(volatile const uint32_t *)((const char *)base + ((uintptr_t)reg << 2));
}

static inline void t60g_pon_write(volatile void *base, uint32_t reg, uint32_t val)
{
    *(volatile uint32_t *)((char *)base + ((uintptr_t)reg << 2)) = val;
}

#endif /* __T60G_PON_UAPI_H__ */
