// Cost of one feature frame on this Mac: capture, drain, analysis.
// Links the real engine; only Tweak.cpp's process glue is replaced.

#include "../ServerInternal.h"

#include <stdio.h>
#include <time.h>

namespace MSHFServer {

RuntimeState gRuntime{};

uint64_t MonotonicNanoseconds() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}
bool IsControlQueue() { return true; }
void RunControlSync(dispatch_block_t block) { block(); }

} // namespace MSHFServer

using namespace MSHFServer;

namespace {

constexpr uint32_t kBlocks = 20000;

uint64_t CPUNanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

void Run(const char *name, uint32_t mask, uint32_t quantum) {
    static float samples[kMaximumQuantum];
    gServer.requestedFeatureMask = mask;
    uint64_t now = MonotonicNanoseconds();
    uint64_t captureNs = 0, drainNs = 0, analyzeNs = 0, phase = 0;
    uint32_t frames = 0;
    for (uint32_t block = 0; block < kBlocks; ++block) {
        for (uint32_t offset = 0; offset < kAnalysisFrames; offset += quantum) {
            for (uint32_t index = 0; index < quantum; ++index) {
                samples[index] = 0.5f * sinf((float)(phase++ % 4800) * 0.05f);
            }
            AudioBufferList buffers{};
            buffers.mNumberBuffers = 1;
            buffers.mBuffers[0] = {1, quantum * (UInt32)sizeof(float), samples};
            const uint64_t start = CPUNanoseconds();
            CaptureFromUnit(kProcessTapUnit, 0, 0, quantum, &buffers);
            captureNs += CPUNanoseconds() - start;
        }
        now += UINT64_C(42666667);
        const uint64_t start = CPUNanoseconds();
        DrainAudioRing(now);
        const uint64_t drained = CPUNanoseconds();
        MSHFFeatureFrame frame{};
        frames += ProduceFeatureFrame(now, &frame) ? 1 : 0;
        analyzeNs += CPUNanoseconds() - drained;
        drainNs += drained - start;
    }
    printf("%-9s quantum %4u: capture %6.2f us, drain %6.2f us, "
           "analysis %6.2f us, %u frames\n",
           name, quantum, captureNs / 1e3 / kBlocks, drainNs / 1e3 / kBlocks,
           analyzeNs / 1e3 / kBlocks, frames);
}

} // namespace

int main() {
    gRuntime.usesProcessTap = true;
    gRuntime.controlQueue = dispatch_get_main_queue();
    gServer.tickRate = 24;
    gServer.clients[0].used = true;
    if (!ConfigureDSP()) {
        return 1;
    }
    RegisterCandidate(kProcessTapUnit);
    for (uint32_t quantum : {2048u, 256u}) {
        Run("waveform", MSHFFeatureMaskWaveform, quantum);
        Run("spectrum", MSHFFeatureMaskSpectrum, quantum);
    }
    return 0;
}
