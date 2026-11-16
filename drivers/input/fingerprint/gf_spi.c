// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * TEE driver for goodix fingerprint sensor
 * Copyright (C) 2016 Goodix
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pm_wakeup.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <net/netlink.h>
#include <net/sock.h>
#include <drm/drm_panel.h>
#include <linux/soc/qcom/panel_event_notifier.h>

#define GF_DEV_NAME		"goodix_fp"
#define GF_CHRDEV_NAME		"goodix_fp_spi"
#define GF_INPUT_NAME		"qwerty"

#define GF_WAKE_MS		500
#define GF_RESET_LOW_US		11000
#define GF_RESET_HIGH_MS	3

#define GF_NETLINK_PROTO	25
#define GF_NETLINK_LEN		32
#define GF_NET_EVENT_IRQ	1
#define GF_NET_EVENT_FB_BLACK	2
#define GF_NET_EVENT_FB_UNBLACK	3

enum gf_nav_event {
	GF_NAV_NONE = 0,
	GF_NAV_FINGER_UP,
	GF_NAV_FINGER_DOWN,
	GF_NAV_UP,
	GF_NAV_DOWN,
	GF_NAV_LEFT,
	GF_NAV_RIGHT,
	GF_NAV_CLICK,
	GF_NAV_HEAVY,
	GF_NAV_LONG_PRESS,
	GF_NAV_DOUBLE_CLICK,
};

enum gf_key_event {
	GF_KEY_NONE = 0,
	GF_KEY_HOME,
	GF_KEY_POWER,
	GF_KEY_MENU,
	GF_KEY_BACK,
	GF_KEY_CAMERA,
};

struct gf_key {
	enum gf_key_event key;
	u32 value;
};

struct gf_ioc_chip_info {
	u8 vendor_id;
	u8 mode;
	u8 operation;
	u8 reserved[5];
};

#define GF_IOC_MAGIC		'g'
#define GF_IOC_INIT		_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT		_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET		_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ	_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ	_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK	_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK	_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER	_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER	_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_INPUT_KEY_EVENT	_IOW(GF_IOC_MAGIC, 9, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE	_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO	_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE		_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO	_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT	_IOW(GF_IOC_MAGIC, 14, enum gf_nav_event)

struct gf_dev {
	struct device *dev;
	struct input_dev *input;
	struct wakeup_source *ws;
	void *notifier_cookie;
	struct mutex lock;
	unsigned int users;
	int reset_gpio;
	int irq_gpio;
	int power_gpio;
	int irq;
	bool irq_requested;
	bool irq_enabled;
};

static struct gf_dev gf = {
	.lock = __MUTEX_INITIALIZER(gf.lock),
};

static struct class *gf_class;
static int gf_major;
static struct sock *gf_nl_sk;
static u32 gf_nl_pid;

static const u16 gf_key_codes[] = {
	KEY_HOME, KEY_MENU, KEY_BACK, KEY_POWER, KEY_CAMERA,
	KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
	KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_SEARCH, KEY_CHAT,
};

static const u16 gf_nav_codes[] = {
	[GF_NAV_UP]		= KEY_UP,
	[GF_NAV_DOWN]		= KEY_DOWN,
	[GF_NAV_LEFT]		= KEY_LEFT,
	[GF_NAV_RIGHT]		= KEY_RIGHT,
	[GF_NAV_CLICK]		= KEY_VOLUMEDOWN,
	[GF_NAV_HEAVY]		= KEY_CHAT,
	[GF_NAV_LONG_PRESS]	= KEY_SEARCH,
	[GF_NAV_DOUBLE_CLICK]	= KEY_VOLUMEUP,
};

static void gf_netlink_send(u8 event)
{
	u32 pid = READ_ONCE(gf_nl_pid);
	struct nlmsghdr *nlh;
	struct sk_buff *skb;

	if (!gf_nl_sk || !pid)
		return;

	skb = nlmsg_new(GF_NETLINK_LEN, GFP_KERNEL);
	if (!skb)
		return;

	nlh = nlmsg_put(skb, 0, 0, 0, GF_NETLINK_LEN, 0);
	if (!nlh) {
		nlmsg_free(skb);
		return;
	}

	memset(nlmsg_data(nlh), 0, GF_NETLINK_LEN);
	*(u8 *)nlmsg_data(nlh) = event;
	netlink_unicast(gf_nl_sk, skb, pid, MSG_DONTWAIT);
}

