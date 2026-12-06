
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

// Une ligne par trame TX/RX (horodatee) + evenements rares (refus, remplacement)
#define BRIDGE_RADIO_DEBUG
// En plus : type de trame, dump hexa et requetes TX. Volumineux : peut saturer
// le buffer des logs differes (CONFIG_LOG_BUFFER_SIZE).
// #define BRIDGE_RADIO_VERBOSE

// PSDU max de la PHY SUN FSK (PHR a longueur sur 11 bits), FCS compris : la
// Nanostack limite le MPDU a phy_MTU - 2. Wi-SUN en a besoin (EAPOL, EAP-TLS
// depassent 127 octets) ; le pilote CC13xx sub-GHz a ete etendu en consequence
// (CC13XX_CC26XX_SUBG_MAX_PSDU).
#define RADIO_MTU_SIZE 2047

// Les net_buf du pool reseau font CONFIG_NET_BUF_DATA_SIZE (128) octets et le
// pilote n'emet que le premier fragment : un pool dedie garantit une trame
// contigue.
NET_BUF_POOL_DEFINE(bridge_tx_pool, 1, RADIO_MTU_SIZE, 0, NULL);

static phy_device_driver_s radio_driver;
static int8_t radio_phy_id = -1;
static struct net_if *radio_iface = NULL;
static int radio_bridge_sock_rx = -1;
static uint8_t radio_mac_addr[8];

static const struct device *radio_dev = NULL;
static struct ieee802154_radio_api *radio_api = NULL;

static uint32_t last_rx_timestamp = 0;

// Etat de l'emission (voir la section TX)
static uint8_t pending_tx_buf[RADIO_MTU_SIZE];
static uint16_t pending_tx_len;
static uint8_t pending_tx_handle;
static volatile bool tx_pending = false; // trame en attente d'emission
static volatile bool tx_on_air = false;  // emission physique en cours
static volatile uint32_t tx_backoff_time = 0;
static volatile bool tx_cca_enabled = true;
// Incremente a chaque radio_tx() : permet de detecter qu'une nouvelle trame a
// ete deposee pendant un rappel de la Nanostack (ex. CCA_PREPARE refuse puis
// mcps_pd_data_rebuild() qui reappelle radio_tx() dans le meme appel)
static volatile uint32_t tx_req_seq;

// ------------------------------------------
// Commandes radio differees
// ------------------------------------------
// La Nanostack appelle state_control() et extension(SET_CHANNEL) depuis ses
// sections critiques (platform_enter_critical() = irq_lock(), ex.
// mac_mlme_mac_radio_enable()). Les fonctions du pilote Zephyr bloquent
// (k_sem_take, RF_runCmd) : appelees ici, elles provoquaient un changement de
// contexte interruptions masquees (assert "Context switching while holding
// lock", et sans assert une corruption du noyau). On se contente donc de noter
// la demande ; le thread TX l'applique hors section critique.
#define RADIO_CTRL_NONE 0
#define RADIO_CTRL_START 1
#define RADIO_CTRL_STOP 2
static volatile uint8_t radio_ctrl_req = RADIO_CTRL_NONE;
static volatile bool radio_chan_req;
static volatile uint8_t radio_chan_val;
static uint8_t radio_chan_cur = 0xff; // canal applique (thread TX uniquement)

extern struct k_sem radio_tx_sem;

static void radio_ctrl_request(uint8_t ctrl, bool set_chan, uint8_t channel) {
  unsigned int key = irq_lock();
  if (set_chan) {
    radio_chan_val = channel;
    radio_chan_req = true;
  }
  if (ctrl != RADIO_CTRL_NONE) {
    radio_ctrl_req = ctrl;
  }
  irq_unlock(key);
  k_sem_give(&radio_tx_sem); // reveille le thread TX (ne bloque jamais)
}

