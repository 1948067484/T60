// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <asm/barrier.h>
#include <asm/memory.h>
#include <linux/etherdevice.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>

#include "cmac.inc"

#define NPPT_PHYS		0x19000000UL

#define PP_PHYS			0x18000000UL
#define Q15_OFF			(15UL << 16)
#define RX_DESC_PER_Q		4096
#define TX0_DESC_PER_Q		1024
#define DESC_SZ			16
#define TXDESC_SZ		32

static void __iomem *pp;
static void *rx_ring;
static void *pool;
static void *tx0_ring;
static phys_addr_t rx_ring_phys, pool_phys, tx0_phys;
static u32 seen_w2[RX_DESC_PER_Q];
static u32 tx0_prod;
static DEFINE_SPINLOCK(omci_tx_lock);
static DEFINE_SPINLOCK(omci_bmu_lock);

/* Exported by zx279131-pon (new44+) for the GEM data path */
extern int zx279131_pon_register_tx(void (*fn)(struct sk_buff *skb));
extern int zx279131_pon_ensure_tcont(u16 alloc_id);
extern int zx279131_pon_find_tcont_slot(u16 alloc_id);
extern int zx279131_pon_first_data_tcont(void);
extern int zx279131_pon_add_gem(u16 gemid, bool up, bool down);
extern int zx279131_pon_del_gem(u16 gemid);
extern int zx279131_pon_register_omci_rx(void (*fn)(const void *data, u32 len,
						    u32 w0, u32 w1, u32 w3));

struct dp_entry {
	u16 gemid;
	u16 alloc_id;
	u16 tcont_slot;
	u8 valid;
};
static struct dp_entry dp_tbl[32];
static unsigned int datagem;
module_param(datagem, uint, 0444);
static unsigned int dataprio = 0;
module_param(dataprio, uint, 0444);
static u32 data_tx_cnt, data_tx_err;

static struct delayed_work omci_work;
static int running;
static int rx_cnt, tx_cnt, mic_ok_cnt, mic_bad_cnt;
static unsigned int poll_ms = 20;
static unsigned int txpad = 0;	/* 0=48, 1=60, 2=64 */
module_param(poll_ms, uint, 0444);
module_param(txpad, uint, 0444);
static unsigned int fixregs = 0;
module_param(fixregs, uint, 0444);
static unsigned int mode = 0;	/* 5=exact stock omci_oam_tx/pp_data_raw_send layout */
module_param(mode, uint, 0444);
static unsigned int clearerr = 0;
module_param(clearerr, uint, 0444);
static unsigned int forcekick = 0;
module_param(forcekick, uint, 0444);
static unsigned int testmode = 0;
module_param(testmode, uint, 0444);
static unsigned int bplow = 0;
module_param(bplow, uint, 0444);
static unsigned int txgem = 0xd5;
module_param(txgem, uint, 0444);
static unsigned int uploadcnt = 0;
module_param(uploadcnt, uint, 0444);
static int prod_start = -1;
module_param(prod_start, int, 0444);
static unsigned int setcla = 0;
module_param(setcla, uint, 0444);
static unsigned int unmask = 0;
module_param(unmask, uint, 0444);
static unsigned int clapulse = 0;
module_param(clapulse, uint, 0444);
static u32 saved4048, saved404c;

/* NPPT IDM/PPU OMCI uplink (mode 8/9) */
static void __iomem *nppt;
static void *idm_mem;
static phys_addr_t idm_phys;
static u32 idm_old_ctrl;
static u32 idm_idx;
static int idm_ready;
static unsigned int idmgem = 0xd5;
module_param(idmgem, uint, 0444);
static unsigned int idmflag = 1;
module_param(idmflag, uint, 0444);
static u32 idm_spool_off = 0x20000;
static int idm_order = 9;

/* Derived OMCI integrity key (status omci=...), used only by this probe module */
static u8 probe_omci_key[16] = {
	0x1e, 0x7b, 0xf8, 0x7f, 0x36, 0xff, 0x83, 0xb3,
	0x2f, 0x31, 0x0b, 0x26, 0x1c, 0x6a, 0xec, 0x47,
};
static char *omcikey;
module_param(omcikey, charp, 0444);

static int omci1_parse_key(const char *s)
{
	int i;
	u8 hi, lo;

	if (!s || strlen(s) != 32)
		return -EINVAL;
	for (i = 0; i < 16; i++) {
		char a = s[i * 2], b = s[i * 2 + 1];

		hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : 0xff;
		lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : 0xff;
		if (hi == 0xff || lo == 0xff)
			return -EINVAL;
		probe_omci_key[i] = (hi << 4) | lo;
	}
	return 0;
}

static inline void dc_civac_line(void *p)
{
	asm volatile("dc civac, %0" :: "r"(p) : "memory");
}
static inline void dc_cvac_line(void *p)
{
	asm volatile("dc cvac, %0" :: "r"(p) : "memory");
}
static inline void dsb_sy(void) { asm volatile("dsb sy" ::: "memory"); }
static inline void dsb_st(void) { asm volatile("dsb st" ::: "memory"); }

struct rx_desc { u32 w0, w1, w2, w3; };
struct tx_desc { u64 dw0; u32 bp; u32 ctrl; u64 dw2; u64 dw3; } __packed;

static void inval_ring_all(void)
{
	char *base = rx_ring + Q15_OFF;
	int i;

	for (i = 0; i < RX_DESC_PER_Q * DESC_SZ; i += 64)
		dc_civac_line(base + i);
	dsb_sy();
}

static void inval_range(void *p, size_t len)
{
	unsigned long a = (unsigned long)p & ~63UL;
	unsigned long e = ((unsigned long)p + len + 63UL) & ~63UL;

	for (; a < e; a += 64)
		dc_civac_line((void *)a);
	dsb_sy();
}

static void clean_range(void *p, size_t len)
{
	unsigned long a = (unsigned long)p & ~63UL;
	unsigned long e = ((unsigned long)p + len + 63UL) & ~63UL;

	for (; a < e; a += 64)
		dc_cvac_line((void *)a);
	dsb_sy();
}

static int bmu_alloc_bp_locked(void)
{
	u32 avail, v;
	int i;

	avail = readl(pp + 0x10080) & 0x3fff;
	if (avail <= 0x190)
		return -ENOSPC;
	writel(1, pp + 0x10014);
	for (i = 0; i < 2000; i++) {
		if (!(readl(pp + 0x10014) & 1))
			break;
		udelay(1);
	}
	if (i == 2000) {
		pr_err("omci1: bmu alloc timeout\n");
		return -ETIMEDOUT;
	}
	v = readl(pp + 0x1000c);
	writel(0, pp + 0x10014);
	if (!(v & 0x80000000u)) {
		pr_err("omci1: bmu alloc fail v=%08x avail=%u\n", v, avail);
		return -ENOSPC;
	}
	return (int)(v & 0xffff);
}

static int bmu_alloc_bp(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&omci_bmu_lock, flags);
	ret = bmu_alloc_bp_locked();
	spin_unlock_irqrestore(&omci_bmu_lock, flags);
	return ret;
}