static void gf_netlink_recv(struct sk_buff *skb)
{
	if (skb->len >= NLMSG_HDRLEN)
		WRITE_ONCE(gf_nl_pid, nlmsg_hdr(skb)->nlmsg_pid);
}

static irqreturn_t gf_irq_thread(int irq, void *data)
{
	struct gf_dev *gf_dev = data;

	pm_wakeup_ws_event(gf_dev->ws, GF_WAKE_MS, true);
	gf_netlink_send(GF_NET_EVENT_IRQ);

	return IRQ_HANDLED;
}

static int gf_irq_setup(struct gf_dev *gf_dev)
{
	int ret;

	if (gf_dev->irq_requested)
		return 0;

	ret = request_threaded_irq(gf_dev->irq, NULL, gf_irq_thread,
				   IRQF_TRIGGER_RISING | IRQF_ONESHOT,
				   "gf", gf_dev);
	if (ret)
		return ret;

	enable_irq_wake(gf_dev->irq);
	gf_dev->irq_requested = true;
	gf_dev->irq_enabled = true;

	return 0;
}

static void gf_irq_release(struct gf_dev *gf_dev)
{
	if (!gf_dev->irq_requested)
		return;

	disable_irq_wake(gf_dev->irq);
	free_irq(gf_dev->irq, gf_dev);
	gf_dev->irq_requested = false;
	gf_dev->irq_enabled = false;
}

static void gf_irq_set(struct gf_dev *gf_dev, bool enable)
{
	if (!gf_dev->irq_requested || gf_dev->irq_enabled == enable)
		return;

	if (enable)
		enable_irq(gf_dev->irq);
	else
		disable_irq(gf_dev->irq);

	gf_dev->irq_enabled = enable;
}

static void gf_power(struct gf_dev *gf_dev, bool on)
{
	gpio_set_value_cansleep(gf_dev->power_gpio, on);
}

static void gf_reset(struct gf_dev *gf_dev)
{
	gpio_set_value_cansleep(gf_dev->reset_gpio, 0);
	usleep_range(GF_RESET_LOW_US, GF_RESET_LOW_US + 100);
	gpio_set_value_cansleep(gf_dev->reset_gpio, 1);
	usleep_range(GF_RESET_HIGH_MS * USEC_PER_MSEC,
		     GF_RESET_HIGH_MS * USEC_PER_MSEC + 100);
}

static void gf_panel_event(enum panel_event_notifier_tag tag,
			   struct panel_event_notification *notification,
			   void *data)
{
	/* report before the panel changes state */
	if (!notification || !notification->notif_data.early_trigger)
		return;

	switch (notification->notif_type) {
	case DRM_PANEL_EVENT_UNBLANK:
		gf_netlink_send(GF_NET_EVENT_FB_UNBLACK);
		break;
	case DRM_PANEL_EVENT_BLANK:
		gf_netlink_send(GF_NET_EVENT_FB_BLACK);
		break;
	default:
		break;
	}
}

static struct drm_panel *gf_find_panel(struct device_node *np)
{
	struct device_node *node;
	struct drm_panel *panel;
	int count, i;

	count = of_count_phandle_with_args(np, "panel", NULL);
	for (i = 0; i < count; i++) {
		node = of_parse_phandle(np, "panel", i);
		panel = of_drm_find_panel(node);
		of_node_put(node);
		if (!IS_ERR(panel))
			return panel;
	}

	return NULL;
}

static void gf_panel_register(struct gf_dev *gf_dev)
{
	struct drm_panel *panel = gf_find_panel(gf_dev->dev->of_node);
	void *cookie;

	if (!panel) {
		dev_warn(gf_dev->dev, "no panel found\n");
		return;
	}

	cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
			PANEL_EVENT_NOTIFIER_CLIENT_FINGERPRINT,
			panel, gf_panel_event, gf_dev);
	if (IS_ERR_OR_NULL(cookie)) {
		dev_warn(gf_dev->dev, "no panel notifier: %ld\n",
			 PTR_ERR(cookie));
		return;
	}

	gf_dev->notifier_cookie = cookie;
}

static void gf_panel_unregister(struct gf_dev *gf_dev)
{
	if (!gf_dev->notifier_cookie)
		return;

	panel_event_notifier_unregister(gf_dev->notifier_cookie);
	gf_dev->notifier_cookie = NULL;
}

static void gf_report_click(struct gf_dev *gf_dev, unsigned int code)
{
	input_report_key(gf_dev->input, code, 1);
	input_sync(gf_dev->input);
	input_report_key(gf_dev->input, code, 0);
	input_sync(gf_dev->input);
}

