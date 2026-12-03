// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Frozen shared slot context & AIDL response helper
// Owned by Module A (core); consumed by Modules A, B, and C.
#pragma once

#include <aidl/android/hardware/radio/RadioError.h>
#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <aidl/android/hardware/radio/RadioResponseInfo.h>
#include <aidl/android/hardware/radio/RadioResponseType.h>
#include <aidl/android/hardware/radio/modem/RadioState.h>
#include <android/binder_interface_utils.h>
#include <t545radio/qmi_core.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace t545::radio {

using ::aidl::android::hardware::radio::RadioError;
using ::aidl::android::hardware::radio::RadioIndicationType;
using ::aidl::android::hardware::radio::RadioResponseInfo;
using ::aidl::android::hardware::radio::RadioResponseType;
using ::aidl::android::hardware::radio::modem::RadioState;

inline RadioResponseInfo makeResponseInfo(int32_t serial, RadioError error = RadioError::NONE) {
    RadioResponseInfo info{};
    info.type = RadioResponseType::SOLICITED;
    info.serial = serial;
    info.error = error;
    return info;
}

// Translates a QMI transport/protocol result into an Android RadioError.
RadioError qmiToRadioError(const qmi::Response& resp);

enum class SimPresence : uint8_t {
    kUnknown = 0,
    kAbsent = 1,
    kPresent = 2,
    kError = 3,
};

class RadioSlotContext {
  public:
    explicit RadioSlotContext(std::shared_ptr<qmi::QmiHub> hub);

    std::shared_ptr<qmi::QmiHub> qmiHub() const { return hub_; }

    RadioState radioState() const { return radio_state_.load(); }
    void setRadioState(RadioState state);

    SimPresence simPresence() const { return sim_presence_.load(); }
    void setSimPresence(SimPresence presence);

    // Optional observer for cross-module events (e.g., RadioConfig notified on SIM change,
    // RadioData tearing down PDNs on RadioState::OFF / UNAVAILABLE).
    using RadioStateListener = std::function<void(RadioState)>;
    using SimPresenceListener = std::function<void(SimPresence)>;
    void addRadioStateListener(RadioStateListener cb);
    void addSimPresenceListener(SimPresenceListener cb);

  private:
    std::shared_ptr<qmi::QmiHub> hub_;
    std::atomic<RadioState> radio_state_{RadioState::UNAVAILABLE};
    std::atomic<SimPresence> sim_presence_{SimPresence::kUnknown};
    mutable std::mutex mu_;
    std::vector<RadioStateListener> radio_listeners_;
    std::vector<SimPresenceListener> sim_listeners_;
};

// Module B factory functions (implemented in data_sms/)
std::shared_ptr<ndk::ICInterface> createRadioData(std::shared_ptr<RadioSlotContext> ctx);
std::shared_ptr<ndk::ICInterface> createRadioMessaging(std::shared_ptr<RadioSlotContext> ctx);

// Module C factory function (implemented in voice/)
std::shared_ptr<ndk::ICInterface> createRadioVoice(std::shared_ptr<RadioSlotContext> ctx);

}  // namespace t545::radio
