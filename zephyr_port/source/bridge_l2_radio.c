/* SPDX-License-Identifier: MIT */

/*
 * IEEE 802.15.4 L2 bridge: the Zephyr radio driver is registered as a
 * Nanostack PHY (phy_device_driver_s), under the Nanostack software MAC.
 *
 * - RX: a thread reads raw frames from an AF_PACKET socket bound to the
 *   IEEE 802.15.4 interface and passes them to the Nanostack.
 * - TX: the Nanostack runs CSMA-CA and the (Enhanced-)ACK handling itself. A
 *   thread waits for the transmission time it requests and calls the radio
 *   driver directly, bypassing the Zephyr L2 (its ACK wait only handles
 *   3-byte ACKs, and it would retransmit on its own).
 */

#include "bridge_l2_radio.h"
#include "nsconfig.h"

/* Zephyr headers need Zephyr's struct device (see glue.h) */
#undef device
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ieee802154.h>
#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/time_units.h>

#include "zephyr_port.h"

#define device ns_device
#include "mac_api.h"
#include "net_interface.h"
#include "platform/arm_hal_phy.h"
#include "protocol.h"
#include "sw_mac.h"
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
#include "fhss_api.h"
#include "fhss_config.h"
#include "ws_management_api.h"
#endif
#undef device

LOG_MODULE_REGISTER(nanostack_bridge_radio, CONFIG_NANOSTACK_LOG_LEVEL);

/*
 * Logging (CONFIG_NANOSTACK_LOG_LEVEL):
 * - errors and warnings: failures the bridge cannot recover from, or that
 *   lose a frame;
 * - debug: one line per TX/RX frame, plus rare MAC events (refusals,
 *   cancellations). The log timestamp is taken when the event happens, also
 *   with deferred logging;
 * - CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP: decoded header and hex dump of
 *   every frame.
 * Use deferred logging (CONFIG_LOG_MODE_DEFERRED): printing synchronously on
 * the UART delays the ACKs beyond the Wi-SUN ACK window.
 */

/*
 * Maximum PSDU of the SUN FSK PHY (11-bit length in the PHR), FCS included.
 * The Nanostack limits the MPDU to phy_MTU - 2. Wi-SUN needs more than 127
 * bytes (EAPOL, EAP-TLS); the CC13xx sub-GHz driver must support it
 * (CC13XX_CC26XX_SUBG_MAX_PSDU).
 */
#define RADIO_MTU_SIZE 2047

#define RADIO_FCS_LEN 2

#define RADIO_TX_STACK_SIZE 2048
#define RADIO_TX_PRIORITY   K_PRIO_COOP(2)
#define RADIO_RX_STACK_SIZE 2048
#define RADIO_RX_PRIORITY   K_PRIO_COOP(3)

/* Longest single sleep while waiting for the requested TX time, so that
 * deferred radio commands are still applied in the meantime.
 */
#define RADIO_TX_MAX_WAIT_US 100000

/* RSSI and LQI reported to the Nanostack: the AF_PACKET socket does not
 * carry the values measured by the driver.
 */
#define RADIO_RX_LQI  255
#define RADIO_RX_RSSI -50

/*
 * The buffers of the network pool are CONFIG_NET_BUF_DATA_SIZE (128) bytes
 * long and the driver only transmits the first fragment: a dedicated pool
 * guarantees a contiguous frame.
 */
NET_BUF_POOL_DEFINE(bridge_tx_pool, 1, RADIO_MTU_SIZE, 0, NULL);

static phy_device_driver_s radio_driver;
static int8_t radio_phy_id = -1;
static struct net_if *radio_iface;
static int radio_bridge_sock_rx = -1;
static uint8_t radio_mac_addr[8];

static const struct device *radio_dev;
static struct ieee802154_radio_api *radio_api;

/* Time of the last received frame: the Nanostack schedules the ACK from it */
static uint32_t last_rx_timestamp;

/* --- TX state (see radio_tx_thread()) --- */

