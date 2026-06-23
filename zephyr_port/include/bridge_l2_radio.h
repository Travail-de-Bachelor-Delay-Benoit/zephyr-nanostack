#ifndef _BRIDGE_L2C_RADIO_H_
#define _BRIDGE_L2C_RADIO_H_
#include <stdint.h>

int8_t
setup_nanostack_bridge_radio(void);

void *
bridge_l2_radio_fhss_timer_get(void);

#endif