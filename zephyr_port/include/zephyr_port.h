#ifndef _ZEPHYR_PORT_H_
#define _ZEPHYR_PORT_H_

#include <stdint.h>
#include <zephyr/kernel.h>

extern struct k_mutex nanostack_mutex;

static inline void nanostack_lock(void)
{
    k_mutex_lock(&nanostack_mutex, K_FOREVER);
}

static inline void nanostack_unlock(void)
{
    k_mutex_unlock(&nanostack_mutex);
}

void eventOS_scheduler_signal(void);

void platform_enter_critical();

void platform_exit_critical();

uint16_t platform_timer_get_remaining_slots(void);

void platform_timer_set_cb(void (*new_fp)(void));

void platform_timer_start(uint16_t slots);

#endif