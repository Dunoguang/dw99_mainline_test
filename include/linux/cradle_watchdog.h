/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CRADLE_WATCHDOG_H
#define _LINUX_CRADLE_WATCHDOG_H

#include <linux/kconfig.h>

#if IS_ENABLED(CONFIG_CRADLE_WATCHDOG_ADB)
void cradle_adb_gadget_enabled(void);
#else
static inline void cradle_adb_gadget_enabled(void) { }
#endif

#ifdef CONFIG_CRADLE_WATCHDOG_PMIC
void cradle_pmic_watchdog_ready(void);
int sprd_pmic_cradle_watchdog_arm(unsigned int seconds);
int sprd_pmic_cradle_watchdog_disarm(void);
#endif

#endif
