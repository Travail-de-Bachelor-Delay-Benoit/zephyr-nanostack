#ifndef _BRIDGE_L2C_H_
#define _BRIDGE_L2C_H_
#include <stdint.h>

int8_t
setup_nanostack_bridge(void);

void get_mac_address(uint8_t *mac_buf);
#endif