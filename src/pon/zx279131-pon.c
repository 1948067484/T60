/*
 * ZTE ZX279131 (T60G) standalone XPON driver for Linux 7.3.7
 *
 * Written from scratch for the 7.3.7 ZWRT tree.  It is intentionally NOT
 * layered on the ZX279133 NPPT/NPU stack: the 279131 has no NPPT (the
 * 7.3.7 zx279133-pon.ko cannot bind without a zx279133-eth parent), so
 * this driver talks to the PON/XMAC register block directly.
 *
 * Register map was derived from:
 *   - the 6.18.52 vendor-style zx279131-xpon.ko (disassembly + sysfs ABI)
 *   - the 133 driver in this tree (same XMAC IP, XGPON control plane)
 *   - docs/gpondrv-????.md and docs/serdes-131.md
 *
 * Scope of this first version (v0.1):
 *   - top_crm PLL bring-up (131: only +0x40 / +0x4c, no 133 serdes PLL window)
 *   - 131 SerDes table + field sequence
 *   - XMAC XGPON init sequence (fi_Configure_Hw_Init equivalent)
 *   - credentials (SN / REG_ID), PLOAM state machine O1 -> O3 -> O4 -> O5,
 *     registration, ACK, EqD, alloc-id bookkeeping
 *   - netdev "pon%d" + /sys/class/net/pon0/xpon/ status files
 *   - debugfs /sys/kernel/debug/zx279131-pon/regs and /status
 *
 * Not yet implemented (v0.2):
 *   - OMCI channel (omci0 netdev), GEM data path (TX/RX), VLAN, PPPoE
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/init.h>
#include <linux/iopoll.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/debugfs.h>
#include <linux/unaligned.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/ctype.h>

#define ZX131_DRV_NAME		"zx279131-pon"

/* -------------------------------------------------------------------------
 * XMAC / PON register offsets (byte offsets from pon_base, 0x17000000)
 * ----------------------------------------------------------------------- */
#define XMAC_RESET_CTRL		0x00018	/* mac mode in bits 3:0           */
#define XMAC_CTRL24		0x00024	/* bit16: hw reg enable, bit0      */
#define XMAC_IRQ_MASK		0x00044
#define XMAC_IRQ_STAT		0x00068	/* bits 3:2 cleared at init        */
#define XMAC_MODE_CFG		0x58000
#define XMAC_MODE_CFG1		0x58004
#define XMAC_RX_CFG		0x5800c
#define XMAC_IRQ_EN		0x58010
#define XMAC_IRQ_CFG		0x58014
#define XMAC_IRQ_CFG1		0x58018
#define XMAC_DS_SYNC		0x58414	/* bit4: xgtc sync lost (inverted) */
#define XMAC_DS_CFG		0x5842c
#define XMAC_DS_EN		0x58400	/* bit0: downstream enable         */
#define XMAC_DS_MODE		0x58474
#define XMAC_PLOAM_RX_STAT	0x5851c	/* bit0: PLOAM fifo not empty      */
#define XMAC_PLOAM_RX_DATA	0x58520	/* 12 x BE words                   */
#define XMAC_CAM_CMD		0x58814
#define XMAC_CAM_STAT		0x58818
#define XMAC_CAM_DATA		0x5881c
#define XMAC_GEM_CTRL		0x59008
#define XMAC_GEM_CFG		0x59200
#define XMAC_TCONT_BASE		0x5943c	/* 2 slots per word                */
#define XMAC_ONU_STATE		0x59400	/* [15:0] state, [25:16] onu-id    */
#define XMAC_PON_CFG1		0x59404
#define XMAC_SN_ALLOC		0x5947c	/* 131: high16 0x3ff / 0x43ff      */
#define XMAC_EQD		0x59410
#define XMAC_SN_MIC		0x598f8
#define XMAC_SN_MIC_EXT		0x598f4
#define XMAC_SN_BURST_CTL	0x59844	/* bit0: arm SN burst, bit1: ack   */
#define XMAC_REG_MIC		0x59878
#define XMAC_ACK_MIC		0x5984c
#define XMAC_REGID_BASE		0x59854	/* 9 words, 36 bytes               */
#define XMAC_SN_HI		0x598d8
#define XMAC_SN_LO		0x598dc
#define XMAC_PROF_VALID		0x59428	/* low 12 bits: 1 bit per profile  */
#define XMAC_PROF_BASE		0x59880	/* 131: profile table (4 x 0x14)   */
#define XMAC_PLOAM_TX_STAT	0x59908	/* bit0: busy                      */
#define XMAC_PLOAM_TX_DATA	0x59b08	/* 12 x BE words                   */
#define XMAC_UGEM_CMD		0x5a014
#define XMAC_UGEM_STAT		0x5a018
#define XMAC_UGEM_DATA		0x5a01c
#define XMAC_UGEM_CTRL		0x5a040
#define XMAC_UNICAST_KEY_BASE	0x58c50	/* 4 x BE32 words */
#define XMAC_UNICAST_KEY_CTRL	0x58c60
#define XMAC_UGEMT_KEY_BASE	0x5a0a0	/* 4 x BE32 words */
#define XMAC_UGEMT_KEY_CTRL	0x5a040	/* alias of XMAC_UGEM_CTRL */
/* stock Create_Upstream/Downstream_GemPort: Hal_WriteXmacReg(0x50000|idx)
 * and (0x50080|idx), encoded word index -> byte offset (word << 2).
 * stock allocates the first entry with index 1 (index 0 is skipped).
 */
#define XMAC_GEM_UP_TABLE	0x140000
#define XMAC_GEM_DN_TABLE	0x140200
#define ZX131_OMCI_GEM_IDX	1U
#define XMAC_PLOAM_CFG		0x5a238
#define XMAC_PLOAM_CFG2		0x5a27c
#define XMAC_DS_LOS		0x44014	/* bit5: 1 = signal ok             */
#define XMAC_ODD_CFG1		0x59408	/* 0x2a86 for XGPON                */
#define XMAC_ODD_CFG2		0x59910	/* low16 0x1601 for XG-PON mode 7  */
#define XMAC_ODD_CFG3		0x140100
#define XMAC_ODD_CFG4		0x140300
#define XMAC_ODD_CTRL		0xc0028
#define XMAC_ODD_CTRL2		0x598d4
#define XMAC_ODD_CTRL3		0x44000
#define XMAC_ODD_CTRL4		0x84000

/* SerDes (0x10e40000) */
#define SERDES_RX_STAT		0x68	/* bit4: serdes rx ready           */
#define SERDES_LOOP		0x58

/* top_crm (0x10e10000) */
#define TOPCRM_PLL		0x40	/* bit12: ref clk lock             */
#define TOPCRM_PLL2		0x4c
#define TOPCRM_MISC		0xfc
#define TOPCRM_PON_A		0x38

/* sys_ctrl (0x10e00000) */
#define SYSCTRL_10		0x10
#define SYSCTRL_18		0x18
#define SYSCTRL_20		0x20

/* pin_mux (0x10e20000) */
#define PINMUX_0C		0x0c

enum {
	ZX131_STATE_O1	= 1,
	ZX131_STATE_O3	= 3,
	ZX131_STATE_O4	= 4,
	ZX131_STATE_O5	= 5,
};

#define ZX131_PLOAM_ID_BURST_PROFILE	0x01
#define ZX131_PLOAM_ID_ASSIGN_ONU_ID	0x03
#define ZX131_PLOAM_ID_RANGING_TIME	0x04
#define ZX131_PLOAM_ID_DEACTIVATE	0x05
#define ZX131_PLOAM_ID_DISABLE_SN	0x06
#define ZX131_PLOAM_ID_REQUEST_REG	0x09
#define ZX131_PLOAM_ID_ASSIGN_ALLOC_ID	0x0a
#define ZX131_PLOAM_ID_KEY_CONTROL	0x0d

/* 131 SerDes default table (96 bytes), from zx279131-xpon.ko */
static const u32 zx131_serdes_default[24] = {
	0xe009fef5, 0x400019ff, 0x00001df0, 0x00003034,
	0x00000000, 0x118e2000, 0x00850231, 0x01a1e3e4,
	0xc8000002, 0x08570087, 0x00080000, 0x00000000,
	0x01212000, 0x00793f46, 0x00000000, 0x00000000,
	0x003c0000, 0xea00a013, 0x101038ca, 0x0005a088,
	0x33333333, 0x33333333, 0x03e23333, 0x00000000,
};

static const u8 zx131_aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5,
	0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
	0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
	0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a,
	0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
	0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
	0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
	0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
	0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17,
	0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
	0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
	0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9,
	0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
	0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
	0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94,
	0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68,
	0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

struct zx279131_pon {
	struct device		*dev;
	struct net_device	*ndev;

	void __iomem		*pon_base;
	void __iomem		*serdes;
	void __iomem		*topcrm;
	void __iomem		*sysctrl;
	void __iomem		*pinmux;
	void __iomem		*ncspll;
	void __iomem		*efuse;

	struct delayed_work	work;
	bool			running;
	bool			initialized;
	u32			poll_count;
	u32			poll_limit;

	spinlock_t		lock;
	struct mutex		poll_lock;

	/* link / state */
	u8			onu_state;
	u16			onu_id;
	u32			eqd;
	unsigned long		ranging_deadline;
	bool			emergency_stop;
	bool			keys_derived;

	/* XG-PON PLOAM/OMCI key material derived from regid/SN/burst profile */
	u8			ploam_key[16];
	u8			omci_key[16];
	u8			key_enc_key[16];
	u8			key_exchange_key[16];
	u8			key_exchange_state;
	u8			key_index;
	u8			key_seq;

	/* credentials */
	u8			sn_bytes[8];
	char			sn_str[24];
	u8			regid_bytes[36];
	char			regid_str[80];
	u8			pon_tag[8];

	/* counters (diagnostics) */
	u32			ploam_rx_cnt;
	u32			ploam_tx_cnt;
	u32			ploam_tx_err;
	u32			sn_burst_cnt;
	u32			deactivate_cnt;
	u32			ranging_timeouts;
	u32			state_changes;
	u8			last_ploam_id;
	u8			last_ploam_seq;
	u32			ploam_seen[8];
	u8			last_other_id;
	u8			last_other_msg[48];
	bool			sn_burst_armed;

	/* 15 T-CONT slots (slot 0 is the OMCC/default one) */
	u16			ploam_alloc_ids[15];
	u16			last_assigned_alloc_id;

	struct dentry		*dbgdir;
	struct gpio_desc	*txp;
	int			irq;
	atomic_t		irq_events;
	atomic_t		sn_req_events;
	atomic_t		eop_events;
	atomic_t		ept_events;
};

static struct zx279131_pon *g_pon;

/* PON GEM data path bookkeeping (filled by omci1 MIB handler) */
struct zx131_data_gem {
	u16 gemid;
	u8 idx;
	bool up;
	bool down;
};
static DEFINE_SPINLOCK(zx131_data_lock);
static struct zx131_data_gem zx131_data_gems[32];
static int zx131_data_gem_cnt;

typedef void (*zx131_pon_tx_fn)(struct sk_buff *skb);
static zx131_pon_tx_fn zx131_tx_data_cb;

typedef void (*zx131_pon_omci_rx_fn)(const void *data, u32 len,
				     u32 w0, u32 w1, u32 w3);
static zx131_pon_omci_rx_fn zx131_omci_rx_cb;

int zx279131_pon_register_omci_rx(zx131_pon_omci_rx_fn fn)
{
	WRITE_ONCE(zx131_omci_rx_cb, fn);
	return 0;
}
EXPORT_SYMBOL_GPL(zx279131_pon_register_omci_rx);

typedef void (*zx131_pon_rx_fn)(const void *data, u32 len, int qidx,
				u32 w0, u32 w1, u32 w3);
extern int zx279131_eth_register_pon_rx(zx131_pon_rx_fn fn, void *ctx);

/* module parameters (override DT) */
static char *zx131_sn_param;
module_param_named(sn, zx131_sn_param, charp, 0444);
MODULE_PARM_DESC(sn, "GPON/XGPON serial number (12-16 chars, e.g. ZTEG01234567)");

static char *zx131_regid_param;
module_param_named(regid, zx131_regid_param, charp, 0444);
MODULE_PARM_DESC(regid, "Registration ID / LOID (max 36 chars, or 0x-prefixed hex)");

static int zx131_stop_stage;
module_param_named(stop, zx131_stop_stage, int, 0444);

static int zx131_xstop;
module_param_named(xstop, zx131_xstop, int, 0444);

static int zx131_autopoll = 1;
module_param_named(autopoll, zx131_autopoll, int, 0444);
MODULE_PARM_DESC(autopoll, "start periodic poll work at probe (default 1)");

static int zx131_maskirq;
module_param_named(maskirq, zx131_maskirq, int, 0444);
MODULE_PARM_DESC(maskirq, "mask all PON/XMAC hardware interrupts after hw_init");

static int zx131_bosa = 1;
module_param_named(bosa, zx131_bosa, int, 0444);
MODULE_PARM_DESC(bosa, "power up BOSA (tx-power GPIO + GN28L95 page6 reg0x6e bit6) at probe");
static int zx131_bosa_cycle = 1;
module_param_named(bosa_cycle, zx131_bosa_cycle, int, 0444);
MODULE_PARM_DESC(bosa_cycle, "power-cycle BOSA through tx-power GPIO at probe (default 1)");
static int zx131_step;

static bool zx131_checkpoint(void)
{
	zx131_step++;
	pr_info("z131: step %d\n", zx131_step);
	return zx131_stop_stage && zx131_step >= zx131_stop_stage;
}

static struct zx279131_pon *zx131_from_dev(struct device *dev)
{
	struct net_device *ndev = to_net_dev(dev);

	return *(struct zx279131_pon **)netdev_priv(ndev);
}

/* -------------------------------------------------------------------------
 * register accessors
 * ----------------------------------------------------------------------- */
static inline u32 zx131_rd(struct zx279131_pon *pon, u32 off)
{
	return readl(pon->pon_base + off);
}

static inline void zx131_wr(struct zx279131_pon *pon, u32 off, u32 val)
{
	writel(val, pon->pon_base + off);
}

static inline void zx131_rmw(struct zx279131_pon *pon, u32 off, u32 clr, u32 set)
{
	u32 v = zx131_rd(pon, off);

	zx131_wr(pon, off, (v & ~clr) | set);
}

/* -------------------------------------------------------------------------
 * AES-128 / AES-CMAC (PLOAM MIC, ITU-T G.987.3)
 * ----------------------------------------------------------------------- */
static inline u8 zx131_aes_xtime(u8 x)
{
	return (x << 1) ^ ((x & 0x80) ? 0x1b : 0x00);
}

