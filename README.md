# zephyr-nanostack

Port of the **Nanostack** (Arm's Wi-SUN / 6LoWPAN network stack, formerly part of Mbed OS) to **Zephyr RTOS**, as an external Zephyr module.

This repository is part of the bachelor thesis *"Porting the Nanostack (Wi-SUN) communication stack to Zephyr RTOS"* (HEIG-VD, 2025-26, Benoît Delay).

**Getting started**: [zephyr-nanostack-sample](https://github.com/Karilla/zephyr-nanostack-sample) is a ready-to-clone Wi-SUN application (border router + node) built on this module.

## Status

| Bridge | Hardware | Result |
|---|---|---|
| Ethernet | STM32F769I-DISCO | ✅ SLAAC, ping6 < 1 ms, TCP server |
| Wi-SUN radio | 2 × LP-CC1352P7-4 (border router + node) | ✅ Full Wi-SUN join (EAP-TLS, 4-way handshake, RPL, address registration), UDP both ways: 32/32 datagrams, 41 ms average round trip. Validated on 2026-12-06, with the Zephyr changes listed [below](#required-zephyr-changes). |

Tested with Zephyr `ccfd5efa09f` (2026-03-28) and Zephyr SDK 1.0.0.

## Features

- **OS abstraction layer** (`zephyr_port/source/zephyr_port.c`): critical sections, stack timer (50 µs slots), random numbers and AES contexts, implemented with Zephyr primitives.
- **Event loop** (`event_loop.c`): the Nanostack runs in a dedicated Zephyr thread (priority 0, 8 KiB stack) that sleeps until an event arrives. A mutex (`nanostack_lock()`) serializes every call into the stack.
- **L2 bridges** between the Nanostack and the Zephyr drivers, selected with Kconfig:

| Bridge | File | Kconfig option | Status |
|---|---|---|---|
| Ethernet (`AF_PACKET`) | `bridge_l2.c` | `CONFIG_NANOSTACK_BRIDGE_ETHERNET` *(default)* | Working |
| IEEE 802.15.4 radio | `bridge_l2_radio.c` | `CONFIG_NANOSTACK_BRIDGE_RADIO` | Working (Wi-SUN) |

  With the radio bridge, `CONFIG_NANOSTACK_BRIDGE_RADIO_WISUN` (enabled by default) declares a sub-GHz SUN FSK PHY and provides the FHSS timer that Wi-SUN needs. When disabled, the bridge declares a 2.4 GHz PHY for plain 6LoWPAN (untested).
- **Private mbedTLS 3.6**: the Nanostack is not compatible with the mbedTLS 4.x shipped with Zephyr, so the module builds its own mbedTLS 3.6 instance (TLS 1.2, ECDHE-ECDSA-AES-128-CCM-8, X.509, NIST key wrap) for the Wi-SUN EAP-TLS authentication. Its configuration is in `zephyr_port/mbedtls/`.
- **Zephyr logging**: the Nanostack traces and the port messages go through the Zephyr logging subsystem.

## Layout

```
zephyr-nanostack/
├── CMakeLists.txt        # Module build (Nanostack sources + port + mbedTLS 3.6)
├── Kconfig               # CONFIG_NANOSTACK, bridge selection, log level
├── .clang-format         # Coding style (Zephyr's)
├── zephyr/module.yml     # Zephyr module declaration
├── src/                  # Nanostack sources from mbed-os (third-party code)
│   ├── sal-stack-nanostack/
│   ├── sal-stack-nanostack-eventloop/
│   ├── nanostack-libservice/
│   └── mbed-trace/  mbed-coap/  coap-service/
└── zephyr_port/
    ├── include/          # Public API of the port (bridge_*.h, event_loop.h, test certificates)
    ├── source/           # Zephyr port: L2 bridges, event loop, OS layer, traces
    └── mbedtls/          # Configuration and entropy source of the mbedTLS 3.6 instance
```

## Requirements

- A Zephyr workspace and the Zephyr SDK.
- The `mbedtls-3.6` west project (`modules/crypto/mbedtls-3.6`), which is part of the tested Zephyr manifest.
- For the Wi-SUN radio on TI CC13xx: the [Zephyr changes](#required-zephyr-changes) below.

## Using the module in an application

**Option 1: with west**, by adding the project to your manifest:

```yaml
manifest:
  projects:
    - name: zephyr-nanostack
      url: https://github.com/Karilla/zephyr-nanostack.git
      revision: main
      path: modules/lib/zephyr-nanostack
```

**Option 2: as an extra module**, without changing the manifest:

```sh
west build ... -- -DEXTRA_ZEPHYR_MODULES=/path/to/zephyr-nanostack
```

In both cases, link the library to the application in its `CMakeLists.txt`:

```cmake
target_link_libraries(app PRIVATE zephyr_library_nanostack)
```

### Configuration with the Ethernet bridge

```ini
CONFIG_NETWORKING=y
CONFIG_NET_NATIVE=y
CONFIG_NANOSTACK=y
CONFIG_NET_L2_ETHERNET=y
CONFIG_NET_SOCKETS=y
CONFIG_NET_SOCKETS_PACKET=y
CONFIG_NET_PROMISCUOUS_MODE=y
# The IP stack is the Nanostack one, not Zephyr's
CONFIG_NET_IPV6=n
CONFIG_NET_IPV4=n
```

On a board without a TRNG enabled in its devicetree, add `CONFIG_TEST_RANDOM_GENERATOR=y`. **This generator is not secure**: use it for testing only.

### Configuration with the radio bridge (Wi-SUN)

Configuration validated on LP-CC1352P7-4:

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

# Output power (dBm)
CONFIG_NET_L2_IEEE802154_RADIO_DFLT_TX_POWER=10
CONFIG_NET_CONFIG_IEEE802154_RADIO_TX_POWER=10

# Wi-SUN frames are up to 2047 bytes: one frame takes up to 16 buffers of 128 bytes
CONFIG_NET_BUF_RX_COUNT=48
CONFIG_NET_PKT_RX_COUNT=8

# Required: a synchronous printk (~7 ms per line at 115200 baud) misses the
# Wi-SUN ACK window (~21 ms)
CONFIG_LOG=y
CONFIG_LOG_MODE_DEFERRED=y
CONFIG_LOG_PRINTK=y
CONFIG_LOG_BUFFER_SIZE=8192

# Required: the Nanostack draws random numbers in its critical sections.
# With this PRNG only the first call reads the (blocking) TRNG, and the port
# does it at boot.
CONFIG_XOSHIRO_RANDOM_GENERATOR=y
```

The bridge uses the radio selected by the `zephyr,ieee802154` chosen node. On CC1352 SoCs, select the sub-GHz radio in an overlay:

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

Do not enable Zephyr's `CONFIG_MBEDTLS`: the module provides its own mbedTLS.

### Application skeleton

```c
#include "bridge_l2_radio.h"    /* or bridge_l2.h for Ethernet */
#include "event_loop.h"
#include "nsdynmemLIB.h"
#include "zephyr_port.h"

static uint8_t ns_heap[65536] __aligned(8);

static void app_tasklet_handler(arm_event_s *event)
{
	/* Application events (init, timers, interface status) */
}

int main(void)
{
	nanostack_trace_init(); /* Nanostack traces -> Zephyr log */
	ns_dyn_mem_init(ns_heap, sizeof(ns_heap), NULL, NULL);
	eventOS_scheduler_init();

	int8_t if_id = setup_nanostack_bridge_radio(); /* setup_nanostack_bridge() for Ethernet */
	if (if_id < 0) {
		return if_id; /* cause already logged */
	}
	eventOS_event_handler_create(&app_tasklet_handler, 0);

	nanostack_event_loop_start();
	return 0;
}
```

For Wi-SUN, pass `bridge_l2_radio_fhss_timer_get()` to `ws_management_node_init()`. Complete applications:
- [zephyr-nanostack-sample](https://github.com/Karilla/zephyr-nanostack-sample): Wi-SUN border router and node, the recommended starting point;
- [zephyr-first-step](https://github.com/Travail-de-Bachelor-Delay-Benoit/zephyr-first-step): the thesis test applications, Ethernet included (archived thesis snapshot).

`zephyr_port/include/wisun_certificates.h` contains **public test certificates** (Pelion). Never use them in production.

## Required Zephyr changes

The Wi-SUN radio on TI CC13xx needs changes in Zephyr. They are not upstream yet (contributions planned). They are available as patches in [zephyr-nanostack-sample](https://github.com/Karilla/zephyr-nanostack-sample/tree/main/patches/zephyr):

| File | Change | Without it |
|---|---|---|
| `boards/ti/common/board_antenna.c` | Stop reconfiguring the SKY13317 antenna switch line as a GPIO after handing it over to the RF core | No path to the antenna: nothing is received |
| `drivers/ieee802154/ieee802154_cc13xx_cc26xx_subg.c/.h` | SUN FSK frames up to 2047 bytes (2-byte RX entry length, 11-bit PHR length, buffers) | The join stops at the authentication (EAPOL and EAP-TLS frames exceed 127 bytes) |
| same driver, `drv_rx_done()` | Give the RX entry back to the RF core when the packet allocation fails | The radio eventually stops receiving |
| `subsys/net/l2/ieee802154/ieee802154.c` | Drop (`NET_DROP`) fragmented packets instead of asserting | Assertion failure, with `CONFIG_ASSERT=y` only |

## How the radio bridge works

- **Reception**: a thread reads raw frames from an `AF_PACKET` socket bound to the 802.15.4 interface and passes them to the Nanostack (`phy_rx_cb`).
- **Transmission**: the Nanostack runs CSMA-CA and the Wi-SUN Enhanced-ACKs itself. A thread:
  1. waits until the requested transmission time (`PHY_EXTENSION_SET_CSMA_PARAMETERS`);
  2. runs a CCA if needed;
  3. calls `radio_api->tx()` directly, bypassing the Zephyr L2, which would add its own retransmissions and ACK wait.
- **Deferred radio commands**: the Nanostack starts the radio and changes the channel from its critical sections, while the Zephyr driver blocks. The bridge records the request and the TX thread applies it outside the critical section.
- **Frame size**: 2047-byte MTU (SUN FSK PHY).

## Logging and errors

The port uses the [Zephyr logging subsystem](https://docs.zephyrproject.org/latest/services/logging/index.html): timestamps, levels, compile-time filtering, and output on any backend (UART, RTT…).

| Log module | Content |
|---|---|
| `nanostack` | Internal stack traces (`tr_error`, `tr_warn`, `tr_info`, `tr_debug`), once `nanostack_trace_init()` is called |
| `nanostack_bridge_radio` | Radio bridge: driver errors, and one line per TX/RX frame at debug level |
| `nanostack_bridge_eth` | Ethernet bridge |

- **Level**: `CONFIG_NANOSTACK_LOG_LEVEL_{OFF,ERR,WRN,INF,DBG}`, `CONFIG_LOG_DEFAULT_LEVEL` (INF) by default. It also sets the level of the Nanostack traces: lower traces are not even formatted.
- **Radio frame dump**: `CONFIG_NANOSTACK_BRIDGE_RADIO_FRAME_DUMP=y` with the DBG level logs the decoded header and a hex dump of every frame. Very verbose: increase `CONFIG_LOG_BUFFER_SIZE`.
- **Deferred mode is required** for the radio (`CONFIG_LOG_MODE_DEFERRED=y`): messages are printed by a low-priority thread, so logging does not delay the ACKs.
- **Return codes**: `setup_nanostack_bridge()` and `setup_nanostack_bridge_radio()` return the interface id (≥ 0) or a negative errno code (`-ENODEV`, `-EIO`…). The cause is already logged.

In the application, in `main()`, before `ns_dyn_mem_init()`:

```c
#include "zephyr_port.h"

nanostack_trace_init();
```

## Known limitations

- **Frequency**: the Zephyr TI CC13xx driver only computes the frequency of channel 0. The applications therefore restrict Wi-SUN to that channel: **no frequency hopping (FHSS), the network is not Wi-SUN FAN compliant**.
- **LP-CC1352P7-4**: the sub-GHz port of this board is matched for **433 MHz**, not 868 MHz. Validation was done with a driver change that puts channel 0 at 433.92 MHz, which is not a Wi-SUN configuration. For 868 MHz, use an LP-CC1352P7-1.
- **Data rate**: the TI driver transmits 2-GFSK at 200 kbit/s, while the Nanostack is configured for mode 1a (50 kbit/s). This does not prevent identical boards from communicating, but the stack timing computations are approximate. The FCS is 2 bytes instead of the 4 bytes Wi-SUN expects.
- **Fixed RSSI**: the `AF_PACKET` socket does not carry the measured RSSI. The bridge always reports -50 dBm, so the parent selection always sees a perfect link.
- **Network size**: the MAC neighbor table has 16 entries, 10 of which Wi-SUN reserves for temporary neighbors. A router therefore accepts at most **6 children**.
- **Persistence**: no file system is used. The file functions are stubs, so nothing is kept across reboots.
- **BSD sockets**: integration through Zephyr *socket offloading* is not done. Applications use the Nanostack socket API.

## Contributing

The port code (`zephyr_port/`) follows the Zephyr coding style. Before committing:

```sh
clang-format -i zephyr_port/source/*.c \
    zephyr_port/include/{bridge_l2,bridge_l2_radio,event_loop,glue,zephyr_port}.h \
    zephyr_port/mbedtls/*
```

Do not reformat the third-party code: the `src/` sources and `wisun_certificates.h`.

## License

Port code: MIT, see `LICENSE`. The Nanostack sources in `src/` keep their original licenses (Apache-2.0 / BSD-3-Clause).
