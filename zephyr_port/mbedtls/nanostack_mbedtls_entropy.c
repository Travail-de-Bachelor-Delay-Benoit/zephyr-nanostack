/*
 * Source d'entropie materielle pour l'instance mbedTLS de la Nanostack
 * (MBEDTLS_ENTROPY_HARDWARE_ALT) : lit le TRNG choisi par zephyr,entropy.
 * Sans TRNG active dans le devicetree, repli sur sys_rand_get().
 */
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/random/random.h>

#if DT_HAS_CHOSEN(zephyr_entropy) &&                                           \
    DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_entropy))
#define HAVE_HW_ENTROPY 1
#endif

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len,
                          size_t *olen) {
  (void)data;
  *olen = 0;

#ifdef HAVE_HW_ENTROPY
  const struct device *dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_entropy));

  if (!device_is_ready(dev)) {
    return -1;
  }

  while (len > 0) {
    uint16_t chunk = len > UINT16_MAX ? UINT16_MAX : (uint16_t)len;

    if (entropy_get_entropy(dev, output, chunk) != 0) {
      return -1;
    }
    output += chunk;
    len -= chunk;
    *olen += chunk;
  }
#else
  sys_rand_get(output, len);
  *olen = len;
#endif

  return 0;
}