static void zx131_aes128_encrypt_block(const u8 key[16], const u8 in[16],
				       u8 out[16])
{
	static const u8 rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
	};
	u8 rk[176];
	u8 state[16];
	unsigned int i, r, c;

	memcpy(rk, key, 16);
	for (i = 4; i < 44; i++) {
		u8 t[4];

		memcpy(t, &rk[(i - 1) * 4], 4);
		if ((i & 3) == 0) {
			u8 tmp = t[0];

			t[0] = zx131_aes_sbox[t[1]] ^ rcon[(i / 4) - 1];
			t[1] = zx131_aes_sbox[t[2]];
			t[2] = zx131_aes_sbox[t[3]];
			t[3] = zx131_aes_sbox[tmp];
		}
		rk[i * 4 + 0] = rk[(i - 4) * 4 + 0] ^ t[0];
		rk[i * 4 + 1] = rk[(i - 4) * 4 + 1] ^ t[1];
		rk[i * 4 + 2] = rk[(i - 4) * 4 + 2] ^ t[2];
		rk[i * 4 + 3] = rk[(i - 4) * 4 + 3] ^ t[3];
	}

	for (i = 0; i < 16; i++)
		state[i] = in[i] ^ rk[i];

	for (r = 1; r <= 10; r++) {
		u8 t;

		for (i = 0; i < 16; i++)
			state[i] = zx131_aes_sbox[state[i]];

		t = state[1];
		state[1] = state[5];
		state[5] = state[9];
		state[9] = state[13];
		state[13] = t;

		t = state[2];
		state[2] = state[10];
		state[10] = t;
		t = state[6];
		state[6] = state[14];
		state[14] = t;

		t = state[15];
		state[15] = state[11];
		state[11] = state[7];
		state[7] = state[3];
		state[3] = t;

		if (r < 10) {
			for (c = 0; c < 4; c++) {
				u8 *col = &state[c * 4];
				u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				u8 tm = a0 ^ a1 ^ a2 ^ a3;

				col[0] ^= tm ^ zx131_aes_xtime(a0 ^ a1);
				col[1] ^= tm ^ zx131_aes_xtime(a1 ^ a2);
				col[2] ^= tm ^ zx131_aes_xtime(a2 ^ a3);
				col[3] ^= tm ^ zx131_aes_xtime(a3 ^ a0);
			}
		}

		for (i = 0; i < 16; i++)
			state[i] ^= rk[r * 16 + i];
	}

	memcpy(out, state, 16);
	memzero_explicit(rk, sizeof(rk));
	memzero_explicit(state, sizeof(state));
}

static void zx131_aes_cmac_subkey(const u8 in[16], u8 out[16])
{
	u8 carry = 0;
	int i;

	for (i = 15; i >= 0; i--) {
		u8 next = (in[i] & 0x80) ? 1 : 0;

		out[i] = (in[i] << 1) | carry;
		carry = next;
	}
	if (in[0] & 0x80)
		out[15] ^= 0x87;
}

