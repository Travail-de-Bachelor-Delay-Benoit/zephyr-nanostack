# zephyr-nanostack

Portage de la **Nanostack** (la pile réseau Wi-SUN / 6LoWPAN d'Arm, historiquement liée à Mbed OS) sous **Zephyr RTOS**, sous forme de module Zephyr externe.

Ce dépôt fait partie du Travail de Bachelor *« Portage de la pile de communication Nanostack (Wi-SUN) sur Zephyr RTOS »* (HEIG-VD, 2025-26, Benoît Delay).

## Fonctionnalités

- **Couche d'adaptation système** (`zephyr_port/`) : sections critiques, timer de la pile (slots de 50 µs), aléa et contextes AES, réimplémentés avec les primitives Zephyr.
- **Boucle d'événements** : la Nanostack tourne dans un thread Zephyr dédié (priorité 0, pile de 8 Ko). Ce thread dort en `K_FOREVER` tant qu'aucun événement n'arrive.
- **Trois ponts L2**, au choix via Kconfig, entre la Nanostack et les pilotes Zephyr :

| Pont | Fichier | Option Kconfig | État |
|---|---|---|---|
| Ethernet (`AF_PACKET`) | `bridge_l2.c` | *(par défaut)* | Validé : SLAAC, ping6 < 1 ms, serveur TCP |
| Radio 802.15.4 sub-GHz | `bridge_l2_radio.c` | `CONFIG_NANOSTACK_BRIDGE_RADIO` | TX/RX validés. Join Wi-SUN complet à valider (voir *Limitations*) |
| Radio direct | `bridge_l2_radio_direct.c` | `CONFIG_NANOSTACK_BRIDGE_RADIO_DIRECT` | Expérimental, non fonctionnel |

- **mbedTLS 3.6 privé** : la Nanostack n'est pas compatible avec mbedTLS 4.x, fourni par Zephyr. Le module compile donc sa propre instance de mbedTLS 3.6 (TLS 1.2, ECDHE-ECDSA-AES-128-CCM-8, X.509, NIST key wrap) pour l'authentification EAP-TLS Wi-SUN. La config se trouve dans `zephyr_port/mbedtls/`.

## Arborescence

```
zephyr-nanostack/
├── CMakeLists.txt        # Build du module (sources Nanostack + port + mbedTLS 3.6)
├── Kconfig               # CONFIG_NANOSTACK, choix du pont
├── zephyr/module.yml     # Déclaration du module Zephyr
├── src/                  # Sources Nanostack issues de mbed-os
│   ├── sal-stack-nanostack/
│   ├── sal-stack-nanostack-eventloop/
│   ├── nanostack-libservice/
│   ├── mbed-trace/  mbed-coap/  coap-service/
└── zephyr_port/
    ├── include/          # API publique du port (bridge_*.h, event_loop.h, certificats de test)
    ├── source/           # Port Zephyr : ponts L2, boucle d'événements, OSAL
    └── mbedtls/          # Configuration et source d'entropie de l'instance mbedTLS 3.6
```

## Prérequis

- Un workspace Zephyr (testé avec le Zephyr SDK 1.0.0).
- Le projet west `mbedtls-3.6` (`modules/crypto/mbedtls-3.6`), présent par défaut dans le manifeste Zephyr.

## Intégration dans une application

**Option 1 : via west**, en ajoutant le projet au manifeste :

```yaml
manifest:
  projects:
    - name: zephyr-nanostack
      url: https://github.com/Travail-de-Bachelor-Delay-Benoit/zephyr-nanostack.git
      revision: main
```

**Option 2 : module externe** dans le `CMakeLists.txt` de l'application :

```cmake
list(APPEND ZEPHYR_EXTRA_MODULES /chemin/vers/zephyr-nanostack)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
target_link_libraries(app PUBLIC zephyr_library_nanostack)
```

**`prj.conf` minimal** (pont Ethernet) :

```ini
CONFIG_NETWORKING=y
CONFIG_NET_NATIVE=y
CONFIG_NANOSTACK=y
CONFIG_NET_SOCKETS=y
CONFIG_NET_SOCKETS_PACKET=y
CONFIG_NET_PROMISCUOUS_MODE=y
CONFIG_NET_IPV6=n
CONFIG_NET_IPV4=n
```

Pour le pont radio, ajouter :

```ini
CONFIG_NANOSTACK_BRIDGE_RADIO=y
CONFIG_IEEE802154=y
CONFIG_NET_L2_IEEE802154=y
CONFIG_NET_CONFIG_IEEE802154_CHANNEL=0
```

Ne pas activer `CONFIG_MBEDTLS` de Zephyr : le module fournit son propre mbedTLS. Sur une carte sans TRNG activé dans le devicetree, ajouter `CONFIG_TEST_RANDOM_GENERATOR=y`.

**Squelette d'application :**

```c
#include "bridge_l2.h"          /* ou bridge_l2_radio.h */
#include "event_loop.h"
#include "eventOS_scheduler.h"
#include "nsdynmemLIB.h"

uint8_t ns_heap[65536] __aligned(8);

int main(void)
{
    ns_dyn_mem_init(ns_heap, sizeof(ns_heap), NULL, NULL);
    eventOS_scheduler_init();

    int8_t if_id = setup_nanostack_bridge();   /* setup_nanostack_bridge_radio() pour la radio */
    eventOS_event_handler_create(&app_tasklet_handler, 0);

    nanostack_event_loop_start();
    return 0;
}
```

Des exemples complets (Ethernet, routeur de bordure et nœud Wi-SUN) se trouvent dans le dépôt des applications de test.

## Pont radio : fonctionnement

- **Réception** : un thread dédié lit les trames brutes sur un socket `AF_PACKET` lié à l'interface 802.15.4 et les injecte dans la Nanostack (`phy_rx_cb`).
- **Émission** : un thread dédié respecte les paramètres CSMA-CA fournis par la Nanostack (`PHY_EXTENSION_SET_CSMA_PARAMETERS`) :
  1. il attend l'instant d'émission demandé ;
  2. il effectue un CCA si besoin ;
  3. il appelle directement `radio_api->tx()`, sans passer par la couche L2 de Zephyr, ce qui évite ses retransmissions et son attente d'ACK.
  
  La Nanostack gère elle-même les Enhanced-ACK Wi-SUN.
- **Taille des trames** : la MTU est fixée à 127 octets, la limite du pilote `ieee802154_cc13xx_cc26xx_subg`.
- **Débogage** : décommenter `BRIDGE_RADIO_DEBUG` dans `bridge_l2_radio.c` pour afficher chaque trame. L'affichage série est synchrone et peut faire manquer des ACK.

## Limitations connues

- **Canal unique** : le pilote Zephyr des TI CC13xx ne calcule que la fréquence du canal 0 (868.3 MHz) de la bande européenne. Les applications restreignent donc Wi-SUN à ce canal, et le saut de fréquence (FHSS) est désactivé. Le réseau n'est donc pas conforme à Wi-SUN FAN.
- **Débit** : le pilote TI émet en 2-GFSK à 200 kbps, alors que la Nanostack est configurée en mode 1a (50 kbps). Ça ne gêne pas la communication entre cartes identiques, mais les calculs de temps de la pile sont approximatifs.
- **Join Wi-SUN** : les corrections faites après la défense (mbedTLS 3.6, MTU, chemin d'émission) sont compilées mais n'ont pas encore été validées sur le matériel.
- **Sockets BSD** : l'intégration via le *socket offloading* de Zephyr n'est pas réalisée. Les applications utilisent l'API socket de la Nanostack.

## Licence

Code du port : MIT, voir `LICENSE`. Les sources Nanostack dans `src/` gardent leurs licences d'origine (Apache-2.0 / BSD-3-Clause).
