 /* Watchdog driver for the SC9001
  *
  * Copyright (C) 2015 Spreadtrum
  *
  * based on sa1100_wdt.c and whale arch reset implementation.
  *
  * This software is licensed under the terms of the GNU General Public
  * License version 2, as published by the Free Software Foundation, and
  * may be copied, distributed, and modified under those terms.
  *
  * This program is distributed in the hope that it will be useful,
  * but WITHOUT ANY WARRANTY; without even the implied warranty of
  * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  * GNU General Public License for more details.
  *
  */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/watchdog.h>
#include <linux/init.h>
#include <linux/uaccess.h>
#include <linux/timex.h>
#include <linux/syscore_ops.h>
#include <linux/kthread.h>
#include <linux/interrupt.h>
#include <linux/sysrq.h>
#include <linux/delay.h>
#include <linux/irq.h>
#include <linux/io.h>
#include <asm/cacheflush.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/proc_fs.h>
#include <linux/mfd/syscon/sprd-glb.h>
#include <linux/mfd/syscon.h>
#include <linux/mfd/sprd/pmic_glb_reg.h>
#include <linux/regmap.h>
#include <linux/clk.h>

#define WDT_LOAD_LOW		0x00
#define WDT_LOAD_HIGH		0x04
#define WDT_CTRL		0x08
#define WDT_INT_CLR		0x0C
#define WDT_INT_RAW		0x10
#define WDT_INT_MSK		0x14
#define WDT_CNT_LOW		0x18
#define WDT_CNT_HIGH		0x1C
#define WDT_LOCK		0x20
#define WDT_IRQ_LOAD_LOW	0x2c
#define WDT_IRQ_LOAD_HIGH	0x30

#define WDT_ANA_RST_STATUS	ANA_REG_GLB_POR_RST_MONITOR
#define WDT_ANA_AGEN		ANA_REG_GLB_ARM_MODULE_EN
#define WDT_ANA_RTC_CLK_EN	ANA_REG_GLB_RTC_CLK_EN
#define WDT_AGEN_WDG_EN		BIT_ANA_WDG_EN
#define WDT_AGEN_RTC_WDG_EN	BIT_RTC_WDG_EN

#ifndef BIT_AON_APB_APCPU_WDG_EB
#define BIT_AON_APB_APCPU_WDG_EB	BIT_AON_APB_AP_WDG_EB
#endif
#ifndef BIT_AON_APB_APCPU_WDG_RTC_EB
#define BIT_AON_APB_APCPU_WDG_RTC_EB	BIT_AON_APB_AP_WDG_RTC_EB
#endif

#define WDT_CLK			32768
#define WDT_UNLOCK_KEY		0xE551
#define WDT_INT_EN_BIT		BIT(0)
#define WDT_CNT_EN_BIT		BIT(1)
#define WDT_NEW_VER_EN		BIT(2)
#define WDT_RST_EN_BIT		BIT(3)
#define WDT_LD_BUSY_BIT		BIT(4)
#define WDT_INT_CLEAR_BIT	BIT(0)

#define WDT_LOAD_TIMEOUT_NUM	(10000)
#define HWRST_STATUS_NORMAL2	(0x00f0)


struct sprd_wdt_data {
	void (*wdt_enable)(void);
	void (*wdt_kick)(void);
	void (*wdt_start)(void);
	void (*wdt_stop)(void);
};

struct sprd_wdt {
	void __iomem *reg;
	unsigned int pmic_reg;
	unsigned int irq;
	bool wdt_enabled;
	bool userspace;
	struct watchdog_device wdd;
	struct task_struct *feed_task;
	struct regmap *wdt_gpr;
	struct regmap *pmic_wdt_gpr;
	struct dentry *debugfs;
	const struct sprd_wdt_data *wdt_ops;
	struct clk *enable;
	struct clk *rtc_enable;
};

static struct sprd_wdt sprd_wdt;
static DEFINE_MUTEX(sprd_wdt_lock);

int wdt_flag = 0;

