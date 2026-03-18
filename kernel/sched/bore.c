// SPDX-License-Identifier: GPL-2.0
/*
 *  Burst-Oriented Response Enhancer (BORE) CPU Scheduler
 *  Copyright (C) 2021-2025 Masahito Suzuki <firelzrd@gmail.com>
 *
 *  BORE 6.8.0, adapted to the 5.4 flat-hierarchy EEVDF backport.
 */
#include <linux/sched/bore.h>
#include <linux/sysctl.h>
#include "sched.h"

DEFINE_STATIC_KEY_TRUE(sched_bore_key);
DEFINE_STATIC_KEY_TRUE(sched_burst_protect_slice_cond_key);
DEFINE_STATIC_KEY_FALSE(sched_burst_protect_slice_prefer_key);
static DEFINE_STATIC_KEY_TRUE(sched_burst_inherit_key);
static DEFINE_STATIC_KEY_TRUE(sched_burst_ancestor_key);

u8   __read_mostly sched_bore                   = 1;
u8   __read_mostly sched_burst_inherit_type     = 2;
u8   __read_mostly sched_burst_smoothness       = 1;
u8   __read_mostly sched_burst_penalty_offset   = 24;
uint __read_mostly sched_burst_penalty_scale    = 1536;
uint __read_mostly sched_burst_cache_lifetime   = 75000000;
u8   __read_mostly sched_burst_protect_slice_lv = 1;

#define BORE_MAX_PRIO			39
#define MAX_BURST_PENALTY		((40U << 8) - 1)
#define BURST_CACHE_SAMPLE_LIMIT	63
#define BURST_CACHE_SCAN_LIMIT		(BURST_CACHE_SAMPLE_LIMIT * 2)

static u32 bore_reciprocal_lut[BURST_CACHE_SAMPLE_LIMIT + 1];

static inline u32 log2p1_u64_u32fp(u64 v, u8 fp)
{
	int clz, exponent;
	u32 mantissa;

	if (unlikely(!v))
		return 0;

	clz = __builtin_clzll(v);
	exponent = 64 - clz;
	mantissa = (u32)((v << clz) << 1 >> (64 - fp));

	return exponent << fp | mantissa;
}

static inline u32 calc_burst_penalty(u64 burst_time)
{
	u32 greed = log2p1_u64_u32fp(burst_time, 8);
	u32 tolerance = sched_burst_penalty_offset << 8;
	s32 diff = (s32)(greed - tolerance);
	u32 penalty = diff > 0 ? diff : 0;
	u32 scaled = penalty * sched_burst_penalty_scale >> 10;

	return min_t(u32, scaled, MAX_BURST_PENALTY);
}

static inline u64 rescale_slice(u64 delta, u8 old_prio, u8 new_prio)
{
	u64 unscaled = mul_u64_u32_shr(delta, sched_prio_to_weight[old_prio], 10);

	return mul_u64_u32_shr(unscaled, sched_prio_to_wmult[new_prio], 22);
}

/* Rises are smoothed, drops take effect immediately. */
static inline u32 binary_smooth(u32 new, u32 old)
{
	u32 shift = sched_burst_smoothness;

	if (new <= old)
		return new;

	return old + ((new - old + (1U << shift) - 1) >> shift);
}

u8 effective_prio_bore_from(struct task_struct *p, int prio)
{
	if (static_branch_likely(&sched_bore_key))
		prio += bore_score(p);

	return (u8)clamp_t(int, prio, 0, BORE_MAX_PRIO);
}

u8 effective_prio_bore(struct task_struct *p)
{
	return effective_prio_bore_from(p, p->static_prio - MAX_RT_PRIO);
}

static void update_penalty(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;
	u8 prev_prio, new_prio;

	prev_prio = effective_prio_bore(p);

	if (p->flags & PF_KTHREAD)
		ctx->penalty = 0;
	else
		ctx->penalty = max_t(u16, ctx->curr_penalty, ctx->prev_penalty);

	new_prio = effective_prio_bore(p);
	if (new_prio != prev_prio)
		reweight_task_bore(p, new_prio);
}

/* Called with the rq lock held, after @p's vruntime has been advanced. */
void update_curr_bore(struct task_struct *p, u64 delta_exec)
{
	struct bore_ctx *ctx = &p->bore;

	if (ctx->stop_update)
		return;

	ctx->burst_time += delta_exec;
	ctx->curr_penalty = calc_burst_penalty(ctx->burst_time);

	if (ctx->curr_penalty <= ctx->prev_penalty)
		return;

	ctx->stop_update = true;
	update_penalty(p);
	ctx->stop_update = false;
}

void restart_burst_bore(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;

	ctx->prev_penalty = binary_smooth(ctx->curr_penalty, ctx->prev_penalty);
	ctx->curr_penalty = 0;
	ctx->burst_time = 0;
	update_penalty(p);
}

