/* SPDX-License-Identifier: MIT */

/**
 * @file
 * @brief Ethernet L2 bridge between the Nanostack and a Zephyr interface.
 */

#ifndef ZEPHYR_NANOSTACK_BRIDGE_L2_H_
#define ZEPHYR_NANOSTACK_BRIDGE_L2_H_

#include <stdint.h>

/**
 * @brief Create a Nanostack Ethernet interface on the default Zephyr interface.
 *
 * Frames are exchanged through a raw AF_PACKET socket. The interface is
 * brought up with autonomous (SLAAC) IPv6 bootstrap.
 *
 * @return Nanostack interface id (>= 0), or a negative errno code:
 *         -ENODEV (no network interface), a socket error, or -EIO (the
 *         Nanostack refused to create the interface). Errors are logged.
 */
int8_t setup_nanostack_bridge(void);

#endif /* ZEPHYR_NANOSTACK_BRIDGE_L2_H_ */
