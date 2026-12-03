// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioSim/slot1 implementation (QMI UIM=11)
// Privacy: never logs IMSI, ICCID, PIN/PUK, or SIM file contents.
#define LOG_TAG "t545-radio-sim"

#include "RadioSim.h"

#include <aidl/android/hardware/radio/config/MultipleEnabledProfilesMode.h>
#include <aidl/android/hardware/radio/config/SlotPortMapping.h>
#include <cstring>
#include <log/log.h>

namespace t545::radio {

namespace sim = ::aidl::android::hardware::radio::sim;
namespace cfg = ::aidl::android::hardware::radio::config;

namespace {

constexpr uint16_t kUimReadTransparent = 0x0020;
constexpr uint16_t kUimReadRecord = 0x0021;
constexpr uint16_t kUimWriteTransparent = 0x0022;
constexpr uint16_t kUimWriteRecord = 0x0023;
constexpr uint16_t kUimGetFileAttributes = 0x0024;
constexpr uint16_t kUimSetPinProtection = 0x0025;
constexpr uint16_t kUimVerifyPin = 0x0026;
constexpr uint16_t kUimUnblockPin = 0x0027;
constexpr uint16_t kUimChangePin = 0x0028;
constexpr uint16_t kUimPowerDown = 0x002B;
constexpr uint16_t kUimPowerUp = 0x002C;
constexpr uint16_t kUimEventReg = 0x002E;
constexpr uint16_t kUimGetCardStatus = 0x002F;
constexpr uint16_t kUimStatusChangeInd = 0x0032;
constexpr uint16_t kUimSendApdu = 0x003B;
constexpr uint16_t kUimLogicalChannel = 0x003F;
constexpr uint16_t kUimOpenLogicalChannel = 0x0042;

constexpr uint8_t kSessionPriGwProv = 0x00;
constexpr uint8_t kSessionCardSlot1 = 0x06;

std::string bytesToHex(std::span<const uint8_t> data) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::vector<uint8_t> hexToBytes(const std::string& hex) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        int hi = val(hex[i]);
        int lo = val(hex[i + 1]);
        if (hi < 0 || lo < 0) break;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::vector<uint8_t> encodeSessionInfo(const std::string& aid_hex, bool allow_card_slot1 = true) {
    std::vector<uint8_t> v;
    if (aid_hex.empty()) {
        v.push_back(allow_card_slot1 ? kSessionPriGwProv : kSessionCardSlot1);
        v.push_back(0);
    } else {
        auto aid = hexToBytes(aid_hex);
        v.push_back(kSessionPriGwProv);
        v.push_back(static_cast<uint8_t>(aid.size()));
        v.insert(v.end(), aid.begin(), aid.end());
    }
    return v;
}

std::vector<uint8_t> encodeFileId(uint16_t file_id, const std::string& path_hex) {
    auto path = hexToBytes(path_hex);
    if (path.empty()) {
        path = {0x3F, 0x00, 0x7F, 0xFF};
    }
    std::vector<uint8_t> v(3 + path.size());
    std::memcpy(v.data(), &file_id, 2);
    v[2] = static_cast<uint8_t>(path.size());
    std::memcpy(v.data() + 3, path.data(), path.size());
    return v;
}

sim::PinState mapQmiPinState(uint8_t st) {
    switch (st) {
        case 1: return sim::PinState::ENABLED_NOT_VERIFIED;
        case 2: return sim::PinState::ENABLED_VERIFIED;
        case 3: return sim::PinState::DISABLED;
        case 4: return sim::PinState::ENABLED_BLOCKED;
        case 5: return sim::PinState::ENABLED_PERM_BLOCKED;
        default: return sim::PinState::UNKNOWN;
    }
}

int32_t mapQmiAppType(uint8_t t) {
    switch (t) {
        case 1: return sim::AppStatus::APP_TYPE_SIM;
        case 2: return sim::AppStatus::APP_TYPE_USIM;
        case 3: return sim::AppStatus::APP_TYPE_RUIM;
        case 4: return sim::AppStatus::APP_TYPE_CSIM;
        case 5: return sim::AppStatus::APP_TYPE_ISIM;
        default: return sim::AppStatus::APP_TYPE_UNKNOWN;
    }
}

int32_t mapQmiAppState(uint8_t s) {
    switch (s) {
        case 1: return sim::AppStatus::APP_STATE_DETECTED;
        case 2: return sim::AppStatus::APP_STATE_PIN;
        case 3: return sim::AppStatus::APP_STATE_PUK;
        case 4: return sim::AppStatus::APP_STATE_SUBSCRIPTION_PERSO;
        case 7: return sim::AppStatus::APP_STATE_READY;
        default: return sim::AppStatus::APP_STATE_UNKNOWN;
    }
}

sim::CardStatus parseCardStatusTlv(const qmi::Message& msg, SimPresence* out_presence) {
    sim::CardStatus cs{};
    cs.cardState = sim::CardStatus::STATE_ABSENT;
    cs.universalPinState = sim::PinState::UNKNOWN;
    cs.gsmUmtsSubscriptionAppIndex = -1;
    cs.cdmaSubscriptionAppIndex = -1;
    cs.imsSubscriptionAppIndex = -1;
    cs.slotMap = cfg::SlotPortMapping{0, 0};
    cs.supportedMepMode = cfg::MultipleEnabledProfilesMode::NONE;
    if (out_presence) *out_presence = SimPresence::kAbsent;

    auto tlv = msg.findTlv(0x10);
    if (!tlv || tlv->size() < 9) return cs;

    const uint8_t* p = tlv->data();
    const uint8_t* end = p + tlv->size();
    uint16_t idx_gw_pri = 0xFFFF, idx_1x_pri = 0xFFFF;
    std::memcpy(&idx_gw_pri, p, 2);
    std::memcpy(&idx_1x_pri, p + 2, 2);
    const uint8_t num_cards = p[8];
    p += 9;
    if (num_cards == 0 || p + 6 > end) return cs;

    const uint8_t card_state = p[0];
    const uint8_t upin_state = p[1];
    const uint8_t err_code = p[4];
    const uint8_t num_apps = p[5];
    p += 6;

    cs.universalPinState = mapQmiPinState(upin_state);
    if (card_state == 1) {
        cs.cardState = sim::CardStatus::STATE_PRESENT;
        if (out_presence) *out_presence = SimPresence::kPresent;
    } else if (card_state == 2 && err_code == 3) {
        // Gate 1 verified: SDM670 MPSS reports card_state=2, err_code=3 (NO_ATR_RECEIVED)
        // when the SIM tray is empty. Report ABSENT to Android instead of permanent SIM error.
        cs.cardState = sim::CardStatus::STATE_ABSENT;
        if (out_presence) *out_presence = SimPresence::kAbsent;
    } else if (card_state == 2) {
        cs.cardState = sim::CardStatus::STATE_ERROR;
        if (out_presence) *out_presence = SimPresence::kError;
    } else {
        cs.cardState = sim::CardStatus::STATE_ABSENT;
        if (out_presence) *out_presence = SimPresence::kAbsent;
    }

    for (uint8_t a = 0; a < num_apps && p + 7 <= end; ++a) {
        const uint8_t app_type = p[0];
        const uint8_t app_state = p[1];
        const uint8_t aid_len = p[6];
        p += 7;
        if (p + aid_len + 7 > end) break;
        std::span<const uint8_t> aid_span(p, aid_len);
        p += aid_len;
        const uint8_t upin_rep = p[0];
        const uint8_t pin1_st = p[1];
        const uint8_t pin2_st = p[4];
        p += 7;

        sim::AppStatus app{};
        app.appType = mapQmiAppType(app_type);
        app.appState = mapQmiAppState(app_state);
        app.persoSubstate = sim::PersoSubstate::READY;
        app.aidPtr = bytesToHex(aid_span);
        app.pin1Replaced = (upin_rep != 0);
        app.pin1 = mapQmiPinState(pin1_st);
        app.pin2 = mapQmiPinState(pin2_st);
        cs.applications.push_back(std::move(app));
    }

    if (idx_gw_pri != 0xFFFF) {
        const int idx = idx_gw_pri & 0xFF;
        if (idx < static_cast<int>(cs.applications.size())) {
            cs.gsmUmtsSubscriptionAppIndex = idx;
        }
    }
    if (idx_1x_pri != 0xFFFF) {
        const int idx = idx_1x_pri & 0xFF;
        if (idx < static_cast<int>(cs.applications.size())) {
            cs.cdmaSubscriptionAppIndex = idx;
        }
    }
    return cs;
}

std::string decodeEfImsi(std::span<const uint8_t> raw) {
    if (raw.size() < 2) return "";
    const uint8_t len = raw[0];
    if (len == 0 || static_cast<size_t>(1 + len) > static_cast<size_t>(raw.size())) return "";
    std::string imsi;
    auto pushDigit = [&imsi](uint8_t nib) {
        if (nib <= 9) imsi.push_back(static_cast<char>('0' + nib));
    };
    pushDigit((raw[1] >> 4) & 0x0F);
    for (uint8_t i = 2; i <= len; ++i) {
        const uint8_t lo = raw[i] & 0x0F;
        const uint8_t hi = (raw[i] >> 4) & 0x0F;
        if (lo > 9) break;
        pushDigit(lo);
        if (hi > 9) break;
        pushDigit(hi);
    }
    return imsi;
}

}  // namespace

RadioSim::RadioSim(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    uim_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kUim);
    if (uim_) {
        uim_->setIndicationCallback([this](const qmi::Message& m) { onUimIndication(m); });
        uim_->setServiceStateCallback([this](bool avail) { onUimServiceState(avail); });
        if (uim_->isAvailable()) {
            onUimServiceState(true);
        }
    }
}

