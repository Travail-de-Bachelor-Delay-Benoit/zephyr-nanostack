/* SPDX-License-Identifier: MIT */

/**
 * @file
 * @brief Zephyr thread running the Nanostack event loop.
 */

#ifndef ZEPHYR_NANOSTACK_EVENT_LOOP_H_
#define ZEPHYR_NANOSTACK_EVENT_LOOP_H_

#include <stdint.h>
#include "eventOS_scheduler.h"
#include "eventOS_event.h"
#include "eventOS_event_timer.h"

/**
 * @brief Start the Nanostack thread.
 *
 * Call it after eventOS_scheduler_init() and the creation of the application
 * tasklets.
 */
void nanostack_event_loop_start(void);

#endif /* ZEPHYR_NANOSTACK_EVENT_LOOP_H_ */
