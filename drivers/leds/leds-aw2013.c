/*
 * drivers/leds/leds-aw2013.c
 * AW2013 RGB LED driver for Linux 4.9
 *
 * Sysfs per LED:
 *  - brightness (0..255)
 *  - blink (0/1); 1 also lights an LED that is off, 0 then puts it out again
 *  - on_off_ms ("on off" in ms), rounded to what the chip can do
 *
 * DTS:
 *  aw2013@45 { ... child nodes with aw2013,name aw2013,id aw2013,max-current
 *  and, if a trigger is to drive the LED, linux,default-trigger ... }
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_gpio.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/regulator/consumer.h>
#include <linux/leds-aw2013.h>

/* AW2013 registers */
#define AW_REG_RESET        0x00
#define AW_REG_GLOBAL_CTRL  0x01
#define AW_REG_LED_ENABLE   0x30
#define AW_REG_LED_CFG_BASE 0x31
#define AW_REG_PWM_BASE     0x34
#define AW_REG_T0_BASE      0x37
#define AW_REG_T1_BASE      0x38
#define AW_REG_T2_BASE      0x39

/* bits */
#define AW2013_CHIPID       0x33
#define AW_RESET_MAGIC      0x55
#define AW_RESET_TRIES      5
#define AW_GCR_ENABLE       0x01

/* LED_CFG bits (per channel) */
#define AW_CFG_BREATH       0x10
#define AW_CFG_FADE_IN      0x20
#define AW_CFG_FADE_OUT     0x40

#define AW2013_MAX_CHANNELS 3
#define AW2013_MAX_CURRENT  3       /* x 5 mA */

/*
 * Blink times. The code n in a time register stands for 130 ms * 2^n: 0.13,
 * 0.26, 0.52, 1.04, 2.08, 4.16, 8.32 and 16.64 s, the last two not for hold.
 * A blink rises, holds, falls (all of it is "on") and stays off.
 */
#define AW_CODE_TO_MS(code) (130U << (code))
#define AW_TIME_CODE_MAX    7
#define AW_HOLD_CODE_MAX    5

#define AW_ON_MS_MIN        (3 * AW_CODE_TO_MS(0))
#define AW_ON_MS_MAX        (2 * AW_CODE_TO_MS(AW_TIME_CODE_MAX) + \
                             AW_CODE_TO_MS(AW_HOLD_CODE_MAX))
#define AW_OFF_MS_MIN       AW_CODE_TO_MS(0)
#define AW_OFF_MS_MAX       AW_CODE_TO_MS(AW_TIME_CODE_MAX)

/* the blink of the stock kernel: 0.52 s up, 2.08 s on, 0.52 s down, 2.08 s off */
#define AW_ON_MS_DEFAULT    3120
#define AW_OFF_MS_DEFAULT   2080

struct aw2013_times {
    u8 fade;            /* rise and fall */
    u8 hold;
    u8 off;
};

/* the code with the time closest to ms */
static u8 aw_ms_to_code(unsigned int ms, u8 max)
{
    u8 code = 0;

    while (code < max && ms > (AW_CODE_TO_MS(code) + AW_CODE_TO_MS(code + 1)) / 2)
        code++;

    return code;
}

/* rise and fall take a quarter of the on time each, hold takes the rest */
static void aw_get_times(unsigned int on_ms, unsigned int off_ms,
                         struct aw2013_times *t)
{
    unsigned int fade_ms;

    t->fade = aw_ms_to_code(on_ms / 4, AW_TIME_CODE_MAX);
    fade_ms = 2 * AW_CODE_TO_MS(t->fade);
    t->hold = aw_ms_to_code(on_ms > fade_ms ? on_ms - fade_ms : 0,
                            AW_HOLD_CODE_MAX);
    t->off = aw_ms_to_code(off_ms, AW_TIME_CODE_MAX);
}

struct aw2013_chip;

struct aw2013_led {
    struct aw2013_chip *chip;
    struct led_classdev cdev;
    struct work_struct work;

