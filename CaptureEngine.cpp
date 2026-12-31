#include "ServerInternal.h"

#include <sched.h>
#include <unistd.h>

namespace MSHFServer {

CaptureEngineState gCapture{};

namespace {

Candidate *FindCandidate(AudioUnit unit) {
    for (Candidate &candidate : gCapture.candidates) {
        if (candidate.used && candidate.unit == unit) {
            return &candidate;
        }
    }
    return nullptr;
}

/// Channels in each buffer. Without interleaving, every channel has its own.
UInt32 ChannelsPerBuffer(const AudioStreamBasicDescription &format) {
    return format.mFormatFlags & kAudioFormatFlagIsNonInterleaved
               ? 1
               : format.mChannelsPerFrame;
}

bool DescribeSource(const Candidate &candidate, SourceDescription *description) {
    if (!candidate.initialized) {
        return false;
    }
    AudioStreamBasicDescription format = kProcessTapFormat;
    if (candidate.unit != kProcessTapUnit) {
        UInt32 formatSize = sizeof(format);
        if (AudioUnitGetProperty(candidate.unit, kAudioUnitProperty_StreamFormat,
                                 kAudioUnitScope_Output, 0, &format,
                                 &formatSize) != noErr ||
            format.mFormatID != kAudioFormatLinearPCM ||
            (format.mFormatFlags & kAudioFormatFlagIsFloat) == 0 ||
            format.mBitsPerChannel != 32 || format.mSampleRate <= 0 ||
            format.mChannelsPerFrame == 0 ||
            format.mBytesPerFrame != ChannelsPerBuffer(format) * sizeof(float)) {
            return false;
        }
    }
    *description = {candidate.unit, candidate.generation, format, true};
    return true;
}

uint64_t NextSourceGeneration() {
    gCapture.sourceGeneration =
        (gCapture.sourceGeneration + 1) & MSHFActiveSourceToken::kGenerationMask;
    if (gCapture.sourceGeneration == 0) {
        gCapture.sourceGeneration = 1;
    }
    return gCapture.sourceGeneration;
}

SourceDrainHandle CurrentDrainHandle() {
    if (!gCapture.drainingSource) {
        return {};
    }
    return {gCapture.drainingSource, gCapture.drainingSourceGeneration};
}

uint32_t SourceSlotIndex(const CaptureSource *source) {
    return static_cast<uint32_t>(source - gCapture.sourceSlots);
}

void QuarantineSource(SourceDrainHandle handle) {
    if (handle.source->sourceGeneration.load(std::memory_order_acquire) !=
        handle.sourceGeneration) {
        return;
    }
    const uint32_t slot = SourceSlotIndex(handle.source);
    gCapture.sourceQuarantined[slot] = true;
    gCapture.quarantinedGeneration[slot] = handle.sourceGeneration;
}

void ReapQuarantine(SourceDrainHandle handle) {
    const uint32_t slot = SourceSlotIndex(handle.source);
    if (gCapture.sourceQuarantined[slot] &&
        gCapture.quarantinedGeneration[slot] == handle.sourceGeneration &&
        (handle.source->gate.load(std::memory_order_acquire) &
         kGateCountMask) == 0) {
        gCapture.sourceQuarantined[slot] = false;
        gCapture.quarantinedGeneration[slot] = 0;
    }
}

CaptureSource *FindReusableSourceSlot(uint32_t *slotIndex) {
    for (uint32_t offset = 0; offset < kSourceSlotCount; ++offset) {
        const uint32_t candidateSlot =
            (gCapture.nextSourceSlot + offset) % kSourceSlotCount;
        CaptureSource *source = &gCapture.sourceSlots[candidateSlot];
        ReapQuarantine({source,
                        source->sourceGeneration.load(std::memory_order_acquire)});
        if (!gCapture.sourceQuarantined[candidateSlot] &&
            (source->gate.load(std::memory_order_acquire) &
             kGateCountMask) == 0) {
            *slotIndex = candidateSlot;
            return source;
        }
    }
    return nullptr;
}

void ResetCaptureState() {
    gCapture.sampleWrite.store(0, std::memory_order_relaxed);
    gCapture.sampleRead.store(0, std::memory_order_relaxed);
    gCapture.descriptorWrite.store(0, std::memory_order_relaxed);
    gCapture.descriptorRead.store(0, std::memory_order_relaxed);
    gCapture.captureFaults.store(0, std::memory_order_relaxed);
    // Source replacement is a PCM discontinuity, but not necessarily a
    // playback stop. Preserve an already-qualified activity latch so a short
    // AudioUnit teardown/recreation does not emit a false Silence frame. The
    // preserved last-audio timestamp still expires through the normal
    // activity gate when no replacement audio arrives.
    ResetDSPState(true);
}

bool PendingSourceStillValid() {
    if (!gCapture.pendingSource.valid) {
        return false;
    }
    Candidate *candidate = FindCandidate(gCapture.pendingSource.unit);
    return candidate && candidate->initialized &&
           candidate->generation == gCapture.pendingSource.candidateGeneration;
}

void ContinueTransition();

void ScheduleTransitionPoll(uint64_t delayNs) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 static_cast<int64_t>(delayNs)),
                   gRuntime.controlQueue, ^{
                     ContinueTransition();
                   });
}

