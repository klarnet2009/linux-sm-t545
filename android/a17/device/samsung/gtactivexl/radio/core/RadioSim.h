// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioSim/slot1 (AIDL V4, QMI UIM=11)
#pragma once

#include <aidl/android/hardware/radio/sim/BnRadioSim.h>
#include <t545radio/radio_slot_context.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace t545::radio {

class RadioSim final : public ::aidl::android::hardware::radio::sim::BnRadioSim {
  public:
    explicit RadioSim(std::shared_ptr<RadioSlotContext> ctx);

    ::ndk::ScopedAStatus areUiccApplicationsEnabled(int32_t serial) override;
    ::ndk::ScopedAStatus changeIccPin2ForApp(int32_t serial, const std::string& oldPin2,
                                             const std::string& newPin2,
                                             const std::string& aid) override;
    ::ndk::ScopedAStatus changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                            const std::string& newPin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus enableUiccApplications(int32_t serial, bool enable) override;
    ::ndk::ScopedAStatus getAllowedCarriers(int32_t serial) override;
    ::ndk::ScopedAStatus getCdmaSubscription(int32_t serial) override;
    ::ndk::ScopedAStatus getCdmaSubscriptionSource(int32_t serial) override;
    ::ndk::ScopedAStatus getFacilityLockForApp(int32_t serial, const std::string& facility,
                                               const std::string& password, int32_t serviceClass,
                                               const std::string& appId) override;
    ::ndk::ScopedAStatus getIccCardStatus(int32_t serial) override;
    ::ndk::ScopedAStatus getImsiForApp(int32_t serial, const std::string& aid) override;
    ::ndk::ScopedAStatus getSimPhonebookCapacity(int32_t serial) override;
    ::ndk::ScopedAStatus getSimPhonebookRecords(int32_t serial) override;
    ::ndk::ScopedAStatus iccCloseLogicalChannel(int32_t serial, int32_t channelId) override;
    ::ndk::ScopedAStatus iccCloseLogicalChannelWithSessionInfo(
            int32_t serial,
            const ::aidl::android::hardware::radio::sim::SessionInfo& sessionInfo) override;
    ::ndk::ScopedAStatus iccIoForApp(
            int32_t serial, const ::aidl::android::hardware::radio::sim::IccIo& iccIo) override;
    ::ndk::ScopedAStatus iccOpenLogicalChannel(int32_t serial, const std::string& aid,
                                               int32_t p2) override;
    ::ndk::ScopedAStatus iccTransmitApduBasicChannel(
            int32_t serial, const ::aidl::android::hardware::radio::sim::SimApdu& message) override;
    ::ndk::ScopedAStatus iccTransmitApduLogicalChannel(
            int32_t serial, const ::aidl::android::hardware::radio::sim::SimApdu& message) override;
    ::ndk::ScopedAStatus reportStkServiceIsRunning(int32_t serial) override;
    ::ndk::ScopedAStatus requestIccSimAuthentication(int32_t serial, int32_t authContext,
                                                     const std::string& authData,
                                                     const std::string& aid) override;
    ::ndk::ScopedAStatus responseAcknowledgement() override;
    ::ndk::ScopedAStatus sendEnvelope(int32_t serial, const std::string& contents) override;
    ::ndk::ScopedAStatus sendEnvelopeWithStatus(int32_t serial,
                                                const std::string& contents) override;
    ::ndk::ScopedAStatus sendTerminalResponseToSim(int32_t serial,
                                                   const std::string& contents) override;
    ::ndk::ScopedAStatus setAllowedCarriers(
            int32_t serial,
            const ::aidl::android::hardware::radio::sim::CarrierRestrictions& carriers,
            ::aidl::android::hardware::radio::sim::SimLockMultiSimPolicy multiSimPolicy) override;
    ::ndk::ScopedAStatus setCarrierInfoForImsiEncryption(
            int32_t serial,
            const ::aidl::android::hardware::radio::sim::ImsiEncryptionInfo& imsiEncryptionInfo)
            override;
    ::ndk::ScopedAStatus setCdmaSubscriptionSource(
            int32_t serial,
            ::aidl::android::hardware::radio::sim::CdmaSubscriptionSource cdmaSub) override;
    ::ndk::ScopedAStatus setFacilityLockForApp(int32_t serial, const std::string& facility,
                                               bool lockState, const std::string& password,
                                               int32_t serviceClass,
                                               const std::string& appId) override;
    ::ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimResponse>&
                    radioSimResponse,
            const std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimIndication>&
                    radioSimIndication) override;
    ::ndk::ScopedAStatus setSimCardPower(
            int32_t serial, ::aidl::android::hardware::radio::sim::CardPowerState powerUp) override;
    ::ndk::ScopedAStatus setUiccSubscription(
            int32_t serial,
            const ::aidl::android::hardware::radio::sim::SelectUiccSub& uiccSub) override;
    ::ndk::ScopedAStatus supplyIccPin2ForApp(int32_t serial, const std::string& pin2,
                                             const std::string& aid) override;
    ::ndk::ScopedAStatus supplyIccPinForApp(int32_t serial, const std::string& pin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus supplyIccPuk2ForApp(int32_t serial, const std::string& puk2,
                                             const std::string& pin2,
                                             const std::string& aid) override;
    ::ndk::ScopedAStatus supplyIccPukForApp(int32_t serial, const std::string& puk,
                                            const std::string& pin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus supplySimDepersonalization(
            int32_t serial, ::aidl::android::hardware::radio::sim::PersoSubstate persoType,
            const std::string& controlKey) override;
    ::ndk::ScopedAStatus updateSimPhonebookRecords(
            int32_t serial,
            const ::aidl::android::hardware::radio::sim::PhonebookRecordInfo& recordInfo) override;

  private:
    void onUimServiceState(bool available);
    void onUimIndication(const qmi::Message& msg);
    void verifyPinCommon(int32_t serial, uint8_t pin_id, const std::string& pin,
                         const std::string& aid, bool is_pin2);
    void unblockPinCommon(int32_t serial, uint8_t pin_id, const std::string& puk,
                          const std::string& new_pin, const std::string& aid, bool is_pin2);
    void changePinCommon(int32_t serial, uint8_t pin_id, const std::string& old_pin,
                         const std::string& new_pin, const std::string& aid, bool is_pin2);
    void transmitApduCommon(int32_t serial,
                            const ::aidl::android::hardware::radio::sim::SimApdu& msg,
                            bool logical);

    std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimResponse> response() const;
    std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimIndication> indication() const;

    std::shared_ptr<RadioSlotContext> ctx_;
    std::shared_ptr<qmi::QmiClient> uim_;
    mutable std::mutex cb_mu_;
    std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimResponse> resp_;
    std::shared_ptr<::aidl::android::hardware::radio::sim::IRadioSimIndication> ind_;
    bool uicc_apps_enabled_ = true;
};

}  // namespace t545::radio
