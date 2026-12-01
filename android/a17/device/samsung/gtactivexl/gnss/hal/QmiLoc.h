// SPDX-License-Identifier: Apache-2.0
// T545: minimal QMI LOC (location service v02, QMI service 16) client over AF_QIPCRTR.
#pragma once

#include <linux/qrtr.h>
#include <stdint.h>

#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace t545 {

struct LocSv {
    uint32_t system;   // 1 GPS, 2 Galileo, 3 SBAS, 4/6 BeiDou, 5 GLONASS, 7 QZSS
    uint16_t svId;     // QMI numbering
    uint32_t status;   // 1 idle, 2 searching, 3 tracking
    uint8_t infoMask;  // bit 0 ephemeris, bit 1 almanac
    float elevation;
    float azimuth;
    float snr;         // C/N0 in dB-Hz
};

struct LocPosition {
    double latitude, longitude;
    bool hasHorUnc, hasAlt, hasVertUnc, hasSpeed, hasSpeedUnc, hasHeading, hasHeadingUnc, hasUtc;
    float horUnc, alt, vertUnc, speed, speedUnc, heading, headingUnc;
    uint64_t utcMs;
    std::vector<uint16_t> svUsed;  // QMI numbering
};

class QmiLoc {
  public:
    std::function<void(const std::vector<LocSv>&)> onSv;
    std::function<void(const LocPosition&)> onPosition;
    std::function<void(bool on)> onEngine;
    std::function<void(bool started)> onSession;
    std::function<void(const std::string&)> onNmea;

    void run();  // starts the receive thread
    void start(uint32_t intervalMs);
    void stop();
    void injectTime(uint64_t utcMs, uint32_t uncertaintyMs);

  private:
    void loop();
    void lookup();
    void hello();
    void sendStart();
    void request(uint16_t msg, const std::vector<uint8_t>& tlvs);
    void indication(uint16_t msg, const uint8_t* p, size_t len);

    int mFd = -1;
    std::thread mThread;
    std::mutex mLock;  // guards the fields below and sends
    bool mHaveService = false;
    struct sockaddr_qrtr mService {};
    uint16_t mTxn = 1;
    bool mWanted = false;  // a fix session is requested
    uint32_t mIntervalMs = 1000;
    bool mLoggedPos = false, mLoggedSv = false;
};

}  // namespace t545
