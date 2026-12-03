// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Bounds-checked QMI TLV encoder/decoder
#include <t545radio/qmi_core.h>

#include <cstring>

namespace t545::radio::qmi {

bool Message::hasResult() const {
    auto v = findTlv(0x02);
    return v.has_value() && v->size() >= 4;
}

uint16_t Message::qmiResult() const {
    auto v = findTlv(0x02);
    if (!v || v->size() < 4) return 0xFFFF;
    uint16_t res = 0;
    std::memcpy(&res, v->data(), 2);
    return res;
}

uint16_t Message::qmiError() const {
    auto v = findTlv(0x02);
    if (!v || v->size() < 4) return 0xFFFF;
    uint16_t err = 0;
    std::memcpy(&err, v->data() + 2, 2);
    return err;
}

std::optional<std::span<const uint8_t>> Message::findTlv(uint8_t type) const {
    size_t off = 0;
    const size_t n = raw_tlvs.size();
    while (off + 3 <= n) {
        const uint8_t t = raw_tlvs[off];
        uint16_t len = 0;
        std::memcpy(&len, raw_tlvs.data() + off + 1, 2);
        if (off + 3u + len > n) break;
        if (t == type) {
            return std::span<const uint8_t>(raw_tlvs.data() + off + 3, len);
        }
        off += 3u + len;
    }
    return std::nullopt;
}

std::vector<Tlv> Message::allTlvs() const {
    std::vector<Tlv> out;
    size_t off = 0;
    const size_t n = raw_tlvs.size();
    while (off + 3 <= n) {
        const uint8_t t = raw_tlvs[off];
        uint16_t len = 0;
        std::memcpy(&len, raw_tlvs.data() + off + 1, 2);
        if (off + 3u + len > n) break;
        out.push_back(Tlv{t, std::span<const uint8_t>(raw_tlvs.data() + off + 3, len)});
        off += 3u + len;
    }
    return out;
}

std::optional<std::string> Message::getString(uint8_t type) const {
    auto v = findTlv(type);
    if (!v) return std::nullopt;
    size_t len = v->size();
    while (len > 0 && (*v)[len - 1] == '\0') --len;
    return std::string(reinterpret_cast<const char*>(v->data()), len);
}

void TlvWriter::putBytes(uint8_t type, std::span<const uint8_t> data) {
    if (data.size() > 0xFFFFu) return;
    const uint16_t len = static_cast<uint16_t>(data.size());
    const size_t old = buf_.size();
    buf_.resize(old + 3u + len);
    buf_[old] = type;
    std::memcpy(buf_.data() + old + 1, &len, 2);
    if (len > 0) {
        std::memcpy(buf_.data() + old + 3, data.data(), len);
    }
}

void TlvWriter::putString(uint8_t type, const std::string& s) {
    putBytes(type, std::span<const uint8_t>(
                       reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

}  // namespace t545::radio::qmi
