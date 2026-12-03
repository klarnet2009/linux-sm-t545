// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module C: IRadioVoice AIDL V4 over QMI VOICE (Service 0x09 v2)
#pragma once

#include <aidl/android/hardware/radio/voice/AudioQuality.h>
#include <aidl/android/hardware/radio/voice/BnRadioVoice.h>
#include <aidl/android/hardware/radio/voice/Call.h>
#include <aidl/android/hardware/radio/voice/IRadioVoiceIndication.h>
#include <aidl/android/hardware/radio/voice/IRadioVoiceResponse.h>
#include <aidl/android/hardware/radio/voice/LastCallFailCause.h>
#include <aidl/android/hardware/radio/voice/TtyMode.h>
#include <t545radio/qmi_core.h>
#include <t545radio/radio_slot_context.h>
#include <t545radio/voice_audio_hook.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace t545::radio {

namespace aidl_voice = ::aidl::android::hardware::radio::voice;

class RadioVoice final : public aidl_voice::BnRadioVoice {
  public:
    explicit RadioVoice(std::shared_ptr<RadioSlotContext> ctx);
    ~RadioVoice() override;

    ndk::ScopedAStatus setResponseFunctions(
            const std::shared_ptr<aidl_voice::IRadioVoiceResponse>& radioVoiceResponse,
            const std::shared_ptr<aidl_voice::IRadioVoiceIndication>& radioVoiceIndication)
            override;
    ndk::ScopedAStatus responseAcknowledgement() override;

    ndk::ScopedAStatus acceptCall(int32_t serial) override;
    ndk::ScopedAStatus cancelPendingUssd(int32_t serial) override;
    ndk::ScopedAStatus conference(int32_t serial) override;
    ndk::ScopedAStatus dial(int32_t serial, const aidl_voice::Dial& dialInfo) override;
    ndk::ScopedAStatus emergencyDial(int32_t serial, const aidl_voice::Dial& dialInfo,
                                     int32_t categories, const std::vector<std::string>& urns,
                                     aidl_voice::EmergencyCallRouting routing,
                                     bool hasKnownUserIntentEmergency, bool isTesting) override;
    ndk::ScopedAStatus exitEmergencyCallbackMode(int32_t serial) override;
    ndk::ScopedAStatus explicitCallTransfer(int32_t serial) override;
    ndk::ScopedAStatus getCallForwardStatus(int32_t serial,
                                            const aidl_voice::CallForwardInfo& callInfo) override;
    ndk::ScopedAStatus getCallWaiting(int32_t serial, int32_t serviceClass) override;
    ndk::ScopedAStatus getClip(int32_t serial) override;
    ndk::ScopedAStatus getClir(int32_t serial) override;
    ndk::ScopedAStatus getCurrentCalls(int32_t serial) override;
    ndk::ScopedAStatus getLastCallFailCause(int32_t serial) override;
    ndk::ScopedAStatus getMute(int32_t serial) override;
    ndk::ScopedAStatus getPreferredVoicePrivacy(int32_t serial) override;
    ndk::ScopedAStatus getTtyMode(int32_t serial) override;
    ndk::ScopedAStatus handleStkCallSetupRequestFromSim(int32_t serial, bool accept) override;
    ndk::ScopedAStatus hangup(int32_t serial, int32_t gsmIndex) override;
    ndk::ScopedAStatus hangupForegroundResumeBackground(int32_t serial) override;
    ndk::ScopedAStatus hangupWaitingOrBackground(int32_t serial) override;
    ndk::ScopedAStatus isVoNrEnabled(int32_t serial) override;
    ndk::ScopedAStatus rejectCall(int32_t serial) override;
    ndk::ScopedAStatus sendBurstDtmf(int32_t serial, const std::string& dtmf, int32_t on,
                                     int32_t off) override;
    ndk::ScopedAStatus sendCdmaFeatureCode(int32_t serial, const std::string& featureCode) override;
    ndk::ScopedAStatus sendDtmf(int32_t serial, const std::string& s) override;
    ndk::ScopedAStatus sendUssd(int32_t serial, const std::string& ussd) override;
    ndk::ScopedAStatus separateConnection(int32_t serial, int32_t gsmIndex) override;
    ndk::ScopedAStatus setCallForward(int32_t serial,
                                      const aidl_voice::CallForwardInfo& callInfo) override;
    ndk::ScopedAStatus setCallWaiting(int32_t serial, bool enable, int32_t serviceClass) override;
    ndk::ScopedAStatus setClir(int32_t serial, int32_t status) override;
    ndk::ScopedAStatus setMute(int32_t serial, bool enable) override;
    ndk::ScopedAStatus setPreferredVoicePrivacy(int32_t serial, bool enable) override;
    ndk::ScopedAStatus setTtyMode(int32_t serial, aidl_voice::TtyMode mode) override;
    ndk::ScopedAStatus setVoNrEnabled(int32_t serial, bool enable) override;
    ndk::ScopedAStatus startDtmf(int32_t serial, const std::string& s) override;
    ndk::ScopedAStatus stopDtmf(int32_t serial) override;
    ndk::ScopedAStatus switchWaitingOrHoldingAndActive(int32_t serial) override;

