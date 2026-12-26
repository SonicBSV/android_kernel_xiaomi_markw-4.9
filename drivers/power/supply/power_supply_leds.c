/*
 *  LEDs triggers for power supply class
 *
 *  Copyright © 2007  Anton Vorontsov <cbou@mail.ru>
 *  Copyright © 2004  Szabolcs Gyurko
 *  Copyright © 2003  Ian Molton <spyro@f2s.com>
 *
 *  Modified: 2004, Oct     Szabolcs Gyurko
 *
 *  You may use this code as per GPL version 2
 */

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "power_supply.h"

#ifdef CONFIG_MACH_XIAOMI_MARKW
/*
 * The charging light of the stock kernel: red below 15 %, red and green below
 * 90 %, then green. It works only while the phone charges switched off and in
 * recovery, in Android the light service drives the LED.
 */
static DEFINE_MUTEX(rgb_lock);
static struct power_supply *rgb_psy;	/* the battery of the phone */

static void power_supply_rgb_activate(struct led_classdev *led_cdev);

static struct led_trigger battery_red_trig = {
	.name		= "battery-red",
	.activate	= power_supply_rgb_activate,
};

static struct led_trigger battery_green_trig = {
	.name		= "battery-green",
	.activate	= power_supply_rgb_activate,
};

/* called for the events of all supplies, the fuel gauge reports the level */
static void power_supply_update_rgb_leds(void)
{
	union power_supply_propval status, soc;
	bool red = false, green = false;

	mutex_lock(&rgb_lock);

	if (!rgb_psy ||
	    power_supply_get_property(rgb_psy, POWER_SUPPLY_PROP_STATUS,
				      &status) ||
	    power_supply_get_property(rgb_psy, POWER_SUPPLY_PROP_CAPACITY,
				      &soc))
		goto unlock;

	if (status.intval == POWER_SUPPLY_STATUS_FULL) {
		green = true;
	} else if (status.intval == POWER_SUPPLY_STATUS_CHARGING) {
		red = soc.intval < 90;
		green = soc.intval >= 15;
	}

	led_trigger_event(&battery_red_trig, red ? LED_FULL : LED_OFF);
	led_trigger_event(&battery_green_trig, green ? LED_FULL : LED_OFF);

unlock:
	mutex_unlock(&rgb_lock);
}

/* the LED may have come after the last event */
static void power_supply_rgb_activate(struct led_classdev *led_cdev)
{
	power_supply_update_rgb_leds();
}

static void power_supply_set_rgb_psy(struct power_supply *psy)
{
	mutex_lock(&rgb_lock);
	rgb_psy = psy;
	mutex_unlock(&rgb_lock);
}

static void power_supply_create_rgb_triggers(struct power_supply *psy)
{
	/* a USB or Bluetooth device can have a battery, too */
	if (strcmp(psy->desc->name, "battery"))
		return;

	if (!strstr(saved_command_line, "androidboot.mode=charger") &&
	    !strstr(saved_command_line, "androidboot.mode=recovery"))
		return;

	power_supply_set_rgb_psy(psy);
	led_trigger_register(&battery_red_trig);
	led_trigger_register(&battery_green_trig);
}

static void power_supply_remove_rgb_triggers(struct power_supply *psy)
{
	if (psy != rgb_psy)
		return;

	power_supply_set_rgb_psy(NULL);
	led_trigger_unregister(&battery_red_trig);
	led_trigger_unregister(&battery_green_trig);
}
#else
static inline void power_supply_update_rgb_leds(void) {}
static inline void power_supply_create_rgb_triggers(struct power_supply *psy) {}
static inline void power_supply_remove_rgb_triggers(struct power_supply *psy) {}
#endif

/* Battery specific LEDs triggers. */

static void power_supply_update_bat_leds(struct power_supply *psy)
{
	union power_supply_propval status;
	unsigned long delay_on = 0;
	unsigned long delay_off = 0;

	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_STATUS, &status))
		return;

	dev_dbg(&psy->dev, "%s %d\n", __func__, status.intval);

	switch (status.intval) {
	case POWER_SUPPLY_STATUS_FULL:
		led_trigger_event(psy->charging_full_trig, LED_FULL);
		led_trigger_event(psy->charging_trig, LED_OFF);
		led_trigger_event(psy->full_trig, LED_FULL);
		/* Going from blink to LED on requires a LED_OFF event to stop blink */
		led_trigger_event(psy->charging_blink_full_solid_trig, LED_OFF);
		led_trigger_event(psy->charging_blink_full_solid_trig, LED_FULL);
		break;
	case POWER_SUPPLY_STATUS_CHARGING:
		led_trigger_event(psy->charging_full_trig, LED_FULL);
		led_trigger_event(psy->charging_trig, LED_FULL);
		led_trigger_event(psy->full_trig, LED_OFF);
		led_trigger_blink(psy->charging_blink_full_solid_trig,
			&delay_on, &delay_off);
		break;
	default:
		led_trigger_event(psy->charging_full_trig, LED_OFF);
		led_trigger_event(psy->charging_trig, LED_OFF);
		led_trigger_event(psy->full_trig, LED_OFF);
		led_trigger_event(psy->charging_blink_full_solid_trig,
			LED_OFF);
		break;
	}
}

