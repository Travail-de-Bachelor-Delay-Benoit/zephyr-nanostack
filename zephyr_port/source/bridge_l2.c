/* SPDX-License-Identifier: MIT */

/*
 * Ethernet L2 bridge: the Nanostack Ethernet MAC API (eth_mac_api_t) is
 * implemented on top of a raw AF_PACKET socket bound to the default Zephyr
 * network interface.
 */

#include "nsconfig.h"

#include "bridge_l2.h"

/* Zephyr headers need Zephyr's struct device (see glue.h) */
#undef device
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/logging/log.h>
#define device ns_device

#include "ethernet_mac_api.h"
#include "net_interface.h"
#include "protocol.h"

#undef device

LOG_MODULE_REGISTER(nanostack_bridge_eth, CONFIG_NANOSTACK_LOG_LEVEL);

#define ETH_ADDR_LEN       6
#define ETH_HDR_LEN        14
#define ETH_FRAME_MAX_SIZE 1514

#define BRIDGE_RX_STACK_SIZE 2048
#define BRIDGE_RX_PRIORITY   1

static eth_mac_api_t mac_api_ethernet;
static int bridge_sock = -1;

/* MAC address of the Nanostack interface: the Zephyr address with the
 * locally administered bit set, so that both stacks can share the link.
 */
static uint8_t nanostack_mac_addr[ETH_ADDR_LEN];

static int8_t bridge_mac48_get(const eth_mac_api_t *api, uint8_t *mac_dest)
{
	ARG_UNUSED(api);

	memcpy(mac_dest, nanostack_mac_addr, ETH_ADDR_LEN);
	return 0;
}

/* EUI-64 interface identifier derived from the MAC-48 address (RFC 4291) */
static int8_t bridge_iid64_get(const eth_mac_api_t *api, uint8_t *iid_ptr)
{
	ARG_UNUSED(api);

	iid_ptr[0] = nanostack_mac_addr[0] ^ 0x02;
	iid_ptr[1] = nanostack_mac_addr[1];
	iid_ptr[2] = nanostack_mac_addr[2];
	iid_ptr[3] = 0xFF;
	iid_ptr[4] = 0xFE;
	iid_ptr[5] = nanostack_mac_addr[3];
	iid_ptr[6] = nanostack_mac_addr[4];
	iid_ptr[7] = nanostack_mac_addr[5];

	return 0;
}

/* The bridge keeps its derived MAC address: requests to change it are ignored */
static int8_t bridge_mac48_set(const eth_mac_api_t *api, const uint8_t *mac_src)
{
	ARG_UNUSED(api);
	ARG_UNUSED(mac_src);

	return 0;
}

static void bridge_eth_data_req(const eth_mac_api_t *api, const eth_data_req_t *data)
{
	static uint8_t frame[ETH_FRAME_MAX_SIZE];
	struct sockaddr_ll dst = {0};

	ARG_UNUSED(api);

	if (data->msduLength > ETH_FRAME_MAX_SIZE - ETH_HDR_LEN) {
		LOG_ERR("TX frame too long: %u bytes", data->msduLength);
		return;
	}

	/* Ethernet header: destination, source, EtherType */
	memcpy(&frame[0], data->dstAddress, ETH_ADDR_LEN);
	memcpy(&frame[6], nanostack_mac_addr, ETH_ADDR_LEN);
	frame[12] = (uint8_t)(data->etehernet_type >> 8);
	frame[13] = (uint8_t)(data->etehernet_type);
	memcpy(&frame[ETH_HDR_LEN], data->msdu, data->msduLength);

	dst.sll_family = AF_PACKET;
	dst.sll_ifindex = net_if_get_by_iface(net_if_get_default());
	dst.sll_halen = ETH_ADDR_LEN;
	memcpy(dst.sll_addr, data->dstAddress, ETH_ADDR_LEN);

	int ret = zsock_sendto(bridge_sock, frame, data->msduLength + ETH_HDR_LEN, 0,
			       (struct sockaddr *)&dst, sizeof(dst));
	if (ret < 0) {
		LOG_WRN("TX failed: %d", -errno);
	}
}

static void bridge_rx_thread(void *p1, void *p2, void *p3)
{
	static uint8_t rx_buffer[ETH_FRAME_MAX_SIZE];
	eth_data_ind_t ind_data;
	int len;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		if (bridge_sock < 0) {
			k_sleep(K_MSEC(100));
			continue;
		}

		len = zsock_recv(bridge_sock, rx_buffer, sizeof(rx_buffer), 0);
		if (len < 0) {
			LOG_ERR("RX socket read failed: %d", -errno);
			k_sleep(K_MSEC(10));
			continue;
		}
		if (len < ETH_HDR_LEN) {
			continue;
		}

		/* Drop the frames sent by the Nanostack itself */
		if (memcmp(&rx_buffer[6], nanostack_mac_addr, ETH_ADDR_LEN) == 0) {
			continue;
		}

		if (mac_api_ethernet.data_ind_cb == NULL) {
			continue;
		}

		memset(&ind_data, 0, sizeof(ind_data));
		memcpy(ind_data.dstAddress, &rx_buffer[0], ETH_ADDR_LEN);
		memcpy(ind_data.srcAddress, &rx_buffer[6], ETH_ADDR_LEN);
		ind_data.etehernet_type = ((uint16_t)rx_buffer[12] << 8) | rx_buffer[13];
		ind_data.msdu = &rx_buffer[ETH_HDR_LEN];
		ind_data.msduLength = len - ETH_HDR_LEN;
		ind_data.link_quality = 255;
		ind_data.dbm = 0;

		mac_api_ethernet.data_ind_cb(&mac_api_ethernet, &ind_data);
	}
}

