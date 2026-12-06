/* SPDX-License-Identifier: MIT */

/**
 * @file
 * @brief Header force-included in every source file of the Nanostack library.
 *
 * It provides the Zephyr and mbedTLS declarations that the port needs
 * everywhere (see target_compile_options() in CMakeLists.txt).
 */

#ifndef ZEPHYR_NANOSTACK_GLUE_H_
#define ZEPHYR_NANOSTACK_GLUE_H_

#include "zephyr_port.h"

#include <mbedtls/build_info.h>
#include <mbedtls/sha256.h>
#include <mbedtls/aes.h>
#include <mbedtls/md.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>

#include <string.h>
#include <strings.h>

/*
 * The Nanostack defines its own "struct device" (thread_commissioning_api.c),
 * which clashes with Zephyr's struct device: rename it in the Nanostack
 * sources. Port files that need Zephyr's struct device #undef this macro
 * before including Zephyr headers, and define it again before including
 * Nanostack headers.
 */
#define device ns_device

#endif /* ZEPHYR_NANOSTACK_GLUE_H_ */
