// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module C: IRadioVoice AIDL V4 over QMI VOICE (Service 0x09 v2)
// Zero-PII logging: never logs phone numbers, caller names, USSD text, or DTMF digits.

#define LOG_TAG "t545-radio-voice"

#include "RadioVoice.h"

#include <aidl/android/hardware/radio/voice/CdmaSignalInfoRecord.h>
#include <aidl/android/hardware/radio/voice/ClipStatus.h>
#include <aidl/android/hardware/radio/voice/LastCallFailCauseInfo.h>
#include <aidl/android/hardware/radio/voice/UssdModeType.h>
#include <log/log.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace t545::radio {

namespace {

// QMI VOICE (Service 0x09 v2) Message IDs
constexpr uint16_t kQmiVoiceIndRegisterReq = 0x0003;
constexpr uint16_t kQmiVoiceDialCallReq = 0x0020;
constexpr uint16_t kQmiVoiceEndCallReq = 0x0021;
constexpr uint16_t kQmiVoiceAnswerCallReq = 0x0022;
constexpr uint16_t kQmiVoiceBurstDtmfReq = 0x0028;
constexpr uint16_t kQmiVoiceStartContDtmfReq = 0x0029;
constexpr uint16_t kQmiVoiceStopContDtmfReq = 0x002A;
constexpr uint16_t kQmiVoiceAllCallStatusInd = 0x002E;
constexpr uint16_t kQmiVoiceGetAllCallInfoReq = 0x002F;
constexpr uint16_t kQmiVoiceManageCallsReq = 0x0031;
constexpr uint16_t kQmiVoiceGetConfigReq = 0x0035;
constexpr uint16_t kQmiVoiceSetConfigReq = 0x0036;
constexpr uint16_t kQmiVoiceCancelUssdReq = 0x003C;
constexpr uint16_t kQmiVoiceUssdInd = 0x003E;
constexpr uint16_t kQmiVoiceOrigUssdNoWaitReq = 0x0043;
constexpr uint16_t kQmiVoiceSpeechCodecInfoInd = 0x0048;

// QMI VOICE call states (v2)
constexpr uint8_t kQmiCallStateOrigination = 0x01;
constexpr uint8_t kQmiCallStateIncoming = 0x02;
constexpr uint8_t kQmiCallStateConversation = 0x03;
constexpr uint8_t kQmiCallStateCcInProgress = 0x04;
constexpr uint8_t kQmiCallStateAlerting = 0x05;
constexpr uint8_t kQmiCallStateHold = 0x06;
constexpr uint8_t kQmiCallStateWaiting = 0x07;
constexpr uint8_t kQmiCallStateDisconnecting = 0x08;
constexpr uint8_t kQmiCallStateEnd = 0x09;
constexpr uint8_t kQmiCallStateSetup = 0x0A;

// QMI VOICE call types
constexpr uint8_t kQmiCallTypeVoice = 0x00;
constexpr uint8_t kQmiCallTypeEmergency = 0x09;

// QMI VOICE direction
constexpr uint8_t kQmiCallDirMt = 0x02;

// QMI VOICE manage_calls sups_type
constexpr uint8_t kQmiSupsReleaseHeldOrWaiting = 0x01;
constexpr uint8_t kQmiSupsReleaseActiveAcceptHeld = 0x02;
constexpr uint8_t kQmiSupsHoldAllExceptSpecified = 0x03;
constexpr uint8_t kQmiSupsMakeConference = 0x04;
constexpr uint8_t kQmiSupsExplicitCallTransfer = 0x05;

// QMI VOICE TTY values
constexpr uint8_t kQmiTtyFull = 0x00;
constexpr uint8_t kQmiTtyVco = 0x01;
constexpr uint8_t kQmiTtyHco = 0x02;
constexpr uint8_t kQmiTtyOff = 0x03;

constexpr uint32_t kDefaultVoiceTimeoutMs = 15000;
constexpr uint32_t kDialTimeoutMs = 30000;

uint8_t mapTtyToQmi(aidl_voice::TtyMode mode) {
    switch (mode) {
        case aidl_voice::TtyMode::FULL:
            return kQmiTtyFull;
        case aidl_voice::TtyMode::VCO:
            return kQmiTtyVco;
        case aidl_voice::TtyMode::HCO:
            return kQmiTtyHco;
        case aidl_voice::TtyMode::OFF:
        default:
            return kQmiTtyOff;
    }
}

aidl_voice::TtyMode mapQmiToTty(uint8_t val) {
    switch (val) {
        case kQmiTtyFull:
            return aidl_voice::TtyMode::FULL;
        case kQmiTtyVco:
            return aidl_voice::TtyMode::VCO;
        case kQmiTtyHco:
            return aidl_voice::TtyMode::HCO;
        case kQmiTtyOff:
        default:
            return aidl_voice::TtyMode::OFF;
    }
}

bool isTerminalCallState(uint8_t qmi_state) {
    return qmi_state == kQmiCallStateEnd || qmi_state == kQmiCallStateDisconnecting;
}

}  // namespace

RadioVoice::RadioVoice(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    if (ctx_) {
        ctx_->addRadioStateListener([this](RadioState state) { onRadioStateChanged(state); });
    }
}

RadioVoice::~RadioVoice() {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        client = std::move(voice_client_);
        audio_hook_.onCallStateChanged(VoiceCallAudioState::kIdle, 0);
    }
    if (client && ctx_ && ctx_->qmiHub()) {
        client->setIndicationCallback(nullptr);
        client->setServiceStateCallback(nullptr);
        ctx_->qmiHub()->closeClient(client);
    }
}

