/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#ifndef _LINUX_INPUT_XIAOMI_TS_UTILS_H
#define _LINUX_INPUT_XIAOMI_TS_UTILS_H

#include <linux/types.h>

#ifdef CONFIG_MACH_XIAOMI
/* Buttons below the screen, see /proc/touchpanel/capacitive_keys_disable */
void xiaomi_ts_create_keys_disable_node(void);
bool xiaomi_ts_keys_disabled(void);
#else
static inline bool xiaomi_ts_keys_disabled(void)
{
	return false;
}
#endif

#endif /* _LINUX_INPUT_XIAOMI_TS_UTILS_H */
