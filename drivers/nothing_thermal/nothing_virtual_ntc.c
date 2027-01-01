// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2022 Nothing. All rights reserved.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define BUF_LEN		64
#define TRIPS_NUM	2
#define TRIPS_HYST	1000
#define TRIPS_TEMP	125000

#define FEED_PERIOD_MS	2000
/* A userspace writer takes over for this long after each write. */
#define USER_HOLD_MS	10000

/* The order is the userspace index. */
static const char * const ntc_names[] = {
	"shell_front",
	"shell_frame",
	"shell_back",
	"shell_max",
	"shell_ambient",
};

#define NTC_NUM		ARRAY_SIZE(ntc_names)

struct ntc_trip {
	int temperature;
	int hysteresis;
};

struct virtual_ntc {
	struct thermal_zone_device *tzd;
	struct ntc_trip trips[TRIPS_NUM];
	int id;
	int prev_low_trip;
	int prev_high_trip;
	int prev_temp;
};

/* Protects ntc_list and the trip state. Not taken by the zone callbacks. */
static DEFINE_MUTEX(ntc_lock);
static struct virtual_ntc *ntc_list[NTC_NUM];
static int ntc_temp[NTC_NUM];

static struct class *ntc_class;
static struct device *ntc_dev;

static bool self_feed = true;
module_param(self_feed, bool, 0644);
MODULE_PARM_DESC(self_feed, "Fill the shell zones from board thermistors when userspace does not");

/*
 * Without Nothing's userspace service nothing writes the zones. These are board
 * thermistors near each surface, reported as they are: an approximation, not a
 * calibrated shell temperature.
 */
static const char * const ntc_sources[] = {
	"msm-skin-therm-usr",	/* shell_front */
	"chg-skin-therm-usr",	/* shell_frame */
	"quiet-therm-usr",	/* shell_back */
};

static unsigned long user_write_jiffies;
static bool user_wrote;

static int ntc_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct virtual_ntc *ntc = tz->devdata;

	*temp = READ_ONCE(ntc_temp[ntc->id]);

	return 0;
}

static int ntc_get_trip_type(struct thermal_zone_device *tz, int trip,
			     enum thermal_trip_type *type)
{
	if (trip < 0 || trip >= TRIPS_NUM)
		return -EDOM;

	*type = THERMAL_TRIP_PASSIVE;

	return 0;
}

static int ntc_get_trip_temp(struct thermal_zone_device *tz, int trip,
			     int *temp)
{
	struct virtual_ntc *ntc = tz->devdata;

	if (trip < 0 || trip >= TRIPS_NUM)
		return -EDOM;

	*temp = READ_ONCE(ntc->trips[trip].temperature);

	return 0;
}

static int ntc_set_trip_temp(struct thermal_zone_device *tz, int trip,
			     int temp)
{
	struct virtual_ntc *ntc = tz->devdata;

	if (trip < 0 || trip >= TRIPS_NUM)
		return -EDOM;

	WRITE_ONCE(ntc->trips[trip].temperature, temp);

	return 0;
}

static int ntc_get_trip_hyst(struct thermal_zone_device *tz, int trip,
			     int *hyst)
{
	struct virtual_ntc *ntc = tz->devdata;

	if (trip < 0 || trip >= TRIPS_NUM)
		return -EDOM;

	*hyst = READ_ONCE(ntc->trips[trip].hysteresis);

	return 0;
}

static int ntc_set_trip_hyst(struct thermal_zone_device *tz, int trip,
			     int hyst)
{
	struct virtual_ntc *ntc = tz->devdata;

	if (trip < 0 || trip >= TRIPS_NUM)
		return -EDOM;

	WRITE_ONCE(ntc->trips[trip].hysteresis, hyst);

	return 0;
}

static struct thermal_zone_device_ops ntc_zone_ops = {
	.get_temp = ntc_get_temp,
	.get_trip_type = ntc_get_trip_type,
	.get_trip_temp = ntc_get_trip_temp,
	.set_trip_temp = ntc_set_trip_temp,
	.get_trip_hyst = ntc_get_trip_hyst,
	.set_trip_hyst = ntc_set_trip_hyst,
};

static struct thermal_zone_params ntc_zone_params = {
	.governor_name = "user_space",
	.no_hwmon = true,
};

