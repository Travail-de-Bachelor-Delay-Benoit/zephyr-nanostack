#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/sys/time_units.h>
#include <sys/types.h>
#include "zephyr_port.h"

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

// --- 4. Stubs obligatoires pour le linker ---
void randLIB_add_seed(uint64_t seed) { (void)seed; }
uint16_t randLIB_get_16bit(void) { return 0x1234; }
void randLIB_seed_random(void) {}

void *arm_aes_start(const uint8_t *k) { return (void *)1; }
void arm_aes_encrypt(void *ctx, const uint8_t *s, uint8_t *d) {}
void arm_aes_finish(void *ctx) {}

// Stubs POSIX pour satisfaire le linker sans inclure de grosses libs POSIX
int open(const char *name, int flags, ...) { return -1; }
int close(int fd) { return -1; }
ssize_t read(int fd, void *buf, size_t nmemb) { return -1; }
ssize_t write(int fd, const void *buf, size_t nmemb) { return -1; }
int lseek(int fd, int offset, int whence) { return -1; }
int unlink(const char *path) { return -1; }