K_SEM_DEFINE(radio_tx_sem, 0, 1);

static uint8_t pending_tx_buf[RADIO_MTU_SIZE];
static uint16_t pending_tx_len;
static uint8_t pending_tx_handle;
static volatile bool tx_pending; /* frame waiting for its transmission time */
static volatile bool tx_on_air;  /* physical transmission in progress */
static volatile uint32_t tx_backoff_time;
static volatile bool tx_cca_enabled = true;
/*
 * Incremented by each radio_tx() call. It detects that a new frame was queued
 * during a callback into the Nanostack (e.g. CCA_PREPARE refused, then
 * mcps_pd_data_rebuild() calling radio_tx() again from the same call).
 */
static volatile uint32_t tx_req_seq;

static uint32_t radio_timestamp_us(void)
{
	return k_ticks_to_us_near32(k_uptime_ticks());
}

/* Bind the radio device on first use (chosen zephyr,ieee802154 node) */
static bool radio_dev_get(void)
{
	if (radio_dev) {
		return true;
	}
#if DT_HAS_CHOSEN(zephyr_ieee802154)
	radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
#endif
	if (radio_dev == NULL || !device_is_ready(radio_dev)) {
		radio_dev = NULL;
		return false;
	}
	radio_api = (struct ieee802154_radio_api *)radio_dev->api;
	return true;
}

/* --- Deferred radio commands --- */

/*
 * The Nanostack calls state_control() and extension(SET_CHANNEL) from its
 * critical sections (platform_enter_critical() = irq_lock(), e.g.
 * mac_mlme_mac_radio_enable()). The Zephyr driver functions block
 * (k_sem_take(), RF_runCmd()): calling them there caused a context switch
 * with interrupts locked (assertion "Context switching while holding lock",
 * kernel corruption without assertions). The request is only recorded here;
 * the TX thread applies it outside of any critical section.
 */
#define RADIO_CTRL_NONE  0
#define RADIO_CTRL_START 1
#define RADIO_CTRL_STOP  2

static volatile uint8_t radio_ctrl_req = RADIO_CTRL_NONE;
static volatile bool radio_chan_req;
static volatile uint8_t radio_chan_val;
static uint8_t radio_chan_cur = 0xff; /* applied channel, TX thread only */

static void radio_ctrl_request(uint8_t ctrl, bool set_chan, uint8_t channel)
{
	unsigned int key = irq_lock();

	if (set_chan) {
		radio_chan_val = channel;
		radio_chan_req = true;
	}
	if (ctrl != RADIO_CTRL_NONE) {
		radio_ctrl_req = ctrl;
	}
	irq_unlock(key);

	/* Wake up the TX thread (never blocks) */
	k_sem_give(&radio_tx_sem);
}

/* Called from the TX thread only, without the Nanostack lock */
static void radio_apply_ctrl(void)
{
	if (!radio_api) {
		return;
	}

	unsigned int key = irq_lock();
	bool set_chan = radio_chan_req;
	uint8_t channel = radio_chan_val;
	uint8_t ctrl = radio_ctrl_req;

	radio_chan_req = false;
	radio_ctrl_req = RADIO_CTRL_NONE;
	irq_unlock(key);

	if (set_chan && channel != radio_chan_cur && radio_api->set_channel) {
		int ret = radio_api->set_channel(radio_dev, channel);

		if (ret != 0) {
			LOG_ERR("set_channel(%u) failed: %d", channel, ret);
		} else {
			radio_chan_cur = channel;
		}
	}

	if (ctrl == RADIO_CTRL_START) {
		int ret = radio_api->start(radio_dev);

		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("Radio start failed: %d", ret);
		}
	} else if (ctrl == RADIO_CTRL_STOP) {
		int ret = radio_api->stop(radio_dev);

		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("Radio stop failed: %d", ret);
		}
	}
}

/* --- Channel configuration --- */

