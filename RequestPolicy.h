#ifndef MSHF_REQUEST_POLICY_H
#define MSHF_REQUEST_POLICY_H

#include "MSHFProtocol.h"

namespace MSHFRequestPolicy {

enum class Action : uint8_t {
    Reject = 0,
    Subscribe,
    Unsubscribe,
};

/// A client may outlive the server it first subscribed to, so the server instance
/// it last heard from is no reason to turn it away.
inline Action Classify(const MSHFPacketHeader &header) {
    if (header.type == MSHFMessageTypeSubscribe &&
        header.payloadLength == MSHF_PROTOCOL_SUBSCRIBE_PAYLOAD_SIZE) {
        return Action::Subscribe;
    }
    if (header.type == MSHFMessageTypeUnsubscribe && header.payloadLength == 0) {
        return Action::Unsubscribe;
    }
    return Action::Reject;
}

} // namespace MSHFRequestPolicy

#endif