static int idm_init(void)
{
	struct device_node *np;
	u32 old0, r, i, v;
	int clks = 0;
	phys_addr_t ring_phys, spool_phys, big_phys, r4k_phys;

	np = of_find_node_by_path("/soc/ethernet@19000000");
	if (!np) {
		pr_err("omci1: nppt dt node not found\n");
		return -ENODEV;
	}
	for (i = 0; i < 6; i++) {
		struct clk *c = of_clk_get(np, i);
		int ret;

		if (IS_ERR(c)) {
			pr_err("omci1: of_clk_get[%u] err %ld\n", i, PTR_ERR(c));
			continue;
		}
		ret = clk_prepare_enable(c);
		if (ret)
			pr_err("omci1: clk[%u] enable err %d\n", i, ret);
		else
			clks++;
	}
	of_node_put(np);
	nppt = ioremap(NPPT_PHYS, 0x300000);
	if (!nppt) {
		pr_err("omci1: ioremap nppt failed\n");
		return -ENOMEM;
	}
	r = readl(nppt + 0x80);
	pr_info("omci1: idm clocks_on=%d ready80=%08x check=%d\n",
		clks, r, ((r & 0x1fd) == 0x1fd) ? 1 : 0);
	if ((r & 0x1fd) != 0x1fd) {
		r = readl(nppt + 0x80);
		pr_err("omci1: idm not ready (%08x & 1fd = %03x)\n", r, r & 0x1fd);
		return -EIO;
	}
	idm_mem = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, 9);
	if (!idm_mem) {
		pr_err("omci1: alloc 2MB contiguous failed, try 256K\n");
		idm_mem = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, 8);
		if (!idm_mem)
			return -ENOMEM;
		idm_order = 8;
		idm_phys = virt_to_phys(idm_mem);
		ring_phys = idm_phys;
		spool_phys = idm_phys + 0x20000;
		big_phys = 0;
		r4k_phys = 0;
		idm_spool_off = 0x20000;
	} else {
		idm_phys = virt_to_phys(idm_mem);
		ring_phys = idm_phys;
		spool_phys = idm_phys + 0x20000;
		big_phys = idm_phys + 0x40000;
		r4k_phys = idm_phys + 0x1c0000;
		idm_spool_off = 0x20000;
	}
	pr_info("omci1: idm mem virt=%px phys=%pa ring=%pa spool=%pa big=%pa r4k=%pa\n",
		idm_mem, &idm_phys, &ring_phys, &spool_phys, &big_phys, &r4k_phys);

	old0 = readl(nppt + 0x28000);
	idm_old_ctrl = old0;
	writel((old0 & 0xf00fffff) | 0xff003000, nppt + 0x28000);
	writel(0x06060606, nppt + 0x28054);
	writel(0x00060606, nppt + 0x28058);
	writel(0x07070707, nppt + 0x2805c);
	writel(0x07070707, nppt + 0x28060);
	writel(7, nppt + 0x2805c0);	/* a70=0 (zx279133-nppt) */
	writel(0x14, nppt + 0x28090);
	writel(1, nppt + 0x28094);
	writel(0xf49, nppt + 0x2803fc);
	writel(0x210, nppt + 0x28074);
	for (i = 0; i < 9; i++)
		writel(0x00800080, nppt + 0x28014 + i * 4);
	writel(0xc350, nppt + 0x28038);
	writel(0x80, nppt + 0x28010);
	writel(0, nppt + 0x28124);
	writel(0x3d00, nppt + 0x28010c);
	writel(0x3d00, nppt + 0x280110);
	writel(0x3d00, nppt + 0x28040c);
	writel(r4k_phys ? r4k_phys : 0, nppt + 0x28104);
	writel(0, nppt + 0x280c0);
	writel((old0 & 0x800fffff) | 0x10ff3000, nppt + 0x28000);
	writel(0x7ff, nppt + 0x28070);
	writel(big_phys ? big_phys : 0, nppt + 0x28008);
	writel(0, nppt + 0x2800c);
	writel(0x7ffffff, nppt + 0x28040);
	writel(0xf00f, nppt + 0x28044);
	writel(0xff0000, nppt + 0x28048);
	writel(0, nppt + 0x2804c);
	writel(0xff0, nppt + 0x28050);
	writel(0x7c1, nppt + 0x2806c);
	writel(ring_phys, nppt + 0x28004);
	writel(0, nppt + 0x28080);
	dsb_sy();
	idm_idx = readl(nppt + 0x28084) & 0x3ff;
	v = readl(nppt + 0x28084);
	idm_ready = 1;
	pr_info("omci1: idm init done old0=%08x ctrl=%08x ring=%08x done=%08x sw_idx=%u gem=%x flag=%u\n",
		old0, readl(nppt + 0x28000), readl(nppt + 0x28004), v, idm_idx, idmgem & 0xffff, idmflag);
	return 0;
}

static void idm_dump_regs(const char *tag)
{
	if (!nppt)
		return;
	pr_info("omci1: idm %s ctrl=%08x txring=%08x done=%08x kick=%08x 0c=%08x 40=%08x 6c=%08x\n",
		tag, readl(nppt + 0x28000), readl(nppt + 0x28004), readl(nppt + 0x28084),
		readl(nppt + 0x28080), readl(nppt + 0x2800c), readl(nppt + 0x28040),
		readl(nppt + 0x2806c));
}

static int send_omci_idm(const u8 pdu[44])
{
	u8 buf[64];
	u8 mic[4];
	phys_addr_t ring_phys, spool_phys;
	u32 *desc;
	u8 *slot;
	u32 idx, slot_off, lenfield, gem = idmgem & 0xffff;
	u32 done_a, done_b;
	void *dvirt;

	if (!idm_ready || !idm_mem) {
		pr_err("omci1: idm not ready\n");
		return -EIO;
	}
	memset(buf, 0, sizeof(buf));
	memcpy(buf, pdu, 44);
	memset(mic, 0, sizeof(mic));
	zx279133_pon_calc_omci_mic_var(probe_omci_key, pdu, 44, 0x02, mic);
	memcpy(buf + 44, mic, 4);

	ring_phys = idm_phys;
	spool_phys = idm_phys + idm_spool_off;

	idx = idm_idx & 0x3ff;
	slot_off = (idx & 0x3f) << 11;
	slot = (u8 *)idm_mem + idm_spool_off + slot_off;
	desc = (u32 *)((u8 *)idm_mem + idx * 32);

	memset(slot, 0, 0x800);
	if (idmflag) {
		slot[0] = 0x80;		/* 0x8180 little endian */
		slot[1] = 0x81;
		slot[2] = (gem >> 8) & 0xff;	/* rev16(gem) LE */
		slot[3] = gem & 0xff;
		memcpy(slot + 0x10, buf, 48);
		lenfield = ((48 + 16) & 0xffff) * 2;
		lenfield |= 0x8000;
	} else {
		memcpy(slot, buf, 48);
		lenfield = (48 & 0xffff) * 2;
		lenfield |= 0x0f000000;
	}
	memset(desc, 0, 32);
	desc[0] = (u32)spool_phys + slot_off;
	desc[1] = lenfield;
	desc[2] = idmflag ? 0x00400000 : 0x00400001;
	desc[6] = (idmflag ? 0x1e070000 : 0x00070000) | gem;
	clean_range(slot, 0x10 + 48);
	clean_range(desc, 32);
	dsb_st();
	done_a = readl(nppt + 0x28084);
	pr_info("omci1: IDM TX idx=%u slot=%x lenfield=%08x dw=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x done_before=%08x gem=%x flag=%u\n",
		idx, slot_off, lenfield, desc[0], desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[7],
		done_a, gem, idmflag);
	print_hex_dump(KERN_INFO, "omci1: idm frame ", DUMP_PREFIX_OFFSET, 16, 1, buf, 48, false);
	writel(0x20000, nppt + 0x28080);
	dsb_sy();
	udelay(500);
	done_b = readl(nppt + 0x28084);
	inval_range(desc, 32);
	inval_range(slot, 0x40);
	pr_info("omci1: IDM TX after done=%08x delta=%d desc_after=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x hdr=%08x\n",
		done_b, (int)((done_b - done_a) & 0xffff), desc[0], desc[1], desc[2], desc[3],
		desc[4], desc[5], desc[6], desc[7], ((u32 *)slot)[0]);
	idm_dump_regs("after");
	idm_idx = (idx + 1) & 0x3ff;
	tx_cnt++;
	return 0;
}

