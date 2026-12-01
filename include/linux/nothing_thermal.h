/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Nothing thermal: in-kernel API shared by the virtual NTC driver
 * (drivers/nothing_thermal/nothing_virtual_ntc.c) and the thermal control
 * interface (drivers/thermal/nothing_thermal_interface.c).
 */
#ifndef _LINUX_NOTHING_THERMAL_H
#define _LINUX_NOTHING_THERMAL_H

#include <linux/errno.h>
#include <linux/notifier.h>
#include <linux/types.h>

/*
 * Virtual NTC sensor ids. They match the DT node names (shell_front,
 * shell_frame, shell_back, shell_max) and the index that userspace writes to
 * /sys/class/virtual_temp/shell/data ("<id> <temp in mC>").
 */
enum nothing_shell_id {
	NT_SHELL_FRONT = 0,
	NT_SHELL_FRAME,
	NT_SHELL_BACK,
	NT_SHELL_MAX,		/* sensor 3: "shell_max", the HAL's aggregate */
	NT_SHELL_NR,
};

/* Notifier action: a virtual NTC temperature changed */
#define NOTHING_NTC_TEMP_UPDATE		1

/**
 * struct nothing_ntc_event - payload of NOTHING_NTC_TEMP_UPDATE
 * @id:		sensor that changed (enum nothing_shell_id)
 * @temp:	its new temperature in milli-Celsius
 * @max_temp:	hottest of all virtual sensors in milli-Celsius
 *
 * The chain is blocking: callbacks run in process context (the sysfs write
 * of the thermal HAL) and must not take long.
 */
struct nothing_ntc_event {
	unsigned int id;
	int temp;
	int max_temp;
};

#if IS_REACHABLE(CONFIG_NOTHING_VIRTUAL_NTC)
int nothing_virtual_ntc_get_temp(unsigned int id, int *temp);
int nothing_virtual_ntc_get_max_temp(int *temp);
int nothing_virtual_ntc_register_notifier(struct notifier_block *nb);
int nothing_virtual_ntc_unregister_notifier(struct notifier_block *nb);
#else
static inline int nothing_virtual_ntc_get_temp(unsigned int id, int *temp)
{
	return -ENODEV;
}
static inline int nothing_virtual_ntc_get_max_temp(int *temp)
{
	return -ENODEV;
}
static inline int nothing_virtual_ntc_register_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}
static inline int nothing_virtual_ntc_unregister_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_NOTHING_THERMAL_H */
