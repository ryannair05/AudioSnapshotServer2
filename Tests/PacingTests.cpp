#include "../FeaturePacing.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static uint32_t CountDeliveries(uint16_t rate, double tickNs, uint32_t ticks) {
    MSHFFeaturePacer pacer{};
    uint32_t deliveries = 0;
    for (uint32_t tick = 0; tick < ticks; ++tick) {
        const uint64_t now = UINT64_C(1000000000) + (uint64_t)(tick * tickNs);
        deliveries += MSHFFeaturePacerShouldDeliver(&pacer, rate, now);
    }
    return deliveries;
}

static bool Near(uint32_t value, uint32_t expected) {
    return value + 1 >= expected && value <= expected + 1;
}

int main(void) {
    // From a 60 Hz timer, any rate averages out.
    for (uint16_t rate = 5; rate <= 60; ++rate) {
        assert(Near(CountDeliveries(rate, 1e9 / 60, 600), rate * 10));
    }
    // Audio blocks of 2048 frames at 48 kHz arrive 23.4 times a second: slower
    // than 24, so none may be dropped. Half that size must still average 24.
    const double block = 2048 * 1e9 / 48000;
    assert(CountDeliveries(24, block, 1000) == 1000);
    assert(CountDeliveries(60, block, 1000) == 1000);
    assert(Near(CountDeliveries(24, block / 2, 1000), 512));
    assert(Near(CountDeliveries(30, block / 2, 1000), 640));

    // A gap delivers once and doesn't cause a burst.
    MSHFFeaturePacer pacer{};
    assert(MSHFFeaturePacerShouldDeliver(&pacer, 10, 1000));
    assert(!MSHFFeaturePacerShouldDeliver(&pacer, 10, 2000));
    assert(MSHFFeaturePacerShouldDeliver(&pacer, 10, UINT64_C(5000000000)));
    assert(!MSHFFeaturePacerShouldDeliver(&pacer, 10, UINT64_C(5000001000)));

    constexpr uint64_t heartbeat = UINT64_C(2000000000);
    MSHFSilencePacer silencePacer{};
    MSHFResetSilencePacer(&silencePacer);
    assert(MSHFSilencePacerShouldDeliver(&silencePacer, false, 1,
                                         heartbeat) ==
           MSHFSilencePacerDeliver);
    assert(MSHFSilencePacerShouldDeliver(&silencePacer, true, 2,
                                         heartbeat) ==
           MSHFSilencePacerDeliverTransition);
    for (uint64_t now = 3; now < heartbeat + 2; now += 10000000) {
        assert(MSHFSilencePacerShouldDeliver(&silencePacer, true, now,
                                             heartbeat) ==
               MSHFSilencePacerSuppress);
    }
    assert(MSHFSilencePacerShouldDeliver(&silencePacer, true, heartbeat + 2,
                                         heartbeat) ==
           MSHFSilencePacerDeliver);
    assert(MSHFSilencePacerShouldDeliver(&silencePacer, false, heartbeat + 3,
                                         heartbeat) ==
           MSHFSilencePacerDeliverTransition);

    puts("Feature pacing tests passed");
    return 0;
}
