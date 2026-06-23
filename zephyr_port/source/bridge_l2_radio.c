
#include "bridge_l2_radio.h"
#include "nsconfig.h"

// ==========================================
// CONFIGURATION DE LA RADIO
// ==========================================
// Decommentez la ligne ci-dessous pour passer en mode Wi-SUN (sub-GHz /
// 802.15.4g). Laissez-la commentee pour utiliser le mode standard 6LoWPAN ND
// (2.4 GHz).
#define CONFIG_BRIDGE_WISUN

#undef device
#include "zephyr_port.h"
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ieee802154.h>
#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_pkt_filter.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/time_units.h>

#define device ns_device
#include "mac_api.h"
#include "net_interface.h"
#include "platform/arm_hal_phy.h"
#include "protocol.h"
#include "sw_mac.h"
#ifdef CONFIG_BRIDGE_WISUN
#include "fhss_api.h"
#include "fhss_config.h"
#include "ws_management_api.h"
#endif

#undef device
#undef device

#define TRACE_GROUP "bridge-radio"

#define TRACE_GROUP "bridge-radio"

#ifdef CONFIG_BRIDGE_WISUN
#define RADIO_MTU_SIZE 2047
#else
#define RADIO_MTU_SIZE 127
#endif

static phy_device_driver_s radio_driver;
static int8_t radio_phy_id = -1;
static struct net_if *radio_iface = NULL;
static int radio_bridge_sock_tx = -1;
static int radio_bridge_sock_rx = -1;
static uint8_t radio_mac_addr[8];

static const struct device *radio_dev = NULL;
static struct ieee802154_radio_api *radio_api = NULL;

static uint32_t last_rx_timestamp = 0;
static uint32_t last_tx_timestamp = 0;

// Configurations des canaux
#ifdef CONFIG_BRIDGE_WISUN
// Regulaory Domain 0x3 operating class 2, operating mode = 3
// Configuration Sub-GHz pour Wi-SUN (Exemple en Europe 868 MHz)
static const phy_rf_channel_configuration_s radio_channel_config = {
    .channel_0_center_frequency = 863100000ULL,
    .channel_spacing = 200000,
    .datarate = 150000,
    .number_of_channels = 35,
    .modulation = M_2FSK,
    .modulation_index = MODULATION_INDEX_0_5,
    .fec = false};

static const phy_device_channel_page_s radio_channel_page = {
    .channel_page = CHANNEL_PAGE_9,
    .rf_channel_configuration = &radio_channel_config};
#else
// Configuration 2.4 GHz standard pour 6LoWPAN
static const phy_rf_channel_configuration_s radio_channel_config = {
    .channel_0_center_frequency = 2405000000ULL,
    .channel_spacing = 5000000,
    .datarate = 250000,
    .number_of_channels = 16};

static const phy_device_channel_page_s radio_channel_page = {
    .channel_page = CHANNEL_PAGE_0,
    .rf_channel_configuration = &radio_channel_config};
#endif

// Stub FHSS Timer local pour Wi-SUN si non disponible dans le HAL port
#ifdef CONFIG_BRIDGE_WISUN
#define NUMBER_OF_SIMULTANEOUS_TIMEOUTS 2

struct bridge_fhss_timeout_s {
  void (*fhss_timer_callback)(const fhss_api_t *api, uint16_t);
  struct k_timer timer;
  struct k_work work;
  bool active;
  uint32_t start_time;
  uint32_t duration;
};

static struct bridge_fhss_timeout_s
    fhss_timeouts[NUMBER_OF_SIMULTANEOUS_TIMEOUTS];
static const fhss_api_t *fhss_active_handle = NULL;

