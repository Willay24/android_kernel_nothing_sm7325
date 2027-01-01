/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_NOTHING_PERFORMANCE_H
#define _LINUX_NOTHING_PERFORMANCE_H

#include <linux/cpumask.h>
#include <linux/sched.h>

#ifdef CONFIG_NOTHING_NAMED_THREAD_AFFINITY
/* A thread named itself with PR_SET_NAME */
void nt_affinity_on_set_name(struct task_struct *p);
/* True if this thread's affinity is pinned by policy */
bool nt_affinity_skip_setaffinity(struct task_struct *p, const struct cpumask *in_mask);
#else
static inline void nt_affinity_on_set_name(struct task_struct *p) { }
static inline bool nt_affinity_skip_setaffinity(struct task_struct *p,
						const struct cpumask *in_mask)
{
	return false;
}
#endif

#endif
