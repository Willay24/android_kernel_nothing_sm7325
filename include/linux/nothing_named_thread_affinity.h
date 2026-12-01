/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_NOTHING_NAMED_THREAD_AFFINITY_H
#define _LINUX_NOTHING_NAMED_THREAD_AFFINITY_H

#include <linux/types.h>

struct task_struct;
struct cpumask;

#ifdef CONFIG_NOTHING_NAMED_THREAD_AFFINITY
int nt_named_thread_affinity_init(void);

/* kernel/sys.c: end of prctl() */
void nt_named_thread_affinity_on_prctl(int option, struct task_struct *p);

/* kernel/sched/core.c: start of sched_setaffinity(); true => ignore request */
bool nt_named_thread_affinity_skip_setaffinity(struct task_struct *p,
					       const struct cpumask *in_mask);
#else
static inline int nt_named_thread_affinity_init(void) { return 0; }
static inline void nt_named_thread_affinity_on_prctl(int option,
						     struct task_struct *p) { }
static inline bool nt_named_thread_affinity_skip_setaffinity(struct task_struct *p,
							      const struct cpumask *in_mask)
{
	return false;
}
#endif /* CONFIG_NOTHING_NAMED_THREAD_AFFINITY */

#endif /* _LINUX_NOTHING_NAMED_THREAD_AFFINITY_H */
