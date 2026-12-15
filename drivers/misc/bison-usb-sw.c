// SPDX-License-Identifier: GPL-2.0
/*
 * need this to force device to enable usb gadget
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/kernel.h>
#include <linux/sysfs.h>

#define FORCE_IDDIG	BIT(9)
#define RG_IDDIG	BIT(1)

static bool force_vbus;
static void bison_dump_now(const char *tag);
static bool force_applied;
static u32 saved_dtm1, saved_acr6;
static DEFINE_MUTEX(force_lock);

static void bison_apply_force(bool on);

static int force_vbus_set(const char *val, const struct kernel_param *kp)
{
	bool v;
	int ret = kstrtobool(val, &v);

	if (ret)
		return ret;
	force_vbus = v;
	bison_apply_force(v);	/* no-op until the late init has run */
	return 0;
}

static const struct kernel_param_ops force_vbus_ops = {
	.set = force_vbus_set,
	.get = param_get_bool,
};
/* bison_usb_sw.force_vbus=1 ; runtime: echo 0/1 > /sys/module/bison_usb_sw/parameters/force_vbus */
module_param_cb(force_vbus, &force_vbus_ops, &force_vbus, 0644);

/*
 * echo 0 > .../parameters/iddig  -> force PHY IDDIG low (host)
 * echo 1 > .../parameters/iddig  -> force PHY IDDIG high (device)
 * echo -1 > .../parameters/iddig -> release (PHY uses its own ID input)
 */
static int iddig = -1;

static int iddig_set(const char *val, const struct kernel_param *kp)
{
	void __iomem *p;
	int v, ret = kstrtoint(val, 0, &v);
	u32 r;

	if (ret)
		return ret;
	p = ioremap(0x11f40000, 0x1000);
	if (!p)
		return -ENOMEM;
	r = readl(p + 0x300 + 0x6c);
	if (v < 0) {
		r &= ~(FORCE_IDDIG | RG_IDDIG);
	} else {
		r |= FORCE_IDDIG;
		if (v)
			r |= RG_IDDIG;
		else
			r &= ~RG_IDDIG;
	}
	writel(r, p + 0x300 + 0x6c);
	pr_info("bison-usb-sw: iddig=%d dtm1=%08x\n", v, readl(p + 0x300 + 0x6c));
	iounmap(p);
	iddig = v;
	return 0;
}
static const struct kernel_param_ops iddig_ops = {
	.set = iddig_set,
	.get = param_get_int,
};
module_param_cb(iddig, &iddig_ops, &iddig, 0644);

/* echo 1 > /sys/module/bison_usb_sw/parameters/dump  -> one register dump into dmesg */
static int dump_set(const char *val, const struct kernel_param *kp)
{
	bison_dump_now("manual");
	return 0;
}
static int dump_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "0\n");
}
static const struct kernel_param_ops dump_ops = {
	.set = dump_set,
	.get = dump_get,
};
module_param_cb(dump, &dump_ops, NULL, 0644);

#define GPIO_BASE	0x10005000
#define GPIO_SIZE	0x1000
#define MODE(p)		(0x300 + 0x10 * ((p) / 8))
#define DIR(p)		(0x000 + 0x10 * ((p) / 32))
#define DOUT(p)		(0x100 + 0x10 * ((p) / 32))
#define SET		4
#define CLR		8
#define U2COM		0x300
#define FORCE_VBUSVALID	BIT(13)
#define FORCE_SESSEND	BIT(12)
#define FORCE_AVALID	BIT(10)
#define RG_VBUSVALID	BIT(5)
#define RG_SESSEND	BIT(4)
#define RG_AVALID	BIT(2)
#define BC11_SW_EN	BIT(23)	/* USBPHYACR6 (0x18) */


static int sel = 1;	/* pin 177 */
static int c1  = 1;	/* pin 18  */
static int c2  = 0;	/* pin 17  */

static void gpio_cfg(void __iomem *g, unsigned int p, int v);
static void bison_apply_pins(void);

/* runtime: echo N > /sys/module/bison_usb_sw/parameters/{sel,c1,c2}; 2 = input/hi-z (c1,c2 only) */
static int pin_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (!ret)
		bison_apply_pins();
	return ret;
}

static const struct kernel_param_ops pin_ops = {
	.set = pin_set,
	.get = param_get_int,
};
module_param_cb(sel, &pin_ops, &sel, 0644);
module_param_cb(c1, &pin_ops, &c1, 0644);
module_param_cb(c2, &pin_ops, &c2, 0644);

static void gpio_cfg(void __iomem *g, unsigned int p, int v)
{
	u32 sh = (p % 8) * 4;

	writel(readl(g + MODE(p)) & ~(0xfu << sh), g + MODE(p)); /* GPIO */
	if (v == 2) {
		writel(BIT(p % 32), g + DIR(p) + CLR);		/* input */
		return;
	}
	writel(BIT(p % 32), g + DIR(p) + SET);			/* output */
	writel(BIT(p % 32), g + DOUT(p) + (v ? SET : CLR));
}

