/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __TOUCHPANEL_EVENT_NOTIFY_H
#define __TOUCHPANEL_EVENT_NOTIFY_H

#include <linux/errno.h>
#include <linux/notifier.h>

struct touchpanel_coordinate {
	int x;
	int y;
};

typedef enum {
	TOUCHPANEL_EVENT_NOTIFIER_EVENT_FINGER_DOWN,
	TOUCHPANEL_EVENT_NOTIFIER_EVENT_FINGER_UP,
} touchpanel_event_status;

#if IS_ENABLED(CONFIG_NT_TOUCH_NOTIFIER)
int touchpanel_event_register_client(struct notifier_block *nb);
int touchpanel_event_unregister_client(struct notifier_block *nb);
int touchpanel_event_call_notifier(unsigned long val, void *data);
#else
static inline int touchpanel_event_register_client(struct notifier_block *nb)
{
	return -EOPNOTSUPP;
}

static inline int touchpanel_event_unregister_client(struct notifier_block *nb)
{
	return -EOPNOTSUPP;
}

static inline int touchpanel_event_call_notifier(unsigned long val, void *data)
{
	return 0;
}
#endif

#endif	/* __TOUCHPANEL_EVENT_NOTIFY_H */