/* Input format: "<index> <temperature in millicelsius>" */
static int ntc_update(const char *buf)
{
	int low = -INT_MAX, high = INT_MAX;
	struct virtual_ntc *ntc;
	unsigned int index;
	bool trigger;
	int temp, i;

	if (sscanf(buf, "%u %d", &index, &temp) != 2 || index >= NTC_NUM)
		return -EINVAL;

	mutex_lock(&ntc_lock);

	ntc = ntc_list[index];
	if (!ntc) {
		mutex_unlock(&ntc_lock);
		return -ENODEV;
	}

	for (i = 0; i < TRIPS_NUM; i++) {
		int trip_high = READ_ONCE(ntc->trips[i].temperature);
		int trip_low = trip_high - READ_ONCE(ntc->trips[i].hysteresis);

		if (trip_low < temp && trip_low > low)
			low = trip_low;

		if (trip_high > temp && trip_high < high)
			high = trip_high;
	}

	trigger = temp >= ntc->prev_high_trip || temp <= ntc->prev_low_trip ||
		  abs(ntc->prev_temp - temp) >= 1000;

	ntc->prev_low_trip = low;
	ntc->prev_high_trip = high;
	ntc->prev_temp = temp;
	WRITE_ONCE(ntc_temp[index], temp);
	pr_info_once("first update from %s: index %u, %d mC\n",
		     current->comm, index, temp);

	if (trigger)
		thermal_zone_device_update(ntc->tzd, THERMAL_TRIP_VIOLATED);

	mutex_unlock(&ntc_lock);

	return 0;
}

static int ntc_max_temp(void)
{
	int i, temp = 0;

	for (i = 0; i < NTC_NUM; i++)
		temp = max(temp, READ_ONCE(ntc_temp[i]));

	return temp;
}

static void ntc_feed(struct work_struct *work);
static DECLARE_DELAYED_WORK(ntc_work, ntc_feed);

static void ntc_note_user_write(void)
{
	WRITE_ONCE(user_write_jiffies, jiffies);
	WRITE_ONCE(user_wrote, true);
}

static void ntc_feed(struct work_struct *work)
{
	struct thermal_zone_device *source;
	char buf[BUF_LEN];
	int i, temp, hottest = 0;

	if (!self_feed ||
	    (READ_ONCE(user_wrote) &&
	     time_before(jiffies, READ_ONCE(user_write_jiffies) +
			 msecs_to_jiffies(USER_HOLD_MS))))
		goto again;

	for (i = 0; i < ARRAY_SIZE(ntc_sources); i++) {
		/* Looked up each time: sensors may probe after this driver */
		source = thermal_zone_get_zone_by_name(ntc_sources[i]);
		if (IS_ERR(source) || thermal_zone_get_temp(source, &temp))
			continue;

		hottest = max(hottest, temp);
		scnprintf(buf, sizeof(buf), "%d %d", i, temp);
		ntc_update(buf);
	}

	if (hottest) {
		/* Index 3 is shell_max; ignored if the DT has no such node */
		scnprintf(buf, sizeof(buf), "3 %d", hottest);
		ntc_update(buf);
	}

again:
	queue_delayed_work(system_freezable_power_efficient_wq, &ntc_work,
			   msecs_to_jiffies(FEED_PERIOD_MS));
}

/* /sys/class/virtual_temp/shell/data */
static ssize_t data_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", ntc_max_temp());
}

static ssize_t data_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	int ret = ntc_update(buf);

	if (ret)
		return ret;
	ntc_note_user_write();
	return count;
}
static DEVICE_ATTR_RW(data);

/* /proc/shell-temp, used by the Phone (1) vendor thermal HAL */
static ssize_t ntc_proc_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	char tmp[BUF_LEN];
	size_t len = min_t(size_t, count, sizeof(tmp) - 1);
	int ret;

	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';

	ret = ntc_update(tmp);
	if (ret)
		return ret;
	ntc_note_user_write();
	return count;
}

static int ntc_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d", ntc_max_temp());

	return 0;
}

static int ntc_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, ntc_proc_show, NULL);
}

