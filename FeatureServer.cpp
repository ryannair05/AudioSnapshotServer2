#include "ServerInternal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace MSHFServer {

FeatureServerState gServer{};

uint32_t ClientCountOnControlQueue() {
    uint32_t count = 0;
    for (const Client &client : gServer.clients) {
        count += client.used ? 1u : 0u;
    }
    return count;
}

namespace {

void ExpireClients(uint64_t now);

bool SameEndpoint(const sockaddr_in &left, const sockaddr_in &right) {
    return left.sin_family == right.sin_family &&
           left.sin_port == right.sin_port &&
           left.sin_addr.s_addr == right.sin_addr.s_addr;
}

Client *FindClient(uint64_t sessionID, const sockaddr_in &address) {
    for (Client &client : gServer.clients) {
        if (client.used && client.sessionID == sessionID &&
            SameEndpoint(client.address, address)) {
            return &client;
        }
    }
    return nullptr;
}

Client *FindClientBySessionID(uint64_t sessionID, bool local) {
    for (Client &client : gServer.clients) {
        if (client.used && client.sessionID == sessionID &&
            (client.receiver != nullptr) == local) {
            return &client;
        }
    }
    return nullptr;
}

/// The timer polls the rings the hooks fill. The tap announces its own blocks,
/// so there the timer only looks for their absence and for expired clients.
uint64_t TimerIntervalNs(uint32_t clientCount) {
    if (clientCount == 0) {
        return 0;
    }
    return gRuntime.usesProcessTap ? kTapWatchdogNs
                                   : NSEC_PER_SEC / gServer.tickRate;
}

void RecomputeClientConfiguration(bool notifyProcessTap = true) {
    uint32_t mask = 0;
    uint16_t rate = kMinimumTickRate;
    for (const Client &client : gServer.clients) {
        if (client.used) {
            mask |= client.featureMask;
            rate = std::max(rate, client.featureRate);
        }
    }
    const uint32_t previousMask = gServer.requestedFeatureMask;
    gServer.requestedFeatureMask = mask;
    if (MSHFFeatureDSP::SpectrumMaskChanged(
            previousMask, mask, MSHFFeatureMaskSpectrum)) {
        ResetSpectrumSmoothing();
    }
    const bool rateChanged = gServer.tickRate != rate;
    gServer.tickRate = rate;

    const uint32_t clientCount = ClientCountOnControlQueue();
    if (clientCount == 0) {
        MSHFResetSilencePacer(&gServer.silencePacer);
    } else if (notifyProcessTap && rateChanged && gRuntime.usesProcessTap) {
        StartProcessTap();
    }
    const uint64_t interval = TimerIntervalNs(clientCount);
    if (interval == gServer.timerIntervalNs) {
        return;
    }
    gServer.timerIntervalNs = interval;
    if (interval == 0) {
        dispatch_source_set_timer(gServer.analysisTimer, DISPATCH_TIME_FOREVER,
                                  DISPATCH_TIME_FOREVER, 0);
    } else {
        dispatch_source_set_timer(gServer.analysisTimer,
                                  dispatch_time(DISPATCH_TIME_NOW, interval),
                                  interval, interval / 5);
    }
}

void EncodeFeaturePayload(uint8_t *payload, uint32_t mask,
                          const MSHFFeatureFrame &frame) {
    uint8_t *cursor = payload;
    MSHFWriteU64(cursor, frame.streamEpoch);
    cursor += sizeof(uint64_t);
    MSHFWriteU32(cursor, mask);
    cursor += sizeof(uint32_t);
    MSHFWriteU32(cursor, frame.status);
    cursor += sizeof(uint32_t);
    MSHFWriteF32(cursor, frame.sampleRate);
    cursor += sizeof(float);
    MSHFWriteF32(cursor, frame.rms);
    cursor += sizeof(float);
    MSHFWriteF32(cursor, frame.peak);
    cursor += sizeof(float);

    if (mask & MSHFFeatureMaskWaveform) {
        MSHFWriteF32Array(cursor, frame.waveform, kFeatureCount);
        cursor += sizeof(frame.waveform);
    }
    if (mask & MSHFFeatureMaskSpectrum) {
        MSHFWriteF32Array(cursor, frame.spectrum, kFeatureCount);
    }
}

/// Completes the header in front of an encoded payload and sends the packet.
void SendFeaturePacket(const Client &client, uint8_t *packet) {
    const uint16_t payloadLength = MSHFFeaturePayloadLength(client.featureMask);
    const size_t length = MSHF_PROTOCOL_HEADER_SIZE + payloadLength;
    MSHFEncodeHeader(packet, MSHFMessageTypeFeature, payloadLength,
                     client.sessionID, gRuntime.serverInstanceID,
                     ++gServer.datagramSequence);
    sendto(gServer.socketDescriptor, packet, length, 0,
           reinterpret_cast<const sockaddr *>(&client.address),
           sizeof(client.address));
}

void StartCaptureForSubscribers() {
    if (gRuntime.usesProcessTap) {
        StartProcessTap();
        return;
    }
    SourceDescription description{};
    if (!DescribeBestSource(&description)) {
        BeginTransition(nullptr);
        return;
    }

    CaptureSource *active = ActiveSourceOnControlQueue();
    if (!gCapture.transitionScheduled && active &&
        SameDescription(active->description, description)) {
        gCapture.captureFaults.fetch_or(CaptureFaultWarmResume,
                                std::memory_order_release);
        gCapture.captureEnabled.store(true, std::memory_order_release);
        return;
    }
    BeginTransition(&description);
}

void ScheduleIdleExpiry(uint16_t graceSeconds) {
    uint64_t generation = ++gServer.idleGeneration;
    gCapture.captureEnabled.store(false, std::memory_order_release);
    gAnalyzer.activityAccumulator.Reset();
    gAnalyzer.activityGate.ResetInactive();
    gAnalyzer.lastAudioNs = 0;
    if (gRuntime.usesProcessTap) {
        StopProcessTap();
        return;
    }
    if (graceSeconds == 0) {
        BeginTransition(nullptr);
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)graceSeconds * NSEC_PER_SEC),
                   gRuntime.controlQueue, ^{
                     if (ClientCountOnControlQueue() == 0 &&
                         gServer.idleGeneration == generation) {
                         BeginTransition(nullptr);
                     }
                   });
}

