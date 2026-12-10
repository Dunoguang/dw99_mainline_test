// SPDX-License-Identifier: GPL-2.0-only
#include <linux/capability.h>
#include <linux/cradle_watchdog.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/panic.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define CRADLE_ADB_SECONDS 30U
#define CRADLE_BOOT_SECONDS 240U
#define CRADLE_MAX_BOOT_SECONDS 3600U
#define CRADLE_PMIC_GRACE_SECONDS 5U

enum cradle_phase {
	CRADLE_UNARMED,
	CRADLE_MANUAL,
	CRADLE_STARTUP,
	CRADLE_ADB,
	CRADLE_EXPIRED,
};

static DEFINE_RAW_SPINLOCK(cradle_lock);
static DEFINE_MUTEX(cradle_heartbeat_lock);
static struct hrtimer cradle_timer;
static ktime_t cradle_deadline;
static enum cradle_phase cradle_phase;
static unsigned int cradle_boot_seconds __ro_after_init = CRADLE_BOOT_SECONDS;

static int __init cradle_boot_timeout_setup(char *value)
{
	unsigned int seconds;
	int ret;

	if (!value)
		return -EINVAL;
	ret = kstrtouint(value, 10, &seconds);
	if (ret)
		return ret;
	if (!seconds || seconds > CRADLE_MAX_BOOT_SECONDS)
		return -ERANGE;
	cradle_boot_seconds = seconds;
	return 0;
}
early_param("cradle.boot_timeout", cradle_boot_timeout_setup);

static ktime_t cradle_after(ktime_t now, unsigned int seconds)
{
	return ktime_add_ms(now, seconds * MSEC_PER_SEC);
}

#ifdef CONFIG_CRADLE_WATCHDOG_PMIC
static bool cradle_pmic_ready;

static int cradle_pmic_update(unsigned int seconds)
{
	int ret;

	if (!cradle_pmic_ready)
		return 0;
	ret = sprd_pmic_cradle_watchdog_arm(seconds + CRADLE_PMIC_GRACE_SECONDS);
	if (ret)
		pr_err_ratelimited("cradle: failed to program PMIC watchdog: %d\n", ret);
	return ret;
}

void cradle_pmic_watchdog_ready(void)
{
	s64 remaining;
	ktime_t deadline;

	guard(mutex)(&cradle_heartbeat_lock);
	cradle_pmic_ready = true;
	if (READ_ONCE(cradle_phase) == CRADLE_UNARMED)
		return;

	scoped_guard(raw_spinlock_irqsave, &cradle_lock)
		deadline = cradle_deadline;
	remaining = ktime_ms_delta(deadline, ktime_get());
	if (!cradle_pmic_update(DIV_ROUND_UP_ULL(max_t(s64, remaining, 1),
						 MSEC_PER_SEC)))
		pr_info("cradle: SC2721 hardware watchdog armed for TWRP\n");
}

static int cradle_pmic_disarm(void)
{
	if (!cradle_pmic_ready)
		return 0;
	return sprd_pmic_cradle_watchdog_disarm();
}
#else
static int cradle_pmic_update(unsigned int seconds)
{
	return 0;
}

static int cradle_pmic_disarm(void)
{
	return 0;
}
#endif

static enum hrtimer_restart cradle_expire(struct hrtimer *timer)
{
	unsigned long flags;
	enum cradle_phase phase;

	raw_spin_lock_irqsave(&cradle_lock, flags);
	if (cradle_phase == CRADLE_UNARMED) {
		raw_spin_unlock_irqrestore(&cradle_lock, flags);
		return HRTIMER_NORESTART;
	}
	if (ktime_before(ktime_get(), cradle_deadline)) {
		hrtimer_set_expires(timer, cradle_deadline);
		raw_spin_unlock_irqrestore(&cradle_lock, flags);
		return HRTIMER_RESTART;
	}
	phase = cradle_phase;
	cradle_phase = CRADLE_EXPIRED;
	raw_spin_unlock_irqrestore(&cradle_lock, flags);

	if (phase == CRADLE_STARTUP)
		panic("cradle: startup heartbeat expired before ADB (%u seconds)",
		      cradle_boot_seconds);
	if (phase == CRADLE_ADB)
		panic("cradle: ADB heartbeat expired (%u seconds)", CRADLE_ADB_SECONDS);
	panic("cradle: heartbeat expired (%u seconds)", CRADLE_ADB_SECONDS);
}