    u8 id;              /* 0..2 */
    u8 max_current;     /* 0..3, x 5 mA */
    u8 brightness;      /* cached 0..255 */

    bool blinking;
    bool lit_by_blink;  /* off until blink switched it on */
    int on_ms;
    int off_ms;
};

struct aw2013_chip {
    struct i2c_client *client;
    struct mutex lock;

    struct regulator *vdd;
    struct regulator *vcc;
    bool powered;
    bool stopped;       /* shut down or removed, stays off */

    u32 power_on_delay_us;

    int num_leds;
    struct aw2013_led *leds;
};

/* colour code of the front glass, 0 if the touch driver did not tell it */
static u8 aw2013_panel_ink;

void aw2013_set_panel_ink(u8 ink)
{
    aw2013_panel_ink = ink;
}
EXPORT_SYMBOL(aw2013_set_panel_ink);

/* the stock kernel takes one step more current behind a light front glass */
static u8 aw2013_current(struct aw2013_led *led)
{
    switch (aw2013_panel_ink) {
    case AW2013_INK_WHITE:
    case AW2013_INK_YELLOW:
    case AW2013_INK_GOLDEN:
        return min(led->max_current + 1, AW2013_MAX_CURRENT);
    }

    return led->max_current;
}

static int aw2013_write(struct aw2013_chip *chip, u8 reg, u8 val)
{
    int ret = i2c_smbus_write_byte_data(chip->client, reg, val);
    if (ret < 0)
        dev_err(&chip->client->dev, "i2c write reg=0x%02x val=0x%02x ret=%d\n",
                reg, val, ret);
    return ret;
}

/*
 * The supplies are on only while an LED is lit, so nearly every turn-on may
 * be a cold start. Reset the chip to get known registers and, as the stock
 * driver does, try again if it does not answer yet.
 */
static int aw2013_reset(struct aw2013_chip *chip)
{
    int i, ret = 0;

    for (i = 0; i < AW_RESET_TRIES; i++) {
        if (i)
            usleep_range(10000, 11000);

        ret = i2c_smbus_write_byte_data(chip->client, AW_REG_RESET,
                                        AW_RESET_MAGIC);
        if (ret < 0)
            continue;

        usleep_range(2000, 2500);

        ret = i2c_smbus_read_byte_data(chip->client, AW_REG_RESET);
        if (ret == AW2013_CHIPID)
            return 0;
    }

    if (ret < 0) {
        dev_err(&chip->client->dev, "no answer after power-up: %d\n", ret);
        return ret;
    }

    dev_err(&chip->client->dev, "wrong chipid 0x%02x\n", ret);
    return -ENODEV;
}

static void aw2013_regulators_off(struct aw2013_chip *chip)
{
    if (chip->vcc && !IS_ERR(chip->vcc))
        regulator_disable(chip->vcc);
    if (chip->vdd && !IS_ERR(chip->vdd))
        regulator_disable(chip->vdd);
}

static int aw2013_power_set(struct aw2013_chip *chip, bool on)
{
    int ret;

    if (on) {
        if (chip->powered)
            return 0;

        if (chip->vdd && !IS_ERR(chip->vdd)) {
            ret = regulator_enable(chip->vdd);
            if (ret) {
                dev_err(&chip->client->dev, "enable vdd failed %d\n", ret);
                return ret;
            }
        }

        if (chip->vcc && !IS_ERR(chip->vcc)) {
            ret = regulator_enable(chip->vcc);
            if (ret) {
                dev_err(&chip->client->dev, "enable vcc failed %d\n", ret);
                if (chip->vdd && !IS_ERR(chip->vdd))
                    regulator_disable(chip->vdd);
                return ret;
            }
        }

        if (chip->power_on_delay_us)
            usleep_range(chip->power_on_delay_us, chip->power_on_delay_us + 500);
        else
            usleep_range(2000, 2500);

        ret = aw2013_reset(chip);
        if (!ret)
            ret = aw2013_write(chip, AW_REG_GLOBAL_CTRL, AW_GCR_ENABLE);
        if (ret < 0) {
            aw2013_regulators_off(chip);
            return ret;
        }

        chip->powered = true;
        return 0;
    }

    if (!chip->powered)
        return 0;

    /* disable chip */
    aw2013_write(chip, AW_REG_GLOBAL_CTRL, 0);
    aw2013_regulators_off(chip);

    chip->powered = false;
    return 0;
}

