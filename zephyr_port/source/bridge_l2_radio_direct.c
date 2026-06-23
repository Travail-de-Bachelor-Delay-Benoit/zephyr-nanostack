#include "nsconfig.h"
#include "bridge_l2_radio_direct.h"

// Décommentez pour le mode Wi-SUN
#define CONFIG_BRIDGE_WISUN

#undef device
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/sys/printk.h>
#include <zephyr/device.h>
#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/net/ieee802154.h>
#include "zephyr_port.h"

#define device ns_device
#include "platform/arm_hal_phy.h"
#include "net_interface.h"
#include "mac_api.h"
#include "sw_mac.h"
#include "protocol.h"

#ifdef CONFIG_BRIDGE_WISUN
#include "ws_management_api.h"
#include "fhss_config.h"
#include "fhss_api.h"
#endif

#undef device

#define TRACE_GROUP "bridge-radio-direct"

#ifdef CONFIG_BRIDGE_WISUN
#define RADIO_MTU_SIZE 2047
#else
#define RADIO_MTU_SIZE 127
#endif

static phy_device_driver_s radio_driver;
static int8_t radio_phy_id = -1;
static struct net_if *radio_iface = NULL;
static uint8_t radio_mac_addr[8];

static const struct device *radio_dev = NULL;
static struct ieee802154_radio_api *radio_api = NULL;

// Configurations des canaux
#ifdef CONFIG_BRIDGE_WISUN
static const phy_rf_channel_configuration_s radio_channel_config = {
    .channel_0_center_frequency = 863100000ULL,
    .channel_spacing = 200000,
    .datarate = 50000,
    .number_of_channels = 35,
    .modulation = M_2FSK,
    .modulation_index = MODULATION_INDEX_0_5,
    .fec = false};

static const phy_device_channel_page_s radio_channel_page = {
    .channel_page = CHANNEL_PAGE_9,
    .rf_channel_configuration = &radio_channel_config};
#else
static const phy_rf_channel_configuration_s radio_channel_config = {
    .channel_0_center_frequency = 2405000000ULL,
    .channel_spacing = 5000000,
    .number_of_channels = 16};

static const phy_device_channel_page_s radio_channel_page = {
    .channel_page = CHANNEL_PAGE_0,
    .rf_channel_configuration = &radio_channel_config};
#endif

// Stub FHSS Timer pour Wi-SUN si nécessaire
#ifdef CONFIG_BRIDGE_WISUN
#define NUMBER_OF_SIMULTANEOUS_TIMEOUTS 2

struct bridge_fhss_timeout_s
{
    void (*fhss_timer_callback)(const fhss_api_t *api, uint16_t);
    struct k_timer timer;
    struct k_work work;
    bool active;
    uint32_t start_time;
    uint32_t duration;
};

static struct bridge_fhss_timeout_s fhss_timeouts[NUMBER_OF_SIMULTANEOUS_TIMEOUTS];
static const fhss_api_t *fhss_active_handle = NULL;

static void bridge_fhss_work_handler(struct k_work *work)
{
    struct bridge_fhss_timeout_s *fhss_tim = CONTAINER_OF(work, struct bridge_fhss_timeout_s, work);
    nanostack_lock();
    if (fhss_tim->active)
    {
        fhss_tim->active = false;
        if (fhss_tim->fhss_timer_callback && fhss_active_handle)
        {
            uint32_t elapsed = k_ticks_to_us_near32(k_uptime_ticks()) - fhss_tim->start_time;
            uint16_t overshoot = 0;
            if (elapsed > fhss_tim->duration)
            {
                overshoot = (uint16_t)(elapsed - fhss_tim->duration);
            }
            fhss_tim->fhss_timer_callback(fhss_active_handle, overshoot);
        }
    }
    nanostack_unlock();
}

static void bridge_fhss_timer_expiry_fn(struct k_timer *timer)
{
    for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++)
    {
        if (&fhss_timeouts[i].timer == timer)
        {
            if (fhss_timeouts[i].active)
            {
                k_work_submit(&fhss_timeouts[i].work);
            }
            break;
        }
    }
}

static struct bridge_fhss_timeout_s *find_timeout(void (*callback)(const fhss_api_t *api, uint16_t))
{
    for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++)
    {
        if (fhss_timeouts[i].fhss_timer_callback == callback)
        {
            return &fhss_timeouts[i];
        }
    }
    return NULL;
}

