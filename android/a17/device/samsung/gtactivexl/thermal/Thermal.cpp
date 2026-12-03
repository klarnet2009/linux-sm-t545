// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "android.hardware.thermal-service.t545"

#include "Thermal.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <dirent.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace aidl::android::hardware::thermal::impl::t545 {

namespace {

constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
constexpr float kHysteresisC = 2.0f;
constexpr auto kPollInterval = std::chrono::seconds(5);

// Realistic SDM670 / SM-T545 hot throttling thresholds (Celsius):
// [NONE, LIGHT, MODERATE, SEVERE, CRITICAL, EMERGENCY, SHUTDOWN]
constexpr std::array<float, kSeverityCount> kCpuThresholds = {
        kNan, 70.0f, 80.0f, 88.0f, 95.0f, 105.0f, 115.0f};
constexpr std::array<float, kSeverityCount> kGpuThresholds = {
        kNan, 70.0f, 80.0f, 88.0f, 95.0f, 105.0f, 115.0f};
constexpr std::array<float, kSeverityCount> kBatteryThresholds = {
        kNan, 42.0f, 45.0f, 48.0f, 52.0f, 56.0f, 60.0f};
constexpr std::array<float, kSeverityCount> kSkinThresholds = {
        kNan, 43.0f, 48.0f, 54.0f, 60.0f, 66.0f, 75.0f};
constexpr std::array<float, kSeverityCount> kPeripheralThresholds = {
        kNan, 65.0f, 75.0f, 85.0f, 95.0f, 105.0f, 115.0f};

bool readInt64File(const std::string& path, int64_t* out) {
    std::string raw;
    if (!::android::base::ReadFileToString(path, &raw)) {
        return false;
    }
    return ::android::base::ParseInt(::android::base::Trim(raw), out);
}

bool readTrimmedFile(const std::string& path, std::string* out) {
    std::string raw;
    if (!::android::base::ReadFileToString(path, &raw)) {
        return false;
    }
    *out = ::android::base::Trim(raw);
    return !out->empty();
}

}  // namespace

Thermal::Thermal() {
    discoverSysfs();
    monitorThread_ = std::thread(&Thermal::monitorLoop, this);
}

Thermal::~Thermal() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (monitorThread_.joinable()) {
        monitorThread_.join();
    }
}