#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
/* Wi-SUN sub-GHz: EU band (863 MHz), operating mode 1a (2-FSK, 50 kbit/s) */
static const phy_rf_channel_configuration_s radio_channel_config = {
	.channel_0_center_frequency = 863100000ULL,
	.channel_spacing = 200000,
	.datarate = 50000,
	.number_of_channels = 35,
	.modulation = M_2FSK,
	.modulation_index = MODULATION_INDEX_0_5,
	.fec = false,
};

static const phy_device_channel_page_s radio_channel_page = {
	.channel_page = CHANNEL_PAGE_9,
	.rf_channel_configuration = &radio_channel_config,
};
#else
/* 2.4 GHz O-QPSK, plain 6LoWPAN */
static const phy_rf_channel_configuration_s radio_channel_config = {
	.channel_0_center_frequency = 2405000000ULL,
	.channel_spacing = 5000000,
	.datarate = 250000,
	.number_of_channels = 16,
};

static const phy_device_channel_page_s radio_channel_page = {
	.channel_page = CHANNEL_PAGE_0,
	.rf_channel_configuration = &radio_channel_config,
};
#endif

/* --- FHSS timer (Wi-SUN) --- */

#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
/*
 * fhss_timer_t implementation with Zephyr timers. The timer expires in
 * interrupt context: the FHSS callback runs from the system work queue,
 * with the Nanostack lock held.
 */
#define FHSS_SIMULTANEOUS_TIMEOUTS 2

typedef void (*fhss_timer_cb_t)(const fhss_api_t *api, uint16_t overshoot);

struct bridge_fhss_timeout {
	fhss_timer_cb_t callback;
	struct k_timer timer;
	struct k_work work;
	bool active;
	uint32_t start_time;
	uint32_t duration;
};

static struct bridge_fhss_timeout fhss_timeouts[FHSS_SIMULTANEOUS_TIMEOUTS];
static const fhss_api_t *fhss_active_handle;

static void bridge_fhss_work_handler(struct k_work *work)
{
	struct bridge_fhss_timeout *fhss_tim = CONTAINER_OF(work, struct bridge_fhss_timeout, work);

	nanostack_lock();
	if (fhss_tim->active) {
		fhss_tim->active = false;
		if (fhss_tim->callback && fhss_active_handle) {
			uint32_t elapsed = radio_timestamp_us() - fhss_tim->start_time;
			uint16_t overshoot = 0;

			if (elapsed > fhss_tim->duration) {
				overshoot = (uint16_t)(elapsed - fhss_tim->duration);
			}
			fhss_tim->callback(fhss_active_handle, overshoot);
		}
	}
	nanostack_unlock();
}

static void bridge_fhss_timer_expiry_fn(struct k_timer *timer)
{
	struct bridge_fhss_timeout *fhss_tim =
		CONTAINER_OF(timer, struct bridge_fhss_timeout, timer);

	if (fhss_tim->active) {
		k_work_submit(&fhss_tim->work);
	}
}

static struct bridge_fhss_timeout *bridge_fhss_find_timeout(fhss_timer_cb_t callback)
{
	for (int i = 0; i < FHSS_SIMULTANEOUS_TIMEOUTS; i++) {
		if (fhss_timeouts[i].callback == callback) {
			return &fhss_timeouts[i];
		}
	}
	return NULL;
}

static int bridge_fhss_timer_start(uint32_t slots, fhss_timer_cb_t callback,
				   const fhss_api_t *callback_param)
{
	struct bridge_fhss_timeout *fhss_tim = bridge_fhss_find_timeout(callback);

	if (!fhss_tim) {
		/* Free slot */
		fhss_tim = bridge_fhss_find_timeout(NULL);
	}
	if (!fhss_tim) {
		LOG_ERR("FHSS timer: no free timeout slot");
		return -1;
	}

	/* Stop the current timer and cancel pending work: no stale expiry */
	k_timer_stop(&fhss_tim->timer);
	k_work_cancel(&fhss_tim->work);

	fhss_tim->callback = callback;
	fhss_tim->active = true;
	fhss_tim->start_time = radio_timestamp_us();
	fhss_tim->duration = slots;
	fhss_active_handle = callback_param;

	/* fhss_resolution_divider = 1: one slot is one microsecond */
	k_timer_start(&fhss_tim->timer, K_USEC(slots), K_NO_WAIT);

	return 0;
}