static struct bridge_fhss_timeout_s *allocate_timeout(void)
{
    for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++)
    {
        if (fhss_timeouts[i].fhss_timer_callback == NULL)
        {
            return &fhss_timeouts[i];
        }
    }
    return NULL;
}

static int dummy_fhss_timer_start(uint32_t slots, void (*callback)(const fhss_api_t *api, uint16_t), const fhss_api_t *callback_param)
{
    struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
    if (!fhss_tim)
    {
        fhss_tim = allocate_timeout();
    }
    if (!fhss_tim)
    {
        printk("[FHSS TIMER] Erreur: impossible d'allouer un timeout\n");
        return -1;
    }

    // Stop current timer and cancel pending work to ensure no stale expirations
    k_timer_stop(&fhss_tim->timer);
    k_work_cancel(&fhss_tim->work);

    fhss_tim->fhss_timer_callback = callback;
    fhss_tim->active = true;
    fhss_tim->start_time = k_ticks_to_us_near32(k_uptime_ticks());
    fhss_tim->duration = slots;
    fhss_active_handle = callback_param;

    k_timer_start(&fhss_tim->timer, K_USEC(slots), K_NO_WAIT);

    return 0;
}

static int dummy_fhss_timer_stop(void (*callback)(const fhss_api_t *api, uint16_t), const fhss_api_t *api)
{
    (void)api;
    struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
    if (!fhss_tim)
    {
        return -1;
    }
    k_timer_stop(&fhss_tim->timer);
    k_work_cancel(&fhss_tim->work);
    fhss_tim->active = false;
    return 0;
}

static uint32_t dummy_fhss_get_remaining_slots(void (*callback)(const fhss_api_t *api, uint16_t), const fhss_api_t *api)
{
    (void)api;
    struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
    if (!fhss_tim || !fhss_tim->active)
    {
        return 0;
    }
    k_ticks_t remaining_ticks = k_timer_remaining_ticks(&fhss_tim->timer);
    return k_ticks_to_us_near32(remaining_ticks);
}

static uint32_t dummy_fhss_timestamp_read(const fhss_api_t *api)
{
    (void)api;
    return k_ticks_to_us_near32(k_uptime_ticks());
}

static fhss_timer_t dummy_fhss_functions = {
    .fhss_timer_start = dummy_fhss_timer_start,
    .fhss_timer_stop = dummy_fhss_timer_stop,
    .fhss_get_remaining_slots = dummy_fhss_get_remaining_slots,
    .fhss_get_timestamp = dummy_fhss_timestamp_read,
    .fhss_resolution_divider = 1};

static void bridge_fhss_timer_init(void)
{
    for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++)
    {
        k_timer_init(&fhss_timeouts[i].timer, bridge_fhss_timer_expiry_fn, NULL);
        k_work_init(&fhss_timeouts[i].work, bridge_fhss_work_handler);
        fhss_timeouts[i].fhss_timer_callback = NULL;
        fhss_timeouts[i].active = false;
    }
}
#endif
void *bridge_l2_radio_fhss_timer_get(void)
{
#ifdef CONFIG_BRIDGE_WISUN
    return &dummy_fhss_functions;
#else
    return NULL;
#endif
}
// Hook de capture synchrone pour la réception
static bool radio_direct_rx_hook(struct npf_test *test, struct net_pkt *pkt)
{
    (void)test;
    if (net_pkt_iface(pkt) == radio_iface)
    {
        struct net_buf *buf = pkt->buffer;
        if (buf && radio_driver.phy_rx_cb && radio_phy_id >= 0)
        {
            uint16_t len = net_buf_frags_len(buf);
            // Rediriger le paquet brut directement vers Nanostack
            nanostack_lock();
            radio_driver.phy_rx_cb(buf->data, len, 255, -50, radio_phy_id);
            nanostack_unlock();
        }
        // Retourne true pour valider la règle de filtre et éliminer le paquet côté Zephyr
        return true;
    }
    return false;
}

static struct npf_test radio_rx_test = {
    .fn = radio_direct_rx_hook,
};

static struct npf_rule radio_rx_rule = {
    .result = NET_DROP, // Drop le paquet pour éviter que Zephyr ne le traite de son côté
    .nb_tests = 1,
    .tests = {&radio_rx_test}};