std::shared_ptr<sim::IRadioSimResponse> RadioSim::response() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return resp_;
}

std::shared_ptr<sim::IRadioSimIndication> RadioSim::indication() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return ind_;
}

void RadioSim::onUimServiceState(bool available) {
    if (!available) {
        ALOGW("UIM service unavailable");
        ctx_->setSimPresence(SimPresence::kUnknown);
        return;
    }
    ALOGI("UIM service available, registering card-status events");
    qmi::TlvWriter req;
    req.putScalar<uint32_t>(0x01, 0x01);  // card_status event mask
    uim_->sendAsync(kUimEventReg, req.bytes(), 3000, [](qmi::Response) {});

    uim_->sendAsync(kUimGetCardStatus, {}, 3000, [this](qmi::Response resp) {
        if (!resp.ok()) return;
        SimPresence pres = SimPresence::kAbsent;
        (void)parseCardStatusTlv(resp.msg, &pres);
        ctx_->setSimPresence(pres);
        if (auto i = indication()) {
            i->simStatusChanged(RadioIndicationType::UNSOLICITED);
        }
    });
}

void RadioSim::onUimIndication(const qmi::Message& msg) {
    if (msg.msg_id == kUimStatusChangeInd) {
        SimPresence pres = SimPresence::kAbsent;
        (void)parseCardStatusTlv(msg, &pres);
        ALOGI("UIM_STATUS_CHANGE_IND presence=%u", static_cast<unsigned>(pres));
        ctx_->setSimPresence(pres);
        if (auto i = indication()) {
            i->simStatusChanged(RadioIndicationType::UNSOLICITED);
        }
    }
}

