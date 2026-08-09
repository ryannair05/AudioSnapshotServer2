#include "../MSHFProtocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

bool SendRequest(int socketDescriptor, const sockaddr_in &server,
                 uint16_t type, uint64_t sessionID,
                 uint64_t serverInstanceID, uint64_t sequence,
                 const uint8_t *payload, uint16_t payloadLength) {
    uint8_t packet[MSHF_PROTOCOL_MAX_PACKET_SIZE] = {};
    MSHFEncodeHeader(packet, type, payloadLength, sessionID,
                     serverInstanceID, sequence);
    if (payloadLength) {
        memcpy(packet + MSHF_PROTOCOL_HEADER_SIZE, payload, payloadLength);
    }
    ssize_t sent = sendto(socketDescriptor, packet,
                          MSHF_PROTOCOL_HEADER_SIZE + payloadLength, 0,
                          reinterpret_cast<const sockaddr *>(&server),
                          sizeof(server));
    return sent == (ssize_t)(MSHF_PROTOCOL_HEADER_SIZE + payloadLength);
}

} // namespace

int main(void) {
    int socketDescriptor = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socketDescriptor < 0) {
        perror("socket");
        return 2;
    }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socketDescriptor, reinterpret_cast<const sockaddr *>(&local),
             sizeof(local)) < 0) {
        perror("bind");
        close(socketDescriptor);
        return 2;
    }

    sockaddr_in server{};
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server.sin_port = htons(MSHF_PROTOCOL_PORT);

    uint64_t sessionID = 0;
    arc4random_buf(&sessionID, sizeof(sessionID));
    if (!sessionID) {
        sessionID = 1;
    }
    uint64_t requestSequence = 1;
    uint8_t subscribe[MSHF_PROTOCOL_SUBSCRIBE_PAYLOAD_SIZE] = {};
    uint8_t *subscribeCursor = subscribe;
    MSHFWriteU32(subscribeCursor, MSHFFeatureMaskAll);
    subscribeCursor += sizeof(uint32_t);
    MSHFWriteU16(subscribeCursor, 30);
    subscribeCursor += sizeof(uint16_t);
    MSHFWriteU16(subscribeCursor, 0);
    if (!SendRequest(socketDescriptor, server, MSHFMessageTypeSubscribe,
                     sessionID, 0, requestSequence++, subscribe,
                     sizeof(subscribe))) {
        perror("subscribe");
        close(socketDescriptor);
        return 2;
    }

    uint64_t serverInstanceID = 0;
    bool receivedFeature = false;
    for (unsigned attempt = 0; attempt < 8 && !receivedFeature; ++attempt) {
        pollfd descriptor{socketDescriptor, POLLIN, 0};
        int result = poll(&descriptor, 1, 1000);
        if (result < 0) {
            perror("poll");
            break;
        }
        if (result == 0) {
            continue;
        }

        uint8_t packet[MSHF_PROTOCOL_MAX_PACKET_SIZE] = {};
        sockaddr_in source{};
        socklen_t sourceLength = sizeof(source);
        ssize_t length = recvfrom(
            socketDescriptor, packet, sizeof(packet), 0,
            reinterpret_cast<sockaddr *>(&source), &sourceLength);
        MSHFPacketHeader header{};
        if (length <= 0 || sourceLength != sizeof(source) ||
            source.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
            source.sin_port != htons(MSHF_PROTOCOL_PORT) ||
            !MSHFDecodeHeader(packet, (size_t)length, &header) ||
            header.type != MSHFMessageTypeFeature ||
            header.clientSessionID != sessionID ||
            header.serverInstanceID == 0 ||
            header.payloadLength < MSHF_PROTOCOL_FEATURE_PREFIX_SIZE) {
            continue;
        }

        const uint8_t *payload = packet + MSHF_PROTOCOL_HEADER_SIZE;
        const uint8_t *cursor = payload;
        uint64_t epoch = MSHFReadU64(cursor);
        cursor += sizeof(uint64_t);
        uint32_t mask = MSHFReadU32(cursor);
        cursor += sizeof(uint32_t);
        uint32_t status = MSHFReadU32(cursor);
        cursor += sizeof(uint32_t);
        float sampleRate = MSHFReadF32(cursor);
        cursor += sizeof(float);
        float rms = MSHFReadF32(cursor);
        cursor += sizeof(float);
        float peak = MSHFReadF32(cursor);
        uint16_t expectedLength = MSHFFeaturePayloadLength(mask);
        if (expectedLength == 0 || header.payloadLength != expectedLength) {
            continue;
        }
        printf("feature server=%llu sequence=%llu epoch=%llu mask=0x%x "
               "status=0x%x rate=%.0f rms=%.6f peak=%.6f\n",
               serverInstanceID = header.serverInstanceID, header.sequence,
               epoch, mask, status, sampleRate, rms, peak);
        receivedFeature = true;
    }

    SendRequest(socketDescriptor, server, MSHFMessageTypeUnsubscribe,
                sessionID, serverInstanceID, requestSequence, nullptr, 0);
    close(socketDescriptor);
    if (!receivedFeature) {
        fprintf(stderr, "no MSH2 feature received within 8 seconds\n");
        return 1;
    }
    return 0;
}