static void zx131_aes_cmac(const u8 key[16], const u8 *msg, size_t len,
			   u8 mac[16])
{
	u8 zero[16] = { 0 };
	u8 l[16], k1[16], k2[16];
	u8 x[16] = { 0 }, y[16], m_last[16];
	size_t n, i, j, rem;
	bool complete;

	zx131_aes128_encrypt_block(key, zero, l);
	zx131_aes_cmac_subkey(l, k1);
	zx131_aes_cmac_subkey(k1, k2);

	n = (len + 15) / 16;
	if (n == 0) {
		n = 1;
		complete = false;
	} else {
		complete = (len % 16) == 0;
	}

	if (complete) {
		for (i = 0; i < 16; i++)
			m_last[i] = msg[(n - 1) * 16 + i] ^ k1[i];
	} else {
		rem = len % 16;
		memset(m_last, 0, 16);
		for (i = 0; i < rem; i++)
			m_last[i] = msg[(n - 1) * 16 + i];
		m_last[rem] = 0x80;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i < n - 1; i++) {
		for (j = 0; j < 16; j++)
			y[j] = x[j] ^ msg[i * 16 + j];
		zx131_aes128_encrypt_block(key, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zx131_aes128_encrypt_block(key, y, mac);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(x, sizeof(x));
	memzero_explicit(y, sizeof(y));
	memzero_explicit(m_last, sizeof(m_last));
}

static void zx131_calc_ploam_mic_key(const u8 key[16], const u8 ploam40[40],
				     u8 dir, u8 mic8[8])
{
	u8 buf[41], full_mac[16];

	buf[0] = dir;
	memcpy(&buf[1], ploam40, 40);
	zx131_aes_cmac(key, buf, 41, full_mac);
	memcpy(mic8, full_mac, 8);
	memzero_explicit(full_mac, sizeof(full_mac));
}

static void zx131_calc_ploam_mic_activation(const u8 ploam40[40], u8 dir,
					    u8 mic8[8])
{
	static const u8 act_key[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};

	/* Stock setSnMIC/setRegistrationMIC/send_registration_msg use the
	 * separate activation key at XgponDataBase+0x2749, which
	 * fi_reset_database() initializes to 0x55 and generate_key() never
	 * updates.  Only ACK/Key_Control traffic uses DB+0x2739 (derived).
	 */
	zx131_calc_ploam_mic_key(act_key, ploam40, dir, mic8);
}

static void zx131_calc_ploam_mic(struct zx279131_pon *pon, const u8 ploam40[40],
				 u8 dir, u8 mic8[8])
{
	static const u8 def_key[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};
	u8 key[16];

	if (pon->keys_derived)
		memcpy(key, pon->ploam_key, sizeof(key));
	else
		memcpy(key, def_key, sizeof(key));
	zx131_calc_ploam_mic_key(key, ploam40, dir, mic8);
	memzero_explicit(key, sizeof(key));
}

/*
 * Stock zte_xgpon.ko generate_key() (at 0xb650):
 *   K0 = AES-CMAC(0x55*16, regid[36])
 *   K1 = AES-CMAC(K0, SN[8] || BurstProfile.msg[25..32][8] || "SessionK\0")
 *   OMCIIntegrityKey  = AES-CMAC(K1, "OMCIIntegrityKey")
 *   PLOAMIntegrityKey = AES-CMAC(K1, "PLOAMIntegrtyKey"  <-- stock spelling, 16B)
 *   KeyEncryptionKey  = AES-CMAC(K1, "KeyEncryptionKey")
 * The derived PLOAM key was verified against the OLT's downstream
 * Key_Control MICs (dir=0x01), all three captured messages match exactly.
 * setSnMIC()/update_sn_mic() runs BEFORE generate_key() on the first
 * burst profile, so the initial SN MIC still uses the 0x55 default key.
 */
static void zx131_derive_keys(struct zx279131_pon *pon)
{
	static const u8 def_key[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};
	static const u8 session_label[8] = {
		'S', 'e', 's', 's', 'i', 'o', 'n', 'K',
	};
	static const u8 omci_label[16] = {
		'O', 'M', 'C', 'I', 'I', 'n', 't', 'e',
		'g', 'r', 'i', 't', 'y', 'K', 'e', 'y',
	};
	static const u8 ploam_label[16] = {
		'P', 'L', 'O', 'A', 'M', 'I', 'n', 't',
		'e', 'g', 'r', 't', 'y', 'K', 'e', 'y',
	};
	static const u8 enc_label[16] = {
		'K', 'e', 'y', 'E', 'n', 'c', 'r', 'y',
		'p', 't', 'i', 'o', 'n', 'K', 'e', 'y',
	};
	u8 k0[16], k1[16], in24[24];

	zx131_aes_cmac(def_key, pon->regid_bytes, 36, k0);
	memcpy(&in24[0], pon->sn_bytes, 8);
	memcpy(&in24[8], pon->pon_tag, 8);
	memcpy(&in24[16], session_label, 8);
	zx131_aes_cmac(k0, in24, sizeof(in24), k1);
	zx131_aes_cmac(k1, omci_label, 16, pon->omci_key);
	zx131_aes_cmac(k1, ploam_label, 16, pon->ploam_key);
	zx131_aes_cmac(k1, enc_label, 16, pon->key_enc_key);
	pon->keys_derived = true;

	dev_info(pon->dev, "keys derived: ploam=%16phN omci=%16phN\n",
		 pon->ploam_key, pon->omci_key);
	memzero_explicit(k0, sizeof(k0));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(in24, sizeof(in24));
}

static u8 zx131_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return 0;
}

/* -------------------------------------------------------------------------
 * PLOAM / control plane primitives (131 XMAC)
 * ----------------------------------------------------------------------- */
static void zx131_set_state(struct zx279131_pon *pon, u8 state, u16 onu_id)
{
	u32 val;
	u16 id = onu_id & 0x3ff;

	pon->onu_state = state;
	pon->onu_id = id;

	val = zx131_rd(pon, XMAC_ONU_STATE);
	val &= ~((0x3ffU << 16) | 0x1fU);
	val |= ((u32)id << 16) | (state & 0x1fU);
	zx131_wr(pon, XMAC_ONU_STATE, val);

	/*
	 * Vendor zx_xpon_hw_set_onu_state(): state O5 sets bit16 of 0x24
	 * (and clears bit0), all other states clear bit16.
	 */
	if (state == ZX131_STATE_O5) {
		zx131_rmw(pon, XMAC_CTRL24, BIT(16) | BIT(0), BIT(16));
		if (pon->ndev)
			netif_carrier_on(pon->ndev);
	} else {
		zx131_rmw(pon, XMAC_CTRL24, BIT(16) | BIT(0), 0);
		if (pon->ndev)
			netif_carrier_off(pon->ndev);
	}

	pon->state_changes++;
	dev_dbg(pon->dev, "state -> O%u onu_id=%u\n", state, id);
}

static void zx131_set_upstream(struct zx279131_pon *pon, bool enable)
{
	u32 val;

	/* T60G stock 4.1.25 fi_Configure_Ponmac_Set_Upstream_Enable(0/1):
	 * normal O3/O4/O5 enable (arg 1) -> set bit1, clear bit0, clear bit3
	 * disable (arg 0)                -> clear bit1, set bit0
	 * bit3=1 is continuous-transmitter mode (arg 2), NOT normal enable.
	 */
	if (enable) {
		val = zx131_rd(pon, 0x59800);
		zx131_wr(pon, 0x59800, val | BIT(1));
		val = zx131_rd(pon, 0x59800);
		zx131_wr(pon, 0x59800, val & ~BIT(0));
		val = zx131_rd(pon, 0x59800);
		zx131_wr(pon, 0x59800, val & ~BIT(3));
	} else {
		val = zx131_rd(pon, 0x59800);
		zx131_wr(pon, 0x59800, val & ~BIT(1));
		val = zx131_rd(pon, 0x59800);
		zx131_wr(pon, 0x59800, val | BIT(0));
	}
}

static void zx131_set_sn_alloc(struct zx279131_pon *pon, bool en)
{
	/* T60G stock 4.1.25 fi_Configure_SN_AllocId_Set(): g_xgspon_mode==0
	 * (mode 3 / XG-PON1) uses 0x3ff (0x43ff en / 0x03ff dis), NOT 0x3fe.
	 */
	u32 hi = (en ? 0x43ffU : 0x03ffU) << 16;
	u32 val;

	val = zx131_rd(pon, XMAC_SN_ALLOC);
	zx131_wr(pon, XMAC_SN_ALLOC, (val & 0xffffU) | hi);
	/* Stock g_xgspon_mode==0 (XG-PON1): 0x59480 is NOT armed; clear stale upper16. */
	val = zx131_rd(pon, 0x59480);
	zx131_wr(pon, 0x59480, val & 0xffffU);
}

static void zx131_update_sn_mic(struct zx279131_pon *pon)
{
	u8 msg[40];
	u8 mic[8];
	u32 val, delay = get_random_u32() % 0x1d28f;

	dev_dbg(pon->dev, "sn_mic: delay=%#x\n", delay);
	zx131_wr(pon, 0x5940c, delay);
	zx131_wr(pon, XMAC_ODD_CFG1, 0x2a86); /* XG-PON1 mode 3 upstream speed para */
	zx131_wr(pon, XMAC_PLOAM_CFG, 0x20);
	dev_dbg(pon->dev, "sn_mic: cfg regs written\n");

	memset(msg, 0, sizeof(msg));
	msg[0] = 0x03;
	msg[1] = 0xff;
	msg[2] = 0x01;
	msg[3] = 0x00;
	memcpy(&msg[4], pon->sn_bytes, 8);
	put_unaligned_be32(delay, &msg[12]);
	msg[36] = 0x00; /* mode 3 (XG-PON1): byte36 = 0 per stock setSnMIC */

	zx131_calc_ploam_mic_activation(msg, 0x02, mic);
	dev_dbg(pon->dev, "sn_mic: mic=%*phN\n", 8, mic);
	zx131_wr(pon, XMAC_SN_MIC, get_unaligned_be32(&mic[0]));
	zx131_wr(pon, XMAC_SN_MIC + 4, get_unaligned_be32(&mic[4]));
	dev_dbg(pon->dev, "sn_mic: mic regs written\n");

	val = zx131_rd(pon, XMAC_SN_MIC_EXT);
	val = (val & 0x00ffffff) | ((u32)msg[36] << 24); /* stock setSnMIC: bits31..24 = msg[36], mode3 -> 0 */
	zx131_wr(pon, XMAC_SN_MIC_EXT, val);
	dev_dbg(pon->dev, "sn_mic: ext written\n");

	val = zx131_rd(pon, XMAC_SN_BURST_CTL);
	zx131_wr(pon, XMAC_SN_BURST_CTL, val | BIT(0));
	dev_dbg(pon->dev, "sn_mic: burst ctl armed\n");
	pon->sn_burst_armed = true;
}

static void zx131_update_reg_mic(struct zx279131_pon *pon, u8 seq_no)
{
	u8 msg[40];
	u8 mic[8];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x02;
	msg[3] = seq_no;
	memcpy(&msg[4], pon->regid_bytes, 36);

	zx131_calc_ploam_mic_activation(msg, 0x02, mic);
	zx131_wr(pon, XMAC_REG_MIC, get_unaligned_be32(&mic[0]));
	zx131_wr(pon, XMAC_REG_MIC + 4, get_unaligned_be32(&mic[4]));
}

/* stock setAckMIC(): fixed 40-byte PLOAM header {onu_id, 0x09, 0x00, 0x01}
 * followed by 35 zero bytes, MIC written to XMAC 0x5984c/0x59850, then
 * arm bit1 of 0x59844.  The 0x01 at msg[4] is essential.
 */
static void zx131_set_ack_mic(struct zx279131_pon *pon)
{
	u8 msg[40];
	u8 mic[8];
	u32 val;

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x09;
	msg[3] = 0x00;
	msg[4] = 0x01;

	zx131_calc_ploam_mic(pon, msg, 0x02, mic);
	zx131_wr(pon, XMAC_ACK_MIC, get_unaligned_be32(&mic[0]));
	zx131_wr(pon, XMAC_ACK_MIC + 4, get_unaligned_be32(&mic[4]));

	val = zx131_rd(pon, XMAC_SN_BURST_CTL);
	zx131_wr(pon, XMAC_SN_BURST_CTL, val | BIT(1));
}

static void zx131_tx_ploam_msg(struct zx279131_pon *pon, u8 msg[48])
{
	unsigned int i;
	u32 busy = 0;

	if (readl_poll_timeout_atomic(pon->pon_base + XMAC_PLOAM_TX_STAT, busy,
				      !(busy & BIT(0)), 2, 200)) {
		pon->ploam_tx_err++;
		return;
	}
	for (i = 0; i < 12; i++)
		writel(get_unaligned_be32(&msg[i * 4]),
		       pon->pon_base + XMAC_PLOAM_TX_DATA + i * 4);
	writel(1, pon->pon_base + XMAC_PLOAM_TX_STAT);
	pon->ploam_tx_cnt++;
}

static void zx131_send_ploam(struct zx279131_pon *pon, u8 msg[48])
{
	zx131_calc_ploam_mic(pon, msg, 0x02, &msg[40]);
	zx131_tx_ploam_msg(pon, msg);
}

static void zx131_send_ploam_activation(struct zx279131_pon *pon, u8 msg[48])
{
	zx131_calc_ploam_mic_activation(msg, 0x02, &msg[40]);
	zx131_tx_ploam_msg(pon, msg);
}

/*
 * XG-PON key exchange (stock zte_xgpon.ko p_operation_key_exchange_machine).
 * OLT sends PLOAM id 0x0d (Key_Control, msg[5]=0 request); ONU replies with
 * upstream PLOAM id 0x05: msg[4]=0 Key_Report (new key), msg[5]=0 key index.
 * After OLT confirm (msg[5]=1), ONU installs the UGEMT key and sends
 * upstream id 0x05 msg[4]=1 (Key_Confirm) with the same key.
 */
static void zx131_send_key_msg(struct zx279131_pon *pon, u8 seq, u8 key_idx,
			       bool confirm)
{
	u8 msg[48];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x05;		/* upstream Key_Report / Key_Confirm */
	msg[3] = seq;
	msg[4] = confirm ? 0x01 : 0x00;
	msg[5] = key_idx & 0x3;
	memcpy(&msg[8], pon->key_exchange_key, 16);
	zx131_send_ploam(pon, msg);
	memzero_explicit(msg, sizeof(msg));
}

static void zx131_write_unicast_key(struct zx279131_pon *pon, const u8 key[16],
				    u8 key_idx)
{
	u32 ctrl;
	int i;

	for (i = 0; i < 1000; i++) {
		ctrl = zx131_rd(pon, XMAC_UNICAST_KEY_CTRL);
		if (!(ctrl & BIT(29)))
			break;
		udelay(1);
	}
	if (i == 1000)
		dev_warn(pon->dev, "unicast-key ctrl busy before write (ctrl=%#x)\n",
			 ctrl);
	ctrl &= ~(3U << 30);
	ctrl |= ((u32)(key_idx & 0x3) << 30) | BIT(29);
	for (i = 0; i < 4; i++)
		zx131_wr(pon, XMAC_UNICAST_KEY_BASE + i * 4,
			 get_unaligned_be32(&key[i * 4]));
	zx131_wr(pon, XMAC_UNICAST_KEY_CTRL, ctrl);
	for (i = 0; i < 1000; i++) {
		if (!(zx131_rd(pon, XMAC_UNICAST_KEY_CTRL) & BIT(0)))
			break;
		udelay(1);
	}
	if (i == 1000)
		dev_warn(pon->dev, "unicast-key ctrl bit0 did not clear\n");
}

static void zx131_write_ugemt_key(struct zx279131_pon *pon, const u8 key[16],
				  u8 key_idx)
{
	u32 ctrl;
	int i;

	ctrl = zx131_rd(pon, XMAC_UGEMT_KEY_CTRL);
	ctrl &= ~BIT(2);
	zx131_wr(pon, XMAC_UGEMT_KEY_CTRL, ctrl);
	ctrl |= BIT(2);
	ctrl = (ctrl & ~0x3U) | (key_idx & 0x3);
	/* stock writes key words in reverse register order: 0x1682b..0x16828 */
	for (i = 0; i < 4; i++)
		zx131_wr(pon, XMAC_UGEMT_KEY_BASE + (3 - i) * 4,
			 get_unaligned_be32(&key[i * 4]));
	zx131_wr(pon, XMAC_UGEMT_KEY_CTRL, ctrl);
}

static void zx131_key_new_cycle(struct zx279131_pon *pon, u8 seq, u8 key_idx)
{
	get_random_bytes(pon->key_exchange_key, sizeof(pon->key_exchange_key));
	zx131_write_unicast_key(pon, pon->key_exchange_key, key_idx);
	zx131_send_key_msg(pon, seq, key_idx, false);
	pon->key_exchange_state = 2;
	dev_info(pon->dev,
		 "Key_Control: new key generated, Key_Report sent (seq=%u idx=%u key=%16phN)\n",
		 seq, key_idx, pon->key_exchange_key);
}

static void zx131_key_handle_control(struct zx279131_pon *pon, const u8 msg[48],
				     u16 msg_onu_id)
{
	u8 seq = msg[3];
	u8 req = msg[5];
	u8 key_idx = msg[6] & 0x3;

	if (pon->onu_state != ZX131_STATE_O5 || msg_onu_id != pon->onu_id)
		return;
	if (req != 0x00 && req != 0x01)
		return;

	pon->key_seq = seq;
	pon->key_index = key_idx;
	dev_info(pon->dev,
		 "Key_Control seq=%u req=%u idx=%u state=%u msg=%48phN\n",
		 seq, req, key_idx, pon->key_exchange_state, msg);

	if (req == 0x00) {
		/* op0: initial request, retry in state2, or new cycle in state4 */
		if (pon->key_exchange_state == 0 ||
		    pon->key_exchange_state == 4) {
			zx131_key_new_cycle(pon, seq, key_idx);
		} else if (pon->key_exchange_state == 2) {
			zx131_send_key_msg(pon, seq, key_idx, false);
			dev_info(pon->dev,
				 "Key_Control: retry Key_Report sent (seq=%u idx=%u)\n",
				 seq, key_idx);
		}
		return;
	}

	/* req == 1 (Key_Confirm from OLT): install UGEMT key + send confirm */
	if (pon->key_exchange_state == 2 || pon->key_exchange_state == 4) {
		zx131_write_ugemt_key(pon, pon->key_exchange_key, key_idx);
		zx131_send_key_msg(pon, seq, key_idx, true);
		pon->key_exchange_state = 4;
		dev_info(pon->dev,
			 "Key_Control: UGEMT key written, Key_Confirm sent (seq=%u idx=%u state->4)\n",
			 seq, key_idx);
	}
}

static void zx131_send_ack(struct zx279131_pon *pon, u8 seq_no)
{
	u8 msg[48];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x09;
	msg[3] = seq_no;
	zx131_send_ploam(pon, msg);
}

static void zx131_send_registration(struct zx279131_pon *pon, u8 seq_no)
{
	u8 msg[48];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x02;
	msg[3] = seq_no;
	memcpy(&msg[4], pon->regid_bytes, 36);
	zx131_send_ploam_activation(pon, msg);
	memzero_explicit(msg, sizeof(msg));
}

static void zx131_set_eqd(struct zx279131_pon *pon, u32 eqd, u8 flag)
{
	u32 reg;

	if (!(flag & BIT(0))) {
		if (flag & BIT(1))
			eqd = (pon->eqd > eqd) ? (pon->eqd - eqd) : 0;
		else
			eqd = pon->eqd + eqd;
	}
	pon->eqd = eqd;

	/* XGPON (mac_mode 3) word/frame/bit packing */
	{
		u32 w3 = eqd >> 3;
		u32 word_off = w3 % 0x97e0;
		u32 frame_off = eqd / 0x4bf00;
		u32 bit_off = eqd & 0x7;

		reg = (word_off & 0x3ffff) |
		      ((frame_off & 0x1f) << 18) |
		      ((bit_off & 0x7) << 23);
	}
	zx131_wr(pon, XMAC_EQD, reg);
}

static u8 zx131_dbg_bp[48];

static void zx131_set_profile(struct zx279131_pon *pon, const u8 msg[48])
{
	memcpy(zx131_dbg_bp, msg, 48);
	u8 prof_idx = msg[4] & 0x3;
	u8 fec_ind = msg[4] >> 4;
	u8 fec_valid = msg[5] & 0x1;
	u8 delim_len = msg[6] & 0xf;
	u8 pream_len = msg[15] & 0xf;
	u8 pream_rep = msg[16] & 0x1f; /* XG-PON (mac_mode 3): vendor masks to 5 bits */
	u8 pream[8] = { 0 };
	u8 delim[8] = { 0 };
	u32 val, ctrl, base_off;
	unsigned int shift = prof_idx * 2;

	if (pream_len == 0 || pream_len > 8 || delim_len > 8)
		return;
	dev_dbg(pon->dev, "profile: idx=%u fec_ind=%u fec_valid=%u delim=%u pream=%u rep=%u\n",
		 prof_idx, fec_ind, fec_valid, delim_len, pream_len, pream_rep);

	memcpy(delim, &msg[7], delim_len);
	memcpy(pream, &msg[17], pream_len);
	memcpy(pon->pon_tag, &msg[25], 8);

	/* vendor zx_xpon_hw_set_profile(): bits 8..11 = msg[4] upper nibble,
	 * bit (idx*2) always valid, bit (idx*2+1) valid per msg[5] bit0.
	 */
	/* stock Set_Profile preserves byte1 (bits 8..15) exactly */
	val = zx131_rd(pon, XMAC_PROF_VALID);
	val |= BIT(shift);
	if (fec_valid)
		val |= BIT(shift + 1);
	else
		val &= ~BIT(shift + 1);
	zx131_wr(pon, XMAC_PROF_VALID, val);

	ctrl = (pream_len & 0xf) | ((u32)(delim_len & 0xf) << 8) |
	       ((u32)pream_rep << 16);
	base_off = XMAC_PROF_BASE + (u32)prof_idx * 0x14;
	writel(ctrl, pon->pon_base + base_off);
	writel(get_unaligned_be32(&pream[0]), pon->pon_base + base_off + 0x04);
	writel(get_unaligned_be32(&pream[4]), pon->pon_base + base_off + 0x08);
	writel(get_unaligned_be32(&delim[0]), pon->pon_base + base_off + 0x0c);
	writel(get_unaligned_be32(&delim[4]), pon->pon_base + base_off + 0x10);
}

static void zx131_write_tcont(struct zx279131_pon *pon, unsigned int idx,
			      u16 alloc_id, bool enable)
{
	u32 off, entry, val;

	if (idx >= 30)
		return;

	off = XMAC_TCONT_BASE + 4 * ((idx + 1) >> 1);
	entry = (alloc_id & 0x3fff) | (enable ? BIT(14) : 0);
	val = zx131_rd(pon, off);

	if (idx == 0 || (((idx + 1) & 1) == 0))
		val = (val & 0xffff0000) | entry;
	else
		val = (val & 0x0000ffff) | (entry << 16);

	zx131_wr(pon, off, val);
}

static void zx131_cam_write(struct zx279131_pon *pon, u16 gem_port, u32 attr)
{
	u32 cur, next;
	int i;

	writel((gem_port & 0xffff) | BIT(27), pon->pon_base + XMAC_CAM_CMD);
	for (i = 0; i < 100; i++) {
		if (zx131_rd(pon, XMAC_CAM_STAT))
			break;
		udelay(10);
	}

	cur = zx131_rd(pon, XMAC_CAM_DATA);
	next = attr ? ((cur & ~0x3U) | (attr & 0x3U)) : (cur & ~0x3U);

	writel(gem_port & 0xffff, pon->pon_base + XMAC_CAM_CMD);
	writel(next, pon->pon_base + XMAC_CAM_DATA);
	for (i = 0; i < 100; i++) {
		if (zx131_rd(pon, XMAC_CAM_STAT))
			break;
		udelay(10);
	}
}

static void zx131_ugem_write(struct zx279131_pon *pon, u16 gem_port, bool aes_en)
{
	int i;

	writel(gem_port & 0xffff, pon->pon_base + XMAC_UGEM_CMD);
	writel(aes_en ? 1U : 0U, pon->pon_base + XMAC_UGEM_DATA);
	for (i = 0; i < 100; i++) {
		if (zx131_rd(pon, XMAC_UGEM_STAT))
			break;
		udelay(10);
	}
}

/* stock fi_Configure_Ponmac_Create_Omci_Channel():
 *   1. Creat_Omcc_Tcont(onu_id)              -> TCONT slot0 = onu_id | BIT14
 *   2. Create_Upstream_GemPort(onu_id)        -> 0x140000 + idx*4 = onu_id
 *   3. Create_Downstream_GemPort(onu_id)      -> CAM[onu_id] |= 2,
 *                                                0x140200 + idx*4 = onu_id
 *   4. Hal_WriteXmacReg(0x16480, onu_id)      -> 0x59200 = onu_id
 * Stock's database starts allocation at index 1; OMCI is the only GEM port
 * created before O5, so use fixed index 1 here.
 */
static void zx131_create_omci_channel(struct zx279131_pon *pon, u16 onu_id)
{
	u32 up_off = XMAC_GEM_UP_TABLE + 2 * 4; /* OEM zte_xgpon.ko: OMCI GEM slot is 0x140008 */
	u32 dn_off = XMAC_GEM_DN_TABLE + ZX131_OMCI_GEM_IDX * 4;

	zx131_write_tcont(pon, 0, onu_id, true);
	zx131_wr(pon, XMAC_GEM_UP_TABLE, 0x3ff);
	zx131_wr(pon, up_off, onu_id & 0xffff);
	zx131_cam_write(pon, onu_id, 2);
	zx131_ugem_write(pon, onu_id, false);
	zx131_wr(pon, dn_off, onu_id & 0xffff);
	zx131_wr(pon, XMAC_GEM_CFG, onu_id & 0xffff);
	zx131_wr(pon, XMAC_ODD_CFG3, zx131_rd(pon, XMAC_ODD_CFG3) | BIT(2));
	zx131_wr(pon, XMAC_ODD_CFG4, zx131_rd(pon, XMAC_ODD_CFG4) | BIT(2));
	zx131_cam_write(pon, 0x3ff, 1);
	zx131_cam_write(pon, 0x3fe, 1);
	dev_info(pon->dev,
		 "OMCI channel onu_id=%u tcont0=%#x up0=%#x up2=%#x ugem=%#x gem_cfg=%#x cfg3/4=%#x/%#x\n",
		 onu_id, zx131_rd(pon, XMAC_TCONT_BASE),
		 zx131_rd(pon, XMAC_GEM_UP_TABLE), zx131_rd(pon, up_off),
		 zx131_rd(pon, XMAC_UGEM_DATA),
		 zx131_rd(pon, XMAC_GEM_CFG),
		 zx131_rd(pon, XMAC_ODD_CFG3), zx131_rd(pon, XMAC_ODD_CFG4));
}

/* -------------------------------------------------------------------------
 * PON GEM data path helpers exported to omci1.ko
 * ----------------------------------------------------------------------- */
int zx279131_pon_register_tx(void (*fn)(struct sk_buff *skb))
{
	WRITE_ONCE(zx131_tx_data_cb, fn);
	pr_info("zx131: register tx cb %ps\n", fn);
	return 0;
}
EXPORT_SYMBOL_GPL(zx279131_pon_register_tx);

static u16 zx131_tcont_entry(struct zx279131_pon *pon, unsigned int idx)
{
	u32 off = XMAC_TCONT_BASE + 4 * ((idx + 1) >> 1);
	u32 val = zx131_rd(pon, off);

	if (idx == 0 || (((idx + 1) & 1) == 0))
		return val & 0xffff;
	return (val >> 16) & 0xffff;
}

int zx279131_pon_find_tcont_slot(u16 alloc_id)
{
	struct zx279131_pon *pon = g_pon;
	unsigned long flags;
	int slot, ret = -ENOENT;

	if (!pon)
		return -ENODEV;
	spin_lock_irqsave(&zx131_data_lock, flags);
	for (slot = 0; slot < 30; slot++) {
		u16 ent = zx131_tcont_entry(pon, slot);

		if ((ent & 0x4000) && ((ent & 0x3fff) == (alloc_id & 0x3fff))) {
			ret = slot;
			break;
		}
	}
	spin_unlock_irqrestore(&zx131_data_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(zx279131_pon_find_tcont_slot);

int zx279131_pon_first_data_tcont(void)
{
	struct zx279131_pon *pon = g_pon;
	unsigned long flags;
	int slot, ret = -ENOENT;

	if (!pon)
		return -ENODEV;
	spin_lock_irqsave(&zx131_data_lock, flags);
	for (slot = 1; slot < 30; slot++) {
		u16 ent = zx131_tcont_entry(pon, slot);

		if ((ent & 0x4000) && (ent & 0x3fff)) {
			ret = slot;
			break;
		}
	}
	spin_unlock_irqrestore(&zx131_data_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(zx279131_pon_first_data_tcont);

int zx279131_pon_ensure_tcont(u16 alloc_id)
{
	struct zx279131_pon *pon = g_pon;
	unsigned long flags;
	int slot, ret = -ENOSPC;

	if (!pon)
		return -ENODEV;
	alloc_id &= 0x3fff;
	if (!alloc_id)
		return -EINVAL;

	spin_lock_irqsave(&zx131_data_lock, flags);
	for (slot = 0; slot < 30; slot++) {
		u16 ent = zx131_tcont_entry(pon, slot);

		if ((ent & 0x4000) && ((ent & 0x3fff) == alloc_id)) {
			spin_unlock_irqrestore(&zx131_data_lock, flags);
			return slot;
		}
	}
	for (slot = 1; slot < 30; slot++) {
		u16 ent = zx131_tcont_entry(pon, slot);

		if (!(ent & 0x4000) || !(ent & 0x3fff)) {
			zx131_write_tcont(pon, slot, alloc_id, true);
			pr_info("zx131: alloc T-CONT alloc_id=%u -> slot=%d\n",
				alloc_id, slot);
			ret = slot;
			break;
		}
	}
	spin_unlock_irqrestore(&zx131_data_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(zx279131_pon_ensure_tcont);

int zx279131_pon_add_gem(u16 gemid, bool up, bool down)
{
	struct zx279131_pon *pon = g_pon;
	struct zx131_data_gem *dg;
	unsigned long flags;
	int idx, i;

	if (!pon)
		return -ENODEV;
	spin_lock_irqsave(&zx131_data_lock, flags);
	for (i = 0; i < zx131_data_gem_cnt; i++) {
		if (zx131_data_gems[i].gemid == gemid) {
			dg = &zx131_data_gems[i];
			if (up)
				zx131_wr(pon, XMAC_GEM_UP_TABLE + dg->idx * 4, gemid);
			if (down)
				zx131_wr(pon, XMAC_GEM_DN_TABLE + dg->idx * 4, gemid);
			dg->up |= up;
			dg->down |= down;
			zx131_cam_write(pon, gemid, 2);
			zx131_ugem_write(pon, gemid, false);
			spin_unlock_irqrestore(&zx131_data_lock, flags);
			return 0;
		}
	}
	if (zx131_data_gem_cnt >= (int)ARRAY_SIZE(zx131_data_gems)) {
		spin_unlock_irqrestore(&zx131_data_lock, flags);
		return -ENOSPC;
	}
	idx = ZX131_OMCI_GEM_IDX + 1 + zx131_data_gem_cnt;
	dg = &zx131_data_gems[zx131_data_gem_cnt++];
	dg->gemid = gemid;
	dg->idx = (u8)idx;
	dg->up = up;
	dg->down = down;
	if (up)
		zx131_wr(pon, XMAC_GEM_UP_TABLE + idx * 4, gemid);
	if (down)
		zx131_wr(pon, XMAC_GEM_DN_TABLE + idx * 4, gemid);
	zx131_cam_write(pon, gemid, 2);
	zx131_ugem_write(pon, gemid, false);
	pr_info("zx131: add GEM id=%u idx=%d up=%d down=%d cam=%#x ugem=%#x\n",
		gemid, idx, up, down, zx131_rd(pon, XMAC_CAM_DATA),
		zx131_rd(pon, XMAC_UGEM_DATA));
	spin_unlock_irqrestore(&zx131_data_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(zx279131_pon_add_gem);

int zx279131_pon_del_gem(u16 gemid)
{
	struct zx279131_pon *pon = g_pon;
	unsigned long flags;
	int i;

	if (!pon)
		return -ENODEV;
	spin_lock_irqsave(&zx131_data_lock, flags);
	for (i = 0; i < zx131_data_gem_cnt; i++) {
		if (zx131_data_gems[i].gemid == gemid) {
			u8 idx = zx131_data_gems[i].idx;

			zx131_wr(pon, XMAC_GEM_UP_TABLE + idx * 4, 0);
			zx131_wr(pon, XMAC_GEM_DN_TABLE + idx * 4, 0);
			zx131_cam_write(pon, gemid, 0);
			zx131_data_gems[i] = zx131_data_gems[--zx131_data_gem_cnt];
			spin_unlock_irqrestore(&zx131_data_lock, flags);
			pr_info("zx131: del GEM id=%u\n", gemid);
			return 0;
		}
	}
	spin_unlock_irqrestore(&zx131_data_lock, flags);
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(zx279131_pon_del_gem);

static void zx131_reset_activation(struct zx279131_pon *pon)
{
	unsigned int idx;
	u32 up_off = XMAC_GEM_UP_TABLE + ZX131_OMCI_GEM_IDX * 4;
	u32 dn_off = XMAC_GEM_DN_TABLE + ZX131_OMCI_GEM_IDX * 4;

	zx131_set_upstream(pon, false);
	zx131_set_sn_alloc(pon, false);

	if (pon->onu_id < 0x3fe) {
		zx131_cam_write(pon, pon->onu_id, 0);
		zx131_ugem_write(pon, pon->onu_id, false);
		if ((zx131_rd(pon, up_off) & 0xffff) == pon->onu_id)
			zx131_wr(pon, up_off, 0);
		if ((zx131_rd(pon, dn_off) & 0xffff) == pon->onu_id)
			zx131_wr(pon, dn_off, 0);
	}
	zx131_wr(pon, XMAC_GEM_CFG, 0);
	zx131_wr(pon, XMAC_UGEM_CTRL, zx131_rd(pon, XMAC_UGEM_CTRL) & ~BIT(2));
	zx131_wr(pon, XMAC_EQD, 0);
	{
		unsigned long flags;
		int i;

		spin_lock_irqsave(&zx131_data_lock, flags);
		for (i = 0; i < zx131_data_gem_cnt; i++) {
			u8 gidx = zx131_data_gems[i].idx;
			u16 gid = zx131_data_gems[i].gemid;

			zx131_wr(pon, XMAC_GEM_UP_TABLE + gidx * 4, 0);
			zx131_wr(pon, XMAC_GEM_DN_TABLE + gidx * 4, 0);
			zx131_cam_write(pon, gid, 0);
		}
		zx131_data_gem_cnt = 0;
		spin_unlock_irqrestore(&zx131_data_lock, flags);
	}
	for (idx = 0; idx <= 15; idx++)
		zx131_write_tcont(pon, idx, 0, false);

	pon->eqd = 0;
	pon->ranging_deadline = 0;
	pon->key_exchange_state = 0;
	pon->sn_burst_armed = false;
	pon->last_assigned_alloc_id = 0;
	memset(pon->ploam_alloc_ids, 0, sizeof(pon->ploam_alloc_ids));

	zx131_set_state(pon, pon->emergency_stop ? 7 : ZX131_STATE_O1, 0x3ff);
}

static bool zx131_ds_synced(struct zx279131_pon *pon)
{
	u32 v, rx_raw, rx_ready, los_raw, los;
	bool trace = pon->poll_count && pon->poll_count <= 6;

	/* vendor zx_xpon_hw_xgtc_synced(): bit4 is sync-lost, read-only */
	v = zx131_rd(pon, XMAC_DS_SYNC);
	if (trace)
		dev_info(pon->dev, "poll#%u: ds_sync=%#x\n", pon->poll_count, v);
	rx_raw = readl(pon->serdes + SERDES_RX_STAT);
	rx_ready = rx_raw & BIT(4);
	if (trace)
		dev_info(pon->dev, "poll#%u: serdes_rx_stat=%#x rx_ready=%u\n",
			 pon->poll_count, rx_raw, !!rx_ready);
	los_raw = zx131_rd(pon, XMAC_DS_LOS);
	los = (los_raw & BIT(5)) ? 1 : 0;
	if (trace)
		dev_info(pon->dev, "poll#%u: ds_los_raw=%#x los=%u\n",
			 pon->poll_count, los_raw, los);

	/* vendor zx_xpon_poll_work() only gates on serdes_rx_ready and xgtc_synced;
	 * the 0x44014 bit5 LOS status is tracked separately and must not block O1.
	 */
	(void)los;
	return !(v & BIT(4)) && rx_ready;
}

/* -------------------------------------------------------------------------
 * PLOAM state machine (polled every 20 ms)
 * ----------------------------------------------------------------------- */
static void zx131_poll(struct zx279131_pon *pon)
{
	u32 val;
	int budget = 32;

	if (!pon->initialized || !pon->pon_base)
		return;

	if (!zx131_ds_synced(pon)) {
		if (pon->onu_state > ZX131_STATE_O1 && !pon->emergency_stop)
			zx131_reset_activation(pon);
		return;
	}

	if (pon->onu_state == ZX131_STATE_O4 &&
	    time_after_eq(jiffies, pon->ranging_deadline)) {
		pon->ranging_timeouts++;
		dev_warn(pon->dev, "ranging timeout, re-activating\n");
		zx131_reset_activation(pon);
		return;
	}

	if (pon->onu_state == ZX131_STATE_O1) {
		val = zx131_rd(pon, XMAC_DS_EN);
		dev_info(pon->dev, "O1: ds_en=%#x\n", val);
		zx131_wr(pon, XMAC_DS_EN, val | BIT(0));
		dev_info(pon->dev, "O1: ds_en written\n");
		zx131_set_state(pon, ZX131_STATE_O3, 0x3ff);
		/* stock p_o1_clear_los_or_lof_event(): after entering O3 it enables
		 * upstream and sn_alloc immediately (before any Burst_Profile).
		 */
		zx131_set_upstream(pon, true);
		if (pon->sn_str[0]) {
			zx131_set_sn_alloc(pon, true);
			dev_info(pon->dev, "O1: state O3 set, upstream+sn_alloc enabled early\n");
		} else {
			dev_info(pon->dev, "O1: state O3 set (no sn set), upstream enabled\n");
		}
	}

	while (budget-- > 0) {
		u8 msg[48];
		u16 msg_onu_id;
		u8 msg_id, seq_no;
		unsigned int i;

		if (!(zx131_rd(pon, XMAC_PLOAM_RX_STAT) & BIT(0)))
			break;

		for (i = 0; i < 12; i++) {
			u32 w = readl(pon->pon_base + XMAC_PLOAM_RX_DATA + i * 4);

			put_unaligned_be32(w, &msg[i * 4]);
		}
		writel(0, pon->pon_base + XMAC_PLOAM_RX_STAT);

		msg_onu_id = get_unaligned_be16(&msg[0]) & 0x3ff;
		msg_id = msg[2];
		seq_no = msg[3];
		pon->ploam_rx_cnt++;
		pon->last_ploam_id = msg_id;
		pon->last_ploam_seq = seq_no;
		pon->ploam_seen[msg_id >> 5] |= BIT(msg_id & 31);
		if (msg_id != ZX131_PLOAM_ID_BURST_PROFILE) {
			pon->last_other_id = msg_id;
			memcpy(pon->last_other_msg, msg, 48);
			dev_info(pon->dev, "PLOAM non-BP id=%#x seq=%u onu_id=%#x\n",
				 msg_id, seq_no, msg_onu_id);
		}

		if (pon->emergency_stop && msg_id != ZX131_PLOAM_ID_DISABLE_SN)
			continue;

		switch (msg_id) {
		case ZX131_PLOAM_ID_BURST_PROFILE:
			if (msg_onu_id != 0x3ff && msg_onu_id != 0x3fe &&
			    msg_onu_id != pon->onu_id)
				break;
			zx131_set_profile(pon, msg);
			if (pon->onu_state < ZX131_STATE_O3) {
				zx131_set_state(pon, ZX131_STATE_O3, 0x3ff);
				zx131_update_sn_mic(pon);
				zx131_derive_keys(pon);
				zx131_set_sn_alloc(pon, true);
				zx131_set_upstream(pon, true);
			} else if (pon->onu_state == ZX131_STATE_O3) {
				zx131_update_sn_mic(pon);
				zx131_derive_keys(pon);
				/* stock p_o2_3_profile_msg: only Set_Profile/setSnMIC/
				 * Upstream_Speed_Para/generate_key; do NOT re-arm
				 * SN_ALLOC (0x5947c) or rewrite upstream enable here.
				 */
			} else if (pon->onu_state == ZX131_STATE_O4) {
				/* stock p_o4_profile_msg(): Set_Profile only */
				zx131_set_profile(pon, msg);
			} else if (pon->onu_state == ZX131_STATE_O5 &&
				   msg_onu_id == pon->onu_id) {
				zx131_send_ack(pon, seq_no);
			}
			break;

		case ZX131_PLOAM_ID_ASSIGN_ONU_ID:
			if (pon->onu_state == ZX131_STATE_O3 &&
			    pon->sn_str[0] &&
			    (msg_onu_id == 0x3ff || msg_onu_id == 0x3fe) &&
			    !memcmp(&msg[6], pon->sn_bytes, 8)) {
				u16 new_id = get_unaligned_be16(&msg[4]);

				if (new_id >= 0x3fe)
					break;
				pon->onu_id = new_id;
				zx131_update_reg_mic(pon, 0);
				zx131_set_ack_mic(pon);
				zx131_create_omci_channel(pon, new_id);

				zx131_set_sn_alloc(pon, false);
				zx131_set_state(pon, ZX131_STATE_O4, new_id);
				pon->ranging_deadline = jiffies + msecs_to_jiffies(10000);
				dev_info(pon->dev,
					 "Assigned ONU-ID %u, state -> O4\n", new_id);
			}
			break;

		case ZX131_PLOAM_ID_RANGING_TIME:
			if ((pon->onu_state == ZX131_STATE_O5 ||
			     (pon->onu_state == ZX131_STATE_O4 && (msg[4] & BIT(0)))) &&
			    msg_onu_id == pon->onu_id) {
				u32 eqd = get_unaligned_be32(&msg[5]);

				zx131_set_eqd(pon, eqd, msg[4]);
				zx131_send_ack(pon, seq_no);
				if (pon->onu_state != ZX131_STATE_O5) {
					zx131_set_state(pon, ZX131_STATE_O5,
							pon->onu_id);
					dev_info(pon->dev,
						 "Ranging EqD=%u complete, state -> O5\n",
						 eqd);
				}
			}
			break;

		case ZX131_PLOAM_ID_REQUEST_REG:
			if (pon->onu_state == ZX131_STATE_O5 &&
			    msg_onu_id == pon->onu_id) {
				zx131_send_registration(pon, seq_no);
			}
			break;

		case ZX131_PLOAM_ID_ASSIGN_ALLOC_ID:
			if (pon->onu_state == ZX131_STATE_O5 &&
			    msg_onu_id == pon->onu_id) {
				u16 alloc_id = get_unaligned_be16(&msg[4]) & 0x3fff;
				u8 alloc_flag = msg[6];
				unsigned int slot, free_slot = 0, match_slot = 0;

				for (slot = 1; slot <= 7; slot++) {
					u16 cur = pon->ploam_alloc_ids[slot - 1];

					if (cur == alloc_id && alloc_id) {
						match_slot = slot;
						break;
					}
					if (!free_slot && !cur)
						free_slot = slot;
				}

				if (alloc_flag == 1 || alloc_flag == 0) {
					slot = match_slot ? match_slot : free_slot;
					if (slot) {
						pon->ploam_alloc_ids[slot - 1] = alloc_id;
						zx131_write_tcont(pon, slot, alloc_id, true);
						pon->last_assigned_alloc_id = alloc_id;
						dev_info_ratelimited(pon->dev,
							"Assign_Alloc-ID alloc=%u slot=%u flag=%#x\n",
							alloc_id, slot, alloc_flag);
					}
				} else if (alloc_flag == 0xff) {
					if (match_slot) {
						pon->ploam_alloc_ids[match_slot - 1] = 0;
						zx131_write_tcont(pon, match_slot, 0, false);
					}
					if (pon->last_assigned_alloc_id == alloc_id)
						pon->last_assigned_alloc_id = 0;
					dev_info_ratelimited(pon->dev,
						"Deassign_Alloc-ID alloc=%u slot=%u\n",
						alloc_id, match_slot);
				} else {
					break;
				}
				zx131_send_ack(pon, seq_no);
			}
			break;

		case ZX131_PLOAM_ID_KEY_CONTROL:
			zx131_key_handle_control(pon, msg, msg_onu_id);
			break;

		case ZX131_PLOAM_ID_DEACTIVATE:
			if (msg_onu_id == pon->onu_id || msg_onu_id == 0x3ff) {
				pon->deactivate_cnt++;
				dev_warn(pon->dev,
					 "OLT Deactivate_ONU-ID (onu_id=%u, cnt=%u)\n",
					 msg_onu_id, pon->deactivate_cnt);
				zx131_reset_activation(pon);
			}
			break;

		case ZX131_PLOAM_ID_DISABLE_SN: {
			u8 mic[8];

			if (msg_onu_id != 0x3ff || !pon->sn_str[0])
				break;
			zx131_calc_ploam_mic(pon, msg, 0x01, mic);
			if (memcmp(mic, &msg[40], sizeof(mic)))
				break;
			if (msg[4] == 0x0f ||
			    (msg[4] == 0xff &&
			     !memcmp(&msg[5], pon->sn_bytes, 8))) {
				pon->emergency_stop = true;
				dev_warn(pon->dev,
					 "OLT Disable_Serial_Number (ctrl=%#x)\n",
					 msg[4]);
				zx131_reset_activation(pon);
			} else if (pon->emergency_stop &&
				   (msg[4] == 0xf0 ||
				    (msg[4] == 0x00 &&
				     !memcmp(&msg[5], pon->sn_bytes, 8)))) {
				pon->emergency_stop = false;
				dev_info(pon->dev, "OLT re-enabled Serial_Number\n");
				zx131_reset_activation(pon);
			}
			break;
		}

		default:
			break;
		}
	}
}

static irqreturn_t zx131_irq_thread_fn(int irq, void *data)
{
	struct zx279131_pon *pon = data;
	u32 top, xstat, xen, pending;

	if (!pon->initialized || !pon->running)
		return IRQ_NONE;

	top = zx131_rd(pon, 0x40);
	if (!(top & BIT(7)))
		return IRQ_NONE;

	xstat = zx131_rd(pon, XMAC_IRQ_EN);
	xen = zx131_rd(pon, 0x5800c);
	pending = xstat & xen;

	if (atomic_inc_return(&pon->irq_events) <= 20)
		dev_info(pon->dev, "irq#%d top=%#x xstat=%#x xen=%#x pend=%#x\n",
			 atomic_read(&pon->irq_events), top, xstat, xen, pending);

	if (pending & BIT(3)) {
		int n = atomic_inc_return(&pon->sn_req_events);

		if (n <= 20)
			dev_info(pon->dev, "irq: SN_request_event #%d (xstat=%#x xen=%#x)\n",
				 n, xstat, xen);
	}

	if (pending & BIT(7)) {
		int n = atomic_inc_return(&pon->eop_events);

		if (n <= 20)
			dev_info(pon->dev,
				 "irq: Burst_EOP(bit7) #%d xstat=%#x xen=%#x 0x59844=%#x\n",
				 n, xstat, xen, zx131_rd(pon, 0x59844));
	}

	if (pending & BIT(8)) {
		int n = atomic_inc_return(&pon->ept_events);

		if (n <= 20)
			dev_info(pon->dev,
				 "irq: EPT_error(bit8) #%d xstat=%#x xen=%#x\n",
				 n, xstat, xen);
	}

	if ((pending & BIT(4)) && atomic_read(&pon->irq_events) <= 20)
		dev_info(pon->dev, "irq: RG_event(bit4) xstat=%#x xen=%#x\n", xstat, xen);
	if ((pending & BIT(5)) && atomic_read(&pon->irq_events) <= 20)
		dev_info(pon->dev, "irq: PONID_event(bit5) xstat=%#x xen=%#x\n", xstat, xen);

	if (pending & BIT(2)) {
		mutex_lock(&pon->poll_lock);
		zx131_poll(pon);
		mutex_unlock(&pon->poll_lock);
	}

	/* W1C any XMAC status bits we sampled */
	if (xstat)
		zx131_wr(pon, XMAC_IRQ_EN, xstat);

	return IRQ_HANDLED;
}

static void zx131_work_fn(struct work_struct *work)
{
	struct zx279131_pon *pon = container_of(to_delayed_work(work),
						 struct zx279131_pon, work);

	if (!pon->running)
		return;

	pon->poll_count++;
	if (pon->poll_count <= 6)
		dev_info(pon->dev, "work: poll#%u start (state=%u)\n",
			 pon->poll_count, pon->onu_state);

	{
		u32 xs = zx131_rd(pon, XMAC_IRQ_EN), ts = zx131_rd(pon, 0x40);

		/* 0x58010 bit3 is the XMAC Serial_Number_Request event (vendor
		 * ISR -> Add_One_Event(3) -> O3 state machine SN-request).  It is
		 * W1C; leaving it pending prevents any further SN requests. */
		if (xs & BIT(3)) {
			int n = atomic_inc_return(&pon->sn_req_events);

			if (n <= 20)
				dev_info(pon->dev,
					 "xmac_sn_request #%d: xstat=%#x xen=%#x arm=%d 0x59844=%#x 0x5940c=%#x\n",
					 n, xs, zx131_rd(pon, 0x5800c),
					 pon->sn_burst_armed ? 1 : 0,
					 zx131_rd(pon, 0x59844),
					 zx131_rd(pon, 0x5940c));
		}
		if (xs & BIT(7)) {
			int n = atomic_inc_return(&pon->eop_events);

			if (n <= 20)
				dev_info(pon->dev,
					 "xmac_burst_eop(bit7) #%d: xstat=%#x xen=%#x 0x59844=%#x\n",
					 n, xs, zx131_rd(pon, 0x5800c),
					 zx131_rd(pon, 0x59844));
		}
		if (xs & BIT(8)) {
			int n = atomic_inc_return(&pon->ept_events);

			if (n <= 20)
				dev_info(pon->dev,
					 "xmac_ept_error(bit8) #%d: xstat=%#x xen=%#x\n",
					 n, xs, zx131_rd(pon, 0x5800c));
		}
		if (xs & (BIT(3) | BIT(7) | BIT(8)))
			zx131_wr(pon, XMAC_IRQ_EN, xs & (BIT(3) | BIT(7) | BIT(8)));
		if ((xs & ~(BIT(3) | BIT(7) | BIT(8))) || ((ts & BIT(7)) && pon->poll_count <= 6))
			dev_info(pon->dev, "poll_late: top=%#x xstat=%#x xen=%#x mask44=%#x\n",
				 ts, xs, zx131_rd(pon, 0x5800c), zx131_rd(pon, 0x44));
	}
	mutex_lock(&pon->poll_lock);
	zx131_poll(pon);
	mutex_unlock(&pon->poll_lock);

	if (pon->poll_count <= 6)
		dev_info(pon->dev, "work: poll#%u end\n", pon->poll_count);

	if (pon->running &&
	    (pon->poll_limit == 0 || pon->poll_count < pon->poll_limit))
		schedule_delayed_work(&pon->work, msecs_to_jiffies(1));
}

/* -------------------------------------------------------------------------
 * BOSA TX power / enable (GN28L95 @ i2c-0 0x51, p3-1 tx-power active-low)
 * ----------------------------------------------------------------------- */
static int zx131_bosa_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int n)
{
	int ret = i2c_transfer(adap, msgs, n);

	if (ret != n)
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int zx131_bosa_tx_on(struct zx279131_pon *pon)
{
	struct i2c_adapter *adap;
	struct i2c_msg msgs[2];
	u8 sel[2] = { 0x7f, 0x06 };
	u8 reg = 0x6e, val = 0, wb[2];
	int ret;

	adap = i2c_get_adapter(0);
	if (!adap) {
		dev_warn(pon->dev, "bosa: no i2c adapter 0\n");
		return -ENODEV;
	}
	msgs[0].addr = 0x51; msgs[0].flags = 0; msgs[0].len = 2; msgs[0].buf = sel;
	ret = zx131_bosa_i2c_xfer(adap, msgs, 1);
	if (ret) {
		dev_warn(pon->dev, "bosa: page select failed %d\n", ret);
		goto out;
	}
	usleep_range(5000, 6000);
	msgs[0].addr = 0x51; msgs[0].flags = 0; msgs[0].len = 1; msgs[0].buf = &reg;
	msgs[1].addr = 0x51; msgs[1].flags = I2C_M_RD; msgs[1].len = 1; msgs[1].buf = &val;
	ret = zx131_bosa_i2c_xfer(adap, msgs, 2);
	if (ret) {
		dev_warn(pon->dev, "bosa: read 6.0x6e failed %d\n", ret);
		goto out;
	}
	dev_info(pon->dev, "bosa: page6 reg0x6e=%#x (before)\n", val);
	/* clear soft TX disable bit6; burst gating is handled by GN28L95 BEN/A2 table */
	val &= ~BIT(6);
	wb[0] = 0x6e; wb[1] = val;
	msgs[0].addr = 0x51; msgs[0].flags = 0; msgs[0].len = 2; msgs[0].buf = wb;
	ret = zx131_bosa_i2c_xfer(adap, msgs, 1);
	if (ret)
		dev_warn(pon->dev, "bosa: write 6.0x6e failed %d\n", ret);
	else
		dev_info(pon->dev, "bosa: page6 reg0x6e written %#x (tx on)\n", val);
out:
	i2c_put_adapter(adap);
	return ret;
}

/* -------------------------------------------------------------------------
 * Hardware bring-up (ZX279131 specific)
 * ----------------------------------------------------------------------- */
static void zx131_serdes_write(struct zx279131_pon *pon, u32 off, u32 val,
			       u32 width, u32 shift)
{
	u32 mask = ((1U << width) - 1U) << shift;
	u32 old = readl(pon->serdes + off);

	writel((old & ~mask) | ((val << shift) & mask), pon->serdes + off);
}

/*
 * 131 has no separate SerDes PLL window; the whole PLL lives in
 * top_crm +0x40 / +0x4c.
 */
static void zx131_vendor_prepare(struct zx279131_pon *pon)
{
	u32 val;

	dev_info(pon->dev, "prep: vendor eth_pon_hw_prepare seq\n");
	val = readl(pon->topcrm + 0x4c);
	writel(val | 0x7e00, pon->topcrm + 0x4c);
	dev_info(pon->dev, "prep: topcrm+0x4c %#x -> %#x\n", val,
		 readl(pon->topcrm + 0x4c));
	mdelay(100);
	writel(0, pon->pon_base + 0x240004);
	mdelay(200);
	dev_info(pon->dev, "prep: pon+0x240004 rb %#x\n",
		 readl(pon->pon_base + 0x240004));
	writel(0xffffffff, pon->pon_base + 0x240004);
	mdelay(200);
	dev_info(pon->dev, "prep: pon+0x240004 rb %#x (done)\n",
		 readl(pon->pon_base + 0x240004));
}

/* vendor zx_xpon_hw_start_locked() pp sequence at 0x18000000 */
static void zx131_vendor_pp_config(struct zx279131_pon *pon)
{
	void __iomem *pp;
	u32 v;
	int i;

	pp = ioremap(0x18000000, 0x1000000);
	if (!pp) {
		dev_err(pon->dev, "pp: ioremap failed\n");
		return;
	}
	v = readl(pp);
	dev_info(pon->dev, "pp: reg0=%#x\n", v);
	writel((v & 0xc0008000U) | 0x07e00140U, pp);
	dev_info(pon->dev, "pp: reg0 now=%#x\n", readl(pp));
	for (i = 0; i < 32; i++)
		writel(0xff, pp + 0x1c380 + i * 4);
	writel(0x46, pp + 0x1c000);
	dev_info(pon->dev, "pp: 1c000=%#x 1c380=%#x 1c3fc=%#x\n",
		 readl(pp + 0x1c000), readl(pp + 0x1c380),
		 readl(pp + 0x1c3fc));
	iounmap(pp);
}

static int zx131_pll_lock(struct zx279131_pon *pon)
{
	u32 val;
	int ret;

	val = readl(pon->topcrm + TOPCRM_PLL);
	writel((val & 0xfffffe07U) | 0x00000140U, pon->topcrm + TOPCRM_PLL);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL);
	writel(val | 0x00000004U, pon->topcrm + TOPCRM_PLL);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL);
	writel(val & ~0x00000400U, pon->topcrm + TOPCRM_PLL);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL);
	writel(val | 0x00000800U, pon->topcrm + TOPCRM_PLL);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL);
	writel(val & ~0x00000800U, pon->topcrm + TOPCRM_PLL);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL);
	writel(val | 0x00000800U, pon->topcrm + TOPCRM_PLL);

	ret = readl_poll_timeout(pon->topcrm + TOPCRM_PLL, val,
				 val & BIT(12), 10, 20000);
	if (ret) {
		dev_warn(pon->dev, "PLL ref_clk lock timeout (0x40=%#x)\n", val);
		return ret;
	}

	/* vendor: clear bit24 (1ms), clear bit8 (1ms), set bit24 (1ms) */
	val = readl(pon->topcrm + TOPCRM_PLL2);
	writel(val & ~0x01000000U, pon->topcrm + TOPCRM_PLL2);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL2);
	writel(val & ~0x00000100U, pon->topcrm + TOPCRM_PLL2);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PLL2);
	writel(val | 0x01000000U, pon->topcrm + TOPCRM_PLL2);
	udelay(1000);

	return 0;
}

static void zx131_serdes_init(struct zx279131_pon *pon)
{
	unsigned int i;
	u32 val;

	/* vendor driver reads serdes+0x34 once before loading the table */
	(void)readl(pon->serdes + 0x34);
	for (i = 0; i < ARRAY_SIZE(zx131_serdes_default); i++)
		writel(zx131_serdes_default[i], pon->serdes + i * 4);

	/*
	 * Exact stock 4.1.25 zx_pon_clk_reset_init(7) -> serdes_mode_set(7,0,0)
	 * (XG-PON1 / T60G mode 3).  reg 0x00[7:0]=0xf3 selects the 2.5G
	 * upstream lane; stock keeps 0x00[23:16]=0x09 and 0x24[31:24]=0x09.
	 */
	zx131_serdes_write(pon, 0x30, 0x00, 2, 0);
	zx131_serdes_write(pon, 0x00, 0xf3, 8, 0);
	zx131_serdes_write(pon, 0x08, 0xd0, 8, 0);
	zx131_serdes_write(pon, 0x14, 0x8f, 8, 16);
	zx131_serdes_write(pon, 0x18, 0x95, 8, 16);
	zx131_serdes_write(pon, 0x1c, 0x14, 8, 0);
	zx131_serdes_write(pon, 0x1c, 0xe0, 8, 8);
	zx131_serdes_write(pon, 0x20, 0x48, 8, 24);
	zx131_serdes_write(pon, 0x24, 0x09, 8, 24);
	zx131_serdes_write(pon, 0x34, 0x3d, 8, 8);
	zx131_serdes_write(pon, 0x4c, 0xa0, 8, 8);
	zx131_serdes_write(pon, 0x4c, 0x00, 8, 24);

	dev_info(pon->dev, "serdes fields: 0x00=%#x 0x08=%#x 0x24=%#x 0x4c=%#x\n",
		 readl(pon->serdes + 0x00), readl(pon->serdes + 0x08),
		 readl(pon->serdes + 0x24), readl(pon->serdes + 0x4c));

	/* vendor: directly set topcrm+0x4c bit8 here (no second PLL toggle) */
	val = readl(pon->topcrm + TOPCRM_PLL2);
	writel(val | 0x00000100U, pon->topcrm + TOPCRM_PLL2);
	val = readl(pon->topcrm + TOPCRM_MISC);
	writel(val | BIT(0), pon->topcrm + TOPCRM_MISC);
	dev_info(pon->dev, "serdes: 0x4c=%#x 0xfc=%#x\n",
		 readl(pon->topcrm + TOPCRM_PLL2),
		 readl(pon->topcrm + TOPCRM_MISC));

	writel(0xb3e23333, pon->serdes + SERDES_LOOP);
	udelay(1000);	/* vendor udelay(1000) before the topcrm 0x38 sequence */
}

/* top_crm+0x38 / efuse trim / sys_ctrl PON clock selects (from 6.18.52 ko) */
static void zx131_topcrm_sys_trim(struct zx279131_pon *pon)
{
	u32 val, old, trim;

	val = readl(pon->topcrm + TOPCRM_PON_A);
	writel((val & 0xff03ffffU) | 0x00280000U, pon->topcrm + TOPCRM_PON_A);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PON_A);
	writel((val & 0xfffc003fU) | 0x00001400U, pon->topcrm + TOPCRM_PON_A);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PON_A);
	writel(val | 0x08000000U, pon->topcrm + TOPCRM_PON_A);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PON_A);
	writel(val | 0x80000000U, pon->topcrm + TOPCRM_PON_A);
	udelay(1000);
	val = readl(pon->topcrm + TOPCRM_PON_A);
	writel(val & ~0x80000000U, pon->topcrm + TOPCRM_PON_A);

	/* vendor reads efuse trim then restores the old efuse value */
	old = readl(pon->efuse);
	writel(old | BIT(0), pon->efuse);
	trim = readl(pon->efuse + 0x20c) & 0xf000U;
	writel(old, pon->efuse);

	val = readl(pon->sysctrl + SYSCTRL_10);
	writel((val & 0xffffff0fU) | (trim >> 8), pon->sysctrl + SYSCTRL_10);
	val = readl(pon->sysctrl + SYSCTRL_10);
	writel(val & ~BIT(11), pon->sysctrl + SYSCTRL_10);
	val = readl(pon->sysctrl + SYSCTRL_20);
	writel((val & 0xffffff0fU) | 0x90U, pon->sysctrl + SYSCTRL_20);
	val = readl(pon->sysctrl + SYSCTRL_18);
	writel((val & ~0x1fU) | 0x1aU, pon->sysctrl + SYSCTRL_18);
}