static void bridge_fhss_work_handler(struct k_work *work) {
  struct bridge_fhss_timeout_s *fhss_tim =
      CONTAINER_OF(work, struct bridge_fhss_timeout_s, work);
  nanostack_lock();
  if (fhss_tim->active) {
    fhss_tim->active = false;
    if (fhss_tim->fhss_timer_callback && fhss_active_handle) {
      uint32_t elapsed =
          k_ticks_to_us_near32(k_uptime_ticks()) - fhss_tim->start_time;
      uint16_t overshoot = 0;
      if (elapsed > fhss_tim->duration) {
        overshoot = (uint16_t)(elapsed - fhss_tim->duration);
      }
      fhss_tim->fhss_timer_callback(fhss_active_handle, overshoot);
    }
  }
  nanostack_unlock();
}

static void bridge_fhss_timer_expiry_fn(struct k_timer *timer) {
  for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++) {
    if (&fhss_timeouts[i].timer == timer) {
      if (fhss_timeouts[i].active) {
        k_work_submit(&fhss_timeouts[i].work);
      }
      break;
    }
  }
}

static struct bridge_fhss_timeout_s *
find_timeout(void (*callback)(const fhss_api_t *api, uint16_t)) {
  for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++) {
    if (fhss_timeouts[i].fhss_timer_callback == callback) {
      return &fhss_timeouts[i];
    }
  }
  return NULL;
}

static struct bridge_fhss_timeout_s *allocate_timeout(void) {
  for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++) {
    if (fhss_timeouts[i].fhss_timer_callback == NULL) {
      return &fhss_timeouts[i];
    }
  }
  return NULL;
}

