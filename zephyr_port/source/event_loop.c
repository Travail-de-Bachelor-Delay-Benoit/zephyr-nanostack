/* SPDX-License-Identifier: MIT */

/*
 * Zephyr thread running the Nanostack event loop.
 */

#include <zephyr/kernel.h>

#include "eventOS_scheduler.h"
#include "event_loop.h"
#include "zephyr_port.h"

#define NANOSTACK_THREAD_STACK_SIZE 8192
#define NANOSTACK_THREAD_PRIORITY   0

static void nanostack_thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		/* Process every pending Nanostack event (received frames,
		 * timers, ...).
		 */
		nanostack_lock();
		eventOS_scheduler_run_until_idle();
		nanostack_unlock();

		/* Sleep until the next signal (frame or timer) */
		k_sem_take(&ns_event_sem, K_FOREVER);
	}
}

/* Highest preemptive priority, started on demand by nanostack_event_loop_start() */
K_THREAD_DEFINE(nanostack_thread_id, NANOSTACK_THREAD_STACK_SIZE, nanostack_thread_entry, NULL,
		NULL, NULL, NANOSTACK_THREAD_PRIORITY, 0, -1);

void nanostack_event_loop_start(void)
{
	k_thread_start(nanostack_thread_id);
}
