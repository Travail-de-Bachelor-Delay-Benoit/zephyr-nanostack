#include "nsconfig.h"

#include "bridge_l2.h"
#undef device
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/printk.h>
#define device ns_device
#include "ethernet_mac_api.h"
#include "mbed_trace.h"
#include "net_interface.h"
#include "protocol.h"
#define TRACE_GROUP "bridge"
#define ETH_FRAME_MAX_SIZE 1514

static eth_mac_api_t mac_api_ethernet;

int bridge_sock = -1;

static uint8_t zephyr_mac_addr[6];
static uint8_t nanostack_mac_addr[6];

static int8_t my_mac48_get(const eth_mac_api_t *api, uint8_t *mac_dest)
{
    memcpy(mac_dest, nanostack_mac_addr, 6);
    return 0;
}

static int8_t my_iid64_get(const eth_mac_api_t *api, uint8_t *iid_ptr)
{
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

static int8_t my_mac48_set(const eth_mac_api_t *api, const uint8_t *mac_src)
{
    memcpy(zephyr_mac_addr, mac_src, 6);
    return 0;
}

static void my_eth_data_req(const eth_mac_api_t *api,
                            const eth_data_req_t *data)
{
    static uint8_t frame[1514]; // Buffer de trame complète
    struct sockaddr_ll dst = {0};

    // 1. Construire l'en-tête Ethernet à la main
    // Destination
    memcpy(&frame[0], data->dstAddress, 6);
    // Source
    memcpy(&frame[6], nanostack_mac_addr, 6);
    // EtherType dynamique
    frame[12] = (uint8_t)(data->etehernet_type >> 8);
    frame[13] = (uint8_t)(data->etehernet_type);

    memcpy(&frame[14], data->msdu, data->msduLength);

    dst.sll_family = AF_PACKET;
    dst.sll_ifindex = net_if_get_by_iface(net_if_get_default());
    dst.sll_halen = 6;
    memcpy(dst.sll_addr, data->dstAddress, 6);

    int ret = zsock_sendto(bridge_sock, frame, data->msduLength + 14, 0,
                           (struct sockaddr *)&dst, sizeof(dst));

    if (ret < 0)
    {
        printk("TX Bridge: Erreur (errno %d)\n", errno);
    }
}

void listening_thread(void)
{
    uint8_t rx_buffer[ETH_FRAME_MAX_SIZE];
    int len;
    eth_data_ind_t ind_data;

    printk("LAUNCHING LISTENING THREAD\n");
    while (1)
    {

        if (bridge_sock < 0)
        {
            k_sleep(K_MSEC(100));
            continue;
        }
        len = zsock_recv(bridge_sock, rx_buffer, sizeof(rx_buffer), 0);
        if (len < 0)
        {
            printk("Bridge RX: Error %d\n", errno);
            k_sleep(K_MSEC(10));
            continue;
        }
        if (len >= 14 && memcmp(&rx_buffer[6], nanostack_mac_addr, 6) == 0)
        {
            continue;
        }
        if (len >= 14)
        {
            uint16_t eth_type = ((uint8_t)rx_buffer[12] << 8) | (uint8_t)rx_buffer[13];
        }
        if (len >= 14 && mac_api_ethernet.data_ind_cb)
        {
            memset(&ind_data, 0, sizeof(eth_data_ind_t));

            memcpy(ind_data.dstAddress, &rx_buffer[0], 6);
            memcpy(ind_data.srcAddress, &rx_buffer[6], 6);

            ind_data.etehernet_type =
                ((uint8_t)rx_buffer[12] << 8) | (uint8_t)rx_buffer[13];

            ind_data.msdu = &rx_buffer[14];
            ind_data.msduLength = len - 14;

            ind_data.link_quality = 255;
            ind_data.dbm = 0;

            mac_api_ethernet.data_ind_cb(&mac_api_ethernet, &ind_data);
        }
    }
}

static int8_t my_mac_initialize(eth_mac_api_t *api,
                                eth_mac_data_confirm *conf_cb,
                                eth_mac_data_indication *ind_cb,
                                uint8_t parent_id)
{
    api->parent_id = parent_id;
    api->data_conf_cb = conf_cb;
    api->data_ind_cb = ind_cb;
    return 0;
}

static void my_data_conf_cb(const eth_mac_api_t *api,
                            const eth_data_conf_t *data)
{
}

K_THREAD_DEFINE(bridge_rx_tid, 2048, listening_thread, NULL, NULL, NULL, 1, 0,
                0);

int8_t setup_nanostack_bridge(void)
{
    struct net_if *iface;
    struct sockaddr_ll sll;
    int8_t if_id;
    net_init_core();
    printk("\n--- Initialisation du pont AF_PACKET Nanostack ---\n");

    iface = net_if_get_default();
    if (!iface)
    {
        printk("Erreur : Aucune interface réseau Zephyr trouvée.\n");
        return -1;
    }

    // Remise à zéro par sécurité
    memset(&mac_api_ethernet, 0, sizeof(eth_mac_api_t));

    // Assignation de nos callbacks
    mac_api_ethernet.data_req = my_eth_data_req;
    mac_api_ethernet.mac_initialize = my_mac_initialize;
    mac_api_ethernet.data_conf_cb = my_data_conf_cb;
    mac_api_ethernet.mac48_get = my_mac48_get;
    mac_api_ethernet.mac48_set = my_mac48_set;
    mac_api_ethernet.iid64_get = my_iid64_get;

    mac_api_ethernet.address_resolution_needed = true;
    struct net_linkaddr *link_addr = net_if_get_link_addr(iface);
    memcpy(nanostack_mac_addr, link_addr->addr, 6);
    memcpy(zephyr_mac_addr, link_addr->addr, 6);
    // Activer le bit LAA (Locally Administered Address) pour éviter tout conflit sur le routeur
    nanostack_mac_addr[0] |= 0x02;

    printk("MAC Zephyr (Natif)   : %02x:%02x:%02x:%02x:%02x:%02x\n",
           link_addr->addr[0], link_addr->addr[1], link_addr->addr[2],
           link_addr->addr[3], link_addr->addr[4], link_addr->addr[5]);

    printk("MAC Nanostack (Fake) : %02x:%02x:%02x:%02x:%02x:%02x\n",
           nanostack_mac_addr[0], nanostack_mac_addr[1], nanostack_mac_addr[2],
           nanostack_mac_addr[3], nanostack_mac_addr[4], nanostack_mac_addr[5]);

    bridge_sock = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (bridge_sock < 0)
    {
        printk("Erreur : Impossible de créer le socket AF_PACKET (errno %d).\n",
               errno);
        return -1;
    }

    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex = net_if_get_by_iface(iface);

    if (zsock_bind(bridge_sock, (struct sockaddr *)&sll, sizeof(sll)) < 0)
    {
        printk("Erreur : Impossible de bind le socket.\n");
        zsock_close(bridge_sock);
        return -1;
    }
    if (net_if_set_promisc(iface) < 0)
    {
        printk("Attention : Impossible de passer en mode promiscuous.\n");
    }

    // On s'assure que le matériel Zephyr sous-jacent est allumé
    net_if_up(iface);

    if_id = arm_nwk_interface_ethernet_init(&mac_api_ethernet, "eth0");
    printk("Statut Ethernet Init : %d\n", if_id);

    if (if_id >= 0)
    {
        protocol_interface_info_entry_t *cur =
            protocol_stack_interface_info_get_by_id(if_id);

        if (cur)
        {
            cur->dup_addr_detect_transmits = 0;

            memcpy(cur->mac, nanostack_mac_addr, 6);

            // 2. Calculer et forcer l'IID basé sur la MAC FAKE
            my_iid64_get(&mac_api_ethernet, cur->iid_eui64);

            // 3. Forcer l'IID utilisé pour le SLAAC
            memcpy(cur->iid_slaac, cur->iid_eui64, 8);
        }
        int ret_boot = arm_nwk_interface_configure_ipv6_bootstrap_set(
            if_id, NET_IPV6_BOOTSTRAP_AUTONOMOUS, NULL);

        int ret_up = arm_nwk_interface_up(if_id);

        uint8_t prefix[16] = {0};
        arm_net_route_add(prefix, 0, NULL, 0xffffffff, 128, if_id);
    }
    else
    {
        printk(
            "=> ERREUR CRITIQUE: Impossible d'initialiser l'interface Ethernet.\n");
        zsock_close(bridge_sock);
        return -1;
    }

    return if_id;
}