static bool aw2013_any_led_active_locked(struct aw2013_chip *chip)
{
    int i;
    for (i = 0; i < chip->num_leds; i++) {
        if (chip->leds[i].brightness > 0)
            return true;
    }
    return false;
}

static bool aw2013_is_blinking(struct aw2013_led *led)
{
    return led->brightness > 0 && led->blinking &&
           led->on_ms > 0 && led->off_ms > 0;
}

static bool aw2013_any_led_blinking_locked(struct aw2013_chip *chip)
{
    int i;
    for (i = 0; i < chip->num_leds; i++) {
        if (aw2013_is_blinking(&chip->leds[i]))
            return true;
    }
    return false;
}

/*
 * Write the times of all blinking LEDs. A channel that is enabled and in
 * blink mode starts as soon as its last time register is written. So that the
 * colours of one light start together, the datasheet wants the channels
 * disabled and out of blink mode first; blink mode and the channels are
 * switched on again by aw2013_apply_one_locked() and
 * aw2013_update_enable_locked().
 */
static void aw2013_load_times_locked(struct aw2013_chip *chip)
{
    struct aw2013_led *led;
    struct aw2013_times t;
    int i;

    aw2013_write(chip, AW_REG_LED_ENABLE, 0);

    for (i = 0; i < chip->num_leds; i++) {
        led = &chip->leds[i];
        aw2013_write(chip, AW_REG_LED_CFG_BASE + led->id, aw2013_current(led));
    }

    for (i = 0; i < chip->num_leds; i++) {
        led = &chip->leds[i];
        if (!aw2013_is_blinking(led))
            continue;

        aw_get_times(led->on_ms, led->off_ms, &t);
        aw2013_write(chip, AW_REG_T0_BASE + led->id * 3, (t.fade << 4) | t.hold);
        aw2013_write(chip, AW_REG_T1_BASE + led->id * 3, (t.fade << 4) | t.off);
        /* no delay, repeat for ever */
        aw2013_write(chip, AW_REG_T2_BASE + led->id * 3, 0);
    }
}

/* apply one LED settings to HW (chip lock must be held, power must be on) */
static void aw2013_apply_one_locked(struct aw2013_led *led)
{
    struct aw2013_chip *chip = led->chip;
    u8 cfg;

    /* current in low bits (0..3) */
    cfg = aw2013_current(led);

    if (aw2013_is_blinking(led))
        cfg |= (AW_CFG_BREATH | AW_CFG_FADE_IN | AW_CFG_FADE_OUT);

    /* brightness first: an LED that stops blinking to go out must not flash */
    aw2013_write(chip, AW_REG_PWM_BASE + led->id, led->brightness);
    aw2013_write(chip, AW_REG_LED_CFG_BASE + led->id, cfg);
    /* the enable bit is written by aw2013_update_enable_locked() */
}

static void aw2013_update_enable_locked(struct aw2013_chip *chip)
{
    int i;
    u8 en = 0;

    for (i = 0; i < chip->num_leds; i++) {
        if (chip->leds[i].brightness > 0)
            en |= (1U << chip->leds[i].id);
    }

    aw2013_write(chip, AW_REG_LED_ENABLE, en);
}