::ndk::ScopedAStatus RadioSim::setResponseFunctions(
        const std::shared_ptr<sim::IRadioSimResponse>& radioSimResponse,
        const std::shared_ptr<sim::IRadioSimIndication>& radioSimIndication) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        resp_ = radioSimResponse;
        ind_ = radioSimIndication;
    }
    ALOGI("IRadioSim response functions registered");
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getIccCardStatus(int32_t serial) {
    if (!uim_) {
        if (auto r = response()) {
            r->getIccCardStatusResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                        sim::CardStatus{});
        }
        return ::ndk::ScopedAStatus::ok();
    }
    uim_->sendAsync(kUimGetCardStatus, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        SimPresence pres = SimPresence::kAbsent;
        sim::CardStatus cs{};
        if (err == RadioError::NONE) {
            cs = parseCardStatusTlv(resp.msg, &pres);
            ctx_->setSimPresence(pres);
        }
        if (auto r = response()) r->getIccCardStatusResponse(makeResponseInfo(serial, err), cs);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getImsiForApp(int32_t serial, const std::string& aid) {
    if (!uim_) {
        if (auto r = response()) {
            r->getImsiForAppResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), "");
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putBytes(0x01, encodeSessionInfo(aid));
    req.putBytes(0x02, encodeFileId(0x6F07, "3F007FFF"));  // EF_IMSI
    uint16_t read_params[2] = {0, 0};  // offset=0, length=0 (read whole file)
    req.putBytes(0x03, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(read_params), 4));

    uim_->sendAsync(kUimReadTransparent, req.bytes(), 4000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        std::string imsi;
        if (err == RadioError::NONE) {
            if (auto tlv = resp.msg.findTlv(0x11); tlv && tlv->size() >= 2) {
                uint16_t dlen = 0;
                std::memcpy(&dlen, tlv->data(), 2);
                if (2u + dlen <= tlv->size()) {
                    // Privacy: never log IMSI.
                    imsi = decodeEfImsi(std::span<const uint8_t>(tlv->data() + 2, dlen));
                }
            }
        }
        if (auto r = response()) {
            r->getImsiForAppResponse(
                    makeResponseInfo(serial, imsi.empty() && err == RadioError::NONE
                                                 ? RadioError::GENERIC_FAILURE
                                                 : err),
                    imsi);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::iccIoForApp(int32_t serial, const sim::IccIo& io) {
    if (!uim_) {
        if (auto r = response()) {
            r->iccIoForAppResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                   sim::IccIoResult{});
        }
        return ::ndk::ScopedAStatus::ok();
    }

    qmi::TlvWriter req;
    const bool is_mf_file = (io.fileId == 0x2FE2 || io.fileId == 0x2F05);
    req.putBytes(0x01, encodeSessionInfo(io.aid, !is_mf_file));
    req.putBytes(0x02, encodeFileId(static_cast<uint16_t>(io.fileId), io.path));

    uint16_t qmi_msg = 0;
    if (io.command == 0xB0) {  // READ BINARY
        qmi_msg = kUimReadTransparent;
        uint16_t params[2] = {
            static_cast<uint16_t>(((io.p1 & 0xFF) << 8) | (io.p2 & 0xFF)),
            static_cast<uint16_t>(io.p3 & 0xFF),
        };
        req.putBytes(0x03, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(params), 4));
    } else if (io.command == 0xB2) {  // READ RECORD
        qmi_msg = kUimReadRecord;
        uint16_t params[2] = {
            static_cast<uint16_t>(io.p1 & 0xFFFF),
            static_cast<uint16_t>(io.p3 & 0xFFFF),
        };
        req.putBytes(0x03, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(params), 4));
    } else if (io.command == 0xC0) {  // GET RESPONSE (file attributes)
        qmi_msg = kUimGetFileAttributes;
    } else if (io.command == 0xD6) {  // UPDATE BINARY
        qmi_msg = kUimWriteTransparent;
        auto data = hexToBytes(io.data);
        std::vector<uint8_t> w(4 + data.size());
        uint16_t off = static_cast<uint16_t>(((io.p1 & 0xFF) << 8) | (io.p2 & 0xFF));
        uint16_t len = static_cast<uint16_t>(data.size());
        std::memcpy(w.data(), &off, 2);
        std::memcpy(w.data() + 2, &len, 2);
        if (!data.empty()) std::memcpy(w.data() + 4, data.data(), data.size());
        req.putBytes(0x03, w);
    } else if (io.command == 0xDC) {  // UPDATE RECORD
        qmi_msg = kUimWriteRecord;
        auto data = hexToBytes(io.data);
        std::vector<uint8_t> w(4 + data.size());
        uint16_t rec = static_cast<uint16_t>(io.p1 & 0xFFFF);
        uint16_t len = static_cast<uint16_t>(data.size());
        std::memcpy(w.data(), &rec, 2);
        std::memcpy(w.data() + 2, &len, 2);
        if (!data.empty()) std::memcpy(w.data() + 4, data.data(), data.size());
        req.putBytes(0x03, w);
    } else {
        if (auto r = response()) {
            r->iccIoForAppResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                                   sim::IccIoResult{});
        }
        return ::ndk::ScopedAStatus::ok();
    }

    const int32_t cmd = io.command;
    uim_->sendAsync(qmi_msg, req.bytes(), 4000, [this, serial, cmd](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        sim::IccIoResult res{};
        res.sw1 = 0x90;
        res.sw2 = 0x00;
        if (auto cr = resp.msg.findTlv(0x10); cr && cr->size() >= 2) {
            res.sw1 = (*cr)[0];
            res.sw2 = (*cr)[1];
        }
        if (err == RadioError::NONE) {
            if (cmd == 0xB0 || cmd == 0xB2) {
                if (auto rv = resp.msg.findTlv(0x11); rv && rv->size() >= 2) {
                    uint16_t dlen = 0;
                    std::memcpy(&dlen, rv->data(), 2);
                    if (2u + dlen <= rv->size()) {
                        res.simResponse = bytesToHex(std::span<const uint8_t>(rv->data() + 2, dlen));
                    }
                }
            } else if (cmd == 0xC0) {
                // UIM_GET_FILE_ATTRIBUTES TLV 0x11: file_size(2), file_id(2), file_type(1),
                // rec_size(2), rec_count(2), sec_attrs(25 bytes), raw_value_len(2), raw_value[]
                if (auto fa = resp.msg.findTlv(0x11); fa && fa->size() >= 9) {
                    uint16_t fsize = 0, fid = 0, rsize = 0;
                    std::memcpy(&fsize, fa->data(), 2);
                    std::memcpy(&fid, fa->data() + 2, 2);
                    const uint8_t ftype = (*fa)[4];
                    std::memcpy(&rsize, fa->data() + 5, 2);

                    bool used_raw = false;
                    // Standard QMI UIM file_attributes raw_value begins after 34-byte fixed header
                    if (fa->size() >= 36) {
                        uint16_t raw_len = 0;
                        std::memcpy(&raw_len, fa->data() + 34, 2);
                        if (raw_len > 0 && 36u + raw_len <= fa->size()) {
                            res.simResponse = bytesToHex(std::span<const uint8_t>(fa->data() + 36, raw_len));
                            used_raw = true;
                        }
                    }
                    if (!used_raw) {
                        uint8_t gsm_hdr[15] = {};
                        gsm_hdr[2] = static_cast<uint8_t>(fsize >> 8);
                        gsm_hdr[3] = static_cast<uint8_t>(fsize & 0xFF);
                        gsm_hdr[4] = static_cast<uint8_t>(fid >> 8);
                        gsm_hdr[5] = static_cast<uint8_t>(fid & 0xFF);
                        gsm_hdr[6] = 0x04;  // EF
                        gsm_hdr[13] = (ftype == 1) ? 0x01 : (ftype == 2 ? 0x03 : 0x00);
                        gsm_hdr[14] = static_cast<uint8_t>(rsize & 0xFF);
                        res.simResponse = bytesToHex(gsm_hdr);
                    }
                }
            }
        }
        if (auto r = response()) r->iccIoForAppResponse(makeResponseInfo(serial, err), res);
    });
    return ::ndk::ScopedAStatus::ok();
}

