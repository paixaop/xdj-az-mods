/* SPDX-License-Identifier: GPL-3.0-only */
/* Standalone host dependency uses the same production thread trampoline. */
#define _GNU_SOURCE
#include "../../src/azmod/analysis_native_adapter.h"
#include "../../src/common/azaltstack.h"
#include <sched.h>
#include <stdatomic.h>
static atomic_int fail_next;
/* Let the coordinator test inspect a live job as it starts its first child. */
atomic_int analysis_fixture_child_gate;
void analysis_fixture_fail_thread_start(void) { atomic_store(&fail_next, 1); }
int az_analysis_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                              void *(*entry)(void *), void *argument) {
    if (atomic_exchange(&fail_next, 0)) return EAGAIN;
    int armed = 1;
    if (atomic_compare_exchange_strong(&analysis_fixture_child_gate, &armed, 2))
        while (atomic_load(&analysis_fixture_child_gate) == 2) sched_yield();
    return az_thread_create(thread, attributes, entry, argument);
}