static int bridge_fhss_timer_stop(fhss_timer_cb_t callback, const fhss_api_t *api)
{
	struct bridge_fhss_timeout *fhss_tim = bridge_fhss_find_timeout(callback);

	ARG_UNUSED(api);

	if (!fhss_tim) {
		return -1;
	}
	k_timer_stop(&fhss_tim->timer);
	k_work_cancel(&fhss_tim->work);
	fhss_tim->active = false;
	return 0;
}

static uint32_t bridge_fhss_get_remaining_slots(fhss_timer_cb_t callback, const fhss_api_t *api)
{
	struct bridge_fhss_timeout *fhss_tim = bridge_fhss_find_timeout(callback);

	ARG_UNUSED(api);

	if (!fhss_tim || !fhss_tim->active) {
		return 0;
	}
	return k_ticks_to_us_near32(k_timer_remaining_ticks(&fhss_tim->timer));
}

static uint32_t bridge_fhss_timestamp_read(const fhss_api_t *api)
{
	ARG_UNUSED(api);

	return radio_timestamp_us();
}

static fhss_timer_t bridge_fhss_functions = {
	.fhss_timer_start = bridge_fhss_timer_start,
	.fhss_timer_stop = bridge_fhss_timer_stop,
	.fhss_get_remaining_slots = bridge_fhss_get_remaining_slots,
	.fhss_get_timestamp = bridge_fhss_timestamp_read,
	.fhss_resolution_divider = 1,
};

static void bridge_fhss_timer_init(void)
{
	for (int i = 0; i < FHSS_SIMULTANEOUS_TIMEOUTS; i++) {
		k_timer_init(&fhss_timeouts[i].timer, bridge_fhss_timer_expiry_fn, NULL);
		k_work_init(&fhss_timeouts[i].work, bridge_fhss_work_handler);
		fhss_timeouts[i].callback = NULL;
		fhss_timeouts[i].active = false;
	}
}
#endif /* CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN */

void *bridge_l2_radio_fhss_timer_get(void)
{
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
	return &bridge_fhss_functions;
#else
	return NULL;
#endif
}

/* --- PHY driver callbacks --- */

static int8_t radio_address_write(phy_address_type_e address_type, uint8_t *address_ptr)
{
	if (address_type == PHY_MAC_64BIT) {
		memcpy(radio_mac_addr, address_ptr, sizeof(radio_mac_addr));
	}
	return 0;
}

static int8_t radio_state_control(phy_interface_state_e state, uint8_t rf_channel)
{
	if (!radio_dev_get()) {
		LOG_ERR("Radio device not found or not ready");
		return -1;
	}

	/* Called from a Nanostack critical section: never block, the TX thread
	 * applies the request (see radio_apply_ctrl()). The radio may already
	 * have been started by setup_nanostack_bridge_radio().
	 */
	switch (state) {
	case PHY_INTERFACE_UP:
	case PHY_INTERFACE_SNIFFER_STATE:
		radio_ctrl_request(RADIO_CTRL_START, true, rf_channel);
		return 0;

	case PHY_INTERFACE_DOWN:
		radio_ctrl_request(RADIO_CTRL_STOP, false, 0);
		return 0;

	case PHY_INTERFACE_RX_ENERGY_STATE:
		radio_ctrl_request(RADIO_CTRL_NONE, true, rf_channel);
		return 0;

	case PHY_INTERFACE_RESET:
	default:
		return 0;
	}
}

