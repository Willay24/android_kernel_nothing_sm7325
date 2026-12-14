// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix BRL <-> nothing_touch glue.
 *
 * Mode -> backend mapping (what actually touches the IC):
 *   DOUBLE_TAP / AOD / FOD : no new IC command. They only flip bits of
 *       cd->gesture_type, which the existing suspend path already turns into
 *       the gesture command (0xA6, or 0x12 on Berlin-A) when the screen
 *       blanks. Same state as the legacy sysfs nodes double_tap / aod.
 *   GAME / PALM / CHARGER / REPORT_RATE : need a firmware command. The command
 *       numbers differ per firmware, so they are NOT hardcoded: they come from
 *       device tree and the mode stays unsupported (-EOPNOTSUPP) if absent.
 *       DT: nothing,cmd-game        = <on_cmd off_cmd>  (no payload byte)
 *           nothing,cmd-palm        = <cmd>             (1 payload byte 0/1)
 *           nothing,cmd-charger     = <cmd>             (1 payload byte 0/1)
 *           nothing,cmd-report-rate = <cmd max_value>   (1 payload byte)
 *   A DT command that collides with a command this driver already uses
 *   (see nt_reserved[]) is rejected at probe time.
 *
 * The IC is hard-reset on resume, so every cached non-default command mode is
 * re-sent from goodix_nt_restore(). Nothing is sent to the IC while the
 * driver is suspended; the value is cached and applied on resume.
 */
#include <linux/of.h>
#include <linux/slab.h>
#include <nothing_touch.h>

#include "goodix_ts_core.h"

/* commands already used elsewhere in this driver / by the ROM */
static const u8 nt_reserved[] = {
	0x00, 0x01,		/* rawdata (disabled code) */
	0x04, 0x05, 0x06, 0x07, 0x08,	/* config */
	0x09, 0x0A, 0x0B, 0x0C,	/* flash / isp */
	0x12, 0xA6,		/* gesture (Berlin-A / others) */
	0x81, 0x82, 0x84, 0x90,	/* sleep, rawdata */
};

struct nt_cmd {
	bool present;
	u8 cmd_on;
	u8 cmd_off;
	bool pair;		/* on/off are two commands, no payload */
	int max;
};

struct goodix_nt {
	struct goodix_ts_core *cd;
	struct nothing_touch_ops ops;
	struct mutex lock;
	struct nt_cmd cmd[NT_MODE_NUM];
	int val[NT_MODE_NUM];
};

static struct goodix_nt *g_nt;

static u32 nt_gesture_bit(int mode)
{
	switch (mode) {
	case NT_MODE_DOUBLE_TAP:
		return GESTURE_DOUBLE_TAP;
	case NT_MODE_AOD:
		return GESTURE_SINGLE_TAP;
#if GOODIX_ENABLE_GESTURE_FOD
	case NT_MODE_FOD:
		return GESTURE_FOD_PRESS;
#endif
	default:
		return 0;
	}
}

static int nt_send(struct goodix_nt *nt, int mode, int val)
{
	struct goodix_ts_core *cd = nt->cd;
	struct nt_cmd *c = &nt->cmd[mode];
	struct goodix_ts_cmd cmd = {};

	if (c->pair) {
		cmd.cmd = val ? c->cmd_on : c->cmd_off;
		cmd.len = 4;
	} else {
		cmd.cmd = c->cmd_on;
		cmd.data[0] = val;
		cmd.len = 5;
	}
	return cd->hw_ops->send_cmd(cd, &cmd);
}

static int nt_get_range(void *priv, int mode, int *min, int *max, int *def)
{
	struct goodix_nt *nt = priv;

	if (nt_gesture_bit(mode)) {
		*min = 0; *max = 1; *def = 0;
		return 0;
	}
	if (mode >= 0 && mode < NT_MODE_NUM && nt->cmd[mode].present) {
		*min = 0; *max = nt->cmd[mode].max; *def = 0;
		return 0;
	}
	return -EOPNOTSUPP;
}

static int nt_set_mode(void *priv, int mode, int val)
{
	struct goodix_nt *nt = priv;
	struct goodix_ts_core *cd = nt->cd;
	u32 bit = nt_gesture_bit(mode);
	int ret = 0;

	mutex_lock(&nt->lock);
	if (bit) {
		/* takes effect at next suspend; also what the IRQ path resends */
		if (val)
			cd->gesture_type |= bit;
		else
			cd->gesture_type &= ~bit;
		goto out;
	}
	nt->val[mode] = val;
	if (cd->init_stage < CORE_INIT_STAGE2 || atomic_read(&cd->suspended))
		goto out;	/* cached, applied on resume */
	ret = nt_send(nt, mode, val);
out:
	mutex_unlock(&nt->lock);
	return ret;
}