void RadioVoice::ensureQmiClientLocked() {
    if (voice_client_ || !ctx_ || !ctx_->qmiHub()) {
        return;
    }
    voice_client_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kVoice);
    if (!voice_client_) {
        ALOGE("failed to open QMI VOICE client");
        return;
    }
    voice_client_->setIndicationCallback([this](const qmi::Message& msg) { onQmiIndication(msg); });
    voice_client_->setServiceStateCallback([this](bool available) { onServiceState(available); });
    if (voice_client_->isAvailable()) {
        registerVoiceIndications();
    }
}

void RadioVoice::registerVoiceIndications() {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        client = voice_client_;
    }
    if (!client) {
        return;
    }
    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x10, 1);  // DTMF events
    w.putScalar<uint8_t>(0x11, 1);  // Voice privacy
    w.putScalar<uint8_t>(0x12, 1);  // Supplementary service notifications
    w.putScalar<uint8_t>(0x15, 1);  // Speech codec info
    w.putScalar<uint8_t>(0x17, 1);  // Handover events
    w.putScalar<uint8_t>(0x1A, 1);  // Call control events
    client->sendAsync(kQmiVoiceIndRegisterReq, w.bytes(), 5000, [](qmi::Response resp) {
        if (!resp.ok()) {
            ALOGW("VOICE_INDICATION_REGISTER failed: transport=%d qmi_err=%u",
                  static_cast<int>(resp.transport), resp.qmiError());
        } else {
            ALOGI("VOICE_INDICATION_REGISTER ok");
        }
    });
}

void RadioVoice::onServiceState(bool available) {
    ALOGI("QMI VOICE service state -> %s", available ? "UP" : "DOWN");
    if (available) {
        registerVoiceIndications();
        return;
    }
    std::shared_ptr<aidl_voice::IRadioVoiceIndication> ind;
    bool had_calls = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        had_calls = !active_calls_.empty();
        active_calls_.clear();
        ringback_active_ = false;
        active_dtmf_call_id_ = 0;
        last_fail_cause_ = aidl_voice::LastCallFailCause::RADIO_OFF;
        audio_hook_.onCallStateChanged(VoiceCallAudioState::kIdle, 0);
        ind = indication_;
    }
    if (had_calls && ind) {
        ind->callStateChanged(RadioIndicationType::UNSOLICITED);
    }
}

void RadioVoice::onRadioStateChanged(RadioState state) {
    if (state == RadioState::ON) {
        return;
    }
    std::shared_ptr<aidl_voice::IRadioVoiceIndication> ind;
    bool had_calls = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        had_calls = !active_calls_.empty();
        active_calls_.clear();
        ringback_active_ = false;
        active_dtmf_call_id_ = 0;
        audio_hook_.onCallStateChanged(VoiceCallAudioState::kIdle, 0);
        ind = indication_;
    }
    if (had_calls && ind) {
        ind->callStateChanged(RadioIndicationType::UNSOLICITED);
    }
}

std::shared_ptr<aidl_voice::IRadioVoiceResponse> RadioVoice::getResponse() const {
    std::lock_guard<std::mutex> lk(mu_);
    return response_;
}

std::shared_ptr<aidl_voice::IRadioVoiceIndication> RadioVoice::getIndication() const {
    std::lock_guard<std::mutex> lk(mu_);
    return indication_;
}

