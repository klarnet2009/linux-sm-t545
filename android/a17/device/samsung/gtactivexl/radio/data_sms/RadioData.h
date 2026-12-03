// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module B: AIDL V4 IRadioData over QMI WDA/WDS + RmnetCtrl.
#pragma once

#include <aidl/android/hardware/radio/data/BnRadioData.h>
#include <aidl/android/hardware/radio/data/IRadioDataIndication.h>
#include <aidl/android/hardware/radio/data/IRadioDataResponse.h>
#include <t545radio/qmi_core.h>
#include <t545radio/radio_slot_context.h>
#include <t545radio/rmnet_ctrl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace t545::radio {

class RadioData : public ::aidl::android::hardware::radio::data::BnRadioData {
  public:
    explicit RadioData(std::shared_ptr<RadioSlotContext> ctx);
    ~RadioData() override;

    ::ndk::ScopedAStatus allocatePduSessionId(int32_t serial) override;
    ::ndk::ScopedAStatus cancelHandover(int32_t serial, int32_t callId) override;
    ::ndk::ScopedAStatus deactivateDataCall(
            int32_t serial, int32_t cid,
            ::aidl::android::hardware::radio::data::DataRequestReason reason) override;
    ::ndk::ScopedAStatus getDataCallList(int32_t serial) override;
    ::ndk::ScopedAStatus getSlicingConfig(int32_t serial) override;
    ::ndk::ScopedAStatus releasePduSessionId(int32_t serial, int32_t id) override;
    ::ndk::ScopedAStatus responseAcknowledgement() override;
    ::ndk::ScopedAStatus setDataAllowed(int32_t serial, bool allow) override;
    ::ndk::ScopedAStatus setDataProfile(
            int32_t serial,
            const std::vector<::aidl::android::hardware::radio::data::DataProfileInfo>& profiles)
            override;
    ::ndk::ScopedAStatus setDataThrottling(
            int32_t serial,
            ::aidl::android::hardware::radio::data::DataThrottlingAction dataThrottlingAction,
            int64_t completionDurationMillis) override;
    ::ndk::ScopedAStatus setInitialAttachApn(
            int32_t serial,
            const std::optional<::aidl::android::hardware::radio::data::DataProfileInfo>& dpInfo)
            override;
    ::ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataResponse>&
                    radioDataResponse,
            const std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataIndication>&
                    radioDataIndication) override;
    ::ndk::ScopedAStatus setupDataCall(
            int32_t serial, ::aidl::android::hardware::radio::AccessNetwork accessNetwork,
            const ::aidl::android::hardware::radio::data::DataProfileInfo& dataProfileInfo,
            bool roamingAllowed,
            ::aidl::android::hardware::radio::data::DataRequestReason reason,
            const std::vector<::aidl::android::hardware::radio::data::LinkAddress>& addresses,
            const std::vector<std::string>& dnses, int32_t pduSessionId,
            const std::optional<::aidl::android::hardware::radio::data::SliceInfo>& sliceInfo,
            bool matchAllRuleAllowed) override;
    ::ndk::ScopedAStatus startHandover(int32_t serial, int32_t callId) override;
    ::ndk::ScopedAStatus startKeepalive(
            int32_t serial,
            const ::aidl::android::hardware::radio::data::KeepaliveRequest& keepalive) override;
    ::ndk::ScopedAStatus stopKeepalive(int32_t serial, int32_t sessionHandle) override;

  private:
    struct FamilyRuntime {
        bool connected = false;
        uint32_t pkt_handle = 0;
        std::shared_ptr<qmi::QmiClient> wds_client;
        std::string ip_addr;
        uint8_t prefix_len = 0;
        std::string gateway;
        std::vector<std::string> dnses;
        uint32_t mtu = 0;
        ::aidl::android::hardware::radio::data::DataCallFailCause fail_cause =
                ::aidl::android::hardware::radio::data::DataCallFailCause::NONE;
    };

    struct PdnSession {
        bool in_use = false;
        int32_t cid = -1;
        uint8_t mux_id = 0;
        std::string ifname;
        std::shared_ptr<qmi::QmiClient> wds_v4;
        std::shared_ptr<qmi::QmiClient> wds_v6;
        uint32_t handle_v4 = 0;
        uint32_t handle_v6 = 0;
        ::aidl::android::hardware::radio::data::SetupDataCallResult result{};
    };

    std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataResponse> getResponse() const;
    std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataIndication> getIndication()
            const;

    bool ensureWdaDataFormat();
    FamilyRuntime startFamilySession(
            int32_t cid, uint8_t mux_id, uint8_t ip_family,
            const ::aidl::android::hardware::radio::data::DataProfileInfo& profile);
    void stopWdsClient(std::shared_ptr<qmi::QmiClient> client, uint32_t handle);
    void handleWdsPktStatusInd(int32_t cid, uint8_t ip_family, const qmi::Message& ind);
    void teardownPdn(int32_t cid, bool notify_framework);
    void teardownAllPdns(bool notify_framework);
    void emitDataCallListChanged();
    std::vector<::aidl::android::hardware::radio::data::SetupDataCallResult> snapshotCallsLocked()
            const;

    std::shared_ptr<RadioSlotContext> ctx_;
    std::shared_ptr<qmi::QmiClient> wda_client_;
    RmnetCtrl rmnet_;

    mutable std::mutex cb_mu_;
    std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataResponse> response_;
    std::shared_ptr<::aidl::android::hardware::radio::data::IRadioDataIndication> indication_;

    mutable std::mutex mu_;
    bool wda_configured_ = false;
    QmapMode qmap_mode_ = QmapMode::kQmapV4;
    bool data_allowed_ = true;
    std::optional<::aidl::android::hardware::radio::data::DataProfileInfo> initial_attach_apn_;
    std::vector<::aidl::android::hardware::radio::data::DataProfileInfo> data_profiles_;
    std::array<PdnSession, IpaDataFormatDefaults::kMaxPdns> sessions_{};
    std::atomic<bool> shutting_down_{false};
};

}  // namespace t545::radio