/* Work handler per LED: apply whole chip state to avoid races */
static void aw2013_work_fn(struct work_struct *work)
{
    struct aw2013_led *led = container_of(work, struct aw2013_led, work);
    struct aw2013_chip *chip = led->chip;
    int i;
    bool any_on;
    int ret;

    mutex_lock(&chip->lock);

    any_on = aw2013_any_led_active_locked(chip) && !chip->stopped;

    if (any_on) {
        ret = aw2013_power_set(chip, true);
        if (ret) {
            mutex_unlock(&chip->lock);
            return;
        }

        if (aw2013_any_led_blinking_locked(chip))
            aw2013_load_times_locked(chip);

        for (i = 0; i < chip->num_leds; i++)
            aw2013_apply_one_locked(&chip->leds[i]);

        aw2013_update_enable_locked(chip);
    } else if (chip->powered) {
        /* the registers must be written before the supplies go away */
        aw2013_update_enable_locked(chip);
        aw2013_power_set(chip, false);
    }

    mutex_unlock(&chip->lock);
}

static void aw2013_brightness_set(struct led_classdev *cdev,
                                 enum led_brightness brightness)
{
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);

    led->brightness = (u8)brightness;
    led->lit_by_blink = false;
    if (led->brightness == 0)
        led->blinking = false;

    schedule_work(&led->work);
}

/* as in the stock kernel, blinking also lights an LED that is off */
static void aw2013_start_blink(struct aw2013_led *led)
{
    if (led->brightness == 0) {
        led->brightness = (u8)led->cdev.max_brightness;
        led->cdev.brightness = led->cdev.max_brightness;
        led->lit_by_blink = true;
    }

    led->blinking = true;
    schedule_work(&led->work);
}

/*
 * An LED that is lit by blink alone goes out. Any other one goes back to its
 * steady light: the light service writes blink 0 before every new colour.
 */
static void aw2013_stop_blink(struct aw2013_led *led)
{
    if (led->lit_by_blink) {
        led->brightness = 0;
        led->cdev.brightness = LED_OFF;
        led->lit_by_blink = false;
    }

    led->blinking = false;
    schedule_work(&led->work);
}

/* blinking for the LED triggers, may be called in atomic context */
static int aw2013_blink_set(struct led_classdev *cdev,
                            unsigned long *delay_on, unsigned long *delay_off)
{
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);
    struct aw2013_times t;

    if (!*delay_on && !*delay_off) {
        *delay_on = AW_ON_MS_DEFAULT;
        *delay_off = AW_OFF_MS_DEFAULT;
    }

    /* the LED core blinks by timer what the chip cannot do */
    if (*delay_on < AW_ON_MS_MIN || *delay_on > AW_ON_MS_MAX ||
        *delay_off < AW_OFF_MS_MIN || *delay_off > AW_OFF_MS_MAX) {
        led->blinking = false;
        return -EINVAL;
    }

    led->on_ms = *delay_on;
    led->off_ms = *delay_off;
    aw2013_start_blink(led);

    /* report the real times */
    aw_get_times(led->on_ms, led->off_ms, &t);
    *delay_on = 2 * AW_CODE_TO_MS(t.fade) + AW_CODE_TO_MS(t.hold);
    *delay_off = AW_CODE_TO_MS(t.off);

    return 0;
}

/* Sysfs: blink */
static ssize_t aw2013_blink_store(struct device *dev,
                                 struct device_attribute *attr,
                                 const char *buf, size_t count)
{
    struct led_classdev *cdev = dev_get_drvdata(dev);
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);
    unsigned long v;

    if (kstrtoul(buf, 10, &v))
        return -EINVAL;

    if (v)
        aw2013_start_blink(led);
    else
        aw2013_stop_blink(led);
    return count;
}

static ssize_t aw2013_blink_show(struct device *dev,
                                struct device_attribute *attr,
                                char *buf)
{
    struct led_classdev *cdev = dev_get_drvdata(dev);
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);
    return scnprintf(buf, PAGE_SIZE, "%d\n", led->blinking ? 1 : 0);
}

static DEVICE_ATTR(blink, 0664, aw2013_blink_show, aw2013_blink_store);