// Appelee uniquement depuis le thread TX, hors verrou et hors section critique
static void radio_apply_ctrl(void) {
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
      printk("[Radio Bridge] set_channel(%u) a echoue: %d\n", channel, ret);
    } else {
      radio_chan_cur = channel;
    }
  }
  if (ctrl == RADIO_CTRL_START) {
    int ret = radio_api->start(radio_dev);
    if (ret != 0 && ret != -EALREADY) {
      printk("[Radio Bridge] start a echoue: %d\n", ret);
    }
  } else if (ctrl == RADIO_CTRL_STOP) {
    int ret = radio_api->stop(radio_dev);
    if (ret != 0 && ret != -EALREADY) {
      printk("[Radio Bridge] stop a echoue: %d\n", ret);
    }
  }
}

// Configurations des canaux
#ifdef CONFIG_BRIDGE_WISUN
// Regulaory Domain 0x3 operating class 2, operating mode = 1a
// Configuration Sub-GHz pour Wi-SUN (Europe 868 MHz, 50kbps)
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

  // Appele depuis une section critique de la Nanostack : ne jamais bloquer,
  // la demande est appliquee par le thread TX (voir radio_apply_ctrl()).
  // La radio a deja pu etre demarree par setup_nanostack_bridge_radio().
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
    // Differe : voir radio_apply_ctrl() (appel possible en section critique)
    if (data_ptr && radio_api && radio_api->set_channel) {
      radio_ctrl_request(RADIO_CTRL_NONE, true, *data_ptr);
      return 0;
    }
    return -1;

  case PHY_EXTENSION_SET_CSMA_PARAMETERS:
    if (data_ptr) {
      phy_csma_params_t *csma_params = (phy_csma_params_t *)data_ptr;
      if (csma_params->backoff_time == 0) {
        // backoff_time = 0 : annuler l'emission en attente
#ifdef BRIDGE_RADIO_DEBUG
        if (tx_pending) {
          printk("[TX Radio Bridge] emission annulee par la Nanostack\n");
        }
#endif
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
      *(uint32_t *)data_ptr = k_ticks_to_us_near32(k_uptime_ticks());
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
    break;
  }

  return 0;
}

#ifdef BRIDGE_RADIO_VERBOSE
// Un seul printk par dump : avec les logs differes, chaque printk occupe une
// entree du buffer (l'ancienne version en faisait un par octet).
static void print_hex(const char *prefix, const uint8_t *data, uint16_t len) {
  static const char hex[] = "0123456789abcdef";
  char line[3 * 48 + 1];
  uint16_t n = len > 48 ? 48 : len;
  for (uint16_t i = 0; i < n; i++) {
    line[3 * i] = hex[data[i] >> 4];
    line[3 * i + 1] = hex[data[i] & 0xf];
    line[3 * i + 2] = ' ';
  }
  line[3 * n] = '\0';
  printk("%s [%u octets]: %s\n", prefix, len, line);
}
#endif

// ==========================================
// EMISSION (TX)
// ==========================================
// La Nanostack pilote elle-meme le CSMA-CA et l'attente des ACK (Enhanced-ACK
// Wi-SUN) : elle fournit l'instant d'emission via
// PHY_EXTENSION_SET_CSMA_PARAMETERS et attend PHY_LINK_TX_SUCCESS des que la
// trame est partie. On appelle donc directement radio_api->tx() depuis un
// thread dedie, sans passer par la couche L2 de Zephyr qui ajouterait sa
// propre attente d'ACK (3 octets uniquement) et ses retransmissions.

K_SEM_DEFINE(radio_tx_sem, 0, 1);

static uint32_t radio_timestamp_us(void) {
  return k_ticks_to_us_near32(k_uptime_ticks());
}

static void radio_tx_done(uint8_t handle, phy_link_tx_status_e status) {
  if (radio_driver.phy_tx_done_cb) {
    radio_driver.phy_tx_done_cb(radio_phy_id, handle, status, 1, 0);
  }
}

