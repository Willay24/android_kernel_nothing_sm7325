#define pr_fmt(fmt) "nothing_touch: " fmt

#include <linux/device.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>

#include "nothing_touch.h"

#define NT_EVENT_RING	128

static const char * const nt_mode_name[NT_MODE_NUM] = {
	[NT_MODE_GAME]		= "game",
	[NT_MODE_ACTIVE]	= "active",
	[NT_MODE_UP_THRESHOLD]	= "up_threshold",
	[NT_MODE_TOLERANCE]	= "tolerance",
	[NT_MODE_EDGE_FILTER]	= "edge_filter",
	[NT_MODE_ORIENTATION]	= "orientation",
	[NT_MODE_REPORT_RATE]	= "report_rate",
	[NT_MODE_FOD]		= "fod",
	[NT_MODE_AOD]		= "aod",
	[NT_MODE_DOUBLE_TAP]	= "double_tap",
	[NT_MODE_PALM]		= "palm",
	[NT_MODE_CHARGER]	= "charger",
};

struct nt_event {
	u64 ts_ns;
	u8 type;
	u8 slot;
	s32 a;
	s32 b;
};

struct nt_core {
	struct class *cls;
	struct device *dev;
	struct mutex lock;
	const struct nothing_touch_ops *ops;

	atomic_t palm;
	atomic_t prox;
	atomic_t fod;
	atomic_t suspend;

	spinlock_t ev_lock;
	struct nt_event ev[NT_EVENT_RING];
	unsigned int ev_head;
	unsigned int ev_count;
};

static struct nt_core *nt;

void nothing_touch_log_event(int type, int slot, int a, int b)
{
	struct nt_core *c = READ_ONCE(nt);
	struct nt_event *e;
	unsigned long flags;

	if (!c)
		return;
	spin_lock_irqsave(&c->ev_lock, flags);
	e = &c->ev[c->ev_head];
	e->ts_ns = ktime_get_real_ns();
	e->type = type;
	e->slot = slot;
	e->a = a;
	e->b = b;
	c->ev_head = (c->ev_head + 1) % NT_EVENT_RING;
	if (c->ev_count < NT_EVENT_RING)
		c->ev_count++;
	spin_unlock_irqrestore(&c->ev_lock, flags);
}
EXPORT_SYMBOL(nothing_touch_log_event);

static int nt_events_show(struct seq_file *m, void *v)
{
	static const char * const tn[] = { "down", "up", "gesture", "palm",
		"prox", "fod", "suspend", "resume", "irq_err" };
	struct nt_core *c = nt;
	struct nt_event copy[NT_EVENT_RING];
	unsigned int i, n, start;
	unsigned long flags;

	if (!c)
		return 0;
	spin_lock_irqsave(&c->ev_lock, flags);
	n = c->ev_count;
	start = (c->ev_head + NT_EVENT_RING - n) % NT_EVENT_RING;
	for (i = 0; i < n; i++)
		copy[i] = c->ev[(start + i) % NT_EVENT_RING];
	spin_unlock_irqrestore(&c->ev_lock, flags);

	for (i = 0; i < n; i++) {
		u64 s = copy[i].ts_ns;
		u32 ns = do_div(s, 1000000000);

		seq_printf(m, "[%llu.%06u] %s slot=%u a=%d b=%d\n", s, ns / 1000,
			   copy[i].type < ARRAY_SIZE(tn) ? tn[copy[i].type] : "?",
			   copy[i].slot, copy[i].a, copy[i].b);
	}
	return 0;
}

static int nt_events_open(struct inode *inode, struct file *file)
{
	return single_open(file, nt_events_show, NULL);
}

