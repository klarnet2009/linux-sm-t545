// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Frozen shared QMI-over-QRTR core interface (libt545qmi)
// Owned by Module A (qmi_core); consumed by Modules A, B, and C.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace t545::radio::qmi {

enum class ServiceId : uint32_t {
    kWds = 1,
    kDms = 2,
    kNas = 3,
    kQos = 4,
    kWms = 5,
    kVoice = 9,
    kCat2 = 10,
    kUim = 11,
    kWda = 26,
    kPdc = 36,
    kDsd = 42,
    kImsa = 48,
    kIpa = 49,
};

enum class TransportError : int32_t {
    kOk = 0,
    kServiceDown = -1,
    kTimeout = -2,
    kIoError = -3,
    kInvalidArg = -4,
    kCancelled = -5,
};

struct Tlv {
    uint8_t type = 0;
    std::span<const uint8_t> value;
};

struct Message {
    uint16_t msg_id = 0;
    uint16_t txn_id = 0;
    bool is_indication = false;
    std::vector<uint8_t> raw_tlvs;  // payload after 7-byte QMI header

    // Decodes QMI standard TLV 0x02 (QMI_RESULT_CODE).
    bool hasResult() const;
    uint16_t qmiResult() const;  // 0 = SUCCESS, 1 = FAILURE
    uint16_t qmiError() const;   // 0 = NONE, else QMI_ERR_*

    // Bounds-checked TLV lookup.
    std::optional<std::span<const uint8_t>> findTlv(uint8_t type) const;
    std::vector<Tlv> allTlvs() const;

    template <typename T>
    std::optional<T> getScalar(uint8_t type) const {
        auto v = findTlv(type);
        if (!v || v->size() != sizeof(T)) return std::nullopt;
        T out{};
        __builtin_memcpy(&out, v->data(), sizeof(T));
        return out;
    }

    std::optional<std::string> getString(uint8_t type) const;
};

class TlvWriter {
  public:
    void putBytes(uint8_t type, std::span<const uint8_t> data);
    void putString(uint8_t type, const std::string& s);

    template <typename T>
    void putScalar(uint8_t type, T value) {
        const auto* p = reinterpret_cast<const uint8_t*>(&value);
        putBytes(type, std::span<const uint8_t>(p, sizeof(T)));
    }

    const std::vector<uint8_t>& bytes() const { return buf_; }
    void clear() { buf_.clear(); }

  private:
    std::vector<uint8_t> buf_;
};

struct Response {
    TransportError transport = TransportError::kOk;
    Message msg;

    bool ok() const {
        return transport == TransportError::kOk && msg.hasResult() && msg.qmiResult() == 0;
    }
    uint16_t qmiError() const { return msg.qmiError(); }
};

using ResponseCallback = std::function<void(Response)>;
using IndicationCallback = std::function<void(const Message&)>;
using ServiceStateCallback = std::function<void(bool available)>;

// Represents one independent AF_QIPCRTR client endpoint bound to a QMI service.
// Create one QmiClient per service (DMS, UIM, NAS, WDA, WMS, VOICE) and one
// per active WDS (mux_id, ip_family) PDN session.
class QmiClient {
  public:
    virtual ~QmiClient() = default;

    virtual ServiceId serviceId() const = 0;
    virtual bool isAvailable() const = 0;

    // Non-blocking async QMI request. Callback executes on QmiHub's worker pool
    // (never on the epoll thread).
    virtual void sendAsync(uint16_t msg_id, const std::vector<uint8_t>& tlvs,
                           uint32_t timeout_ms, ResponseCallback cb) = 0;

    // Blocking convenience wrapper. NEVER call from a QmiClient callback!
    virtual Response sendSync(uint16_t msg_id, const std::vector<uint8_t>& tlvs,
                              uint32_t timeout_ms = 5000) = 0;

    virtual void setIndicationCallback(IndicationCallback cb) = 0;
    virtual void setServiceStateCallback(ServiceStateCallback cb) = 0;
};

// Central epoll + QRTR name-service tracker + 2-thread callback executor.
class QmiHub {
  public:
    static std::shared_ptr<QmiHub> create();
    virtual ~QmiHub() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Allocates a new AF_QIPCRTR socket tracked by epoll for the given service.
    virtual std::shared_ptr<QmiClient> openClient(ServiceId service,
                                                  uint32_t instance_filter = 0) = 0;

    // Closes a client socket (e.g., when tearing down a WDS PDN client).
    virtual void closeClient(const std::shared_ptr<QmiClient>& client) = 0;

    // Monotonic counter incremented on every MPSS SSR DEL_SERVER event.
    virtual uint64_t ssrEpoch() const = 0;
};

}  // namespace t545::radio::qmi
