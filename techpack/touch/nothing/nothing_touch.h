#ifndef _NOTHING_TOUCH_H_
#define _NOTHING_TOUCH_H_

#include <linux/types.h>

enum nothing_touch_mode {
	NT_MODE_GAME = 0,
	NT_MODE_ACTIVE,
	NT_MODE_UP_THRESHOLD,
	NT_MODE_TOLERANCE,
	NT_MODE_EDGE_FILTER,
	NT_MODE_ORIENTATION,
	NT_MODE_REPORT_RATE,
	NT_MODE_FOD,
	NT_MODE_AOD,
	NT_MODE_DOUBLE_TAP,
	NT_MODE_PALM,
	NT_MODE_CHARGER,
	NT_MODE_NUM
};

enum nothing_touch_power {
	NT_POWER_RESUMED = 0,
	NT_POWER_SUSPENDED = 1,
	NT_POWER_GESTURE_SUSPEND = 2,
};

enum nothing_touch_event {
	NT_EV_DOWN = 0,
	NT_EV_UP,
	NT_EV_GESTURE,
	NT_EV_PALM,
	NT_EV_PROX,
	NT_EV_FOD,
	NT_EV_SUSPEND,
	NT_EV_RESUME,
	NT_EV_IRQ_ERR,
};

struct nothing_touch_ops {
	int (*set_mode)(void *priv, int mode, int val);
	int (*get_mode)(void *priv, int mode);
	int (*get_range)(void *priv, int mode, int *min, int *max, int *def);
	int (*reset_mode)(void *priv, int mode);
	void *priv;
	const char *panel_vendor;
	const char *touch_vendor;
};

#ifdef CONFIG_TOUCHSCREEN_NOTHING_TOUCHFEATURE

int nothing_touch_register(const struct nothing_touch_ops *ops);
void nothing_touch_unregister(const struct nothing_touch_ops *ops);

void nothing_touch_update_palm(int value);
void nothing_touch_update_prox(int value);
void nothing_touch_update_fod(int pressed);
void nothing_touch_set_suspend_state(int state);
void nothing_touch_log_event(int type, int slot, int a, int b);

#else

static inline int nothing_touch_register(const struct nothing_touch_ops *ops)
{ return 0; }
static inline void nothing_touch_unregister(const struct nothing_touch_ops *ops) {}
static inline void nothing_touch_update_palm(int value) {}
static inline void nothing_touch_update_prox(int value) {}
static inline void nothing_touch_update_fod(int pressed) {}
static inline void nothing_touch_set_suspend_state(int state) {}
static inline void nothing_touch_log_event(int type, int slot, int a, int b) {}

#endif
#endif