// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Frozen Voice <-> Audio HAL IN_CALL coordination interface
// Implemented in Module C (voice/VoiceAudioHook.cpp) in coordination with @lte-voice-audio.
#pragma once

#include <cstdint>

namespace t545::radio {

enum class VoiceCallAudioState : uint8_t {
    kIdle = 0,
    kRinging = 1,
    kActive = 2,
};

// Coordinates CSFB voice call state between IRadioVoice (QMI VOICE=9) and the
// Android Audio HAL (com.android.hardware.audio / q6voice ADSP MVM-CVS-CVP).
class VoiceAudioHook {
  public:
    static constexpr const char* kCallStateProp = "vendor.t545.voice.call_state";
    static constexpr const char* kMicMuteProp = "vendor.t545.voice.mic_mute";

    VoiceAudioHook() = default;
    ~VoiceAudioHook() = default;

    // Updates vendor.t545.voice.call_state ("idle" | "ringing" | "active").
    void onCallStateChanged(VoiceCallAudioState state, uint8_t call_rat);

    // Updates vendor.t545.voice.mic_mute ("0" | "1").
    void setMicMute(bool muted);
    bool isMicMute() const { return muted_; }

  private:
    VoiceCallAudioState state_ = VoiceCallAudioState::kIdle;
    bool muted_ = false;
};

}  // namespace t545::radio
