// SPDX-License-Identifier: GPL-2.0
/* Elish 4.19: account elapsed time under rq lock, publish completed windows. */
#include "sched.h"
#include <linux/moduleparam.h>

bool use_slim_walt __read_mostly;
module_param(use_slim_walt, bool, 0644);
static unsigned int window_ms __read_mostly = 20;
module_param(window_ms, uint, 0644);

struct slim_sample {
	u64 last, start, busy;
	u64 published;
};
static DEFINE_PER_CPU(struct slim_sample, samples);

void slim_walt_account(struct rq *rq, u64 now)
{
	struct slim_sample *s = per_cpu_ptr(&samples, cpu_of(rq));
	u64 window = (u64)clamp_t(unsigned int, READ_ONCE(window_ms), 4, 1000)
			* NSEC_PER_MSEC;
	u64 elapsed;

	if (unlikely(!s->last || now < s->last || now - s->last > window * 4)) {
		s->last = s->start = now;
		s->busy = 0;
		WRITE_ONCE(s->published, 0);
		return;
	}
	if (!is_idle_task(rq->curr))
		s->busy += now - s->last;
	s->last = now;
	elapsed = now - s->start;
	if (elapsed >= window) {
		u64 share = div64_u64(s->busy << SCHED_CAPACITY_SHIFT, elapsed);

		/* A single aligned arm64 store publishes the time and busy ratio. */
		WRITE_ONCE(s->published, (now & ~2047ULL) | share);
		s->busy = 0;
		s->start = now;
	}
}

bool slim_walt_util(int cpu, unsigned long *util)
{
	u64 value = READ_ONCE(per_cpu(samples, cpu).published);
	u64 now = sched_ktime_clock();
	u64 stamp = value & ~2047ULL;
	u64 expiry = (u64)clamp_t(unsigned int, READ_ONCE(window_ms), 4, 1000)
			* NSEC_PER_MSEC * 2;

	if (!stamp || now < stamp || now - stamp > expiry)
		return false;
	*util = ((value & 2047) * capacity_orig_of(cpu)) >> SCHED_CAPACITY_SHIFT;
	return true;
}