/// Completes source publication after the previous gate reaches zero.
///
/// Threading: Serial control queue only.
/// Synchronization: Publishes a fully initialized immutable source slot with
/// one release-store to the active token. The render thread never waits.
void ContinueTransition() {
    if (!gCapture.transitionScheduled) {
        return;
    }
    if (gCapture.drainingSource &&
        (gCapture.drainingSource->gate.load(std::memory_order_acquire) &
         kGateCountMask) != 0) {
        const uint64_t elapsedNs =
            MonotonicNanoseconds() - gCapture.transitionStartNs;
        if (MSHFLifecyclePolicy::ShouldQuarantine(elapsedNs)) {
            QuarantineSource(CurrentDrainHandle());
            ScheduleTransitionPoll(MSHFLifecyclePolicy::kQuarantinePollNs);
        } else {
            ScheduleTransitionPoll(
                MSHFLifecyclePolicy::NextDelay(&gCapture.transitionBackoff));
        }
        return;
    }

    if (gCapture.drainingSource) {
        ReapQuarantine(CurrentDrainHandle());
    }

    uint32_t sourceSlot = 0;
    CaptureSource *source = nullptr;
    if (PendingSourceStillValid()) {
        source = FindReusableSourceSlot(&sourceSlot);
        if (!source) {
            ScheduleTransitionPoll(MSHFLifecyclePolicy::kQuarantinePollNs);
            return;
        }
    }

    ++gCapture.streamEpoch;
    ResetCaptureState();

    gCapture.drainingSource = nullptr;
    gCapture.drainingSourceGeneration = 0;
    gCapture.transitionScheduled = false;
    gCapture.transitionStartNs = 0;
    gCapture.transitionBackoff = {};
    if (!source) {
        gCapture.pendingSource = {};
        return;
    }

    gCapture.nextSourceSlot = (sourceSlot + 1) % kSourceSlotCount;
    uint64_t sourceGeneration = NextSourceGeneration();
    source->streamEpoch = gCapture.streamEpoch;
    source->description = gCapture.pendingSource;
    source->sourceGeneration.store(sourceGeneration,
                                   std::memory_order_release);
    source->gate.store(0, std::memory_order_release);
    gCapture.activeSourceToken.store(
        MSHFActiveSourceToken::Encode(sourceSlot, sourceGeneration),
        std::memory_order_release);
    gCapture.captureEnabled.store(ClientCountOnControlQueue() > 0,
                                  std::memory_order_release);
    gCapture.pendingSource = {};
}

/// The first two channels of a quantum. With only one, that one twice.
struct RenderedChannels {
    const float *left;
    const float *right;
    vDSP_Stride stride;
};

/// Finds them, unless the buffers aren't what the source announced.
bool FindChannels(const AudioStreamBasicDescription &format, UInt32 frames,
                  const AudioBufferList *buffers, RenderedChannels *channels) {
    const UInt32 perBuffer = ChannelsPerBuffer(format);
    if (!buffers || frames == 0 || frames > kMaximumQuantum ||
        buffers->mNumberBuffers != format.mChannelsPerFrame / perBuffer) {
        return false;
    }
    const AudioBuffer &first = buffers->mBuffers[0];
    const AudioBuffer &second =
        buffers->mBuffers[buffers->mNumberBuffers > 1 ? 1 : 0];
    for (const AudioBuffer *buffer : {&first, &second}) {
        if (buffer->mNumberChannels != perBuffer || !buffer->mData ||
            buffer->mDataByteSize < frames * perBuffer * sizeof(float)) {
            return false;
        }
    }
    channels->left = static_cast<const float *>(first.mData);
    channels->right =
        static_cast<const float *>(second.mData) + (perBuffer > 1 ? 1 : 0);
    channels->stride = perBuffer;
    return true;
}