static int power_supply_create_bat_triggers(struct power_supply *psy)
{
	psy->charging_full_trig_name = kasprintf(GFP_KERNEL,
					"%s-charging-or-full", psy->desc->name);
	if (!psy->charging_full_trig_name)
		goto charging_full_failed;

	psy->charging_trig_name = kasprintf(GFP_KERNEL,
					"%s-charging", psy->desc->name);
	if (!psy->charging_trig_name)
		goto charging_failed;

	psy->full_trig_name = kasprintf(GFP_KERNEL, "%s-full", psy->desc->name);
	if (!psy->full_trig_name)
		goto full_failed;

	psy->charging_blink_full_solid_trig_name = kasprintf(GFP_KERNEL,
		"%s-charging-blink-full-solid", psy->desc->name);
	if (!psy->charging_blink_full_solid_trig_name)
		goto charging_blink_full_solid_failed;

	led_trigger_register_simple(psy->charging_full_trig_name,
				    &psy->charging_full_trig);
	led_trigger_register_simple(psy->charging_trig_name,
				    &psy->charging_trig);
	led_trigger_register_simple(psy->full_trig_name,
				    &psy->full_trig);
	led_trigger_register_simple(psy->charging_blink_full_solid_trig_name,
				    &psy->charging_blink_full_solid_trig);
	power_supply_create_rgb_triggers(psy);

	return 0;

charging_blink_full_solid_failed:
	kfree(psy->full_trig_name);
full_failed:
	kfree(psy->charging_trig_name);
charging_failed:
	kfree(psy->charging_full_trig_name);
charging_full_failed:
	return -ENOMEM;
}

static void power_supply_remove_bat_triggers(struct power_supply *psy)
{
	power_supply_remove_rgb_triggers(psy);
	led_trigger_unregister_simple(psy->charging_full_trig);
	led_trigger_unregister_simple(psy->charging_trig);
	led_trigger_unregister_simple(psy->full_trig);
	led_trigger_unregister_simple(psy->charging_blink_full_solid_trig);
	kfree(psy->charging_blink_full_solid_trig_name);
	kfree(psy->full_trig_name);
	kfree(psy->charging_trig_name);
	kfree(psy->charging_full_trig_name);
}

/* Generated power specific LEDs triggers. */

static void power_supply_update_gen_leds(struct power_supply *psy)
{
	union power_supply_propval online;

	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &online))
		return;

	dev_dbg(&psy->dev, "%s %d\n", __func__, online.intval);

	if (online.intval)
		led_trigger_event(psy->online_trig, LED_FULL);
	else
		led_trigger_event(psy->online_trig, LED_OFF);
}

static int power_supply_create_gen_triggers(struct power_supply *psy)
{
	psy->online_trig_name = kasprintf(GFP_KERNEL, "%s-online",
					  psy->desc->name);
	if (!psy->online_trig_name)
		return -ENOMEM;

	led_trigger_register_simple(psy->online_trig_name, &psy->online_trig);

	return 0;
}

static void power_supply_remove_gen_triggers(struct power_supply *psy)
{
	led_trigger_unregister_simple(psy->online_trig);
	kfree(psy->online_trig_name);
}

/* Choice what triggers to create&update. */

void power_supply_update_leds(struct power_supply *psy)
{
	if (psy->desc->type == POWER_SUPPLY_TYPE_BATTERY)
		power_supply_update_bat_leds(psy);
	else
		power_supply_update_gen_leds(psy);

	power_supply_update_rgb_leds();
}

int power_supply_create_triggers(struct power_supply *psy)
{
	if (psy->desc->type == POWER_SUPPLY_TYPE_BATTERY)
		return power_supply_create_bat_triggers(psy);
	return power_supply_create_gen_triggers(psy);
}

void power_supply_remove_triggers(struct power_supply *psy)
{
	if (psy->desc->type == POWER_SUPPLY_TYPE_BATTERY)
		power_supply_remove_bat_triggers(psy);
	else
		power_supply_remove_gen_triggers(psy);
}
