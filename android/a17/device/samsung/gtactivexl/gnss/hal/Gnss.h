// SPDX-License-Identifier: Apache-2.0
// T545: AIDL GNSS HAL on top of the modem's QMI LOC service (standalone GNSS).
#pragma once

#include <aidl/android/hardware/gnss/BnGnss.h>

#include <mutex>
#include <set>

#include "QmiLoc.h"

namespace aidl::android::hardware::gnss {

class Gnss : public BnGnss {
  public:
    Gnss();

    ndk::ScopedAStatus setCallback(const std::shared_ptr<IGnssCallback>& callback) override;
    ndk::ScopedAStatus start() override;
    ndk::ScopedAStatus stop() override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus injectTime(int64_t timeMs, int64_t timeReferenceMs,
                                  int uncertaintyMs) override;
    ndk::ScopedAStatus injectLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus injectBestLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus deleteAidingData(GnssAidingData aidingDataFlags) override;
    ndk::ScopedAStatus setPositionMode(const PositionModeOptions& options) override;
    ndk::ScopedAStatus startSvStatus() override;
    ndk::ScopedAStatus stopSvStatus() override;
    ndk::ScopedAStatus startNmea() override;
    ndk::ScopedAStatus stopNmea() override;

    // No extension is implemented.
    ndk::ScopedAStatus getExtensionPsds(std::shared_ptr<IGnssPsds>* out) override;
    ndk::ScopedAStatus getExtensionGnssConfiguration(
            std::shared_ptr<IGnssConfiguration>* out) override;
    ndk::ScopedAStatus getExtensionGnssPowerIndication(
            std::shared_ptr<IGnssPowerIndication>* out) override;
    ndk::ScopedAStatus getExtensionGnssMeasurement(
            std::shared_ptr<IGnssMeasurementInterface>* out) override;
    ndk::ScopedAStatus getExtensionGnssBatching(std::shared_ptr<IGnssBatching>* out) override;
    ndk::ScopedAStatus getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>* out) override;
    ndk::ScopedAStatus getExtensionGnssNavigationMessage(
            std::shared_ptr<IGnssNavigationMessageInterface>* out) override;
    ndk::ScopedAStatus getExtensionAGnss(std::shared_ptr<IAGnss>* out) override;
    ndk::ScopedAStatus getExtensionAGnssRil(std::shared_ptr<IAGnssRil>* out) override;
    ndk::ScopedAStatus getExtensionGnssDebug(std::shared_ptr<IGnssDebug>* out) override;
    ndk::ScopedAStatus getExtensionGnssVisibilityControl(
            std::shared_ptr<visibility_control::IGnssVisibilityControl>* out) override;
    ndk::ScopedAStatus getExtensionGnssAntennaInfo(
            std::shared_ptr<IGnssAntennaInfo>* out) override;
    ndk::ScopedAStatus getExtensionMeasurementCorrections(
            std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>* out)
            override;
    ndk::ScopedAStatus getExtensionGnssAssistanceInterface(
            std::shared_ptr<gnss_assistance::IGnssAssistanceInterface>* out) override;

  private:
    std::shared_ptr<IGnssCallback> callback();
    void onSv(const std::vector<t545::LocSv>& svs);
    void onPosition(const t545::LocPosition& pos);
    void onSession(bool started);
    void onEngine(bool on);
    static void onClientDied(void* cookie);

    t545::QmiLoc mLoc;
    ndk::ScopedAIBinder_DeathRecipient mDeathRecipient;
    std::mutex mLock;  // guards the fields below; never held while calling a callback
    std::shared_ptr<IGnssCallback> mCallback;
    bool mStarted = false;
    bool mSvStatus = false;
    bool mNmea = false;
    int mIntervalMs = 1000;
    // The modem ends and restarts its fix session around every periodic fix. The framework must
    // see one SESSION_BEGIN per start() and one SESSION_END after stop(), and one time request.
    bool mSessionReported = false;
    bool mTimeRequested = false;
    int mEngineReported = -1;  // last ENGINE_ON (1) / ENGINE_OFF (0) sent, -1 none
    // Satellites used in the last fix, as (Android constellation << 16) | Android svid: the SV
    // report and the position report number GLONASS differently.
    std::set<int> mSvUsed;
};

}  // namespace aidl::android::hardware::gnss
