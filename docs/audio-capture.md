# Where the audio comes from

The server runs inside a system process. Which one depends on the iOS version, and exactly one may own the port.
`CurrentHost()` in `Tweak.cpp` decides; the injection filter has to name all three.

| iOS | Process | Source | Why |
|-----|---------|--------|-----|
| 15-16 | `mediaserverd` | AudioUnit hooks, system mix | mixing happens there |
| 17 | `audiomxd` | AudioUnit hooks, system mix | mixing moved; `mediaserverd` still runs, so the filter alone is not enough |
| 18+ | SpringBoard | process tap, the Now Playing app only | SpringBoard got the tap entitlement in 18.0 |

**Run on:** the hooks on iOS 15.1, the tap on 27.2.1. iOS 16 and 17 have never been run. In `audiomxd` the hooks were only
tried on 27.2.1, where they worked. What speaks for them on 16 and 17, read in the firmware of 16.5 and 17.0:

- AudioToolbox mixes in `MESubmixGraph`, with the `aumx`/`mcmx` unit that the hooks look for. It starts it with
  `AudioUnitInitialize` and renders it with `AudioUnitRender`.
- In 17.0 to 17.7, launchd gives AudioQueue and RemoteIO to `audiomxd` if the feature flag `CoreAudioServices/audiomxd` is on.
  It is: a flag in the phase `FeatureComplete` counts as on without saying `Enabled`.
- `audiomxd` has `com.apple.security.network.server`, as `mediaserverd` does, so it may open the port.

An audio daemon loads the tweak only when it starts, and a respring doesn't restart it. `layout/DEBIAN/postinst` does, up to
iOS 17.

A mixer's output can have any number of channels: one for a mono speaker, more than two elsewhere. The first two are
captured. If there are several mixers, the newest with at least two channels is the source.

## The process tap

iOS draws its own small waveform (Dynamic Island, lock screen player) from `ATAudioTap`, and so can we:

```
MRUWaveformController    MediaControls
MPCAudioSpectrumAnalyzer MediaPlaybackCore
MPCProcessAudioTap       MediaPlaybackCore
ATAudioTap + AudioQueue  AudioToolbox        <- ProcessTapSource.cpp, served by audiomxd
```

- `ProcessTapSource.cpp` creates an `ATAudioTapDescription` (`initProcessTapWithFormat:PID:`) and `ATAudioTap`
  (`initWithTapDescription:`) attached via `AudioQueueSetProperty(queue, 'qtob', tapObj, sizeof(tapObj))` to an
  `AudioQueueNewInputWithDispatchQueue` targeting the serial control queue, so there is no
  extra thread and no copy into the rings.
- There is no fallback. `MPCProcessAudioTap` makes the same tap with the same `'qtob'` property and queue flags (read in
  18.5's code), so where one is refused, so is the other.
- One block is one tick, as long as the fastest client's rate asks for and at most 100 ms: 1600 frames for 30 Hz. Don't
  round the length to a power of two. Blocks still arrive unevenly, in steps of the hardware's 1024-frame buffer; the
  client's motion doesn't depend on when they come.
- In-process clients (SpringBoard) get `MSHFFeatureFrame` through `MSHFLocalServer` by function call, without MSH2
  packets, a socket or a lease.
- **Only the process that taps needs entitlements,** not the app that plays: `com.apple.coreaudio.app-tap`,
  `com.apple.coreaudio.private.SystemWideTap` and `com.apple.private.audio.interprocess-tap`. Apps such as Spotify can't
  tap, so they stay clients of this server.
- It does not depend on the Dynamic Island. It works on an iPhone 14 firmware, which has none.

SpringBoard has all three from the release of 18.0 on, and none of them in 17.6.1 (read from firmware). The classes are older
than that, so finding `ATAudioTap` doesn't mean that capture is allowed.
`MediaRemoteUI` has the entitlement on 16.4 and later. Hosting the server there might replace the daemon hooks on 16-17.
Nobody has tried.

## How it fits the engine

The tap registers as one more candidate under the placeholder `kProcessTapUnit`, which is never passed to AudioToolbox.
Unlike the hooks, its `AudioQueue` runs directly on the serial control queue and feeds the analyzer without the capture
rings; epochs, analysis, and the protocol are shared by both sources. The tap exists only while there are subscribers,
and is made again when the Now Playing PID changes.

## Telling which source answered

A server left running in an old process keeps the port, and the new one then gives up silently. Look at the status in
`DeviceProbe`, on the `dev-tools` branch: `SystemMix` (`0x10`) is set by the hooks and never by the tap. After changing the host process, restart
the old one too.
