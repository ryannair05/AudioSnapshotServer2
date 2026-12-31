// Runs the real engine, from tap samples to a client in the same process.
// Only Tweak.cpp's process glue is replaced, with a clock the test moves.

#include "../ServerInternal.h"

#include <assert.h>
#include <stdio.h>

extern "C" const MSHFLocalServer *MSHFGetLocalServer(void);

namespace MSHFServer {

RuntimeState gRuntime{};

namespace {
uint64_t gNow = UINT64_C(1000) * NSEC_PER_SEC;
int gQueueKey;
} // namespace

uint64_t MonotonicNanoseconds() { return gNow; }
bool IsControlQueue() { return dispatch_get_specific(&gQueueKey) != nullptr; }
void RunControlSync(dispatch_block_t block) {
    if (IsControlQueue()) {
        block();
    } else {
        dispatch_sync(gRuntime.controlQueue, block);
    }
}

} // namespace MSHFServer

using namespace MSHFServer;

namespace {

struct Received {
    uint32_t frames;
    uint32_t silent;
    float peakOfWaveform;
};
Received gFast, gSlow;

void Count(Received *received, const MSHFFeatureFrame *frame, uint32_t mask) {
    assert(frame->presentFeatureMask == mask);
    if (frame->status & MSHFFeatureStatusSilence) {
        ++received->silent;
        return;
    }
    ++received->frames;
    received->peakOfWaveform = 0;
    for (float value : frame->waveform) {
        received->peakOfWaveform = std::max(received->peakOfWaveform, fabsf(value));
    }
}
void ReceiveFast(const MSHFFeatureFrame *frame) {
    Count(&gFast, frame, MSHFFeatureMaskWaveform);
}
void ReceiveSlow(const MSHFFeatureFrame *frame) {
    Count(&gSlow, frame, MSHFFeatureMaskAll);
}

/// Delivers tap blocks as a phone does: on average on time, but in steps of the
/// hardware's 1024-frame buffer.
void Play(uint32_t blocks, uint32_t framesPerBlock, float level) {
    static float samples[9600];
    assert(framesPerBlock <= 9600);
    uint64_t phase = 0, played = 0;
    const uint64_t start = gNow;
    for (uint32_t block = 0; block < blocks; ++block) {
        for (uint32_t index = 0; index < framesPerBlock; ++index) {
            samples[index] = level * sinf((float)(phase++ % 4800) * 0.05f);
        }
        played += framesPerBlock;
        gNow = start + (played + 1023) / 1024 * 1024 * NSEC_PER_SEC / 48000;
        ProcessTapSamplesOnControlQueue(samples, framesPerBlock);
    }
}

bool Near(uint32_t value, uint32_t expected, uint32_t tolerance) {
    return value + tolerance >= expected && value <= expected + tolerance;
}

} // namespace

