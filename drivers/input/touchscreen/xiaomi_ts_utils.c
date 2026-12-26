#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/semaphore.h>
#include <linux/input/xiaomi_ts_utils.h>

#define PROC_BASE_DIR	"gesture"
#define PROC_TOUCHPANEL_DIR	"touchpanel"

bool xiaomi_ts_probed = false;
EXPORT_SYMBOL(xiaomi_ts_probed);

DEFINE_SEMAPHORE(xiaomi_ts_probe_sem);
EXPORT_SYMBOL(xiaomi_ts_probe_sem);

static int gesture_on_off = 0;
static void *gesture_on_off_priv = NULL;
static void (*gesture_on_off_callback)(void*, int) = NULL;


static ssize_t proc_gesture_onoff_read(struct file *file,
					char __user *page,
					size_t count, loff_t *ppos)
{
	char buf[16];
	int num;

	num = scnprintf(buf, sizeof(buf), "%d\n", gesture_on_off);

	return simple_read_from_buffer(page, count, ppos, buf, num);
}

static ssize_t proc_gesture_onoff_write(struct file *file,
					const char __user *buffer,
					size_t count, loff_t *ppos)
{
	int ret, val;

	ret = kstrtoint_from_user(buffer, count, 10, &val);
	if (ret)
		return ret;

	gesture_on_off = val;
	if (gesture_on_off_callback != NULL)
		gesture_on_off_callback(gesture_on_off_priv, gesture_on_off);

	return count;
}

static const struct file_operations gesture_onoff_proc_fops = {
	.write = proc_gesture_onoff_write,
	.read = proc_gesture_onoff_read,
	.open = simple_open,
	.owner = THIS_MODULE,
};

static int gesture_on_off_proc_setup(void)
{
	struct proc_dir_entry	*dir = NULL;
	struct proc_dir_entry	*onoff = NULL;

	dir = proc_mkdir(PROC_BASE_DIR, NULL);
	if (!dir)
		return -ENOMEM;

	onoff = proc_create("onoff", 0660, dir, &gesture_onoff_proc_fops);
	if (onoff == NULL){
		remove_proc_subtree(PROC_BASE_DIR, NULL);
		return -ENOMEM;
	}

	return 0;
}

void xiaomi_ts_set_gesture_on_off_callback(void (*callback)(void*, int), void *priv)
{
	if (callback == NULL)
		priv = NULL;

	gesture_on_off_callback = callback;
	gesture_on_off_priv = priv;

	if (gesture_on_off_callback != NULL)
		gesture_on_off_callback(gesture_on_off_priv, gesture_on_off);
}
EXPORT_SYMBOL(xiaomi_ts_set_gesture_on_off_callback);

/*
 * /proc/touchpanel/capacitive_keys_disable: 1 switches the buttons below the
 * screen off, the touch driver then ignores them. The touch HAL writes it when
 * the on-screen navigation bar is turned on in the settings of LineageOS.
 *
 * Path and values are the same as on mido. There the touch drivers create
 * /proc/touchpanel themselves and this file is built in as well, so the node
 * must not appear before a driver that uses it has found its chip.
 */
static bool keys_disabled;
static struct proc_dir_entry *touchpanel_dir;

bool xiaomi_ts_keys_disabled(void)
{
	return READ_ONCE(keys_disabled);
}
EXPORT_SYMBOL(xiaomi_ts_keys_disabled);

static ssize_t proc_keys_disable_read(struct file *file,
					char __user *page,
					size_t count, loff_t *ppos)
{
	char buf[4];
	int num;

	num = scnprintf(buf, sizeof(buf), "%d\n", xiaomi_ts_keys_disabled());

	return simple_read_from_buffer(page, count, ppos, buf, num);
}

static ssize_t proc_keys_disable_write(struct file *file,
					const char __user *buffer,
					size_t count, loff_t *ppos)
{
	int ret, val;

	ret = kstrtoint_from_user(buffer, count, 10, &val);
	if (ret)
		return ret;
	if (val != 0 && val != 1)
		return -EINVAL;

	WRITE_ONCE(keys_disabled, val);

	return count;
}

static const struct file_operations keys_disable_proc_fops = {
	.write = proc_keys_disable_write,
	.read = proc_keys_disable_read,
	.open = simple_open,
	.owner = THIS_MODULE,
};

/* Called with xiaomi_ts_probe_sem held. Touch works without the node, too. */
void xiaomi_ts_create_keys_disable_node(void)
{
	struct proc_dir_entry *dir;

	if (touchpanel_dir)
		return;

	dir = proc_mkdir(PROC_TOUCHPANEL_DIR, NULL);
	if (!dir)
		goto err;

	if (!proc_create("capacitive_keys_disable", 0660, dir,
			 &keys_disable_proc_fops)) {
		proc_remove(dir);
		goto err;
	}

	touchpanel_dir = dir;
	return;

err:
	pr_err("xiaomi_ts: no node to switch off the buttons\n");
}
EXPORT_SYMBOL(xiaomi_ts_create_keys_disable_node);

static int __init xiaomi_ts_util_init(void)
{
	return gesture_on_off_proc_setup();
}

static void __exit xiaomi_ts_util_exit(void)
{
	proc_remove(touchpanel_dir);
	remove_proc_subtree(PROC_BASE_DIR, NULL);
}

module_init(xiaomi_ts_util_init);
module_exit(xiaomi_ts_util_exit);

MODULE_DESCRIPTION("Xiaomi ts utils");
MODULE_LICENSE("GPL v2");
