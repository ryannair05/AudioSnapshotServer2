#ifndef MSHF_FEATURE_PACING_H
#define MSHF_FEATURE_PACING_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t phase;
    bool deliverImmediately;
} MSHFFeaturePacer;

static inline void MSHFResetFeaturePacer(MSHFFeaturePacer *pacer) {
    if (!pacer) {
        return;
    }
    pacer->phase = 0;
    pacer->deliverImmediately = true;
}

static inline bool MSHFFeaturePacerShouldDeliver(MSHFFeaturePacer *pacer,
                                                 uint16_t clientRate,
                                                 uint16_t analysisRate) {
    if (!pacer || clientRate == 0 || analysisRate == 0 ||
        clientRate > analysisRate) {
        return false;
    }
    if (pacer->deliverImmediately) {
        pacer->deliverImmediately = false;
        pacer->phase = 0;
        return true;
    }
    pacer->phase += clientRate;
    if (pacer->phase < analysisRate) {
        return false;
    }
    pacer->phase -= analysisRate;
    return true;
}

#endif