static const struct proc_ops nt_events_fops = {
	.proc_open = nt_events_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int nothing_touch_register(const struct nothing_touch_ops *ops)
{
	struct nt_core *c = READ_ONCE(nt);
	int ret = 0;

	if (!c)
		return -EPROBE_DEFER;
	if (!ops || !ops->set_mode || !ops->get_range)
		return -EINVAL;

	mutex_lock(&c->lock);
	if (c->ops)
		ret = -EBUSY;
	else
		c->ops = ops;
	mutex_unlock(&c->lock);
	if (!ret)
		pr_info("panel driver registered (%s)\n",
			ops->touch_vendor ? ops->touch_vendor : "unknown");
	return ret;
}
EXPORT_SYMBOL(nothing_touch_register);

void nothing_touch_unregister(const struct nothing_touch_ops *ops)
{
	struct nt_core *c = READ_ONCE(nt);

	if (!c)
		return;
	mutex_lock(&c->lock);
	if (c->ops == ops)
		c->ops = NULL;
	mutex_unlock(&c->lock);
}
EXPORT_SYMBOL(nothing_touch_unregister);

static void nt_notify(struct nt_core *c, atomic_t *var, int val, const char *node)
{
	if (atomic_xchg(var, val) != val && c->dev)
		sysfs_notify(&c->dev->kobj, NULL, node);
}

void nothing_touch_update_palm(int value)
{
	struct nt_core *c = READ_ONCE(nt);

	if (c) {
		nt_notify(c, &c->palm, !!value, "palm_sensor");
		nothing_touch_log_event(NT_EV_PALM, 0, !!value, 0);
	}
}
EXPORT_SYMBOL(nothing_touch_update_palm);

void nothing_touch_update_prox(int value)
{
	struct nt_core *c = READ_ONCE(nt);

	if (c) {
		nt_notify(c, &c->prox, !!value, "prox_sensor");
		nothing_touch_log_event(NT_EV_PROX, 0, !!value, 0);
	}
}
EXPORT_SYMBOL(nothing_touch_update_prox);

void nothing_touch_update_fod(int pressed)
{
	struct nt_core *c = READ_ONCE(nt);

	if (c) {
		nt_notify(c, &c->fod, !!pressed, "fod_press_status");
		nothing_touch_log_event(NT_EV_FOD, 0, !!pressed, 0);
	}
}
EXPORT_SYMBOL(nothing_touch_update_fod);

void nothing_touch_set_suspend_state(int state)
{
	struct nt_core *c = READ_ONCE(nt);

	if (!c)
		return;
	nt_notify(c, &c->suspend, state, "suspend_state");
	nothing_touch_log_event(state ? NT_EV_SUSPEND : NT_EV_RESUME, 0, state, 0);
}
EXPORT_SYMBOL(nothing_touch_set_suspend_state);

static int nt_do_set(struct nt_core *c, int mode, int val)
{
	int min, max, def, ret;

	if (mode < 0 || mode >= NT_MODE_NUM)
		return -EINVAL;
	if (!c->ops)
		return -ENODEV;
	ret = c->ops->get_range(c->ops->priv, mode, &min, &max, &def);
	if (ret)
		return ret;
	if (val < min || val > max)
		return -ERANGE;
	return c->ops->set_mode(c->ops->priv, mode, val);
}

static int nt_do_reset(struct nt_core *c, int mode)
{
	int min, max, def, ret;

	if (mode < 0 || mode >= NT_MODE_NUM)
		return -EINVAL;
	if (!c->ops)
		return -ENODEV;
	ret = c->ops->get_range(c->ops->priv, mode, &min, &max, &def);
	if (ret)
		return ret;
	if (c->ops->reset_mode)
		return c->ops->reset_mode(c->ops->priv, mode);
	return c->ops->set_mode(c->ops->priv, mode, def);
}

static int nt_parse_mode(const char *s)
{
	int i;

	for (i = 0; i < NT_MODE_NUM; i++)
		if (!strcmp(s, nt_mode_name[i]))
			return i;
	return -EINVAL;
}

static ssize_t touch_mode_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct nt_core *c = dev_get_drvdata(dev);
	ssize_t n = 0;
	int m;

	mutex_lock(&c->lock);
	if (!c->ops) {
		mutex_unlock(&c->lock);
		return scnprintf(buf, PAGE_SIZE, "no touch driver registered\n");
	}
	for (m = 0; m < NT_MODE_NUM; m++) {
		int min, max, def, cur;

		if (c->ops->get_range(c->ops->priv, m, &min, &max, &def))
			continue;
		cur = c->ops->get_mode ? c->ops->get_mode(c->ops->priv, m) : -ENOSYS;
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "%-13s cur=%d min=%d max=%d def=%d\n",
			       nt_mode_name[m], cur, min, max, def);
	}
	mutex_unlock(&c->lock);
	return n;
}

