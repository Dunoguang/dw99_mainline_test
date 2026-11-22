/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OF_GPIO_H
#define _LINUX_OF_GPIO_H

#include <linux/errno.h>
#include <linux/of.h>
#include <linux/of_address.h>

#ifdef CONFIG_OF_GPIO
int of_get_named_gpio(const struct device_node *np, const char *propname,
		      int index);
#else
static inline int of_get_named_gpio(const struct device_node *np,
				    const char *propname, int index)
{
	return -ENOSYS;
}
#endif

static inline int of_get_gpio(const struct device_node *np, int index)
{
	return of_get_named_gpio(np, "gpios", index);
}

#endif