int irq_timeout = 9;
int reset_timeout = 12;
static int pmic_timeout = 15;
static int feed_period = 3;
static unsigned long enabled = 1;
module_param(irq_timeout, int, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(irq_timeout,
		 "SPRD Watchdog IRQ timeout in seconds (default 9s)");
module_param(reset_timeout, int, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(reset_timeout,
		 "SPRD Watchdog reset timeout in seconds (default 10s)");
MODULE_PARM_DESC(feed_period, "Watchdog feed period in seconds (default 3s)");
module_param(pmic_timeout, int, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(pmic_timeout, "Chip Watchdog margin in seconds (default 15s)");

#if 0
extern int in_calibration(void);
#endif

void sysdump_enable_watchdog(int on);

static irqreturn_t sprd_wdt_isr(int irq, void *dev_id)
{
	pr_info("watchdog timeout interrupt happen\n");

	writel_relaxed(WDT_INT_CLEAR_BIT, sprd_wdt.reg + WDT_INT_CLR);
	handle_sysrq('m');
	handle_sysrq('w');
	pr_info("Current PID %d is %s\n", task_pid_nr(current), current->comm);
	panic("watchdog timeout interrupt happen\n");
	return IRQ_HANDLED;
}

static void ap_wdt_load_value(unsigned int rst_value, unsigned int irq_value)
{
	unsigned int cnt = 0;

	writel_relaxed((uint16_t) (((rst_value) >> 16) & 0xffff),
		       sprd_wdt.reg + WDT_LOAD_HIGH);
	writel_relaxed((uint16_t) ((rst_value) & 0xffff),
		       sprd_wdt.reg + WDT_LOAD_LOW);

	writel_relaxed((uint16_t) (((irq_value) >> 16) & 0xffff),
		       sprd_wdt.reg + WDT_IRQ_LOAD_HIGH);
	writel_relaxed((uint16_t) ((irq_value) & 0xffff),
		       sprd_wdt.reg + WDT_IRQ_LOAD_LOW);

	while ((readl_relaxed(sprd_wdt.reg + WDT_INT_RAW) & WDT_LD_BUSY_BIT)
	       && (cnt < WDT_LOAD_TIMEOUT_NUM))
		cnt++;
}

#define SPRD_WDT_MIN_TIMEOUT	3
#define SPRD_WDT_MAX_TIMEOUT	(U32_MAX / WDT_CLK - 1)

static unsigned int sprd_wdt_timeout(void)
{
	if (sprd_wdt.userspace)
		return sprd_wdt.wdd.timeout;

	return clamp_t(int, READ_ONCE(reset_timeout), SPRD_WDT_MIN_TIMEOUT,
		       SPRD_WDT_MAX_TIMEOUT);
}

static unsigned int sprd_wdt_irq_margin(unsigned int timeout)
{
	s64 margin = (s64)READ_ONCE(reset_timeout) - READ_ONCE(irq_timeout);

	return clamp_t(s64, margin, 1, timeout - 1);
}

static unsigned int sprd_wdt_pmic_timeout(void)
{
	return clamp_t(int, READ_ONCE(pmic_timeout), sprd_wdt_timeout() + 1,
		       SPRD_WDT_MAX_TIMEOUT + 1);
}

static void ap_wdt_start(void)
{
	unsigned int timeout = sprd_wdt_timeout();
	u32 val;

	ap_wdt_load_value(timeout * WDT_CLK,
			  sprd_wdt_irq_margin(timeout) * WDT_CLK);

	val = readl_relaxed(sprd_wdt.reg + WDT_CTRL);
	val |= WDT_CNT_EN_BIT | WDT_INT_EN_BIT | WDT_RST_EN_BIT;
	writel_relaxed(val, sprd_wdt.reg + WDT_CTRL);
}

static void ap_wdt_stop(void)
{
	u32 val = 0;

	val = readl_relaxed(sprd_wdt.reg + WDT_CTRL);
	val &= ~(WDT_CNT_EN_BIT | WDT_RST_EN_BIT | WDT_INT_EN_BIT);
	writel_relaxed(val, sprd_wdt.reg + WDT_CTRL);
}

static void ap_wdt_kick(void)
{
	unsigned int timeout = sprd_wdt_timeout();

	ap_wdt_load_value(timeout * WDT_CLK,
			  sprd_wdt_irq_margin(timeout) * WDT_CLK);
}

static void ap_wdt_enable(void)
{
	int val;

	if (!sprd_wdt.enable || !sprd_wdt.rtc_enable) {
		regmap_update_bits(sprd_wdt.wdt_gpr, REG_AON_APB_APB_EB1,
					BIT_AON_APB_APCPU_WDG_EB,
					BIT_AON_APB_APCPU_WDG_EB);
		regmap_update_bits(sprd_wdt.wdt_gpr, REG_AON_APB_APB_RTC_EB,
					BIT_AON_APB_APCPU_WDG_RTC_EB,
					BIT_AON_APB_APCPU_WDG_RTC_EB);
	}
	writel_relaxed(WDT_UNLOCK_KEY, sprd_wdt.reg + WDT_LOCK);
	val = readl_relaxed(sprd_wdt.reg + WDT_CTRL);
	val |= WDT_NEW_VER_EN;
	writel_relaxed(val, sprd_wdt.reg + WDT_CTRL);
}

static void pmic_load_timer_value(unsigned int value)
{
	regmap_write(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_LOAD_HIGH,
		     (uint16_t) (((value) >> 16) & 0xffff));
	regmap_write(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_LOAD_LOW,
		     (uint16_t) ((value) & 0xffff));
}

static void pmic_wdt_enable(void)
{
	regmap_update_bits(sprd_wdt.pmic_wdt_gpr, WDT_ANA_AGEN, WDT_AGEN_WDG_EN,
			   WDT_AGEN_WDG_EN);

	regmap_update_bits(sprd_wdt.pmic_wdt_gpr, WDT_ANA_RTC_CLK_EN,
			   WDT_AGEN_RTC_WDG_EN, WDT_AGEN_RTC_WDG_EN);
	regmap_write(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_LOCK,
		     WDT_UNLOCK_KEY);
	regmap_update_bits(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_CTRL,
			   WDT_NEW_VER_EN, WDT_NEW_VER_EN);
}

static void pmic_wdt_stop(void)
{
	int msk = WDT_CNT_EN_BIT | WDT_RST_EN_BIT;

	regmap_update_bits(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_CTRL,
			   msk, 0);
}

static void pmic_wdt_start(void)
{
	int val = WDT_CNT_EN_BIT | WDT_RST_EN_BIT;

	pmic_load_timer_value(sprd_wdt_pmic_timeout() * WDT_CLK);
	regmap_update_bits(sprd_wdt.pmic_wdt_gpr, sprd_wdt.pmic_reg + WDT_CTRL,
			   val, val);
}

static void pmic_wdt_kick(void)
{
	pmic_load_timer_value(sprd_wdt_pmic_timeout() * WDT_CLK);
}

static void sprd_wdt_start_v1(void)
{
	pmic_wdt_start();
	ap_wdt_start();
}

static void sprd_wdt_stop_v1(void)
{
	ap_wdt_stop();
	pmic_wdt_stop();
}

static void sprd_wdt_kick_v1(void)
{
	pmic_wdt_kick();
	ap_wdt_kick();
}

static void sprd_wdt_enable_v1(void)
{
	pmic_wdt_enable();
	ap_wdt_enable();
}

static void sprd_wdt_start_v2(void)
{
	ap_wdt_start();
}

static void sprd_wdt_stop_v2(void)
{
	ap_wdt_stop();
}

static void sprd_wdt_kick_v2(void)
{
	ap_wdt_kick();
}

static void sprd_wdt_enable_v2(void)
{
	ap_wdt_enable();
}

static const struct sprd_wdt_data sprd_wdt_data_v1 = {
	.wdt_enable = sprd_wdt_enable_v1,
	.wdt_kick = sprd_wdt_kick_v1,
	.wdt_start = sprd_wdt_start_v1,
	.wdt_stop = sprd_wdt_stop_v1,
};

static const struct sprd_wdt_data sprd_wdt_data_v2 = {
	.wdt_enable = sprd_wdt_enable_v2,
	.wdt_kick = sprd_wdt_kick_v2,
	.wdt_start = sprd_wdt_start_v2,
	.wdt_stop = sprd_wdt_stop_v2,
};

static void sprd_wdt_enable(void)
{
	sprd_wdt.wdt_ops->wdt_enable();
}

static void sprd_wdt_kick(void)
{
	sprd_wdt.wdt_ops->wdt_kick();
}

static void sprd_wdt_start(void)
{
	sprd_wdt.wdt_ops->wdt_start();
}

static void sprd_wdt_stop(void)
{
	sprd_wdt.wdt_ops->wdt_stop();
}

static int sprd_wdt_watchdog_start(struct watchdog_device *wdd)
{
	guard(mutex)(&sprd_wdt_lock);
	sprd_wdt.userspace = true;
	sprd_wdt.wdt_enabled = true;
	sprd_wdt_start();
	return 0;
}

static int sprd_wdt_watchdog_stop(struct watchdog_device *wdd)
{
	guard(mutex)(&sprd_wdt_lock);
	sprd_wdt.wdt_enabled = false;
	sprd_wdt_stop();
	return 0;
}

static int sprd_wdt_watchdog_ping(struct watchdog_device *wdd)
{
	guard(mutex)(&sprd_wdt_lock);
	if (sprd_wdt.wdt_enabled)
		sprd_wdt_kick();
	return 0;
}

static int sprd_wdt_watchdog_set_timeout(struct watchdog_device *wdd,
					 unsigned int timeout)
{
	guard(mutex)(&sprd_wdt_lock);
	wdd->timeout = timeout;
	if (sprd_wdt.wdt_enabled)
		sprd_wdt_kick();
	return 0;
}

static const struct watchdog_info sprd_wdt_info = {
	.identity = "Spreadtrum system watchdog",
	.options = WDIOF_KEEPALIVEPING | WDIOF_SETTIMEOUT | WDIOF_MAGICCLOSE,
};

static const struct watchdog_ops sprd_wdt_watchdog_ops = {
	.owner = THIS_MODULE,
	.start = sprd_wdt_watchdog_start,
	.stop = sprd_wdt_watchdog_stop,
	.ping = sprd_wdt_watchdog_ping,
	.set_timeout = sprd_wdt_watchdog_set_timeout,
};

static int sprd_wdt_feeder(void *data)
{
	while (!kthread_should_stop()) {
		scoped_guard(mutex, &sprd_wdt_lock) {
			if (sprd_wdt.wdt_enabled && !sprd_wdt.userspace)
				sprd_wdt_kick();
		}

		set_current_state(TASK_INTERRUPTIBLE);
		if (!kthread_should_stop())
			schedule_timeout(clamp_t(int, READ_ONCE(feed_period),
						 1, SPRD_WDT_MAX_TIMEOUT) * HZ);
		__set_current_state(TASK_RUNNING);
	}
	return 0;
}

static void sprd_wdt_feeder_init(void)
{
	sprd_wdt.feed_task = kthread_create_on_node(sprd_wdt_feeder, NULL,
						    cpu_to_node(0),
						    "watchdog_feeder/0");
	if (IS_ERR(sprd_wdt.feed_task)) {
		pr_warn("failed to create boot watchdog feeder: %ld\n",
			PTR_ERR(sprd_wdt.feed_task));
		sprd_wdt.feed_task = NULL;
		return;
	}

	kthread_bind(sprd_wdt.feed_task, 0);
	if (enabled) {
		sprd_wdt.wdt_enabled = true;
		sprd_wdt_start();
	}
	wake_up_process(sprd_wdt.feed_task);
}

static int param_set_enabled(const char *val, const struct kernel_param *kp)
{
	int ret;

	guard(mutex)(&sprd_wdt_lock);
	ret = param_set_ulong(val, kp);
	if (ret || !wdt_flag)
		return ret;

	sprd_wdt.wdt_enabled = !!enabled;
	if (enabled)
		sprd_wdt_start();
	else
		sprd_wdt_stop();

	if (sprd_wdt.feed_task)
		wake_up_process(sprd_wdt.feed_task);
	return 0;
}

module_param_call(enabled, param_set_enabled, param_get_ulong, &enabled, 0664);
MODULE_PARM_DESC(enabled, "Enable kernel watchdog task to feed dog");

static int sprd_wdt_read(struct seq_file *s, void *v)
{
	seq_printf(s, "irq %d, rst %d, feed %d, chip %d enable %d\n",
		   irq_timeout, reset_timeout, feed_period, pmic_timeout,
		   sprd_wdt.wdt_enabled);

	return 0;
}

static int sprd_wdt_open(struct inode *inode, struct file *file)
{
	return single_open(file, sprd_wdt_read, NULL);
}

static ssize_t sprd_wdt_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	int irq_time, reset_time, feed_time, chip_time, en;
	char cmd_buf[64];

	if (!count || count >= sizeof(cmd_buf))
		return -EINVAL;
	if (copy_from_user(cmd_buf, buf, count))
		return -EFAULT;
	cmd_buf[count] = '\0';
	if (sscanf(cmd_buf, "%d %d %d %d %d", &irq_time, &reset_time,
		   &feed_time, &chip_time, &en) != 5)
		return -EINVAL;

	if (reset_time < SPRD_WDT_MIN_TIMEOUT || reset_time > SPRD_WDT_MAX_TIMEOUT ||
	    chip_time < reset_time || chip_time > SPRD_WDT_MAX_TIMEOUT + 1 ||
	    feed_time <= 0 || irq_time < feed_time || irq_time >= reset_time ||
	    (en != 0 && en != 1))
		return -EINVAL;

	guard(mutex)(&sprd_wdt_lock);
	if (!wdt_flag)
		return -ENODEV;
	if (sprd_wdt.userspace)
		return -EBUSY;

	reset_timeout = reset_time;
	irq_timeout = irq_time;
	feed_period = feed_time;
	pmic_timeout = chip_time;
	sprd_wdt.wdt_enabled = en;
	if (en)
		sprd_wdt_start();
	else
		sprd_wdt_stop();
	if (sprd_wdt.feed_task)
		wake_up_process(sprd_wdt.feed_task);
	return count;
}

static const struct file_operations sprd_proc_fops = {
	.owner = THIS_MODULE,
	.open = sprd_wdt_open,
	.read = seq_read,
	.write = sprd_wdt_write,
	.llseek = seq_lseek,
	.release = single_release,
};

void sysdump_enable_watchdog(int on)
{
	guard(mutex)(&sprd_wdt_lock);
	if (!wdt_flag)
		return;

	sprd_wdt.wdt_enabled = !!on;
	if (on)
		sprd_wdt_start();
	else
		sprd_wdt_stop();
}

#define sprd_wdt_shutdown NULL
static int sprd_wdt_suspend(void *data)
{
	if (!sprd_wdt.wdt_enabled)
		return 0;

	sprd_wdt_stop();

	return 0;
}

static void sprd_wdt_resume(void *data)
{
	if (!sprd_wdt.wdt_enabled)
		return;

	sprd_wdt_start();
}

static struct syscore_ops sprd_wdt_syscore_ops = {
	.shutdown = sprd_wdt_shutdown,
	.suspend = sprd_wdt_suspend,
	.resume = sprd_wdt_resume,
};

static struct syscore sprd_wdt_syscore = {
	.ops = &sprd_wdt_syscore_ops,
};

static const struct of_device_id sprd_wdt_match_table[] = {
	{.compatible = "sprd,shark-wdt", .data = (void *)&sprd_wdt_data_v1},
	{.compatible = "sprd,whale-wdt", .data = (void *)&sprd_wdt_data_v2},
	{.compatible = "sprd,iwhale-wdt", .data = (void *)&sprd_wdt_data_v2},
	{.compatible = "sprd,sharkl2-wdt", .data = (void *)&sprd_wdt_data_v2},
	{.compatible = "sprd,sharkle-wdt", .data = (void *)&sprd_wdt_data_v2},
	{ /* sentinel */ }
};

static int sprd_wdt_probe(struct platform_device *pdev)
{
	int ret = 0;
	unsigned int wdt_rst_mode = 0;
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct platform_device *pdev_regmap;

	const struct of_device_id *of_id =
	    of_match_device(sprd_wdt_match_table, &pdev->dev);
	if (!of_id)
		return -ENODEV;

	sprd_wdt.wdt_ops = of_id->data;

	sprd_wdt.reg = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sprd_wdt.reg))
		return PTR_ERR(sprd_wdt.reg);

	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;
	sprd_wdt.irq = ret;

	ret = devm_request_irq(dev, sprd_wdt.irq, sprd_wdt_isr,
			       IRQF_NO_SUSPEND, "sprd_wdt", NULL);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request watchdog IRQ\n");

	sprd_wdt.wdt_gpr =
	    syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,wdt-enable");
	if (IS_ERR(sprd_wdt.wdt_gpr)) {
		dev_err(&pdev->dev, "syscon regmap lookup failed.\n");
		return -ENODEV;
	}

	np = of_parse_phandle(dev->of_node, "sprd,wdt-phandle", 0);
	if (!np)
		return -EINVAL;

	ret = of_property_read_u32(np, "reg", &sprd_wdt.pmic_reg);
	pdev_regmap = ret ? NULL : of_find_device_by_node(np);
	of_node_put(np);
	if (ret)
		return ret;
	if (!pdev_regmap)
		return -EPROBE_DEFER;

	sprd_wdt.pmic_wdt_gpr = dev_get_regmap(pdev_regmap->dev.parent, NULL);
	put_device(&pdev_regmap->dev);
	if (!sprd_wdt.pmic_wdt_gpr)
		return -EPROBE_DEFER;

	sprd_wdt.enable = devm_clk_get_optional_enabled(dev, "enable");
	if (IS_ERR(sprd_wdt.enable))
		return dev_err_probe(dev, PTR_ERR(sprd_wdt.enable),
				     "failed to enable watchdog clock\n");
	sprd_wdt.rtc_enable = devm_clk_get_optional_enabled(dev, "rtc_enable");
	if (IS_ERR(sprd_wdt.rtc_enable))
		return dev_err_probe(dev, PTR_ERR(sprd_wdt.rtc_enable),
				     "failed to enable watchdog RTC clock\n");

	sprd_wdt.userspace = false;
	sprd_wdt.wdd.info = &sprd_wdt_info;
	sprd_wdt.wdd.ops = &sprd_wdt_watchdog_ops;
	sprd_wdt.wdd.parent = dev;
	sprd_wdt.wdd.min_timeout = SPRD_WDT_MIN_TIMEOUT;
	sprd_wdt.wdd.max_timeout = SPRD_WDT_MAX_TIMEOUT;
	sprd_wdt.wdd.timeout = sprd_wdt_timeout();
	watchdog_init_timeout(&sprd_wdt.wdd, 0, dev);
	watchdog_set_nowayout(&sprd_wdt.wdd, WATCHDOG_NOWAYOUT);
	watchdog_stop_on_reboot(&sprd_wdt.wdd);
	watchdog_stop_on_unregister(&sprd_wdt.wdd);

	sprd_wdt_enable();
	sprd_wdt_feeder_init();
	ret = watchdog_register_device(&sprd_wdt.wdd);
	if (ret) {
		if (sprd_wdt.feed_task)
			kthread_stop(sprd_wdt.feed_task);
		sprd_wdt.wdt_enabled = false;
		sprd_wdt_stop();
		return dev_err_probe(dev, ret, "failed to register watchdog\n");
	}
	wdt_flag = 1;

	/* 0xf0 coressponding to wachdog reboot mode of bootloader */
	regmap_read(sprd_wdt.pmic_wdt_gpr, ANA_REG_GLB_POR_RST_MONITOR,
		&wdt_rst_mode);
	pr_emerg("sprd_wdt_probe: ANA_REG_GLB_POR_RST_MONITOR value is = %x\n",
		wdt_rst_mode);
	regmap_write(sprd_wdt.pmic_wdt_gpr, ANA_REG_GLB_POR_RST_MONITOR,
		wdt_rst_mode|HWRST_STATUS_NORMAL2);

	regmap_read(sprd_wdt.pmic_wdt_gpr, ANA_REG_GLB_POR_RST_MONITOR,
		&wdt_rst_mode);
	pr_emerg("sprd_wdt_probe: ANA_REG_GLB_POR_RST_MONITOR value is = %x\n",
		wdt_rst_mode);

	sprd_wdt.debugfs = debugfs_create_dir("sprd_wdt", NULL);
	if (!sprd_wdt.debugfs)
		dev_err(&pdev->dev, "sprd wdt debugfs create failed");

	debugfs_create_file("info", S_IRUGO | S_IWUSR, sprd_wdt.debugfs,
			    NULL, &sprd_proc_fops);

	register_syscore(&sprd_wdt_syscore);

	dev_info(&pdev->dev, "sprd wdt probe OK!\n");
	return 0;
}

