#include "eventOS_scheduler.h"
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include "zephyr_port.h"

extern struct k_sem ns_event_sem;

static void nanostack_thread_entry(void *p1, void *p2, void *p3) {

  while (1) {
    // Traite tous les événements Nanostack en attente (réceptions, timers,
    // etc.)
    nanostack_lock();
    eventOS_scheduler_run_until_idle();
    nanostack_unlock();

    // S'endort jusqu'au prochain signal (paquet ou timer)
    k_sem_take(&ns_event_sem, K_FOREVER);
  }
}

// Définition statique du thread Zephyr dédié à la Nanostack
// priorité 0 (la plus haute priorité préemptive) et démarrage suspendu (-1)
K_THREAD_DEFINE(nanostack_thread_id, 8192, nanostack_thread_entry, NULL, NULL,
                NULL, 0, 0, -1);

void nanostack_event_loop_start(void) { k_thread_start(nanostack_thread_id); }