void Thermal::discoverSysfs() {
    std::unordered_map<std::string, std::string> zonePaths;
    DIR* dir = opendir("/sys/class/thermal");
    if (!dir) {
        PLOG(ERROR) << "Failed to open /sys/class/thermal";
        return;
    }

    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name(ent->d_name);
        if (::android::base::StartsWith(name, "thermal_zone")) {
            std::string base = "/sys/class/thermal/" + name;
            std::string type;
            if (readTrimmedFile(base + "/type", &type)) {
                zonePaths[type] = base + "/temp";
            }
        } else if (::android::base::StartsWith(name, "cooling_device")) {
            std::string base = "/sys/class/thermal/" + name;
            std::string type;
            if (!readTrimmedFile(base + "/type", &type)) continue;

            CoolingEntry entry;
            entry.name = type;
            entry.curStatePath = base + "/cur_state";
            if (::android::base::StartsWith(type, "cpufreq-")) {
                entry.type = CoolingType::CPU;
            } else if (type.find("gpu") != std::string::npos) {
                entry.type = CoolingType::GPU;
            } else if (type == "cx") {
                entry.type = CoolingType::COMPONENT;
            } else {
                continue;
            }
            coolingDevices_.push_back(std::move(entry));
        }
    }
    closedir(dir);

    auto addZone = [&](const std::string& sysType, const std::string& halName,
                       TemperatureType type, const std::array<float, kSeverityCount>& thr) {
        auto it = zonePaths.find(sysType);
        if (it == zonePaths.end()) return;
        SensorEntry s;
        s.name = halName;
        s.type = type;
        s.tempPath = it->second;
        s.hotThresholds = thr;
        sensors_.push_back(std::move(s));
    };

    // CPU zones
    addZone("cluster0-thermal", "cluster0", TemperatureType::CPU, kCpuThresholds);
    addZone("cluster1-thermal", "cluster1", TemperatureType::CPU, kCpuThresholds);
    for (int i = 0; i < 8; ++i) {
        std::string z = ::android::base::StringPrintf("cpu%d-thermal", i);
        std::string n = ::android::base::StringPrintf("cpu%d", i);
        addZone(z, n, TemperatureType::CPU, kCpuThresholds);
    }

    // GPU zones
    addZone("gpu0-thermal", "gpu0", TemperatureType::GPU, kGpuThresholds);
    addZone("gpu1-thermal", "gpu1", TemperatureType::GPU, kGpuThresholds);

    // Battery zone
    addZone("battery", "battery", TemperatureType::BATTERY, kBatteryThresholds);

    // Virtual SKIN sensor: max(battery, aoss0-thermal - 4C) so ThermalService,
    // dexopt.thermal-cutoff, and PowerHAL ThermalStateListener receive accurate skin readings.
    {
        auto itBat = zonePaths.find("battery");
        auto itAoss = zonePaths.find("aoss0-thermal");
        if (itBat != zonePaths.end() || itAoss != zonePaths.end()) {
            SensorEntry skin;
            skin.name = "skin";
            skin.type = TemperatureType::SKIN;
            skin.hotThresholds = kSkinThresholds;
            if (itBat != zonePaths.end() && itAoss != zonePaths.end()) {
                skin.tempPath = itBat->second;
                skin.altTempPath = itAoss->second;
                skin.altOffsetC = -4.0f;
            } else if (itBat != zonePaths.end()) {
                skin.tempPath = itBat->second;
            } else {
                skin.tempPath = itAoss->second;
            }
            sensors_.push_back(std::move(skin));
        }
    }

    // Other SoC / peripheral zones
    addZone("modem-thermal", "modem", TemperatureType::MODEM, kPeripheralThresholds);
    addZone("wlan-thermal", "wifi", TemperatureType::WIFI, kPeripheralThresholds);
    addZone("camera-thermal", "camera", TemperatureType::CAMERA, kPeripheralThresholds);
    addZone("mem-thermal", "soc-mem", TemperatureType::SOC, kPeripheralThresholds);

    LOG(INFO) << "Discovered " << sensors_.size() << " thermal sensors and "
              << coolingDevices_.size() << " cooling devices";
}

bool Thermal::readSensorTempC(const SensorEntry& s, float* outTempC) const {
    int64_t milliC = 0;
    bool okPrimary = readInt64File(s.tempPath, &milliC);
    float primaryC = okPrimary ? (static_cast<float>(milliC) / 1000.0f) : kNan;

    if (!s.altTempPath.empty()) {
        int64_t altMilliC = 0;
        if (readInt64File(s.altTempPath, &altMilliC)) {
            float altC = (static_cast<float>(altMilliC) / 1000.0f) + s.altOffsetC;
            if (!okPrimary || altC > primaryC) {
                primaryC = altC;
                okPrimary = true;
            }
        }
    }

    if (!okPrimary) {
        *outTempC = kNan;
        return false;
    }
    *outTempC = primaryC;
    return true;
}

bool Thermal::readCoolingState(const CoolingEntry& c, int64_t* outValue) const {
    return readInt64File(c.curStatePath, outValue);
}

ThrottlingSeverity Thermal::computeSeverity(const SensorEntry& s, float tempC,
                                            ThrottlingSeverity prev) const {
    if (std::isnan(tempC)) {
        return ThrottlingSeverity::NONE;
    }
    size_t prevIdx = static_cast<size_t>(prev);
    size_t best = 0;
    for (size_t i = 1; i < kSeverityCount; ++i) {
        float thr = s.hotThresholds[i];
        if (std::isnan(thr)) continue;
        float effThr = (i <= prevIdx) ? (thr - kHysteresisC) : thr;
        if (tempC >= effThr) {
            best = i;
        }
    }
    return static_cast<ThrottlingSeverity>(best);
}

Temperature Thermal::buildTemperatureLocked(SensorEntry& s) {
    float tempC = kNan;
    readSensorTempC(s, &tempC);
    ThrottlingSeverity sev = computeSeverity(s, tempC, s.lastSeverity);
    s.lastSeverity = sev;

    Temperature t;
    t.type = s.type;
    t.name = s.name;
    t.value = tempC;
    t.throttlingStatus = sev;
    return t;
}

