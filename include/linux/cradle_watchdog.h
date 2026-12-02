/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CRADLE_WATCHDOG_H
#define _LINUX_CRADLE_WATCHDOG_H

#include <linux/kconfig.h>

#if IS_ENABLED(CONFIG_CRADLE_WATCHDOG_ADB)
void cradle_adb_gadget_enabled(void);
#else
static inline void cradle_adb_gadget_enabled(void) { }
#endif

#endif