  private:
    struct TrackedCall {
        uint8_t call_id = 0;
        uint8_t qmi_state = 0;
        uint8_t call_type = 0;
        uint8_t direction = 0;
        uint8_t mode = 0;
        bool is_mpty = false;
        uint8_t als = 0;
        uint8_t pi = 0;
        std::string number;
        uint8_t name_pi = 0;
        std::string name;
    };

    void ensureQmiClientLocked();
    void registerVoiceIndications();
    void onQmiIndication(const qmi::Message& msg);
    void onServiceState(bool available);
    void onRadioStateChanged(RadioState state);

    void handleAllCallStatusInd(const qmi::Message& msg);
    void handleSpeechCodecInd(const qmi::Message& msg);
    void handleUssdInd(const qmi::Message& msg);

    std::vector<TrackedCall> parseCallInfoPayload(const qmi::Message& msg, bool is_indication,
                                                  uint16_t* out_end_reason,
                                                  bool* out_has_end_reason,
                                                  uint8_t* out_alerting_type,
                                                  bool* out_has_alerting_type) const;
    std::vector<aidl_voice::Call> buildAidlCallsLocked() const;
    void syncAudioHookLocked();
    uint8_t findCallIdByStatesLocked(std::initializer_list<uint8_t> states) const;
    std::shared_ptr<aidl_voice::IRadioVoiceResponse> getResponse() const;
    std::shared_ptr<aidl_voice::IRadioVoiceIndication> getIndication() const;

    static int32_t mapQmiCallStateToAidl(uint8_t qmi_state);
    static int32_t mapQmiPiToPresentation(uint8_t qmi_pi);
    static aidl_voice::LastCallFailCause mapQmiEndReasonToFailCause(uint16_t reason);

    std::shared_ptr<RadioSlotContext> ctx_;
    std::shared_ptr<qmi::QmiClient> voice_client_;

    mutable std::mutex mu_;
    std::shared_ptr<aidl_voice::IRadioVoiceResponse> response_;
    std::shared_ptr<aidl_voice::IRadioVoiceIndication> indication_;

    std::vector<TrackedCall> active_calls_;
    aidl_voice::LastCallFailCause last_fail_cause_ = aidl_voice::LastCallFailCause::NORMAL;
    uint16_t last_vendor_cause_ = 0;
    aidl_voice::AudioQuality audio_quality_ = aidl_voice::AudioQuality::UNSPECIFIED;
    aidl_voice::TtyMode tty_mode_ = aidl_voice::TtyMode::OFF;
    uint8_t active_dtmf_call_id_ = 0;
    bool ringback_active_ = false;
    VoiceAudioHook audio_hook_;
};

}  // namespace t545::radio
