/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ELISH_FRAME_H
#define _ELISH_FRAME_H
#include <linux/types.h>
#if defined(CONFIG_SCHED_WALT) && defined(CONFIG_CPU_FREQ_GOV_SCHEDUTIL)
void elish_frame_submit(void);
bool elish_fast_frame_active(void);
unsigned long elish_frame_floor(int cpu, unsigned long scale);
#else
static inline bool elish_fast_frame_active(void) { return false; }
static inline void elish_frame_submit(void) {}
static inline unsigned long elish_frame_floor(int cpu, unsigned long scale)
{
	return 0;
}
#endif
#endif
