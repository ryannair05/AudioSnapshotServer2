// Runs the real process tap against stand-ins for AudioToolbox, AVFAudio and
// MediaRemote, to break it in ways iOS doesn't announce.

#include "../ServerInternal.h"

#include <Foundation/NSObject.h>
#include <assert.h>
#include <stdio.h>

namespace {
int gPID = 42, gQueries, gCreated, gDisposed;
bool gRunning, gEnqueueFails, gStartFails;
AudioQueueInputCallbackBlock gCallback;
char gQueueStorage, gBufferStorage[3];
} // namespace

// Found in this program before the frameworks.
extern "C" {
extern const CFStringRef kMRMediaRemoteNowPlayingApplicationDidChangeNotification;
extern const CFStringRef kMRMediaRemoteNowPlayingApplicationIsPlayingDidChangeNotification;
const CFStringRef kMRMediaRemoteNowPlayingApplicationDidChangeNotification = CFSTR("app");
const CFStringRef kMRMediaRemoteNowPlayingApplicationIsPlayingDidChangeNotification =
    CFSTR("playing");
void MRMediaRemoteRegisterForNowPlayingNotifications(dispatch_queue_t) {}
void MRMediaRemoteGetNowPlayingApplicationPID(dispatch_queue_t, void (^handler)(int)) {
    ++gQueries;
    handler(gPID);
}

OSStatus AudioQueueNewInputWithDispatchQueue(AudioQueueRef *queue,
                                             const AudioStreamBasicDescription *, UInt32,
                                             dispatch_queue_t,
                                             AudioQueueInputCallbackBlock callback) {
    ++gCreated;
    gCallback = Block_copy(callback);
    *queue = reinterpret_cast<AudioQueueRef>(&gQueueStorage);
    return noErr;
}
OSStatus AudioQueueSetProperty(AudioQueueRef, AudioQueuePropertyID, const void *, UInt32) {
    return noErr;
}
OSStatus AudioQueueGetProperty(AudioQueueRef, AudioQueuePropertyID, void *value, UInt32 *) {
    *static_cast<UInt32 *>(value) = gRunning;
    return noErr;
}
OSStatus AudioQueueAllocateBuffer(AudioQueueRef, UInt32, AudioQueueBufferRef *buffer) {
    *buffer = reinterpret_cast<AudioQueueBufferRef>(gBufferStorage);
    return noErr;
}
OSStatus AudioQueueEnqueueBuffer(AudioQueueRef, AudioQueueBufferRef, UInt32,
                                 const AudioStreamPacketDescription *) {
    return gEnqueueFails ? kAudioQueueErr_EnqueueDuringReset : noErr;
}
OSStatus AudioQueueStart(AudioQueueRef, const AudioTimeStamp *) {
    gRunning = !gStartFails;
    return gStartFails ? kAudioQueueErr_CannotStart : noErr;
}
OSStatus AudioQueueStop(AudioQueueRef, Boolean) { return noErr; }
OSStatus AudioQueueDispose(AudioQueueRef, Boolean) {
    __atomic_add_fetch(&gDisposed, 1, __ATOMIC_SEQ_CST);
    return noErr;
}
}

@interface AVAudioFormat : NSObject
@end
@implementation AVAudioFormat
- (instancetype)initWithCommonFormat:(NSUInteger)format
                          sampleRate:(double)rate
                            channels:(uint32_t)channels
                         interleaved:(BOOL)interleaved {
    return [self init];
}
@end
@interface ATAudioTapDescription : NSObject
@end
@implementation ATAudioTapDescription
- (instancetype)initProcessTapWithFormat:(id)format PID:(int)pid {
    assert(format && pid == gPID);
    return [self init];
}
@end
@interface ATAudioTap : NSObject
@end
@implementation ATAudioTap
- (instancetype)initWithTapDescription:(id)description {
    return [self init];
}
@end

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

/// Hands the running tap a block of audio.
void DeliverBlock() {
    static float samples[1600];
    static const AudioTimeStamp time{};
    AudioStreamPacketDescription packet{};
    AudioQueueBuffer buffer(samples, sizeof(samples), &packet, 0);
    buffer.mAudioDataByteSize = sizeof(samples);
    gCallback(reinterpret_cast<AudioQueueRef>(&gQueueStorage), &buffer, &time, 0,
              nullptr);
}

} // namespace

int main(void) {
    gRuntime.controlQueue = dispatch_queue_create("test", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(gRuntime.controlQueue, &gQueueKey, &gQueueKey, nullptr);
    gRuntime.usesProcessTap = true;
    gServer.clients[0].used = true;
    gServer.clients[0].featureMask = MSHFFeatureMaskWaveform;
    gServer.clients[0].featureRate = gServer.tickRate = 30;
    gServer.clients[0].receiver = [](const MSHFFeatureFrame *) {};

    dispatch_sync(gRuntime.controlQueue, ^{
      StartProcessTap();
      assert(gCreated == 1 && gQueries == 1 && ActiveSourceOnControlQueue());

      // A working tap is left alone, without a question to MediaRemote.
      DeliverBlock();
      RestartProcessTapIfStopped();
      assert(gCreated == 1 && gQueries == 1);

      // It fails while the application plays on.
      gEnqueueFails = true;
      DeliverBlock();
      assert(!ActiveSourceOnControlQueue());
      gEnqueueFails = false;
      RestartProcessTapIfStopped();
      assert(gCreated == 2 && ActiveSourceOnControlQueue());

      // It stops without calling back, and the first new one doesn't start.
      gRunning = false;
      gStartFails = true;
      RestartProcessTapIfStopped();
      assert(gCreated == 3 && !ActiveSourceOnControlQueue());
      gStartFails = false;
      RestartProcessTapIfStopped();
      assert(gCreated == 4 && ActiveSourceOnControlQueue());

      // Nothing plays any more: only a notification can change that.
      gPID = 0;
      gRunning = false;
      RestartProcessTapIfStopped();
      const int queries = gQueries;
      RestartProcessTapIfStopped();
      assert(gCreated == 4 && gQueries == queries && !ActiveSourceOnControlQueue());

      // Nobody watches: nothing starts again.
      gPID = 42;
      StartProcessTap();
      assert(gCreated == 5);
      StopProcessTap();
      gRunning = false;
      RestartProcessTapIfStopped();
      assert(gCreated == 5 && !ActiveSourceOnControlQueue());
    });
    puts("Tap tests passed");
}
