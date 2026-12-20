/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ELISH_V7_H
#define _LINUX_ELISH_V7_H
#include <linux/sched/signal.h>
#include <linux/cred.h>
static inline bool elish_foreground(void)
{
	if (!current->mm || __kuid_val(current_uid()) % 100000 < 10000)
		return false;
#ifdef CONFIG_XIAOMI_MIUI
	if (READ_ONCE(current->top_app))
		return true;
#endif
	return READ_ONCE(current->signal->oom_score_adj) <= 0;
}
#endif
