/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef AZ_ANALYSIS_PRESENTATION_H
#define AZ_ANALYSIS_PRESENTATION_H
#include "azmod-mod.h"
#include <stdio.h>

/* Presentation consumes a copied observation and never advances analysis. */
static inline const char *analysis_extraction_message(uint32_t components, int ready) {
    switch (components) {
    case AZ_DATA_PHRASES: return ready ? "Phrases ready" : "Extracting phrases";
    case AZ_ANALYSIS_VOCALS: return ready ? "Vocals ready" : "Extracting vocals";
    case AZ_DATA_PHRASES | AZ_ANALYSIS_VOCALS:
        return ready ? "Phrases and vocals ready" : "Extracting phrases and vocals";
    default: return NULL;
    }
}
#endif