/* XGPON XMAC init ? mi_Configure_Hw_Init equivalent of the 131 driver */
static int zx131_xmac_init(struct zx279131_pon *pon)
{
	u32 val;
	int i;

	dev_info(pon->dev, "op1: about to read XMAC_MODE_CFG\n");
	msleep(150);
	val = zx131_rd(pon, XMAC_MODE_CFG);
	dev_info(pon->dev, "op1: XMAC_MODE_CFG=%#x\n", val);
	msleep(100);
	zx131_wr(pon, XMAC_MODE_CFG, val | 0x1f);
	udelay(200);

	/* XGPON: mac mode 3, PLOAM cfg 0x20 */
	if (zx131_xstop == 2)
		return -EIO;
	zx131_rmw(pon, XMAC_RESET_CTRL, 0xf, 0x3);
	zx131_wr(pon, XMAC_PLOAM_CFG, 0x20);
	if (zx131_xstop == 3)
		return -EIO;
	zx131_wr(pon, XMAC_ODD_CFG1, 0x2a86); /* XG-PON1 mode 3 upstream speed para */

	if (zx131_xstop == 4)
		return -EIO;
	val = zx131_rd(pon, XMAC_DS_MODE);
	/* stock fi_Configure_Pon_Mode(3): low10=0x3ff, bits10..19=1 */
	zx131_wr(pon, XMAC_DS_MODE, (val & ~0x3ffU) | 0x3ffU | 0xffc00U);

	/* vendor start_locked writes 0x58020 low13 = 0x320 for both modes */
	val = zx131_rd(pon, 0x58020);
	zx131_wr(pon, 0x58020, (val & ~0x1fffU) | 0x320U);

	if (zx131_xstop == 5)
		return -EIO;
	val = zx131_rd(pon, XMAC_DS_CFG);
	zx131_wr(pon, XMAC_DS_CFG, val | BIT(19));

	/* stock fi_Configure_Hw_Init(): XMAC reg 0x6100 |= 8 before upstream/downstream disable */
	val = zx131_rd(pon, XMAC_DS_EN);
	zx131_wr(pon, XMAC_DS_EN, val | BIT(3));

	if (zx131_xstop == 6)
		return -EIO;
	zx131_set_upstream(pon, false);
	val = zx131_rd(pon, XMAC_DS_EN);
	zx131_wr(pon, XMAC_DS_EN, val & ~BIT(0));

	if (zx131_xstop == 7)
		return -EIO;
	val = zx131_rd(pon, XMAC_DS_EN);
	zx131_wr(pon, XMAC_DS_EN, val | BIT(5));	/* 0x58400 |= 0x20 */
	val = zx131_rd(pon, 0x59800);
	if (zx131_xstop == 8)
		return -EIO;
	zx131_wr(pon, 0x59800, val | BIT(4));

	if (zx131_xstop == 9)
		return -EIO;
	val = zx131_rd(pon, XMAC_PLOAM_CFG2);
	zx131_wr(pon, XMAC_PLOAM_CFG2, val | BIT(0));

	if (zx131_xstop == 10)
		return -EIO;
	val = zx131_rd(pon, XMAC_IRQ_STAT);
	zx131_wr(pon, XMAC_IRQ_STAT, val & ~0xc);

	if (zx131_xstop == 11)
		return -EIO;
	val = zx131_rd(pon, XMAC_CTRL24);
	zx131_wr(pon, XMAC_CTRL24, val & ~(BIT(16) | BIT(0)));

	if (zx131_xstop == 12)
		return -EIO;
	val = zx131_rd(pon, XMAC_MODE_CFG1);
	zx131_wr(pon, XMAC_MODE_CFG1, val | BIT(0));

	if (zx131_xstop == 13)
		return -EIO;
	zx131_wr(pon, XMAC_ODD_CFG3, 1);
	if (zx131_xstop == 14)
		return -EIO;
	zx131_wr(pon, XMAC_ODD_CFG4, 1);

	/* 0x59404: XGPON sets bit16 and bit2, clears bit17 */
	if (zx131_xstop == 15)
		return -EIO;
	val = zx131_rd(pon, XMAC_PON_CFG1);
	zx131_wr(pon, XMAC_PON_CFG1, (val & ~BIT(17)) | BIT(16));

	if (zx131_xstop == 16)
		return -EIO;
	val = zx131_rd(pon, XMAC_GEM_CTRL);
	zx131_wr(pon, XMAC_GEM_CTRL, (val & ~0x3fffU) | 8U);

	if (zx131_xstop == 17)
		return -EIO;
	val = zx131_rd(pon, XMAC_ODD_CTRL);
	zx131_wr(pon, XMAC_ODD_CTRL, val | BIT(0));

	if (zx131_xstop == 18)
		return -EIO;
	val = zx131_rd(pon, XMAC_ODD_CTRL2);
	zx131_wr(pon, XMAC_ODD_CTRL2, val | BIT(0));

	if (zx131_xstop == 19)
		return -EIO;
	val = zx131_rd(pon, XMAC_ODD_CTRL3);
	zx131_wr(pon, XMAC_ODD_CTRL3, val | BIT(16));

	if (zx131_xstop == 20)
		return -EIO;
	val = zx131_rd(pon, XMAC_ODD_CFG2);
	zx131_wr(pon, XMAC_ODD_CFG2, (val & ~0xffffU) | 0x1b01U); /* XG-PON1 mode 3: byte1=0x1b, byte0=1 */

	/* the XGPON branch does not touch 0x84000 */
	if (zx131_xstop == 21)
		return -EIO;
	writel(0xb3e23333, pon->serdes + SERDES_LOOP);

	if (zx131_xstop == 22)
		return -EIO;
	val = readl(pon->pinmux + PINMUX_0C);
	writel((val & ~0x9U) | 0x8U, pon->pinmux + PINMUX_0C);

	/* default burst profiles (131 table: 4 x 0x14 @ 0x59890) */
	if (zx131_xstop == 23)
		return -EIO;
	val = zx131_rd(pon, XMAC_PROF_VALID);
	zx131_wr(pon, XMAC_PROF_VALID, val & ~0xfffU);
	if (zx131_xstop == 24)
		return -EIO;
	for (i = 0; i < 4; i++) {
		u32 base = XMAC_PROF_BASE + i * 0x14;

		writel(0x00190808, pon->pon_base + base);
		writel(0xaaaaaaaa, pon->pon_base + base + 0x04);
		writel(0xaaaaaaaa, pon->pon_base + base + 0x08);
		/* stock 4.1.25 default delimiter: a5 66 79 e0 a5 66 79 e0 */
		writel(0xa56679e0, pon->pon_base + base + 0x0c);
		writel(0xa56679e0, pon->pon_base + base + 0x10);
	}

	if (zx131_xstop == 25)
		return -EIO;
	for (i = 0; i <= 15; i++)
		zx131_write_tcont(pon, i, 0, false);

	/* mask / clear the PON interrupt bank */
	if (zx131_xstop == 26)
		return -EIO;
	zx131_wr(pon, XMAC_IRQ_EN, 0xffffffff);
	if (zx131_xstop == 27)
		return -EIO;
	zx131_wr(pon, XMAC_IRQ_CFG, 0x36db6cbe);
	if (zx131_xstop == 28)
		return -EIO;
	val = zx131_rd(pon, XMAC_IRQ_CFG1);
	zx131_wr(pon, XMAC_IRQ_CFG1, (val & ~0x3fU) | 0x12U);
	if (zx131_xstop == 29)
		return -EIO;
	val = zx131_rd(pon, XMAC_RX_CFG);
	zx131_wr(pon, XMAC_RX_CFG, (val & ~0xffffU) | 0xbeU);
	if (zx131_xstop == 30)
		return -EIO;
	val = zx131_rd(pon, XMAC_IRQ_MASK);
	zx131_wr(pon, XMAC_IRQ_MASK, (val & ~0xf1U) | 1U);
	if (zx131_xstop == 31)
		return -EIO;
	zx131_wr(pon, XMAC_IRQ_MASK, 0xffffff7f);
	if (zx131_xstop == 32)
		return -EIO;
	return 0;
}