ndk::ScopedAStatus RadioVoice::setResponseFunctions(
        const std::shared_ptr<aidl_voice::IRadioVoiceResponse>& radioVoiceResponse,
        const std::shared_ptr<aidl_voice::IRadioVoiceIndication>& radioVoiceIndication) {
    std::lock_guard<std::mutex> lk(mu_);
    response_ = radioVoiceResponse;
    indication_ = radioVoiceIndication;
    ensureQmiClientLocked();
    ALOGI("IRadioVoice response functions set");
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::responseAcknowledgement() {
    return ndk::ScopedAStatus::ok();
}

int32_t RadioVoice::mapQmiCallStateToAidl(uint8_t qmi_state) {
    switch (qmi_state) {
        case kQmiCallStateConversation:
            return aidl_voice::Call::STATE_ACTIVE;
        case kQmiCallStateHold:
            return aidl_voice::Call::STATE_HOLDING;
        case kQmiCallStateOrigination:
        case kQmiCallStateCcInProgress:
            return aidl_voice::Call::STATE_DIALING;
        case kQmiCallStateAlerting:
            return aidl_voice::Call::STATE_ALERTING;
        case kQmiCallStateIncoming:
        case kQmiCallStateSetup:
            return aidl_voice::Call::STATE_INCOMING;
        case kQmiCallStateWaiting:
            return aidl_voice::Call::STATE_WAITING;
        default:
            return -1;
    }
}

int32_t RadioVoice::mapQmiPiToPresentation(uint8_t qmi_pi) {
    switch (qmi_pi) {
        case 0x01:  // ALLOWED
            return aidl_voice::Call::PRESENTATION_ALLOWED;
        case 0x02:  // RESTRICTED
            return aidl_voice::Call::PRESENTATION_RESTRICTED;
        case 0x04:  // PAYPHONE
            return aidl_voice::Call::PRESENTATION_PAYPHONE;
        case 0x03:  // UNAVAILABLE
        default:
            return aidl_voice::Call::PRESENTATION_UNKNOWN;
    }
}

aidl_voice::LastCallFailCause RadioVoice::mapQmiEndReasonToFailCause(uint16_t reason) {
    // 3GPP TS 24.008 cause codes map directly onto LastCallFailCause enum values
    switch (reason) {
        case 1:
            return aidl_voice::LastCallFailCause::UNOBTAINABLE_NUMBER;
        case 3:
            return aidl_voice::LastCallFailCause::NO_ROUTE_TO_DESTINATION;
        case 6:
            return aidl_voice::LastCallFailCause::CHANNEL_UNACCEPTABLE;
        case 8:
            return aidl_voice::LastCallFailCause::OPERATOR_DETERMINED_BARRING;
        case 16:
            return aidl_voice::LastCallFailCause::NORMAL;
        case 17:
            return aidl_voice::LastCallFailCause::BUSY;
        case 18:
            return aidl_voice::LastCallFailCause::NO_USER_RESPONDING;
        case 19:
            return aidl_voice::LastCallFailCause::NO_ANSWER_FROM_USER;
        case 21:
            return aidl_voice::LastCallFailCause::CALL_REJECTED;
        case 22:
            return aidl_voice::LastCallFailCause::NUMBER_CHANGED;
        case 27:
            return aidl_voice::LastCallFailCause::DESTINATION_OUT_OF_ORDER;
        case 28:
            return aidl_voice::LastCallFailCause::INVALID_NUMBER_FORMAT;
        case 31:
            return aidl_voice::LastCallFailCause::NORMAL_UNSPECIFIED;
        case 34:
            return aidl_voice::LastCallFailCause::CONGESTION;
        case 38:
            return aidl_voice::LastCallFailCause::NETWORK_OUT_OF_ORDER;
        case 41:
            return aidl_voice::LastCallFailCause::TEMPORARY_FAILURE;
        case 44:
            return aidl_voice::LastCallFailCause::REQUESTED_CIRCUIT_OR_CHANNEL_NOT_AVAILABLE;
        case 47:
            return aidl_voice::LastCallFailCause::RESOURCES_UNAVAILABLE_OR_UNSPECIFIED;
        case 63:
            return aidl_voice::LastCallFailCause::SERVICE_OPTION_NOT_AVAILABLE;
        case 102:
            return aidl_voice::LastCallFailCause::RECOVERY_ON_TIMER_EXPIRED;
        case 111:
            return aidl_voice::LastCallFailCause::PROTOCOL_ERROR_UNSPECIFIED;
        default:
            return aidl_voice::LastCallFailCause::NORMAL_UNSPECIFIED;
    }
}

std::vector<RadioVoice::TrackedCall> RadioVoice::parseCallInfoPayload(
        const qmi::Message& msg, bool is_indication, uint16_t* out_end_reason,
        bool* out_has_end_reason, uint8_t* out_alerting_type, bool* out_has_alerting_type) const {
    if (out_has_end_reason) *out_has_end_reason = false;
    if (out_has_alerting_type) *out_has_alerting_type = false;

    // TLV IDs differ slightly between ALL_CALL_STATUS_IND (0x002E) and GET_ALL_CALL_INFO_RESP (0x002F)
    const uint8_t kTlvCallInfo = is_indication ? 0x01 : 0x10;
    const uint8_t kTlvRemoteNum = is_indication ? 0x10 : 0x11;
    const uint8_t kTlvRemoteName = is_indication ? 0x11 : 0x12;
    const uint8_t kTlvAlertingType = is_indication ? 0x12 : 0x13;
    const uint8_t kTlvEndReason = 0x15;  // indication only

    std::vector<TrackedCall> calls;
    std::unordered_map<uint8_t, size_t> id_to_idx;

    if (auto ci = msg.findTlv(kTlvCallInfo); ci && ci->size() >= 1) {
        const uint8_t count = (*ci)[0];
        size_t off = 1;
        // Each QMI voice_call_info2 entry is 10 bytes:
        //   call_id(1), call_state(1), call_type(1), direction(1), mode(1),
        //   is_mpty(1), als(1), is_srv_opt_valid(1), srv_opt(2)
        constexpr size_t kEntrySize = 10;
        for (uint8_t i = 0; i < count && off + kEntrySize <= static_cast<size_t>(ci->size()); ++i, off += kEntrySize) {
            TrackedCall tc{};
            tc.call_id = (*ci)[off + 0];
            tc.qmi_state = (*ci)[off + 1];
            tc.call_type = (*ci)[off + 2];
            tc.direction = (*ci)[off + 3];
            tc.mode = (*ci)[off + 4];
            tc.is_mpty = (*ci)[off + 5] != 0;
            tc.als = (*ci)[off + 6];
            id_to_idx[tc.call_id] = calls.size();
            calls.push_back(std::move(tc));
        }
    }

    // Remote party number array: count(1), then repeated { call_id(1), pi(1), num_len(1), num[num_len] }
    if (auto rn = msg.findTlv(kTlvRemoteNum); rn && rn->size() >= 1) {
        const uint8_t count = (*rn)[0];
        size_t off = 1;
        for (uint8_t i = 0; i < count && off + 3 <= static_cast<size_t>(rn->size()); ++i) {
            const uint8_t call_id = (*rn)[off + 0];
            const uint8_t pi = (*rn)[off + 1];
            const uint8_t len = (*rn)[off + 2];
            off += 3;
            if (off + len > static_cast<size_t>(rn->size())) break;
            if (auto it = id_to_idx.find(call_id); it != id_to_idx.end()) {
                calls[it->second].pi = pi;
                calls[it->second].number.assign(reinterpret_cast<const char*>(rn->data() + off),
                                                len);
            }
            off += len;
        }
    }

    // Remote party name array: count(1), then repeated { call_id(1), name_pi(1), name_len(1), name[name_len] }
    if (auto nm = msg.findTlv(kTlvRemoteName); nm && nm->size() >= 1) {
        const uint8_t count = (*nm)[0];
        size_t off = 1;
        for (uint8_t i = 0; i < count && off + 3 <= static_cast<size_t>(nm->size()); ++i) {
            const uint8_t call_id = (*nm)[off + 0];
            const uint8_t name_pi = (*nm)[off + 1];
            const uint8_t len = (*nm)[off + 2];
            off += 3;
            if (off + len > static_cast<size_t>(nm->size())) break;
            if (auto it = id_to_idx.find(call_id); it != id_to_idx.end()) {
                calls[it->second].name_pi = name_pi;
                calls[it->second].name.assign(reinterpret_cast<const char*>(nm->data() + off), len);
            }
            off += len;
        }
    }

    if (out_alerting_type && out_has_alerting_type) {
        if (auto at = msg.getScalar<uint8_t>(kTlvAlertingType)) {
            *out_alerting_type = *at;
            *out_has_alerting_type = true;
        }
    }

    // Call end reason array (indication TLV 0x15): count(1), repeated { call_id(1), u16 reason }
    if (is_indication && out_end_reason && out_has_end_reason) {
        if (auto er = msg.findTlv(kTlvEndReason); er && er->size() >= 4) {
            const uint8_t count = (*er)[0];
            if (count > 0) {
                uint16_t reason = 0;
                std::memcpy(&reason, er->data() + 2, sizeof(reason));
                *out_end_reason = reason;
                *out_has_end_reason = true;
            }
        }
    }

    return calls;
}

std::vector<aidl_voice::Call> RadioVoice::buildAidlCallsLocked() const {
    std::vector<aidl_voice::Call> out;
    out.reserve(active_calls_.size());
    for (const auto& tc : active_calls_) {
        const int32_t aidl_state = mapQmiCallStateToAidl(tc.qmi_state);
        if (aidl_state < 0) continue;
        aidl_voice::Call c{};
        c.state = aidl_state;
        c.index = tc.call_id;
        c.toa = (!tc.number.empty() && tc.number[0] == '+') ? 145 : 129;
        c.isMpty = tc.is_mpty;
        c.isMT = (tc.direction == kQmiCallDirMt);
        c.als = static_cast<int8_t>(tc.als);
        c.isVoice = (tc.call_type == kQmiCallTypeVoice || tc.call_type == kQmiCallTypeEmergency);
        c.number = tc.number;
        c.numberPresentation = mapQmiPiToPresentation(tc.pi);
        c.name = tc.name;
        c.namePresentation = mapQmiPiToPresentation(tc.name_pi);
        c.audioQuality = audio_quality_;
        out.push_back(std::move(c));
    }
    return out;
}

void RadioVoice::syncAudioHookLocked() {
    VoiceCallAudioState desired = VoiceCallAudioState::kIdle;
    uint8_t rat = 0;
    for (const auto& tc : active_calls_) {
        if (tc.qmi_state == kQmiCallStateConversation || tc.qmi_state == kQmiCallStateOrigination ||
            tc.qmi_state == kQmiCallStateCcInProgress || tc.qmi_state == kQmiCallStateAlerting ||
            tc.qmi_state == kQmiCallStateHold) {
            desired = VoiceCallAudioState::kActive;
            rat = tc.mode;
            break;
        }
        if (tc.qmi_state == kQmiCallStateIncoming || tc.qmi_state == kQmiCallStateWaiting ||
            tc.qmi_state == kQmiCallStateSetup) {
            desired = VoiceCallAudioState::kRinging;
            rat = tc.mode;
        }
    }
    audio_hook_.onCallStateChanged(desired, rat);
}

uint8_t RadioVoice::findCallIdByStatesLocked(std::initializer_list<uint8_t> states) const {
    for (uint8_t st : states) {
        for (const auto& tc : active_calls_) {
            if (tc.qmi_state == st) {
                return tc.call_id;
            }
        }
    }
    return 0;
}

void RadioVoice::onQmiIndication(const qmi::Message& msg) {
    switch (msg.msg_id) {
        case kQmiVoiceAllCallStatusInd:
            handleAllCallStatusInd(msg);
            break;
        case kQmiVoiceSpeechCodecInfoInd:
            handleSpeechCodecInd(msg);
            break;
        case kQmiVoiceUssdInd:
            handleUssdInd(msg);
            break;
        default:
            ALOGV("ignoring QMI VOICE ind msg_id=0x%04x", msg.msg_id);
            break;
    }
}

void RadioVoice::handleAllCallStatusInd(const qmi::Message& msg) {
    uint16_t end_reason = 0;
    bool has_end_reason = false;
    uint8_t alerting_type = 0;
    bool has_alerting_type = false;

    auto parsed = parseCallInfoPayload(msg, /*is_indication=*/true, &end_reason, &has_end_reason,
                                       &alerting_type, &has_alerting_type);

    bool notify_ring = false;
    bool notify_ringback = false;
    bool ringback_start = false;
    std::shared_ptr<aidl_voice::IRadioVoiceIndication> ind;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (has_end_reason) {
            last_vendor_cause_ = end_reason;
            last_fail_cause_ = mapQmiEndReasonToFailCause(end_reason);
        }

        // Detect newly arrived INCOMING call to fire callRing()
        for (const auto& tc : parsed) {
            if (tc.qmi_state == kQmiCallStateIncoming) {
                const bool already_incoming = std::any_of(
                        active_calls_.begin(), active_calls_.end(), [&](const TrackedCall& prev) {
                            return prev.call_id == tc.call_id &&
                                   prev.qmi_state == kQmiCallStateIncoming;
                        });
                if (!already_incoming) {
                    notify_ring = true;
                }
            }
        }

        // Filter out END/DISCONNECTING entries from active table
        active_calls_.clear();
        bool has_alerting = false;
        for (auto& tc : parsed) {
            if (isTerminalCallState(tc.qmi_state)) {
                ALOGI("call_id=%u ended (qmi_state=%u, end_reason=%u)", tc.call_id, tc.qmi_state,
                      has_end_reason ? end_reason : 0);
                continue;
            }
            if (tc.qmi_state == kQmiCallStateAlerting) {
                has_alerting = true;
            }
            ALOGI("call_id=%u state=%u type=%u dir=%u mode=%u", tc.call_id, tc.qmi_state,
                  tc.call_type, tc.direction, tc.mode);
            active_calls_.push_back(std::move(tc));
        }

        // Local ringback tone notification (alerting_type 0x00 = LOCAL)
        const bool want_ringback = has_alerting && (!has_alerting_type || alerting_type == 0x00);
        if (want_ringback != ringback_active_) {
            ringback_active_ = want_ringback;
            notify_ringback = true;
            ringback_start = want_ringback;
        }

        if (active_calls_.empty()) {
            audio_quality_ = aidl_voice::AudioQuality::UNSPECIFIED;
            active_dtmf_call_id_ = 0;
        }

        syncAudioHookLocked();
        ind = indication_;
    }

    if (ind) {
        if (notify_ring) {
            aidl_voice::CdmaSignalInfoRecord empty_rec{};
            ind->callRing(RadioIndicationType::UNSOLICITED, /*isGsm=*/true, empty_rec);
        }
        if (notify_ringback) {
            ind->indicateRingbackTone(RadioIndicationType::UNSOLICITED, ringback_start);
        }
        ind->callStateChanged(RadioIndicationType::UNSOLICITED);
    }
}

