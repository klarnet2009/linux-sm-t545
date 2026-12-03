// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module C: VoiceAudioHook implementation
// Coordinates CSFB voice call state between IRadioVoice (QMI VOICE=9) and
// the Android Audio HAL (com.android.hardware.audio / primary::VoiceCallController).

#define LOG_TAG "t545-voice-hook"

#include <android-base/properties.h>
#include <log/log.h>
#include <t545radio/voice_audio_hook.h>

namespace t545::radio {

namespace {

const char* stateToPropString(VoiceCallAudioState state) {
    switch (state) {
        case VoiceCallAudioState::kIdle:
            return "idle";
        case VoiceCallAudioState::kRinging:
            return "ringing";
        case VoiceCallAudioState::kActive:
            return "active";
    }
    return "idle";
}

}  // namespace

void VoiceAudioHook::onCallStateChanged(VoiceCallAudioState state, uint8_t call_rat) {
    if (state_ == state) {
        return;
    }
    state_ = state;
    const char* prop_val = stateToPropString(state);
    if (!::android::base::SetProperty(kCallStateProp, prop_val)) {
        ALOGW("failed to set %s=%s (rat=%u)", kCallStateProp, prop_val, call_rat);
    } else {
        ALOGI("voice call audio state -> %s (rat=%u)", prop_val, call_rat);
    }
    if (state == VoiceCallAudioState::kIdle && muted_) {
        setMicMute(false);
    }
}

void VoiceAudioHook::setMicMute(bool muted) {
    muted_ = muted;
    const char* prop_val = muted ? "1" : "0";
    if (!::android::base::SetProperty(kMicMuteProp, prop_val)) {
        ALOGW("failed to set %s=%s", kMicMuteProp, prop_val);
    } else {
        ALOGI("voice mic mute -> %s", prop_val);
    }
}

}  // namespace t545::radio