#ifdef CONFIG_CRADLE_WATCHDOG_ADB
/* Called after an ADB configuration has been enabled on the device side. */
void cradle_adb_gadget_enabled(void)
{
	unsigned long flags;
	ktime_t now;
	bool disarmed = false;
	int ret;

	guard(mutex)(&cradle_heartbeat_lock);
	raw_spin_lock_irqsave(&cradle_lock, flags);
	now = ktime_get();
	if (cradle_phase == CRADLE_STARTUP && ktime_before(now, cradle_deadline)) {
		cradle_phase = CRADLE_UNARMED;
		disarmed = true;
	}
	raw_spin_unlock_irqrestore(&cradle_lock, flags);
	if (disarmed) {
		hrtimer_cancel(&cradle_timer);
		ret = cradle_pmic_disarm();
		if (ret)
			pr_err("cradle: failed to disarm PMIC watchdog after ADB enable: %d\n",
			       ret);
		else
			pr_info("cradle: ADB gadget enabled; cradle watchdog disabled\n");
	}
}
EXPORT_SYMBOL_GPL(cradle_adb_gadget_enabled);
#endif

static ssize_t cradle_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	char command[6];
	unsigned long flags;
	ktime_t now;
	unsigned int seconds = 0;
	ssize_t ret = count;
	bool arm;
	int pmic_ret;

	if (count != 4 && count != sizeof(command))
		return -EINVAL;
	if (copy_from_user(command, buf, count))
		return -EFAULT;
	if (count == sizeof(command) && !memcmp(command, "panic\n", count)) {
		if (!capable(CAP_SYS_BOOT))
			return -EPERM;
		panic("cradle: manual panic requested");
	}
	if (count != 4)
		return -EINVAL;
	arm = !memcmp(command, "arm\n", count);
	if (!arm && memcmp(command, "pet\n", count))
		return -EINVAL;

	guard(mutex)(&cradle_heartbeat_lock);
	raw_spin_lock_irqsave(&cradle_lock, flags);
	now = ktime_get();
	if (arm) {
		if (cradle_phase == CRADLE_UNARMED) {
			cradle_phase = CRADLE_MANUAL;
			seconds = CRADLE_ADB_SECONDS;
			cradle_deadline = cradle_after(now, seconds);
			hrtimer_start(&cradle_timer, cradle_deadline, HRTIMER_MODE_ABS_HARD);
		} else {
			ret = -EBUSY;
		}
	} else if (cradle_phase == CRADLE_UNARMED)
		ret = -EINVAL;
	else if (cradle_phase == CRADLE_EXPIRED || !ktime_before(now, cradle_deadline))
		ret = -ETIME;
	else {
		seconds = cradle_phase == CRADLE_STARTUP ?
			  cradle_boot_seconds : CRADLE_ADB_SECONDS;
		cradle_deadline = cradle_after(now, seconds);
	}
	raw_spin_unlock_irqrestore(&cradle_lock, flags);

	if (seconds) {
		pmic_ret = cradle_pmic_update(seconds);
		if (pmic_ret)
			return pmic_ret;
	}
	return ret;
}

static const struct file_operations cradle_fops = {
	.open = nonseekable_open,
	.write = cradle_write,
};

static struct miscdevice cradle_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "cradle",
	.fops = &cradle_fops,
	.mode = 0600,
};

static int __init cradle_init(void)
{
	hrtimer_setup(&cradle_timer, cradle_expire, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS_HARD);
	if (IS_ENABLED(CONFIG_CRADLE_WATCHDOG_ADB)) {
		unsigned long flags;

		guard(mutex)(&cradle_heartbeat_lock);
		raw_spin_lock_irqsave(&cradle_lock, flags);
		cradle_phase = CRADLE_STARTUP;
		cradle_deadline = cradle_after(ktime_get(), cradle_boot_seconds);
		hrtimer_start(&cradle_timer, cradle_deadline, HRTIMER_MODE_ABS_HARD);
		raw_spin_unlock_irqrestore(&cradle_lock, flags);
		cradle_pmic_update(cradle_boot_seconds);
		pr_info("cradle: startup heartbeat due in %u seconds before ADB\n",
			cradle_boot_seconds);
	}

	return misc_register(&cradle_miscdev);
}
#ifdef CONFIG_CRADLE_WATCHDOG_ADB
subsys_initcall(cradle_init);
#else
device_initcall(cradle_init);
#endif