static int zx131_apply_credentials(struct zx279131_pon *pon)
{
	u32 sn_hi, sn_lo, val;
	unsigned int i;

	sn_hi = get_unaligned_be32(&pon->sn_bytes[0]);
	sn_lo = get_unaligned_be32(&pon->sn_bytes[4]);

	zx131_wr(pon, XMAC_SN_HI, sn_hi);
	zx131_wr(pon, XMAC_SN_LO, sn_lo);

	for (i = 0; i < 9; i++)
		zx131_wr(pon, XMAC_REGID_BASE + i * 4,
			 get_unaligned_be32(&pon->regid_bytes[i * 4]));

	/* vendor start_locked: SN allocation stays disabled until Burst_Profile
	 * is processed in O3; enabling it earlier leaves no 0->1 edge later. */
	zx131_set_sn_alloc(pon, false);
	zx131_set_state(pon, pon->emergency_stop ? 7 : ZX131_STATE_O1, 0x3ff);
	val = zx131_rd(pon, XMAC_DS_EN);
	zx131_wr(pon, XMAC_DS_EN, val | BIT(0));
	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "creds: ids written, sn_mic deferred to Burst_Profile\n");
	zx131_update_reg_mic(pon, 0);
	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "creds: update_reg_mic done\n");
	return 0;
}