static int8_t radio_extension(phy_extension_type_e extension_type, uint8_t *data_ptr)
{
	(void)radio_dev_get();

	switch (extension_type) {
	case PHY_EXTENSION_DYNAMIC_RF_SUPPORTED:
		if (data_ptr) {
			*(bool *)data_ptr = true;
		}
		return 0;

	case PHY_EXTENSION_SET_CHANNEL:
		/* Deferred, see radio_apply_ctrl() (may be called from a
		 * critical section)
		 */
		if (data_ptr && radio_api && radio_api->set_channel) {
			radio_ctrl_request(RADIO_CTRL_NONE, true, *data_ptr);
			return 0;
		}
		return -1;

	case PHY_EXTENSION_SET_CSMA_PARAMETERS:
		if (data_ptr) {
			phy_csma_params_t *csma_params = (phy_csma_params_t *)data_ptr;

			if (csma_params->backoff_time == 0) {
				/* backoff_time = 0: cancel the pending frame */
				if (tx_pending) {
					LOG_DBG("TX cancelled by the Nanostack");
				}
				tx_backoff_time = 0;
				tx_pending = false;
			} else {
				tx_backoff_time = csma_params->backoff_time;
				tx_cca_enabled = csma_params->cca_enabled;
			}
		}
		return 0;

	case PHY_EXTENSION_GET_TIMESTAMP:
		if (data_ptr) {
			*(uint32_t *)data_ptr = radio_timestamp_us();
		}
		return 0;

	case PHY_EXTENSION_READ_RX_TIME:
		if (data_ptr) {
			*(uint32_t *)data_ptr = last_rx_timestamp;
		}
		return 0;

	case PHY_EXTENSION_GET_SYMBOLS_PER_SECOND:
		if (data_ptr) {
			*(uint32_t *)data_ptr = radio_channel_config.datarate;
		}
		return 0;

	default:
		return 0;
	}
}

#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP
/* IEEE 802.15.4 frame type names */
static const char *mac_frame_type_str(uint8_t type)
{
	switch (type) {
	case 0:
		return "BEACON";
	case 1:
		return "DATA";
	case 2:
		return "ACK";
	case 3:
		return "MAC_CMD";
	default:
		return "UNKNOWN";
	}
}

/* Decoded frame control field and hex dump of a frame */
static void radio_frame_dump(const char *dir, const uint8_t *frame, int len)
{
	if (len >= 2) {
		uint16_t fcf = (uint16_t)frame[0] | ((uint16_t)frame[1] << 8);

		LOG_DBG("%s %d bytes | %s (0x%04x) | Sec:%d FP:%d AR:%d PIC:%d DM:%d SM:%d", dir,
			len, mac_frame_type_str(fcf & 0x07), fcf, (fcf >> 3) & 1, (fcf >> 4) & 1,
			(fcf >> 5) & 1, (fcf >> 6) & 1, (fcf >> 10) & 0x3, (fcf >> 14) & 0x3);
	}
	LOG_HEXDUMP_DBG(frame, len, dir);
}
#endif /* CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP */

/* --- Transmission --- */

static void radio_tx_done(uint8_t handle, phy_link_tx_status_e status)
{
	if (radio_driver.phy_tx_done_cb) {
		radio_driver.phy_tx_done_cb(radio_phy_id, handle, status, 1, 0);
	}
}

static int radio_tx_raw(const uint8_t *data, uint16_t len)
{
	struct net_pkt *pkt = net_pkt_alloc(K_MSEC(10));

	if (!pkt) {
		return -ENOMEM;
	}

	struct net_buf *buf = net_buf_alloc(&bridge_tx_pool, K_MSEC(10));

	if (!buf) {
		net_pkt_unref(pkt);
		return -ENOMEM;
	}

	net_buf_add_mem(buf, data, len);
	int ret = radio_api->tx(radio_dev, IEEE802154_TX_MODE_DIRECT, pkt, buf);

	net_buf_unref(buf);
	net_pkt_unref(pkt);
	return ret;
}