void RadioSim::verifyPinCommon(int32_t serial, uint8_t pin_id, const std::string& pin,
                               const std::string& aid, bool is_pin2) {
    auto reply = [this, serial, is_pin2](RadioError err, int32_t retries) {
        if (auto r = response()) {
            if (is_pin2) r->supplyIccPin2ForAppResponse(makeResponseInfo(serial, err), retries);
            else r->supplyIccPinForAppResponse(makeResponseInfo(serial, err), retries);
        }
    };
    if (!uim_) { reply(RadioError::RADIO_NOT_AVAILABLE, -1); return; }
    qmi::TlvWriter req;
    req.putBytes(0x01, encodeSessionInfo(aid));
    std::vector<uint8_t> info(2 + pin.size());
    info[0] = pin_id;
    info[1] = static_cast<uint8_t>(pin.size());
    std::memcpy(info.data() + 2, pin.data(), pin.size());
    req.putBytes(0x02, info);
    uim_->sendAsync(kUimVerifyPin, req.bytes(), 4000, [reply](qmi::Response resp) {
        int32_t retries = -1;
        if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 1) retries = (*t)[0];
        reply(qmiToRadioError(resp), retries);
    });
}

void RadioSim::unblockPinCommon(int32_t serial, uint8_t pin_id, const std::string& puk,
                                const std::string& new_pin, const std::string& aid, bool is_pin2) {
    auto reply = [this, serial, is_pin2](RadioError err, int32_t retries) {
        if (auto r = response()) {
            if (is_pin2) r->supplyIccPuk2ForAppResponse(makeResponseInfo(serial, err), retries);
            else r->supplyIccPukForAppResponse(makeResponseInfo(serial, err), retries);
        }
    };
    if (!uim_) { reply(RadioError::RADIO_NOT_AVAILABLE, -1); return; }
    qmi::TlvWriter req;
    req.putBytes(0x01, encodeSessionInfo(aid));
    std::vector<uint8_t> info;
    info.push_back(pin_id);
    info.push_back(static_cast<uint8_t>(puk.size()));
    info.insert(info.end(), puk.begin(), puk.end());
    info.push_back(static_cast<uint8_t>(new_pin.size()));
    info.insert(info.end(), new_pin.begin(), new_pin.end());
    req.putBytes(0x02, info);
    uim_->sendAsync(kUimUnblockPin, req.bytes(), 4000, [reply](qmi::Response resp) {
        int32_t retries = -1;
        if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 2) retries = (*t)[1];
        reply(qmiToRadioError(resp), retries);
    });
}

