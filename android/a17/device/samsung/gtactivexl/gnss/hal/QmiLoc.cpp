// SPDX-License-Identifier: Apache-2.0
// T545: minimal QMI LOC client. Message ids and TLVs follow location_service_v02. Only session
// control and aiding are sent: nothing here changes a setting the modem keeps in NV.
// Privacy: this file never logs coordinates or NMEA text.
#define LOG_TAG "t545-gnss-qmi"

#include "QmiLoc.h"

#include <errno.h>
#include <log/log.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace t545 {

namespace {
constexpr uint32_t kLocService = 16;
constexpr uint16_t kInformClientRevision = 0x0020;
constexpr uint16_t kRegEvents = 0x0021;
constexpr uint16_t kStart = 0x0022;
constexpr uint16_t kStop = 0x0023;
constexpr uint16_t kEventPosition = 0x0024;
constexpr uint16_t kEventSvInfo = 0x0025;
constexpr uint16_t kEventNmea = 0x0026;
constexpr uint16_t kEventEngineState = 0x002B;
constexpr uint16_t kEventFixSessionState = 0x002C;
constexpr uint16_t kInjectUtcTime = 0x0038;
// position report | SV info | NMEA | engine state | fix session state
constexpr uint64_t kEventMask = 0x1 | 0x2 | 0x4 | 0x80 | 0x100;
constexpr uint8_t kSessionId = 1;
constexpr size_t kSvRecordSize = 28;  // packed qmiLocSvInfoStructT_v02

template <typename T>
void put(std::vector<uint8_t>& out, uint8_t type, T value) {
    out.push_back(type);
    const uint16_t len = sizeof(T);
    const uint8_t* l = reinterpret_cast<const uint8_t*>(&len);
    const uint8_t* v = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), l, l + 2);
    out.insert(out.end(), v, v + sizeof(T));
}

template <typename T>
bool get(const uint8_t* v, size_t len, T* out) {
    if (len != sizeof(T)) return false;
    memcpy(out, v, sizeof(T));
    return true;
}
}  // namespace

void QmiLoc::run() {
    mThread = std::thread([this] { loop(); });
}

void QmiLoc::lookup() {
    struct sockaddr_qrtr sq {};
    socklen_t sl = sizeof(sq);
    getsockname(mFd, reinterpret_cast<struct sockaddr*>(&sq), &sl);
    struct qrtr_ctrl_pkt pkt {};
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = kLocService;
    sq.sq_port = QRTR_PORT_CTRL;
    // The name service answers now, and again whenever the modem registers the service anew.
    if (sendto(mFd, &pkt, sizeof(pkt), 0, reinterpret_cast<struct sockaddr*>(&sq), sizeof(sq)) < 0)
        ALOGE("QRTR lookup failed: %s", strerror(errno));
}

// The caller holds mLock.
void QmiLoc::request(uint16_t msg, const std::vector<uint8_t>& tlvs) {
    if (!mHaveService) return;
    std::vector<uint8_t> b(7);
    const uint16_t len = tlvs.size();
    b[0] = 0;  // request
    memcpy(&b[1], &mTxn, 2);
    memcpy(&b[3], &msg, 2);
    memcpy(&b[5], &len, 2);
    b.insert(b.end(), tlvs.begin(), tlvs.end());
    mTxn++;
    if (sendto(mFd, b.data(), b.size(), 0, reinterpret_cast<struct sockaddr*>(&mService),
               sizeof(mService)) < 0)
        ALOGE("QMI LOC request 0x%04x failed: %s", msg, strerror(errno));
}

void QmiLoc::hello() {
    std::vector<uint8_t> t;
    put<uint32_t>(t, 0x01, 2);  // client revision
    request(kInformClientRevision, t);
    t.clear();
    put<uint64_t>(t, 0x01, kEventMask);
    request(kRegEvents, t);
}