static void radio_tx_thread(void *p1, void *p2, void *p3)
{
	static uint8_t tx_buf[RADIO_MTU_SIZE];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		k_sem_take(&radio_tx_sem, K_FOREVER);

		/* Deferred radio commands (start/stop/channel) */
		radio_apply_ctrl();

		/* Wait for the transmission time requested by the Nanostack
		 * CSMA-CA
		 */
		while (tx_pending) {
			int32_t wait_us = (int32_t)(tx_backoff_time - radio_timestamp_us());

			if (!tx_backoff_time || wait_us <= 0) {
				break;
			}
			if (wait_us > RADIO_TX_MAX_WAIT_US) {
				wait_us = RADIO_TX_MAX_WAIT_US;
			}
			k_sleep(K_USEC(wait_us));
			radio_apply_ctrl();
		}

		nanostack_lock();
		if (!tx_pending) {
			/* Cancelled meanwhile (backoff_time = 0) */
			nanostack_unlock();
			continue;
		}

		uint8_t handle = pending_tx_handle;
		uint32_t seq = tx_req_seq;
		int8_t status = PHY_TX_ALLOWED;

		if (radio_driver.phy_tx_done_cb) {
			status = radio_driver.phy_tx_done_cb(radio_phy_id, handle,
							     PHY_LINK_CCA_PREPARE, 0, 0);
		}

		if (tx_req_seq != seq) {
			/* The Nanostack queued a new frame during the callback,
			 * replacing this one (radio_tx() already gave the
			 * semaphore). tx_pending must not be cleared: the MAC
			 * would wait forever for a TX completion and nothing
			 * would be transmitted any more.
			 */
			nanostack_unlock();
			LOG_DBG("Frame replaced during CCA_PREPARE (status %d, handle %u)", status,
				handle);
			continue;
		}

		if (status == PHY_RESTART_CSMA) {
			/* New backoff_time given through SET_CSMA_PARAMETERS */
			nanostack_unlock();
			k_sem_give(&radio_tx_sem);
			continue;
		}

		if (status != PHY_TX_ALLOWED) {
			tx_pending = false;
			nanostack_unlock();
			LOG_DBG("CCA_PREPARE refused (status %d, handle %u)", status, handle);
			continue;
		}

		bool cca_enabled = tx_cca_enabled;
		uint16_t len = pending_tx_len;

		memcpy(tx_buf, pending_tx_buf, len);
		tx_pending = false;
		tx_on_air = true;
		nanostack_unlock();

		int ret = 0;

		if (cca_enabled && radio_api->cca) {
			ret = radio_api->cca(radio_dev);
		}
		if (ret == 0) {
			ret = radio_tx_raw(tx_buf, len);
		} else {
			ret = -EBUSY;
		}

		nanostack_lock();
		tx_on_air = false;
		if (ret == 0) {
			radio_tx_done(handle, PHY_LINK_TX_SUCCESS);
		} else if (ret == -EBUSY) {
			radio_tx_done(handle, PHY_LINK_CCA_FAIL);
		} else {
			LOG_WRN("Radio TX failed: %d", ret);
			radio_tx_done(handle, PHY_LINK_TX_FAIL);
		}
		nanostack_unlock();

		LOG_DBG("TX %u bytes, status %d", len, ret);
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP
		radio_frame_dump("TX", tx_buf, len);
#endif
	}
}

K_THREAD_DEFINE(radio_tx_tid, RADIO_TX_STACK_SIZE, radio_tx_thread, NULL, NULL, NULL,
		RADIO_TX_PRIORITY, 0, 0);

