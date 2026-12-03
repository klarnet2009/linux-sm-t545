// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioConfig/default implementation (AIDL V4)
#define LOG_TAG "t545-radio-config"

#include "RadioConfig.h"

#include <aidl/android/hardware/radio/sim/CardStatus.h>
#include <log/log.h>

namespace t545::radio {

namespace cfg = ::aidl::android::hardware::radio::config;
namespace sim = ::aidl::android::hardware::radio::sim;

RadioConfig::RadioConfig(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    ctx_->addSimPresenceListener([this](SimPresence) {
        if (auto i = indication()) {
            i->simSlotsStatusChanged(RadioIndicationType::UNSOLICITED, buildSlotStatus());
        }
    });
}

std::shared_ptr<cfg::IRadioConfigResponse> RadioConfig::response() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return resp_;
}

std::shared_ptr<cfg::IRadioConfigIndication> RadioConfig::indication() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return ind_;
}

std::vector<cfg::SimSlotStatus> RadioConfig::buildSlotStatus() const {
    cfg::SimSlotStatus slot{};
    switch (ctx_->simPresence()) {
        case SimPresence::kPresent:
            slot.cardState = sim::CardStatus::STATE_PRESENT;
            break;
        case SimPresence::kError:
            slot.cardState = sim::CardStatus::STATE_ERROR;
            break;
        default:
            slot.cardState = sim::CardStatus::STATE_ABSENT;
            break;
    }
    slot.supportedMepMode = cfg::MultipleEnabledProfilesMode::NONE;
    cfg::SimPortInfo port{};
    port.logicalSlotId = 0;
    port.portActive = true;
    slot.portInfo.push_back(std::move(port));
    return {std::move(slot)};
}

::ndk::ScopedAStatus RadioConfig::setResponseFunctions(
        const std::shared_ptr<cfg::IRadioConfigResponse>& radioConfigResponse,
        const std::shared_ptr<cfg::IRadioConfigIndication>& radioConfigIndication) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        resp_ = radioConfigResponse;
        ind_ = radioConfigIndication;
    }
    ALOGI("IRadioConfig response functions registered");
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getHalDeviceCapabilities(int32_t serial) {
    if (auto r = response()) {
        r->getHalDeviceCapabilitiesResponse(makeResponseInfo(serial), /*modemReducedFeatureSet1=*/false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getNumOfLiveModems(int32_t serial) {
    if (auto r = response()) {
        r->getNumOfLiveModemsResponse(makeResponseInfo(serial), /*numOfLiveModems=*/1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getPhoneCapability(int32_t serial) {
    if (auto r = response()) {
        cfg::PhoneCapability cap{};
        cap.maxActiveData = 1;
        cap.maxActiveInternetData = 1;
        cap.isInternetLingeringSupported = false;
        cap.logicalModemIds = {0};
        cap.maxActiveVoice = 1;
        r->getPhoneCapabilityResponse(makeResponseInfo(serial), cap);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getSimSlotsStatus(int32_t serial) {
    if (auto r = response()) {
        r->getSimSlotsStatusResponse(makeResponseInfo(serial), buildSlotStatus());
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::setNumOfLiveModems(int32_t serial, int8_t numOfLiveModems) {
    if (auto r = response()) {
        const auto err = (numOfLiveModems == 1) ? RadioError::NONE : RadioError::INVALID_ARGUMENTS;
        r->setNumOfLiveModemsResponse(makeResponseInfo(serial, err));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::setPreferredDataModem(int32_t serial, int8_t modemId) {
    if (auto r = response()) {
        const auto err = (modemId == 0) ? RadioError::NONE : RadioError::INVALID_ARGUMENTS;
        r->setPreferredDataModemResponse(makeResponseInfo(serial, err));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::setSimSlotsMapping(
        int32_t serial, const std::vector<cfg::SlotPortMapping>& slotMap) {
    if (auto r = response()) {
        const bool ok = (slotMap.size() == 1 && slotMap[0].physicalSlotId == 0 && slotMap[0].portId == 0);
        r->setSimSlotsMappingResponse(
                makeResponseInfo(serial, ok ? RadioError::NONE : RadioError::INVALID_ARGUMENTS));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getSimultaneousCallingSupport(int32_t serial) {
    if (auto r = response()) {
        r->getSimultaneousCallingSupportResponse(makeResponseInfo(serial), {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::getSimTypeInfo(int32_t serial) {
    if (auto r = response()) {
        cfg::SimTypeInfo info{};
        info.currentSimType = cfg::SimType::PHYSICAL;
        info.supportedSimTypes = static_cast<int32_t>(cfg::SimType::PHYSICAL);
        r->getSimTypeInfoResponse(makeResponseInfo(serial), {info});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioConfig::setSimType(int32_t serial, const std::vector<cfg::SimType>& simTypes) {
    if (auto r = response()) {
        const bool ok = (simTypes.size() == 1 && simTypes[0] == cfg::SimType::PHYSICAL);
        r->setSimTypeResponse(
                makeResponseInfo(serial, ok ? RadioError::NONE : RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

}  // namespace t545::radio