void RadioSim::changePinCommon(int32_t serial, uint8_t pin_id, const std::string& old_pin,
                               const std::string& new_pin, const std::string& aid, bool is_pin2) {
    auto reply = [this, serial, is_pin2](RadioError err, int32_t retries) {
        if (auto r = response()) {
            if (is_pin2) r->changeIccPin2ForAppResponse(makeResponseInfo(serial, err), retries);
            else r->changeIccPinForAppResponse(makeResponseInfo(serial, err), retries);
        }
    };
    if (!uim_) { reply(RadioError::RADIO_NOT_AVAILABLE, -1); return; }
    qmi::TlvWriter req;
    req.putBytes(0x01, encodeSessionInfo(aid));
    std::vector<uint8_t> info;
    info.push_back(pin_id);
    info.push_back(static_cast<uint8_t>(old_pin.size()));
    info.insert(info.end(), old_pin.begin(), old_pin.end());
    info.push_back(static_cast<uint8_t>(new_pin.size()));
    info.insert(info.end(), new_pin.begin(), new_pin.end());
    req.putBytes(0x02, info);
    uim_->sendAsync(kUimChangePin, req.bytes(), 4000, [reply](qmi::Response resp) {
        int32_t retries = -1;
        if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 1) retries = (*t)[0];
        reply(qmiToRadioError(resp), retries);
    });
}

