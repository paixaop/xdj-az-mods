/* SPDX-License-Identifier: GPL-3.0-only */
#include "analysis_host.h"
#include "analysis_presentation.h"
#include <assert.h>
#include <string.h>

static int start_result, starts, enables, last_enabled, retired, joined, reclaimed;
static unsigned queries, banners, diagnostics;
static az_analysis_owner accepted;
static az_analysis_status_v1 observations[4];
static uint32_t extractions[4];
static char last_banner[96];
static int replies[4];
void analysis_runtime_components(uint32_t components) { (void) components; }
int analysis_runtime_start(const char *assets) {
    assert(!strcmp(assets, "/usb/MODS/analysis/assets"));
    ++starts;
    assert(analysis_owner_current(analysis_owner_core()));
    return start_result;
}
void analysis_runtime_enable(az_analysis_owner owner, int enabled) {
    assert(analysis_owner_current(owner) == !!enabled);
    accepted = owner;
    ++enables;
    last_enabled = enabled;
}
int analysis_runtime_deck_progress(unsigned deck, az_analysis_status_v1 *out, uint32_t *extraction) {
    assert(deck < 4 && out->size == sizeof *out);
    ++queries;
    if (replies[deck] == AZ_OK) {
        *out = observations[deck];
        *extraction = extractions[deck];
    }
    return replies[deck];
}
void analysis_runtime_retire(az_analysis_owner owner) {
    assert(owner.generation == accepted.generation && !analysis_owner_current(owner));
    ++retired;
}
void analysis_runtime_shutdown(void) {
    assert(retired > joined);
    ++joined;
}
void analysis_source_retire(az_analysis_owner owner) {
    assert(owner.generation == accepted.generation && !analysis_owner_current(owner));
    ++reclaimed;
}
static void banner(const char *text, int duration) {
    assert(duration == 3000 && strlen(text) < sizeof last_banner);
    strcpy(last_banner, text);
    ++banners;
}
static void diagnostic(const char *text) {
    assert(strstr(text, "analysis result") && strstr(text, "native failure"));
    ++diagnostics;
}
static void terminal(unsigned deck, uint64_t id, uint32_t state, int result) {
    extractions[deck] = 0;
    observations[deck] = (az_analysis_status_v1) {.size = sizeof(az_analysis_status_v1),
                                                  .request_id = id,
                                                  .state = state,
                                                  .result = result};
    strcpy(observations[deck].diagnostic, "native failure");
}
static void startup_and_retirement(void) {
    analysis_host_enable(1);
    analysis_host_notices(banner, diagnostic);
    analysis_host_shutdown();
    assert(!starts && !enables && !queries && !joined);
    start_result = AZ_FAILED;
    assert(analysis_host_start("/usb/MODS/analysis/assets", 1) == AZ_FAILED);
    assert(!analysis_owner_current(analysis_owner_core()));
    start_result = AZ_OK;
    assert(analysis_host_start("/usb/MODS/analysis/assets", 0) == AZ_OK);
    assert(starts == 2 && enables == 1 && !last_enabled);
    assert(!analysis_owner_current(accepted));
    assert(analysis_host_start("/usb/MODS/analysis/assets", 1) == AZ_OK);
    assert(starts == 2 && enables == 1);
    analysis_host_enable(1);
    assert(enables == 2 && last_enabled);
    az_analysis_owner before = accepted;
    analysis_host_enable(1);
    assert(enables == 2 && analysis_owner_current(before));
    analysis_host_enable(0);
    assert(enables == 3 && !last_enabled && !analysis_owner_current(before));
    assert(reclaimed == 1);
    analysis_host_enable(0);
    assert(enables == 3 && reclaimed == 1);
    analysis_host_enable(1);
    assert(enables == 4 && last_enabled && accepted.generation != before.generation);
    assert(!analysis_owner_current(before) && analysis_owner_current(accepted));
}
static void result_delivery(void) {
    terminal(0, 1, AZ_ANALYSIS_RUNNING, AZ_PENDING);
    terminal(1, 2, AZ_ANALYSIS_SAVED, AZ_PENDING);
    terminal(2, 3, AZ_ANALYSIS_COMPLETE, AZ_OK);
    extractions[2] = AZ_DATA_PHRASES;
    terminal(3, 4, AZ_ANALYSIS_FAILED, AZ_FAILED);
    replies[2] = AZ_BUSY;
    analysis_host_notices(banner, diagnostic);
    assert(!banners && diagnostics == 1 && queries == 4);
    replies[2] = AZ_OK;
    analysis_host_notices(banner, diagnostic);
    assert(banners == 1 && diagnostics == 1 && queries == 8);
    assert(!strcmp(last_banner, "Deck 3: Phrases ready"));
    analysis_host_notices(banner, diagnostic);
    assert(banners == 1 && diagnostics == 1);
    terminal(0, 5, AZ_ANALYSIS_CANCELLED, AZ_STALE);
    terminal(1, 6, AZ_ANALYSIS_COMPLETE, AZ_OK);
    analysis_host_notices(NULL, NULL);
    analysis_host_notices(banner, diagnostic);
    assert(banners == 1 && diagnostics == 1); /* consumed even without a renderer */
    terminal(0, 7, AZ_ANALYSIS_CANCELLED, AZ_STALE);
    analysis_host_notices(banner, diagnostic);
    assert(banners == 1 && diagnostics == 2); /* cancellation never celebrates saved data */
}
static void reused_analysis_notices(void) {
    unsigned before_banners = banners, before_diagnostics = diagnostics;
    terminal(0, 8, AZ_ANALYSIS_COMPLETE, AZ_NOT_FOUND);
    observations[0].diagnostic[0] = '\0';
    analysis_host_notices(banner, diagnostic);
    analysis_host_notices(banner, diagnostic);
    assert(banners == before_banners && diagnostics == before_diagnostics);
    terminal(0, 9, AZ_ANALYSIS_FAILED, AZ_NOT_FOUND);
    analysis_host_notices(banner, diagnostic);
    assert(banners == before_banners && diagnostics == before_diagnostics + 1);
    analysis_host_notices(banner, diagnostic);
    assert(banners == before_banners && diagnostics == before_diagnostics + 1);
}
static void presentation(void) {
    const struct {
        uint32_t components;
        const char *start, *ready;
    } cases[] = {
        {AZ_ANALYSIS_VOCALS, "Deck 1: Extracting vocals", "Deck 1: Vocals ready"},
        {AZ_DATA_PHRASES, "Deck 1: Extracting phrases", "Deck 1: Phrases ready"},
        {AZ_DATA_PHRASES | AZ_ANALYSIS_VOCALS, "Deck 1: Extracting phrases and vocals",
         "Deck 1: Phrases and vocals ready"}
    };
    unsigned before = banners;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        terminal(0, 10 + i, AZ_ANALYSIS_RUNNING, AZ_PENDING);
        analysis_host_notices(banner, diagnostic);
        assert(banners == before); /* Still checking saved analysis. */
        extractions[0] = cases[i].components;
        analysis_host_notices(banner, diagnostic);
        analysis_host_notices(banner, diagnostic);
        assert(banners == before + 1 && !strcmp(last_banner, cases[i].start));
        terminal(0, 10 + i, AZ_ANALYSIS_SAVED, AZ_PENDING);
        analysis_host_notices(banner, diagnostic);
        assert(banners == before + 1);
        terminal(0, 10 + i, AZ_ANALYSIS_COMPLETE, AZ_OK);
        observations[0].completed_components = AZ_DATA_PHRASES | AZ_ANALYSIS_VOCALS;
        extractions[0] = cases[i].components;
        analysis_host_notices(banner, diagnostic);
        analysis_host_notices(banner, diagnostic);
        assert(banners == before + 2 && !strcmp(last_banner, cases[i].ready));
        before += 2;
    }
    terminal(0, 13, AZ_ANALYSIS_COMPLETE, AZ_OK); /* Linked existing data only. */
    analysis_host_notices(banner, diagnostic);
    assert(banners == before);
}
int main(void) {
    startup_and_retirement();
    result_delivery();
    reused_analysis_notices();
    presentation();
    uint64_t previous = accepted.generation;
    analysis_host_shutdown();
    assert(retired == 1 && joined == 1 && reclaimed == 2);
    unsigned before = queries;
    analysis_host_notices(banner, diagnostic);
    analysis_host_shutdown();
    assert(queries == before && joined == 1);
    assert(analysis_host_start("/usb/MODS/analysis/assets", 1) == AZ_OK);
    assert(accepted.generation != previous);
    analysis_host_shutdown();
    assert(retired == 2 && joined == 2 && reclaimed == 3);
    puts("analysis host: lifecycle, copied status, and presentation passed");
}