void RemoveClient(Client *client) {
    client->used = false;
    if (ClientCountOnControlQueue() == 0) {
        ScheduleIdleExpiry(client->graceSeconds);
    }
    RecomputeClientConfiguration();
}

/// What a client asks for.
struct Subscription {
    uint64_t sessionID;
    uint32_t featureMask;
    uint16_t featureRate;
    uint16_t graceSeconds;

    bool IsValid() const {
        return sessionID != 0 && featureMask != 0 &&
               (featureMask & ~MSHFFeatureMaskAll) == 0 &&
               featureRate >= kMinimumRate && featureRate <= kMaximumRate &&
               (graceSeconds == 0 || graceSeconds == 10);
    }
};

/// Adds the client or updates what it gets, and starts capture for the first
/// one. Give `receiver` to a client in this process, `address` to any other.
void Subscribe(const Subscription &request, uint64_t requestSequence,
               const sockaddr_in &address, MSHFFrameReceiver receiver) {
    if (!request.IsValid()) {
        return;
    }
    const uint64_t now = MonotonicNanoseconds();
    // Reclaim expired fixed-capacity slots before reporting saturation.
    ExpireClients(now);
    Client *client =
        FindClientBySessionID(request.sessionID, receiver != nullptr);
    if (client && !receiver &&
        requestSequence <= client->lastRequestSequence) {
        return;
    }
    const bool firstSubscriber = ClientCountOnControlQueue() == 0;
    if (!client) {
        for (Client &slot : gServer.clients) {
            if (!slot.used) {
                client = &slot;
                *client = {};
                client->used = true;
                client->sessionID = request.sessionID;
                break;
            }
        }
    }
    if (!client) {
        return;
    }

    client->address = address;
    client->receiver = receiver;
    client->featureMask = request.featureMask;
    client->featureRate = request.featureRate;
    client->graceSeconds = request.graceSeconds;
    client->lastSeenNs = now;
    client->lastRequestSequence = requestSequence;
    ++gServer.idleGeneration;
    if (firstSubscriber) {
        MSHFResetSilencePacer(&gServer.silencePacer);
    }
    RecomputeClientConfiguration(!firstSubscriber);
    if (firstSubscriber) {
        StartCaptureForSubscribers();
    }
}

