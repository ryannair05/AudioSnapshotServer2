# AGENTS.md

## Build and test

- Package: `make package`
- Pure helper tests: `make -C Tests clean test`
- Target process: `mediaserverd` on iOS 15 or newer.
- Canonical protocol header: `MSHFProtocol.h`. Keep the libmitsuha6 copy
  byte-for-byte identical.

## Implementation language

- Keep production code in C++17 `.cpp` and `.h` files.
- Hook functions directly with `MSHookFunction`; do not introduce Logos,
  `.xm`, or Objective-C source files.
- Clang Blocks are allowed for libdispatch callbacks; the target is compiled
  with `-fblocks`.

## Real-time contract

The AudioUnit render hook may validate immutable state, enter the source gate,
copy/downmix into the fixed rings, publish atomically, and return. It must not
allocate, block, dispatch, log, query properties, access Objective-C objects,
perform FFT work, or perform socket I/O. Preserve the active token, generation,
gate quiescence, and complete-quantum publication invariants.

Lifecycle, property refresh, analysis, clients, and sockets belong to the
serial control queue. Failed startup must install no hooks. Keep MSH2 loopback
only and never transmit raw PCM.

## Device validation

1. Build/install with Theos and restart `mediaserverd`.
2. Start local playback, then run the compiled `Tests/DeviceProbe` on-device.
3. Confirm a nonzero server instance, stream epoch, 44.1/48 kHz sample rate,
   and changing waveform/spectrum values.
4. Repeat across speaker, Bluetooth/AirPods, and live route changes.
5. Verify capture/FFT stop after the final client and that mediaserverd remains
   stable through rapid subscriber churn and restarts.

Use `DeviceProbe`, host tests, and observed process stability for diagnostics.