static const struct proc_ops ntc_proc_ops = {
	.proc_open = ntc_proc_open,
	.proc_read = seq_read,
	.proc_write = ntc_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int virtual_ntc_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct virtual_ntc *ntc;
	int id, i;

	id = match_string(ntc_names, NTC_NUM, np->name);
	if (id < 0) {
		dev_err(&pdev->dev, "unknown node %s\n", np->name);
		return -EINVAL;
	}

	ntc = devm_kzalloc(&pdev->dev, sizeof(*ntc), GFP_KERNEL);
	if (!ntc)
		return -ENOMEM;

	ntc->id = id;
	ntc->prev_low_trip = -INT_MAX;
	ntc->prev_high_trip = INT_MAX;
	for (i = 0; i < TRIPS_NUM; i++) {
		ntc->trips[i].temperature = TRIPS_TEMP;
		ntc->trips[i].hysteresis = TRIPS_HYST;
	}

	ntc->tzd = thermal_zone_device_register(np->name, TRIPS_NUM,
						GENMASK(TRIPS_NUM - 1, 0), ntc,
						&ntc_zone_ops,
						&ntc_zone_params, 0, 0);
	if (IS_ERR(ntc->tzd))
		return PTR_ERR(ntc->tzd);

	platform_set_drvdata(pdev, ntc);

	mutex_lock(&ntc_lock);
	ntc_list[id] = ntc;
	mutex_unlock(&ntc_lock);

	dev_info(&pdev->dev, "registered %s (index %d)\n", np->name, id);

	return 0;
}

static int virtual_ntc_remove(struct platform_device *pdev)
{
	struct virtual_ntc *ntc = platform_get_drvdata(pdev);

	mutex_lock(&ntc_lock);
	ntc_list[ntc->id] = NULL;
	mutex_unlock(&ntc_lock);

	thermal_zone_device_unregister(ntc->tzd);

	return 0;
}

static const struct of_device_id virtual_ntc_of_match[] = {
	{ .compatible = "nothing,virtual-ntc" },
	/* Older DTBs in vendor_boot still use the Phone (1) name */
	{ .compatible = "nothing,simulated-ntc" },
	{ }
};
MODULE_DEVICE_TABLE(of, virtual_ntc_of_match);

static struct platform_driver virtual_ntc_driver = {
	.driver = {
		.name = "virtual-ntc",
		.of_match_table = virtual_ntc_of_match,
	},
	.probe = virtual_ntc_probe,
	.remove = virtual_ntc_remove,
};

static int __init virtual_ntc_init(void)
{
	int ret;

	ntc_class = class_create(THIS_MODULE, "virtual_temp");
	if (IS_ERR(ntc_class))
		return PTR_ERR(ntc_class);

	ntc_dev = device_create(ntc_class, NULL, MKDEV(0, 0), NULL, "shell");
	if (IS_ERR(ntc_dev)) {
		ret = PTR_ERR(ntc_dev);
		goto err_class;
	}

	ret = device_create_file(ntc_dev, &dev_attr_data);
	if (ret)
		goto err_device;

	if (!proc_create("shell-temp", 0666, NULL, &ntc_proc_ops)) {
		ret = -ENOMEM;
		goto err_file;
	}

	ret = platform_driver_register(&virtual_ntc_driver);
	if (ret)
		goto err_proc;

	queue_delayed_work(system_freezable_power_efficient_wq, &ntc_work,
			   msecs_to_jiffies(FEED_PERIOD_MS));

	return 0;

err_proc:
	remove_proc_entry("shell-temp", NULL);
err_file:
	device_remove_file(ntc_dev, &dev_attr_data);
err_device:
	device_unregister(ntc_dev);
err_class:
	class_destroy(ntc_class);
	return ret;
}

static void __exit virtual_ntc_exit(void)
{
	cancel_delayed_work_sync(&ntc_work);
	platform_driver_unregister(&virtual_ntc_driver);
	remove_proc_entry("shell-temp", NULL);
	device_remove_file(ntc_dev, &dev_attr_data);
	device_unregister(ntc_dev);
	class_destroy(ntc_class);
}

module_init(virtual_ntc_init);
module_exit(virtual_ntc_exit);
MODULE_DESCRIPTION("Nothing virtual NTC driver");
MODULE_LICENSE("GPL v2");
