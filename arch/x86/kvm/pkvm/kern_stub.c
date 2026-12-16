// SPDX-License-Identifier: GPL-2.0
#include <linux/bug.h>
#include <linux/panic.h>
#include <linux/smp.h>
#include "kern_stub.h"

void warn_thunk_thunk(void) {}

void panic(const char *fmt, ...)
{
	BUG();
}

#ifdef CONFIG_DEBUG_PREEMPT
unsigned int debug_smp_processor_id(void)
{
	return raw_smp_processor_id();
}

void __this_cpu_preempt_check(const char *op) {}
#endif

#ifndef CONFIG_PREEMPTION
int __cond_resched(void) { return 0; }
#endif

#ifdef CONFIG_DEBUG_ATOMIC_SLEEP
void __might_resched(const char *file, int line, unsigned int offsets) {}
#endif
