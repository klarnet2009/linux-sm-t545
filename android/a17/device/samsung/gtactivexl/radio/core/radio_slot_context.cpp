// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Shared slot context and QMI->RadioError mapping
#include <t545radio/radio_slot_context.h>

namespace t545::radio {

RadioError qmiToRadioError(const qmi::Response& resp) {
    if (resp.transport != qmi::TransportError::kOk) {
        switch (resp.transport) {
            case qmi::TransportError::kServiceDown:
                return RadioError::RADIO_NOT_AVAILABLE;
            case qmi::TransportError::kTimeout:
                return RadioError::INTERNAL_ERR;
            case qmi::TransportError::kCancelled:
                return RadioError::CANCELLED;
            case qmi::TransportError::kInvalidArg:
                return RadioError::INVALID_ARGUMENTS;
            default:
                return RadioError::GENERIC_FAILURE;
        }
    }
    if (!resp.msg.hasResult()) return RadioError::INVALID_RESPONSE;
    if (resp.msg.qmiResult() == 0) return RadioError::NONE;

    switch (resp.msg.qmiError()) {
        case 0:
            return RadioError::NONE;
        case 12:  // QMI_ERR_INCORRECT_PIN
            return RadioError::PASSWORD_INCORRECT;
        case 14:  // QMI_ERR_NO_SIM
        case 37:  // QMI_ERR_UIM_UNINITIALIZED
            return RadioError::SIM_ABSENT;
        case 16:  // QMI_ERR_NO_ENTRY
        case 52:  // QMI_ERR_INFO_UNAVAILABLE
            return RadioError::NO_SUCH_ENTRY;
        case 17:  // QMI_ERR_MISSING_ARG
        case 48:  // QMI_ERR_INVALID_ARG
            return RadioError::INVALID_ARGUMENTS;
        case 35:  // QMI_ERR_PIN_BLOCKED
        case 36:  // QMI_ERR_PIN_PERM_BLOCKED
            return RadioError::SIM_PUK2;
        case 60:  // QMI_ERR_INVALID_OPERATION
        case 82:  // QMI_ERR_OP_DEVICE_UNSUPPORTED
        case 94:  // QMI_ERR_NOT_SUPPORTED
            return RadioError::REQUEST_NOT_SUPPORTED;
        case 70:  // QMI_ERR_DEVICE_IN_USE
            return RadioError::DEVICE_IN_USE;
        case 71:  // QMI_ERR_ABORTED
            return RadioError::ABORTED;
        default:
            return RadioError::MODEM_ERR;
    }
}

RadioSlotContext::RadioSlotContext(std::shared_ptr<qmi::QmiHub> hub) : hub_(std::move(hub)) {}

void RadioSlotContext::setRadioState(RadioState state) {
    const auto prev = radio_state_.exchange(state);
    if (prev == state) return;
    std::vector<RadioStateListener> snap;
    {
        std::lock_guard<std::mutex> l(mu_);
        snap = radio_listeners_;
    }
    for (auto& cb : snap) {
        if (cb) cb(state);
    }
}

void RadioSlotContext::setSimPresence(SimPresence presence) {
    const auto prev = sim_presence_.exchange(presence);
    if (prev == presence) return;
    std::vector<SimPresenceListener> snap;
    {
        std::lock_guard<std::mutex> l(mu_);
        snap = sim_listeners_;
    }
    for (auto& cb : snap) {
        if (cb) cb(presence);
    }
}

void RadioSlotContext::addRadioStateListener(RadioStateListener cb) {
    std::lock_guard<std::mutex> l(mu_);
    radio_listeners_.push_back(std::move(cb));
}

void RadioSlotContext::addSimPresenceListener(SimPresenceListener cb) {
    std::lock_guard<std::mutex> l(mu_);
    sim_listeners_.push_back(std::move(cb));
}

}  // namespace t545::radio