void RadioVoice::handleSpeechCodecInd(const qmi::Message& msg) {
    // TLV 0x10 speech_codec (u32): 0=NONE, 1=QCELP13K, 2=EVRC, 3=EVRC_B, 4=EVRC_WB,
    // 5=EVRC_NW, 6=AMR_NB, 7=AMR_WB, 8=GSM_EFR, 9=GSM_FR, 10=GSM_HR
    auto codec = msg.getScalar<uint32_t>(0x10);
    if (!codec) return;

    aidl_voice::AudioQuality aq = aidl_voice::AudioQuality::UNSPECIFIED;
    switch (*codec) {
        case 2:
            aq = aidl_voice::AudioQuality::EVRC;
            break;
        case 3:
            aq = aidl_voice::AudioQuality::EVRC_B;
            break;
        case 4:
            aq = aidl_voice::AudioQuality::EVRC_WB;
            break;
        case 5:
            aq = aidl_voice::AudioQuality::EVRC_NW;
            break;
        case 6:
            aq = aidl_voice::AudioQuality::AMR;
            break;
        case 7:
            aq = aidl_voice::AudioQuality::AMR_WB;
            break;
        case 8:
            aq = aidl_voice::AudioQuality::GSM_EFR;
            break;
        case 9:
            aq = aidl_voice::AudioQuality::GSM_FR;
            break;
        case 10:
            aq = aidl_voice::AudioQuality::GSM_HR;
            break;
        default:
            break;
    }

    std::shared_ptr<aidl_voice::IRadioVoiceIndication> ind;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (audio_quality_ == aq) return;
        audio_quality_ = aq;
        ind = indication_;
    }
    ALOGI("speech codec updated -> %u", *codec);
    if (ind) {
        ind->callStateChanged(RadioIndicationType::UNSOLICITED);
    }
}

