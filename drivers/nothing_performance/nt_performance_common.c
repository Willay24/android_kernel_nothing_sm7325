// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include "nt_performance_print.h"
#if IS_ENABLED(CONFIG_NOTHING_NAMED_THREAD_AFFINITY)
#include "nothing_named_thread_affinity.h"
#endif

static int __init nt_performance_init(void)
{
#if IS_ENABLED(CONFIG_NOTHING_NAMED_THREAD_AFFINITY)
	return nt_named_thread_affinity_init();
#else
	return 0;
#endif
}
late_initcall(nt_performance_init);
