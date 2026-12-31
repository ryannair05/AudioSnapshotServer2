# AudioSnapshotServer2

AudioSnapshotServer2 is a capture and analysis service used by
Mitsuha Six on iOS 15 and newer. It captures the playing audio, reduces it to
waveform and spectrum features, and sends those features to local clients.

| iOS | Runs in | Captures |
|-----|---------|----------|
| 15-16 | `mediaserverd` | the observed output mix, by hooking AudioUnit |
| 17 | `audiomxd` | the same; mixing moved there from `mediaserverd` |
| 18+ | SpringBoard | the Now Playing app, through `ATAudioTap` |

How and why: [docs/audio-capture.md](docs/audio-capture.md).

- Transport is UDP on `127.0.0.1:44333` for out-of-process clients, or direct
  in-process delivery (`MSHFLocalServer`) when running inside SpringBoard on
  iOS 18+; multicast is not used.
- Raw PCM never leaves the capturing process.
- Clients are expected to refresh a lightweight lease every five seconds; the
  server expires a client after fifteen seconds without a refresh.
- Feature datagrams use the fixed little-endian `MSH2` protocol.
- Capture and FFT work stop when there are no subscribers.

On iOS 15-17 the captured stream is a system mix, not an isolated application
stream. Concurrent media, alerts, and system sounds can therefore appear together.

## Building

```sh
make package
```

Host tests and a probe for the device are on the
[`dev-tools`](https://github.com/ryannair05/AudioSnapshotServer2/tree/dev-tools) branch.