ndk::ScopedAStatus Thermal::getCoolingDevices(std::vector<CoolingDevice>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (auto& c : coolingDevices_) {
        int64_t val = 0;
        if (!readCoolingState(c, &val)) continue;
        c.lastValue = val;
        CoolingDevice out;
        out.type = c.type;
        out.name = c.name;
        out.value = val;
        out.powerLimitMw = 0;
        out.powerMw = 0;
        out.timeWindowMs = 0;
        _aidl_return->push_back(std::move(out));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getCoolingDevicesWithType(
        CoolingType type, std::vector<CoolingDevice>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (auto& c : coolingDevices_) {
        if (c.type != type) continue;
        int64_t val = 0;
        if (!readCoolingState(c, &val)) continue;
        c.lastValue = val;
        CoolingDevice out;
        out.type = c.type;
        out.name = c.name;
        out.value = val;
        out.powerLimitMw = 0;
        out.powerMw = 0;
        out.timeWindowMs = 0;
        _aidl_return->push_back(std::move(out));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperatures(std::vector<Temperature>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (auto& s : sensors_) {
        _aidl_return->push_back(buildTemperatureLocked(s));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperaturesWithType(
        TemperatureType type, std::vector<Temperature>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (auto& s : sensors_) {
        if (s.type != type) continue;
        _aidl_return->push_back(buildTemperatureLocked(s));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperatureThresholds(
        std::vector<TemperatureThreshold>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (const auto& s : sensors_) {
        TemperatureThreshold thr;
        thr.type = s.type;
        thr.name = s.name;
        thr.hotThrottlingThresholds.assign(s.hotThresholds.begin(), s.hotThresholds.end());
        thr.coldThrottlingThresholds.assign(kSeverityCount, kNan);
        _aidl_return->push_back(std::move(thr));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::getTemperatureThresholdsWithType(
        TemperatureType type, std::vector<TemperatureThreshold>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mutex_);
    _aidl_return->clear();
    for (const auto& s : sensors_) {
        if (s.type != type) continue;
        TemperatureThreshold thr;
        thr.type = s.type;
        thr.name = s.name;
        thr.hotThrottlingThresholds.assign(s.hotThresholds.begin(), s.hotThresholds.end());
        thr.coldThrottlingThresholds.assign(kSeverityCount, kNan);
        _aidl_return->push_back(std::move(thr));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Invalid nullptr callback");
    }
    std::vector<Temperature> initial;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& e : thermalCbs_) {
            if (e.cb->asBinder() == callback->asBinder()) {
                return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                        EX_ILLEGAL_ARGUMENT, "Callback already registered");
            }
        }
        thermalCbs_.push_back({callback, false, TemperatureType::UNKNOWN});
        for (auto& s : sensors_) {
            if (s.type == TemperatureType::SKIN) {
                initial.push_back(buildTemperatureLocked(s));
            }
        }
    }
    cv_.notify_one();
    for (const auto& t : initial) {
        callback->notifyThrottling(t);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerThermalChangedCallbackWithType(
        const std::shared_ptr<IThermalChangedCallback>& callback, TemperatureType type) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Invalid nullptr callback");
    }
    std::vector<Temperature> initial;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& e : thermalCbs_) {
            if (e.cb->asBinder() == callback->asBinder()) {
                return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                        EX_ILLEGAL_ARGUMENT, "Callback already registered");
            }
        }
        thermalCbs_.push_back({callback, true, type});
        for (auto& s : sensors_) {
            if (s.type == type) {
                initial.push_back(buildTemperatureLocked(s));
            }
        }
    }
    cv_.notify_one();
    for (const auto& t : initial) {
        callback->notifyThrottling(t);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::unregisterThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Invalid nullptr callback");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::remove_if(thermalCbs_.begin(), thermalCbs_.end(),
                             [&](const ThermalCbEntry& e) {
                                 return e.cb->asBinder() == callback->asBinder();
                             });
    if (it == thermalCbs_.end()) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Callback not registered");
    }
    thermalCbs_.erase(it, thermalCbs_.end());
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback, CoolingType type) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Invalid nullptr callback");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& e : cdevCbs_) {
            if (e.cb->asBinder() == callback->asBinder()) {
                return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                        EX_ILLEGAL_ARGUMENT, "Callback already registered");
            }
        }
        cdevCbs_.push_back({callback, type});
    }
    cv_.notify_one();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::unregisterCoolingDeviceChangedCallback(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Invalid nullptr callback");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::remove_if(cdevCbs_.begin(), cdevCbs_.end(),
                             [&](const CdevCbEntry& e) {
                                 return e.cb->asBinder() == callback->asBinder();
                             });
    if (it == cdevCbs_.end()) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                                "Callback not registered");
    }
    cdevCbs_.erase(it, cdevCbs_.end());
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Thermal::forecastSkinTemperature(int32_t forecastSeconds, float* _aidl_return) {
    if (forecastSeconds < 0) {
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                EX_ILLEGAL_ARGUMENT, "forecastSeconds must be non-negative");
    }
    *_aidl_return = kNan;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

