#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include <linux/nothing_named_thread_affinity.h>

#include "nt_performance_print.h"

/*
 * No vendor hooks :features are called directly
 */
static int __init nt_performance_init(void)
{
	int ret;

	pr_info("Module init");

	ret = nt_named_thread_affinity_init();
	if (ret)
		pr_err("named thread affinity init failed: %d", ret);

	return ret;
}
module_init(nt_performance_init);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("<BSP_CORE@nothing.tech>");
MODULE_DESCRIPTION("NOTHING PERFORMANCE COMMON");