void restart_burst_rescale_deadline_bore(struct task_struct *p)
{
	struct sched_entity *se = &p->se;
	s64 vremain = se->deadline - se->vruntime;
	u8 old_prio, new_prio;
	u64 vscaled;

	old_prio = effective_prio_bore(p);
	restart_burst_bore(p);
	new_prio = effective_prio_bore(p);

	if (old_prio > new_prio) {
		vscaled = rescale_slice(vremain < 0 ? -vremain : vremain,
					old_prio, new_prio);
		if (unlikely(vremain < 0))
			se->deadline = se->vruntime - vscaled;
		else
			se->deadline = se->vruntime + vscaled;
	}
}

static inline bool task_is_bore_eligible(struct task_struct *p)
{
	return p && p->sched_class == &fair_sched_class && !p->exit_state;
}

/*
 * The inheritance helpers below run from copy_process() with tasklist_lock
 * write-held, so the ->children lists are stable. This avoids having to turn
 * the ->sibling list into an RCU list on this kernel.
 */
static inline u32 count_children_upto2(struct task_struct *p)
{
	struct list_head *head = &p->children;
	struct list_head *first = head->next;

	return (first != head) + (first->next != head);
}

static inline bool burst_cache_expired(struct bore_bc *bc, u64 now)
{
	struct bore_bc val = { .value = READ_ONCE(bc->value) };
	u64 timestamp = (u64)val.timestamp << BORE_BC_TIMESTAMP_SHIFT;

	return now - timestamp > (u64)sched_burst_cache_lifetime;
}

static void update_burst_cache(struct bore_bc *bc, struct task_struct *p,
			       u32 count, u32 total, u64 now)
{
	struct bore_bc val = { .value = 0 };
	u32 average;

	if (count == 1)
		average = total;
	else
		average = (u32)(((u64)total * bore_reciprocal_lut[count]) >> 32);

	val.penalty = max_t(u32, average, p->bore.penalty);
	val.timestamp = now >> BORE_BC_TIMESTAMP_SHIFT;
	WRITE_ONCE(bc->value, val.value);
}

static u32 burst_cache_read(struct bore_bc *bc)
{
	struct bore_bc val = { .value = READ_ONCE(bc->value) };

	return val.penalty;
}

static u32 inherit_from_parent(struct task_struct *parent,
			       u64 clone_flags, u64 now)
{
	struct task_struct *child;
	struct bore_bc *bc;

	if (clone_flags & CLONE_PARENT)
		parent = rcu_dereference(parent->real_parent);

	bc = &parent->bore.subtree;

	if (burst_cache_expired(bc, now)) {
		u32 count = 0, total = 0, scanned = 0;

		list_for_each_entry(child, &parent->children, sibling) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT ||
			    scanned++ >= BURST_CACHE_SCAN_LIMIT)
				break;
			if (!task_is_bore_eligible(child))
				continue;
			count++;
			total += child->bore.penalty;
		}

		update_burst_cache(bc, parent, count, total, now);
	}

	return burst_cache_read(bc);
}

static u32 inherit_from_ancestor_hub(struct task_struct *parent,
				     u64 clone_flags, u64 now)
{
	struct task_struct *ancestor = parent, *next, *child, *desc;
	u32 sole_child_count = 0;
	struct bore_bc *bc;

	if (clone_flags & CLONE_PARENT) {
		ancestor = rcu_dereference(ancestor->real_parent);
		sole_child_count = 1;
	}

	for (;;) {
		next = rcu_dereference(ancestor->real_parent);
		if (next == ancestor ||
		    count_children_upto2(ancestor) > sole_child_count)
			break;
		ancestor = next;
		sole_child_count = 1;
	}

	bc = &ancestor->bore.subtree;

	if (burst_cache_expired(bc, now)) {
		u32 count = 0, total = 0, scanned = 0;

		list_for_each_entry(child, &ancestor->children, sibling) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT ||
			    scanned++ >= BURST_CACHE_SCAN_LIMIT)
				break;

			desc = child;
			while (count_children_upto2(desc) == 1)
				desc = list_first_entry(&desc->children,
							struct task_struct,
							sibling);

			if (!task_is_bore_eligible(desc))
				continue;
			count++;
			total += desc->bore.penalty;
		}

		update_burst_cache(bc, ancestor, count, total, now);
	}

	return burst_cache_read(bc);
}

static u32 inherit_from_thread_group(struct task_struct *p, u64 now)
{
	struct task_struct *leader = p->group_leader, *t;
	struct bore_bc *bc = &leader->bore.group;

	if (burst_cache_expired(bc, now)) {
		u32 count = 0, total = 0, scanned = 0;

		for_each_thread(leader, t) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT ||
			    scanned++ >= BURST_CACHE_SCAN_LIMIT)
				break;
			if (!task_is_bore_eligible(t))
				continue;
			count++;
			total += t->bore.penalty;
		}

		update_burst_cache(bc, leader, count, total, now);
	}

	return burst_cache_read(bc);
}