static void gf_key_input(struct gf_dev *gf_dev, const struct gf_key *key)
{
	switch (key->key) {
	case GF_KEY_HOME:
		input_report_key(gf_dev->input, KEY_HOME, key->value);
		input_sync(gf_dev->input);
		break;
	case GF_KEY_POWER:
		if (key->value == 1)
			gf_report_click(gf_dev, KEY_POWER);
		break;
	case GF_KEY_CAMERA:
		if (key->value == 1)
			gf_report_click(gf_dev, KEY_CAMERA);
		break;
	default:
		break;
	}
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf_dev = filp->private_data;
	void __user *uarg = (void __user *)arg;
	struct gf_ioc_chip_info info;
	enum gf_nav_event nav;
	struct gf_key key;
	long ret = 0;

	if (_IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENODEV;

	mutex_lock(&gf_dev->lock);

	switch (cmd) {
	case GF_IOC_INIT:
		if (put_user((u8)GF_NETLINK_PROTO, (u8 __user *)uarg))
			ret = -EFAULT;
		break;
	case GF_IOC_RESET:
		gf_reset(gf_dev);
		break;
	case GF_IOC_ENABLE_IRQ:
		gf_irq_set(gf_dev, true);
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_irq_set(gf_dev, false);
		break;
	case GF_IOC_ENABLE_POWER:
		gf_power(gf_dev, true);
		break;
	case GF_IOC_DISABLE_POWER:
		gf_power(gf_dev, false);
		break;
	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&key, uarg, sizeof(key)))
			ret = -EFAULT;
		else
			gf_key_input(gf_dev, &key);
		break;
	case GF_IOC_NAV_EVENT:
		if (copy_from_user(&nav, uarg, sizeof(nav)))
			ret = -EFAULT;
		else if ((unsigned int)nav < ARRAY_SIZE(gf_nav_codes) &&
			 gf_nav_codes[nav])
			gf_report_click(gf_dev, gf_nav_codes[nav]);
		break;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, uarg, sizeof(info)))
			ret = -EFAULT;
		break;
	case GF_IOC_REMOVE:
		gf_irq_release(gf_dev);
		break;
	case GF_IOC_EXIT:
	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_GET_FW_INFO:
		break;
	default:
		dev_dbg(gf_dev->dev, "unsupported cmd 0x%x\n", cmd);
		break;
	}

	mutex_unlock(&gf_dev->lock);

	return ret;
}

#ifdef CONFIG_COMPAT
static long gf_compat_ioctl(struct file *filp, unsigned int cmd,
			    unsigned long arg)
{
	return gf_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev = &gf;
	int ret;

	mutex_lock(&gf_dev->lock);

	if (!gf_dev->dev) {
		ret = -ENODEV;
		goto unlock;
	}

	if (!gf_dev->users)
		gf_power(gf_dev, true);

	ret = gf_irq_setup(gf_dev);
	if (ret) {
		dev_err(gf_dev->dev, "failed to request irq: %d\n", ret);
		if (!gf_dev->users)
			gf_power(gf_dev, false);
		goto unlock;
	}

	if (!gf_dev->users++)
		gf_panel_register(gf_dev);

	filp->private_data = gf_dev;
	nonseekable_open(inode, filp);
unlock:
	mutex_unlock(&gf_dev->lock);

	return ret;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev = filp->private_data;

	mutex_lock(&gf_dev->lock);
	if (!--gf_dev->users) {
		gf_panel_unregister(gf_dev);
		gf_irq_release(gf_dev);
		gpio_set_value_cansleep(gf_dev->reset_gpio, 0);
		gf_power(gf_dev, false);
	}
	mutex_unlock(&gf_dev->lock);

	return 0;
}

static const struct file_operations gf_fops = {
	.owner		= THIS_MODULE,
	.open		= gf_open,
	.release	= gf_release,
	.unlocked_ioctl	= gf_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= gf_compat_ioctl,
#endif
};

static int gf_request_gpio(struct device *dev, const char *prop,
			   unsigned long flags, const char *label)
{
	int gpio, ret;

	gpio = of_get_named_gpio(dev->of_node, prop, 0);
	if (!gpio_is_valid(gpio)) {
		dev_err(dev, "invalid %s: %d\n", prop, gpio);
		return gpio < 0 ? gpio : -EINVAL;
	}

	ret = devm_gpio_request_one(dev, gpio, flags, label);
	if (ret) {
		dev_err(dev, "failed to request %s: %d\n", prop, ret);
		return ret;
	}

	return gpio;
}

