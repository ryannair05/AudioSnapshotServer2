// Captures from a real mixer unit in every channel layout an output can have.
// Only Tweak.cpp's process glue is replaced, with a clock the test moves.

#include "../ServerInternal.h"

#include <assert.h>
#include <stdio.h>
#include <vector>

namespace MSHFServer {

RuntimeState gRuntime{};

namespace {
uint64_t gNow = UINT64_C(1000) * NSEC_PER_SEC;
} // namespace

uint64_t MonotonicNanoseconds() { return gNow; }
bool IsControlQueue() { return true; }
void RunControlSync(dispatch_block_t block) { block(); }

} // namespace MSHFServer

using namespace MSHFServer;

extern "C" const MSHFLocalServer *MSHFGetLocalServer(void);

namespace {

constexpr UInt32 kFrames = 1024;

void Ignore(const MSHFFeatureFrame *) {}

/// Null for a layout that the mixer itself refuses.
AudioUnit MakeMixer(UInt32 channels, bool planar) {
    const AudioComponentDescription kind = {kAudioUnitType_Mixer,
                                            kAudioUnitSubType_MultiChannelMixer,
                                            kAudioUnitManufacturer_Apple, 0, 0};
    AudioUnit unit = nullptr;
    OSStatus status =
        AudioComponentInstanceNew(AudioComponentFindNext(nullptr, &kind), &unit);
    assert(status == noErr);
    const UInt32 bytes = sizeof(float) * (planar ? 1 : channels);
    const AudioStreamBasicDescription format = {
        48000,
        kAudioFormatLinearPCM,
        kAudioFormatFlagsNativeFloatPacked |
            (planar ? kAudioFormatFlagIsNonInterleaved : 0),
        bytes,
        1,
        bytes,
        channels,
        32,
        0};
    status = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Output, 0, &format, sizeof(format));
    if (status == kAudioUnitErr_FormatNotSupported) {
        AudioComponentInstanceDispose(unit);
        return nullptr;
    }
    assert(status == noErr);
    status = AudioUnitInitialize(unit);
    assert(status == noErr);
    return unit;
}

/// The waveform's peak after a second of a tone at half of full level.
float PeakFrom(AudioUnit unit, UInt32 channels, bool planar) {
    assert(IsEligibleUnit(unit));
    RegisterCandidate(unit);

    const UInt32 count = planar ? channels : 1;
    const UInt32 perBuffer = planar ? 1 : channels;
    std::vector<float> samples(channels * kFrames);
    std::vector<uint8_t> storage(sizeof(AudioBufferList) +
                                 count * sizeof(AudioBuffer));
    auto *buffers = reinterpret_cast<AudioBufferList *>(storage.data());
    buffers->mNumberBuffers = count;
    for (UInt32 index = 0; index < count; ++index) {
        const UInt32 size =
            static_cast<UInt32>(kFrames * perBuffer * sizeof(float));
        buffers->mBuffers[index] = {perBuffer, size,
                                    samples.data() + index * kFrames};
    }

    float peak = 0;
    UInt32 phase = 0;
    for (UInt32 block = 0; block < 48; ++block) {
        for (UInt32 frame = 0; frame < kFrames; ++frame, ++phase) {
            const float value = 0.5f * sinf(static_cast<float>(phase % 4800) * 0.05f);
            for (UInt32 channel = 0; channel < channels; ++channel) {
                samples[planar ? channel * kFrames + frame
                               : frame * channels + channel] = value;
            }
        }
        CaptureFromUnit(unit, 0, 0, kFrames, buffers);
        gNow += UINT64_C(1000000000) * kFrames / 48000;
        DrainAudioRing(gNow);
        MSHFFeatureFrame produced{};
        if (ProduceFeatureFrame(gNow, &produced)) {
            peak = 0;
            for (float value : produced.waveform) {
                peak = std::max(peak, fabsf(value));
            }
        }
    }

    // Start a silent block 13 frames before wrap, over previously audible data.
    const uint32_t offset = gCapture.sampleWrite.load() % kRingCapacity;
    uint32_t remaining = (2 * kRingCapacity - 13 - offset) % kRingCapacity;
    while (remaining) {
        const uint32_t frames = std::min(kFrames, remaining);
        CaptureFromUnit(unit, 0, 0, frames, buffers);
        DrainAudioRing(gNow);
        remaining -= frames;
    }
    assert(gCapture.sampleWrite.load() % kRingCapacity == kRingCapacity - 13);
    for (int i = 0; i < 3; ++i) {
        CaptureFromUnit(unit, 0, kAudioUnitRenderAction_OutputIsSilence, kFrames, buffers);
        DrainAudioRing(gNow);
    }
    for (float sample : gAnalyzer.rollingSamples) assert(sample == 0);
    CaptureFromUnit(unit, 0, 0, kFrames, buffers);
    DrainAudioRing(gNow);
    bool resumed = false;
    for (float sample : gAnalyzer.rollingSamples) resumed |= fabsf(sample) > 0.3f;
    assert(resumed);

    // A quantum that doesn't have the announced layout is left out.
    const uint64_t written = gCapture.sampleWrite.load();
    buffers->mBuffers[0].mDataByteSize -= 1;
    CaptureFromUnit(unit, 0, 0, kFrames, buffers);
    CaptureFromUnit(unit, 0, 0, kFrames, nullptr);
    CaptureFromUnit(unit, 1, 0, kFrames, buffers);
    assert(gCapture.sampleWrite.load() == written);

    CommitCandidateDeactivation(DeactivateCandidate(unit), true);
    AudioComponentInstanceDispose(unit);
    return peak;
}