/* @p is not yet visible; the caller holds tasklist_lock for writing. */
void task_fork_bore(struct task_struct *p, struct task_struct *parent,
		    u64 clone_flags, u64 now)
{
	struct bore_ctx *ctx = &p->bore;
	u32 inherited = 0;

	if (!static_branch_likely(&sched_bore_key) || !task_is_bore_eligible(p))
		return;

	rcu_read_lock();
	if (clone_flags & CLONE_THREAD)
		inherited = inherit_from_thread_group(parent, now);
	else if (static_branch_likely(&sched_burst_inherit_key)) {
		if (static_branch_likely(&sched_burst_ancestor_key))
			inherited = inherit_from_ancestor_hub(parent,
							      clone_flags, now);
		else
			inherited = inherit_from_parent(parent,
							clone_flags, now);
	}
	rcu_read_unlock();

	/* The burst caches were copied from the parent; start clean. */
	ctx->subtree.value = 0;
	ctx->group.value = 0;

	if (ctx->prev_penalty < inherited)
		ctx->prev_penalty = inherited;
	ctx->curr_penalty = 0;
	ctx->burst_time = 0;
	ctx->stop_update = false;
	ctx->futex_waiting = false;
	update_penalty(p);
}

void reset_task_bore(struct task_struct *p)
{
	memset(&p->bore, 0, sizeof(p->bore));
}

void __init sched_init_bore(void)
{
	int i;

	pr_info("%s %s by %s\n",
		SCHED_BORE_PROGNAME, SCHED_BORE_VERSION, SCHED_BORE_AUTHOR);

	for (i = 1; i <= BURST_CACHE_SAMPLE_LIMIT; i++)
		bore_reciprocal_lut[i] = (u32)div64_u64(0xffffffffULL + i, i);

	reset_task_bore(&init_task);
	/* The static key defaults already match sched_burst_inherit_type. */
}

#ifdef CONFIG_SYSCTL
static void update_inherit_type(void)
{
	switch (sched_burst_inherit_type) {
	case 1:
		static_branch_enable(&sched_burst_inherit_key);
		static_branch_disable(&sched_burst_ancestor_key);
		break;
	case 2:
		static_branch_enable(&sched_burst_inherit_key);
		static_branch_enable(&sched_burst_ancestor_key);
		break;
	default:
		static_branch_disable(&sched_burst_inherit_key);
		break;
	}
}

static void readjust_all_task_weights(void)
{
	struct task_struct *g, *p;
	struct rq_flags rf;
	struct rq *rq;

	rcu_read_lock();
	for_each_process_thread(g, p) {
		rq = task_rq_lock(p, &rf);
		if (task_is_bore_eligible(p)) {
			update_rq_clock(rq);
			refresh_task_weight_bore(p);
		}
		task_rq_unlock(rq, p, &rf);
	}
	rcu_read_unlock();
}

static int sched_bore_update_handler(struct ctl_table *table, int write,
				     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (sched_bore)
		static_branch_enable(&sched_bore_key);
	else
		static_branch_disable(&sched_bore_key);

	readjust_all_task_weights();

	return 0;
}

static int sched_burst_inherit_type_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	update_inherit_type();

	return 0;
}

static int sched_burst_protect_slice_lv_update_handler(struct ctl_table *table,
		int write, void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dou8vec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (sched_burst_protect_slice_lv == 1 ||
	    sched_burst_protect_slice_lv == 2)
		static_branch_enable(&sched_burst_protect_slice_cond_key);
	else
		static_branch_disable(&sched_burst_protect_slice_cond_key);

	if (sched_burst_protect_slice_lv >= 2)
		static_branch_enable(&sched_burst_protect_slice_prefer_key);
	else
		static_branch_disable(&sched_burst_protect_slice_prefer_key);

	return 0;
}

static int bore_two		= 2;
static int bore_three		= 3;
static int bore_max_offset	= 63;
static unsigned int bore_max_scale = 4095;

static struct ctl_table sched_bore_sysctls[] = {
	{
		.procname	= "sched_bore",
		.data		= &sched_bore,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_bore_update_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "sched_burst_inherit_type",
		.data		= &sched_burst_inherit_type,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_burst_inherit_type_update_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &bore_two,
	},
	{
		.procname	= "sched_burst_smoothness",
		.data		= &sched_burst_smoothness,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= proc_dou8vec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &bore_three,
	},
	{
		.procname	= "sched_burst_penalty_offset",
		.data		= &sched_burst_penalty_offset,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= proc_dou8vec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &bore_max_offset,
	},
	{
		.procname	= "sched_burst_penalty_scale",
		.data		= &sched_burst_penalty_scale,
		.maxlen		= sizeof(uint),
		.mode		= 0644,
		.proc_handler	= proc_douintvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &bore_max_scale,
	},
	{
		.procname	= "sched_burst_cache_lifetime",
		.data		= &sched_burst_cache_lifetime,
		.maxlen		= sizeof(uint),
		.mode		= 0644,
		.proc_handler	= proc_douintvec,
	},
	{
		.procname	= "sched_burst_protect_slice_lv",
		.data		= &sched_burst_protect_slice_lv,
		.maxlen		= sizeof(u8),
		.mode		= 0644,
		.proc_handler	= sched_burst_protect_slice_lv_update_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &bore_three,
	},
	{}
};

static int __init sched_bore_sysctl_init(void)
{
	register_sysctl_init("kernel", sched_bore_sysctls);
	return 0;
}
late_initcall(sched_bore_sysctl_init);
#endif /* CONFIG_SYSCTL */
