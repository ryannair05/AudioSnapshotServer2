#ifndef MSHF_FEATURE_PACING_H
#define MSHF_FEATURE_PACING_H

#include <stdbool.h>
#include <stdint.h>

/// Delivers at an average rate from ticks that need not be regular. Zero means
/// the next tick delivers.
typedef struct {
    uint64_t nextDueNs;
} MSHFFeaturePacer;

typedef struct {
    uint64_t lastSilenceDeliveryNs;
    bool silenceObserved;
} MSHFSilencePacer;

typedef enum {
    MSHFSilencePacerSuppress = 0,
    MSHFSilencePacerDeliver,
    MSHFSilencePacerDeliverTransition,
} MSHFSilencePacerDecision;

static inline uint64_t MSHFFeatureInterval(uint16_t rate) {
    return UINT64_C(1000000000) / rate;
}

/// A tick up to a quarter of an interval early counts, so jitter doesn't cost a
/// frame.
static inline bool MSHFFeaturePacerIsDue(const MSHFFeaturePacer *pacer,
                                         uint16_t rate, uint64_t now) {
    return now + MSHFFeatureInterval(rate) / 4 >= pacer->nextDueNs;
}

static inline bool MSHFFeaturePacerShouldDeliver(MSHFFeaturePacer *pacer,
                                                 uint16_t rate, uint64_t now) {
    if (!MSHFFeaturePacerIsDue(pacer, rate, now)) {
        return false;
    }
    const uint64_t interval = MSHFFeatureInterval(rate);
    // Keep the average rate; after a gap, start again from now.
    pacer->nextDueNs += interval;
    if (pacer->nextDueNs <= now) {
        pacer->nextDueNs = now + interval;
    }
    return true;
}

static inline void MSHFResetSilencePacer(MSHFSilencePacer *pacer) {
    pacer->lastSilenceDeliveryNs = 0;
    pacer->silenceObserved = false;
}

static inline MSHFSilencePacerDecision
MSHFSilencePacerShouldDeliver(MSHFSilencePacer *pacer, bool silence,
                              uint64_t now, uint64_t heartbeatIntervalNs) {
    if (!silence) {
        const bool transition = pacer->silenceObserved;
        pacer->silenceObserved = false;
        pacer->lastSilenceDeliveryNs = 0;
        return transition ? MSHFSilencePacerDeliverTransition
                          : MSHFSilencePacerDeliver;
    }
    if (!pacer->silenceObserved) {
        pacer->silenceObserved = true;
        pacer->lastSilenceDeliveryNs = now;
        return MSHFSilencePacerDeliverTransition;
    }
    if (now - pacer->lastSilenceDeliveryNs >= heartbeatIntervalNs) {
        pacer->lastSilenceDeliveryNs = now;
        return MSHFSilencePacerDeliver;
    }
    return MSHFSilencePacerSuppress;
}

#endif