int main(void) {
    assert(MSHFGetLocalServer() == nullptr);
    gRuntime.serverInstanceID = 1;
    gRuntime.controlQueue = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(gRuntime.controlQueue, &gQueueKey, &gQueueKey,
                                nullptr);
    if (!ConfigureInfrastructure()) {
        puts("Delivery tests need UDP port 44333");
        return 1;
    }
    const MSHFLocalServer *server = MSHFGetLocalServer();
    assert(server && server->queue == gRuntime.controlQueue);

    dispatch_sync(gRuntime.controlQueue, ^{
      RegisterCandidate(kProcessTapUnit);
      assert(ActiveSourceOnControlQueue());

      // Requests that make no sense don't register.
      server->subscribe(0, MSHFFeatureMaskWaveform, 12, 0, ReceiveFast);
      server->subscribe(7, 0, 12, 0, ReceiveFast);
      server->subscribe(7, MSHFFeatureMaskWaveform, 4, 0, ReceiveFast);
      server->subscribe(7, MSHFFeatureMaskWaveform, 12, 3, ReceiveFast);
      assert(ClientCountOnControlQueue() == 0);

      server->subscribe(7, MSHFFeatureMaskWaveform, 12, 0, ReceiveFast);
      server->subscribe(8, MSHFFeatureMaskAll, 5, 0, ReceiveSlow);
      assert(ClientCountOnControlQueue() == 2);
      assert(gServer.tickRate == 12);

      // The fastest client gets every block, however unevenly they arrive, once
      // the first ones have shown that this is audio. A slower one gets its rate.
      Play(240, 4000, 0.5f);
      assert(gFast.frames >= 238);
      assert(Near(gSlow.frames, 100, 3));
      assert(gFast.peakOfWaveform > 0.3f);

      // Subscribing again changes the rate, not the number of clients. Blocks
      // longer than a render quantum are fine.
      server->subscribe(7, MSHFFeatureMaskWaveform, 6, 0, ReceiveFast);
      assert(ClientCountOnControlQueue() == 2);
      assert(gServer.tickRate == kMinimumTickRate);
      gFast = gSlow = {};
      Play(100, 4800, 0.5f);
      assert(Near(gFast.frames, 60, 2));
      assert(Near(gSlow.frames, 50, 2));

      // A late block isn't silence. Only a real stall flattens the wave.
      MSHFFeatureFrame frame{};
      ProduceFeatureFrame(gNow, &frame); // The last block, if no one was due.
      assert(!ProduceFeatureFrame(gNow + 250 * NSEC_PER_MSEC, &frame));
      assert(ProduceFeatureFrame(gNow + 350 * NSEC_PER_MSEC, &frame));
      assert(frame.waveform[10] == 0);

      // What can't be audio is left out, and the rest of it stays in range.
      static float broken[4800];
      for (uint32_t index = 0; index < 4800; ++index) {
          const float bad[] = {NAN, INFINITY, -INFINITY, 1.0e30f};
          broken[index] = index % 7 ? 0.5f : bad[index / 7 % 4];
      }
      gNow += 100 * NSEC_PER_MSEC;
      AppendAudio(broken, 4800, 48000);
      gAnalyzer.freshAudio = true;
      gAnalyzer.lastAudioNs = gNow;
      assert(ProduceFeatureFrame(gNow, &frame));
      assert(frame.status & MSHFFeatureStatusNonFiniteInput);
      for (uint32_t index = 0; index < kFeatureCount; ++index) {
          assert(fabsf(frame.waveform[index]) <= 1);
          assert(frame.spectrum[index] >= 0 && frame.spectrum[index] <= 1);
      }

      // Quiet audio ends in one silent frame, and then only heartbeats.
      gFast = gSlow = {};
      Play(100, 4800, 0);
      assert(gFast.frames <= 9);
      assert(gFast.silent >= 1 && gFast.silent <= 6);

      // Clients in this process don't expire, and leave at once.
      gNow += 60 * NSEC_PER_SEC;
      Play(1, 4800, 0);
      assert(ClientCountOnControlQueue() == 2);

      // Deactivating the tap while subscribers remain still emits a valid
      // silence frame so in-process clients fade out cleanly.
      CandidateRollback rollback = DeactivateCandidate(kProcessTapUnit);
      CommitCandidateDeactivation(rollback, true);
      assert(ActiveSourceOnControlQueue() == nullptr);
      MSHFFeatureFrame teardownSilence{};
      assert(ProduceFeatureFrame(gNow, &teardownSilence));
      assert((teardownSilence.status & MSHFFeatureStatusSilence) != 0);
      assert(teardownSilence.streamEpoch != 0 && teardownSilence.sampleRate > 0);

      server->unsubscribe(7);
      server->unsubscribe(8);
      assert(ClientCountOnControlQueue() == 0);
      assert(gServer.timerIntervalNs == 0);
    });
    puts("Delivery tests passed");
    return 0;
}