static int8_t radio_address_write(phy_address_type_e address_type, uint8_t *address_ptr)
{
    if (address_type == PHY_MAC_64BIT)
    {
        memcpy(radio_mac_addr, address_ptr, 8);
    }
    return 0;
}

static int8_t radio_state_control(phy_interface_state_e state, uint8_t rf_channel)
{
    if (!radio_dev)
    {
#if DT_HAS_CHOSEN(zephyr_ieee802154)
        radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
        if (device_is_ready(radio_dev))
        {
            radio_api = (struct ieee802154_radio_api *)radio_dev->api;
        }
#endif
    }

    if (state == PHY_INTERFACE_UP)
    {
        if (radio_api && radio_api->set_channel)
        {
            radio_api->set_channel(radio_dev, rf_channel);
        }
        if (radio_api && radio_api->start)
        {
            radio_api->start(radio_dev);
        }
        return 0;
    }
    else if (state == PHY_INTERFACE_DOWN)
    {
        if (radio_api && radio_api->stop)
        {
            radio_api->stop(radio_dev);
        }
        return 0;
    }
    return -1;
}

static int8_t radio_extension(phy_extension_type_e extension_type, uint8_t *data_ptr)
{
    if (!radio_dev)
    {
#if DT_HAS_CHOSEN(zephyr_ieee802154)
        radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
#endif
        if (radio_dev && device_is_ready(radio_dev))
        {
            radio_api = (struct ieee802154_radio_api *)radio_dev->api;
        }
    }

    switch (extension_type)
    {
        case PHY_EXTENSION_DYNAMIC_RF_SUPPORTED:
            if (data_ptr)
            {
                *(bool *)data_ptr = true;
            }
            return 0;

        case PHY_EXTENSION_SET_CHANNEL:
            if (data_ptr && radio_api && radio_api->set_channel)
            {
                uint8_t channel = *data_ptr;
                int ret = radio_api->set_channel(radio_dev, channel);
                if (ret != 0)
                {
                    printk("radio_extension: set_channel(%u) failed: %d\n", channel, ret);
                    return -1;
                }
                return 0;
            }
            return -1;

        case PHY_EXTENSION_GET_TIMESTAMP:
        case PHY_EXTENSION_READ_RX_TIME:
            if (data_ptr)
            {
                *(uint32_t *)data_ptr = k_ticks_to_us_near32(k_uptime_ticks());
            }
            return 0;

        case PHY_EXTENSION_GET_SYMBOLS_PER_SECOND:
            if (data_ptr)
            {
                *(uint32_t *)data_ptr = radio_channel_config.datarate;
            }
            return 0;

        default:
            break;
    }

    return 0;
}

static int8_t radio_tx(uint8_t *data_ptr, uint16_t data_len, uint8_t tx_handle, data_protocol_e protocol)
{
    if (!radio_api || !radio_dev)
    {
        if (radio_driver.phy_tx_done_cb)
        {
            radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_TX_FAIL, 0, 0);
        }
        return -1;
    }

    int8_t status = PHY_TX_ALLOWED;
    if (radio_driver.phy_tx_done_cb)
    {
        status = radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_CCA_PREPARE, 0, 0);
    }

    if (status != PHY_TX_ALLOWED)
    {
        printk("Direct TX Radio: Transmission not allowed by stack (%d)\n", status);
        return 0;
    }

    // Allouer un net_pkt brut
    struct net_pkt *pkt = net_pkt_alloc_with_buffer(radio_iface, data_len, AF_UNSPEC, 0, K_NO_WAIT);
    if (!pkt)
    {
        printk("Direct TX Radio: Erreur allocation net_pkt\n");
        if (radio_driver.phy_tx_done_cb)
        {
            radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_TX_FAIL, 0, 0);
        }
        return -1;
    }

    // Copier le paquet brut
    if (net_pkt_write(pkt, data_ptr, data_len) < 0)
    {
        printk("Direct TX Radio: Erreur ecriture net_pkt\n");
        net_pkt_unref(pkt);
        if (radio_driver.phy_tx_done_cb)
        {
            radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_TX_FAIL, 0, 0);
        }
        return -1;
    }

    // Envoyer directement via l'API physique du transceiver
    struct net_buf *frag = pkt->buffer;
    int ret = radio_api->tx(radio_dev, IEEE802154_TX_MODE_CSMA_CA, pkt, frag);

    net_pkt_unref(pkt);

    if (ret < 0)
    {
        printk("Direct TX Radio: Erreur tx API (%d)\n", ret);
        if (radio_driver.phy_tx_done_cb)
        {
            radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_TX_FAIL, 0, 0);
        }
    }
    else
    {
        if (radio_driver.phy_tx_done_cb)
        {
            radio_driver.phy_tx_done_cb(radio_phy_id, tx_handle, PHY_LINK_TX_SUCCESS, 0, 0);
        }
    }
    return 0;
}

