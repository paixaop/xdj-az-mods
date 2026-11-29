/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef FAULT_WITNESS_H
#define FAULT_WITNESS_H
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

/* A deliberate bounds control must fault at the fixture's guarded stimulus. */
static volatile sig_atomic_t fault_witness_armed;

static void fault_witness_report(int signal_number) {
    static const char marker[] = FAULT_WITNESS_MARKER "\n";
    if (fault_witness_armed)
        (void) write(STDERR_FILENO, marker, sizeof marker - 1);
    (void) raise(signal_number); /* SA_RESETHAND restores the original fault exit. */
}

static void fault_witness_arm(void) {
    if (!getenv("AZ_TEST_FAULT_WITNESS"))
        return;
    struct sigaction action = {.sa_handler = fault_witness_report, .sa_flags = SA_RESETHAND};
    if (sigemptyset(&action.sa_mask) || sigaction(SIGBUS, &action, NULL) ||
        sigaction(SIGSEGV, &action, NULL))
        exit(2);
    fault_witness_armed = 1;
}

static void fault_witness_disarm(void) {
    fault_witness_armed = 0;
}
#endif
