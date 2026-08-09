#include "ServerInternal.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace MSHFServer {

FeatureServerState gServer{};

namespace {

bool SameEndpoint(const sockaddr_in &left, const sockaddr_in &right) {
    return left.sin_family == right.sin_family &&
           left.sin_port == right.sin_port &&
           left.sin_addr.s_addr == right.sin_addr.s_addr;
}

Client *FindClient(uint64_t sessionID, const sockaddr_in &address) {
    for (Client &client : gClients) {
        if (client.used && client.sessionID == sessionID &&
            SameEndpoint(client.address, address)) {
            return &client;
        }
    }
    return nullptr;
}

Client *FindClientBySessionID(uint64_t sessionID) {
    for (Client &client : gClients) {
        if (client.used && client.sessionID == sessionID) {
            return &client;
        }
    }
    return nullptr;
}

void RecomputeClientConfiguration() {
    uint32_t mask = 0;
    uint16_t rate = 5;
    for (const Client &client : gClients) {
        if (client.used) {
            mask |= client.featureMask;
            rate = std::max(rate, client.featureRate);
        }
    }
    gRequestedFeatureMask = mask;
    uint16_t previousDrainRate = gDrainRate;
    uint16_t previousProductionRate = gProductionRate;
    gProductionRate = std::min<uint16_t>(std::max<uint16_t>(rate, 5), 60);
    gDrainRate = std::min<uint16_t>(
        std::max<uint16_t>(rate, kMinimumAnalysisRate), 60);
    if (gDrainRate != previousDrainRate ||
        gProductionRate != previousProductionRate) {
        MSHFResetFeaturePacer(&gProductionPacer);
        for (Client &client : gClients) {
            if (client.used) {
                MSHFResetFeaturePacer(&client.featurePacer);
            }
        }
    }

    if (gClientCount == 0) {
        dispatch_source_set_timer(gAnalysisTimer, DISPATCH_TIME_FOREVER,
                                  DISPATCH_TIME_FOREVER, 0);
    } else {
        uint64_t interval = NSEC_PER_SEC / gDrainRate;
        dispatch_source_set_timer(gAnalysisTimer,
                                  dispatch_time(DISPATCH_TIME_NOW, interval),
                                  interval, std::min<uint64_t>(interval / 10,
                                                               2 * NSEC_PER_MSEC));
    }
}

void EncodeFeaturePayload(uint8_t *payload, uint32_t mask,
                          const FeatureFrame &frame) {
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
        for (float value : frame.waveform) {
            MSHFWriteF32(cursor, value);
            cursor += sizeof(float);
        }
    }
    if (mask & MSHFFeatureMaskSpectrum) {
        for (float value : frame.spectrum) {
            MSHFWriteF32(cursor, value);
            cursor += sizeof(float);
        }
    }
}

bool SendPacket(const sockaddr_in &address, uint64_t sessionID, uint16_t type,
                const uint8_t *payload, uint16_t payloadLength) {
    uint8_t packet[MSHF_PROTOCOL_MAX_PACKET_SIZE];
    MSHFEncodeHeader(packet, type, payloadLength, sessionID,
                     gServerInstanceID, ++gServerDatagramSequence);
    if (payloadLength) {
        memcpy(packet + MSHF_PROTOCOL_HEADER_SIZE, payload, payloadLength);
    }
    ssize_t sent = sendto(gSocket, packet,
                          MSHF_PROTOCOL_HEADER_SIZE + payloadLength, 0,
                          reinterpret_cast<const sockaddr *>(&address),
                          sizeof(address));
    if (sent != (ssize_t)(MSHF_PROTOCOL_HEADER_SIZE + payloadLength)) {
        return false;
    }
    return true;
}

void StartCaptureForSubscribers() {
    Candidate *candidate = NewestInitializedCandidate();
    SourceDescription description{};
    if (!DescribeBestSource(candidate, &description)) {
        BeginTransition(nullptr);
        return;
    }

    CaptureSource *active = ActiveSourceOnControlQueue();
    if (!gTransitionScheduled && SourceMatchesDescription(active, description)) {
        gCaptureFaults.fetch_or(CaptureFaultWarmResume,
                                std::memory_order_release);
        gCaptureEnabled.store(true, std::memory_order_release);
        return;
    }
    BeginTransition(&description);
}

void ScheduleIdleExpiry(uint16_t graceSeconds) {
    uint64_t generation = ++gIdleGeneration;
    gCaptureEnabled.store(false, std::memory_order_release);
    gActivityAccumulator.Reset();
    gActivityGate.ResetInactive();
    gLastAudioNs = 0;
    if (graceSeconds == 0) {
        BeginTransition(nullptr);
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)graceSeconds * NSEC_PER_SEC),
                   gControlQueue, ^{
                     if (gClientCount == 0 && gIdleGeneration == generation) {
                         BeginTransition(nullptr);
                     }
                   });
}

