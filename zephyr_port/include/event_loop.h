#ifndef _EVENT_LOOP_H_
#define _EVENT_LOOP_H_
#include <stdint.h>
#include "eventOS_scheduler.h"
#include "eventOS_event.h"
#include "eventOS_event_timer.h"

int8_t create_event_queue();

void nanostack_event_loop_start(void);

#endif