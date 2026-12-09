/* SPDX-License-Identifier: GPL-3.0-only */
#include "analysis_host.h"
#include "analysis_presentation.h"
#include <stdatomic.h>
static _Atomic int started;
/* Message-thread presentation cursors, not scheduler or result copies. */
static uint64_t announced[4], finished[4];

int analysis_host_start(const char *assets, int enabled) {
    if (atomic_load_explicit(&started, memory_order_acquire)) return AZ_OK;
    az_analysis_owner owner = analysis_owner_core_begin();
    if (!owner.generation) return AZ_LIMIT;
    int rc = analysis_runtime_start(assets);
    if (rc != AZ_OK) {
        analysis_owner_core_retire();
        return rc;
    }
    if (!enabled) analysis_owner_core_retire();
    analysis_runtime_enable(owner, enabled);
    atomic_store_explicit(&started, 1, memory_order_release);
    return AZ_OK;
}
void analysis_host_enable(int enabled) {
    if (!atomic_load_explicit(&started, memory_order_acquire)) return;
    az_analysis_owner owner = analysis_owner_core();
    if (!!owner.generation == !!enabled) return;
    if (enabled) {
        owner = analysis_owner_core_begin();
        if (owner.generation) analysis_runtime_enable(owner, 1);
        return;
    }
    analysis_owner_core_retire();
    analysis_runtime_enable(owner, 0);
    analysis_source_retire(owner);
}
void analysis_host_configure(uint32_t components) {
    analysis_runtime_components(components);
    analysis_host_enable(components != 0);
}
static void analysis_banner_notice(unsigned deck, uint32_t components, int ready,
                                   void (*banner)(const char *, int)) {
    const char *message = analysis_extraction_message(components, ready);
    if (!message || !banner) return;
    char text[96];
    snprintf(text, sizeof text, "Deck %u: %s", deck + 1, message);
    banner(text, 3000);
}
static void analysis_notice(unsigned deck, const az_analysis_status_v1 *status, uint32_t extraction,
                            void (*banner)(const char *, int), void (*diagnostic)(const char *)) {
    if (status->state == AZ_ANALYSIS_RUNNING && extraction && announced[deck] != status->request_id) {
        announced[deck] = status->request_id;
        analysis_banner_notice(deck, extraction, 0, banner);
    }
    if (status->state < AZ_ANALYSIS_COMPLETE || finished[deck] == status->request_id) return;
    finished[deck] = status->request_id;
    if (status->state == AZ_ANALYSIS_COMPLETE) {
        if (status->result == AZ_OK) analysis_banner_notice(deck, extraction, 1, banner);
    } else if (diagnostic) {
        char text[256];
        snprintf(text, sizeof text, "Deck %u analysis result %d: %s", deck + 1,
                 status->result, status->diagnostic);
        diagnostic(text);
    }
}
void analysis_host_notices(void (*banner)(const char *, int), void (*diagnostic)(const char *)) {
    if (!atomic_load_explicit(&started, memory_order_acquire)) return;
    for (unsigned deck = 0; deck < 4; ++deck) {
        az_analysis_status_v1 status = {.size = sizeof status};
        uint32_t extraction = 0;
        if (analysis_runtime_deck_progress(deck, &status, &extraction) == AZ_OK && status.request_id)
            analysis_notice(deck, &status, extraction, banner, diagnostic);
    }
}
void analysis_host_shutdown(void) {
    if (!atomic_exchange_explicit(&started, 0, memory_order_acq_rel)) return;
    az_analysis_owner owner = analysis_owner_core();
    analysis_owner_core_retire();
    analysis_runtime_retire(owner);
    analysis_runtime_shutdown();
    analysis_source_retire(owner);
}