static ssize_t touch_mode_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct nt_core *c = dev_get_drvdata(dev);
	char name[32];
	int mode, val, ret;

	if (sscanf(buf, "%31s %d", name, &val) != 2)
		return -EINVAL;
	mode = nt_parse_mode(name);
	if (mode < 0 && kstrtoint(name, 0, &mode))
		return -EINVAL;

	mutex_lock(&c->lock);
	ret = nt_do_set(c, mode, val);
	mutex_unlock(&c->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(touch_mode);

static ssize_t touch_reset_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct nt_core *c = dev_get_drvdata(dev);
	char name[32];
	int mode, ret = 0;

	if (sscanf(buf, "%31s", name) != 1)
		return -EINVAL;

	mutex_lock(&c->lock);
	if (!strcmp(name, "all")) {
		for (mode = 0; mode < NT_MODE_NUM; mode++) {
			int r = nt_do_reset(c, mode);

			if (r && r != -EOPNOTSUPP)
				ret = r;
		}
	} else {
		mode = nt_parse_mode(name);
		if (mode < 0 && kstrtoint(name, 0, &mode))
			ret = -EINVAL;
		else
			ret = nt_do_reset(c, mode);
	}
	mutex_unlock(&c->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(touch_reset);

static ssize_t palm_sensor_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct nt_core *c = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&c->palm));
}

static ssize_t palm_sensor_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct nt_core *c = dev_get_drvdata(dev);
	int val, ret;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	mutex_lock(&c->lock);
	ret = nt_do_set(c, NT_MODE_PALM, !!val);
	mutex_unlock(&c->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(palm_sensor);

static ssize_t prox_sensor_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct nt_core *c = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&c->prox));
}

static ssize_t prox_sensor_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct nt_core *c = dev_get_drvdata(dev);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	nt_notify(c, &c->prox, !!val, "prox_sensor");
	return count;
}
static DEVICE_ATTR_RW(prox_sensor);

#define NT_RO_ATOMIC(_name, _field)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct nt_core *c = dev_get_drvdata(dev);			\
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&c->_field)); \
}									\
static DEVICE_ATTR_RO(_name)

NT_RO_ATOMIC(fod_press_status, fod);
NT_RO_ATOMIC(suspend_state, suspend);

static ssize_t panel_vendor_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct nt_core *c = dev_get_drvdata(dev);
	const char *s = "unknown";

	mutex_lock(&c->lock);
	if (c->ops && c->ops->panel_vendor)
		s = c->ops->panel_vendor;
	mutex_unlock(&c->lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", s);
}
static DEVICE_ATTR_RO(panel_vendor);

static ssize_t touch_vendor_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct nt_core *c = dev_get_drvdata(dev);
	const char *s = "unknown";

	mutex_lock(&c->lock);
	if (c->ops && c->ops->touch_vendor)
		s = c->ops->touch_vendor;
	mutex_unlock(&c->lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", s);
}
static DEVICE_ATTR_RO(touch_vendor);

static struct attribute *nt_attrs[] = {
	&dev_attr_touch_mode.attr,
	&dev_attr_touch_reset.attr,
	&dev_attr_palm_sensor.attr,
	&dev_attr_prox_sensor.attr,
	&dev_attr_fod_press_status.attr,
	&dev_attr_suspend_state.attr,
	&dev_attr_panel_vendor.attr,
	&dev_attr_touch_vendor.attr,
	NULL,
};
ATTRIBUTE_GROUPS(nt);

static int __init nothing_touch_init(void)
{
	struct nt_core *c;
	int ret;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	mutex_init(&c->lock);
	spin_lock_init(&c->ev_lock);

	c->cls = class_create(THIS_MODULE, "touch");
	if (IS_ERR(c->cls)) {
		ret = PTR_ERR(c->cls);
		goto err_free;
	}
	c->dev = device_create_with_groups(c->cls, NULL, MKDEV(0, 0), c,
					   nt_groups, "touch_dev");
	if (IS_ERR(c->dev)) {
		ret = PTR_ERR(c->dev);
		goto err_class;
	}
	if (!proc_create("nothing_touch_events", 0444, NULL, &nt_events_fops))
		pr_warn("could not create /proc/nothing_touch_events\n");

	WRITE_ONCE(nt, c);
	pr_info("touch feature framework ready\n");
	return 0;

err_class:
	class_destroy(c->cls);
err_free:
	kfree(c);
	return ret;
}

subsys_initcall(nothing_touch_init);

MODULE_DESCRIPTION("Nothing touch feature framework");
MODULE_LICENSE("GPL v2");