void RadioVoice::handleUssdInd(const qmi::Message& msg) {
    auto ind = getIndication();
    if (!ind) return;

    const uint8_t notif_type = msg.getScalar<uint8_t>(0x01).value_or(0);
    aidl_voice::UssdModeType mode = aidl_voice::UssdModeType::NOTIFY;
    switch (notif_type) {
        case 0x01:  // NO_USER_ACTION_REQUIRED
            mode = aidl_voice::UssdModeType::NOTIFY;
            break;
        case 0x02:  // USER_ACTION_REQUIRED
            mode = aidl_voice::UssdModeType::REQUEST;
            break;
        default:
            mode = aidl_voice::UssdModeType::NW_RELEASE;
            break;
    }

    std::string ussd_str;
    if (auto u = msg.findTlv(0x10); u && u->size() >= 2) {
        // TLV 0x10: { u8 ussd_dcs; u8 len; u8 data[len]; }
        const uint8_t len = (*u)[1];
        if (2u + len <= static_cast<size_t>(u->size())) {
            ussd_str.assign(reinterpret_cast<const char*>(u->data() + 2), len);
        }
    }
    ALOGI("USSD indication notif_type=%u len=%zu", notif_type, ussd_str.size());
    ind->onUssd(RadioIndicationType::UNSOLICITED, mode, ussd_str);
}

