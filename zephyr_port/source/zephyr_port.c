/* SPDX-License-Identifier: MIT */

/*
 * Nanostack platform layer implemented with Zephyr primitives: critical
 * sections, stack timer, scheduler signal, random numbers and AES contexts.
 */

#include <sys/types.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/time_units.h>

#include <mbedtls/aes.h>

#include "zephyr_port.h"

K_MUTEX_DEFINE(nanostack_mutex);
K_SEM_DEFINE(ns_event_sem, 0, 1);

/* --- Critical sections --- */

/* The Nanostack nests critical sections: interrupts are locked by the
 * outermost call only, and unlocked when the outermost section ends.
 */
static unsigned int irq_key;
static volatile int nesting_level;

void platform_enter_critical(void)
{
	unsigned int key = irq_lock();

	if (nesting_level == 0) {
		irq_key = key;
	}
	nesting_level++;
}

void platform_exit_critical(void)
{
	if (nesting_level > 0) {
		nesting_level--;
		if (nesting_level == 0) {
			irq_unlock(irq_key);
		}
	}
}

/* --- Stack timer (1 slot = 50 us) --- */

#define SLOT_US 50

static void (*timer_callback)(void);

void platform_timer_set_cb(void (*new_fp)(void))
{
	timer_callback = new_fp;
}

static void nanostack_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	if (timer_callback) {
		timer_callback();
	}
}

K_TIMER_DEFINE(nanostack_timer, nanostack_timer_handler, NULL);

void platform_timer_start(uint16_t slots)
{
	k_timer_start(&nanostack_timer, K_USEC(slots * SLOT_US), K_NO_WAIT);
}

uint16_t platform_timer_get_remaining_slots(void)
{
	k_ticks_t remaining_ticks = k_timer_remaining_ticks(&nanostack_timer);
	uint32_t remaining_us = k_ticks_to_us_floor32(remaining_ticks);

	/* Round up to whole slots */
	return (uint16_t)((remaining_us + SLOT_US - 1) / SLOT_US);
}

/* --- Scheduler signal --- */

void eventOS_scheduler_signal(void)
{
	k_sem_give(&ns_event_sem);
}

/* --- Random numbers (randLIB) --- */

/*
 * Prime the sys_rand*_get() PRNG at boot. With the Xoshiro generator, the
 * first call reads the TRNG, which blocks: it must not happen inside a
 * Nanostack critical section (randLIB is called under
 * platform_enter_critical()).
 */
static int nanostack_rng_prime(void)
{
	(void)sys_rand32_get();
	return 0;
}
SYS_INIT(nanostack_rng_prime, APPLICATION, 0);

/* sys_rand*_get() is seeded by Zephyr: the Nanostack seeding API is a no-op */
void randLIB_add_seed(uint64_t seed)
{
	ARG_UNUSED(seed);
}

void randLIB_seed_random(void)
{
}

uint16_t randLIB_get_16bit(void)
{
	return sys_rand16_get();
}

/* --- AES-128 contexts for the Nanostack (arm_aes_*) --- */

#ifndef ARM_AES_MBEDTLS_CONTEXT_MIN
#define ARM_AES_MBEDTLS_CONTEXT_MIN 2
#endif

struct arm_aes_context {
	mbedtls_aes_context ctx;
	bool reserved;
};

static struct arm_aes_context context_list[ARM_AES_MBEDTLS_CONTEXT_MIN];

static struct arm_aes_context *mbed_tls_context_get(void)
{
	platform_enter_critical();
	for (int i = 0; i < ARM_AES_MBEDTLS_CONTEXT_MIN; i++) {
		if (!context_list[i].reserved) {
			context_list[i].reserved = true;
			platform_exit_critical();
			return &context_list[i];
		}
	}
	platform_exit_critical();
	return NULL;
}

void *arm_aes_start(const uint8_t *key)
{
	struct arm_aes_context *context = mbed_tls_context_get();

	if (context) {
		mbedtls_aes_init(&context->ctx);
		if (mbedtls_aes_setkey_enc(&context->ctx, key, 128) != 0) {
			mbedtls_aes_free(&context->ctx);
			platform_enter_critical();
			context->reserved = false;
			platform_exit_critical();
			return NULL;
		}
	}
	return (void *)context;
}

void arm_aes_encrypt(void *aes_context, const uint8_t *src, uint8_t *dst)
{
	struct arm_aes_context *context = (struct arm_aes_context *)aes_context;

	if (context) {
		mbedtls_aes_crypt_ecb(&context->ctx, MBEDTLS_AES_ENCRYPT, src, dst);
	}
}

void arm_aes_finish(void *aes_context)
{
	struct arm_aes_context *context = (struct arm_aes_context *)aes_context;

	if (context) {
		mbedtls_aes_free(&context->ctx);
		platform_enter_critical();
		context->reserved = false;
		platform_exit_critical();
	}
}

/* --- POSIX file stubs --- */

/*
 * The Nanostack file system helpers (ns_file_system.c) call fopen(), which
 * pulls picolibc's fopen()/fdopen() and their POSIX dependencies. No file
 * system is used on target: these stubs only satisfy the link, and every
 * file operation fails: nothing is persisted across reboots.
 */
int open(const char *name, int flags, ...)
{
	return -1;
}

int close(int fd)
{
	return -1;
}

ssize_t read(int fd, void *buf, size_t nmemb)
{
	return -1;
}

ssize_t write(int fd, const void *buf, size_t nmemb)
{
	return -1;
}

int lseek(int fd, int offset, int whence)
{
	return -1;
}

int unlink(const char *path)
{
	return -1;
}