void HandlePacket(const uint8_t *packet, size_t length,
                  const sockaddr_in &address) {
    MSHFPacketHeader header{};
    if (!MSHFDecodeHeader(packet, length, &header)) {
        return;
    }
    switch (MSHFRequestPolicy::Classify(header)) {
    case MSHFRequestPolicy::Action::Subscribe: {
        const uint8_t *payload = packet + MSHF_PROTOCOL_HEADER_SIZE;
        Subscribe({header.clientSessionID, MSHFReadU32(payload),
                   MSHFReadU16(payload + 4), MSHFReadU16(payload + 6)},
                  header.sequence, address, nullptr);
        return;
    }
    case MSHFRequestPolicy::Action::Unsubscribe: {
        Client *client = FindClient(header.clientSessionID, address);
        if (client && header.sequence > client->lastRequestSequence) {
            RemoveClient(client);
        }
        return;
    }
    case MSHFRequestPolicy::Action::Reject:
        return;
    }
}

void SubscribeLocalClient(uint64_t sessionID, uint32_t mask, uint16_t rate,
                          uint16_t grace, MSHFFrameReceiver receiver) {
    Subscribe({sessionID, mask, rate, grace}, 0, sockaddr_in{}, receiver);
}

void UnsubscribeLocalClient(uint64_t sessionID) {
    Client *client = FindClientBySessionID(sessionID, true);
    if (client) {
        RemoveClient(client);
    }
}

void ReadSocket() {
    uint32_t count = 0;
    while (count < kMaximumDatagramsPerRead) {
        uint8_t packet[MSHF_PROTOCOL_MAX_PACKET_SIZE];
        sockaddr_in address{};
        socklen_t addressLength = sizeof(address);
        ssize_t received = recvfrom(gServer.socketDescriptor, packet, sizeof(packet), 0,
                                    reinterpret_cast<sockaddr *>(&address),
                                    &addressLength);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        ++count;
        // The socket is bound to the loopback address, so nothing comes from outside.
        HandlePacket(packet, (size_t)received, address);
    }
}

void ExpireClients(uint64_t now) {
    uint16_t maximumGrace = 0;
    bool removed = false;
    for (Client &client : gServer.clients) {
        if (client.used && !client.receiver &&
            now - client.lastSeenNs > kClientTimeoutNs) {
            maximumGrace = std::max(maximumGrace, client.graceSeconds);
            client.used = false;
            removed = true;
        }
    }
    if (removed) {
        if (ClientCountOnControlQueue() == 0) {
            ScheduleIdleExpiry(maximumGrace);
        }
        RecomputeClientConfiguration();
    }
}

/// Whether every tick is for this client. Pacing it would only drop the ticks that
/// come early.
bool TakesEveryTick(const Client &client) {
    return client.featureRate >= gServer.tickRate;
}

bool AnyClientIsDue(uint64_t now) {
    for (const Client &client : gServer.clients) {
        if (client.used &&
            (TakesEveryTick(client) ||
             MSHFFeaturePacerIsDue(&client.featurePacer, client.featureRate,
                                   now))) {
            return true;
        }
    }
    return false;
}

void SendFeatureFrames(MSHFFeatureFrame *frame, uint64_t now,
                       bool bypassRatePacing) {
    // One encoding for each feature mask in use.
    uint8_t packets[MSHFFeatureMaskAll + 1][MSHF_PROTOCOL_MAX_PACKET_SIZE];
    bool encoded[MSHFFeatureMaskAll + 1]{};
    for (Client &client : gServer.clients) {
        if (!client.used) {
            continue;
        }
        const bool due = MSHFFeaturePacerShouldDeliver(
            &client.featurePacer, client.featureRate, now);
        if (!due && !bypassRatePacing && !TakesEveryTick(client)) {
            continue;
        }
        if (client.receiver) {
            frame->presentFeatureMask = client.featureMask;
            client.receiver(frame);
            continue;
        }
        uint8_t *packet = packets[client.featureMask];
        if (!encoded[client.featureMask]) {
            encoded[client.featureMask] = true;
            EncodeFeaturePayload(packet + MSHF_PROTOCOL_HEADER_SIZE,
                                 client.featureMask, *frame);
        }
        SendFeaturePacket(client, packet);
    }
}