static int radio_tx_raw(const uint8_t *data, uint16_t len) {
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

static void radio_tx_thread(void *p1, void *p2, void *p3) {
  (void)p1;
  (void)p2;
  (void)p3;
  static uint8_t tx_buf[RADIO_MTU_SIZE];

  while (1) {
    k_sem_take(&radio_tx_sem, K_FOREVER);

    // Commandes radio differees (start/stop/canal), hors section critique
    radio_apply_ctrl();

    // Attendre l'instant d'emission demande par le CSMA-CA de la Nanostack
    while (tx_pending) {
      int32_t wait_us = (int32_t)(tx_backoff_time - radio_timestamp_us());
      if (!tx_backoff_time || wait_us <= 0) {
        break;
      }
      if (wait_us > 100000) {
        wait_us = 100000;
      }
      k_sleep(K_USEC(wait_us));
      radio_apply_ctrl();
    }

    nanostack_lock();
    if (!tx_pending) { // annulee entre-temps (backoff_time = 0)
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
      // La Nanostack a depose une nouvelle trame pendant le rappel : elle
      // remplace celle-ci (radio_tx() a deja signale le semaphore). Ne surtout
      // pas effacer tx_pending, sinon la MAC attend une fin d'emission qui ne
      // viendra jamais et plus rien n'est emis.
      nanostack_unlock();
#ifdef BRIDGE_RADIO_DEBUG
      printk("[TX Radio Bridge] trame remplacee pendant CCA_PREPARE "
             "(status %d, handle %u)\n", status, handle);
#endif
      continue;
    }

    if (status == PHY_RESTART_CSMA) {
      // Nouveau backoff_time fourni via SET_CSMA_PARAMETERS
      nanostack_unlock();
      k_sem_give(&radio_tx_sem);
      continue;
    }
    if (status != PHY_TX_ALLOWED) {
      tx_pending = false;
      nanostack_unlock();
#ifdef BRIDGE_RADIO_DEBUG
      printk("[TX Radio Bridge] CCA_PREPARE refuse (status %d, handle %u)\n",
             status, handle);
#endif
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
      printk("[TX Radio Bridge] Erreur radio tx: %d\n", ret);
      radio_tx_done(handle, PHY_LINK_TX_FAIL);
    }
    nanostack_unlock();

#ifdef BRIDGE_RADIO_DEBUG
    // Uptime en ms : avec les logs differes, l'heure d'affichage ne reflete
    // plus l'instant de l'evenement
    printk("[TX Radio Bridge] %u octets, status %d @%u ms\n", len, ret,
           k_uptime_get_32());
#endif
#ifdef BRIDGE_RADIO_VERBOSE
    print_hex("  [TX Dump]", tx_buf, len);
#endif
  }
}

K_THREAD_DEFINE(radio_tx_tid, 2048, radio_tx_thread, NULL, NULL, NULL,
                K_PRIO_COOP(2), 0, 0);

static int8_t radio_tx(uint8_t *data_ptr, uint16_t data_len, uint8_t tx_handle,
                       data_protocol_e protocol) {
  (void)protocol;
  // Une trame deja sur l'antenne ne peut pas etre remplacee ; une trame
  // simplement en attente de son backoff l'est (ex. Enhanced-ACK prioritaire).
  if (tx_on_air || data_ptr == NULL || data_len == 0) {
#ifdef BRIDGE_RADIO_DEBUG
    printk("[TX Radio Bridge] radio_tx refuse (on_air %d, len %u)\n",
           tx_on_air, data_len);
#endif
    return -1;
  }
  if (data_len > sizeof(pending_tx_buf)) {
    printk("radio_tx: Packet too long: %u\n", data_len);
    return -1;
  }

  memcpy(pending_tx_buf, data_ptr, data_len);
  pending_tx_len = data_len;
  pending_tx_handle = tx_handle;
  tx_pending = true;
  tx_req_seq++;
#ifdef BRIDGE_RADIO_VERBOSE
  // Pas de trace pour les ACK : un printk synchrone retarderait leur emission
  if ((data_ptr[0] & 0x7) != 2) {
    printk("[TX Radio Bridge] requete %u octets, handle %u, dst-mode %u\n",
           data_len, tx_handle, (data_ptr[1] >> 2) & 0x3);
  }
#endif
  k_sem_give(&radio_tx_sem);
  return 0;
}

#ifdef BRIDGE_RADIO_VERBOSE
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
#endif /* BRIDGE_RADIO_VERBOSE */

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

    // Horodatage au plus tot : la Nanostack s'en sert pour planifier l'ACK
    last_rx_timestamp = k_ticks_to_us_near32(k_uptime_ticks());

#ifdef BRIDGE_RADIO_DEBUG
    printk("[RX Radio Bridge] Received packet of %d bytes @%u ms\n", len,
           last_rx_timestamp / 1000);
#endif
#ifdef BRIDGE_RADIO_VERBOSE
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
    print_hex("  [RX Dump]", rx_buf, len);
#endif

    // Transmettre la trame brute directement à Nanostack
    if (radio_driver.phy_rx_cb && radio_phy_id >= 0) {
      nanostack_lock();
      radio_driver.phy_rx_cb(rx_buf, len, 255, -50, radio_phy_id);
      nanostack_unlock();
    }
  }
}