static int dummy_fhss_timer_start(uint32_t slots,
                                  void (*callback)(const fhss_api_t *api,
                                                   uint16_t),
                                  const fhss_api_t *callback_param) {
  struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
  if (!fhss_tim) {
    fhss_tim = allocate_timeout();
  }
  if (!fhss_tim) {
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

static int dummy_fhss_timer_stop(void (*callback)(const fhss_api_t *api,
                                                  uint16_t),
                                 const fhss_api_t *api) {
  (void)api;
  struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
  if (!fhss_tim) {
    return -1;
  }
  k_timer_stop(&fhss_tim->timer);
  k_work_cancel(&fhss_tim->work);
  fhss_tim->active = false;
  return 0;
}

static uint32_t dummy_fhss_get_remaining_slots(
    void (*callback)(const fhss_api_t *api, uint16_t), const fhss_api_t *api) {
  (void)api;
  struct bridge_fhss_timeout_s *fhss_tim = find_timeout(callback);
  if (!fhss_tim || !fhss_tim->active) {
    return 0;
  }
  k_ticks_t remaining_ticks = k_timer_remaining_ticks(&fhss_tim->timer);
  return k_ticks_to_us_near32(remaining_ticks);
}

static uint32_t dummy_fhss_timestamp_read(const fhss_api_t *api) {
  (void)api;
  return k_ticks_to_us_near32(k_uptime_ticks());
}

static fhss_timer_t dummy_fhss_functions = {
    .fhss_timer_start = dummy_fhss_timer_start,
    .fhss_timer_stop = dummy_fhss_timer_stop,
    .fhss_get_remaining_slots = dummy_fhss_get_remaining_slots,
    .fhss_get_timestamp = dummy_fhss_timestamp_read,
    .fhss_resolution_divider = 1};

static void bridge_fhss_timer_init(void) {
  for (int i = 0; i < NUMBER_OF_SIMULTANEOUS_TIMEOUTS; i++) {
    k_timer_init(&fhss_timeouts[i].timer, bridge_fhss_timer_expiry_fn, NULL);
    k_work_init(&fhss_timeouts[i].work, bridge_fhss_work_handler);
    fhss_timeouts[i].fhss_timer_callback = NULL;
    fhss_timeouts[i].active = false;
  }
}
#endif

void *bridge_l2_radio_fhss_timer_get(void) {
#ifdef CONFIG_BRIDGE_WISUN
  return &dummy_fhss_functions;
#else
  return NULL;
#endif
}

static int8_t radio_address_write(phy_address_type_e address_type,
                                  uint8_t *address_ptr) {
  if (address_type == PHY_MAC_64BIT) {
    memcpy(radio_mac_addr, address_ptr, 8);
  }
  return 0;
}

static int8_t radio_state_control(phy_interface_state_e state,
                                  uint8_t rf_channel) {
  // Initialisation différée si non fait
  if (!radio_dev) {
#if DT_HAS_CHOSEN(zephyr_ieee802154)
    radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
#endif
    if (radio_dev && device_is_ready(radio_dev)) {
      radio_api = (struct ieee802154_radio_api *)radio_dev->api;
    } else {
      printk("ERREUR: Radio device non trouvé ou non prêt !\n");
      return -1;
    }
  }

  if (state == PHY_INTERFACE_UP) {
    if (radio_api->set_channel) {
      radio_api->set_channel(radio_dev, rf_channel);
    }
    if (radio_api->start) {
      return radio_api->start(
          radio_dev); // Retourne le code d'erreur de la radio
    }
  } else if (state == PHY_INTERFACE_DOWN) {
    if (radio_api->stop) {
      return radio_api->stop(radio_dev);
    }
  }
  return -1;
}

static int8_t radio_extension(phy_extension_type_e extension_type,
                              uint8_t *data_ptr) {
  if (!radio_dev) {
#if DT_HAS_CHOSEN(zephyr_ieee802154)
    radio_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_ieee802154));
#endif
    if (radio_dev && device_is_ready(radio_dev)) {
      radio_api = (struct ieee802154_radio_api *)radio_dev->api;
    }
  }

  switch (extension_type) {
  case PHY_EXTENSION_DYNAMIC_RF_SUPPORTED:
    if (data_ptr) {
      *(bool *)data_ptr = true;
    }
    return 0;

  case PHY_EXTENSION_SET_CHANNEL:
    if (data_ptr && radio_api && radio_api->set_channel) {
      uint8_t channel = *data_ptr;
      int ret = radio_api->set_channel(radio_dev, channel);
      if (ret != 0) {
        printk("radio_extension: set_channel(%u) failed: %d\n", channel, ret);
        return -1;
      }
      return 0;
    }
    return -1;

  case PHY_EXTENSION_GET_TIMESTAMP:
  case PHY_EXTENSION_READ_RX_TIME:
    if (data_ptr) {
      *(uint32_t *)data_ptr = k_ticks_to_us_near32(k_uptime_ticks());
    }
    return 0;

  case PHY_EXTENSION_GET_SYMBOLS_PER_SECOND:
    if (data_ptr) {
      *(uint32_t *)data_ptr = radio_channel_config.datarate;
    }
    return 0;

  default:
    break;
  }

  return 0;
}

static void print_hex(const char *prefix, const uint8_t *data, uint16_t len) {
  printk("%s [%d octets]: ", prefix, len);
  for (uint16_t i = 0; i < len; i++) {
    printk("%02x ", data[i]);
  }
  printk("\n");
}

static struct k_timer tx_done_timer;
static struct k_work tx_done_work;
static struct k_work tx_prepare_work;
static uint8_t pending_tx_buf[2048];
static uint16_t pending_tx_len;
static uint8_t pending_tx_handle;
static bool is_sending = false;

static void tx_done_work_handler(struct k_work *work) {
  (void)work;
  nanostack_lock();
  is_sending = false;
  if (radio_driver.phy_tx_done_cb) {
    radio_driver.phy_tx_done_cb(radio_phy_id, pending_tx_handle,
                                PHY_LINK_TX_SUCCESS, 0, 0);
  }
  nanostack_unlock();
}

static void tx_done_timer_expiry(struct k_timer *timer) {
  (void)timer;
  k_work_submit(&tx_done_work);
}

