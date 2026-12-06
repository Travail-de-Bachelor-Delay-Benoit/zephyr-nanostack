# zephyr-nanostack

Portage de la **Nanostack** (la pile réseau Wi-SUN / 6LoWPAN d'Arm, historiquement liée à Mbed OS) sous **Zephyr RTOS**, sous forme de module Zephyr externe.

Ce dépôt fait partie du Travail de Bachelor *« Portage de la pile de communication Nanostack (Wi-SUN) sur Zephyr RTOS »* (HEIG-VD, 2025-26, Benoît Delay).

## État

| Pont | Matériel | Résultat |
|---|---|---|
| Ethernet | STM32F769I-DISCO | ✅ SLAAC, ping6 < 1 ms, serveur TCP |
| Radio Wi-SUN | 2 × LP-CC1352P7-4 (routeur de bordure + nœud) | ✅ Join Wi-SUN complet (EAP-TLS, 4-way handshake, RPL, enregistrement d'adresse), UDP dans les deux sens : 32 messages sur 32, aller-retour moyen de 41 ms. Validé le 06.12.2026, avec les modifications de Zephyr décrites [plus bas](#modifications-nécessaires-dans-zephyr). |

Testé avec Zephyr `ccfd5efa09f` (28.03.2026) et le Zephyr SDK 1.0.0.

## Fonctionnalités

- **Couche d'adaptation système** (`zephyr_port/source/zephyr_port.c`) : sections critiques, timer de la pile (slots de 50 µs), nombres aléatoires et contextes AES, réimplémentés avec les primitives Zephyr.
- **Boucle d'événements** (`event_loop.c`) : la Nanostack tourne dans un thread Zephyr dédié (priorité 0, pile de 8 Ko), qui dort tant qu'aucun événement n'arrive. Un mutex (`nanostack_lock()`) sérialise tous les appels à la pile.
- **Ponts L2** entre la Nanostack et les pilotes Zephyr, au choix via Kconfig :

| Pont | Fichier | Option Kconfig | État |
|---|---|---|---|
| Ethernet (`AF_PACKET`) | `bridge_l2.c` | `CONFIG_NANOSTACK_BRIDGE_ETHERNET` *(par défaut)* | Fonctionnel |
| Radio IEEE 802.15.4 | `bridge_l2_radio.c` | `CONFIG_NANOSTACK_BRIDGE_RADIO` | Fonctionnel (Wi-SUN) |

  Avec le pont radio, `CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN` (activée par défaut) déclare une PHY sub-GHz SUN FSK et fournit le timer FHSS dont Wi-SUN a besoin. Désactivée, le pont déclare une PHY 2,4 GHz pour du 6LoWPAN simple (non testé).
- **mbedTLS 3.6 privé** : la Nanostack n'est pas compatible avec mbedTLS 4.x, fourni par Zephyr. Le module compile donc sa propre instance de mbedTLS 3.6 (TLS 1.2, ECDHE-ECDSA-AES-128-CCM-8, X.509, NIST key wrap) pour l'authentification EAP-TLS de Wi-SUN. La configuration se trouve dans `zephyr_port/mbedtls/`.

## Arborescence

```
zephyr-nanostack/
├── CMakeLists.txt        # Build du module (sources Nanostack + port + mbedTLS 3.6)
├── Kconfig               # CONFIG_NANOSTACK, choix du pont
├── .clang-format         # Style de code (celui de Zephyr)
├── zephyr/module.yml     # Déclaration du module Zephyr
├── src/                  # Sources de la Nanostack issues de mbed-os (code tiers)
│   ├── sal-stack-nanostack/
│   ├── sal-stack-nanostack-eventloop/
│   ├── nanostack-libservice/
│   └── mbed-trace/  mbed-coap/  coap-service/
└── zephyr_port/
    ├── include/          # API publique du port (bridge_*.h, event_loop.h, certificats de test)
    ├── source/           # Port Zephyr : ponts L2, boucle d'événements, couche système, traces
    └── mbedtls/          # Configuration et source d'entropie de l'instance mbedTLS 3.6
```

## Prérequis

- Un workspace Zephyr, avec le Zephyr SDK.
- Le projet west `mbedtls-3.6` (`modules/crypto/mbedtls-3.6`), présent dans le manifeste de Zephyr testé.
- Pour la radio Wi-SUN sur TI CC13xx : les [modifications de Zephyr](#modifications-nécessaires-dans-zephyr) ci-dessous.

## Intégration dans une application

**Option 1 : via west**, en ajoutant le projet au manifeste :

```yaml
manifest:
  projects:
    - name: zephyr-nanostack
      url: https://github.com/Travail-de-Bachelor-Delay-Benoit/zephyr-nanostack.git
      revision: main
```

**Option 2 : module externe**, dans le `CMakeLists.txt` de l'application :

```cmake
list(APPEND ZEPHYR_EXTRA_MODULES /chemin/vers/zephyr-nanostack)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
```

Dans les deux cas, lier la bibliothèque à l'application :

```cmake
target_link_libraries(app PUBLIC zephyr_library_nanostack)
```

### Configuration avec le pont Ethernet

```ini
CONFIG_NETWORKING=y
CONFIG_NET_NATIVE=y
CONFIG_NANOSTACK=y
CONFIG_NET_L2_ETHERNET=y
CONFIG_NET_SOCKETS=y
CONFIG_NET_SOCKETS_PACKET=y
CONFIG_NET_PROMISCUOUS_MODE=y
# La pile IP est celle de la Nanostack, pas celle de Zephyr
CONFIG_NET_IPV6=n
CONFIG_NET_IPV4=n
```

Sur une carte sans TRNG activé dans le devicetree, ajouter `CONFIG_TEST_RANDOM_GENERATOR=y`. **Ce générateur n'est pas sûr** : il ne doit servir qu'aux tests.

### Configuration avec le pont radio (Wi-SUN)

Configuration validée sur LP-CC1352P7-4 :

```ini
CONFIG_NETWORKING=y
CONFIG_NET_NATIVE=y
CONFIG_NANOSTACK=y
CONFIG_NANOSTACK_BRIDGE_RADIO=y
CONFIG_IEEE802154=y
CONFIG_NET_L2_IEEE802154=y
CONFIG_NET_CONFIG_SETTINGS=y
CONFIG_NET_CONFIG_IEEE802154_CHANNEL=0
CONFIG_NET_SOCKETS=y
CONFIG_NET_SOCKETS_PACKET=y
CONFIG_NET_PROMISCUOUS_MODE=y
CONFIG_NET_IPV6=n
CONFIG_NET_IPV4=n

# Puissance d'émission (dBm)
CONFIG_NET_L2_IEEE802154_RADIO_DFLT_TX_POWER=10
CONFIG_NET_CONFIG_IEEE802154_RADIO_TX_POWER=10

# Trames Wi-SUN jusqu'à 2047 octets : une trame occupe jusqu'à 16 buffers de 128 octets
CONFIG_NET_BUF_RX_COUNT=48
CONFIG_NET_PKT_RX_COUNT=8

# Indispensable : un printk synchrone (~7 ms par ligne à 115200 bauds) fait
# manquer la fenêtre d'ACK Wi-SUN (~21 ms)
CONFIG_LOG=y
CONFIG_LOG_MODE_DEFERRED=y
CONFIG_LOG_PRINTK=y
CONFIG_LOG_BUFFER_SIZE=8192

# Indispensable : la Nanostack tire des nombres aléatoires dans ses sections
# critiques. Avec ce PRNG, seul le premier appel lit le TRNG (bloquant) : le
# port le fait au démarrage.
CONFIG_XOSHIRO_RANDOM_GENERATOR=y
```

Le pont utilise la radio désignée par le nœud *chosen* `zephyr,ieee802154`. Sur les CC1352, il faut sélectionner la radio sub-GHz dans un overlay :

```dts
/ {
	chosen {
		zephyr,ieee802154 = &ieee802154g;
	};
};

&ieee802154 {
	status = "disabled";
};

&ieee802154g {
	status = "okay";
};
```

Ne pas activer `CONFIG_MBEDTLS` de Zephyr : le module fournit son propre mbedTLS.

### Squelette d'application

```c
#include "bridge_l2_radio.h"    /* ou bridge_l2.h pour Ethernet */
#include "event_loop.h"
#include "nsdynmemLIB.h"
#include "zephyr_port.h"

uint8_t ns_heap[65536] __aligned(8);

static void app_tasklet_handler(arm_event_s *event)
{
	/* Événements de l'application (init, timers, état de l'interface) */
}

int main(void)
{
	nanostack_trace_init(); /* Nanostack traces -> Zephyr log */
	ns_dyn_mem_init(ns_heap, sizeof(ns_heap), NULL, NULL);
	eventOS_scheduler_init();

	int8_t if_id = setup_nanostack_bridge_radio(); /* setup_nanostack_bridge() pour Ethernet */
	if (if_id < 0) {
		return if_id; /* cause déjà loguée */
	}
	eventOS_event_handler_create(&app_tasklet_handler, 0);

	nanostack_event_loop_start();
	return 0;
}
```

Pour Wi-SUN, passer `bridge_l2_radio_fhss_timer_get()` à `ws_management_node_init()`. Des exemples complets (Ethernet, routeur de bordure et nœud Wi-SUN) se trouvent dans le dépôt des applications de test.

`zephyr_port/include/wisun_certificates.h` contient des **certificats de test publics** (Pelion). Ils ne doivent jamais être utilisés en production.

## Modifications nécessaires dans Zephyr

Pour la radio Wi-SUN sur TI CC13xx, Zephyr doit être modifié. Ces corrections ne sont pas encore dans Zephyr (contributions prévues) :

| Fichier | Modification | Sans elle |
|---|---|---|
| `boards/ti/common/board_antenna.c` | Ne plus reconfigurer en GPIO la ligne du commutateur d'antenne SKY13317 après l'avoir confiée au cœur radio | Aucun chemin vers l'antenne : rien n'est reçu |
| `drivers/ieee802154/ieee802154_cc13xx_cc26xx_subg.c/.h` | Trames SUN FSK jusqu'à 2047 octets (longueur des entrées RX sur 2 octets, PHR avec longueur sur 11 bits, buffers) | Le join bloque à l'authentification (EAPOL et EAP-TLS dépassent 127 octets) |
| même pilote, `drv_rx_done()` | Rendre l'entrée de réception au cœur radio quand l'allocation du paquet échoue | La radio finit par ne plus rien recevoir |
| `subsys/net/l2/ieee802154/ieee802154.c` | Rejeter (`NET_DROP`) les paquets fragmentés au lieu d'asserter | Arrêt sur assertion, seulement avec `CONFIG_ASSERT=y` |

## Pont radio : fonctionnement

- **Réception** : un thread lit les trames brutes sur un socket `AF_PACKET` lié à l'interface 802.15.4 et les passe à la Nanostack (`phy_rx_cb`).
- **Émission** : la Nanostack gère elle-même le CSMA-CA et les Enhanced-ACK Wi-SUN. Un thread :
  1. attend l'instant d'émission demandé (`PHY_EXTENSION_SET_CSMA_PARAMETERS`) ;
  2. effectue un CCA si besoin ;
  3. appelle directement `radio_api->tx()`, sans passer par la L2 de Zephyr, qui ajouterait ses propres retransmissions et son attente d'ACK.
- **Commandes radio différées** : la Nanostack démarre la radio et change de canal depuis ses sections critiques, alors que le pilote Zephyr bloque. Le pont note la demande, et le thread d'émission l'applique hors section critique.
- **Taille des trames** : MTU de 2047 octets (PHY SUN FSK).

## Logs et erreurs

Le port utilise le [système de logs de Zephyr](https://docs.zephyrproject.org/latest/services/logging/index.html) : horodatage, niveaux, filtrage à la compilation, et sortie sur n'importe quel backend (UART, RTT…).

| Module de log | Contenu |
|---|---|
| `nanostack` | Traces internes de la pile (`tr_error`, `tr_warn`, `tr_info`, `tr_debug`), une fois `nanostack_trace_init()` appelée |
| `nanostack_bridge_radio` | Pont radio : erreurs du pilote, et en debug une ligne par trame émise ou reçue |
| `nanostack_bridge_eth` | Pont Ethernet |

- **Niveau** : `CONFIG_NANOSTACK_LOG_LEVEL_{OFF,ERR,WRN,INF,DBG}`, par défaut celui de `CONFIG_LOG_DEFAULT_LEVEL` (INF). Il règle aussi le niveau des traces de la Nanostack : les traces plus basses ne sont même pas formatées.
- **Dump des trames radio** : `CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP=y` avec le niveau DBG affiche l'en-tête décodé et le contenu hexadécimal de chaque trame. C'est très verbeux : augmenter `CONFIG_LOG_BUFFER_SIZE`.
- **Mode différé obligatoire** pour la radio (`CONFIG_LOG_MODE_DEFERRED=y`) : l'affichage se fait dans un thread de basse priorité, et un log ne retarde donc pas les ACK.
- **Codes de retour** : `setup_nanostack_bridge()` et `setup_nanostack_bridge_radio()` renvoient l'identifiant de l'interface (≥ 0), ou un code errno négatif (`-ENODEV`, `-EIO`…). La cause est déjà dans les logs.

Pour l'application, dans `main()`, avant `ns_dyn_mem_init()` :

```c
#include "zephyr_port.h"

nanostack_trace_init();
```

## Limitations connues

- **Fréquence** : le pilote Zephyr des TI CC13xx ne calcule que la fréquence du canal 0. Les applications restreignent donc Wi-SUN à ce canal : **pas de saut de fréquence (FHSS), le réseau n'est pas conforme à Wi-SUN FAN**.
- **LP-CC1352P7-4** : le port sub-GHz de cette carte est adapté pour **433 MHz**, pas pour 868 MHz. La validation a été faite avec une modification locale du pilote qui place le canal 0 à 433,92 MHz. Ce n'est pas une configuration Wi-SUN. Pour 868 MHz, il faut une LP-CC1352P7-1.
- **Débit** : le pilote TI émet en 2-GFSK à 200 kbit/s, alors que la Nanostack est configurée en mode 1a (50 kbit/s). Ça ne gêne pas la communication entre cartes identiques, mais les calculs de temps de la pile sont approximatifs. Le FCS fait 2 octets au lieu des 4 prévus par Wi-SUN.
- **RSSI fixe** : le socket `AF_PACKET` ne transporte pas le RSSI mesuré. Le pont annonce toujours -50 dBm, donc la sélection du parent voit toujours un lien parfait.
- **Taille du réseau** : la table des voisins MAC a 16 entrées, dont 10 réservées par Wi-SUN aux voisins temporaires. Un routeur accepte donc au plus **6 enfants**.
- **Persistance** : aucun système de fichiers n'est utilisé. Les fonctions fichier sont des stubs, donc rien n'est conservé après un redémarrage.
- **Sockets BSD** : l'intégration via le *socket offloading* de Zephyr n'est pas réalisée. Les applications utilisent l'API socket de la Nanostack.

## Contribuer

Le code du port (`zephyr_port/`) suit le style de Zephyr. Avant de commiter :

```sh
clang-format -i zephyr_port/source/*.c \
    zephyr_port/include/{bridge_l2,bridge_l2_radio,event_loop,glue,zephyr_port}.h \
    zephyr_port/mbedtls/*
```

Ne pas reformater le code tiers : les sources de `src/` et les certificats `wisun_certificates.h`.

## Licence

Code du port : MIT, voir `LICENSE`. Les sources de la Nanostack dans `src/` gardent leurs licences d'origine (Apache-2.0 / BSD-3-Clause).