void RemoveClient(Client *client) {
    if (!client || !client->used) {
        return;
    }
    uint16_t grace = 0;
    for (const Client &activeClient : gClients) {
        if (activeClient.used) {
            grace = std::max(grace, activeClient.graceSeconds);
        }
    }
    client->used = false;
    if (gClientCount) {
        --gClientCount;
    }
    if (gClientCount == 0) {
        ScheduleIdleExpiry(grace);
    }
    RecomputeClientConfiguration();
}

void HandleSubscribe(const sockaddr_in &address,
                     const MSHFPacketHeader &header, const uint8_t *payload) {
    if (header.payloadLength != MSHF_PROTOCOL_SUBSCRIBE_PAYLOAD_SIZE ||
        header.clientSessionID == 0) {
        return;
    }
    const uint8_t *cursor = payload;
    uint32_t mask = MSHFReadU32(cursor);
    cursor += sizeof(uint32_t);
    uint16_t rate = MSHFReadU16(cursor);
    cursor += sizeof(uint16_t);
    uint16_t grace = MSHFReadU16(cursor);
    if (mask == 0 || (mask & ~MSHFFeatureMaskAll) != 0 || rate < 5 ||
        rate > 60 || (grace != 0 && grace != 10)) {
        return;
    }

    Client *client = FindClientBySessionID(header.clientSessionID);
    if (client && header.sequence <= client->lastRequestSequence) {
        return;
    }
    bool firstSubscriber = gClientCount == 0;
    bool newClient = false;
    if (!client) {
        for (Client &slot : gClients) {
            if (!slot.used) {
                client = &slot;
                memset(client, 0, sizeof(*client));
                client->used = true;
                client->address = address;
                client->sessionID = header.clientSessionID;
                ++gClientCount;
                newClient = true;
                break;
            }
        }
    }
    if (!client) {
        return;
    }

    client->address = address;
    bool resetPacing = newClient || client->featureMask != mask ||
                       client->featureRate != rate;
    client->featureMask = mask;
    client->featureRate = rate;
    client->graceSeconds = grace;
    client->lastSeenNs = MonotonicNanoseconds();
    client->lastRequestSequence = header.sequence;
    if (resetPacing) {
        MSHFResetFeaturePacer(&client->featurePacer);
    }
    ++gIdleGeneration;
    if (firstSubscriber) {
        MSHFResetFeaturePacer(&gProductionPacer);
    }
    RecomputeClientConfiguration();
    if (firstSubscriber) {
        StartCaptureForSubscribers();
    }
}

void HandleDatagram(const uint8_t *packet, size_t length,
                    const sockaddr_in &address) {
    if (address.sin_family != AF_INET ||
        address.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        return;
    }

    MSHFPacketHeader header{};
    if (!MSHFDecodeHeader(packet, length, &header)) {
        return;
    }
    const uint8_t *payload = packet + MSHF_PROTOCOL_HEADER_SIZE;
    if (header.type == MSHFMessageTypeSubscribe) {
        HandleSubscribe(address, header, payload);
        return;
    }

    Client *client = FindClient(header.clientSessionID, address);
    if (!client ||
        (header.serverInstanceID != 0 &&
         header.serverInstanceID != gServerInstanceID) ||
        header.sequence <= client->lastRequestSequence) {
        return;
    }
    client->lastRequestSequence = header.sequence;
    client->lastSeenNs = MonotonicNanoseconds();

    if (header.type == MSHFMessageTypeUnsubscribe &&
        header.payloadLength == 0) {
        RemoveClient(client);
    }
}

void ReadSocket() {
    for (uint32_t count = 0; count < kMaximumDatagramsPerRead; ++count) {
        uint8_t packet[MSHF_PROTOCOL_MAX_PACKET_SIZE];
        sockaddr_in address{};
        socklen_t addressLength = sizeof(address);
        ssize_t received = recvfrom(gSocket, packet, sizeof(packet), 0,
                                    reinterpret_cast<sockaddr *>(&address),
                                    &addressLength);
        if (received < 0) {
            break;
        }
        if (received == 0 || addressLength != sizeof(address)) {
            continue;
        }
        HandleDatagram(packet, (size_t)received, address);
    }
}

void ExpireClients(uint64_t now) {
    uint16_t maximumGrace = 0;
    bool removed = false;
    for (Client &client : gClients) {
        if (client.used && now - client.lastSeenNs > kClientTimeoutNs) {
            maximumGrace = std::max(maximumGrace, client.graceSeconds);
            client.used = false;
            if (gClientCount) {
                --gClientCount;
            }
            removed = true;
        }
    }
    if (removed) {
        if (gClientCount == 0) {
            ScheduleIdleExpiry(maximumGrace);
        }
        RecomputeClientConfiguration();
    }
}