static void bison_apply_pins(void)
{
	void __iomem *g = ioremap(GPIO_BASE, GPIO_SIZE);

	if (!g)
		return;
	gpio_cfg(g, 177, sel);
	gpio_cfg(g, 18, c1);
	gpio_cfg(g, 17, c2);
	pr_info("bison-usb-sw: pins now sel=%d c1=%d c2=%d\n", sel, c1, c2);
	iounmap(g);
}

static int __init bison_usb_sw_init(void)
{
	void __iomem *g = ioremap(GPIO_BASE, GPIO_SIZE);

	if (!g)
		return -ENOMEM;

	gpio_cfg(g, 177, sel);
	gpio_cfg(g, 18, c1);
	gpio_cfg(g, 17, c2);

	pr_info("bison-usb-sw: sel=%d c1=%d c2=%d | dir5=%08x dout5=%08x dir0=%08x dout0=%08x\n",
		sel, c1, c2, readl(g + DIR(177)), readl(g + DOUT(177)),
		readl(g + DIR(18)), readl(g + DOUT(18)));
	iounmap(g);
	return 0;
}
early_initcall(bison_usb_sw_init);

static bool bison_ready;	/* set once the delayed init ran */

/* Force (or release) the U2PHY VBUS-valid override. Safe to call anytime. */
static void bison_apply_force(bool on)
{
	void __iomem *p;
	u32 v;

	if (!bison_ready)
		return;

	p = ioremap(0x11f40000, 0x1000);
	if (!p)
		return;

	mutex_lock(&force_lock);
	if (on && !force_applied) {
		saved_dtm1 = readl(p + U2COM + 0x6c);
		saved_acr6 = readl(p + U2COM + 0x18);
		v = saved_dtm1 | FORCE_VBUSVALID | FORCE_AVALID | FORCE_SESSEND |
		    RG_VBUSVALID | RG_AVALID;
		v &= ~RG_SESSEND;
		writel(v, p + U2COM + 0x6c);
		writel(saved_acr6 & ~BC11_SW_EN, p + U2COM + 0x18);
		force_applied = true;
		pr_info("bison-usb-sw: vbus force ON (dtm1 %08x -> %08x)\n",
			saved_dtm1, v);
	} else if (!on && force_applied) {
		/* give the PHY back to the controller / TCPC */
		v = readl(p + U2COM + 0x6c);
		v &= ~(FORCE_VBUSVALID | FORCE_AVALID | FORCE_SESSEND |
		       RG_VBUSVALID | RG_AVALID | RG_SESSEND);
		v |= saved_dtm1 & (FORCE_VBUSVALID | FORCE_AVALID | FORCE_SESSEND |
				   RG_VBUSVALID | RG_AVALID | RG_SESSEND);
		writel(v, p + U2COM + 0x6c);	/* leave IDDIG bits alone */
		writel(saved_acr6, p + U2COM + 0x18);
		force_applied = false;
		pr_info("bison-usb-sw: vbus force OFF (dtm1 restored to %08x)\n",
			saved_dtm1);
	}
	mutex_unlock(&force_lock);
	iounmap(p);
}

static void bison_dump_now(const char *tag)
{
	void __iomem *p = ioremap(0x11f40000, 0x1000);
	void __iomem *i = ioremap(0x11203e00, 0x100);

	if (p && i) {
		pr_info("bison-usb-dump[%s]: U2COM ACR0=%08x ACR1=%08x ACR5=%08x ACR6=%08x ACR4=%08x DTM0=%08x DTM1=%08x\n",
			tag, readl(p + U2COM + 0x00), readl(p + U2COM + 0x04),
			readl(p + U2COM + 0x14), readl(p + U2COM + 0x18),
			readl(p + U2COM + 0x20), readl(p + U2COM + 0x68),
			readl(p + U2COM + 0x6c));
		pr_info("bison-usb-dump[%s]: IPPC CTRL0=%08x PDN(h/d)=%08x/%08x STS1=%08x STS2=%08x U3_0P=%08x U2_0P=%08x\n",
			tag, readl(i + 0x00), readl(i + 0x04), readl(i + 0x08),
			readl(i + 0x10), readl(i + 0x14), readl(i + 0x30), readl(i + 0x50));
	}
	if (p) iounmap(p);
	if (i) iounmap(i);
}

static void bison_dump_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(bison_dump_work, bison_dump_fn);

static void bison_dump_fn(struct work_struct *w)
{
	bison_ready = true;
	bison_apply_force(force_vbus);
	bison_dump_now("boot");
}

static int __init bison_usb_dump(void)
{
	schedule_delayed_work(&bison_dump_work, 10 * HZ);
	return 0;
}
late_initcall_sync(bison_usb_dump);