static int zx131_hw_init(struct zx279131_pon *pon)
{
	int ret;

	dev_info(pon->dev, "hw_init: vendor_prepare\n");
	zx131_vendor_prepare(pon);
	dev_info(pon->dev, "hw_init: vendor_pp_config\n");
	zx131_vendor_pp_config(pon);
	dev_info(pon->dev, "hw_init: direct wr pon+0x18=3\n");
	msleep(50);
	zx131_wr(pon, XMAC_RESET_CTRL, 3);
	msleep(20);
	dev_info(pon->dev, "hw_init: 0x18 rb=%#x\n",
		 zx131_rd(pon, XMAC_RESET_CTRL));

	dev_info(pon->dev, "hw_init: pll_lock\n");
	ret = zx131_pll_lock(pon);
	dev_info(pon->dev, "PLL: topcrm+0x40=%#x +0x4c=%#x (%s)\n",
		 readl(pon->topcrm + TOPCRM_PLL),
		 readl(pon->topcrm + TOPCRM_PLL2),
		 ret ? "TIMEOUT" : "locked");

	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "hw_init: serdes_init\n");
	zx131_serdes_init(pon);
	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "hw_init: topcrm_sys_trim\n");
	zx131_topcrm_sys_trim(pon);
	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "hw_init: pre-xmac topcrm 0x38=%#x 0x40=%#x 0x4c=%#x 0xfc=%#x sys 0x10=%#x 0x18=%#x 0x20=%#x\n",
		 readl(pon->topcrm + TOPCRM_PON_A),
		 readl(pon->topcrm + TOPCRM_PLL),
		 readl(pon->topcrm + TOPCRM_PLL2),
		 readl(pon->topcrm + TOPCRM_MISC),
		 readl(pon->sysctrl + SYSCTRL_10),
		 readl(pon->sysctrl + SYSCTRL_18),
		 readl(pon->sysctrl + SYSCTRL_20));
	dev_info(pon->dev, "hw_init: xmac_init\n");
	if (zx131_xmac_init(pon))
		return -EIO;
	if (zx131_checkpoint())
		return -EIO;
	dev_info(pon->dev, "hw_init: apply_credentials\n");
	ret = zx131_apply_credentials(pon);
	if (ret)
		return ret;
	dev_info(pon->dev, "hw_init: apply_credentials done\n");

	dev_info(pon->dev,
		 "hw init done: 0x18=%#x 0x58400=%#x 0x58414=%#x serdes+0x68=%#x 0x59400=%#x\n",
		 zx131_rd(pon, XMAC_RESET_CTRL),
		 zx131_rd(pon, XMAC_DS_EN),
		 zx131_rd(pon, XMAC_DS_SYNC),
		 readl(pon->serdes + SERDES_RX_STAT),
		 zx131_rd(pon, XMAC_ONU_STATE));
	return 0;
}

/* -------------------------------------------------------------------------
 * credentials parsing
 * ----------------------------------------------------------------------- */
static void zx131_parse_sn(struct zx279131_pon *pon, const char *sn)
{
	size_t len;
	unsigned int i;

	if (!sn || !sn[0])
		return;

	len = strlen(sn);
	memset(pon->sn_bytes, 0, sizeof(pon->sn_bytes));

	if (len == 16 && strspn(sn, "0123456789abcdefABCDEF") == 16) {
		for (i = 0; i < 8; i++)
			pon->sn_bytes[i] =
				(zx131_hex_nibble(sn[i * 2]) << 4) |
				zx131_hex_nibble(sn[i * 2 + 1]);
	} else if (len >= 12) {
		pon->sn_bytes[0] = sn[0];
		pon->sn_bytes[1] = sn[1];
		pon->sn_bytes[2] = sn[2];
		pon->sn_bytes[3] = sn[3];
		for (i = 0; i < 4; i++)
			pon->sn_bytes[4 + i] =
				(zx131_hex_nibble(sn[4 + i * 2]) << 4) |
				zx131_hex_nibble(sn[5 + i * 2]);
	} else {
		dev_warn(pon->dev, "ignoring malformed serial number '%s'\n", sn);
		return;
	}

	strscpy(pon->sn_str, sn, sizeof(pon->sn_str));
}

static void zx131_parse_regid(struct zx279131_pon *pon, const char *rid)
{
	size_t len;
	unsigned int i;

	if (!rid || !rid[0])
		return;

	len = strlen(rid);
	memset(pon->regid_bytes, 0, sizeof(pon->regid_bytes));

	if (len > 2 && rid[0] == '0' && (rid[1] == 'x' || rid[1] == 'X')) {
		rid += 2;
		len -= 2;
		for (i = 0; i < len / 2 && i < 36; i++)
			pon->regid_bytes[i] =
				(zx131_hex_nibble(rid[i * 2]) << 4) |
				zx131_hex_nibble(rid[i * 2 + 1]);
	} else if (len == 72 && strspn(rid, "0123456789abcdefABCDEF") == 72) {
		for (i = 0; i < 36; i++)
			pon->regid_bytes[i] =
				(zx131_hex_nibble(rid[i * 2]) << 4) |
				zx131_hex_nibble(rid[i * 2 + 1]);
	} else {
		memcpy(pon->regid_bytes, rid, min_t(size_t, len, 36));
	}

	strscpy(pon->regid_str, rid, sizeof(pon->regid_str));
}