static void sprd_wdt_remove(struct platform_device *pdev)
{
	debugfs_remove_recursive(sprd_wdt.debugfs);
	unregister_syscore(&sprd_wdt_syscore);
	watchdog_unregister_device(&sprd_wdt.wdd);

	if (sprd_wdt.feed_task)
		kthread_stop(sprd_wdt.feed_task);
	guard(mutex)(&sprd_wdt_lock);
	wdt_flag = 0;
	sprd_wdt.feed_task = NULL;
	sprd_wdt.wdt_enabled = false;
	sprd_wdt_stop();
}

static struct platform_driver sprd_wdt_driver = {
	.probe = sprd_wdt_probe,
	.remove = sprd_wdt_remove,
	.driver = {
		   .name = "sprd-wdt",
		   .owner = THIS_MODULE,
		   .of_match_table = of_match_ptr(sprd_wdt_match_table),
		   },
};

static int __init sprd_wdt_init(void)
{
#if 0
	if (in_calibration()) {
		pr_info("calibration mode, quit...\n");
		return 1;
	}
#endif

	return platform_driver_register(&sprd_wdt_driver);
}

static void __exit sprd_wdt_exit(void)
{
	platform_driver_unregister(&sprd_wdt_driver);
}

module_init(sprd_wdt_init);
module_exit(sprd_wdt_exit);
MODULE_DESCRIPTION("Spreadtrum Watchdog Timer Controller Driver");
MODULE_LICENSE("GPL v2");
