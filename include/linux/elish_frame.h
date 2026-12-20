/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ELISH_FRAME_H
#define _ELISH_FRAME_H
#if defined(CONFIG_SCHED_WALT) && defined(CONFIG_CPU_FREQ_GOV_SCHEDUTIL)
void elish_frame_submit(void);
#else
static inline void elish_frame_submit(void) {}
#endif
#endif
