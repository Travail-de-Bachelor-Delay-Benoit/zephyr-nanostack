/* SPDX-License-Identifier: MIT */

/**
 * @file
 * @brief Nanostack platform layer implemented with Zephyr primitives.
 */

#ifndef ZEPHYR_NANOSTACK_ZEPHYR_PORT_H_
#define ZEPHYR_NANOSTACK_ZEPHYR_PORT_H_

#include <stdint.h>
#include <zephyr/kernel.h>

/**
 * Mutex serializing every call into the Nanostack. It is held by the
 * Nanostack thread while it runs the event loop, and by the bridge threads
 * around each callback into the stack.
 */
extern struct k_mutex nanostack_mutex;

/** Semaphore waking up the Nanostack thread (see eventOS_scheduler_signal()). */
extern struct k_sem ns_event_sem;

static inline void nanostack_lock(void)
{
	k_mutex_lock(&nanostack_mutex, K_FOREVER);
}

static inline void nanostack_unlock(void)
{
	k_mutex_unlock(&nanostack_mutex);
}

void eventOS_scheduler_signal(void);

void platform_enter_critical(void);

void platform_exit_critical(void);

uint16_t platform_timer_get_remaining_slots(void);

void platform_timer_set_cb(void (*new_fp)(void));

void platform_timer_start(uint16_t slots);

/**
 * @brief Forward the Nanostack traces to the Zephyr logging subsystem.
 *
 * Initializes mbed-trace and sends each trace (tr_error(), tr_warn(),
 * tr_info(), tr_debug()) to the "nanostack" log module, at the matching
 * Zephyr log level. Traces below CONFIG_NANOSTACK_LOG_LEVEL are not
 * formatted. Call it once, before the Nanostack is initialized.
 *
 * @retval 0 on success.
 * @retval -ENOMEM if mbed-trace cannot allocate its buffers.
 */
int nanostack_trace_init(void);

#endif /* ZEPHYR_NANOSTACK_ZEPHYR_PORT_H_ */