void Thermal::monitorLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        if (thermalCbs_.empty() && cdevCbs_.empty()) {
            cv_.wait(lock, [&] { return stop_ || !thermalCbs_.empty() || !cdevCbs_.empty(); });
            continue;
        }
        cv_.wait_for(lock, kPollInterval, [&] { return stop_; });
        if (stop_) break;

        std::vector<std::pair<std::shared_ptr<IThermalChangedCallback>, Temperature>> pendingTemp;
        for (auto& s : sensors_) {
            float tempC = kNan;
            if (!readSensorTempC(s, &tempC)) continue;
            ThrottlingSeverity prev = s.lastSeverity;
            ThrottlingSeverity cur = computeSeverity(s, tempC, prev);
            if (cur != prev) {
                s.lastSeverity = cur;
                Temperature t;
                t.type = s.type;
                t.name = s.name;
                t.value = tempC;
                t.throttlingStatus = cur;
                for (const auto& cb : thermalCbs_) {
                    if (!cb.filterType || cb.type == s.type) {
                        pendingTemp.emplace_back(cb.cb, t);
                    }
                }
            }
        }

        std::vector<std::pair<std::shared_ptr<ICoolingDeviceChangedCallback>, CoolingDevice>>
                pendingCdev;
        if (!cdevCbs_.empty()) {
            for (auto& c : coolingDevices_) {
                int64_t val = 0;
                if (!readCoolingState(c, &val)) continue;
                if (val != c.lastValue) {
                    c.lastValue = val;
                    CoolingDevice cd;
                    cd.type = c.type;
                    cd.name = c.name;
                    cd.value = val;
                    cd.powerLimitMw = 0;
                    cd.powerMw = 0;
                    cd.timeWindowMs = 0;
                    for (const auto& cb : cdevCbs_) {
                        if (cb.type == c.type) {
                            pendingCdev.emplace_back(cb.cb, cd);
                        }
                    }
                }
            }
        }

        lock.unlock();
        for (const auto& [cb, t] : pendingTemp) {
            auto status = cb->notifyThrottling(t);
            if (!status.isOk()) {
                LOG(WARNING) << "Thermal callback notify failed: " << status.getDescription();
            }
        }
        for (const auto& [cb, cd] : pendingCdev) {
            auto status = cb->notifyCoolingDeviceChanged(cd);
            if (!status.isOk()) {
                LOG(WARNING) << "Cooling callback notify failed: " << status.getDescription();
            }
        }
        lock.lock();
    }
}

binder_status_t Thermal::dump(int fd, const char** /*args*/, uint32_t /*numArgs*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out = "T545 Thermal HAL (AIDL V3)\nSensors:\n";
    for (auto& s : sensors_) {
        Temperature t = buildTemperatureLocked(s);
        out += ::android::base::StringPrintf("  %-12s type=%-2d temp=%.1fC sev=%d\n",
                                           t.name.c_str(), static_cast<int>(t.type), t.value,
                                           static_cast<int>(t.throttlingStatus));
    }
    out += "CoolingDevices:\n";
    for (auto& c : coolingDevices_) {
        int64_t val = -1;
        readCoolingState(c, &val);
        out += ::android::base::StringPrintf("  %-22s type=%-2d state=%lld\n", c.name.c_str(),
                                           static_cast<int>(c.type),
                                           static_cast<long long>(val));
    }
    ::android::base::WriteStringToFd(out, fd);
    return STATUS_OK;
}

}  // namespace aidl::android::hardware::thermal::impl::t545