static int8_t radio_tx(uint8_t *data_ptr, uint16_t data_len, uint8_t tx_handle,
		       data_protocol_e protocol)
{
	ARG_UNUSED(protocol);

	/* A frame already on air cannot be replaced; a frame still waiting for
	 * its backoff can (e.g. by a higher priority Enhanced-ACK).
	 */
	if (tx_on_air || data_ptr == NULL || data_len == 0) {
		LOG_DBG("TX request refused (on_air %d, len %u)", tx_on_air, data_len);
		return -1;
	}
	if (data_len > sizeof(pending_tx_buf)) {
		LOG_ERR("TX frame too long: %u bytes", data_len);
		return -1;
	}

	memcpy(pending_tx_buf, data_ptr, data_len);
	pending_tx_len = data_len;
	pending_tx_handle = tx_handle;
	tx_pending = true;
	tx_req_seq++;
	k_sem_give(&radio_tx_sem);
	return 0;
}

/* --- Reception --- */

static void radio_rx_thread(void *p1, void *p2, void *p3)
{
	static uint8_t rx_buf[RADIO_MTU_SIZE];
	struct sockaddr_ll src_addr;
	socklen_t addr_len;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		if (radio_bridge_sock_rx < 0) {
			k_sleep(K_MSEC(100));
			continue;
		}

		addr_len = sizeof(src_addr);
		int len = zsock_recvfrom(radio_bridge_sock_rx, rx_buf, sizeof(rx_buf), 0,
					 (struct sockaddr *)&src_addr, &addr_len);

		if (len < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK) {
				LOG_ERR("RX socket read failed: %d", -errno);
			}
			k_sleep(K_MSEC(10));
			continue;
		}

		/* Drop the frames transmitted by this node */
		if (src_addr.sll_pkttype == PACKET_OUTGOING) {
			continue;
		}

		/* Timestamp as early as possible: the Nanostack schedules the
		 * ACK from it
		 */
		last_rx_timestamp = radio_timestamp_us();

		LOG_DBG("RX %d bytes", len);
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP
		radio_frame_dump("RX", rx_buf, len);
#endif

		/* Pass the raw frame to the Nanostack */
		if (radio_driver.phy_rx_cb && radio_phy_id >= 0) {
			nanostack_lock();
			radio_driver.phy_rx_cb(rx_buf, len, RADIO_RX_LQI, RADIO_RX_RSSI,
					       radio_phy_id);
			nanostack_unlock();
		}
	}
}

K_THREAD_DEFINE(radio_rx_tid, RADIO_RX_STACK_SIZE, radio_rx_thread, NULL, NULL, NULL,
		RADIO_RX_PRIORITY, 0, 0);

/* --- Setup --- */

int8_t setup_nanostack_bridge_radio(void)
{
	struct sockaddr_ll sll;
	int8_t if_id;
	int ret;

	net_init_core();
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
	bridge_fhss_timer_init();
#endif
	radio_iface = NULL;
#if defined(CONFIG_NET_L2_IEEE802154)
	radio_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(IEEE802154));
#endif
	if (!radio_iface) {
		radio_iface = net_if_get_default();
	}
	if (!radio_iface) {
		LOG_ERR("No IEEE 802.15.4 network interface");
		return -ENODEV;
	}

	memset(&radio_driver, 0, sizeof(radio_driver));

	struct net_linkaddr *link_addr = net_if_get_link_addr(radio_iface);

	if (link_addr && link_addr->len == sizeof(radio_mac_addr)) {
		memcpy(radio_mac_addr, link_addr->addr, sizeof(radio_mac_addr));
	} else {
		/* Fallback: locally administered address 02:00:00:00:00:00:00:01 */
		static const uint8_t fallback_mac[8] = {0x02, 0, 0, 0, 0, 0, 0, 0x01};

		memcpy(radio_mac_addr, fallback_mac, sizeof(radio_mac_addr));
	}

	LOG_INF("Radio MAC %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x", radio_mac_addr[0],
		radio_mac_addr[1], radio_mac_addr[2], radio_mac_addr[3], radio_mac_addr[4],
		radio_mac_addr[5], radio_mac_addr[6], radio_mac_addr[7]);

	radio_driver.PHY_MAC = radio_mac_addr;
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
	radio_driver.link_type = PHY_LINK_15_4_SUBGHZ_TYPE;