static int send_omci_pdu(const u8 pdu[44])
{
	u8 buf[80];

	if (mode == 8 || mode == 9)
		return send_omci_idm(pdu);
	u8 mic[4];
	struct tx_desc d;
	void *bufptr;
	void *dptr;
	u32 txlen = (mode == 10) ? 48 : ((mode == 5 || mode == 6 || mode == 7) ? 60 : ((txpad == 0) ? 48 : ((txpad == 1 || txpad == 3) ? 60 : 64)));
	u32 ctrl, off, ctrlbase;
	u64 dw0;
	phys_addr_t bstride;
	int bp, i;
	u32 done_a, done_b, other_a, other_b, st_b;
	u32 *raw;

	memset(buf, 0, sizeof(buf));
	memcpy(buf, pdu, 44);
	memset(mic, 0, sizeof(mic));
	if (txpad != 3) {
		zx279133_pon_calc_omci_mic_var(probe_omci_key, pdu, 44, 0x02, mic);
		memcpy(buf + 44, mic, 4);
	}

	bp = bmu_alloc_bp();
	if (bp < 0 || bp > 0x2fff) {
		pr_err("omci1: tx bp invalid %d\n", bp);
		return -1;
	}
	off = (mode == 10) ? 0x10 : ((mode == 5) ? 0 : ((mode == 6 || mode == 7) ? 0x20 : ((mode == 0 || mode == 3) ? 0x10 : 0x20)));
	ctrlbase = (mode == 2 || mode == 3 || mode == 4 || mode == 5 || mode == 6 || mode == 7) ? 0x20000003u : 0x20000023u;
	dw0 = 0x01c0000000008000ULL;
	/* mode 10: exact ZX279131 zx279131_eth_pon_xmit_omci (0x516a6c) layout:
	 * data = pool + bp*0x800 + 0x10, len=48, ctrl=0x20002023 | (len<<15), gem=txgem.
	 */
	bstride = (mode == 4) ? 0x900UL : 0x800UL;
	bufptr = (char *)pool + (phys_addr_t)bp * bstride + off;
	memcpy(bufptr, buf, txlen);
	clean_range((char *)pool + (phys_addr_t)bp * bstride, off + txlen);

	memset(&d, 0, sizeof(d));
	d.dw0 = dw0;
	d.bp = (((u32)bp) << 16) | ((mode == 10) ? (txgem & 0xffff) : (bplow & 0xffff));
	if (mode == 4) {
			ctrlbase = 0x20000003u;
			dw0 = 0x01c0000000008000ULL;
			d.dw0 = dw0;
		}
	if (mode == 10) {
		ctrl = 0x20002023u | ((txlen & 0x7fff) << 15);
	} else {
		ctrl = ctrlbase | ((mode == 5 || mode == 6) ? 0 : (off << 9)) | ((txlen & 0x3fff) << 15);
	}
	d.ctrl = ctrl;
	d.dw2 = 0;
	d.dw3 = 4;
	{
		unsigned long __flags;

		spin_lock_irqsave(&omci_tx_lock, __flags);
		dptr = (char *)tx0_ring +
		       (tx0_prod & (TX0_DESC_PER_Q - 1)) * TXDESC_SZ;
		memcpy(dptr, &d, sizeof(d));
		clean_range(dptr, sizeof(d));
		tx0_prod++;
		spin_unlock_irqrestore(&omci_tx_lock, __flags);
	}
	dsb_st();

	i = readl(pp + 0x181fc);
	done_a = readl(pp + 0x18058);
	other_a = readl(pp + 0x1805c);
	{
		u32 ia = readl(pp + 0x100), ma = readl(pp + 0x104);
		pr_info("omci1: TX intr before status=%08x mask=%08x\n", ia, ma);
	}
	pr_info("omci1: TX mode=%u off=%x len=%u bp=%d bplow=%x ctrl=%08x dw0=%016llx status181fc=%08x kick=18054 prod=%u mic=%*phN done0=%08x/%08x\n",
		mode, off, txlen, bp, bplow & 0xffff, ctrl, (unsigned long long)d.dw0, i, tx0_prod, 4, mic, done_a, other_a);
	if (clearerr) {
		u32 i2;

		writel(clearerr, pp + 0x181fc);
		dsb_sy();
		i2 = readl(pp + 0x181fc);
		pr_info("omci1: clearerr wrote=%08x was=%08x now=%08x\n", clearerr, i, i2);
		i = i2;
	}
	if (unmask) {
		u32 m0 = readl(pp + 0x104);

		writel(m0 & ~3u, pp + 0x104);
		pr_info("omci1: unmask 104 %08x->%08x\n", m0, readl(pp + 0x104));
	}
	if (clapulse) {
		writel(0x00003812, pp + 0x4048);
		writel(4, pp + 0x404c);
		dsb_sy();
	}
	if ((i & 3) == 0 || forcekick)
		writel(1, pp + 0x18054);
	udelay(200);
	done_b = readl(pp + 0x18058);
	other_b = readl(pp + 0x1805c);
	st_b = readl(pp + 0x181fc);
	if (clapulse) {
		writel(saved4048, pp + 0x4048);
		writel(saved404c, pp + 0x404c);
		dsb_sy();
		pr_info("omci1: clapulse restored 4048=%08x 404c=%08x\n",
			readl(pp + 0x4048), readl(pp + 0x404c));
	}
	inval_range(dptr, sizeof(d));
	raw = (u32 *)dptr;
	pr_info("omci1: TX intr after status=%08x mask=%08x\n", readl(pp + 0x100), readl(pp + 0x104));
	pr_info("omci1: TX after done0=%08x done1=%08x 181fc=%08x kick0=%08x kick1=%08x doneq1=%08x desc=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
		done_b, other_b, st_b, readl(pp + 0x18054), readl(pp + 0x18064), readl(pp + 0x18068), raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
	tx_cnt++;
	return 0;
}

static void omci1_tx_data(struct sk_buff *skb)
{
	struct tx_desc d;
	void *dptr, *bufptr;
	u32 len = skb->len;
	u16 gemid = 0, alloc_id = 0;
	int slot = -1, bp, i, prio;
	u32 w1, ctrl;
	unsigned long flags;
	dma_addr_t unused;

	if (!tx0_ring || !pool || !pp || !pp) {
		dev_kfree_skb_any(skb);
		data_tx_err++;
		return;
	}
	if (len < 14 || len > 2000) {
		data_tx_err++;
		dev_kfree_skb_any(skb);
		return;
	}

	spin_lock_irqsave(&omci_tx_lock, flags);
	if (datagem) {
		gemid = (u16)datagem;
		alloc_id = 0;
		slot = zx279131_pon_first_data_tcont();
	} else {
		for (i = 0; i < 32; i++) {
			if (dp_tbl[i].valid) {
				gemid = dp_tbl[i].gemid;
				alloc_id = dp_tbl[i].alloc_id;
				slot = dp_tbl[i].tcont_slot;
				break;
			}
		}
	}
	if (slot < 0 && alloc_id)
		slot = zx279131_pon_find_tcont_slot(alloc_id);
	if (slot < 0)
		slot = zx279131_pon_first_data_tcont();
	if (!gemid || slot < 0) {
		spin_unlock_irqrestore(&omci_tx_lock, flags);
		data_tx_err++;
		if (data_tx_err <= 8)
			pr_info("omci1: data tx no path len=%u gem=%u slot=%d\n",
				len, gemid, slot);
		dev_kfree_skb_any(skb);
		return;
	}

	bp = bmu_alloc_bp();
	if (bp < 0 || bp > 0x2fff) {
		spin_unlock_irqrestore(&omci_tx_lock, flags);
		data_tx_err++;
		if (data_tx_err <= 8)
			pr_info("omci1: data tx no bp err=%d\n", bp);
		dev_kfree_skb_any(skb);
		return;
	}
	bufptr = (char *)pool + (phys_addr_t)bp * 0x800 + 0x10;
	if (skb_copy_bits(skb, 0, bufptr, len) < 0) {
		spin_unlock_irqrestore(&omci_tx_lock, flags);
		data_tx_err++;
		dev_kfree_skb_any(skb);
		return;
	}
	if (len < 64) {
		memset((char *)bufptr + len, 0, 64 - len);
		clean_range((char *)pool + (phys_addr_t)bp * 0x800, 0x10 + 64);
	} else {
		clean_range((char *)pool + (phys_addr_t)bp * 0x800, 0x10 + len);
	}

	prio = dataprio ? (int)dataprio : ((int)skb->priority & 7);
	w1 = ((((u32)slot & 0xff) << 3 | ((u32)prio & 7)) & 0xff) << 22;
	if (is_broadcast_ether_addr(skb->data))
		w1 |= 0x40000000u;
	else if (skb->data[0] & 1)
		w1 |= 0x80000000u;

	memset(&d, 0, sizeof(d));
	d.dw0 = 0x00008000ULL | ((u64)w1 << 32);
	d.bp = (((u32)bp & 0xffff) << 16) | (gemid & 0xffff);
	ctrl = ((len & 0x7fff) << 15) | 0x20002021u;
	d.ctrl = ctrl;
	d.dw2 = 0;
	d.dw3 = 4;
	dptr = (char *)tx0_ring +
	       (tx0_prod & (TX0_DESC_PER_Q - 1)) * TXDESC_SZ;
	memcpy(dptr, &d, sizeof(d));
	clean_range(dptr, sizeof(d));
	tx0_prod++;
	spin_unlock_irqrestore(&omci_tx_lock, flags);

	dsb_st();
	writel(1, pp + 0x18054);
	data_tx_cnt++;
	if (data_tx_cnt <= 16 || (data_tx_cnt & 0x3ff) == 0)
		pr_info("omci1: data tx #%u len=%u gem=%u slot=%d prio=%d bp=%d prod=%u w1=%08x ctrl=%08x\n",
			data_tx_cnt, len, gemid, slot, prio, bp, tx0_prod, w1,
			ctrl);
	(void)unused;
	dev_kfree_skb_any(skb);
}

static void resp_attr(u8 **pp, u8 *lim, const void *src, size_t len)
{
	u8 *p = *pp;

	if (p + len > lim) {
		*pp = lim;
		return;
	}
	if (src)
		memcpy(p, src, len);
	else
		memset(p, 0, len);
	*pp = p + len;
}

struct attr_def { u8 len; u8 deflen; u8 d0; u8 d1; u8 coff; u8 ckind; };
struct me_def { u16 cls; struct attr_def a[16]; };
static const struct me_def me_defs[] = {
	{ 2, { { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 5, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 20, 0, 0x00, 0x00, 0, 0 }, { 20, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 6, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 14, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 20, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 7, { { 14, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 11, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0x05, 0xee, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 24, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 } } },
	{ 45, { { 1, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 1, 1 }, { 1, 0, 0x00, 0x00, 2, 1 }, { 2, 0, 0x00, 0x00, 3, 1 }, { 2, 0, 0x00, 0x00, 5, 1 }, { 2, 0, 0x00, 0x00, 7, 1 }, { 2, 0, 0x00, 0x00, 9, 1 }, { 1, 0, 0x00, 0x00, 11, 1 }, { 1, 0, 0x00, 0x00, 12, 1 }, { 4, 0, 0x00, 0x00, 13, 2 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 46, { { 6, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 47, { { 2, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 2, 1 }, { 1, 0, 0x00, 0x00, 3, 1 }, { 2, 0, 0x00, 0x00, 4, 1 }, { 2, 0, 0x00, 0x00, 6, 1 }, { 2, 0, 0x00, 0x00, 8, 1 }, { 1, 0, 0x00, 0x00, 10, 1 }, { 1, 0, 0x00, 0x00, 11, 1 }, { 1, 0, 0x00, 0x00, 12, 1 }, { 6, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0xff, 0xff, 0, 0 }, { 2, 2, 0xff, 0xff, 0, 0 }, { 1, 0, 0x00, 0x00, 13, 2 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 48, { { 24, 0, 0x00, 0x00, 0, 0 }, { 1, 1, 0x04, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 49, { { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 50, { { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 51, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 52, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 79, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 84, { { 24, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 24, 1 }, { 1, 0, 0x00, 0x00, 25, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 89, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 130, { { 2, 0, 0x00, 0x00, 0, 1 }, { 2, 0, 0x00, 0x00, 2, 1 }, { 2, 0, 0x00, 0x00, 4, 1 }, { 2, 0, 0x00, 0x00, 6, 1 }, { 2, 0, 0x00, 0x00, 8, 1 }, { 2, 0, 0x00, 0x00, 10, 1 }, { 2, 0, 0x00, 0x00, 12, 1 }, { 2, 0, 0x00, 0x00, 14, 1 }, { 2, 0, 0x00, 0x00, 16, 1 }, { 1, 0, 0x00, 0x00, 18, 1 }, { 24, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 19, 1 }, { 1, 0, 0x00, 0x00, 20, 2 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 131, { { 4, 0, 0x00, 0x00, 0, 0 }, { 20, 0, 0x00, 0x00, 0, 0 }, { 14, 0, 0x00, 0x00, 0, 0 }, { 14, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 133, { { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 134, { { 1, 0, 0x00, 0x00, 0, 0 }, { 6, 0, 0x00, 0x00, 0, 0 }, { 25, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 171, { { 1, 0, 0x00, 0x00, 0, 1 }, { 2, 2, 0x00, 0x40, 0, 0 }, { 2, 2, 0x81, 0x00, 0, 0 }, { 2, 2, 0x81, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 1, 1 }, { 24, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 247, { { 2, 0, 0x00, 0x00, 0, 2 }, { 2, 0, 0x00, 0x00, 2, 2 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 256, { { 4, 0, 0x00, 0x00, 0, 0 }, { 14, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 24, 0, 0x00, 0x00, 0, 0 }, { 12, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 257, { { 20, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 262, { { 2, 2, 0xff, 0xff, 0, 0 }, { 1, 1, 0x01, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 263, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 } } },
	{ 264, { { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 266, { { 2, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 2, 1 }, { 2, 0, 0x00, 0x00, 3, 1 }, { 2, 0, 0x00, 0x00, 5, 1 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 7, 1 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 267, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 268, { { 2, 0, 0x00, 0x00, 0, 1 }, { 2, 0, 0x00, 0x00, 2, 1 }, { 1, 0, 0x00, 0x00, 4, 1 }, { 2, 0, 0x00, 0x00, 5, 1 }, { 2, 0, 0x00, 0x00, 7, 1 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 9, 1 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 11, 2 }, { 1, 0, 0x00, 0x00, 13, 2 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 272, { { 2, 0, 0x00, 0x00, 0, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 273, { { 4, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 4, 1 }, { 4, 0, 0x00, 0x00, 8, 1 }, { 4, 0, 0x00, 0x00, 12, 1 }, { 4, 0, 0x00, 0x00, 16, 1 }, { 4, 0, 0x00, 0x00, 20, 1 }, { 4, 0, 0x00, 0x00, 24, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 274, { { 4, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 4, 1 }, { 4, 0, 0x00, 0x00, 8, 1 }, { 4, 0, 0x00, 0x00, 12, 1 }, { 4, 0, 0x00, 0x00, 16, 1 }, { 4, 0, 0x00, 0x00, 20, 1 }, { 4, 0, 0x00, 0x00, 24, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 276, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 277, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0xff, 0xff, 0, 0 }, { 2, 2, 0x00, 0x04, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 1, 0x01, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0xff, 0xff, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 278, { { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 1, 1, 0x01, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 280, { { 4, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 4, 1 }, { 4, 0, 0x00, 0x00, 8, 1 }, { 4, 0, 0x00, 0x00, 12, 1 }, { 1, 0, 0x00, 0x00, 16, 1 }, { 1, 0, 0x00, 0x00, 17, 1 }, { 1, 0, 0x00, 0x00, 18, 1 }, { 1, 0, 0x00, 0x00, 19, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 281, { { 2, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 2, 1 }, { 2, 0, 0x00, 0x00, 3, 1 }, { 2, 0, 0x00, 0x00, 5, 1 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 7, 1 }, { 1, 0, 0x00, 0x00, 9, 2 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 287, { { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 290, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 296, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 309, { { 1, 0, 0x00, 0x00, 0, 1 }, { 1, 0, 0x00, 0x00, 1, 1 }, { 1, 0, 0x00, 0x00, 2, 1 }, { 2, 0, 0x00, 0x00, 3, 1 }, { 1, 0, 0x00, 0x00, 5, 1 }, { 4, 0, 0x00, 0x00, 6, 1 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 10, 2 }, { 4, 0, 0x00, 0x00, 11, 2 }, { 4, 0, 0x00, 0x00, 15, 2 }, { 4, 0, 0x00, 0x00, 19, 2 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 3, 0, 0x00, 0x00, 23, 2 } } },
	{ 310, { { 1, 0, 0x00, 0x00, 0, 1 }, { 2, 0, 0x00, 0x00, 1, 1 }, { 2, 0, 0x00, 0x00, 3, 2 }, { 4, 0, 0x00, 0x00, 5, 2 }, { 1, 0, 0x00, 0x00, 9, 2 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 311, { { 1, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 312, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 321, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 322, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 329, { { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 25, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0xff, 0xff, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 332, { { 16, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 1, 0x01, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 16, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0x00, 0x00, 0, 0 }, { 2, 2, 0x00, 0x80, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 334, { { 1, 0, 0x00, 0x00, 0, 0 }, { 16, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 } } },
	{ 341, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 344, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 345, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 346, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 4, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 351, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 426, { { 1, 0, 0x00, 0x00, 0, 0 }, { 16, 0, 0x00, 0x00, 0, 1 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 } } },
	{ 453, { { 1, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 1 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 8, 0, 0x00, 0x00, 0, 0 }, { 2, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 65529, { { 4, 0, 0x00, 0x00, 0, 0 }, { 24, 0, 0x00, 0x00, 0, 0 }, { 16, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
	{ 65530, { { 4, 0, 0x00, 0x00, 0, 0 }, { 24, 0, 0x00, 0x00, 0, 0 }, { 12, 0, 0x00, 0x00, 0, 0 }, { 1, 0, 0x00, 0x00, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } } },
};
#define ME_DEF_COUNT (sizeof(me_defs)/sizeof(me_defs[0]))

struct upload_rec { u16 cls; u16 ent; u16 mask; u8 len; u8 vals[26]; };
static const struct upload_rec upload_recs[] = {
	{ 2, 0x0000, 0x8000, 1, { 0x00 } },
	{ 256, 0x0000, 0xe000, 26, { 0x46,0x48,0x54,0x54,0x54,0x36,0x30,0x47,0x5f,0x56,0x37,0x2e,0x33,0x2e,0x37,0x00,0x00,0x00,0x46,0x48,0x54,0x54,0x00,0x00,0x00,0x00 } },
	{ 256, 0x0000, 0x1f80, 6, { 0x02,0x00,0x00,0x00,0x00,0x00 } },
	{ 256, 0x0000, 0x0040, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 256, 0x0000, 0x0038, 15, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x03 } },
	{ 257, 0x0000, 0xf800, 25, { 0x46,0x48,0x54,0x54,0x2d,0x54,0x36,0x30,0x47,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x01,0x01,0x01 } },
	{ 257, 0x0000, 0x07fc, 17, { 0x00,0x40,0x08,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x7f,0x05,0x00,0x33,0x00,0x01 } },
	{ 7, 0x0000, 0xf000, 17, { 0x54,0x36,0x30,0x47,0x5f,0x56,0x37,0x2e,0x33,0x2e,0x37,0x00,0x00,0x00,0x01,0x01,0x01 } },
	{ 7, 0x0001, 0xf000, 17, { 0x54,0x36,0x30,0x47,0x5f,0x56,0x37,0x2e,0x33,0x2e,0x37,0x00,0x00,0x00,0x00,0x00,0x01 } },
	{ 5, 0x0101, 0xf000, 23, { 0x2f,0x2f,0x00,0x46,0x48,0x54,0x54,0x2d,0x54,0x36,0x30,0x47,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 5, 0x0101, 0x0f80, 24, { 0x46,0x48,0x54,0x54,0x2d,0x54,0x36,0x30,0x47,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 6, 0x0101, 0xf000, 24, { 0x2f,0x04,0x46,0x48,0x54,0x54,0x00,0x00,0x00,0x00,0x54,0x36,0x30,0x47,0x5f,0x56,0x37,0x2e,0x33,0x2e,0x37,0x00,0x00,0x00 } },
	{ 6, 0x0101, 0x0f00, 7, { 0x46,0x48,0x54,0x54,0x00,0x00,0x00 } },
	{ 6, 0x0101, 0x00f8, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 6, 0x0101, 0x0004, 4, { 0x00,0x00,0x00,0x00 } },
	{ 329, 0x0101, 0xc000, 2, { 0x00,0x00 } },
	{ 329, 0x0101, 0x2000, 25, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 329, 0x0101, 0x1800, 4, { 0xff,0xff,0x00,0x00 } },
	{ 264, 0x0101, 0xf800, 8, { 0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00 } },
	{ 11, 0x0001, 0xfffe, 17, { 0x2f,0x2f,0x00,0x00,0x00,0x00,0x03,0x07,0xd0,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 11, 0x0002, 0xfffe, 17, { 0x2f,0x2f,0x00,0x00,0x00,0x00,0x03,0x07,0xd0,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 11, 0x0003, 0xfffe, 17, { 0x2f,0x2f,0x00,0x00,0x00,0x00,0x03,0x07,0xd0,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 11, 0x0004, 0xfffe, 17, { 0x2f,0x2f,0x00,0x00,0x00,0x00,0x03,0x07,0xd0,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 263, 0x8001, 0xffff, 21, { 0x01,0x00,0x08,0x00,0x30,0x00,0x00,0x05,0x09,0x00,0x00,0x00,0x00,0xff,0xff,0xdc,0xd8,0x04,0xe2,0x81,0x81 } },
	{ 262, 0x8001, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8001, 0xf000, 6, { 0x80,0x01,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8000, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x07,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8001, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x06,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8002, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x05,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8003, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x04,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8004, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x03,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8005, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x02,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8006, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x01,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8007, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x01,0x00,0x00,0x80,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8002, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8002, 0xf000, 6, { 0x80,0x02,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8008, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x07,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8009, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x06,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800a, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x05,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800b, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x04,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800c, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x03,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800d, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x02,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800e, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x01,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x800f, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x02,0x00,0x00,0x80,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8003, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8003, 0xf000, 6, { 0x80,0x03,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8010, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x07,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8011, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x06,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8012, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x05,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8013, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x04,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8014, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x03,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8015, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x02,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8016, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x01,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8017, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x03,0x00,0x00,0x80,0x03,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8004, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8004, 0xf000, 6, { 0x80,0x04,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8018, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x07,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8019, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x06,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801a, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x05,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801b, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x04,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801c, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x03,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801d, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x02,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801e, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x01,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x801f, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x04,0x00,0x00,0x80,0x04,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8005, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8005, 0xf000, 6, { 0x80,0x05,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8020, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x07,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8021, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x06,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8022, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x05,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8023, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x04,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8024, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x03,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8025, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x02,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8026, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x01,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8027, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x05,0x00,0x00,0x80,0x05,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8006, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8006, 0xf000, 6, { 0x80,0x06,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8028, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x07,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8029, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x06,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802a, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x05,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802b, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x04,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802c, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x03,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802d, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x02,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802e, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x01,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x802f, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x06,0x00,0x00,0x80,0x06,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8007, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8007, 0xf000, 6, { 0x80,0x07,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8030, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x07,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8031, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x06,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8032, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x05,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8033, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x04,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8034, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x03,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8035, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x02,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8036, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x01,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8037, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x07,0x00,0x00,0x80,0x07,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 262, 0x8008, 0xe000, 4, { 0xff,0xff,0x01,0x01 } },
	{ 278, 0x8008, 0xf000, 6, { 0x80,0x08,0x00,0x00,0x01,0x00 } },
	{ 277, 0x8038, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x07,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x8039, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x06,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803a, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x05,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803b, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x04,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803c, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x03,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803d, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x02,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803e, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x01,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x803f, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x80,0x08,0x00,0x00,0x80,0x08,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0000, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x07,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0001, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x06,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0002, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x05,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0003, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x04,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0004, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x03,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0005, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x02,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0006, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x01,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 277, 0x0007, 0xe7f0, 22, { 0x00,0xff,0xff,0x00,0x04,0x01,0x01,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x00,0x00 } },
	{ 134, 0x0001, 0xc000, 7, { 0x00,0x00,0x1e,0xc9,0x00,0x00,0x01 } },
	{ 134, 0x0001, 0x2000, 25, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 134, 0x0001, 0x1f80, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 134, 0x0001, 0x0078, 16, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 131, 0x0000, 0xc000, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 131, 0x0000, 0x2000, 14, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 131, 0x0000, 0x1000, 14, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 65529, 0x0000, 0x8000, 4, { 0x00,0x43,0x54,0x43 } },
	{ 65529, 0x0000, 0x4000, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 65529, 0x0000, 0x3000, 17, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 65530, 0x0000, 0x8000, 4, { 0x00,0x43,0x54,0x43 } },
	{ 65530, 0x0000, 0x4000, 24, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
	{ 65530, 0x0000, 0x3000, 13, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
};
#define UPLOAD_REC_COUNT (sizeof(upload_recs)/sizeof(upload_recs[0]))

#define MAX_MIB_ENT 96
struct mib_ent {
	u16 cls;
	u16 ent;
	u8 used;
	u8 vlen[16];
	u8 val[16][32];
};
static struct mib_ent mib_tbl[MAX_MIB_ENT];

static const struct me_def *find_me_def(u16 cls)
{
	unsigned int i;

	for (i = 0; i < ME_DEF_COUNT; i++)
		if (me_defs[i].cls == cls)
			return &me_defs[i];
	return NULL;
}

static struct mib_ent *mib_find(u16 cls, u16 ent)
{
	unsigned int i;

	for (i = 0; i < MAX_MIB_ENT; i++)
		if (mib_tbl[i].used && mib_tbl[i].cls == cls && mib_tbl[i].ent == ent)
			return &mib_tbl[i];
	return NULL;
}

static struct mib_ent *mib_alloc(u16 cls, u16 ent)
{
	struct mib_ent *e = mib_find(cls, ent);
	unsigned int i;

	if (e)
		return e;
	for (i = 0; i < MAX_MIB_ENT; i++) {
		if (!mib_tbl[i].used) {
			memset(&mib_tbl[i], 0, sizeof(mib_tbl[i]));
			mib_tbl[i].used = 1;
			mib_tbl[i].cls = cls;
			mib_tbl[i].ent = ent;
			return &mib_tbl[i];
		}
	}
	return NULL;
}

static void mib_store(u16 cls, u16 ent, u8 attr, const u8 *src, u32 len)
{
	struct mib_ent *e;

	if (attr < 1 || attr > 16 || len == 0 || len > 32)
		return;
	e = mib_alloc(cls, ent);
	if (!e)
		return;
	memset(e->val[attr - 1], 0, sizeof(e->val[attr - 1]));
	memcpy(e->val[attr - 1], src, len);
	e->vlen[attr - 1] = (u8)len;
}

static void mib_del(u16 cls, u16 ent)
{
	struct mib_ent *e = mib_find(cls, ent);

	if (e)
		memset(e, 0, sizeof(*e));
}

static u16 mib_get_be16(const struct mib_ent *e, int attr)
{
	if (!e || attr < 1 || attr > 16 || e->vlen[attr - 1] < 2)
		return 0;
	return ((u16)e->val[attr - 1][0] << 8) | e->val[attr - 1][1];
}

static void mib_apply_hw(void)
{
	struct dp_entry newdp[32];
	struct dp_entry olddp[32];
	unsigned long flags;
	int i, ndp = 0, oldn, first_alloc = 0;

	/* T-CONT: ME 262 attr 1 = Alloc-ID */
	for (i = 0; i < MAX_MIB_ENT; i++) {
		struct mib_ent *e = &mib_tbl[i];
		u16 alloc;

		if (!e->used || e->cls != 262)
			continue;
		alloc = mib_get_be16(e, 1);
		if (alloc) {
			int slot = zx279131_pon_ensure_tcont(alloc);

			pr_info("omci1: hw T-CONT inst=%u alloc=%u slot=%d\n",
				e->ent, alloc, slot);
			if (!first_alloc)
				first_alloc = alloc;
		}
	}

	memset(newdp, 0, sizeof(newdp));
	/* GEM ports: ME 268 attr1 = GEM Port-ID, attr2 = Port-ID */
	for (i = 0; i < MAX_MIB_ENT && ndp < 32; i++) {
		struct mib_ent *e = &mib_tbl[i];
		u16 gem, portid, alloc = 0;
		int slot = -1;
		struct mib_ent *t;

		if (!e->used || e->cls != 268)
			continue;
		gem = mib_get_be16(e, 1);
		portid = mib_get_be16(e, 2);
		if (!gem || gem == 0x3ff || gem == 0x3fe || gem == 0xffff)
			continue;

		/* Port-ID normally references the T-CONT ME instance. */
		t = mib_find(262, portid);
		if (t)
			alloc = mib_get_be16(t, 1);
		if (!alloc && zx279131_pon_find_tcont_slot(portid) >= 0)
			alloc = portid;
		if (!alloc)
			alloc = first_alloc;
		if (alloc) {
			slot = zx279131_pon_ensure_tcont(alloc);
			if (slot < 0)
				slot = zx279131_pon_find_tcont_slot(alloc);
		}
		if (slot < 0)
			slot = zx279131_pon_first_data_tcont();
		zx279131_pon_add_gem(gem, true, true);
		newdp[ndp].gemid = gem;
		newdp[ndp].alloc_id = alloc;
		newdp[ndp].tcont_slot = slot > 0 ? (u16)slot : 0;
		newdp[ndp].valid = 1;
		ndp++;
		pr_info("omci1: hw GEM inst=%u gem=%u port=%u -> alloc=%u slot=%d\n",
			e->ent, gem, portid, alloc, slot);
	}

	spin_lock_irqsave(&omci_tx_lock, flags);
	memcpy(olddp, dp_tbl, sizeof(olddp));
	oldn = 0;
	for (i = 0; i < 32; i++)
		if (dp_tbl[i].valid)
			oldn++;
	memcpy(dp_tbl, newdp, sizeof(dp_tbl));
	spin_unlock_irqrestore(&omci_tx_lock, flags);

	for (i = 0; i < 32; i++) {
		int j, found = 0;

		if (!olddp[i].valid)
			continue;
		for (j = 0; j < ndp; j++)
			if (newdp[j].valid && newdp[j].gemid == olddp[i].gemid)
				found = 1;
		if (!found)
			zx279131_pon_del_gem(olddp[i].gemid);
	}
	if (oldn != ndp || ndp)
		pr_info("omci1: data path entries %d -> %d\n", oldn, ndp);
}

static bool me_default_exists(u16 cls, u16 ent)
{
	if ((cls == 2 || cls == 256 || cls == 257 || cls == 131 || cls == 65529 || cls == 65530) && ent == 0)
		return true;
	if (cls == 7 && (ent == 0 || ent == 1))
		return true;
	if ((cls == 5 || cls == 6 || cls == 329 || cls == 264) && ent == 0x0101)
		return true;
	if (cls == 11 && ((ent >= 1 && ent <= 4) || (ent >= 0x0101 && ent <= 0x0104)))
		return true;
	if (cls == 263 && ent == 0x8001)
		return true;
	if ((cls == 262 || cls == 278) && ent >= 0x8001 && ent <= 0x8008)
		return true;
	if (cls == 277 && ((ent >= 0x8000 && ent <= 0x803f) || ent <= 7))
		return true;
	if (cls == 134 && ent == 1)
		return true;
	return false;
}

static void handle_omci_frame(const u8 *frame, u32 len, u32 slot)
{
	u16 tid = (frame[0] << 8) | frame[1];
	u8 type = frame[2];
	u8 dev = frame[3];
	u32 pdu_len = len - 4;
	u8 calc[4];
	bool mic_ok = false;

	if (len >= 48) {
		zx279133_pon_calc_omci_mic_var(probe_omci_key, frame, pdu_len,
					       0x01, calc);
		mic_ok = !memcmp(calc, frame + pdu_len, 4);
		if (mic_ok) mic_ok_cnt++; else mic_bad_cnt++;
	}
	pr_info("omci1: RX slot=%u len=%u tid=%04x type=%02x dev=%02x mic_calc=%*phN mic_rx=%*phN ok=%d\n",
		slot, len, tid, type, dev, 4, calc, 4, frame + pdu_len, mic_ok ? 1 : 0);
	print_hex_dump(KERN_INFO, "omci1: frame ", DUMP_PREFIX_OFFSET, 16, 1,
		       frame, len, false);

	if (mic_ok && dev == 0x0a && len == 48 && (type == 0x49 || type == 0x4f)) {
		u8 resp[44];
		bool is_get = (type == 0x49);
		static const u8 hwver14[14] = "V2.0";
		static const u8 swver14[14] = "V6.0.10P1N1";
		static const u8 loid24[24] = "0000000000000000";
		static const u8 equip20[20] = "G7615AV5";
		static const u8 opid4[4] = { 0x00, 'C', 'T', 'C' };
		u8 sn8[8] = { 'Z', 'T', 'E', 'G', 0x00, 0x00, 0x00, 0x00 };

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = is_get ? 0x29 : 0x2f;	/* Get response / MIB Reset response */
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);	/* echo managed entity identifier */
		if (!is_get) {
			resp[8] = 0x00;		/* MIB Reset result: success */
		} else {
			u16 amask = ((u16)frame[8] << 8) | frame[9];
			u16 mecls = ((u16)frame[4] << 8) | frame[5];
			u16 inst = ((u16)frame[6] << 8) | frame[7];
			u16 ret = 0, opt = 0, unexec = 0;
			bool exists = true;
			u8 *p = resp + 11;
			u8 *lim = resp + 40;
			int attr;

			for (attr = 1; attr <= 16; attr++) {
				u16 bit = (u16)(0x8000u >> (attr - 1));
				bool ok = true;

				if (!(amask & bit))
					continue;
				if (mecls == 0x0100 && inst == 0) {
					/* ONU-G: follow zte-pon-tools omci_mib.c defaults */
					if (attr == 1) resp_attr(&p, lim, "ZTEG", 4);
					else if (attr == 2) resp_attr(&p, lim, hwver14, sizeof(hwver14));
					else if (attr == 3) resp_attr(&p, lim, sn8, sizeof(sn8));
					else if (attr == 4) { u8 v = 2; resp_attr(&p, lim, &v, 1); }
					else if (attr >= 5 && attr <= 9) resp_attr(&p, lim, NULL, 1);
					else if (attr == 10) resp_attr(&p, lim, loid24, sizeof(loid24));
					else if (attr == 11) resp_attr(&p, lim, NULL, 12);
					else if (attr == 12) { u8 v = 0; resp_attr(&p, lim, &v, 1); }
					else if (attr == 13) { u8 v[2] = { 0x00, 0x03 }; resp_attr(&p, lim, v, 2); }
					else ok = false;
				} else if (mecls == 0x0007 && (inst == 0 || inst == 1)) {
					/* Software image: version(14), committed, active, valid */
					if (attr == 1) {
						resp_attr(&p, lim, swver14, sizeof(swver14));
					} else if (attr >= 2 && attr <= 4) {
						u8 v = (attr == 4) ? 1 : (inst == 0 ? 1 : 0);
						resp_attr(&p, lim, &v, 1);
					} else {
						ok = false;
					}
				} else if (mecls == 0x0101 && inst == 0) {
					/* ONU2-G defaults from stock MIB */
					if (attr == 1) resp_attr(&p, lim, equip20, sizeof(equip20));
					else if (attr == 2) { u8 v = 0xb4; resp_attr(&p, lim, &v, 1); }
					else if (attr == 3) { u8 v[2] = { 0x00, 0x01 }; resp_attr(&p, lim, v, 2); }
					else if (attr == 4) { u8 v = 1; resp_attr(&p, lim, &v, 1); }
					else if (attr == 5) { u8 v = 1; resp_attr(&p, lim, &v, 1); }
					else if (attr == 6) { u8 v[2] = { 0x00, 0x40 }; resp_attr(&p, lim, v, 2); }
					else if (attr == 7) { u8 v = 8; resp_attr(&p, lim, &v, 1); }
					else if (attr == 8) { u8 v = 1; resp_attr(&p, lim, &v, 1); }
					else if (attr == 9) { u8 v[2] = { 0x01, 0x00 }; resp_attr(&p, lim, v, 2); }
					else if (attr == 10) { u8 v[4] = { 0, 0, 0, 0 }; resp_attr(&p, lim, v, 4); }
					else if (attr == 11) { u8 v[2] = { 0x00, 0x7f }; resp_attr(&p, lim, v, 2); }
					else if (attr == 12) { u8 v = 5; resp_attr(&p, lim, &v, 1); }
					else if (attr == 13) { u8 v[2] = { 0x00, 0x33 }; resp_attr(&p, lim, v, 2); }
					else if (attr == 14) { u8 v[2] = { 0x00, 0x01 }; resp_attr(&p, lim, v, 2); }
					else ok = false;
				} else if (mecls == 0x000b && ((inst >= 1 && inst <= 4) || (inst >= 0x0101 && inst <= 0x0104))) {
						/* PPTP Ethernet UNI: stock defaults (expected/sensed=47, attr7=3, attr8=2000) */
						if (attr == 1 || attr == 2) { u8 v = 47; resp_attr(&p, lim, &v, 1); }
						else if (attr >= 3 && attr <= 6) { u8 v = 0; resp_attr(&p, lim, &v, 1); }
						else if (attr == 7) { u8 v = 3; resp_attr(&p, lim, &v, 1); }
						else if (attr == 8) { u8 v[2] = { 0x07, 0xd0 }; resp_attr(&p, lim, v, 2); }
						else ok = false;
					} else if (mecls == 0xfffa && inst == 0) {
					/* CTC LOID Auth ME 65530 */
					if (attr == 1) resp_attr(&p, lim, opid4, sizeof(opid4));
					else if (attr == 2) resp_attr(&p, lim, loid24, sizeof(loid24));
					else if (attr == 3) resp_attr(&p, lim, NULL, 12);
					else if (attr == 4) { u8 v = 0; resp_attr(&p, lim, &v, 1); }
					else ok = false;
					} else {
						const struct me_def *def = find_me_def(mecls);
						struct mib_ent *me = mib_find(mecls, inst);

						if (!def || (!me && !me_default_exists(mecls, inst))) {
							exists = false;
						} else {
							u8 dl = def->a[attr - 1].len;

							if (dl == 0 || dl > 32) {
								ok = false;
							} else {
								u8 tmp[32];

								memset(tmp, 0, dl);
								if (me && me->vlen[attr - 1] == dl) {
									memcpy(tmp, me->val[attr - 1], dl);
								} else if (mecls == 263 && attr == 13) {
									tmp[0] = 0xdc; tmp[1] = 0xd8;
								} else if (mecls == 263 && attr == 14) {
									tmp[0] = 0x04; tmp[1] = 0xe2;
								} else if (def->a[attr - 1].deflen >= 1) {
									tmp[0] = def->a[attr - 1].d0;
									if (def->a[attr - 1].deflen >= 2)
										tmp[1] = def->a[attr - 1].d1;
								}
								resp_attr(&p, lim, tmp, dl);
							}
						}
					}
				if (!exists)
					break;
				if (ok) ret |= bit; else opt |= bit;
			}

			if (!exists) {
				/* Same result as zte-pon-tools: class known but instance absent -> 0x05 */
				resp[8] = (mecls == 0x00f7) ? 0x05 : 0x04;
			} else {
				resp[8] = (opt || unexec) ? 0x09 : 0x00;
				resp[9] = (u8)(ret >> 8);
				resp[10] = (u8)(ret & 0xff);
				if (resp[8] == 0x09) {
					resp[36] = (u8)(opt >> 8);
					resp[37] = (u8)(opt & 0xff);
					resp[38] = (u8)(unexec >> 8);
					resp[39] = (u8)(unexec & 0xff);
				}
			}
		}
		resp[42] = 0x00;
		resp[43] = 0x28;		/* OMCI baseline trailer length 40 */
		pr_info("omci1: %s request tid=%04x me=%02x%02x/%02x%02x mask=%02x%02x -> resp %02x res=%02x ret=%02x%02x\n",
			is_get ? "Get" : "MIB Reset", tid, frame[4], frame[5], frame[6], frame[7],
			frame[8], frame[9], resp[2], resp[8], resp[9], resp[10]);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x4d) {
		/* MIB Upload request -> MIB Upload response (0x2d), 2-byte ME count at body[0..1] */
		u8 resp[44];
		u16 cnt = uploadcnt ? (u16)uploadcnt : (u16)UPLOAD_REC_COUNT;

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x2d;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[8] = (u8)(cnt >> 8);
		resp[9] = (u8)(cnt & 0xff);
		resp[43] = 0x28;
		pr_info("omci1: MIB Upload request tid=%04x -> resp 2d count=%u\n", tid, cnt);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x4e) {
		/* MIB Upload Next request -> response 0x2e: 32-byte body = cls(2)+ent(2)+mask(2)+vals */
		u8 resp[44];
		u16 seq = ((u16)frame[8] << 8) | frame[9];
		u16 cnt = uploadcnt ? (u16)uploadcnt : (u16)UPLOAD_REC_COUNT;
		u8 *body = resp + 8;

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x2e;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		if (seq < UPLOAD_REC_COUNT && seq < cnt) {
			const struct upload_rec *r = &upload_recs[seq];

			body[0] = (u8)(r->cls >> 8);
			body[1] = (u8)(r->cls & 0xff);
			body[2] = (u8)(r->ent >> 8);
			body[3] = (u8)(r->ent & 0xff);
			body[4] = (u8)(r->mask >> 8);
			body[5] = (u8)(r->mask & 0xff);
			memcpy(body + 6, r->vals, r->len);
			pr_info("omci1: MIB Upload Next seq=%u -> cls=%u ent=%04x mask=%04x len=%u\n",
				seq, r->cls, r->ent, r->mask, r->len);
		} else {
			pr_info("omci1: MIB Upload Next seq=%u -> terminator\n", seq);
		}
		resp[43] = 0x28;
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && (type == 0x44 || type == 0x46)) {
		u8 resp[44];
		u16 mcls = ((u16)frame[4] << 8) | frame[5];
		u16 minst = ((u16)frame[6] << 8) | frame[7];
		const struct me_def *mdef = find_me_def(mcls);

		if (type == 0x44 && mdef) {
			unsigned int a;

			mib_alloc(mcls, minst);
			for (a = 1; a <= 16; a++) {
				const struct attr_def *ad = &mdef->a[a - 1];

				if (ad->len > 0 && ad->len <= 32 && ad->ckind &&
				    (u32)ad->coff + ad->len <= 32)
					mib_store(mcls, minst, (u8)a, frame + 8 + ad->coff, ad->len);
			}
		} else if (type == 0x46) {
			mib_del(mcls, minst);
		}
		if (mcls == 262 || mcls == 268)
			mib_apply_hw();

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = (type == 0x44) ? 0x24 : 0x26;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[8] = 0x00;
		resp[43] = 0x28;
		pr_info("omci1: %s request tid=%04x me=%02x%02x/%02x%02x mask=%02x%02x -> resp %02x res=00\n",
			type == 0x44 ? "Create" : "Delete", tid, frame[4], frame[5], frame[6], frame[7],
			frame[8], frame[9], resp[2]);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x48) {
		/* Set request -> Set response (0x28), result=0 */
		u8 resp[44];
		u16 mcls = ((u16)frame[4] << 8) | frame[5];
		u16 minst = ((u16)frame[6] << 8) | frame[7];
		u16 amask = ((u16)frame[8] << 8) | frame[9];
		const struct me_def *mdef = find_me_def(mcls);

		if (mdef) {
			const u8 *q = frame + 10;
			u32 rem = 30;
			unsigned int a;

			for (a = 1; a <= 16; a++) {
				u8 alen;

				if (!(amask & (u16)(0x8000u >> (a - 1))))
					continue;
				alen = mdef->a[a - 1].len;
				if (alen == 0) continue;
				if (alen > rem) break;
				mib_store(mcls, minst, (u8)a, q, alen);
				q += alen;
				rem -= alen;
			}
			if (mcls == 262 || mcls == 268)
				mib_apply_hw();
		}

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x28;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[8] = 0x00;
		resp[43] = 0x28;
		pr_info("omci1: Set request tid=%04x me=%02x%02x/%02x%02x mask=%02x%02x -> resp 28 res=00\n",
			tid, frame[4], frame[5], frame[6], frame[7], frame[8], frame[9]);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x52) {
		/* Test request -> Test response (0x32), result=0 */
		u8 resp[44];

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x32;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[8] = 0x00;
		resp[43] = 0x28;
		pr_info("omci1: Test request tid=%04x me=%02x%02x/%02x%02x -> resp 32 res=00\n",
			tid, frame[4], frame[5], frame[6], frame[7]);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x4b) {
		/* Get All Alarms -> response 0x2b, body = 2-byte alarm count (0) */
		u8 resp[44];

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x2b;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[43] = 0x28;
		pr_info("omci1: Get All Alarms tid=%04x me=%02x%02x/%02x%02x -> resp 2b alarms=0\n",
			tid, frame[4], frame[5], frame[6], frame[7]);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48 && type == 0x4c) {
		/* Get All Alarms Next -> response 0x2c, 32 zero body bytes */
		u8 resp[44];

		memset(resp, 0, sizeof(resp));
		resp[0] = frame[0];
		resp[1] = frame[1];
		resp[2] = 0x2c;
		resp[3] = 0x0a;
		memcpy(resp + 4, frame + 4, 4);
		resp[43] = 0x28;
		pr_info("omci1: Get All Alarms Next tid=%04x -> resp 2c zeros\n", tid);
		send_omci_pdu(resp);
	} else if (mic_ok && dev == 0x0a && len == 48) {
		pr_info("omci1: unhandled OMCI type=%02x tid=%04x payload=%*phN\n",
			type, tid, 16, frame + 4);
	} else if (dev == 0x0b) {
		pr_info("omci1: extended OMCI type=%02x tid=%04x len=%u\n",
			type, tid, len);
	}
}

/* q15 (OMCI) frames arrive from eth NAPI via this callback */
struct omci_rx_node {
	struct omci_rx_node *next;
	u32 len;
	u8 data[];
};
static struct omci_rx_node *omci_rx_head, *omci_rx_tail;
static DEFINE_SPINLOCK(omci_rx_lock);
static int cb_rx_cnt;

static void omci_rx_work_fn(struct work_struct *w)
{
	while (1) {
		struct omci_rx_node *n;
		unsigned long flags;

		spin_lock_irqsave(&omci_rx_lock, flags);
		n = omci_rx_head;
		if (n) {
			omci_rx_head = n->next;
			if (!omci_rx_head)
				omci_rx_tail = NULL;
		}
		spin_unlock_irqrestore(&omci_rx_lock, flags);
		if (!n)
			break;
		handle_omci_frame(n->data, n->len, 15);
		kfree(n);
	}
}
static DECLARE_WORK(omci_rx_work, omci_rx_work_fn);

static void omci1_pon_rx_cb(const void *data, u32 len, u32 w0, u32 w1, u32 w3)
{
	const u8 *p = data;
	struct omci_rx_node *n;
	unsigned long flags;

	if (len < 4 || len > 0x7e0)
		return;
	if (p[3] != 0x0a && p[3] != 0x0b)
		return;
	n = kmalloc(sizeof(*n) + len, GFP_ATOMIC);
	if (!n)
		return;
	n->next = NULL;
	n->len = len;
	memcpy(n->data, p, len);
	spin_lock_irqsave(&omci_rx_lock, flags);
	if (omci_rx_tail)
		omci_rx_tail->next = n;
	else
		omci_rx_head = n;
	omci_rx_tail = n;
	cb_rx_cnt++;
	spin_unlock_irqrestore(&omci_rx_lock, flags);
	schedule_work(&omci_rx_work);
}

static void omci_scan(bool prefill)
{
	struct rx_desc *base = (struct rx_desc *)((char *)rx_ring + Q15_OFF);
	int i, changed = 0;
	u32 pending;

	inval_ring_all();

	if (prefill) {
		int valid = 0, nonzero = 0;

		for (i = 0; i < RX_DESC_PER_Q; i++) {
			struct rx_desc *d = &base[i];
			seen_w2[i] = d->w2;
			if (d->w2 & 2) valid++;
			if (d->w0 || d->w1 || d->w2 || d->w3) nonzero++;
		}
		pr_info("omci1: prefill q15 valid=%d nonzero=%d sample=%08x/%08x/%08x/%08x\n",
			valid, nonzero, base[0].w0, base[0].w1, base[0].w2, base[0].w3);
		inval_range(tx0_ring, 0x8000);
		{
			int own = 0, j;

			for (j = 0; j < TX0_DESC_PER_Q; j++)
				if (((u32 *)tx0_ring)[j * 8] & 0x8000)
					own++;
			pr_info("omci1: tx0 own=%d\n", own);
			for (j = 0; j < 16; j++) {
				u32 *q = (u32 *)tx0_ring + j * 8;
				pr_info("omci1: txslot[%d] %08x %08x %08x %08x | %08x %08x %08x %08x\n",
					j, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
			}
		}
		for (i = 0; i < 8; i++)
			pr_info("omci1: tx0[%d] %08x %08x %08x %08x\n", i,
				((u32 *)tx0_ring)[i*4], ((u32 *)tx0_ring)[i*4+1],
				((u32 *)tx0_ring)[i*4+2], ((u32 *)tx0_ring)[i*4+3]);
		return;
	}

	for (i = 0; i < RX_DESC_PER_Q; i++) {
		struct rx_desc *d = &base[i];
		u32 w2 = d->w2;
		u32 w0, w1, w3, bp, len, flag, idx;
		void *payload;
		u32 hdr_len;
		u8 dev;

		if (w2 == seen_w2[i])
			continue;
		seen_w2[i] = w2;
		changed++;
		if (!(w2 & 2)) {
			pr_info("omci1: q15[%u] invalid-change w2=%08x\n", i, w2);
			continue;
		}
		w0 = d->w0; w1 = d->w1; w3 = d->w3;
		bp = (w2 >> 2) & 0xffff;
		len = w2 >> 18;
		flag = (w3 >> 30) & 1;
		idx = bp + (flag ? 0x3000 : 0);
		pr_info("omci1: q15[%u] change w0=%08x w1=%08x w2=%08x w3=%08x bp=%u len=%u flag=%u idx=%u\n",
			i, w0, w1, w2, w3, bp, len, flag, idx);
		if (!len || len > 0x7e0 || idx >= 0xc000)
			continue;
		payload = (char *)pool + ((phys_addr_t)idx << 11) + 0x10;
		inval_range(payload, len);
		hdr_len = len;
		if (hdr_len > sizeof(u8)*64) hdr_len = 64;
		dev = ((u8 *)payload)[3];
		pr_info("omci1: q15[%u] payload hdr=%*phN dev=%02x\n", i,
			(int)(hdr_len < 24 ? hdr_len : 24), (u8 *)payload, dev);
		if (dev == 0x0a || dev == 0x0b) {
			u8 *copy = kmalloc(len, GFP_ATOMIC);
			if (copy) {
				memcpy(copy, payload, len);
				rx_cnt++;
				handle_omci_frame(copy, len, i);
				kfree(copy);
			}
		}
	}
	if (changed) {
		pending = readl(pp + 0x18100 + 7 * 4) >> 16;
		pr_info("omci1: scan changed=%d q15_status_hi=%u rx=%d tx=%d mic_ok=%d mic_bad=%d\n",
			changed, pending, rx_cnt, tx_cnt, mic_ok_cnt, mic_bad_cnt);
	}
}

static void omci_work_fn(struct work_struct *w)
{
	if (!READ_ONCE(running))
		return;
	omci_scan(false);
	if (READ_ONCE(running))
		schedule_delayed_work(&omci_work, msecs_to_jiffies(poll_ms));
}

static int __init omci1_init(void)
{
	u32 v;

	if (omcikey) {
		if (omci1_parse_key(omcikey)) {
			pr_err("omci1: bad omcikey param (need 32 hex chars)\n");
			return -EINVAL;
		}
		pr_info("omci1: using runtime omcikey %*phN\n", 16, probe_omci_key);
	}
	pp = ioremap(PP_PHYS, 0x20000);
	if (!pp)
		return -ENOMEM;
	rx_ring_phys = readl(pp + 0xf0);
	pool_phys = readl(pp + 0xf4);
	tx0_phys = readl(pp + 0x18050);
	pr_info("omci1: init pp=%px rxring=%pad pool=%pad tx0=%pad kick=%08x qstat=%08x fe=%08x\n",
		pp, &rx_ring_phys, &pool_phys, &tx0_phys,
		readl(pp + 0x18054), readl(pp + 0x181fc), readl(pp + 0x10080));
	if (!rx_ring_phys || !pool_phys || !tx0_phys) {
		iounmap(pp);
		return -ENODEV;
	}
	rx_ring = memremap(rx_ring_phys, 0x100000, MEMREMAP_WC);
	pool = memremap(pool_phys, 0x1800000, MEMREMAP_WB);
	tx0_ring = memremap(tx0_phys, 0x8000, MEMREMAP_WC);
	if (!rx_ring || !pool || !tx0_ring) {
		pr_err("omci1: memremap failed %px %px %px\n", rx_ring, pool, tx0_ring);
		return -ENOMEM;
	}
	v = readl(pp + 0x18050);
	pr_info("omci1: tx0 reg reread=%pad\n", &tx0_phys);
	pr_info("omci1: tx0 state done=%08x/%08x qcfg=%08x,%08x,%08x,%08x,%08x ring=%08x\n",
		readl(pp + 0x18058), readl(pp + 0x1805c), readl(pp + 0x18028),
		readl(pp + 0x1802c), readl(pp + 0x18030), readl(pp + 0x18034),
		readl(pp + 0x1803c), readl(pp + 0x18050));
	pr_info("omci1: regs 18340=%08x 18394=%08x 18054=%08x 18064=%08x 18058=%08x 18068=%08x 1805c=%08x 1806c=%08x\n",
		readl(pp + 0x18340), readl(pp + 0x18394), readl(pp + 0x18054), readl(pp + 0x18064),
		readl(pp + 0x18058), readl(pp + 0x18068), readl(pp + 0x1805c), readl(pp + 0x1806c));
	pr_info("omci1: regs2 4048=%08x 404c=%08x c004=%08x c060=%08x 2d8=%08x 18000=%08x intr=%08x/%08x\n",
		readl(pp + 0x4048), readl(pp + 0x404c), readl(pp + 0xc004), readl(pp + 0xc060),
		readl(pp + 0x2d8), readl(pp + 0x18000), readl(pp + 0x100), readl(pp + 0x104));
	saved4048 = readl(pp + 0x4048);
	saved404c = readl(pp + 0x404c);
	if (setcla) {
		u32 o4 = readl(pp + 0x4048), o4c = readl(pp + 0x404c);

		writel(0x00003812, pp + 0x4048);
		writel(4, pp + 0x404c);
		pr_info("omci1: setcla 4048 %08x->%08x 404c %08x->%08x\n",
			o4, readl(pp + 0x4048), o4c, readl(pp + 0x404c));
	}
	if (fixregs & 1) {
		writel(0x00111f11, pp + 0x18340);
		writel(0x01060103, pp + 0x18394);
		pr_info("omci1: fixregs wrote 18340/18394 -> %08x/%08x\n", readl(pp + 0x18340), readl(pp + 0x18394));
	}
	if (fixregs & 2) {
		writel(0x00200020, pp + 0x1803c);
		pr_info("omci1: fixregs wrote 1803c -> %08x\n", readl(pp + 0x1803c));
	}
	if (prod_start >= 0)
		tx0_prod = (u32)prod_start;
	else
		tx0_prod = readl(pp + 0x1805c) & (TX0_DESC_PER_Q - 1);
	pr_info("omci1: tx0_prod init=%u fixregs=%u mode=%u clearerr=%u forcekick=%u testmode=%u\n",
		tx0_prod, fixregs, mode, clearerr, forcekick, testmode);
	pr_info("omci1: cb mode, register omci rx hook ret=%d\n",
		zx279131_pon_register_omci_rx(omci1_pon_rx_cb));
	if (mode == 8 || mode == 9) {
		int iret = idm_init();

		pr_info("omci1: idm_init ret=%d\n", iret);
	}
	if (testmode) {
		u8 dummy[44];

		memset(dummy, 0, sizeof(dummy));
		dummy[0] = 0x61; dummy[1] = 0x99; dummy[2] = 0x09; dummy[3] = 0x0a;
		pr_info("omci1: testmode send one dummy response\n");
		send_omci_pdu(dummy);
	}
	{
		int ret = zx279131_pon_register_tx(omci1_tx_data);

		pr_info("omci1: register tx cb ret=%d\n", ret);
	}
	running = 1;
	pr_info("omci1: loaded poll_ms=%u txpad=%u datagem=%u\n",
		poll_ms, txpad, datagem);
	return 0;
}

static void __exit omci1_exit(void)
{
	running = 0;
	zx279131_pon_register_omci_rx(NULL);
	zx279131_pon_register_tx(NULL);
	cancel_work_sync(&omci_rx_work);
	pr_info("omci1: cb_rx_total=%d\n", cb_rx_cnt);
	pr_info("omci1: unloaded rx=%d tx=%d mic_ok=%d mic_bad=%d\n",
		rx_cnt, tx_cnt, mic_ok_cnt, mic_bad_cnt);
	if (nppt) {
		if (idm_ready) {
			writel(0, nppt + 0x28080);
			writel(idm_old_ctrl, nppt + 0x28000);
			dsb_sy();
		}
		iounmap(nppt);
		nppt = NULL;
	}
	if (idm_mem) {
		free_pages((unsigned long)idm_mem, idm_order);
		idm_mem = NULL;
	}
	if (tx0_ring) memunmap(tx0_ring);
	if (pool) memunmap(pool);
	if (rx_ring) memunmap(rx_ring);
	if (pp) iounmap(pp);
}

module_init(omci1_init);
module_exit(omci1_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OMCI q15 scanner + TX queue0 probe for ZX279131");
