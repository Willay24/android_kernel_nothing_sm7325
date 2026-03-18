/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SCHED_BORE_H
#define _LINUX_SCHED_BORE_H

#include <linux/sched.h>
#include <linux/jump_label.h>

#ifdef CONFIG_SCHED_BORE
#define SCHED_BORE_AUTHOR	"Masahito Suzuki"
#define SCHED_BORE_PROGNAME	"BORE CPU Scheduler modification"
#define SCHED_BORE_VERSION	"6.8.0"

extern u8   __read_mostly sched_bore;
extern u8   __read_mostly sched_burst_inherit_type;
extern u8   __read_mostly sched_burst_smoothness;
extern u8   __read_mostly sched_burst_penalty_offset;
extern uint __read_mostly sched_burst_penalty_scale;
extern uint __read_mostly sched_burst_cache_lifetime;
extern u8   __read_mostly sched_burst_protect_slice_lv;

DECLARE_STATIC_KEY_TRUE(sched_bore_key);
DECLARE_STATIC_KEY_TRUE(sched_burst_protect_slice_cond_key);
DECLARE_STATIC_KEY_FALSE(sched_burst_protect_slice_prefer_key);

static inline u8 bore_score(struct task_struct *p)
{
	return p->bore.penalty >> 8;
}

extern u8   effective_prio_bore_from(struct task_struct *p, int prio);
extern u8   effective_prio_bore(struct task_struct *p);
extern void update_curr_bore(struct task_struct *p, u64 delta_exec);
extern void restart_burst_bore(struct task_struct *p);
extern void restart_burst_rescale_deadline_bore(struct task_struct *p);
extern void task_fork_bore(struct task_struct *p, struct task_struct *parent,
			   u64 clone_flags, u64 now);
extern void sched_init_bore(void);
extern void reset_task_bore(struct task_struct *p);
#endif /* CONFIG_SCHED_BORE */

#endif /* _LINUX_SCHED_BORE_H */