/* -------------------------------------------------------------------------
 * sysfs / debugfs
 * ----------------------------------------------------------------------- */
static ssize_t onu_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "O%u\n", pon->onu_state);
}
static DEVICE_ATTR_RO(onu_state);

static ssize_t onu_id_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%u\n", pon->onu_id);
}
static DEVICE_ATTR_RO(onu_id);

static ssize_t xgtc_sync_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%u\n", zx131_ds_synced(pon) ? 1 : 0);
}
static DEVICE_ATTR_RO(xgtc_sync);

static ssize_t phy_ready_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%u\n",
			  (readl(pon->serdes + SERDES_RX_STAT) & BIT(4)) ? 1 : 0);
}
static DEVICE_ATTR_RO(phy_ready);

static ssize_t rx_los_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	/* XMAC_DS_LOS bit5: 1 = loss of signal (observed 0 while XGTC synced) */
	return sysfs_emit(buf, "%u\n",
			  (zx131_rd(pon, XMAC_DS_LOS) & BIT(5)) ? 1 : 0);
}
static DEVICE_ATTR_RO(rx_los);

static ssize_t serial_number_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%s\n", pon->sn_str);
}

static ssize_t registration_id_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%s\n", pon->regid_str);
}

static int zx131_trim_copy(char *dst, size_t dsz, const char *src, size_t n)
{
	size_t start = 0;

	while (n && (src[n - 1] == '\n' || src[n - 1] == '\r' ||
		     src[n - 1] == ' ' || src[n - 1] == '\t'))
		n--;
	while (start < n && (src[start] == ' ' || src[start] == '\t'))
		start++;
	n -= start;
	if (!n || n >= dsz)
		return -EINVAL;
	memcpy(dst, src + start, n);
	dst[n] = '\0';
	return 0;
}

static bool zx131_valid_sn_str(const char *sn)
{
	size_t len = strlen(sn);

	if (len == 16 && strspn(sn, "0123456789abcdefABCDEF") == 16)
		return true;
	if (len == 12 && strspn(sn + 4, "0123456789abcdefABCDEF") == 8 &&
	    isprint(sn[0]) && isprint(sn[1]) && isprint(sn[2]) && isprint(sn[3]))
		return true;
	return false;
}

static bool zx131_valid_regid_str(const char *rid)
{
	size_t len = strlen(rid);

	if (!len || len > 36)
		return false;
	if (len > 2 && rid[0] == '0' && (rid[1] == 'x' || rid[1] == 'X')) {
		const char *p = rid + 2;
		size_t hlen = len - 2;

		return hlen >= 2 && hlen <= 72 && !(hlen & 1) &&
		       strspn(p, "0123456789abcdefABCDEF") == hlen;
	}
	return true;
}

static ssize_t serial_number_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);
	char tmp[24];
	int ret;

	ret = zx131_trim_copy(tmp, sizeof(tmp), buf, count);
	if (ret)
		return ret;
	if (!zx131_valid_sn_str(tmp))
		return -EINVAL;

	cancel_delayed_work_sync(&pon->work);
	zx131_parse_sn(pon, tmp);
	if (pon->initialized) {
		zx131_apply_credentials(pon);
		if (pon->running) {
			pon->poll_limit = 0;
			schedule_delayed_work(&pon->work, 0);
		}
	}
	dev_info(pon->dev, "sysfs: serial_number updated to %s\n", pon->sn_str);
	return count;
}
static DEVICE_ATTR_RW(serial_number);

static ssize_t registration_id_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);
	char tmp[80];
	int ret;

	ret = zx131_trim_copy(tmp, sizeof(tmp), buf, count);
	if (ret)
		return ret;
	if (!zx131_valid_regid_str(tmp))
		return -EINVAL;

	cancel_delayed_work_sync(&pon->work);
	zx131_parse_regid(pon, tmp);
	if (pon->initialized) {
		zx131_apply_credentials(pon);
		if (pon->running) {
			pon->poll_limit = 0;
			schedule_delayed_work(&pon->work, 0);
		}
	}
	dev_info(pon->dev, "sysfs: registration_id updated to %s\n", pon->regid_str);
	return count;
}
static DEVICE_ATTR_RW(registration_id);

static ssize_t restart_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	cancel_delayed_work_sync(&pon->work);
	if (pon->initialized) {
		zx131_reset_activation(pon);
		zx131_apply_credentials(pon);
		if (pon->running) {
			pon->poll_limit = 0;
			schedule_delayed_work(&pon->work, 0);
		}
	}
	dev_info(pon->dev, "sysfs: activation restart requested\n");
	return count;
}
static DEVICE_ATTR_WO(restart);

static ssize_t eqd_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "%u\n", pon->eqd);
}
static DEVICE_ATTR_RO(eqd);

static ssize_t ploam_stats_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);

	return sysfs_emit(buf, "rx=%u tx=%u tx_err=%u sn_burst=%u last_id=%#x last_seq=%u deactivate=%u ranging_to=%u\n",
			  pon->ploam_rx_cnt, pon->ploam_tx_cnt, pon->ploam_tx_err,
			  pon->sn_burst_cnt, pon->last_ploam_id,
			  pon->last_ploam_seq, pon->deactivate_cnt,
			  pon->ranging_timeouts);
}
static DEVICE_ATTR_RO(ploam_stats);

/* GN28L95 BOSA DDM (SFF-8472 A2h lower 0x60..0x69, page 0) via i2c-0 @0x51 */
#define ZX131_BOSA_I2C_ADDR	0x51
#define ZX131_BOSA_PAGE_REG	0x7f
#define ZX131_BOSA_DDM_REG	0x60
#define ZX131_BOSA_DDM_LEN	10

static int zx131_bosa_i2c_read(struct i2c_adapter *adap, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = ZX131_BOSA_I2C_ADDR, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = ZX131_BOSA_I2C_ADDR, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret = i2c_transfer(adap, msgs, 2);

	if (ret == 2)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int zx131_bosa_i2c_write(struct i2c_adapter *adap, u8 reg, u8 val)
{
	u8 wb[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = ZX131_BOSA_I2C_ADDR, .flags = 0, .len = 2, .buf = wb,
	};
	int ret = i2c_transfer(adap, &msg, 1);

	if (ret == 1)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static ssize_t bosa_ddm_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct i2c_adapter *adap;
	u8 page = 0, a2[ZX131_BOSA_DDM_LEN] = { 0 };
	bool all_zero = true;
	int ret, i;

	adap = i2c_get_adapter(0);
	if (!adap)
		return sysfs_emit(buf, "status=no-adapter page=--\n");

	ret = zx131_bosa_i2c_read(adap, ZX131_BOSA_PAGE_REG, &page, 1);
	if (ret) {
		i2c_put_adapter(adap);
		return sysfs_emit(buf, "status=error page=-- err=%d\n", ret);
	}

	if (page != 0) {
		ret = zx131_bosa_i2c_write(adap, ZX131_BOSA_PAGE_REG, 0x00);
		if (ret) {
			i2c_put_adapter(adap);
			return sysfs_emit(buf, "status=error page=0x%02x err=%d\n",
					  page, ret);
		}
		usleep_range(2000, 3000);
	}

	ret = zx131_bosa_i2c_read(adap, ZX131_BOSA_DDM_REG, a2,
				  ZX131_BOSA_DDM_LEN);
	if (page != 0)
		zx131_bosa_i2c_write(adap, ZX131_BOSA_PAGE_REG, page);
	i2c_put_adapter(adap);

	if (ret)
		return sysfs_emit(buf, "status=error page=0x00 err=%d\n", ret);

	for (i = 0; i < ZX131_BOSA_DDM_LEN; i++) {
		if (a2[i]) {
			all_zero = false;
			break;
		}
	}
	if (all_zero)
		return sysfs_emit(buf, "status=all-zero page=0x00 prev=0x%02x raw=00000000000000000000\n",
				  page);

	return sysfs_emit(buf,
			  "status=raw page=0x00 prev=0x%02x temp_raw=%u vcc_raw=%u bias_raw=%u tx_raw=%u rx_raw=%u raw=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
			  page,
			  (unsigned)((a2[0] << 8) | a2[1]),
			  (unsigned)((a2[2] << 8) | a2[3]),
			  (unsigned)((a2[4] << 8) | a2[5]),
			  (unsigned)((a2[6] << 8) | a2[7]),
			  (unsigned)((a2[8] << 8) | a2[9]),
			  a2[0], a2[1], a2[2], a2[3], a2[4],
			  a2[5], a2[6], a2[7], a2[8], a2[9]);
}
static DEVICE_ATTR_RO(bosa_ddm);

static ssize_t kick_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct zx279131_pon *pon = zx131_from_dev(dev);
	int n, ret;

	ret = kstrtoint(buf, 0, &n);
	if (ret)
		return ret;
	if (n <= 0)
		return -EINVAL;
	if (!pon->running)
		return -ENODEV;
	pon->poll_limit = pon->poll_count + n;
	dev_info(pon->dev, "kick: count=%u limit=%u\n", n, pon->poll_limit);
	schedule_delayed_work(&pon->work, 0);
	return count;
}
static DEVICE_ATTR_WO(kick);

static struct attribute *zx131_xpon_attrs[] = {
	&dev_attr_kick.attr,
	&dev_attr_onu_state.attr,
	&dev_attr_onu_id.attr,
	&dev_attr_xgtc_sync.attr,
	&dev_attr_phy_ready.attr,
	&dev_attr_rx_los.attr,
	&dev_attr_serial_number.attr,
	&dev_attr_registration_id.attr,
	&dev_attr_eqd.attr,
	&dev_attr_ploam_stats.attr,
	&dev_attr_bosa_ddm.attr,
	&dev_attr_restart.attr,
	NULL,
};

static const struct attribute_group zx131_xpon_group = {
	.name = "xpon",
	.attrs = zx131_xpon_attrs,
};

static int zx131_dbg_status_show(struct seq_file *m, void *v)
{
	struct zx279131_pon *pon = m->private;

	seq_printf(m, "state        : O%u (onu-id %u)\n", pon->onu_state, pon->onu_id);
	seq_printf(m, "xgtc_synced  : %d\n", zx131_ds_synced(pon) ? 1 : 0);
	seq_printf(m, "serdes+0x68  : %#x\n", readl(pon->serdes + SERDES_RX_STAT));
	seq_printf(m, "topcrm+0x40  : %#x\n", readl(pon->topcrm + TOPCRM_PLL));
	seq_printf(m, "topcrm+0x4c  : %#x\n", readl(pon->topcrm + TOPCRM_PLL2));
	seq_printf(m, "xmac 0x18    : %#x\n", zx131_rd(pon, XMAC_RESET_CTRL));
	seq_printf(m, "xmac 0x24    : %#x\n", zx131_rd(pon, XMAC_CTRL24));
	seq_printf(m, "xmac 0x58400 : %#x\n", zx131_rd(pon, XMAC_DS_EN));
	seq_printf(m, "xmac 0x58414 : %#x\n", zx131_rd(pon, XMAC_DS_SYNC));
	seq_printf(m, "xmac 0x59400 : %#x\n", zx131_rd(pon, XMAC_ONU_STATE));
	seq_printf(m, "xmac 0x5947c : %#x\n", zx131_rd(pon, XMAC_SN_ALLOC));
	seq_printf(m, "xmac 0x59480 : %#x 0x59424=%#x\n", zx131_rd(pon, 0x59480), zx131_rd(pon, XMAC_CTRL24));
	seq_printf(m, "xmac 0x59404 : %#x 0x59484=%#x\n", zx131_rd(pon, 0x59404), zx131_rd(pon, 0x59484));
	seq_printf(m, "last bp      : %*phN\n", 40, zx131_dbg_bp);
	seq_printf(m, "xmac 0x59800 : %#x\n", zx131_rd(pon, 0x59800));
	seq_printf(m, "xmac 0x59844 : %#x\n", zx131_rd(pon, XMAC_SN_BURST_CTL));
	seq_printf(m, "xmac 0x44014 : %#x\n", zx131_rd(pon, XMAC_DS_LOS));
	seq_printf(m, "pon 0x40/0x44 : %#x / %#x\n", zx131_rd(pon, 0x40), zx131_rd(pon, 0x44));
	seq_printf(m, "irq          : %d events=%d sn_req=%d\n", pon->irq,
		   atomic_read(&pon->irq_events), atomic_read(&pon->sn_req_events));
	seq_printf(m, "eop/ept      : %d / %d\n", atomic_read(&pon->eop_events), atomic_read(&pon->ept_events));
	seq_printf(m, "xmac 0x5800c : %#x\n", zx131_rd(pon, 0x5800c));
	seq_printf(m, "xmac 0x58010 : %#x\n", zx131_rd(pon, 0x58010));
	seq_printf(m, "xmac 0x58014 : %#x\n", zx131_rd(pon, 0x58014));
	seq_printf(m, "xmac 0x59908 : %#x\n", zx131_rd(pon, XMAC_PLOAM_TX_STAT));
	seq_printf(m, "xmac 0x5851c : %#x\n", zx131_rd(pon, XMAC_PLOAM_RX_STAT));
	seq_printf(m, "xmac 0x59408 : %#x\n", zx131_rd(pon, 0x59408));
	seq_printf(m, "xmac 0x5940c : %#x\n", zx131_rd(pon, 0x5940c));
	seq_printf(m, "xmac 0x59428 : %#x\n", zx131_rd(pon, XMAC_PROF_VALID));
	{
		int pi;
		for (pi = 0; pi < 4; pi++) {
			u32 pb = XMAC_PROF_BASE + pi * 0x14;
			seq_printf(m, "prof%d        : %#x %#x %#x %#x %#x\n", pi,
				   zx131_rd(pon, pb), zx131_rd(pon, pb + 4),
				   zx131_rd(pon, pb + 8), zx131_rd(pon, pb + 12),
				   zx131_rd(pon, pb + 16));
		}
	}
	seq_printf(m, "ploam seen   : %08x %08x %08x %08x %08x %08x %08x %08x\n",
		   pon->ploam_seen[0], pon->ploam_seen[1], pon->ploam_seen[2], pon->ploam_seen[3],
		   pon->ploam_seen[4], pon->ploam_seen[5], pon->ploam_seen[6], pon->ploam_seen[7]);
	seq_printf(m, "last other   : id=%#x msg=%*phN\n", pon->last_other_id, 48, pon->last_other_msg);
	seq_printf(m, "sn regs      : hi=%#x lo=%#x mic=%#x,%#x ext=%#x\n",
		   zx131_rd(pon, XMAC_SN_HI), zx131_rd(pon, XMAC_SN_LO),
		   zx131_rd(pon, XMAC_SN_MIC), zx131_rd(pon, XMAC_SN_MIC + 4),
		   zx131_rd(pon, XMAC_SN_MIC_EXT));
	seq_printf(m, "xmac 0x58474 : %#x 0x5842c=%#x 0x58430=%#x\n", zx131_rd(pon, XMAC_DS_MODE), zx131_rd(pon, 0x5842c), zx131_rd(pon, 0x58430));
	seq_printf(m, "xmac 0x59910 : %#x 0x5a238=%#x\n", zx131_rd(pon, XMAC_ODD_CFG2),
		   zx131_rd(pon, XMAC_PLOAM_CFG));
	seq_printf(m, "ploam        : rx=%u tx=%u tx_err=%u sn_burst=%u\n",
		   pon->ploam_rx_cnt, pon->ploam_tx_cnt, pon->ploam_tx_err,
		   pon->sn_burst_cnt);
	seq_printf(m, "last ploam   : id=%#x seq=%u\n",
		   pon->last_ploam_id, pon->last_ploam_seq);
	seq_printf(m, "eqd          : %u\n", pon->eqd);
	seq_printf(m, "sn burst arm : %d\n", pon->sn_burst_armed ? 1 : 0);
	seq_printf(m, "state changes: %u (deactivate=%u ranging_to=%u)\n",
		   pon->state_changes, pon->deactivate_cnt,
		   pon->ranging_timeouts);
	seq_printf(m, "key exchange : state=%u idx=%u seq=%u derived=%u\n",
		   pon->key_exchange_state, pon->key_index, pon->key_seq,
		   pon->keys_derived ? 1 : 0);
	seq_printf(m, "ploam key    : %16phN\n", pon->ploam_key);
	seq_printf(m, "omci key     : %16phN\n", pon->omci_key);
	seq_printf(m, "key regs     : uc_ctrl=%#x ugemt_ctrl=%#x\n",
		   zx131_rd(pon, XMAC_UNICAST_KEY_CTRL),
		   zx131_rd(pon, XMAC_UGEMT_KEY_CTRL));
	seq_printf(m, "rx_los       : %u\n",
		   (zx131_rd(pon, XMAC_DS_LOS) & BIT(5)) ? 1 : 0);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zx131_dbg_status);


