/* SPDX-License-Identifier: MIT */

/**
 * @file
 * @brief IEEE 802.15.4 L2 bridge between the Nanostack and a Zephyr radio.
 */

#ifndef ZEPHYR_NANOSTACK_BRIDGE_L2_RADIO_H_
#define ZEPHYR_NANOSTACK_BRIDGE_L2_RADIO_H_

#include <stdint.h>

/**
 * @brief Register the Zephyr IEEE 802.15.4 radio as a Nanostack PHY.
 *
 * Creates the Nanostack software MAC and a 6LoWPAN interface on top of it.
 *
 * @return Nanostack interface id (>= 0), or a negative errno code:
 *         -ENODEV (no IEEE 802.15.4 interface), a socket error, -ENOMEM
 *         (software MAC) or -EIO (PHY or 6LoWPAN interface refused by the
 *         Nanostack). Errors are logged.
 */
int8_t setup_nanostack_bridge_radio(void);

/**
 * @brief Get the FHSS timer implementation to pass to the Wi-SUN API.
 *
 * @return Pointer to a fhss_timer_t, or NULL when the bridge is not built
 *         for Wi-SUN (CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN).
 */
void *bridge_l2_radio_fhss_timer_get(void);

#endif /* ZEPHYR_NANOSTACK_BRIDGE_L2_RADIO_H_ */
