# AGENTS.md

This branch, `dev-tools`, is `master` plus `Tests`, their GitHub workflow, the synchronization notes and this file. Change everything else on `master`, then
`git switch dev-tools && git merge master`. Never merge it into `master`.

## Build and test

- Package: `make package`
- Host tests: `make -C Tests clean test`. `DeliveryTests` runs the whole engine with its own clock, `CaptureTests`
  captures from real mixer units.
- Target process: `mediaserverd` on iOS 15-16, `audiomxd` on iOS 17, SpringBoard on
  iOS 18 or newer (`ProcessTapSource.cpp`, no hooks). `CurrentHost()` picks exactly one.
  Read `docs/audio-capture.md` before changing where or how audio is captured.
- Canonical protocol header: `MSHFProtocol.h`. Keep the libmitsuha6 copy
  byte-for-byte identical.

## Implementation language

- Keep production code in C++17 `.cpp` and `.h` files.
- Hook functions directly with `MSHookFunction`; do not introduce Logos,
  `.xm`, or Objective-C source files. Reach Objective-C classes through the runtime, as
  `ProcessTapSource.cpp` does.
- Clang Blocks are allowed for libdispatch callbacks; the target is compiled
  with `-fblocks`.

## Real-time contract

The AudioUnit render hook (iOS 15–17) may validate immutable state, enter the source gate,
copy/downmix into the fixed rings, publish atomically, and return. It must not
allocate, block, dispatch, log, query properties, access Objective-C objects,
perform FFT work, or perform socket I/O. Preserve the active token, generation,
gate quiescence, and complete-quantum publication invariants.

On iOS 18+, `ProcessTapSource.cpp` runs an `AudioQueue` (`ATAudioTap`) directly
on the serial control queue. `MPCProcessAudioTap` is no fallback for it: inside, it
is the same tap.

Lifecycle, property refresh, analysis, clients, and sockets belong to the
serial control queue. Failed startup must install no hooks. Keep MSH2 loopback
only and never transmit raw PCM.

## Keep

- Two source slots with generation tokens: that the pointers stay stable is part of correctness.
- Fixed arrays and linear scans for candidates, clients and features.
- Synchronous teardown with its bounded backoff and quarantine. Never reuse a slot whose gate is still held.

`objective-c-synchronization-knowledge-pack.md` has the dispatch and lock rules that are easy to get wrong.

## Device validation

1. Build/install with Theos and restart the target process for that iOS version.
2. Start local playback, then run the compiled `Tests/DeviceProbe` on-device.
3. Confirm a nonzero server instance, stream epoch, 44.1/48 kHz sample rate,
   and changing waveform/spectrum values. The `SystemMix` status bit tells the hooks (set)
   from the process tap (clear).
4. Repeat across speaker, Bluetooth/AirPods, and live route changes.
5. Verify capture/FFT stop after the final client and that the target process remains
   stable through rapid subscriber churn and restarts.

Use `DeviceProbe`, host tests, and observed process stability for diagnostics.