K_THREAD_DEFINE(radio_rx_tid, 2048, radio_rx_thread, NULL, NULL, NULL,
                K_PRIO_COOP(3), 0, 0);

int8_t setup_nanostack_bridge_radio(void) {
  struct sockaddr_ll sll;
  int8_t if_id;
  net_init_core();
#ifdef CONFIG_BRIDGE_WISUN
  bridge_fhss_timer_init();
#endif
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
  radio_driver.phy_header_length = 0;
  radio_driver.phy_tail_length = 2; // FCS length (2 bytes)
  radio_driver.phy_channel_pages = &radio_channel_page;

  radio_driver.tx = radio_tx;
  radio_driver.address_write = radio_address_write;
  radio_driver.state_control = radio_state_control;
  radio_driver.extension = radio_extension;

  // Reception via socket AF_PACKET ; l'emission appelle directement le pilote
  memset(&sll, 0, sizeof(sll));
  sll.sll_family = AF_PACKET;
  sll.sll_protocol = htons(ETH_P_ALL);
  sll.sll_ifindex = net_if_get_by_iface(radio_iface);

  radio_bridge_sock_rx = zsock_socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
  if (radio_bridge_sock_rx < 0) {
    printk(
        "Erreur : Impossible de creer le socket AF_PACKET RX (errno %d).\n",
        errno);
    return -1;
  }

  if (zsock_bind(radio_bridge_sock_rx, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
    printk("Erreur : Impossible de bind le socket RX.\n");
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
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  printk("PHY Radio enregistre avec succes ! ID assigne = %d\n", radio_phy_id);

  struct mac_description_storage_size_s storage = {
      /* Wi-SUN reserves WS_RPL_CANDIDATE_PARENT_COUNT (3) +
       * WS_SMALL_TEMPORARY_NEIGHBOUR_ENTRIES (7) entries for temporary
       * neighbours: max children = size - 10. With 10 the border router
       * refused every ARO ("Child registration not allowed 0/0"). */
      .device_decription_table_size = 16,
      .key_description_table_size = 4,
      .key_lookup_size = 1,
      .key_usage_size = 1};

  struct mac_api_s *mac_api = ns_sw_mac_create(radio_phy_id, &storage);
  if (mac_api == NULL) {
    printk("Error while creating mac api\n");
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
    zsock_close(radio_bridge_sock_rx);
    return -1;
  }

  return if_id;
}