void QmiLoc::sendStart() {
    std::vector<uint8_t> t;
    put<uint8_t>(t, 0x01, kSessionId);
    put<uint32_t>(t, 0x10, 1);            // periodic fixes
    put<uint32_t>(t, 0x11, 3);            // high accuracy
    put<uint32_t>(t, 0x12, 1);            // intermediate reports on
    put<uint32_t>(t, 0x13, mIntervalMs);  // minimum interval
    request(kStart, t);
}

void QmiLoc::start(uint32_t intervalMs) {
    std::lock_guard<std::mutex> l(mLock);
    mWanted = true;
    mIntervalMs = intervalMs < 100 ? 1000 : intervalMs;
    sendStart();
}

void QmiLoc::stop() {
    std::lock_guard<std::mutex> l(mLock);
    mWanted = false;
    std::vector<uint8_t> t;
    put<uint8_t>(t, 0x01, kSessionId);
    request(kStop, t);
}

void QmiLoc::injectTime(uint64_t utcMs, uint32_t uncertaintyMs) {
    std::lock_guard<std::mutex> l(mLock);
    std::vector<uint8_t> t;
    put<uint64_t>(t, 0x01, utcMs);
    put<uint32_t>(t, 0x02, uncertaintyMs);
    request(kInjectUtcTime, t);
}

// Runs on the receive thread, without mLock.
void QmiLoc::indication(uint16_t msg, const uint8_t* p, size_t len) {
    LocPosition pos{};
    bool hasLat = false, hasLon = false;
    uint32_t status = 0xffffffff, state = 0;
    std::vector<LocSv> svs;
    bool svSeen = false;
    std::string tlvList;

    for (const uint8_t* end = p + len; p + 3 <= end;) {
        const uint8_t type = p[0];
        uint16_t l;
        memcpy(&l, p + 1, 2);
        const uint8_t* v = p + 3;
        if (v + l > end) break;
        p = v + l;
        if (msg == kEventPosition || msg == kEventSvInfo)
            tlvList += " " + std::to_string(type) + ":" + std::to_string(l);

        if (msg == kEventPosition) {
            switch (type) {
            case 0x01: get(v, l, &status); break;
            case 0x10: hasLat = get(v, l, &pos.latitude); break;
            case 0x11: hasLon = get(v, l, &pos.longitude); break;
            case 0x12: pos.hasHorUnc = get(v, l, &pos.horUnc); break;
            case 0x18: pos.hasSpeed = get(v, l, &pos.speed); break;
            case 0x19: pos.hasSpeedUnc = get(v, l, &pos.speedUnc); break;
            case 0x1A: pos.hasAlt = get(v, l, &pos.alt); break;
            case 0x1C: pos.hasVertUnc = get(v, l, &pos.vertUnc); break;
            case 0x20: pos.hasHeading = get(v, l, &pos.heading); break;
            case 0x21: pos.hasHeadingUnc = get(v, l, &pos.headingUnc); break;
            case 0x25: pos.hasUtc = get(v, l, &pos.utcMs); break;
            case 0x2C:
                if (l >= 1 && l == 1 + 2 * v[0]) {
                    pos.svUsed.resize(v[0]);
                    memcpy(pos.svUsed.data(), v + 1, 2 * v[0]);
                }
                break;
            }
        } else if (msg == kEventSvInfo) {
            if (type != 0x10 || l < 1) continue;
            svSeen = true;
            const size_t count = v[0];
            if (count && static_cast<size_t>(l - 1) != count * kSvRecordSize) {
                ALOGE("Unexpected SV list layout: %zu satellites in %u bytes", count, l - 1);
                continue;
            }
            for (size_t i = 0; i < count; i++) {
                const uint8_t* s = v + 1 + i * kSvRecordSize;
                uint32_t valid;
                LocSv sv{};
                memcpy(&valid, s, 4);
                memcpy(&sv.system, s + 4, 4);
                memcpy(&sv.svId, s + 8, 2);
                memcpy(&sv.status, s + 11, 4);
                sv.infoMask = s[15];
                memcpy(&sv.elevation, s + 16, 4);
                memcpy(&sv.azimuth, s + 20, 4);
                memcpy(&sv.snr, s + 24, 4);
                if (!(valid & 0x1) || !(valid & 0x2)) continue;  // system and id are required
                if (!(valid & 0x10)) sv.infoMask = 0;
                if (!(valid & 0x20)) sv.elevation = 0;
                if (!(valid & 0x40)) sv.azimuth = 0;
                if (!(valid & 0x80)) sv.snr = 0;
                svs.push_back(sv);
            }
        } else if (msg == kEventNmea) {
            if (type == 0x01 && l > 0 && onNmea) {
                const char* text = reinterpret_cast<const char*>(v);
                onNmea(std::string(text, strnlen(text, l)));
            }
        } else if (msg == kEventEngineState || msg == kEventFixSessionState) {
            if (type == 0x01) get(v, l, &state);
        }
    }

    if (msg == kEventPosition) {
        if (status != 0 || !hasLat || !hasLon) return;  // final reports with a position only
        if (pos.latitude < -90 || pos.latitude > 90 || pos.longitude < -180 || pos.longitude > 180)
            return;
        if (!mLoggedPos) {
            mLoggedPos = true;
            ALOGI("first fix, TLVs (type:length):%s", tlvList.c_str());
        }
        if (onPosition) onPosition(pos);
    } else if (msg == kEventSvInfo) {
        if (svSeen && !mLoggedSv && !svs.empty()) {
            mLoggedSv = true;
            ALOGI("first SV report, %zu satellites, TLVs (type:length):%s", svs.size(),
                  tlvList.c_str());
        }
        if (svSeen && onSv) onSv(svs);
    } else if (msg == kEventEngineState) {
        if (onEngine) onEngine(state == 1);
    } else if (msg == kEventFixSessionState) {
        if (onSession) onSession(state == 1);
    }
}

