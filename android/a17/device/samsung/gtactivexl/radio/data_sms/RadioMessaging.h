// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module B: AIDL V4 IRadioMessaging over QMI WMS (Service 5).
#pragma once

#include <aidl/android/hardware/radio/messaging/BnRadioMessaging.h>
#include <aidl/android/hardware/radio/messaging/IRadioMessagingIndication.h>
#include <aidl/android/hardware/radio/messaging/IRadioMessagingResponse.h>
#include <t545radio/qmi_core.h>
#include <t545radio/radio_slot_context.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace t545::radio {

class RadioMessaging : public ::aidl::android::hardware::radio::messaging::BnRadioMessaging {
  public:
    explicit RadioMessaging(std::shared_ptr<RadioSlotContext> ctx);
    ~RadioMessaging() override;

    ::ndk::ScopedAStatus acknowledgeIncomingGsmSmsWithPdu(int32_t serial, bool success,
                                                          const std::string& ackPdu) override;
    ::ndk::ScopedAStatus acknowledgeLastIncomingCdmaSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsAck& smsAck) override;
    ::ndk::ScopedAStatus acknowledgeLastIncomingGsmSms(
            int32_t serial, bool success,
            ::aidl::android::hardware::radio::messaging::SmsAcknowledgeFailCause cause) override;
    ::ndk::ScopedAStatus deleteSmsOnRuim(int32_t serial, int32_t index) override;
    ::ndk::ScopedAStatus deleteSmsOnSim(int32_t serial, int32_t index) override;
    ::ndk::ScopedAStatus getCdmaBroadcastConfig(int32_t serial) override;
    ::ndk::ScopedAStatus getGsmBroadcastConfig(int32_t serial) override;
    ::ndk::ScopedAStatus getSmscAddress(int32_t serial) override;
    ::ndk::ScopedAStatus reportSmsMemoryStatus(int32_t serial, bool available) override;
    ::ndk::ScopedAStatus responseAcknowledgement() override;
    ::ndk::ScopedAStatus sendCdmaSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsMessage& sms) override;
    ::ndk::ScopedAStatus sendCdmaSmsExpectMore(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsMessage& sms) override;
    ::ndk::ScopedAStatus sendImsSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::ImsSmsMessage& message) override;
    ::ndk::ScopedAStatus sendSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::GsmSmsMessage& message) override;
    ::ndk::ScopedAStatus sendSmsExpectMore(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::GsmSmsMessage& message) override;
    ::ndk::ScopedAStatus setCdmaBroadcastActivation(int32_t serial, bool activate) override;
    ::ndk::ScopedAStatus setCdmaBroadcastConfig(
            int32_t serial,
            const std::vector<
                    ::aidl::android::hardware::radio::messaging::CdmaBroadcastSmsConfigInfo>&
                    configInfo) override;
    ::ndk::ScopedAStatus setGsmBroadcastActivation(int32_t serial, bool activate) override;
    ::ndk::ScopedAStatus setGsmBroadcastConfig(
            int32_t serial,
            const std::vector<
                    ::aidl::android::hardware::radio::messaging::GsmBroadcastSmsConfigInfo>&
                    configInfo) override;
    ::ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<
                    ::aidl::android::hardware::radio::messaging::IRadioMessagingResponse>&
                    radioMessagingResponse,
            const std::shared_ptr<
                    ::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>&
                    radioMessagingIndication) override;
    ::ndk::ScopedAStatus setSmscAddress(int32_t serial, const std::string& smsc) override;
    ::ndk::ScopedAStatus writeSmsToRuim(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsWriteArgs& cdmaSms) override;
    ::ndk::ScopedAStatus writeSmsToSim(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::SmsWriteArgs& smsWriteArgs) override;

  private:
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingResponse>
    getResponse() const;
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>
    getIndication() const;

    void registerEventReport();
    void handleWmsIndication(const qmi::Message& ind);
    void sendGsmSmsInternal(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::GsmSmsMessage& message,
            bool expect_more);
    void acknowledgeGsmSmsInternal(int32_t serial, bool success, uint8_t tp_cause, bool with_pdu);

    std::shared_ptr<RadioSlotContext> ctx_;
    std::shared_ptr<qmi::QmiClient> wms_client_;

    mutable std::mutex cb_mu_;
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingResponse> response_;
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>
            indication_;

    std::mutex ack_mu_;
    std::deque<uint32_t> pending_ack_txns_;
    std::atomic<bool> shutting_down_{false};
};

}  // namespace t545::radio