/// Mixes part of a quantum down to one channel.
void WriteCapturedSegment(const RenderedChannels &channels, uint32_t sourceOffset,
                          float *destination, uint32_t frameCount, bool silence) {
    if (silence) {
        vDSP_vclr(destination, 1, frameCount);
        return;
    }
    const float half = 0.5f;
    const vDSP_Stride offset = sourceOffset * channels.stride;
    vDSP_vasm(channels.left + offset, channels.stride, channels.right + offset,
              channels.stride, &half, destination, 1, frameCount);
}

/// Copies one completed render quantum into the capture rings.
///
/// Threading: Called from an arbitrary AudioUnit real-time render thread.
/// Real-time constraints: Must not allocate, block, dispatch, log, query the
/// AudioUnit, touch Objective-C objects, or perform socket/FFT work.
/// Synchronization: The descriptor release-store publishes all sample writes.
/// Failure behavior: Drops the complete quantum and marks a discontinuity;
/// partial quanta are never published.
void CaptureRenderedAudio(const CaptureSource *source,
                          AudioUnitRenderActionFlags actionFlags,
                          UInt32 frames, const AudioBufferList *buffers) {
    RenderedChannels channels;
    if (!FindChannels(source->description.format, frames, buffers, &channels)) {
        gCapture.captureFaults.fetch_or(CaptureFaultInvalidBuffer,
                                std::memory_order_release);
        gCapture.refreshRequested.store(true, std::memory_order_release);
        return;
    }

    uint64_t descriptorWrite =
        gCapture.descriptorWrite.load(std::memory_order_relaxed);
    uint64_t descriptorRead =
        gCapture.descriptorRead.load(std::memory_order_acquire);
    uint64_t sampleWrite = gCapture.sampleWrite.load(std::memory_order_relaxed);
    uint64_t sampleRead = gCapture.sampleRead.load(std::memory_order_acquire);
    if (descriptorWrite - descriptorRead >= kDescriptorCapacity ||
        sampleWrite - sampleRead + frames > kRingCapacity) {
        gCapture.captureFaults.fetch_or(CaptureFaultRingOverrun,
                                std::memory_order_release);
        return;
    }

    bool silence =
        (actionFlags & kAudioUnitRenderAction_OutputIsSilence) != 0;
    uint32_t ringOffset = (uint32_t)(sampleWrite % kRingCapacity);
    uint32_t firstCount = std::min(frames, kRingCapacity - ringOffset);
    WriteCapturedSegment(channels, 0, gCapture.sampleRing + ringOffset, firstCount,
                         silence);
    if (firstCount < frames) {
        WriteCapturedSegment(channels, firstCount, gCapture.sampleRing,
                             frames - firstCount, silence);
    }

    QuantumDescriptor &descriptor =
        gCapture.descriptorRing[descriptorWrite % kDescriptorCapacity];
    descriptor.streamEpoch = source->streamEpoch;
    descriptor.sampleStart = sampleWrite;
    descriptor.frameCount = frames;
    descriptor.flags = silence ? QuantumFlagSilence : 0;
    gCapture.sampleWrite.store(sampleWrite + frames, std::memory_order_relaxed);
    gCapture.descriptorWrite.store(descriptorWrite + 1, std::memory_order_release);
}

} // namespace

bool IsEligibleUnit(AudioUnit unit) {
    AudioComponentDescription description{};
    return AudioComponentGetDescription(AudioComponentInstanceGetComponent(unit),
                                        &description) == noErr &&
           description.componentSubType == kAudioUnitSubType_MultiChannelMixer;
}