static int gf_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct gf_dev *gf_dev = &gf;
	struct device *cdev;
	int i, ret;

	gf_dev->reset_gpio = gf_request_gpio(dev, "fp-gpio-reset",
					     GPIOF_OUT_INIT_LOW,
					     "goodix_reset");
	if (gf_dev->reset_gpio < 0)
		return gf_dev->reset_gpio;

	gf_dev->irq_gpio = gf_request_gpio(dev, "fp-gpio-irq", GPIOF_IN,
					   "goodix_irq");
	if (gf_dev->irq_gpio < 0)
		return gf_dev->irq_gpio;

	gf_dev->power_gpio = gf_request_gpio(dev, "fp-gpio-power",
					     GPIOF_OUT_INIT_LOW,
					     "goodix_power");
	if (gf_dev->power_gpio < 0)
		return gf_dev->power_gpio;

	gf_dev->irq = gpio_to_irq(gf_dev->irq_gpio);
	if (gf_dev->irq < 0)
		return gf_dev->irq;

	gf_dev->input = devm_input_allocate_device(dev);
	if (!gf_dev->input)
		return -ENOMEM;

	gf_dev->input->name = GF_INPUT_NAME;
	for (i = 0; i < ARRAY_SIZE(gf_key_codes); i++)
		input_set_capability(gf_dev->input, EV_KEY, gf_key_codes[i]);

	ret = input_register_device(gf_dev->input);
	if (ret)
		return ret;

	gf_dev->ws = wakeup_source_register(dev, "fp_ws");
	if (!gf_dev->ws)
		return -ENOMEM;

	mutex_lock(&gf_dev->lock);
	gf_dev->dev = dev;
	mutex_unlock(&gf_dev->lock);

	cdev = device_create(gf_class, dev, MKDEV(gf_major, 0), gf_dev,
			     GF_DEV_NAME);
	if (IS_ERR(cdev)) {
		gf_dev->dev = NULL;
		wakeup_source_unregister(gf_dev->ws);
		return PTR_ERR(cdev);
	}

	return 0;
}

static int gf_remove(struct spi_device *spi)
{
	struct gf_dev *gf_dev = &gf;

	device_destroy(gf_class, MKDEV(gf_major, 0));

	mutex_lock(&gf_dev->lock);
	gf_panel_unregister(gf_dev);
	gf_irq_release(gf_dev);
	gf_dev->dev = NULL;
	mutex_unlock(&gf_dev->lock);

	wakeup_source_unregister(gf_dev->ws);

	return 0;
}

static const struct of_device_id gf_match_table[] = {
	{ .compatible = "goodix,fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, gf_match_table);

static struct spi_driver gf_driver = {
	.driver = {
		.name			= GF_DEV_NAME,
		.of_match_table		= gf_match_table,
		.suppress_bind_attrs	= true,
	},
	.probe	= gf_probe,
	.remove	= gf_remove,
};

static int __init gf_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = gf_netlink_recv,
	};
	int ret;

	gf_major = register_chrdev(0, GF_CHRDEV_NAME, &gf_fops);
	if (gf_major < 0)
		return gf_major;

	gf_class = class_create(THIS_MODULE, GF_DEV_NAME);
	if (IS_ERR(gf_class)) {
		ret = PTR_ERR(gf_class);
		goto err_chrdev;
	}

	gf_nl_sk = netlink_kernel_create(&init_net, GF_NETLINK_PROTO, &cfg);
	if (!gf_nl_sk) {
		ret = -ENOMEM;
		goto err_class;
	}

	ret = spi_register_driver(&gf_driver);
	if (ret)
		goto err_netlink;

	return 0;

err_netlink:
	netlink_kernel_release(gf_nl_sk);
err_class:
	class_destroy(gf_class);
err_chrdev:
	unregister_chrdev(gf_major, GF_CHRDEV_NAME);
	return ret;
}
module_init(gf_init);

static void __exit gf_exit(void)
{
	spi_unregister_driver(&gf_driver);
	netlink_kernel_release(gf_nl_sk);
	class_destroy(gf_class);
	unregister_chrdev(gf_major, GF_CHRDEV_NAME);
}
module_exit(gf_exit);

MODULE_AUTHOR("Jiangtao Yi <yijiangtao@goodix.com>");
MODULE_AUTHOR("Jandy Gou <gouqingsong@goodix.com>");
MODULE_DESCRIPTION("goodix fingerprint sensor device driver");
MODULE_LICENSE("GPL");