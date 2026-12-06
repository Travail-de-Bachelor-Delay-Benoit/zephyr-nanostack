#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/init.h>
#include <zephyr/sys/time_units.h>
#include <sys/types.h>
#include "zephyr_port.h"

K_MUTEX_DEFINE(nanostack_mutex);
#include <zephyr/random/random.h>
#include <mbedtls/aes.h>


static unsigned int irq_key;
static volatile int nesting_level = 0;

void platform_enter_critical()
{
    unsigned int key = irq_lock();
    if (nesting_level == 0)
    {
        irq_key = key;
    }
    nesting_level++;
}

void platform_exit_critical()
{
    if (nesting_level > 0)
    {
        nesting_level--;
        if (nesting_level == 0)
        {
            irq_unlock(irq_key);
        }
    }
}

K_SEM_DEFINE(ns_event_sem, 0, 1);

static void (*timer_callback)(void) = NULL;

void platform_timer_set_cb(void (*new_fp)(void))
{
    timer_callback = new_fp;
}

// Handler appelé quand le timer Zephyr expire
void zephyr_timer_handler(struct k_timer *dummy)
{
    if (timer_callback)
    {
        timer_callback();
    }
}

K_TIMER_DEFINE(nanostack_timer, zephyr_timer_handler, NULL);

void platform_timer_start(uint16_t slots)
{
    // Nanostack demande un timer de 'slots' (chaque slot est de 50 microsecondes)
    k_timer_start(&nanostack_timer, K_USEC(slots * 50), K_NO_WAIT);
}

uint16_t platform_timer_get_remaining_slots(void)
{
    // Obtenir le temps restant en ticks Zephyr
    k_ticks_t remaining_ticks = k_timer_remaining_ticks(&nanostack_timer);
    // Convertir en microsecondes
    uint32_t remaining_us = k_ticks_to_us_floor32(remaining_ticks);
    // Convertir en slots Nanostack (1 slot = 50 us), arrondi supérieur
    return (uint16_t)((remaining_us + 49) / 50);
}

// --- 3. Signal de l'ordonnanceur ---
void eventOS_scheduler_signal(void)
{
    k_sem_give(&ns_event_sem);
}

// Amorce le PRNG de sys_rand*_get() au demarrage. Avec Xoshiro, le premier
// appel lit le TRNG (bloquant) : il ne doit pas avoir lieu dans une section
// critique de la Nanostack (randLIB appele sous platform_enter_critical()).
static int nanostack_rng_prime(void)
{
    (void)sys_rand32_get();
    return 0;
}
SYS_INIT(nanostack_rng_prime, APPLICATION, 0);

// --- 4. Stubs obligatoires pour le linker ---
void randLIB_add_seed(uint64_t seed) { (void)seed; }
uint16_t randLIB_get_16bit(void) { return sys_rand16_get(); }
void randLIB_seed_random(void) {}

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
        if (0 != mbedtls_aes_setkey_enc(&context->ctx, key, 128)) {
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


// Stubs POSIX pour satisfaire le linker sans inclure de grosses libs POSIX
int open(const char *name, int flags, ...) { return -1; }
int close(int fd) { return -1; }
ssize_t read(int fd, void *buf, size_t nmemb) { return -1; }
ssize_t write(int fd, const void *buf, size_t nmemb) { return -1; }
int lseek(int fd, int offset, int whence) { return -1; }
int unlink(const char *path) { return -1; }