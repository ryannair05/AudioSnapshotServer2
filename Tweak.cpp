#include "ServerInternal.h"

#include <stdlib.h>
#include <substrate.h>
#include <unistd.h>

namespace MSHFServer {

RuntimeState gRuntime{};

namespace {

void *kControlQueueIdentity = &kControlQueueIdentity;

OSStatus (*gOriginalAudioUnitRender)(AudioUnit, AudioUnitRenderActionFlags *,
                                     const AudioTimeStamp *, UInt32, UInt32,
                                     AudioBufferList *);
OSStatus (*gOriginalAudioUnitInitialize)(AudioUnit);
OSStatus (*gOriginalAudioUnitUninitialize)(AudioUnit);
OSStatus (*gOriginalAudioUnitSetProperty)(AudioUnit, AudioUnitPropertyID,
                                          AudioUnitScope, AudioUnitElement,
                                          const void *, UInt32);
OSStatus (*gOriginalAudioComponentInstanceNew)(AudioComponent,
                                               AudioComponentInstance *);
OSStatus (*gOriginalAudioComponentInstanceDispose)(AudioComponentInstance);

/// Calls the original renderer first, then forwards only the currently
/// published source generation into the lock-free capture engine.
OSStatus HookedAudioUnitRender(AudioUnit unit,
                               AudioUnitRenderActionFlags *actionFlags,
                               const AudioTimeStamp *timestamp, UInt32 bus,
                               UInt32 frames, AudioBufferList *buffers) {
    OSStatus status = gOriginalAudioUnitRender(unit, actionFlags, timestamp, bus,
                                               frames, buffers);
    if (status != noErr || !gCaptureEnabled.load(std::memory_order_acquire)) {
        return status;
    }

    uint64_t activeToken =
        gActiveSourceToken.load(std::memory_order_acquire);
    uint64_t sourceGeneration = 0;
    CaptureSource *source = SourceForToken(activeToken, &sourceGeneration);
    if (!source) {
        return status;
    }
    if (!GateEnter(source)) {
        return status;
    }
    if (gActiveSourceToken.load(std::memory_order_acquire) != activeToken ||
        source->sourceGeneration.load(std::memory_order_acquire) !=
            sourceGeneration ||
        !gCaptureEnabled.load(std::memory_order_acquire)) {
        GateExit(source);
        return status;
    }
    if (source->unit != unit || source->bus != bus) {
        GateExit(source);
        return status;
    }
    if (gWriterBusy.test_and_set(std::memory_order_acquire)) {
        gCaptureFaults.fetch_or(CaptureFaultWriterBusy,
                                std::memory_order_release);
        GateExit(source);
        return status;
    }

    AudioUnitRenderActionFlags flags = actionFlags ? *actionFlags : 0;
    CaptureRenderedAudio(source, flags, frames, buffers);
    gWriterBusy.clear(std::memory_order_release);
    GateExit(source);
    return status;
}

OSStatus HookedAudioComponentInstanceNew(AudioComponent component,
                                         AudioComponentInstance *instance) {
    OSStatus status = gOriginalAudioComponentInstanceNew(component, instance);
    if (status == noErr && instance && *instance) {
        AudioUnit unit = (AudioUnit)*instance;
        RunControlSync(^{
          RegisterCandidate(unit, false);
        });
    }
    return status;
}

OSStatus HookedAudioUnitInitialize(AudioUnit unit) {
    OSStatus status = gOriginalAudioUnitInitialize(unit);
    if (status == noErr && unit) {
        RunControlSync(^{
          RegisterCandidate(unit, true);
        });
    }
    return status;
}

OSStatus HookedAudioUnitUninitialize(AudioUnit unit) {
    __block CandidateRollback rollback{};
    if (unit) {
        RunControlSync(^{
          rollback = DeactivateCandidate(unit);
        });
        WaitForSourceDrain(rollback.drainHandle);
    }
    OSStatus status = gOriginalAudioUnitUninitialize(unit);
    if (rollback.candidate) {
        RunControlSync(^{
          if (status != noErr) {
              RestoreCandidate(rollback);
          } else {
              CommitCandidateDeactivation(rollback, false);
          }
        });
    }
    return status;
}

OSStatus HookedAudioComponentInstanceDispose(AudioComponentInstance instance) {
    AudioUnit unit = (AudioUnit)instance;
    __block CandidateRollback rollback{};
    if (unit) {
        RunControlSync(^{
          rollback = DeactivateCandidate(unit);
        });
        WaitForSourceDrain(rollback.drainHandle);
    }
    OSStatus status = gOriginalAudioComponentInstanceDispose(instance);
    if (rollback.candidate) {
        RunControlSync(^{
          if (status != noErr) {
              RestoreCandidate(rollback);
          } else {
              CommitCandidateDeactivation(rollback, true);
          }
        });
    }
    return status;
}

bool PropertyAffectsCapturedFormat(AudioUnitPropertyID property,
                                   AudioUnitScope scope,
                                   AudioUnitElement element) {
    return element == 0 &&
           ((property == kAudioUnitProperty_StreamFormat &&
             scope == kAudioUnitScope_Output) ||
            (property == kAudioUnitProperty_MaximumFramesPerSlice &&
             scope == kAudioUnitScope_Global));
}

OSStatus HookedAudioUnitSetProperty(AudioUnit unit, AudioUnitPropertyID property,
                                    AudioUnitScope scope,
                                    AudioUnitElement element,
                                    const void *data, UInt32 dataSize) {
    OSStatus status = gOriginalAudioUnitSetProperty(unit, property, scope,
                                                    element, data, dataSize);
    if (status == noErr && unit &&
        PropertyAffectsCapturedFormat(property, scope, element)) {
        dispatch_async(gControlQueue, ^{
          RequestRefreshForPropertyChange(unit);
        });
    }
    return status;
}

void InstallHooks() {
    MSHookFunction((void *)AudioUnitRender, (void *)&HookedAudioUnitRender,
                   (void **)&gOriginalAudioUnitRender);
    MSHookFunction((void *)AudioUnitInitialize,
                   (void *)&HookedAudioUnitInitialize,
                   (void **)&gOriginalAudioUnitInitialize);
    MSHookFunction((void *)AudioUnitUninitialize,
                   (void *)&HookedAudioUnitUninitialize,
                   (void **)&gOriginalAudioUnitUninitialize);
    MSHookFunction((void *)AudioUnitSetProperty,
                   (void *)&HookedAudioUnitSetProperty,
                   (void **)&gOriginalAudioUnitSetProperty);
    MSHookFunction((void *)AudioComponentInstanceNew,
                   (void *)&HookedAudioComponentInstanceNew,
                   (void **)&gOriginalAudioComponentInstanceNew);
    MSHookFunction((void *)AudioComponentInstanceDispose,
                   (void *)&HookedAudioComponentInstanceDispose,
                   (void **)&gOriginalAudioComponentInstanceDispose);
}

} // namespace

uint64_t MonotonicNanoseconds() {
    uint64_t ticks = mach_continuous_time();
    __uint128_t scaled = (__uint128_t)ticks * gTimebase.numer;
    return (uint64_t)(scaled / gTimebase.denom);
}

bool IsControlQueue() {
    return dispatch_get_specific(gControlQueueKey) == gControlQueueKey;
}

void RunControlSync(dispatch_block_t block) {
    if (IsControlQueue()) {
        block();
    } else {
        dispatch_sync(gControlQueue, block);
    }
}

__attribute__((constructor)) static void AudioSnapshotServerInitialize() {
    if (mach_timebase_info(&gTimebase) != KERN_SUCCESS ||
        gTimebase.denom == 0) {
        return;
    }
    arc4random_buf(&gServerInstanceID, sizeof(gServerInstanceID));
    if (gServerInstanceID == 0) {
        gServerInstanceID = 1;
    }

    gControlQueue = dispatch_queue_create(
        "com.ryannair05.audiosnapshotserver2.control", DISPATCH_QUEUE_SERIAL);
    if (!gControlQueue) {
        return;
    }
    gControlQueueKey = kControlQueueIdentity;
    dispatch_queue_set_specific(gControlQueue, gControlQueueKey,
                                gControlQueueKey, nullptr);
    if (!ConfigureInfrastructure()) {
#if !OS_OBJECT_USE_OBJC
        dispatch_release(gControlQueue);
#endif
        gControlQueue = nullptr;
        gControlQueueKey = nullptr;
        return;
    }

    InstallHooks();
}

__attribute__((destructor)) static void AudioSnapshotServerDeinitialize() {
    gCaptureEnabled.store(false, std::memory_order_release);
    uint64_t activeToken =
        gActiveSourceToken.exchange(0, std::memory_order_acq_rel);
    CaptureSource *source = SourceForToken(activeToken);
    CloseGate(source);
    if (gAnalysisTimer) {
        dispatch_source_cancel(gAnalysisTimer);
    } else if (gFFTSetup) {
        // A configured timer owns normal FFT teardown through its cancel
        // handler. This fallback is only for partial startup.
        vDSP_destroy_fftsetup(gFFTSetup);
        gFFTSetup = nullptr;
    }
    if (gSocketSource) {
        dispatch_source_cancel(gSocketSource);
    } else if (gSocket >= 0) {
        close(gSocket);
        gSocket = -1;
    }
}

} // namespace MSHFServer