static void tx_prepare_work_handler(struct k_work *work) {
  (void)work;
  nanostack_lock();
  if (!is_sending) {
    nanostack_unlock();
    return;
  }

  int8_t status = PHY_TX_ALLOWED;
  if (radio_driver.phy_tx_done_cb) {
    status = radio_driver.phy_tx_done_cb(radio_phy_id, pending_tx_handle,
                                         PHY_LINK_CCA_PREPARE, 0, 0);
  }

  if (status == PHY_TX_ALLOWED) {
    struct sockaddr_ll dst = {0};
    dst.sll_family = AF_PACKET;
    dst.sll_protocol = htons(ETH_P_ALL);
    dst.sll_ifindex = net_if_get_by_iface(radio_iface);

    int ret = zsock_sendto(radio_bridge_sock_tx, pending_tx_buf, pending_tx_len, 0,
                           (struct sockaddr *)&dst, sizeof(dst));

    if (ret < 0) {
      is_sending = false;
      printk("TX Radio Bridge: Erreur (errno %d)\n", errno);
      if (radio_driver.phy_tx_done_cb) {
        radio_driver.phy_tx_done_cb(radio_phy_id, pending_tx_handle,
                                    PHY_LINK_TX_FAIL, 0, 0);
      }
    } else {
      printk("[TX Radio Bridge] Sent packet of %d bytes\n", pending_tx_len);
      last_tx_timestamp = k_ticks_to_us_near32(k_uptime_ticks());

      uint32_t bitrate = radio_channel_config.datarate;
      if (bitrate == 0) {
        bitrate = 50000;
      }
      uint32_t tx_time_ms = (pending_tx_len * 8 * 1000) / bitrate;
      tx_time_ms += 15; // Marge pour préambule, SFD, CSMA-CA et ACK

      k_timer_start(&tx_done_timer, K_MSEC(tx_time_ms), K_NO_WAIT);
    }
  } else if (status == PHY_RESTART_CSMA) {
    printk("TX Radio Bridge: Restart CSMA requested\n");
    k_work_submit(&tx_prepare_work);
  } else {
    printk("TX Radio Bridge: Transmission not allowed by stack (status = %d)\n",
           status);
    is_sending = false;
  }

  nanostack_unlock();
}

static int8_t radio_tx(uint8_t *data_ptr, uint16_t data_len, uint8_t tx_handle,
                       data_protocol_e protocol) {
  // 1. Protection : Eviter la ré-entrante et les buffers invalides
  if (is_sending || data_ptr == NULL || data_len == 0) {
    return -1;
  }
  if (data_len > sizeof(pending_tx_buf)) {
    printk("radio_tx: Packet too long: %u\n", data_len);
    return -1;
  }

  is_sending = true;
  pending_tx_handle = tx_handle;
  memcpy(pending_tx_buf, data_ptr, data_len);
  pending_tx_len = data_len;

  k_work_submit(&tx_prepare_work);
  return 0;
}

