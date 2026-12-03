// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioModem/slot1 (AIDL V4, QMI DMS=2)
#pragma once

#include <aidl/android/hardware/radio/modem/BnRadioModem.h>
#include <t545radio/radio_slot_context.h>

#include <memory>
#include <mutex>
#include <string>

namespace t545::radio {

class RadioModem final : public ::aidl::android::hardware::radio::modem::BnRadioModem {
  public:
    explicit RadioModem(std::shared_ptr<RadioSlotContext> ctx);

    ::ndk::ScopedAStatus enableModem(int32_t serial, bool on) override;
    ::ndk::ScopedAStatus getBasebandVersion(int32_t serial) override;
    ::ndk::ScopedAStatus getDeviceIdentity(int32_t serial) override;
    ::ndk::ScopedAStatus getHardwareConfig(int32_t serial) override;
    ::ndk::ScopedAStatus getModemActivityInfo(int32_t serial) override;
    ::ndk::ScopedAStatus getModemStackStatus(int32_t serial) override;
    ::ndk::ScopedAStatus getRadioCapability(int32_t serial) override;
    ::ndk::ScopedAStatus nvReadItem(
            int32_t serial, ::aidl::android::hardware::radio::modem::NvItem itemId) override;
    ::ndk::ScopedAStatus nvResetConfig(
            int32_t serial, ::aidl::android::hardware::radio::modem::ResetNvType resetType) override;
    ::ndk::ScopedAStatus nvWriteCdmaPrl(int32_t serial, const std::vector<uint8_t>& prl) override;
    ::ndk::ScopedAStatus nvWriteItem(
            int32_t serial, const ::aidl::android::hardware::radio::modem::NvWriteItem& item)
            override;
    ::ndk::ScopedAStatus requestShutdown(int32_t serial) override;
    ::ndk::ScopedAStatus responseAcknowledgement() override;
    ::ndk::ScopedAStatus sendDeviceState(
            int32_t serial,
            ::aidl::android::hardware::radio::modem::DeviceStateType deviceStateType,
            bool state) override;
    ::ndk::ScopedAStatus setRadioCapability(
            int32_t serial, const ::aidl::android::hardware::radio::modem::RadioCapability& rc)
            override;
    ::ndk::ScopedAStatus setRadioPower(int32_t serial, bool powerOn, bool forEmergencyCall,
                                       bool preferredForEmergencyCall) override;
    ::ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemResponse>&
                    radioModemResponse,
            const std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemIndication>&
                    radioModemIndication) override;
    ::ndk::ScopedAStatus getImei(int32_t serial) override;

  private:
    void onDmsServiceState(bool available);
    void onDmsIndication(const qmi::Message& msg);
    void syncOperatingMode();
    ::aidl::android::hardware::radio::modem::RadioCapability makeDefaultCapability(int32_t session) const;

    std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemResponse> response() const;
    std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemIndication> indication() const;

    std::shared_ptr<RadioSlotContext> ctx_;
    std::shared_ptr<qmi::QmiClient> dms_;

    mutable std::mutex cb_mu_;
    std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemResponse> resp_;
    std::shared_ptr<::aidl::android::hardware::radio::modem::IRadioModemIndication> ind_;
    bool stack_enabled_ = true;
};

}  // namespace t545::radio