/* Sysfs: on_off_ms */
static ssize_t aw2013_on_off_ms_store(struct device *dev,
                                     struct device_attribute *attr,
                                     const char *buf, size_t count)
{
    struct led_classdev *cdev = dev_get_drvdata(dev);
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);
    int on_ms, off_ms;

    if (sscanf(buf, "%d %d", &on_ms, &off_ms) != 2)
        return -EINVAL;

    if (on_ms < 0) on_ms = 0;
    if (off_ms < 0) off_ms = 0;

    led->on_ms = on_ms;
    led->off_ms = off_ms;

    /* do not force blink on here; only apply if blink=1 */
    schedule_work(&led->work);
    return count;
}

static ssize_t aw2013_on_off_ms_show(struct device *dev,
                                    struct device_attribute *attr,
                                    char *buf)
{
    struct led_classdev *cdev = dev_get_drvdata(dev);
    struct aw2013_led *led = container_of(cdev, struct aw2013_led, cdev);
    return scnprintf(buf, PAGE_SIZE, "%d %d\n", led->on_ms, led->off_ms);
}

static DEVICE_ATTR(on_off_ms, 0664, aw2013_on_off_ms_show, aw2013_on_off_ms_store);

static struct attribute *aw2013_led_attrs[] = {
    &dev_attr_blink.attr,
    &dev_attr_on_off_ms.attr,
    NULL,
};

static const struct attribute_group aw2013_led_attr_group = {
    .attrs = aw2013_led_attrs,
};

/* a supply that is missing in the DT is fine, one that is not ready is not */
static int aw2013_get_supply(struct aw2013_chip *chip, const char *name,
                             struct regulator **supply)
{
    *supply = devm_regulator_get_optional(&chip->client->dev, name);
    if (!IS_ERR(*supply))
        return 0;

    if (PTR_ERR(*supply) == -EPROBE_DEFER)
        return -EPROBE_DEFER;

    *supply = NULL;
    return 0;
}

static int aw2013_parse_child(struct aw2013_chip *chip,
                             struct device_node *np,
                             int idx)
{
    struct aw2013_led *led;
    const char *name;
    u32 tmp;
    int ret;

    led = &chip->leds[idx];
    led->chip = chip;

    ret = of_property_read_string(np, "aw2013,name", &name);
    if (ret < 0)
        return ret;

    led->cdev.name = name;

    tmp = idx;
    (void)of_property_read_u32(np, "aw2013,id", &tmp);
    if (tmp >= AW2013_MAX_CHANNELS)
        return -EINVAL;
    led->id = (u8)tmp;

    tmp = 255;
    (void)of_property_read_u32(np, "aw2013,max-brightness", &tmp);
    led->cdev.max_brightness = tmp;

    tmp = 1;
    (void)of_property_read_u32(np, "aw2013,max-current", &tmp);
    if (tmp > AW2013_MAX_CURRENT) tmp = AW2013_MAX_CURRENT;
    led->max_current = (u8)tmp;

    (void)of_property_read_string(np, "linux,default-trigger",
                                  &led->cdev.default_trigger);

    led->brightness = 0;
    led->blinking = false;
    led->on_ms = AW_ON_MS_DEFAULT;
    led->off_ms = AW_OFF_MS_DEFAULT;

    INIT_WORK(&led->work, aw2013_work_fn);
    led->cdev.brightness_set = aw2013_brightness_set;
    led->cdev.blink_set = aw2013_blink_set;

    return 0;
}

static int aw2013_register_led(struct aw2013_led *led)
{
    int ret;

    ret = led_classdev_register(&led->chip->client->dev, &led->cdev);
    if (ret)
        return ret;

    ret = sysfs_create_group(&led->cdev.dev->kobj, &aw2013_led_attr_group);
    if (ret) {
        led_classdev_unregister(&led->cdev);
        cancel_work_sync(&led->work);
        return ret;
    }

    return 0;
}

static void aw2013_unregister_all(struct aw2013_chip *chip, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        sysfs_remove_group(&chip->leds[i].cdev.dev->kobj, &aw2013_led_attr_group);
        led_classdev_unregister(&chip->leds[i].cdev);
        cancel_work_sync(&chip->leds[i].work);
    }
}