ndk::ScopedAStatus RadioVoice::dial(int32_t serial, const aidl_voice::Dial& dialInfo) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->dialResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    if (dialInfo.address.empty()) {
        if (auto r = getResponse()) {
            r->dialResponse(makeResponseInfo(serial, RadioError::INVALID_ARGUMENTS));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putString(0x01, dialInfo.address);
    w.putScalar<uint8_t>(0x10, kQmiCallTypeVoice);
    if (dialInfo.clir == aidl_voice::Dial::CLIR_INVOCATION) {
        w.putScalar<uint8_t>(0x11, 0x01);
    } else if (dialInfo.clir == aidl_voice::Dial::CLIR_SUPPRESSION) {
        w.putScalar<uint8_t>(0x11, 0x02);
    }

    ALOGI("dial serial=%d addr_len=%zu clir=%d", serial, dialInfo.address.size(), dialInfo.clir);
    client->sendAsync(kQmiVoiceDialCallReq, w.bytes(), kDialTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          const auto err = qmiToRadioError(resp);
                          ALOGI("dial serial=%d -> err=%d", serial, static_cast<int>(err));
                          if (auto r = getResponse()) {
                              r->dialResponse(makeResponseInfo(serial, err));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::emergencyDial(int32_t serial, const aidl_voice::Dial& dialInfo,
                                             int32_t categories,
                                             const std::vector<std::string>& /*urns*/,
                                             aidl_voice::EmergencyCallRouting /*routing*/,
                                             bool /*hasKnownUserIntentEmergency*/,
                                             bool /*isTesting*/) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->emergencyDialResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putString(0x01, dialInfo.address);
    w.putScalar<uint8_t>(0x10, kQmiCallTypeEmergency);
    if (categories != 0) {
        w.putScalar<uint8_t>(0x32, static_cast<uint8_t>(categories & 0xFF));
    }

    ALOGI("emergencyDial serial=%d cat=0x%x", serial, categories);
    client->sendAsync(kQmiVoiceDialCallReq, w.bytes(), kDialTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          const auto err = qmiToRadioError(resp);
                          if (auto r = getResponse()) {
                              r->emergencyDialResponse(makeResponseInfo(serial, err));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::acceptCall(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    uint8_t call_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        call_id = findCallIdByStatesLocked(
                {kQmiCallStateIncoming, kQmiCallStateSetup, kQmiCallStateWaiting});
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->acceptCallResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    if (call_id == 0) {
        ALOGW("acceptCall serial=%d: no incoming call", serial);
        if (auto r = getResponse()) {
            r->acceptCallResponse(makeResponseInfo(serial, RadioError::INVALID_STATE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, call_id);
    ALOGI("acceptCall serial=%d call_id=%u", serial, call_id);
    client->sendAsync(kQmiVoiceAnswerCallReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->acceptCallResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::rejectCall(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    uint8_t call_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        call_id = findCallIdByStatesLocked(
                {kQmiCallStateIncoming, kQmiCallStateWaiting, kQmiCallStateSetup});
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->rejectCallResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    if (call_id == 0) {
        if (auto r = getResponse()) {
            r->rejectCallResponse(makeResponseInfo(serial, RadioError::INVALID_STATE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, call_id);
    ALOGI("rejectCall serial=%d call_id=%u", serial, call_id);
    client->sendAsync(kQmiVoiceEndCallReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->rejectCallResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::hangup(int32_t serial, int32_t gsmIndex) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->hangupConnectionResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    if (gsmIndex <= 0 || gsmIndex > 255) {
        if (auto r = getResponse()) {
            r->hangupConnectionResponse(makeResponseInfo(serial, RadioError::INVALID_ARGUMENTS));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, static_cast<uint8_t>(gsmIndex));
    ALOGI("hangup serial=%d call_id=%d", serial, gsmIndex);
    client->sendAsync(kQmiVoiceEndCallReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->hangupConnectionResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::hangupWaitingOrBackground(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->hangupWaitingOrBackgroundResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsReleaseHeldOrWaiting);
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->hangupWaitingOrBackgroundResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::hangupForegroundResumeBackground(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->hangupForegroundResumeBackgroundResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsReleaseActiveAcceptHeld);
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->hangupForegroundResumeBackgroundResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::switchWaitingOrHoldingAndActive(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->switchWaitingOrHoldingAndActiveResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsHoldAllExceptSpecified);
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->switchWaitingOrHoldingAndActiveResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::conference(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->conferenceResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsMakeConference);
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->conferenceResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::explicitCallTransfer(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->explicitCallTransferResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsExplicitCallTransfer);
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->explicitCallTransferResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::separateConnection(int32_t serial, int32_t gsmIndex) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->separateConnectionResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, kQmiSupsHoldAllExceptSpecified);
    w.putScalar<uint8_t>(0x10, static_cast<uint8_t>(gsmIndex));
    client->sendAsync(kQmiVoiceManageCallsReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->separateConnectionResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getCurrentCalls(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->getCurrentCallsResponse(makeResponseInfo(serial, RadioError::NONE), {});
        }
        return ndk::ScopedAStatus::ok();
    }

    client->sendAsync(
            kQmiVoiceGetAllCallInfoReq, {}, 5000, [this, serial](qmi::Response resp) {
                std::vector<aidl_voice::Call> calls;
                RadioError err = RadioError::NONE;
                if (resp.ok()) {
                    auto parsed = parseCallInfoPayload(resp.msg, /*is_indication=*/false, nullptr,
                                                       nullptr, nullptr, nullptr);
                    std::lock_guard<std::mutex> lk(mu_);
                    active_calls_.clear();
                    for (auto& tc : parsed) {
                        if (!isTerminalCallState(tc.qmi_state)) {
                            active_calls_.push_back(std::move(tc));
                        }
                    }
                    syncAudioHookLocked();
                    calls = buildAidlCallsLocked();
                } else if (resp.transport == qmi::TransportError::kOk && resp.qmiError() == 0x0046) {
                    // QMI_ERR_NO_ENTRY / no active calls -> empty list with RadioError::NONE
                    std::lock_guard<std::mutex> lk(mu_);
                    active_calls_.clear();
                    syncAudioHookLocked();
                } else {
                    err = qmiToRadioError(resp);
                    std::lock_guard<std::mutex> lk(mu_);
                    calls = buildAidlCallsLocked();
                }
                if (auto r = getResponse()) {
                    r->getCurrentCallsResponse(makeResponseInfo(serial, err), calls);
                }
            });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getLastCallFailCause(int32_t serial) {
    aidl_voice::LastCallFailCauseInfo fail_info{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        fail_info.causeCode = last_fail_cause_;
        if (last_vendor_cause_ != 0) {
            fail_info.vendorCause = std::to_string(last_vendor_cause_);
        }
    }
    if (auto r = getResponse()) {
        r->getLastCallFailCauseResponse(makeResponseInfo(serial, RadioError::NONE), fail_info);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::startDtmf(int32_t serial, const std::string& s) {
    std::shared_ptr<qmi::QmiClient> client;
    uint8_t call_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        call_id = findCallIdByStatesLocked({kQmiCallStateConversation, kQmiCallStateAlerting});
        if (call_id != 0) {
            active_dtmf_call_id_ = call_id;
        }
    }
    if (!client || !client->isAvailable() || call_id == 0 || s.empty()) {
        if (auto r = getResponse()) {
            r->startDtmfResponse(makeResponseInfo(
                    serial, (call_id == 0 || s.empty()) ? RadioError::INVALID_STATE
                                                        : RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    uint8_t payload[2] = {call_id, static_cast<uint8_t>(s[0])};
    qmi::TlvWriter w;
    w.putBytes(0x01, payload);
    client->sendAsync(kQmiVoiceStartContDtmfReq, w.bytes(), 5000,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->startDtmfResponse(
                                      makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::stopDtmf(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    uint8_t call_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        call_id = active_dtmf_call_id_;
        if (call_id == 0) {
            call_id = findCallIdByStatesLocked({kQmiCallStateConversation, kQmiCallStateAlerting});
        }
        active_dtmf_call_id_ = 0;
    }
    if (!client || !client->isAvailable() || call_id == 0) {
        if (auto r = getResponse()) {
            r->stopDtmfResponse(makeResponseInfo(serial, RadioError::NONE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x01, call_id);
    client->sendAsync(kQmiVoiceStopContDtmfReq, w.bytes(), 5000, [this, serial](qmi::Response resp) {
        if (auto r = getResponse()) {
            r->stopDtmfResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::sendDtmf(int32_t serial, const std::string& s) {
    std::shared_ptr<qmi::QmiClient> client;
    uint8_t call_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        call_id = findCallIdByStatesLocked({kQmiCallStateConversation, kQmiCallStateAlerting});
    }
    if (!client || !client->isAvailable() || call_id == 0 || s.empty()) {
        if (auto r = getResponse()) {
            r->sendDtmfResponse(makeResponseInfo(
                    serial, (call_id == 0 || s.empty()) ? RadioError::INVALID_STATE
                                                        : RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    std::vector<uint8_t> payload;
    payload.reserve(2 + s.size());
    payload.push_back(call_id);
    payload.push_back(static_cast<uint8_t>(std::min<size_t>(s.size(), 255)));
    for (size_t i = 0; i < std::min<size_t>(s.size(), 255); ++i) {
        payload.push_back(static_cast<uint8_t>(s[i]));
    }
    qmi::TlvWriter w;
    w.putBytes(0x01, payload);
    client->sendAsync(kQmiVoiceBurstDtmfReq, w.bytes(), 5000, [this, serial](qmi::Response resp) {
        if (auto r = getResponse()) {
            r->sendDtmfResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setMute(int32_t serial, bool enable) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        audio_hook_.setMicMute(enable);
    }
    if (auto r = getResponse()) {
        r->setMuteResponse(makeResponseInfo(serial, RadioError::NONE));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getMute(int32_t serial) {
    bool muted = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        muted = audio_hook_.isMicMute();
    }
    if (auto r = getResponse()) {
        r->getMuteResponse(makeResponseInfo(serial, RadioError::NONE), muted);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getTtyMode(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    aidl_voice::TtyMode cached = aidl_voice::TtyMode::OFF;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
        cached = tty_mode_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->getTtyModeResponse(makeResponseInfo(serial, RadioError::NONE), cached);
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x11, 1);  // request tty_mode TLV
    client->sendAsync(kQmiVoiceGetConfigReq, w.bytes(), 5000,
                      [this, serial, cached](qmi::Response resp) {
                          aidl_voice::TtyMode mode = cached;
                          if (resp.ok()) {
                              if (auto v = resp.msg.getScalar<uint8_t>(0x11)) {
                                  mode = mapQmiToTty(*v);
                                  std::lock_guard<std::mutex> lk(mu_);
                                  tty_mode_ = mode;
                              }
                          }
                          if (auto r = getResponse()) {
                              r->getTtyModeResponse(makeResponseInfo(serial, RadioError::NONE),
                                                    mode);
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setTtyMode(int32_t serial, aidl_voice::TtyMode mode) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        tty_mode_ = mode;
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->setTtyModeResponse(makeResponseInfo(serial, RadioError::NONE));
        }
        return ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x11, mapTtyToQmi(mode));
    client->sendAsync(kQmiVoiceSetConfigReq, w.bytes(), 5000, [this, serial](qmi::Response resp) {
        if (auto r = getResponse()) {
            r->setTtyModeResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::sendUssd(int32_t serial, const std::string& ussd) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable() || ussd.empty()) {
        if (auto r = getResponse()) {
            r->sendUssdResponse(makeResponseInfo(
                    serial, ussd.empty() ? RadioError::INVALID_ARGUMENTS
                                         : RadioError::RADIO_NOT_AVAILABLE));
        }
        return ndk::ScopedAStatus::ok();
    }

    std::vector<uint8_t> payload;
    const size_t n = std::min<size_t>(ussd.size(), 182);
    payload.reserve(2 + n);
    payload.push_back(0x01);  // ASCII DCS
    payload.push_back(static_cast<uint8_t>(n));
    payload.insert(payload.end(), ussd.begin(), ussd.begin() + static_cast<ptrdiff_t>(n));

    qmi::TlvWriter w;
    w.putBytes(0x01, payload);
    client->sendAsync(kQmiVoiceOrigUssdNoWaitReq, w.bytes(), kDefaultVoiceTimeoutMs,
                      [this, serial](qmi::Response resp) {
                          if (auto r = getResponse()) {
                              r->sendUssdResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
                          }
                      });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::cancelPendingUssd(int32_t serial) {
    std::shared_ptr<qmi::QmiClient> client;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ensureQmiClientLocked();
        client = voice_client_;
    }
    if (!client || !client->isAvailable()) {
        if (auto r = getResponse()) {
            r->cancelPendingUssdResponse(makeResponseInfo(serial, RadioError::NONE));
        }
        return ndk::ScopedAStatus::ok();
    }
    client->sendAsync(kQmiVoiceCancelUssdReq, {}, 5000, [this, serial](qmi::Response resp) {
        if (auto r = getResponse()) {
            r->cancelPendingUssdResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::isVoNrEnabled(int32_t serial) {
    if (auto r = getResponse()) {
        r->isVoNrEnabledResponse(makeResponseInfo(serial, RadioError::NONE), false);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setVoNrEnabled(int32_t serial, bool /*enable*/) {
    if (auto r = getResponse()) {
        r->setVoNrEnabledResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

// Supplementary services & deprecated CDMA methods (graceful REQUEST_NOT_SUPPORTED)

ndk::ScopedAStatus RadioVoice::exitEmergencyCallbackMode(int32_t serial) {
    if (auto r = getResponse()) {
        r->exitEmergencyCallbackModeResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getCallForwardStatus(int32_t serial,
                                                    const aidl_voice::CallForwardInfo& /*info*/) {
    if (auto r = getResponse()) {
        r->getCallForwardStatusResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setCallForward(int32_t serial,
                                              const aidl_voice::CallForwardInfo& /*info*/) {
    if (auto r = getResponse()) {
        r->setCallForwardResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getCallWaiting(int32_t serial, int32_t /*serviceClass*/) {
    if (auto r = getResponse()) {
        r->getCallWaitingResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                                  false, 0);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setCallWaiting(int32_t serial, bool /*enable*/,
                                              int32_t /*serviceClass*/) {
    if (auto r = getResponse()) {
        r->setCallWaitingResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getClip(int32_t serial) {
    if (auto r = getResponse()) {
        r->getClipResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                           aidl_voice::ClipStatus::UNKNOWN);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getClir(int32_t serial) {
    if (auto r = getResponse()) {
        r->getClirResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), 0, 0);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setClir(int32_t serial, int32_t /*status*/) {
    if (auto r = getResponse()) {
        r->setClirResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::getPreferredVoicePrivacy(int32_t serial) {
    if (auto r = getResponse()) {
        r->getPreferredVoicePrivacyResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::setPreferredVoicePrivacy(int32_t serial, bool /*enable*/) {
    if (auto r = getResponse()) {
        r->setPreferredVoicePrivacyResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::handleStkCallSetupRequestFromSim(int32_t serial, bool /*accept*/) {
    if (auto r = getResponse()) {
        r->handleStkCallSetupRequestFromSimResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::sendBurstDtmf(int32_t serial, const std::string& /*dtmf*/,
                                             int32_t /*on*/, int32_t /*off*/) {
    if (auto r = getResponse()) {
        r->sendBurstDtmfResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RadioVoice::sendCdmaFeatureCode(int32_t serial,
                                                   const std::string& /*featureCode*/) {
    if (auto r = getResponse()) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        r->sendCdmaFeatureCodeResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
#pragma clang diagnostic pop
    }
    return ndk::ScopedAStatus::ok();
}

std::shared_ptr<ndk::ICInterface> createRadioVoice(std::shared_ptr<RadioSlotContext> ctx) {
    return ndk::SharedRefBase::make<RadioVoice>(std::move(ctx));
}

}  // namespace t545::radio