void QmiLoc::loop() {
    for (;;) {
        mFd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (mFd >= 0) break;
        ALOGE("AF_QIPCRTR socket: %s, retrying", strerror(errno));
        sleep(5);
    }
    lookup();
    uint8_t buf[8192];
    for (;;) {
        struct sockaddr_qrtr from {};
        socklen_t fl = sizeof(from);
        // Wait in poll(), not in recvfrom(): a blocking QRTR receive holds the socket lock, and
        // every sendto() from a binder thread then hangs until the next packet arrives.
        struct pollfd pfd = {.fd = mFd, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, -1) < 0) continue;
        const ssize_t n = recvfrom(mFd, buf, sizeof(buf), MSG_DONTWAIT,
                                   reinterpret_cast<struct sockaddr*>(&from), &fl);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            // ENETRESET: a remote node restarted. The name service reports the service again.
            ALOGW("recvfrom: %s", strerror(errno));
            usleep(200 * 1000);
            continue;
        }
        if (from.sq_port == QRTR_PORT_CTRL) {
            struct qrtr_ctrl_pkt pkt {};
            if (static_cast<size_t>(n) < sizeof(pkt)) continue;
            memcpy(&pkt, buf, sizeof(pkt));
            std::lock_guard<std::mutex> l(mLock);
            if (pkt.cmd == QRTR_TYPE_NEW_SERVER && pkt.server.service == kLocService) {
                mService.sq_family = AF_QIPCRTR;
                mService.sq_node = pkt.server.node;
                mService.sq_port = pkt.server.port;
                mHaveService = true;
                ALOGI("QMI LOC service at node %u port %u", mService.sq_node, mService.sq_port);
                hello();
                if (mWanted) sendStart();
            } else if (pkt.cmd == QRTR_TYPE_DEL_SERVER && mHaveService &&
                       pkt.server.node == mService.sq_node &&
                       pkt.server.port == mService.sq_port) {
                mHaveService = false;
                ALOGW("QMI LOC service is gone, waiting for it to return");
            }
            continue;
        }
        if (n < 7 || buf[0] != 4) continue;  // indications only: responses carry nothing we use
        uint16_t msg, len;
        memcpy(&msg, buf + 3, 2);
        memcpy(&len, buf + 5, 2);
        if (static_cast<size_t>(n) < 7u + len) continue;
        indication(msg, buf + 7, len);
    }
}

}  // namespace t545