void SendFeatureFrames(const FeatureFrame &frame) {
    uint8_t waveformPayload[MSHF_PROTOCOL_MAX_PACKET_SIZE -
                            MSHF_PROTOCOL_HEADER_SIZE];
    uint8_t spectrumPayload[MSHF_PROTOCOL_MAX_PACKET_SIZE -
                            MSHF_PROTOCOL_HEADER_SIZE];
    uint8_t combinedPayload[MSHF_PROTOCOL_MAX_PACKET_SIZE -
                            MSHF_PROTOCOL_HEADER_SIZE];
    if (gRequestedFeatureMask & MSHFFeatureMaskWaveform) {
        EncodeFeaturePayload(waveformPayload, MSHFFeatureMaskWaveform, frame);
    }
    if (gRequestedFeatureMask & MSHFFeatureMaskSpectrum) {
        EncodeFeaturePayload(spectrumPayload, MSHFFeatureMaskSpectrum, frame);
    }
    if (gRequestedFeatureMask == MSHFFeatureMaskAll) {
        EncodeFeaturePayload(combinedPayload, MSHFFeatureMaskAll, frame);
    }

    for (Client &client : gClients) {
        if (!client.used ||
            !MSHFFeaturePacerShouldDeliver(&client.featurePacer,
                                           client.featureRate,
                                           gProductionRate)) {
            continue;
        }
        const uint8_t *payload = combinedPayload;
        if (client.featureMask == MSHFFeatureMaskWaveform) {
            payload = waveformPayload;
        } else if (client.featureMask == MSHFFeatureMaskSpectrum) {
            payload = spectrumPayload;
        }
        SendPacket(client.address, client.sessionID, MSHFMessageTypeFeature,
                   payload, MSHFFeaturePayloadLength(client.featureMask));
    }
}

void AnalysisTick() {
    uint64_t now = MonotonicNanoseconds();
    ExpireClients(now);
    if (gClientCount == 0) {
        return;
    }
    if (gRefreshRequested.exchange(false, std::memory_order_acq_rel)) {
        RefreshActiveSource();
    }
    DrainAudioRing(now);
    if (MSHFFeaturePacerShouldDeliver(&gProductionPacer, gProductionRate,
                                      gDrainRate)) {
        FeatureFrame frame{};
        if (ProduceFeatureFrame(now, &frame)) {
            SendFeatureFrames(frame);
        }
    }
}

bool ConfigureSocket() {
    gSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (gSocket < 0) {
        return false;
    }
    int flags = fcntl(gSocket, F_GETFL, 0);
    if (flags < 0 || fcntl(gSocket, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(gSocket);
        gSocket = -1;
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(MSHF_PROTOCOL_PORT);
    if (bind(gSocket, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) < 0) {
        close(gSocket);
        gSocket = -1;
        return false;
    }
    return true;
}

} // namespace

bool ConfigureInfrastructure() {
    if (!gControlQueue || !ConfigureDSP()) {
        return false;
    }

    __block bool configured = false;
    dispatch_sync(gControlQueue, ^{
      if (!ConfigureSocket()) {
          return;
      }

      int capturedSocket = gSocket;
      dispatch_source_t socketSource = dispatch_source_create(
          DISPATCH_SOURCE_TYPE_READ, capturedSocket, 0, gControlQueue);
      if (!socketSource) {
          close(capturedSocket);
          gSocket = -1;
          return;
      }

      dispatch_source_t analysisTimer = dispatch_source_create(
          DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gControlQueue);
      if (!analysisTimer) {
          dispatch_source_set_cancel_handler(socketSource, ^{
            close(capturedSocket);
          });
          dispatch_source_cancel(socketSource);
          dispatch_activate(socketSource);
          gSocket = -1;
          return;
      }

      gSocketSource = socketSource;
      gAnalysisTimer = analysisTimer;
      dispatch_source_set_event_handler(gSocketSource, ^{
        ReadSocket();
      });
      dispatch_source_set_cancel_handler(gSocketSource, ^{
        close(capturedSocket);
        if (gSocket == capturedSocket) {
            gSocket = -1;
        }
      });
      dispatch_source_set_event_handler(gAnalysisTimer, ^{
        AnalysisTick();
      });
      dispatch_source_set_cancel_handler(gAnalysisTimer, ^{
        // The handler runs on the control queue after any in-flight analysis
        // event, so the FFT setup cannot be destroyed while vDSP is using it.
        if (gFFTSetup) {
            vDSP_destroy_fftsetup(gFFTSetup);
            gFFTSetup = nullptr;
        }
      });
      dispatch_source_set_timer(gAnalysisTimer, DISPATCH_TIME_FOREVER,
                                DISPATCH_TIME_FOREVER, 0);
      dispatch_activate(gSocketSource);
      dispatch_activate(gAnalysisTimer);
      configured = true;
    });

    if (!configured) {
        if (gFFTSetup) {
            vDSP_destroy_fftsetup(gFFTSetup);
            gFFTSetup = nullptr;
        }
        return false;
    }
    return true;
}

} // namespace MSHFServer
