// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioConfig/default (AIDL V4, single-SIM SDM670)
#pragma once

#include <aidl/android/hardware/radio/config/BnRadioConfig.h>
#include <t545radio/radio_slot_context.h>

#include <memory>
#include <mutex>
#include <vector>

namespace t545::radio {

class RadioConfig final : public ::aidl::android::hardware::radio::config::BnRadioConfig {
  public:
    explicit RadioConfig(std::shared_ptr<RadioSlotContext> ctx);

    ::ndk::ScopedAStatus getHalDeviceCapabilities(int32_t serial) override;
    ::ndk::ScopedAStatus getNumOfLiveModems(int32_t serial) override;
    ::ndk::ScopedAStatus getPhoneCapability(int32_t serial) override;
    ::ndk::ScopedAStatus getSimSlotsStatus(int32_t serial) override;
    ::ndk::ScopedAStatus setNumOfLiveModems(int32_t serial, int8_t numOfLiveModems) override;
    ::ndk::ScopedAStatus setPreferredDataModem(int32_t serial, int8_t modemId) override;
    ::ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigResponse>&
                    radioConfigResponse,
            const std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigIndication>&
                    radioConfigIndication) override;
    ::ndk::ScopedAStatus setSimSlotsMapping(
            int32_t serial,
            const std::vector<::aidl::android::hardware::radio::config::SlotPortMapping>& slotMap)
            override;
    ::ndk::ScopedAStatus getSimultaneousCallingSupport(int32_t serial) override;
    ::ndk::ScopedAStatus getSimTypeInfo(int32_t serial) override;
    ::ndk::ScopedAStatus setSimType(
            int32_t serial,
            const std::vector<::aidl::android::hardware::radio::config::SimType>& simTypes)
            override;

  private:
    std::vector<::aidl::android::hardware::radio::config::SimSlotStatus> buildSlotStatus() const;
    std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigResponse> response() const;
    std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigIndication> indication() const;

    std::shared_ptr<RadioSlotContext> ctx_;
    mutable std::mutex cb_mu_;
    std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigResponse> resp_;
    std::shared_ptr<::aidl::android::hardware::radio::config::IRadioConfigIndication> ind_;
};

}  // namespace t545::radio