int8_t setup_nanostack_bridge_radio_direct(void)
{
    int8_t if_id;
    net_init_core();
#ifdef CONFIG_BRIDGE_WISUN
    bridge_fhss_timer_init();
#endif
    printk("\n--- Initialisation du pont Direct Radio (Sans AF_PACKET) ---\n");

    radio_iface = NULL;
#if defined(CONFIG_NET_L2_IEEE802154)
    radio_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(IEEE802154));
#endif
    if (!radio_iface)
    {
        radio_iface = net_if_get_default();
    }

    if (!radio_iface)
    {
        printk("Erreur : Aucune interface reseau radio Zephyr trouvee.\n");
        return -1;
    }

// Récupérer le driver radio physique
#if DT_HAS_CHOSEN(zephyr_ieee802154)
    radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
    if (device_is_ready(radio_dev))
    {
        radio_api = (struct ieee802154_radio_api *)radio_dev->api;
    }
#endif

    if (!radio_api)
    {
        printk("Erreur : Impossible de charger l'API du driver radio de Zephyr.\n");
        return -1;
    }

    memset(&radio_driver, 0, sizeof(phy_device_driver_s));

    struct net_linkaddr *link_addr = net_if_get_link_addr(radio_iface);

    memcpy(radio_mac_addr, link_addr->addr, 8);

    printk("MAC Radio Zephyr (Natif) : %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\n",
           radio_mac_addr[0], radio_mac_addr[1], radio_mac_addr[2], radio_mac_addr[3],
           radio_mac_addr[4], radio_mac_addr[5], radio_mac_addr[6], radio_mac_addr[7]);

    radio_driver.PHY_MAC = radio_mac_addr;
#ifdef CONFIG_BRIDGE_WISUN
    radio_driver.link_type = PHY_LINK_15_4_SUBGHZ_TYPE;
#else
    radio_driver.link_type = PHY_LINK_15_4_2_4GHZ_TYPE;
#endif
    radio_driver.phy_MTU = RADIO_MTU_SIZE;
    radio_driver.phy_header_length = 0;
    radio_driver.phy_tail_length = 2; // FCS length
    radio_driver.phy_channel_pages = &radio_channel_page;

    radio_driver.tx = radio_tx;
    radio_driver.address_write = radio_address_write;
    radio_driver.state_control = radio_state_control;
    radio_driver.extension = radio_extension;

    // Enregistrer le hook de réception synchrone
    npf_insert_recv_rule(&radio_rx_rule);
    printk("Règle de filtrage RX (net_pkt_filter) enregistrée avec succès.\n");

    radio_phy_id = arm_net_phy_register(&radio_driver);
    if (radio_phy_id < 0)
    {
        printk("Erreur fatale Register Radio PHY: %d\n", radio_phy_id);
        return -1;
    }

    printk("PHY Radio Direct enregistré ! ID assigné = %d\n", radio_phy_id);

    struct mac_description_storage_size_s storage = {
        .device_decription_table_size = 10,
        .key_description_table_size = 4,
        .key_lookup_size = 1,
        .key_usage_size = 1};

    struct mac_api_s *mac_api = ns_sw_mac_create(radio_phy_id, &storage);
    if (mac_api == NULL)
    {
        printk("Error while creating mac api\n");
        return -1;
    }

    if_id = arm_nwk_interface_lowpan_init(mac_api, "lowpan0");
    printk("Statut Lowpan Init : %d\n", if_id);

    if (if_id >= 0)
    {
#ifdef CONFIG_BRIDGE_WISUN
        radio_driver.state_control(PHY_INTERFACE_UP, 0);
#else
        radio_driver.state_control(PHY_INTERFACE_UP, 11);
#endif
    }
    else
    {
        printk("=> ERREUR CRITIQUE: Impossible d'initialiser l'interface Lowpan.\n");
        return -1;
    }

    return if_id;
}
