#include "ServerInternal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

// Capture without a daemon: AudioToolbox's ATAudioTap on an AudioQueue
// targeting the serial control queue hands SpringBoard the playing
// application's samples directly without an intermediate thread or ring copy.
//
// iOS has had these classes since 15.0 or earlier, but only since 18.0 may
// SpringBoard use them (com.apple.coreaudio.app-tap). MediaPlaybackCore's
// MPCProcessAudioTap is no alternative: it does the same with the same classes.

namespace MSHFServer {

namespace {

using PIDHandler = void (^)(int);
using GetNowPlayingPID = void (*)(dispatch_queue_t, PIDHandler);
using RegisterForNotifications = void (*)(dispatch_queue_t);

constexpr AudioQueuePropertyID kAudioQueuePropertyTapObject = 'qtob';
constexpr UInt32 kAudioQueueTapFlags = 0x800;
constexpr uint32_t kAudioQueueBufferCount = 3;
constexpr unsigned long kAVAudioPCMFormatFloat32 = 1;

// Control queue only.
struct TapState {
    bool wanted = false;
    uint64_t queryGeneration = 0;
    uint64_t tapGeneration = 0;
    /// The application to capture, also while its tap is lost, or 0.
    int pid = 0;
    int refreshRate = 0;
    AudioQueueRef audioQueue = nullptr;
    dispatch_queue_t teardownQueue = nullptr;
    GetNowPlayingPID getNowPlayingPID = nullptr;
};

TapState gTap;

template <typename Result, typename... Arguments>
Result Send(id receiver, const char *selector, Arguments... arguments) {
    return reinterpret_cast<Result (*)(id, SEL, Arguments...)>(objc_msgSend)(
        receiver, sel_registerName(selector), arguments...);
}

/// Makes an object the caller owns. Nil arguments give nil.
template <typename... Arguments>
id Create(const char *className, const char *initializer, Arguments... arguments) {
    return Send<id>(
        Send<id>(reinterpret_cast<id>(objc_getClass(className)), "alloc"),
        initializer, arguments...);
}

void DestroyTap() {
    ++gTap.tapGeneration;
    if (gTap.audioQueue) {
        AudioQueueRef oldQueue = gTap.audioQueue;
        gTap.audioQueue = nullptr;
        // Stop/dispose off the control queue on a serial queue so a queued
        // callback block cannot deadlock and rapid teardowns stay ordered.
        dispatch_async(gTap.teardownQueue, ^{
          AudioQueueStop(oldQueue, true);
          AudioQueueDispose(oldQueue, true);
        });
    }
    CandidateRollback rollback = DeactivateCandidate(kProcessTapUnit);
    CommitCandidateDeactivation(rollback, true);
}

bool IsTapRunning() {
    UInt32 running = 0;
    UInt32 size = sizeof(running);
    return gTap.audioQueue &&
           AudioQueueGetProperty(gTap.audioQueue, kAudioQueueProperty_IsRunning,
                                 &running, &size) == noErr &&
           running != 0;
}

/// Makes `queue` record the application's output instead of the microphone, and
/// starts it.
bool StartTapQueue(AudioQueueRef queue, int pid, uint32_t framesPerBuffer) {
    id format = Create("AVAudioFormat",
                       "initWithCommonFormat:sampleRate:channels:interleaved:",
                       kAVAudioPCMFormatFloat32, kProcessTapFormat.mSampleRate,
                       static_cast<uint32_t>(kProcessTapFormat.mChannelsPerFrame),
                       static_cast<signed char>(true));
    id description = Create("ATAudioTapDescription",
                            "initProcessTapWithFormat:PID:", format, pid);
    id tap = Create("ATAudioTap", "initWithTapDescription:", description);
    Send<void>(format, "release");
    Send<void>(description, "release");
    if (!tap) {
        return false;
    }
    OSStatus status = AudioQueueSetProperty(queue, kAudioQueuePropertyTapObject,
                                            tap, sizeof(tap));
    Send<void>(tap, "release");

    const UInt32 bytes = framesPerBuffer * kProcessTapFormat.mBytesPerFrame;
    for (uint32_t index = 0; status == noErr && index < kAudioQueueBufferCount;
         ++index) {
        AudioQueueBufferRef buffer = nullptr;
        status = AudioQueueAllocateBuffer(queue, bytes, &buffer);
        if (status == noErr) {
            status = AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
        }
    }
    return status == noErr && AudioQueueStart(queue, nullptr) == noErr;
}

void CreateTap(int pid, int refreshRate) {
    const uint64_t generation = ++gTap.tapGeneration;
    AudioQueueRef queue = nullptr;
    const OSStatus status = AudioQueueNewInputWithDispatchQueue(
        &queue, &kProcessTapFormat, kAudioQueueTapFlags, gRuntime.controlQueue,
        ^(AudioQueueRef inAQ, AudioQueueBufferRef inBuffer,
          const AudioTimeStamp *, UInt32,
          const AudioStreamPacketDescription *) {
          if (generation != gTap.tapGeneration) {
              return;
          }
          ProcessTapSamplesOnControlQueue(
              static_cast<const float *>(inBuffer->mAudioData),
              inBuffer->mAudioDataByteSize / kProcessTapFormat.mBytesPerFrame);
          // The last client may have left meanwhile, and its tap with it.
          if (generation == gTap.tapGeneration &&
              AudioQueueEnqueueBuffer(inAQ, inBuffer, 0, nullptr) != noErr) {
              DestroyTap();
          }
        });
    if (status != noErr) {
        return;
    }
    // One block is one tick, however odd its length.
    const uint32_t frames = static_cast<uint32_t>(
        std::lround(kProcessTapFormat.mSampleRate / refreshRate));
    if (!StartTapQueue(queue, pid, frames)) {
        AudioQueueDispose(queue, true);
        return;
    }
    gTap.audioQueue = queue;
    gTap.refreshRate = refreshRate;
    RegisterCandidate(kProcessTapUnit);
}

void UpdateTap() {
    if (!gTap.wanted) {
        return;
    }
    const uint64_t generation = ++gTap.queryGeneration;
    gTap.getNowPlayingPID(gRuntime.controlQueue, ^(int pid) {
      const int refreshRate = gServer.tickRate;
      if (!gTap.wanted || gTap.queryGeneration != generation ||
          (gTap.pid == pid && gTap.refreshRate == refreshRate &&
           IsTapRunning())) {
          return;
      }
      DestroyTap();
      gTap.pid = pid;
      if (pid > 0) {
          CreateTap(pid, refreshRate);
      }
    });
}

void NowPlayingChanged(CFNotificationCenterRef, void *, CFStringRef,
                       const void *, CFDictionaryRef) {
    dispatch_async(gRuntime.controlQueue, ^{
      UpdateTap();
    });
}

/// Looks MediaRemote up in SpringBoard, which always has it loaded. Linking it would
/// load it into the audio daemons of iOS 15-17, too.
void PrepareTap() {
    if (gTap.getNowPlayingPID) {
        return;
    }
    gTap.getNowPlayingPID = reinterpret_cast<GetNowPlayingPID>(
        dlsym(RTLD_DEFAULT, "MRMediaRemoteGetNowPlayingApplicationPID"));
    gTap.teardownQueue = dispatch_queue_create(
        "com.ryannair05.audiosnapshotserver2.tap-teardown",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                QOS_CLASS_UTILITY, 0));
    reinterpret_cast<RegisterForNotifications>(
        dlsym(RTLD_DEFAULT, "MRMediaRemoteRegisterForNowPlayingNotifications"))(
        gRuntime.controlQueue);
    for (const char *symbol :
         {"kMRMediaRemoteNowPlayingApplicationDidChangeNotification",
          "kMRMediaRemoteNowPlayingApplicationIsPlayingDidChangeNotification"}) {
        CFNotificationCenterAddObserver(
            CFNotificationCenterGetLocalCenter(), &gTap, NowPlayingChanged,
            *static_cast<CFStringRef *>(dlsym(RTLD_DEFAULT, symbol)), nullptr,
            CFNotificationSuspensionBehaviorDeliverImmediately);
    }
}

} // namespace

void StartProcessTap() {
    PrepareTap();
    gTap.wanted = true;
    UpdateTap();
}

/// A tap that fails or stops while the application plays on isn't announced.
void RestartProcessTapIfStopped() {
    if (gTap.pid > 0 && !IsTapRunning()) {
        UpdateTap();
    }
}

void StopProcessTap() {
    if (!gTap.wanted) {
        return;
    }
    gTap.wanted = false;
    DestroyTap();
}

} // namespace MSHFServer
