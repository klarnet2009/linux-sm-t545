// SPDX-License-Identifier: Apache-2.0
// T545: AIDL GNSS HAL on top of the modem's QMI LOC service.
// Privacy: this file never logs coordinates. It logs satellite counts, C/N0 and accuracy only.
#define LOG_TAG "t545-gnss"

#include "Gnss.h"

#include <log/log.h>
#include <time.h>
#include <utils/SystemClock.h>

namespace aidl::android::hardware::gnss {

namespace {
using GnssSvInfo = IGnssCallback::GnssSvInfo;
using GnssSvFlags = IGnssCallback::GnssSvFlags;
using GnssStatusValue = IGnssCallback::GnssStatusValue;

ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ElapsedRealtime elapsedNow() {
    return {.flags = ElapsedRealtime::HAS_TIMESTAMP_NS,
            .timestampNs = ::android::elapsedRealtimeNano(),
            .timeUncertaintyNs = 0};
}

// Maps a QMI LOC satellite (system, id) to the Android constellation, svid and L1 carrier.
bool mapSv(const t545::LocSv& in, GnssSvInfo* out) {
    switch (in.system) {
    case 1:  // GPS 1..32
        out->constellation = GnssConstellationType::GPS;
        out->svid = in.svId;
        out->carrierFrequencyHz = 1575420000;
        return in.svId >= 1 && in.svId <= 32;
    case 2:  // Galileo 301..336
        out->constellation = GnssConstellationType::GALILEO;
        out->svid = in.svId - 300;
        out->carrierFrequencyHz = 1575420000;
        return in.svId > 300 && in.svId <= 336;
    case 3:  // SBAS 33..64 are PRN 120..151
        out->constellation = GnssConstellationType::SBAS;
        out->svid = in.svId + 87;
        out->carrierFrequencyHz = 1575420000;
        return in.svId >= 33 && in.svId <= 64;
    case 4:  // BeiDou 201..237 (4 is the old name COMPASS, 6 is BDS)
    case 6:
        out->constellation = GnssConstellationType::BEIDOU;
        out->svid = in.svId - 200;
        out->carrierFrequencyHz = 1561098000;
        return in.svId > 200 && in.svId <= 237;
    case 5:  // GLONASS (centre frequency: the FCN is not reported). This modem sends the slot
             // 1..24 as is; the QMI LOC definition says 65..96.
        out->constellation = GnssConstellationType::GLONASS;
        out->svid = in.svId > 64 ? in.svId - 64 : in.svId;
        out->carrierFrequencyHz = 1602000000;
        return (in.svId >= 1 && in.svId <= 32) || (in.svId > 64 && in.svId <= 96);
    case 7:  // QZSS 193..197
        out->constellation = GnssConstellationType::QZSS;
        out->svid = in.svId;
        out->carrierFrequencyHz = 1575420000;
        return in.svId >= 193 && in.svId <= 200;
    }
    return false;
}

int svKey(GnssConstellationType c, int svid) {
    return (static_cast<int>(c) << 16) | svid;
}

// Maps a satellite id of the position report's "SVs used" list (one QMI number space for all
// systems: GPS 1..32, SBAS 33..64, GLONASS 65..96, QZSS 193..200, BeiDou 201..263, Galileo
// 301..336) to the key mapSv() gives the same satellite in the SV report.
bool usedKey(uint16_t id, int* key) {
    if (id >= 1 && id <= 32) {
        *key = svKey(GnssConstellationType::GPS, id);
    } else if (id >= 33 && id <= 64) {
        *key = svKey(GnssConstellationType::SBAS, id + 87);
    } else if (id >= 65 && id <= 96) {
        *key = svKey(GnssConstellationType::GLONASS, id - 64);
    } else if (id >= 193 && id <= 200) {
        *key = svKey(GnssConstellationType::QZSS, id);
    } else if (id >= 201 && id <= 263) {
        *key = svKey(GnssConstellationType::BEIDOU, id - 200);
    } else if (id >= 301 && id <= 336) {
        *key = svKey(GnssConstellationType::GALILEO, id - 300);
    } else {
        return false;
    }
    return true;
}
}  // namespace

Gnss::Gnss() : mDeathRecipient(AIBinder_DeathRecipient_new(&Gnss::onClientDied)) {
    mLoc.onSv = [this](const std::vector<t545::LocSv>& svs) { onSv(svs); };
    mLoc.onPosition = [this](const t545::LocPosition& pos) { onPosition(pos); };
    mLoc.onEngine = [this](bool on) { onEngine(on); };
    mLoc.onSession = [this](bool started) { onSession(started); };
    mLoc.onNmea = [this](const std::string& nmea) {
        std::shared_ptr<IGnssCallback> cb;
        {
            std::lock_guard<std::mutex> l(mLock);
            if (!mNmea) return;
            cb = mCallback;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        if (cb) cb->gnssNmeaCb(ts.tv_sec * 1000LL + ts.tv_nsec / 1000000, nmea);
    };
    mLoc.run();
}

std::shared_ptr<IGnssCallback> Gnss::callback() {
    std::lock_guard<std::mutex> l(mLock);
    return mCallback;
}

// Runs on the QMI thread. In periodic mode the modem reports "session finished" and "session
// started" around every fix; forwarding those made the framework see GNSS stop and start every
// second. Only the first start after start() and the end after stop() reach the framework.
void Gnss::onSession(bool started) {
    std::shared_ptr<IGnssCallback> cb;
    bool begin = false, end = false, wantTime = false;
    {
        std::lock_guard<std::mutex> l(mLock);
        cb = mCallback;
        if (started && mStarted) {
            begin = !mSessionReported;
            mSessionReported = true;
            wantTime = !mTimeRequested;
            mTimeRequested = true;
        } else if (!started && !mStarted && mSessionReported) {
            end = true;
            mSessionReported = false;
        }
    }
    if (begin || end) ALOGI("fix session %s", begin ? "started" : "ended");
    if (!cb) return;
    if (begin) cb->gnssStatusCb(GnssStatusValue::SESSION_BEGIN);
    if (end) cb->gnssStatusCb(GnssStatusValue::SESSION_END);
    // Ask for time here, on the QMI thread, once per start(). Calling back from start() deadlocks:
    // the framework answers with injectTime() while it still waits for start() to return.
    // Without time the modem reports no satellites at all.
    if (wantTime) cb->gnssRequestTimeCb();
}

// Runs on the QMI thread: forwards engine changes only, not repeats.
void Gnss::onEngine(bool on) {
    std::shared_ptr<IGnssCallback> cb;
    {
        std::lock_guard<std::mutex> l(mLock);
        if (mEngineReported == (on ? 1 : 0)) return;
        mEngineReported = on ? 1 : 0;
        cb = mCallback;
    }
    if (cb) cb->gnssStatusCb(on ? GnssStatusValue::ENGINE_ON : GnssStatusValue::ENGINE_OFF);
}

// The framework process died: stop the engine, or it keeps running with nobody listening.
void Gnss::onClientDied(void* cookie) {
    ALOGW("GNSS client died, stopping the session");
    static_cast<Gnss*>(cookie)->close();
}

ndk::ScopedAStatus Gnss::setCallback(const std::shared_ptr<IGnssCallback>& callback) {
    if (callback == nullptr) return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_INVALID_ARGUMENT);
    {
        std::lock_guard<std::mutex> l(mLock);
        mCallback = callback;
    }
    AIBinder_linkToDeath(callback->asBinder().get(), mDeathRecipient.get(), this);
    // ON_DEMAND_TIME: the framework answers gnssRequestTimeCb() with injectTime().
    callback->gnssSetCapabilitiesCb(IGnssCallback::CAPABILITY_SCHEDULING |
                                    IGnssCallback::CAPABILITY_SINGLE_SHOT |
                                    IGnssCallback::CAPABILITY_ON_DEMAND_TIME);
    callback->gnssSetSystemInfoCb({.yearOfHw = 2018, .name = "T545 QMI LOC (SDM670 modem)"});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::start() {
    int interval;
    {
        std::lock_guard<std::mutex> l(mLock);
        mStarted = true;
        mTimeRequested = false;
        interval = mIntervalMs;
    }
    ALOGI("start, interval %d ms", interval);
    mLoc.start(interval);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stop() {
    {
        std::lock_guard<std::mutex> l(mLock);
        if (!mStarted) return ndk::ScopedAStatus::ok();
        mStarted = false;
        mSvUsed.clear();
    }
    ALOGI("stop");
    mLoc.stop();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::close() {
    stop();
    std::lock_guard<std::mutex> l(mLock);
    mCallback = nullptr;
    mSvStatus = false;
    mNmea = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectTime(int64_t timeMs, int64_t timeReferenceMs, int uncertaintyMs) {
    // |timeMs| was valid at elapsed realtime |timeReferenceMs|.
    const int64_t now = timeMs + (::android::elapsedRealtime() - timeReferenceMs);
    if (now > 0) mLoc.injectTime(now, uncertaintyMs > 0 ? uncertaintyMs : 100);
    return ndk::ScopedAStatus::ok();
}

// Position aiding is not sent to the modem.
ndk::ScopedAStatus Gnss::injectLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectBestLocation(const GnssLocation&) {
    return ndk::ScopedAStatus::ok();
}

// Deliberately a no-op: deleting aiding data changes what the modem keeps in its EFS.
ndk::ScopedAStatus Gnss::deleteAidingData(GnssAidingData) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::setPositionMode(const PositionModeOptions& options) {
    std::lock_guard<std::mutex> l(mLock);
    mIntervalMs = options.minIntervalMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startSvStatus() {
    std::lock_guard<std::mutex> l(mLock);
    mSvStatus = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopSvStatus() {
    std::lock_guard<std::mutex> l(mLock);
    mSvStatus = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startNmea() {
    std::lock_guard<std::mutex> l(mLock);
    mNmea = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopNmea() {
    std::lock_guard<std::mutex> l(mLock);
    mNmea = false;
    return ndk::ScopedAStatus::ok();
}

void Gnss::onSv(const std::vector<t545::LocSv>& svs) {
    std::shared_ptr<IGnssCallback> cb;
    std::set<int> used;
    {
        std::lock_guard<std::mutex> l(mLock);
        if (!mSvStatus || !mStarted) return;
        cb = mCallback;
        used = mSvUsed;
    }
    if (!cb) return;

    std::vector<GnssSvInfo> list;
    float best = 0;
    int tracked = 0, flaggedUsed = 0;
    for (const auto& sv : svs) {
        GnssSvInfo info{};
        if (!mapSv(sv, &info)) continue;
        info.cN0Dbhz = sv.snr;
        info.basebandCN0DbHz = sv.snr;  // the modem reports one value only
        info.elevationDegrees = sv.elevation;
        info.azimuthDegrees = sv.azimuth;
        info.svFlag = static_cast<int>(GnssSvFlags::HAS_CARRIER_FREQUENCY);
        if (sv.infoMask & 0x1) info.svFlag |= static_cast<int>(GnssSvFlags::HAS_EPHEMERIS_DATA);
        if (sv.infoMask & 0x2) info.svFlag |= static_cast<int>(GnssSvFlags::HAS_ALMANAC_DATA);
        if (used.count(svKey(info.constellation, info.svid))) {
            info.svFlag |= static_cast<int>(GnssSvFlags::USED_IN_FIX);
            flaggedUsed++;
        }
        if (sv.snr > 0) tracked++;
        if (sv.snr > best) best = sv.snr;
        list.push_back(info);
    }
    static int sCount;
    if (sCount++ % 30 == 0) {
        std::string heard;  // QMI system:id of the satellites with signal
        for (const auto& sv : svs)
            if (sv.snr > 0) heard += " " + std::to_string(sv.system) + ":" + std::to_string(sv.svId);
        ALOGI("satellites: %zu reported, %zu listed, %d with signal, best C/N0 %.0f dB-Hz, "
              "%d of %zu used in fix flagged; with signal (QMI system:id):%s",
              svs.size(), list.size(), tracked, best, flaggedUsed, used.size(), heard.c_str());
    }
    cb->gnssSvStatusCb(list);
}

void Gnss::onPosition(const t545::LocPosition& pos) {
    std::shared_ptr<IGnssCallback> cb;
    std::set<int> used;
    std::string unknown;
    for (uint16_t id : pos.svUsed) {
        int key;
        if (usedKey(id, &key))
            used.insert(key);
        else
            unknown += " " + std::to_string(id);
    }
    {
        std::lock_guard<std::mutex> l(mLock);
        if (!mStarted) return;
        cb = mCallback;
        mSvUsed = used;
    }
    if (!cb) return;
    // Satellite ids say nothing about the position: logging them is fine.
    static int sIdLog;
    if (sIdLog++ % 30 == 0) {
        std::string ids;
        for (uint16_t id : pos.svUsed) ids += " " + std::to_string(id);
        ALOGI("SVs used (QMI ids):%s%s%s", ids.c_str(), unknown.empty() ? "" : "; unmapped:",
              unknown.c_str());
    }

    GnssLocation loc{};
    loc.gnssLocationFlags = GnssLocation::HAS_LAT_LONG;
    loc.latitudeDegrees = pos.latitude;
    loc.longitudeDegrees = pos.longitude;
    if (pos.hasAlt) {
        loc.gnssLocationFlags |= GnssLocation::HAS_ALTITUDE;
        loc.altitudeMeters = pos.alt;
    }
    if (pos.hasSpeed) {
        loc.gnssLocationFlags |= GnssLocation::HAS_SPEED;
        loc.speedMetersPerSec = pos.speed;
    }
    if (pos.hasHeading) {
        loc.gnssLocationFlags |= GnssLocation::HAS_BEARING;
        loc.bearingDegrees = pos.heading;
    }
    if (pos.hasHorUnc) {
        loc.gnssLocationFlags |= GnssLocation::HAS_HORIZONTAL_ACCURACY;
        loc.horizontalAccuracyMeters = pos.horUnc;
    }
    if (pos.hasVertUnc) {
        loc.gnssLocationFlags |= GnssLocation::HAS_VERTICAL_ACCURACY;
        loc.verticalAccuracyMeters = pos.vertUnc;
    }
    if (pos.hasSpeedUnc) {
        loc.gnssLocationFlags |= GnssLocation::HAS_SPEED_ACCURACY;
        loc.speedAccuracyMetersPerSecond = pos.speedUnc;
    }
    if (pos.hasHeadingUnc) {
        loc.gnssLocationFlags |= GnssLocation::HAS_BEARING_ACCURACY;
        loc.bearingAccuracyDegrees = pos.headingUnc;
    }
    if (pos.hasUtc) {
        loc.timestampMillis = pos.utcMs;
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        loc.timestampMillis = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    }
    loc.elapsedRealtime = elapsedNow();

    static int sCount;
    if (sCount++ % 30 == 0)
        ALOGI("fix OK, accuracy %.0f m, %zu satellites used", pos.hasHorUnc ? pos.horUnc : -1.0f,
              pos.svUsed.size());
    cb->gnssLocationCb(loc);
}

// Every getter fails: the framework treats a failed call as "not supported". It must not get
// status OK with a null binder (system_server then crashes in GnssPsdsAidl::setCallback).
ndk::ScopedAStatus Gnss::getExtensionPsds(std::shared_ptr<IGnssPsds>* out) {
    *out = nullptr;
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssBatching(std::shared_ptr<IGnssBatching>* out) {
    *out = nullptr;
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>* out) {
    *out = nullptr;
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssNavigationMessage(
        std::shared_ptr<IGnssNavigationMessageInterface>* out) {
    *out = nullptr;
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionMeasurementCorrections(
        std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>* out) {
    *out = nullptr;
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssConfiguration(std::shared_ptr<IGnssConfiguration>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssPowerIndication(std::shared_ptr<IGnssPowerIndication>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssMeasurement(
        std::shared_ptr<IGnssMeasurementInterface>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionAGnss(std::shared_ptr<IAGnss>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionAGnssRil(std::shared_ptr<IAGnssRil>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssDebug(std::shared_ptr<IGnssDebug>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssVisibilityControl(
        std::shared_ptr<visibility_control::IGnssVisibilityControl>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssAntennaInfo(std::shared_ptr<IGnssAntennaInfo>*) {
    return unsupported();
}
ndk::ScopedAStatus Gnss::getExtensionGnssAssistanceInterface(
        std::shared_ptr<gnss_assistance::IGnssAssistanceInterface>*) {
    return unsupported();
}

}  // namespace aidl::android::hardware::gnss