// Noms des types de trames IEEE 802.15.4
static const char *mac_frame_type_str(uint8_t type) {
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

static void radio_rx_thread(void *p1, void *p2, void *p3) {
  (void)p1;
  (void)p2;
  (void)p3;
  static uint8_t rx_buf[2048];
  struct sockaddr_ll src_addr;
  socklen_t addr_len;

  printk("[Radio RX Thread] Lancement du thread d'écoute RX\n");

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
        printk("[Radio RX] Erreur de lecture socket (errno %d)\n", errno);
      }
      k_sleep(K_MSEC(10));
      continue;
    }

    // Filtrer les paquets que nous avons nous-mêmes émis en TX
    if (src_addr.sll_pkttype == PACKET_OUTGOING) {
      continue;
    }

    printk("[RX Radio Bridge] Received packet of %d bytes\n", len);

    // Log de la trame reçue avec type MAC 802.15.4
    if (len >= 2) {
      uint16_t fcf = (uint16_t)rx_buf[0] | ((uint16_t)rx_buf[1] << 8);
      uint8_t frame_type = fcf & 0x07;
      bool security = (fcf >> 3) & 1;
      bool frame_pending = (fcf >> 4) & 1;
      bool ack_req = (fcf >> 5) & 1;
      bool pan_id_comp = (fcf >> 6) & 1;
      uint8_t dst_mode = (fcf >> 10) & 0x3;
      uint8_t src_mode = (fcf >> 14) & 0x3;
      printk("[RX Radio] %d octets | Type: %s (0x%04x) | Sec:%d FP:%d AR:%d "
             "PIC:%d DM:%d SM:%d\n",
             len, mac_frame_type_str(frame_type), fcf, security, frame_pending,
             ack_req, pan_id_comp, dst_mode, src_mode);
    } else {
      printk("[RX Radio] %d octets (trame trop courte)\n", len);
    }
    print_hex("  [RX Dump]", rx_buf, len > 48 ? 48 : len);

    // Transmettre la trame brute directement à Nanostack
    if (radio_driver.phy_rx_cb && radio_phy_id >= 0) {
      last_rx_timestamp = k_ticks_to_us_near32(k_uptime_ticks());
      nanostack_lock();
      radio_driver.phy_rx_cb(rx_buf, len, 255, -50, radio_phy_id);
      nanostack_unlock();
    }
  }
}

K_THREAD_DEFINE(radio_rx_tid, 2048, radio_rx_thread, NULL, NULL, NULL, 1, 0, 0);