/* -------------------------------------------------------------------------
 * net_device
 * ----------------------------------------------------------------------- */
static int zx131_ndo_open(struct net_device *ndev)
{
	netif_start_queue(ndev);
	return 0;
}

static int zx131_ndo_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	return 0;
}

static netdev_tx_t zx131_ndo_start_xmit(struct sk_buff *skb,
					struct net_device *ndev)
{
	zx131_pon_tx_fn fn = READ_ONCE(zx131_tx_data_cb);

	if (fn)
		fn(skb);
	else
		dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void zx131_pon_rx_cb(const void *data, u32 len, int qidx,
			    u32 w0, u32 w1, u32 w3)
{
	struct zx279131_pon *pon = g_pon;
	struct sk_buff *skb;
	static int dbg_cnt;

	if (qidx == 15) {
		zx131_pon_omci_rx_fn omci = READ_ONCE(zx131_omci_rx_cb);

		if (omci)
			omci(data, len, w0, w1, w3);
		return;
	}
	if (!pon || !pon->ndev)
		return;
	if (len < 14 || len > 2000) {
		pon->ndev->stats.rx_dropped++;
		return;
	}
	if (dbg_cnt < 24) {
		dbg_cnt++;
		dev_info(pon->dev,
			 "PON RX q%d len=%u w0=%08x w1=%08x w3=%08x hdr=%*phN\n",
			 qidx, len, w0, w1, w3, (int)min_t(u32, len, 32), data);
	}
	skb = netdev_alloc_skb_ip_align(pon->ndev, len);
	if (!skb) {
		pon->ndev->stats.rx_dropped++;
		return;
	}
	memcpy(skb_put(skb, len), data, len);
	skb->protocol = eth_type_trans(skb, pon->ndev);
	pon->ndev->stats.rx_packets++;
	pon->ndev->stats.rx_bytes += len;
	netif_rx(skb);
}

static const struct net_device_ops zx131_netdev_ops = {
	.ndo_open		= zx131_ndo_open,
	.ndo_stop		= zx131_ndo_stop,
	.ndo_start_xmit		= zx131_ndo_start_xmit,
};

/* -------------------------------------------------------------------------
 * platform driver
 * ----------------------------------------------------------------------- */
static int zx131_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *ndev;
	struct zx279131_pon *pon;
	int ret;

	pon = devm_kzalloc(dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;
	spin_lock_init(&pon->lock);
	mutex_init(&pon->poll_lock);
	pon->dev = dev;
	dev_info(dev, "probe: start\n");
	if (zx131_checkpoint())
		return -EIO;

	/*
	 * Map with plain devm_ioremap(): several of these windows (top_crm,
	 * sys_ctrl, pin_mux, efuse) are also described by syscon/pinctrl
	 * nodes, so request_mem_region() would fail with -EBUSY.
	 */
	{
		static const char *const names[] = {
			"pon", "serdes", "topcrm", "sysctrl",
			"pinmux", "ncspll", "efuse",
		};
		void __iomem **ptrs[] = {
			&pon->pon_base, &pon->serdes, &pon->topcrm,
			&pon->sysctrl, &pon->pinmux, &pon->ncspll,
			&pon->efuse,
		};
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(names); i++) {
			struct resource *res;

			res = platform_get_resource_byname(pdev,
							   IORESOURCE_MEM,
							   names[i]);
			if (!res)
				return dev_err_probe(dev, -ENODEV,
						     "missing %s window\n",
						     names[i]);
			*ptrs[i] = devm_ioremap(dev, res->start,
						resource_size(res));
			if (!*ptrs[i])
				return dev_err_probe(dev, -ENOMEM,
						     "cannot map %s window\n",
						     names[i]);
			if (zx131_checkpoint())
				return -EIO;
		}
	}

	dev_info(dev, "probe: mapped windows\n");
	dev_info(dev, "probe: topcrm 0x0c=%#x 0x38=%#x 0x40=%#x 0x44=%#x 0x48=%#x 0x4c=%#x 0x60=%#x 0x70=%#x 0xfc=%#x\n",
		 readl(pon->topcrm + 0x0c), readl(pon->topcrm + 0x38),
		 readl(pon->topcrm + 0x40), readl(pon->topcrm + 0x44),
		 readl(pon->topcrm + 0x48), readl(pon->topcrm + 0x4c),
		 readl(pon->topcrm + 0x60), readl(pon->topcrm + 0x70),
		 readl(pon->topcrm + 0xfc));
	dev_info(dev, "probe: sysctrl 0x10=%#x 0x18=%#x 0x20=%#x\n",
		 readl(pon->sysctrl + 0x10), readl(pon->sysctrl + 0x18),
		 readl(pon->sysctrl + 0x20));

	/* credentials: module params override DT properties */
	{
		const char *sn = NULL, *rid = NULL;

		of_property_read_string(dev->of_node, "zte,serial-number", &sn);
		of_property_read_string(dev->of_node, "zte,registration-id", &rid);
		if (zx131_sn_param && zx131_sn_param[0])
			sn = zx131_sn_param;
		if (zx131_regid_param && zx131_regid_param[0])
			rid = zx131_regid_param;
		zx131_parse_sn(pon, sn);
		zx131_parse_regid(pon, rid);
	}

	dev_info(dev, "probe: creds parsed\n");
	if (zx131_checkpoint())
		return -EIO;

	ndev = alloc_etherdev(sizeof(struct zx279131_pon *));
	if (!ndev)
		return -ENOMEM;
	if (zx131_checkpoint())
		return -EIO;
	*(struct zx279131_pon **)netdev_priv(ndev) = pon;
	SET_NETDEV_DEV(ndev, dev);
	strscpy(ndev->name, "pon%d", IFNAMSIZ);
	eth_hw_addr_random(ndev);
	ndev->netdev_ops = &zx131_netdev_ops;
	pon->ndev = ndev;

	netif_carrier_off(ndev);
	ret = register_netdev(ndev);
	if (ret) {
		free_netdev(ndev);
		return ret;
	}
	{
		int (*regfn)(zx131_pon_rx_fn, void *);

		regfn = (int (*)(zx131_pon_rx_fn, void *))
			symbol_get(zx279131_eth_register_pon_rx);

		if (regfn) {
			regfn(zx131_pon_rx_cb, pon);
			symbol_put(zx279131_eth_register_pon_rx);
			dev_info(dev, "probe: registered PON RX hook with eth\n");
		} else {
			dev_warn(dev, "probe: eth PON RX hook not present\n");
		}
	}

	dev_info(dev, "probe: netdev registered\n");
	if (zx131_checkpoint()) {
		ret = -EIO;
		goto err_netdev;
	}

	ret = device_add_group(&ndev->dev, &zx131_xpon_group);
	if (ret) {
		dev_warn(dev, "failed to add xpon sysfs group: %d\n", ret);
		goto err_netdev;
	}

	platform_set_drvdata(pdev, pon);
	g_pon = pon;

	dev_info(dev, "probe: sysfs group added\n");
	if (zx131_checkpoint()) {
		ret = -EIO;
		goto err_group;
	}

	pon->dbgdir = debugfs_create_dir("zx279131-pon", NULL);
	debugfs_create_file("status", 0444, pon->dbgdir, pon,
			    &zx131_dbg_status_fops);
	if (zx131_checkpoint()) {
		ret = -EIO;
		goto err_dbg;
	}

	dev_info(dev, "probe: calling hw_init\n");
	ret = zx131_hw_init(pon);
	if (ret)
		goto err_dbg;
	if (zx131_checkpoint()) {
		ret = -EIO;
		goto err_dbg;
	}
	dev_info(dev, "probe: hw_init returned\n");
	if (zx131_maskirq) {
		/* mask CPU IRQ at pon+0x44 but keep 0x5800c as vendor hw_start set (0xbe) */
		zx131_wr(pon, XMAC_IRQ_MASK, 0xffffffff);
		dev_info(dev, "probe: maskirq done: 0x44=%#x 0x5800c=%#x 0x58010=%#x 0x58014=%#x\n",
			 zx131_rd(pon, XMAC_IRQ_MASK), zx131_rd(pon, 0x5800c),
			 zx131_rd(pon, XMAC_IRQ_EN), zx131_rd(pon, XMAC_IRQ_CFG));
	}
	if (zx131_bosa) {
		/*
		 * T60G BOSA TX power is GPIO3_0 at 0x10d100c0 (active low).
		 * Drive it directly instead of going through gpiolib so probe does
		 * not enter gpio_devices_srcu/srcu read-side sections.
		 */
		void __iomem *txp = devm_ioremap(dev, 0x10d100c0, 0x40);

		if (txp) {
			unsigned long flags;
			u16 dir;

			local_irq_save(flags);
			dir = readw(txp + 0x00);
			writew(dir | BIT(0), txp + 0x00);	/* direction output */
			/* Active-low: SET high = TX disabled, CLEAR low = TX enabled. */
			writew(BIT(0), txp + 0x18);
			local_irq_restore(flags);
			if (zx131_bosa_cycle) {
				dev_info(dev, "probe: BOSA TX disable (gpio high) 2s");
				msleep(2000);
			}
			local_irq_save(flags);
			writew(BIT(0), txp + 0x1c);
			local_irq_restore(flags);
			if (zx131_bosa_cycle) {
				dev_info(dev, "probe: BOSA TX enable (gpio low), waiting 4s");
				msleep(4000);
			}
			dev_info(dev, "probe: tx-power gpio enabled(low) dir=%#x data=%#x",
				 readw(txp + 0x00), readw(txp + 0x14));
		} else {
			dev_warn(dev, "probe: tx-power gpio ioremap failed\n");
		}
		zx131_bosa_tx_on(pon);
	}
	pon->initialized = true;
	pon->running = true;
	atomic_set(&pon->irq_events, 0);
	atomic_set(&pon->sn_req_events, 0);
	atomic_set(&pon->eop_events, 0);
	atomic_set(&pon->ept_events, 0);
	pon->irq = platform_get_irq(pdev, 0);
	{
		struct irq_data *ird = irq_get_irq_data(pon->irq);

		if (ird)
			dev_info(dev, "irq dbg: irq=%d hwirq=%lu chip=%s domain=%s\n",
				 pon->irq, (unsigned long)ird->hwirq,
				 ird->chip ? ird->chip->name : "(null)",
				 ird->domain ? ird->domain->name : "(null)");
		else
			dev_info(dev, "irq dbg: irq=%d has no irq_data\n", pon->irq);
	}
	if (pon->irq > 0) {
		irq_clear_status_flags(pon->irq, IRQ_NOREQUEST);
		dev_info(dev, "irq dbg: cleared IRQ_NOREQUEST on irq %d\n", pon->irq);
	}
	if (!zx131_maskirq && pon->irq > 0) {
		/* Only enable the PLOAM-RX XMAC status bit (bit2); keep the
		 * top-level line quiet until our handler is in place. */
		zx131_wr(pon, XMAC_IRQ_EN, 0xffffffff);
		/* T60G stock fi_Configure_Interrupt_Init final: bits1,2,3,4,5,7,8,11 = 0x9be */
		zx131_wr(pon, 0x5800c, 0x9be);
		ret = devm_request_threaded_irq(dev, pon->irq, NULL,
				zx131_irq_thread_fn,
				IRQF_ONESHOT,
				"zx279131-pon", pon);
		if (ret) {
			dev_warn(dev, "probe: request_threaded_irq(%d) failed: %d, falling back to poll\n",
				 pon->irq, ret);
			pon->irq = 0;
		} else {
			dev_info(dev, "probe: threaded IRQ %d enabled (0x44=%#x 0x5800c=%#x 0x58010=%#x)\n",
				 pon->irq, zx131_rd(pon, XMAC_IRQ_MASK),
				 zx131_rd(pon, 0x5800c), zx131_rd(pon, XMAC_IRQ_EN));
		}
	} else if (pon->irq <= 0) {
		dev_warn(dev, "probe: platform_get_irq failed: %d\n", pon->irq);
	}
	if (!pon->irq) {
		zx131_wr(pon, XMAC_IRQ_MASK, 0xffffffff);
		dev_info(dev, "probe: IRQ disabled, masked 0x44=%#x\n",
			 zx131_rd(pon, XMAC_IRQ_MASK));
	} else {
		/* make sure top-level XMAC (bit7) is the only unmasked line */
		zx131_wr(pon, XMAC_IRQ_MASK, 0xffffff7f);
	}
	INIT_DELAYED_WORK(&pon->work, zx131_work_fn);
	if (zx131_autopoll) {
		schedule_delayed_work(&pon->work, msecs_to_jiffies(20));
	} else {
		dev_info(pon->dev,
			 "probe: autopoll=0, poll work not started until kick\n");
	}

	dev_info(dev, "zx279131 standalone PON driver ready (%s, sn=%s)\n",
		 ndev->name, pon->sn_str[0] ? pon->sn_str : "<unset>");
	return 0;

err_dbg:
	debugfs_remove_recursive(pon->dbgdir);
err_group:
	device_remove_group(&ndev->dev, &zx131_xpon_group);
err_netdev:
	platform_set_drvdata(pdev, NULL);
	g_pon = NULL;
	unregister_netdev(ndev);
	free_netdev(ndev);
	return ret;
}

static void zx131_remove(struct platform_device *pdev)
{
	struct zx279131_pon *pon = platform_get_drvdata(pdev);
	struct net_device *ndev = pon->ndev;

	pon->running = false;
	cancel_delayed_work_sync(&pon->work);
	debugfs_remove_recursive(pon->dbgdir);
	device_remove_group(&ndev->dev, &zx131_xpon_group);
	{
		int (*regfn)(zx131_pon_rx_fn, void *);

		regfn = (int (*)(zx131_pon_rx_fn, void *))
			symbol_get(zx279131_eth_register_pon_rx);

		if (regfn) {
			regfn(NULL, NULL);
			symbol_put(zx279131_eth_register_pon_rx);
		}
	}
	WRITE_ONCE(zx131_tx_data_cb, NULL);
	unregister_netdev(ndev);
	free_netdev(ndev);
	g_pon = NULL;
}

static const struct of_device_id zx131_of_match[] = {
	{ .compatible = "zte,zx279131-pon" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx131_of_match);

static struct platform_driver zx131_driver = {
	.probe = zx131_probe,
	.remove = zx131_remove,
	.driver = {
		.name = "zx279131-pon",
		.of_match_table = zx131_of_match,
	},
};
module_platform_driver(zx131_driver);

MODULE_DESCRIPTION("ZTE ZX279131 (T60G) standalone XPON driver");
MODULE_LICENSE("GPL");