void DeliverIfDue(uint64_t now) {
    MSHFFeatureFrame frame{};
    if (!AnyClientIsDue(now) || !ProduceFeatureFrame(now, &frame)) {
        return;
    }
    const bool silence = (frame.status & MSHFFeatureStatusSilence) != 0;
    const MSHFSilencePacerDecision decision = MSHFSilencePacerShouldDeliver(
        &gServer.silencePacer, silence, now, MSHF_PROTOCOL_SILENCE_INTERVAL_NS);
    if (decision != MSHFSilencePacerSuppress) {
        SendFeatureFrames(&frame, now,
                          silence ||
                              decision == MSHFSilencePacerDeliverTransition);
    }
}

/// Runs for every timer tick. The process tap has its audio's own pace instead.
void AnalysisTick() {
    const uint64_t now = MonotonicNanoseconds();
    ExpireClients(now);
    if (ClientCountOnControlQueue() == 0) {
        return;
    }
    if (gRuntime.usesProcessTap) {
        RestartProcessTapIfStopped();
    }
    if (gCapture.refreshRequested.exchange(false, std::memory_order_acq_rel)) {
        RefreshActiveSource();
    }
    DrainAudioRing(now);
    DeliverIfDue(now);
}

bool ConfigureSocket() {
    gServer.socketDescriptor = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (gServer.socketDescriptor < 0) {
        return false;
    }
    int flags = fcntl(gServer.socketDescriptor, F_GETFL, 0);
    if (flags < 0 || fcntl(gServer.socketDescriptor, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(gServer.socketDescriptor);
        gServer.socketDescriptor = -1;
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(MSHF_PROTOCOL_PORT);
    if (bind(gServer.socketDescriptor, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) < 0) {
        close(gServer.socketDescriptor);
        gServer.socketDescriptor = -1;
        return false;
    }
    return true;
}

} // namespace

void ProcessTapSamplesOnControlQueue(const float *samples, uint32_t count) {
    const uint64_t now = MonotonicNanoseconds();
    ExpireClients(now);
    if (ClientCountOnControlQueue() == 0) {
        return;
    }
    AppendAudio(samples, count, kProcessTapFormat.mSampleRate);
    gAnalyzer.freshAudio = true;
    gAnalyzer.lastAudioNs = now;
    DeliverIfDue(now);
}

/// The process keeps all of this for as long as it runs. A tweak is never unloaded.
bool ConfigureInfrastructure() {
    if (!ConfigureDSP() || !ConfigureSocket()) {
        return false;
    }
    gServer.socketSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_READ, gServer.socketDescriptor, 0,
        gRuntime.controlQueue);
    dispatch_source_set_event_handler(gServer.socketSource, ^{
      ReadSocket();
    });
    gServer.analysisTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                   gRuntime.controlQueue);
    dispatch_source_set_event_handler(gServer.analysisTimer, ^{
      AnalysisTick();
    });
    dispatch_source_set_timer(gServer.analysisTimer, DISPATCH_TIME_FOREVER,
                              DISPATCH_TIME_FOREVER, 0);
    gRuntime.localServer = {gRuntime.controlQueue, SubscribeLocalClient,
                            UnsubscribeLocalClient};
    gRuntime.localServerReady.store(true, std::memory_order_release);
    dispatch_activate(gServer.socketSource);
    dispatch_activate(gServer.analysisTimer);
    return true;
}

} // namespace MSHFServer

extern "C" __attribute__((visibility("default"))) const MSHFLocalServer *
MSHFGetLocalServer(void) {
    if (!MSHFServer::gRuntime.localServerReady.load(
            std::memory_order_acquire)) {
        return nullptr;
    }
    return &MSHFServer::gRuntime.localServer;
}