static int8_t bridge_mac_initialize(eth_mac_api_t *api, eth_mac_data_confirm *conf_cb,
				    eth_mac_data_indication *ind_cb, uint8_t parent_id)
{
	api->parent_id = parent_id;
	api->data_conf_cb = conf_cb;
	api->data_ind_cb = ind_cb;
	return 0;
}

static void bridge_data_conf_cb(const eth_mac_api_t *api, const eth_data_conf_t *data)
{
	ARG_UNUSED(api);
	ARG_UNUSED(data);
}

K_THREAD_DEFINE(bridge_rx_tid, BRIDGE_RX_STACK_SIZE, bridge_rx_thread, NULL, NULL, NULL,
		BRIDGE_RX_PRIORITY, 0, 0);

int8_t setup_nanostack_bridge(void)
{
	struct net_if *iface;
	struct sockaddr_ll sll;
	int8_t if_id;
	int ret;

	net_init_core();

	iface = net_if_get_default();
	if (!iface) {
		LOG_ERR("No network interface");
		return -ENODEV;
	}

	memset(&mac_api_ethernet, 0, sizeof(mac_api_ethernet));
	mac_api_ethernet.data_req = bridge_eth_data_req;
	mac_api_ethernet.mac_initialize = bridge_mac_initialize;
	mac_api_ethernet.data_conf_cb = bridge_data_conf_cb;
	mac_api_ethernet.mac48_get = bridge_mac48_get;
	mac_api_ethernet.mac48_set = bridge_mac48_set;
	mac_api_ethernet.iid64_get = bridge_iid64_get;
	mac_api_ethernet.address_resolution_needed = true;

	struct net_linkaddr *link_addr = net_if_get_link_addr(iface);

	memcpy(nanostack_mac_addr, link_addr->addr, ETH_ADDR_LEN);
	nanostack_mac_addr[0] |= 0x02;

	LOG_INF("Zephyr MAC %02x:%02x:%02x:%02x:%02x:%02x, Nanostack MAC "
		"%02x:%02x:%02x:%02x:%02x:%02x",
		link_addr->addr[0], link_addr->addr[1], link_addr->addr[2], link_addr->addr[3],
		link_addr->addr[4], link_addr->addr[5], nanostack_mac_addr[0],
		nanostack_mac_addr[1], nanostack_mac_addr[2], nanostack_mac_addr[3],
		nanostack_mac_addr[4], nanostack_mac_addr[5]);

	bridge_sock = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (bridge_sock < 0) {
		ret = -errno;
		LOG_ERR("Cannot create the AF_PACKET socket: %d", ret);
		return ret;
	}

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = net_if_get_by_iface(iface);

	if (zsock_bind(bridge_sock, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		ret = -errno;
		LOG_ERR("Cannot bind the AF_PACKET socket: %d", ret);
		goto err_close;
	}

	/* Promiscuous mode: receive the frames sent to the Nanostack address */
	if (net_if_set_promisc(iface) < 0) {
		LOG_WRN("Cannot enable promiscuous mode");
	}

	net_if_up(iface);

	if_id = arm_nwk_interface_ethernet_init(&mac_api_ethernet, "eth0");
	if (if_id < 0) {
		LOG_ERR("Cannot create the Ethernet interface: %d", if_id);
		ret = -EIO;
		goto err_close;
	}

	protocol_interface_info_entry_t *cur = protocol_stack_interface_info_get_by_id(if_id);

	if (cur) {
		/* No duplicate address detection, SLAAC address from the EUI-64 */
		cur->dup_addr_detect_transmits = 0;
		memcpy(cur->mac, nanostack_mac_addr, ETH_ADDR_LEN);
		bridge_iid64_get(&mac_api_ethernet, cur->iid_eui64);
		memcpy(cur->iid_slaac, cur->iid_eui64, 8);
	}

	if (arm_nwk_interface_configure_ipv6_bootstrap_set(if_id, NET_IPV6_BOOTSTRAP_AUTONOMOUS,
							   NULL) != 0) {
		LOG_ERR("IPv6 bootstrap configuration refused");
	}
	if (arm_nwk_interface_up(if_id) != 0) {
		LOG_ERR("Cannot bring the interface up");
	}

	/* Default route through this interface */
	uint8_t prefix[16] = {0};

	arm_net_route_add(prefix, 0, NULL, 0xffffffff, 128, if_id);

	LOG_INF("Nanostack Ethernet interface %d ready", if_id);
	return if_id;

err_close:
	zsock_close(bridge_sock);
	bridge_sock = -1;
	return ret;
}
