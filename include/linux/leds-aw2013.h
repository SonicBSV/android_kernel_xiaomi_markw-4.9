/*
 * Copyright (c) 2015, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#ifndef __LINUX_AW2013_LED_H__
#define __LINUX_AW2013_LED_H__

#include <linux/types.h>

/* The definition of each time described as shown in figure.
 *        /-----------\
 *       /      |      \
 *      /|      |      |\
 *     / |      |      | \-----------
 *       |hold_time_ms |      |
 *       |             |      |
 * rise_time_ms  fall_time_ms |
 *                       off_time_ms
 */

struct aw2013_platform_data {
	int max_current;
	int rise_time_ms;
	int hold_time_ms;
	int fall_time_ms;
	int off_time_ms;
	struct aw2013_led *led;
};

/* colour codes of the front glass in the lockdown info of the touch panel */
#define AW2013_INK_WHITE	0x31
#define AW2013_INK_YELLOW	0x34
#define AW2013_INK_GOLDEN	0x38

/* the LED current depends on the colour of the glass in front of it */
#if IS_REACHABLE(CONFIG_LEDS_AW2013)
extern void aw2013_set_panel_ink(u8 ink);
#else
static inline void aw2013_set_panel_ink(u8 ink) {}
#endif

#endif