int8_t setup_nanostack_bridge_radio(void) {
  struct sockaddr_ll sll;
  int8_t if_id;
  net_init_core();
#ifdef CONFIG_BRIDGE_WISUN
  bridge_fhss_timer_init();
#endif
  k_timer_init(&tx_done_timer, tx_done_timer_expiry, NULL);
  k_work_init(&tx_done_work, tx_done_work_handler);
  k_work_init(&tx_prepare_work, tx_prepare_work_handler);
  printk("\n--- Initialisation du pont Radio 802.15.4 Nanostack ---\n");

  radio_iface = NULL;
#if defined(CONFIG_NET_L2_IEEE802154)
  radio_iface = net_if_get_first_by_type(&NET_L2_GET_NAME(IEEE802154));
#endif
  if (!radio_iface) {
    radio_iface = net_if_get_default();
  }

  if (!radio_iface) {
    printk("Erreur : Aucune interface reseau radio Zephyr trouvee.\n");
    return -1;
  }

  memset(&radio_driver, 0, sizeof(phy_device_driver_s));

  struct net_linkaddr *link_addr = net_if_get_link_addr(radio_iface);
  if (link_addr && link_addr->len == 8) {
    memcpy(radio_mac_addr, link_addr->addr, 8);
  } else {
    radio_mac_addr[0] = 0x02;
    radio_mac_addr[1] = 0x00;
    radio_mac_addr[2] = 0x00;
    radio_mac_addr[3] = 0x00;
    radio_mac_addr[4] = 0x00;
    radio_mac_addr[5] = 0x00;
    radio_mac_addr[6] = 0x00;
    radio_mac_addr[7] = 0x01;
  }

  printk("MAC Radio Zephyr (Natif) : %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\n",
         radio_mac_addr[0], radio_mac_addr[1], radio_mac_addr[2],
         radio_mac_addr[3], radio_mac_addr[4], radio_mac_addr[5],
         radio_mac_addr[6], radio_mac_addr[7]);

  radio_driver.PHY_MAC = radio_mac_addr;
#ifdef CONFIG_BRIDGE_WISUN
  radio_driver.link_type = PHY_LINK_15_4_SUBGHZ_TYPE;
#else
  radio_driver.link_type = PHY_LINK_15_4_2_4GHZ_TYPE;
#endif
  radio_driver.phy_MTU = RADIO_MTU_SIZE;
  radio_driver.phy_header_length = 2;
  radio_driver.phy_tail_length = 1; // FCS length
  radio_driver.phy_channel_pages = &radio_channel_page;

  radio_driver.tx = radio_tx;
  radio_driver.address_write = radio_address_write;
  radio_driver.state_control = radio_state_control;
  radio_driver.extension = radio_extension;

  radio_bridge_sock_tx = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
  if (radio_bridge_sock_tx < 0) {
    printk(
        "Erreur : Impossible de creer le socket AF_PACKET TX (errno %d).\n",
        errno);
    return -1;
  }

  memset(&sll, 0, sizeof(sll));
  sll.sll_family = AF_PACKET;
  sll.sll_protocol = htons(ETH_P_ALL);
  sll.sll_ifindex = net_if_get_by_iface(radio_iface);

  if (zsock_bind(radio_bridge_sock_tx, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
    printk("Erreur : Impossible de bind le socket TX.\n");
    zsock_close(radio_bridge_sock_tx);
    return -1;
  }

  radio_bridge_sock_rx = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
  if (radio_bridge_sock_rx < 0) {
    printk(
        "Erreur : Impossible de creer le socket AF_PACKET RX (errno %d).\n",
        errno);
    zsock_close(radio_bridge_sock_tx);
    return -1;
  }

  if (zsock_bind(radio_bridge_sock_rx, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
    printk("Erreur : Impossible de bind le socket RX.\n");
    zsock_close(radio_bridge_sock_tx);
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  // S'assurer que le canal L2 est configuré pour éviter que net_if_up n'échoue
  // avec -ENETDOWN
  struct ieee802154_context *l2_ctx = net_if_l2_data(radio_iface);
  if (l2_ctx && l2_ctx->channel == IEEE802154_NO_CHANNEL) {
#ifdef CONFIG_NET_CONFIG_IEEE802154_CHANNEL
    l2_ctx->channel = CONFIG_NET_CONFIG_IEEE802154_CHANNEL;
#else
    l2_ctx->channel = 0;
#endif
    printk("Pont Radio : Canal L2 force a %d pour net_if_up\n",
           l2_ctx->channel);
  }

  // S'assurer que le matériel Zephyr sous-jacent est allumé

  int ret = net_if_set_promisc(radio_iface);
  if (ret < 0) {
    printk("Attention : Impossible de passer la radio en mode promiscuous err "
           "= %d\n",
           ret);
  } else {
    printk("Wouhouu\n");
  }
  ret = net_if_up(radio_iface);
  if (ret < 0 && ret != -EALREADY) {
    printk("ATTENTION: NET IF UP FAILED with code %d\n", ret);
  }
  radio_phy_id = arm_net_phy_register(&radio_driver);
  if (radio_phy_id < 0) {
    printk("Erreur fatale Register Radio PHY: %d\n", radio_phy_id);
    zsock_close(radio_bridge_sock_tx);
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  printk("PHY Radio enregistre avec succes ! ID assigne = %d\n", radio_phy_id);

  struct mac_description_storage_size_s storage = {
      .device_decription_table_size = 10,
      .key_description_table_size = 4,
      .key_lookup_size = 1,
      .key_usage_size = 1};

  struct mac_api_s *mac_api = ns_sw_mac_create(radio_phy_id, &storage);
  if (mac_api == NULL) {
    printk("Error while creating mac api\n");
    zsock_close(radio_bridge_sock_tx);
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  if_id = arm_nwk_interface_lowpan_init(mac_api, "lowpan0");
  printk("Statut Lowpan Init : %d\n", if_id);

  if (if_id >= 0) {
#ifdef CONFIG_BRIDGE_WISUN
    radio_driver.state_control(PHY_INTERFACE_UP, 0);
#else
    radio_driver.state_control(PHY_INTERFACE_UP, 11);
#endif
  } else {
    printk(
        "=> ERREUR CRITIQUE: Impossible d'initialiser l'interface Lowpan.\n");
    zsock_close(radio_bridge_sock_tx);
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  return if_id;
}