static int nt_get_mode(void *priv, int mode)
{
	struct goodix_nt *nt = priv;
	u32 bit = nt_gesture_bit(mode);

	if (bit)
		return !!(nt->cd->gesture_type & bit);
	if (mode >= 0 && mode < NT_MODE_NUM && nt->cmd[mode].present)
		return nt->val[mode];
	return -EOPNOTSUPP;
}

/* called by goodix_ts_resume() after the IC was reset */
void goodix_nt_restore(struct goodix_ts_core *cd)
{
	struct goodix_nt *nt = g_nt;
	int m;

	if (!nt || nt->cd != cd)
		return;
	mutex_lock(&nt->lock);
	for (m = 0; m < NT_MODE_NUM; m++) {
		if (!nt->cmd[m].present || !nt->val[m])
			continue;	/* IC is at default after reset */
		if (nt_send(nt, m, nt->val[m]))
			ts_err(cd->bus->dev, "nothing_touch: restore %d failed", m);
	}
	mutex_unlock(&nt->lock);
}

static bool nt_cmd_ok(struct device *dev, const char *prop, u32 cmd)
{
	int i;

	if (cmd > 0xFF)
		return false;
	for (i = 0; i < ARRAY_SIZE(nt_reserved); i++) {
		if (nt_reserved[i] == cmd) {
			ts_err(dev, "nothing_touch: %s cmd 0x%02x collides with a command already used by the driver, ignored",
			       prop, cmd);
			return false;
		}
	}
	return true;
}

static void nt_parse_dt(struct goodix_nt *nt)
{
	struct device *dev = nt->cd->bus->dev;
	struct device_node *np = dev->of_node;
	u32 v[2];

	if (!np)
		return;

	if (!of_property_read_u32_array(np, "nothing,cmd-game", v, 2) &&
	    nt_cmd_ok(dev, "game-on", v[0]) && nt_cmd_ok(dev, "game-off", v[1]) &&
	    v[0] != v[1]) {
		nt->cmd[NT_MODE_GAME] = (struct nt_cmd){ true, v[0], v[1], true, 1 };
	}
	if (!of_property_read_u32(np, "nothing,cmd-palm", &v[0]) &&
	    nt_cmd_ok(dev, "palm", v[0]))
		nt->cmd[NT_MODE_PALM] = (struct nt_cmd){ true, v[0], 0, false, 1 };
	if (!of_property_read_u32(np, "nothing,cmd-charger", &v[0]) &&
	    nt_cmd_ok(dev, "charger", v[0]))
		nt->cmd[NT_MODE_CHARGER] = (struct nt_cmd){ true, v[0], 0, false, 1 };
	if (!of_property_read_u32_array(np, "nothing,cmd-report-rate", v, 2) &&
	    nt_cmd_ok(dev, "report-rate", v[0]) && v[1] >= 1 && v[1] <= 0xFF)
		nt->cmd[NT_MODE_REPORT_RATE] =
			(struct nt_cmd){ true, v[0], 0, false, v[1] };
}

int goodix_nt_init(struct goodix_ts_core *cd)
{
	struct goodix_nt *nt;
	int ret;

	nt = kzalloc(sizeof(*nt), GFP_KERNEL);
	if (!nt)
		return -ENOMEM;
	nt->cd = cd;
	mutex_init(&nt->lock);
	nt_parse_dt(nt);

	nt->ops.priv = nt;
	nt->ops.set_mode = nt_set_mode;
	nt->ops.get_mode = nt_get_mode;
	nt->ops.get_range = nt_get_range;
	nt->ops.touch_vendor = "goodix";
	nt->ops.panel_vendor = "nothing";

	ret = nothing_touch_register(&nt->ops);
	if (ret) {
		ts_err(cd->bus->dev, "nothing_touch register failed %d", ret);
		kfree(nt);
		return ret;
	}
	g_nt = nt;
	return 0;
}

void goodix_nt_exit(struct goodix_ts_core *cd)
{
	struct goodix_nt *nt = g_nt;

	if (!nt || nt->cd != cd)
		return;
	nothing_touch_unregister(&nt->ops);	/* no callbacks after this */
	g_nt = NULL;
	kfree(nt);
}