#else
	radio_driver.link_type = PHY_LINK_15_4_2_4GHZ_TYPE;
#endif
	radio_driver.phy_MTU = RADIO_MTU_SIZE;
	radio_driver.phy_header_length = 0;
	radio_driver.phy_tail_length = RADIO_FCS_LEN;
	radio_driver.phy_channel_pages = &radio_channel_page;

	radio_driver.tx = radio_tx;
	radio_driver.address_write = radio_address_write;
	radio_driver.state_control = radio_state_control;
	radio_driver.extension = radio_extension;

	/* Reception through an AF_PACKET socket; TX calls the driver directly */
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = net_if_get_by_iface(radio_iface);

	radio_bridge_sock_rx = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (radio_bridge_sock_rx < 0) {
		ret = -errno;
		LOG_ERR("Cannot create the AF_PACKET socket: %d", ret);
		return ret;
	}

	if (zsock_bind(radio_bridge_sock_rx, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		ret = -errno;
		LOG_ERR("Cannot bind the AF_PACKET socket: %d", ret);
		goto err_close;
	}

	/* net_if_up() fails with -ENETDOWN if the L2 has no channel yet */
	struct ieee802154_context *l2_ctx = net_if_l2_data(radio_iface);

	if (l2_ctx && l2_ctx->channel == IEEE802154_NO_CHANNEL) {
#ifdef CONFIG_NET_CONFIG_IEEE802154_CHANNEL
		l2_ctx->channel = CONFIG_NET_CONFIG_IEEE802154_CHANNEL;
#else
		l2_ctx->channel = 0;
#endif
		LOG_DBG("L2 channel set to %d for net_if_up()", l2_ctx->channel);
	}

	ret = net_if_set_promisc(radio_iface);
	if (ret < 0) {
		LOG_WRN("Cannot enable promiscuous mode: %d", ret);
	}

	ret = net_if_up(radio_iface);
	if (ret < 0 && ret != -EALREADY) {
		LOG_WRN("net_if_up() failed: %d", ret);
	}

	radio_phy_id = arm_net_phy_register(&radio_driver);
	if (radio_phy_id < 0) {
		LOG_ERR("Cannot register the radio PHY: %d", radio_phy_id);
		ret = -EIO;
		goto err_close;
	}
	LOG_DBG("Radio PHY registered, id %d", radio_phy_id);

	struct mac_description_storage_size_s storage = {
		/* Wi-SUN reserves WS_RPL_CANDIDATE_PARENT_COUNT (3) +
		 * WS_SMALL_TEMPORARY_NEIGHBOUR_ENTRIES (7) entries for
		 * temporary neighbours: max children = size - 10. With 10 the
		 * border router refused every ARO ("Child registration not
		 * allowed 0/0").
		 */
		.device_decription_table_size = 16,
		.key_description_table_size = 4,
		.key_lookup_size = 1,
		.key_usage_size = 1,
	};

	struct mac_api_s *mac_api = ns_sw_mac_create(radio_phy_id, &storage);

	if (mac_api == NULL) {
		LOG_ERR("Cannot create the software MAC");
		ret = -ENOMEM;
		goto err_close;
	}

	if_id = arm_nwk_interface_lowpan_init(mac_api, "lowpan0");
	if (if_id < 0) {
		LOG_ERR("Cannot create the 6LoWPAN interface: %d", if_id);
		ret = -EIO;
		goto err_close;
	}
	LOG_INF("Nanostack 6LoWPAN interface %d ready", if_id);

	/* Start the radio: channel 0 for Wi-SUN, channel 11 (first 2.4 GHz
	 * channel) otherwise
	 */
#ifdef CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN
	radio_driver.state_control(PHY_INTERFACE_UP, 0);
#else
	radio_driver.state_control(PHY_INTERFACE_UP, 11);
#endif

	return if_id;

err_close:
	zsock_close(radio_bridge_sock_rx);
	radio_bridge_sock_rx = -1;
	return ret;
}