/// A mono unit that comes later doesn't take over from the music, until that ends.
void CheckChoice() {
    AudioUnit music = MakeMixer(2, true), mono = MakeMixer(1, true);
    AudioUnit newer = MakeMixer(2, true);
    const auto isActive = [](AudioUnit unit) {
        return ActiveSourceOnControlQueue()->description.unit == unit;
    };
    RegisterCandidate(mono);
    assert(isActive(mono));
    RegisterCandidate(music);
    assert(isActive(music));
    CommitCandidateDeactivation(DeactivateCandidate(mono), false);
    RegisterCandidate(mono);
    assert(isActive(music));
    RegisterCandidate(newer);
    assert(isActive(newer));
    const CandidateRollback rollback = DeactivateCandidate(newer);
    assert(isActive(music));
    RestoreCandidate(rollback);
    assert(isActive(newer));
    for (AudioUnit unit : {newer, music}) {
        CommitCandidateDeactivation(DeactivateCandidate(unit), true);
    }
    assert(isActive(mono));
    CommitCandidateDeactivation(DeactivateCandidate(mono), true);
    assert(!ActiveSourceOnControlQueue());
    for (AudioUnit unit : {newer, music, mono}) {
        AudioComponentInstanceDispose(unit);
    }
}

} // namespace

int main(void) {
    gRuntime.serverInstanceID = 1;
    gRuntime.controlQueue = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
    __block int failures = 0;
    __block int layouts = 0;
    dispatch_sync(gRuntime.controlQueue, ^{
      if (!ConfigureInfrastructure()) {
          puts("Capture tests need UDP port 44333");
          failures = 1;
          return;
      }
      MSHFGetLocalServer()->subscribe(7, MSHFFeatureMaskAll, 30, 0, Ignore);
      CheckChoice();
      for (UInt32 channels : {1u, 2u, 4u, 6u}) {
          for (bool planar : {false, true}) {
              AudioUnit unit = MakeMixer(channels, planar);
              if (!unit) {
                  continue;
              }
              ++layouts;
              const float peak = PeakFrom(unit, channels, planar);
              if (!(peak > 0.3f && peak <= 1)) {
                  printf("%u channels, %s: peak %.2f\n", channels,
                         planar ? "one buffer each" : "interleaved", peak);
                  ++failures;
              }
          }
      }
    });
    if (failures == 0) {
        printf("Capture tests passed: %d layouts\n", layouts);
    }
    return failures;
}