/// Admits one callback into a source slot unless teardown has closed its gate.
/// This operation is lock-free and never waits.
bool GateEnter(CaptureSource *source) {
    uint64_t value = source->gate.load(std::memory_order_acquire);
    while ((value & kGateClosed) == 0) {
        if ((value & kGateCountMask) == kGateCountMask) {
            return false;
        }
        if (source->gate.compare_exchange_weak(
                value, value + 1, std::memory_order_acquire,
                std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

/// Releases one render callback previously admitted by `GateEnter`.
void GateExit(CaptureSource *source) {
    source->gate.fetch_sub(1, std::memory_order_release);
}

/// Prevents new callbacks from entering while preserving the in-flight count.
void CloseGate(CaptureSource *source) {
    if (source) {
        source->gate.fetch_or(kGateClosed, std::memory_order_acq_rel);
    }
}

CaptureSource *SourceForToken(uint64_t token, uint64_t *generation) {
    uint32_t slotIndex = 0;
    uint64_t decodedGeneration = 0;
    if (!MSHFActiveSourceToken::Decode(token, kSourceSlotCount, &slotIndex,
                                       &decodedGeneration)) {
        return nullptr;
    }
    if (generation) {
        *generation = decodedGeneration;
    }
    return &gCapture.sourceSlots[slotIndex];
}

CaptureSource *ActiveSourceOnControlQueue() {
    uint64_t generation = 0;
    CaptureSource *source = SourceForToken(
        gCapture.activeSourceToken.load(std::memory_order_acquire), &generation);
    return source && source->sourceGeneration.load(std::memory_order_acquire) ==
                         generation
               ? source
               : nullptr;
}

bool WaitForSourceDrain(SourceDrainHandle handle) {
    if (!handle.source) {
        return true;
    }
    uint32_t yields = 0;
    const uint64_t startNs = MonotonicNanoseconds();
    MSHFLifecyclePolicy::Backoff backoff{};
    while (handle.source->sourceGeneration.load(std::memory_order_acquire) ==
               handle.sourceGeneration &&
           (handle.source->gate.load(std::memory_order_acquire) &
            kGateCountMask) != 0) {
        if (yields++ < MSHFLifecyclePolicy::kFastYieldCount) {
            sched_yield();
        } else {
            const uint64_t elapsedNs = MonotonicNanoseconds() - startNs;
            if (MSHFLifecyclePolicy::ShouldQuarantine(elapsedNs)) {
                RunControlSync(^{
                  QuarantineSource(handle);
                });
                return false;
            }
            const uint64_t delayNs =
                MSHFLifecyclePolicy::NextDelay(&backoff);
            usleep(static_cast<useconds_t>(
                std::max<uint64_t>(delayNs / 1000, 1)));
        }
    }
    return true;
}

/// The newest unit. One with a single channel only counts if none has more: next to a
/// stereo mix, it isn't the music.
bool DescribeBestSource(SourceDescription *description) {
    uint64_t bestRank = 0;
    for (const Candidate &candidate : gCapture.candidates) {
        SourceDescription found{};
        if (!candidate.used || !DescribeSource(candidate, &found)) {
            continue;
        }
        const uint64_t manyChannels = found.format.mChannelsPerFrame > 1 ? 1 : 0;
        const uint64_t rank = manyChannels << 63 | candidate.order;
        if (rank > bestRank) {
            bestRank = rank;
            *description = found;
        }
    }
    return bestRank != 0;
}

bool SameDescription(const SourceDescription &left,
                     const SourceDescription &right) {
    return left.valid == right.valid && left.unit == right.unit &&
           left.candidateGeneration == right.candidateGeneration &&
           memcmp(&left.format, &right.format, sizeof(left.format)) == 0;
}

/// Begins or retargets a source transition on the serial control queue.
/// The render thread is disabled before publication is cleared; quiescence is
/// observed asynchronously and never by waiting on the render thread.
SourceDrainHandle BeginTransition(const SourceDescription *description) {
    CaptureSource *active = ActiveSourceOnControlQueue();
    if (description) {
        if (!gCapture.transitionScheduled && active &&
            SameDescription(active->description, *description)) {
            gCapture.captureEnabled.store(ClientCountOnControlQueue() > 0,
                                  std::memory_order_release);
            return CurrentDrainHandle();
        }
        if (gCapture.transitionScheduled &&
            SameDescription(gCapture.pendingSource, *description)) {
            return CurrentDrainHandle();
        }
    } else if ((!gCapture.transitionScheduled && !active) ||
               (gCapture.transitionScheduled && !gCapture.pendingSource.valid)) {
        gCapture.captureEnabled.store(false, std::memory_order_release);
        return CurrentDrainHandle();
    }

    if (description) {
        gCapture.pendingSource = *description;
    } else {
        gCapture.pendingSource = {};
    }
    gCapture.captureEnabled.store(false, std::memory_order_release);
    uint64_t activeToken =
        gCapture.activeSourceToken.exchange(0, std::memory_order_acq_rel);
    uint64_t activeGeneration = 0;
    CaptureSource *publishedSource =
        SourceForToken(activeToken, &activeGeneration);
    SourceDrainHandle drainHandle{publishedSource, activeGeneration};
    if (publishedSource) {
        CloseGate(publishedSource);
        gCapture.drainingSource = publishedSource;
        gCapture.drainingSourceGeneration = activeGeneration;
    } else if (gCapture.transitionScheduled) {
        drainHandle = CurrentDrainHandle();
    }

    if (!gCapture.transitionScheduled) {
        gCapture.transitionScheduled = true;
        gCapture.transitionStartNs = MonotonicNanoseconds();
        gCapture.transitionBackoff = {};
        ContinueTransition();
    }
    return drainHandle;
}

void RegisterCandidate(AudioUnit unit) {
    Candidate *candidate = FindCandidate(unit);
    if (!candidate) {
        for (Candidate &slot : gCapture.candidates) {
            if (!slot.used) {
                candidate = &slot;
                *candidate = {};
                candidate->unit = unit;
                candidate->used = true;
                candidate->generation = ++gCapture.candidateGeneration;
                break;
            }
        }
    }
    if (!candidate || candidate->initialized) {
        return;
    }
    candidate->initialized = true;
    candidate->order = ++gCapture.candidateOrder;
    RefreshActiveSource();
}

void RequestRefreshForPropertyChange(AudioUnit unit) {
    if (FindCandidate(unit)) {
        gCapture.refreshRequested.store(true, std::memory_order_release);
    }
}

CandidateRollback DeactivateCandidate(AudioUnit unit) {
    Candidate *candidate = FindCandidate(unit);
    if (!candidate) {
        return {};
    }
    CandidateRollback rollback{candidate, *candidate, {}};
    SourceDrainHandle existingDrain{};
    if (gCapture.drainingSource && gCapture.drainingSource->description.unit == unit) {
        existingDrain = CurrentDrainHandle();
    } else {
        for (uint32_t slot = 0; slot < kSourceSlotCount; ++slot) {
            CaptureSource *source = &gCapture.sourceSlots[slot];
            if (gCapture.sourceQuarantined[slot] &&
                source->description.unit == unit) {
                existingDrain = {source,
                                 gCapture.quarantinedGeneration[slot]};
                break;
            }
        }
    }
    CaptureSource *active = ActiveSourceOnControlQueue();
    bool wasActive = active && active->description.unit == unit;
    candidate->initialized = false;
    candidate->generation = ++gCapture.candidateGeneration;

    if (wasActive || (gCapture.pendingSource.valid && gCapture.pendingSource.unit == unit)) {
        SourceDrainHandle newDrain = RefreshActiveSource();
        rollback.drainHandle = newDrain.source ? newDrain : existingDrain;
        return rollback;
    }
    rollback.drainHandle = existingDrain;
    return rollback;
}

void RestoreCandidate(const CandidateRollback &rollback) {
    if (!rollback.candidate) {
        return;
    }
    *rollback.candidate = rollback.previous;
    RefreshActiveSource();
}

void RestoreCandidateWithoutPublication(const CandidateRollback &rollback) {
    if (rollback.candidate) {
        *rollback.candidate = rollback.previous;
    }
}

void CommitCandidateDeactivation(const CandidateRollback &rollback,
                                 bool dispose) {
    if (!rollback.candidate || !dispose) {
        return;
    }
    uint64_t generation = rollback.candidate->generation;
    *rollback.candidate = {};
    rollback.candidate->generation = generation;
}

SourceDrainHandle RefreshActiveSource() {
    SourceDescription description{};
    return BeginTransition(DescribeBestSource(&description) ? &description : nullptr);
}

/// Forwards one quantum if its unit is the currently published source.
///
/// Threading and real-time constraints: As `CaptureRenderedAudio`.
void CaptureFromUnit(AudioUnit unit, UInt32 bus,
                     AudioUnitRenderActionFlags actionFlags, UInt32 frames,
                     const AudioBufferList *buffers) {
    if (bus != 0 || !gCapture.captureEnabled.load(std::memory_order_acquire)) {
        return;
    }
    uint64_t activeToken =
        gCapture.activeSourceToken.load(std::memory_order_acquire);
    uint64_t sourceGeneration = 0;
    CaptureSource *source = SourceForToken(activeToken, &sourceGeneration);
    if (!source || !GateEnter(source)) {
        return;
    }
    if (gCapture.activeSourceToken.load(std::memory_order_acquire) != activeToken ||
        source->sourceGeneration.load(std::memory_order_acquire) !=
            sourceGeneration ||
        !gCapture.captureEnabled.load(std::memory_order_acquire) ||
        source->description.unit != unit) {
        GateExit(source);
        return;
    }
    if (gCapture.writerBusy.test_and_set(std::memory_order_acquire)) {
        gCapture.captureFaults.fetch_or(CaptureFaultWriterBusy,
                                std::memory_order_release);
        GateExit(source);
        return;
    }
    CaptureRenderedAudio(source, actionFlags, frames, buffers);
    gCapture.writerBusy.clear(std::memory_order_release);
    GateExit(source);
}

/// Drains complete descriptors on the serial control queue and feeds the
/// rolling analyzer/activity gate. Faults flush pending PCM while preserving
/// the gate's latched state and breaking incomplete qualification evidence.
void DrainAudioRing(uint64_t now) {
    uint32_t captureFaults =
        gCapture.captureFaults.exchange(0, std::memory_order_acq_rel);
    if (captureFaults != 0) {
        uint64_t descriptorEnd =
            gCapture.descriptorWrite.load(std::memory_order_acquire);
        uint64_t descriptorStart =
            gCapture.descriptorRead.load(std::memory_order_relaxed);
        uint64_t sampleEnd = gCapture.sampleRead.load(std::memory_order_relaxed);
        if (descriptorEnd > descriptorStart) {
            const QuantumDescriptor &last =
                gCapture.descriptorRing[(descriptorEnd - 1) % kDescriptorCapacity];
            sampleEnd = last.sampleStart + last.frameCount;
        }
        gCapture.descriptorRead.store(descriptorEnd, std::memory_order_release);
        gCapture.sampleRead.store(sampleEnd, std::memory_order_release);
        gAnalyzer.rollingCount = 0;
        gAnalyzer.rollingWrite = 0;
        gAnalyzer.activityAccumulator.Reset();
        gAnalyzer.activityGate.BreakContinuity();
        gAnalyzer.lastAnalysisNs = 0;
        gAnalyzer.dspDiscontinuity = true;
        if (gAnalyzer.lastAudioNs) {
            gAnalyzer.activityGate.ObserveCaptureAge(now - gAnalyzer.lastAudioNs);
        }
        return;
    }

    CaptureSource *source = ActiveSourceOnControlQueue();
    double sampleRate = source ? source->description.format.mSampleRate : 0;
    uint64_t read = gCapture.descriptorRead.load(std::memory_order_relaxed);
    uint64_t write = gCapture.descriptorWrite.load(std::memory_order_acquire);
    bool received = false;
    while (read < write) {
        const QuantumDescriptor &descriptor =
            gCapture.descriptorRing[read % kDescriptorCapacity];
        if (descriptor.streamEpoch != gCapture.streamEpoch ||
            descriptor.frameCount > kMaximumQuantum) {
            gAnalyzer.activityAccumulator.Reset();
            gAnalyzer.activityGate.BreakContinuity();
            gAnalyzer.dspDiscontinuity = true;
        } else {
            if (descriptor.flags & QuantumFlagSilence) {
                AppendAudio(nullptr, descriptor.frameCount, sampleRate);
            } else {
                const uint32_t offset =
                    (uint32_t)(descriptor.sampleStart % kRingCapacity);
                const uint32_t first =
                    std::min(descriptor.frameCount, kRingCapacity - offset);
                AppendAudio(gCapture.sampleRing + offset, first, sampleRate);
                AppendAudio(gCapture.sampleRing, descriptor.frameCount - first,
                            sampleRate);
            }
            received = true;
        }
        gCapture.sampleRead.store(descriptor.sampleStart + descriptor.frameCount,
                          std::memory_order_release);
        ++read;
    }
    gCapture.descriptorRead.store(read, std::memory_order_release);
    if (received) {
        gAnalyzer.freshAudio = true;
        gAnalyzer.lastAudioNs = now;
    } else if (gAnalyzer.lastAudioNs) {
        gAnalyzer.activityGate.ObserveCaptureAge(now - gAnalyzer.lastAudioNs);
    }
}

} // namespace MSHFServer
