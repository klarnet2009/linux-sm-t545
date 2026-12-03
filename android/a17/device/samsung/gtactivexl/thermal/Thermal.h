// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <aidl/android/hardware/thermal/BnThermal.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::thermal::impl::t545 {

constexpr size_t kSeverityCount = 7;  // NONE..SHUTDOWN

struct SensorEntry {
    std::string name;
    TemperatureType type;
    std::string tempPath;
    std::string altTempPath;  // optional secondary sensor for virtual skin
    float altOffsetC = 0.0f;
    std::array<float, kSeverityCount> hotThresholds;
    ThrottlingSeverity lastSeverity = ThrottlingSeverity::NONE;
};

struct CoolingEntry {
    std::string name;
    CoolingType type;
    std::string curStatePath;
    int64_t lastValue = -1;
};

struct ThermalCbEntry {
    std::shared_ptr<IThermalChangedCallback> cb;
    bool filterType;
    TemperatureType type;
};

struct CdevCbEntry {
    std::shared_ptr<ICoolingDeviceChangedCallback> cb;
    CoolingType type;
};

class Thermal : public BnThermal {
  public:
    Thermal();
    ~Thermal() override;

    ndk::ScopedAStatus getCoolingDevices(std::vector<CoolingDevice>* _aidl_return) override;
    ndk::ScopedAStatus getCoolingDevicesWithType(
            CoolingType type, std::vector<CoolingDevice>* _aidl_return) override;
    ndk::ScopedAStatus getTemperatures(std::vector<Temperature>* _aidl_return) override;
    ndk::ScopedAStatus getTemperaturesWithType(
            TemperatureType type, std::vector<Temperature>* _aidl_return) override;
    ndk::ScopedAStatus getTemperatureThresholds(
            std::vector<TemperatureThreshold>* _aidl_return) override;
    ndk::ScopedAStatus getTemperatureThresholdsWithType(
            TemperatureType type, std::vector<TemperatureThreshold>* _aidl_return) override;
    ndk::ScopedAStatus registerThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& callback) override;
    ndk::ScopedAStatus registerThermalChangedCallbackWithType(
            const std::shared_ptr<IThermalChangedCallback>& callback,
            TemperatureType type) override;
    ndk::ScopedAStatus unregisterThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& callback) override;
    ndk::ScopedAStatus registerCoolingDeviceChangedCallbackWithType(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback,
            CoolingType type) override;
    ndk::ScopedAStatus unregisterCoolingDeviceChangedCallback(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) override;
    ndk::ScopedAStatus forecastSkinTemperature(int32_t forecastSeconds,
                                               float* _aidl_return) override;

    binder_status_t dump(int fd, const char** args, uint32_t numArgs) override;

  private:
    void discoverSysfs();
    bool readSensorTempC(const SensorEntry& s, float* outTempC) const;
    bool readCoolingState(const CoolingEntry& c, int64_t* outValue) const;
    ThrottlingSeverity computeSeverity(const SensorEntry& s, float tempC,
                                       ThrottlingSeverity prev) const;
    Temperature buildTemperatureLocked(SensorEntry& s);
    void monitorLoop();

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::vector<SensorEntry> sensors_;
    std::vector<CoolingEntry> coolingDevices_;
    std::vector<ThermalCbEntry> thermalCbs_;
    std::vector<CdevCbEntry> cdevCbs_;
    std::thread monitorThread_;
};

}  // namespace aidl::android::hardware::thermal::impl::t545