/* switch everything off for good: a trigger may still fire after this */
static void aw2013_stop(struct aw2013_chip *chip)
{
    mutex_lock(&chip->lock);
    chip->stopped = true;
    if (chip->powered)
        aw2013_write(chip, AW_REG_LED_ENABLE, 0);
    aw2013_power_set(chip, false);
    mutex_unlock(&chip->lock);
}

static int aw2013_probe(struct i2c_client *client,
                        const struct i2c_device_id *id)
{
    struct device_node *np;
    struct device_node *child;
    struct aw2013_chip *chip;
    int num, ret, idx;

    np = client->dev.of_node;
    if (!np)
        return -EINVAL;

    num = of_get_child_count(np);
    if (num <= 0)
        return -EINVAL;
    if (num > AW2013_MAX_CHANNELS)
        num = AW2013_MAX_CHANNELS;

    chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
    if (!chip)
        return -ENOMEM;

    chip->client = client;
    mutex_init(&chip->lock);
    chip->powered = false;

    chip->power_on_delay_us = 0;
    (void)of_property_read_u32(np, "aw2013,power-on-delay-us", &chip->power_on_delay_us);

    ret = aw2013_get_supply(chip, "vdd", &chip->vdd);
    if (ret)
        return ret;

    ret = aw2013_get_supply(chip, "vcc", &chip->vcc);
    if (ret)
        return ret;

    chip->leds = devm_kcalloc(&client->dev, num, sizeof(*chip->leds), GFP_KERNEL);
    if (!chip->leds)
        return -ENOMEM;

    chip->num_leds = num;
    i2c_set_clientdata(client, chip);

    /* power on to check chip */
    ret = aw2013_power_set(chip, true);
    if (ret)
        return ret;

    /* power off until used */
    aw2013_power_set(chip, false);

    idx = 0;
    for_each_child_of_node(np, child) {
        if (idx >= num) {
            of_node_put(child);
            break;
        }
        ret = aw2013_parse_child(chip, child, idx);
        if (ret) {
            of_node_put(child);
            return ret;
        }
        idx++;
    }

    /* a trigger may light an LED at once, and the work handles all of them */
    for (idx = 0; idx < num; idx++) {
        ret = aw2013_register_led(&chip->leds[idx]);
        if (ret) {
            aw2013_unregister_all(chip, idx);
            aw2013_stop(chip);
            return ret;
        }
    }

    dev_info(&client->dev, "AW2013 probed, leds=%d\n", idx);
    return 0;
}

static int aw2013_remove(struct i2c_client *client)
{
    struct aw2013_chip *chip = i2c_get_clientdata(client);
    if (!chip)
        return 0;

    aw2013_unregister_all(chip, chip->num_leds);
    aw2013_stop(chip);
    return 0;
}

static void aw2013_shutdown(struct i2c_client *client)
{
    struct aw2013_chip *chip = i2c_get_clientdata(client);
    if (!chip)
        return;

    aw2013_stop(chip);
}

static const struct i2c_device_id aw2013_i2c_id[] = {
    { "aw2013_led", 0 },
    { }
};
MODULE_DEVICE_TABLE(i2c, aw2013_i2c_id);

static const struct of_device_id aw2013_of_match[] = {
    { .compatible = "awinic,aw2013" },
    { }
};
MODULE_DEVICE_TABLE(of, aw2013_of_match);

static struct i2c_driver aw2013_driver = {
    .probe = aw2013_probe,
    .remove = aw2013_remove,
    .shutdown = aw2013_shutdown,
    .driver = {
        .name = "aw2013_led",
        .of_match_table = aw2013_of_match,
    },
    .id_table = aw2013_i2c_id,
};

module_i2c_driver(aw2013_driver);

MODULE_DESCRIPTION("AW2013 RGB LED driver (markw)");
MODULE_LICENSE("GPL v2");
