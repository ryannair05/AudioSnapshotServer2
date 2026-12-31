#include "ServerInternal.h"

#include <stdlib.h>
#include <string.h>
#include <substrate.h>

namespace MSHFServer {

RuntimeState gRuntime{};

namespace {

OSStatus (*gOriginalAudioUnitRender)(AudioUnit, AudioUnitRenderActionFlags *,
                                     const AudioTimeStamp *, UInt32, UInt32,
                                     AudioBufferList *);
OSStatus (*gOriginalAudioUnitInitialize)(AudioUnit);
OSStatus (*gOriginalAudioUnitUninitialize)(AudioUnit);
OSStatus (*gOriginalAudioUnitSetProperty)(AudioUnit, AudioUnitPropertyID,
                                          AudioUnitScope, AudioUnitElement,
                                          const void *, UInt32);
OSStatus (*gOriginalAudioComponentInstanceDispose)(AudioComponentInstance);

/// Calls the original renderer first, then forwards only the currently
/// published source generation into the lock-free capture engine.
OSStatus HookedAudioUnitRender(AudioUnit unit,
                               AudioUnitRenderActionFlags *actionFlags,
                               const AudioTimeStamp *timestamp, UInt32 bus,
                               UInt32 frames, AudioBufferList *buffers) {
    OSStatus status = gOriginalAudioUnitRender(unit, actionFlags, timestamp, bus,
                                               frames, buffers);
    if (status == noErr) {
        CaptureFromUnit(unit, bus, actionFlags ? *actionFlags : 0, frames,
                        buffers);
    }
    return status;
}

OSStatus HookedAudioUnitInitialize(AudioUnit unit) {
    OSStatus status = gOriginalAudioUnitInitialize(unit);
    if (status == noErr && IsEligibleUnit(unit)) {
        RunControlSync(^{
          RegisterCandidate(unit);
        });
    }
    return status;
}

/// Takes a unit out of capture around the call that ends its life. Only a unit
/// that can be a candidate has to wait for the control queue.
template <typename Call>
OSStatus EndLifecycle(AudioUnit unit, bool dispose, Call original) {
    if (!IsEligibleUnit(unit)) {
        return original();
    }
    __block CandidateRollback rollback{};
    RunControlSync(^{
      rollback = DeactivateCandidate(unit);
    });
    if (!WaitForSourceDrain(rollback.drainHandle)) {
        // A wedged render callback owns the source storage. Keep the slot
        // quarantined and refuse destructive AudioUnit lifecycle work;
        // a later caller may retry after the gate count reaches zero.
        RunControlSync(^{
          RestoreCandidateWithoutPublication(rollback);
        });
        return kAudioUnitErr_CannotDoInCurrentContext;
    }
    const OSStatus status = original();
    RunControlSync(^{
      if (status != noErr) {
          RestoreCandidate(rollback);
      } else {
          CommitCandidateDeactivation(rollback, dispose);
      }
    });
    return status;
}

OSStatus HookedAudioUnitUninitialize(AudioUnit unit) {
    return EndLifecycle(unit, false, [unit] {
        return gOriginalAudioUnitUninitialize(unit);
    });
}

OSStatus HookedAudioComponentInstanceDispose(AudioComponentInstance instance) {
    return EndLifecycle((AudioUnit)instance, true, [instance] {
        return gOriginalAudioComponentInstanceDispose(instance);
    });
}

OSStatus HookedAudioUnitSetProperty(AudioUnit unit, AudioUnitPropertyID property,
                                    AudioUnitScope scope,
                                    AudioUnitElement element,
                                    const void *data, UInt32 dataSize) {
    OSStatus status = gOriginalAudioUnitSetProperty(unit, property, scope,
                                                    element, data, dataSize);
    if (status == noErr && property == kAudioUnitProperty_StreamFormat &&
        scope == kAudioUnitScope_Output && element == 0) {
        dispatch_async(gRuntime.controlQueue, ^{
          RequestRefreshForPropertyChange(unit);
        });
    }
    return status;
}

enum class Host { None, AudioDaemon, ProcessTap };

/// The injection filter names every process that captures on some iOS version.
/// Exactly one of them may own the server port:
///   iOS 15-16  mediaserverd
///   iOS 17     audiomxd, which took over mixing; mediaserverd still runs
///   iOS 18+    SpringBoard, which gained com.apple.coreaudio.app-tap in 18.0
Host CurrentHost() {
    const char *host = "mediaserverd";
    Host kind = Host::AudioDaemon;
    if (__builtin_available(iOS 18.0, *)) {
        host = "SpringBoard";
        kind = Host::ProcessTap;
    } else if (__builtin_available(iOS 17.0, *)) {
        host = "audiomxd";
    }
    return strcmp(getprogname(), host) == 0 ? kind : Host::None;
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
    MSHookFunction((void *)AudioComponentInstanceDispose,
                   (void *)&HookedAudioComponentInstanceDispose,
                   (void **)&gOriginalAudioComponentInstanceDispose);
}

} // namespace

uint64_t MonotonicNanoseconds() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

/// The queue carries its state's address, under that same address as the key.
bool IsControlQueue() {
    return dispatch_get_specific(&gRuntime) != nullptr;
}

void RunControlSync(dispatch_block_t block) {
    if (IsControlQueue()) {
        block();
    } else {
        dispatch_sync(gRuntime.controlQueue, block);
    }
}

__attribute__((constructor)) static void AudioSnapshotServerInitialize() {
    const Host host = CurrentHost();
    if (host == Host::None) {
        return;
    }
    gRuntime.usesProcessTap = host == Host::ProcessTap;
    arc4random_buf(&gRuntime.serverInstanceID, sizeof(gRuntime.serverInstanceID));
    gRuntime.controlQueue = dispatch_queue_create(
        "com.ryannair05.audiosnapshotserver2.control",
        dispatch_queue_attr_make_with_autorelease_frequency(
            DISPATCH_QUEUE_SERIAL, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM));
    dispatch_queue_set_specific(gRuntime.controlQueue, &gRuntime, &gRuntime,
                                nullptr);
    if (ConfigureInfrastructure() && !gRuntime.usesProcessTap) {
        InstallHooks();
    }
}

} // namespace MSHFServer