::ndk::ScopedAStatus RadioSim::supplyIccPinForApp(int32_t serial, const std::string& pin,
                                                  const std::string& aid) {
    verifyPinCommon(serial, 1, pin, aid, false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::supplyIccPin2ForApp(int32_t serial, const std::string& pin2,
                                                   const std::string& aid) {
    verifyPinCommon(serial, 2, pin2, aid, true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::supplyIccPukForApp(int32_t serial, const std::string& puk,
                                                  const std::string& pin, const std::string& aid) {
    unblockPinCommon(serial, 1, puk, pin, aid, false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::supplyIccPuk2ForApp(int32_t serial, const std::string& puk2,
                                                   const std::string& pin2,
                                                   const std::string& aid) {
    unblockPinCommon(serial, 2, puk2, pin2, aid, true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                                  const std::string& newPin,
                                                  const std::string& aid) {
    changePinCommon(serial, 1, oldPin, newPin, aid, false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::changeIccPin2ForApp(int32_t serial, const std::string& oldPin2,
                                                   const std::string& newPin2,
                                                   const std::string& aid) {
    changePinCommon(serial, 2, oldPin2, newPin2, aid, true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setFacilityLockForApp(int32_t serial, const std::string& facility,
                                                     bool lockState, const std::string& password,
                                                     int32_t /*serviceClass*/,
                                                     const std::string& appId) {
    if (!uim_ || facility != "SC") {
        if (auto r = response()) {
            r->setFacilityLockForAppResponse(
                    makeResponseInfo(serial, uim_ ? RadioError::REQUEST_NOT_SUPPORTED
                                                  : RadioError::RADIO_NOT_AVAILABLE),
                    -1);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putBytes(0x01, encodeSessionInfo(appId));
    std::vector<uint8_t> info;
    info.push_back(1);  // PIN1
    info.push_back(lockState ? 1 : 0);
    info.push_back(static_cast<uint8_t>(password.size()));
    info.insert(info.end(), password.begin(), password.end());
    req.putBytes(0x02, info);
    uim_->sendAsync(kUimSetPinProtection, req.bytes(), 4000, [this, serial](qmi::Response resp) {
        int32_t retries = -1;
        if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 1) retries = (*t)[0];
        if (auto r = response()) {
            r->setFacilityLockForAppResponse(makeResponseInfo(serial, qmiToRadioError(resp)),
                                             retries);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getFacilityLockForApp(int32_t serial, const std::string& facility,
                                                     const std::string&, int32_t,
                                                     const std::string&) {
    if (!uim_ || facility != "SC") {
        if (auto r = response()) {
            r->getFacilityLockForAppResponse(
                    makeResponseInfo(serial, uim_ ? RadioError::REQUEST_NOT_SUPPORTED
                                                  : RadioError::RADIO_NOT_AVAILABLE),
                    0);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    uim_->sendAsync(kUimGetCardStatus, {}, 3000, [this, serial](qmi::Response resp) {
        int32_t locked = 0;
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            auto cs = parseCardStatusTlv(resp.msg, nullptr);
            if (!cs.applications.empty()) {
                const auto p = cs.applications[0].pin1;
                locked = (p == sim::PinState::ENABLED_NOT_VERIFIED ||
                          p == sim::PinState::ENABLED_VERIFIED ||
                          p == sim::PinState::ENABLED_BLOCKED)
                             ? 1
                             : 0;
            }
        }
        if (auto r = response()) r->getFacilityLockForAppResponse(makeResponseInfo(serial, err), locked);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::iccOpenLogicalChannel(int32_t serial, const std::string& aid,
                                                     int32_t p2) {
    if (!uim_) {
        if (auto r = response()) {
            r->iccOpenLogicalChannelResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                             0, {});
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);  // slot 1
    auto aid_bytes = hexToBytes(aid);
    if (!aid_bytes.empty()) {
        std::vector<uint8_t> v(1 + aid_bytes.size());
        v[0] = static_cast<uint8_t>(aid_bytes.size());
        std::memcpy(v.data() + 1, aid_bytes.data(), aid_bytes.size());
        req.putBytes(0x10, v);
    }
    if (p2 >= 0) req.putScalar<uint8_t>(0x11, static_cast<uint8_t>(p2));

    uim_->sendAsync(kUimOpenLogicalChannel, req.bytes(), 4000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        int32_t channel_id = 0;
        std::vector<uint8_t> sel_resp;
        if (err == RadioError::NONE) {
            if (auto ch = resp.msg.getScalar<uint8_t>(0x10)) channel_id = *ch;
            if (auto sr = resp.msg.findTlv(0x12); sr && sr->size() >= 1) {
                const uint8_t len = (*sr)[0];
                if (1u + len <= sr->size()) sel_resp.assign(sr->begin() + 1, sr->begin() + 1 + len);
            }
            if (auto cr = resp.msg.findTlv(0x11); cr && cr->size() >= 2) {
                sel_resp.push_back((*cr)[0]);
                sel_resp.push_back((*cr)[1]);
            }
        }
        if (auto r = response()) {
            r->iccOpenLogicalChannelResponse(makeResponseInfo(serial, err), channel_id, sel_resp);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::iccCloseLogicalChannel(int32_t serial, int32_t channelId) {
    if (!uim_) {
        if (auto r = response()) {
            r->iccCloseLogicalChannelResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);  // slot 1
    req.putScalar<uint8_t>(0x11, static_cast<uint8_t>(channelId));
    uim_->sendAsync(kUimLogicalChannel, req.bytes(), 3000, [this, serial](qmi::Response resp) {
        if (auto r = response()) {
            r->iccCloseLogicalChannelResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::iccCloseLogicalChannelWithSessionInfo(
        int32_t serial, const sim::SessionInfo& sessionInfo) {
    if (!uim_) {
        if (auto r = response()) {
            r->iccCloseLogicalChannelWithSessionInfoResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);
    req.putScalar<uint8_t>(0x11, static_cast<uint8_t>(sessionInfo.sessionId));
    uim_->sendAsync(kUimLogicalChannel, req.bytes(), 3000, [this, serial](qmi::Response resp) {
        if (auto r = response()) {
            r->iccCloseLogicalChannelWithSessionInfoResponse(
                    makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

void RadioSim::transmitApduCommon(int32_t serial, const sim::SimApdu& message, bool logical) {
    auto reply = [this, serial, logical](RadioError err, const sim::IccIoResult& res) {
        if (auto r = response()) {
            if (logical) r->iccTransmitApduLogicalChannelResponse(makeResponseInfo(serial, err), res);
            else r->iccTransmitApduBasicChannelResponse(makeResponseInfo(serial, err), res);
        }
    };
    if (!uim_) { reply(RadioError::RADIO_NOT_AVAILABLE, {}); return; }
    auto payload = hexToBytes(message.data);
    std::vector<uint8_t> apdu;
    apdu.push_back(static_cast<uint8_t>(message.cla));
    apdu.push_back(static_cast<uint8_t>(message.instruction));
    apdu.push_back(static_cast<uint8_t>(message.p1));
    apdu.push_back(static_cast<uint8_t>(message.p2));
    if (message.p3 >= 0) apdu.push_back(static_cast<uint8_t>(message.p3));
    apdu.insert(apdu.end(), payload.begin(), payload.end());

    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);  // slot 1
    std::vector<uint8_t> apdu_tlv(2 + apdu.size());
    uint16_t alen = static_cast<uint16_t>(apdu.size());
    std::memcpy(apdu_tlv.data(), &alen, 2);
    std::memcpy(apdu_tlv.data() + 2, apdu.data(), apdu.size());
    req.putBytes(0x02, apdu_tlv);
    if (logical) req.putScalar<uint8_t>(0x10, static_cast<uint8_t>(message.sessionId));

    uim_->sendAsync(kUimSendApdu, req.bytes(), 4000, [reply](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        sim::IccIoResult res{};
        if (err == RadioError::NONE) {
            if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 2) {
                uint16_t rlen = 0;
                std::memcpy(&rlen, t->data(), 2);
                if (rlen >= 2 && 2u + rlen <= t->size()) {
                    const uint8_t* d = t->data() + 2;
                    res.sw1 = d[rlen - 2];
                    res.sw2 = d[rlen - 1];
                    res.simResponse = bytesToHex(std::span<const uint8_t>(d, rlen - 2));
                }
            }
        }
        reply(err, res);
    });
}

::ndk::ScopedAStatus RadioSim::iccTransmitApduBasicChannel(int32_t serial, const sim::SimApdu& message) {
    transmitApduCommon(serial, message, false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::iccTransmitApduLogicalChannel(int32_t serial, const sim::SimApdu& message) {
    transmitApduCommon(serial, message, true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setSimCardPower(int32_t serial, sim::CardPowerState powerUp) {
    if (!uim_) {
        if (auto r = response()) {
            r->setSimCardPowerResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);  // slot 1
    const uint16_t msg = (powerUp == sim::CardPowerState::POWER_UP ||
                          powerUp == sim::CardPowerState::POWER_UP_PASS_THROUGH)
                             ? kUimPowerUp
                             : kUimPowerDown;
    uim_->sendAsync(msg, req.bytes(), 5000, [this, serial](qmi::Response resp) {
        if (auto r = response()) {
            r->setSimCardPowerResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::areUiccApplicationsEnabled(int32_t serial) {
    bool en = true;
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        en = uicc_apps_enabled_;
    }
    if (auto r = response()) r->areUiccApplicationsEnabledResponse(makeResponseInfo(serial), en);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::enableUiccApplications(int32_t serial, bool enable) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        uicc_apps_enabled_ = enable;
    }
    if (auto r = response()) r->enableUiccApplicationsResponse(makeResponseInfo(serial));
    if (auto i = indication()) i->uiccApplicationsEnablementChanged(RadioIndicationType::UNSOLICITED, enable);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getAllowedCarriers(int32_t serial) {
    if (auto r = response()) {
        sim::CarrierRestrictions cr{};
        cr.allowedCarriersPrioritized = true;
        cr.status = sim::CarrierRestrictions::CarrierRestrictionStatus::NOT_RESTRICTED;
        r->getAllowedCarriersResponse(makeResponseInfo(serial), cr,
                                      sim::SimLockMultiSimPolicy::NO_MULTISIM_POLICY);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setAllowedCarriers(int32_t serial, const sim::CarrierRestrictions&,
                                                  sim::SimLockMultiSimPolicy) {
    if (auto r = response()) {
        r->setAllowedCarriersResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setUiccSubscription(int32_t serial, const sim::SelectUiccSub&) {
    if (auto r = response()) r->setUiccSubscriptionResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::reportStkServiceIsRunning(int32_t serial) {
    if (auto r = response()) r->reportStkServiceIsRunningResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getCdmaSubscription(int32_t serial) {
    if (auto r = response()) {
        r->getCdmaSubscriptionResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                                       "", "", "", "", "");
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getCdmaSubscriptionSource(int32_t serial) {
    if (auto r = response()) {
        r->getCdmaSubscriptionSourceResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                sim::CdmaSubscriptionSource::RUIM_SIM);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setCdmaSubscriptionSource(int32_t serial, sim::CdmaSubscriptionSource) {
    if (auto r = response()) {
        r->setCdmaSubscriptionSourceResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getSimPhonebookCapacity(int32_t serial) {
    if (auto r = response()) {
        r->getSimPhonebookCapacityResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                sim::PhonebookCapacity{});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::getSimPhonebookRecords(int32_t serial) {
    if (auto r = response()) {
        r->getSimPhonebookRecordsResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::updateSimPhonebookRecords(int32_t serial,
                                                         const sim::PhonebookRecordInfo&) {
    if (auto r = response()) {
        r->updateSimPhonebookRecordsResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), 0);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::requestIccSimAuthentication(int32_t serial, int32_t,
                                                           const std::string&, const std::string&) {
    if (auto r = response()) {
        r->requestIccSimAuthenticationResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), sim::IccIoResult{});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::sendEnvelope(int32_t serial, const std::string&) {
    if (auto r = response()) {
        r->sendEnvelopeResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), "");
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::sendEnvelopeWithStatus(int32_t serial, const std::string&) {
    if (auto r = response()) {
        r->sendEnvelopeWithStatusResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), sim::IccIoResult{});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::sendTerminalResponseToSim(int32_t serial, const std::string&) {
    if (auto r = response()) {
        r->sendTerminalResponseToSimResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::setCarrierInfoForImsiEncryption(int32_t serial,
                                                               const sim::ImsiEncryptionInfo&) {
    if (auto r = response()) {
        r->setCarrierInfoForImsiEncryptionResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::supplySimDepersonalization(int32_t serial, sim::PersoSubstate type,
                                                          const std::string&) {
    if (auto r = response()) {
        r->supplySimDepersonalizationResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), type, -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioSim::responseAcknowledgement() {
    return ::ndk::ScopedAStatus::ok();
}

}  // namespace t545::radio
