// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioNetwork/slot1 implementation (QMI NAS=3)
// Privacy: never logs Cell IDs, LAC, TAC, or subscriber location.
// Safety: mode_pref changes use change_duration=0 (power-cycle RAM only, never writes NV).
#define LOG_TAG "t545-radio-network"

#include "RadioNetwork.h"

#include <aidl/android/hardware/radio/AccessNetwork.h>
#include <aidl/android/hardware/radio/RadioAccessFamily.h>
#include <aidl/android/hardware/radio/RadioTechnology.h>
#include <aidl/android/hardware/radio/RadioTechnologyFamily.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <log/log.h>

namespace t545::radio {

namespace net = ::aidl::android::hardware::radio::network;
using ::aidl::android::hardware::radio::AccessNetwork;
using ::aidl::android::hardware::radio::RadioAccessFamily;
using ::aidl::android::hardware::radio::RadioTechnology;
using ::aidl::android::hardware::radio::RadioTechnologyFamily;

namespace {

constexpr uint16_t kNasIndicationRegister = 0x0003;
constexpr uint16_t kNasPerformNetworkScan = 0x0021;
constexpr uint16_t kNasInitiateNetworkRegister = 0x0022;
constexpr uint16_t kNasGetServingSystem = 0x0024;
constexpr uint16_t kNasServingSystemInd = 0x0024;
constexpr uint16_t kNasSetSysSelPref = 0x0033;
constexpr uint16_t kNasGetSysSelPref = 0x0034;
constexpr uint16_t kNasSysInfoInd = 0x004E;
constexpr uint16_t kNasGetSigInfo = 0x004F;
constexpr uint16_t kNasSigInfoInd = 0x0051;

constexpr int32_t kUnavailable = std::numeric_limits<int32_t>::max();

RadioTechnology mapRadioIfAndCaps(uint8_t radio_if, std::span<const uint8_t> data_caps) {
    if (radio_if == 8) return RadioTechnology::LTE;
    if (radio_if == 5) {
        for (uint8_t c : data_caps) {
            if (c == 10 || c == 11) return RadioTechnology::HSPAP;
            if (c == 5) return RadioTechnology::HSPA;
            if (c == 3) return RadioTechnology::HSDPA;
            if (c == 4) return RadioTechnology::HSUPA;
        }
        return RadioTechnology::UMTS;
    }
    if (radio_if == 4) {
        for (uint8_t c : data_caps) {
            if (c == 2) return RadioTechnology::EDGE;
            if (c == 1) return RadioTechnology::GPRS;
        }
        return RadioTechnology::GSM;
    }
    return RadioTechnology::UNKNOWN;
}

net::SignalStrength makeUnavailableSignalStrength() {
    net::SignalStrength ss{};
    ss.gsm.signalStrength = 99;
    ss.gsm.bitErrorRate = 99;
    ss.gsm.timingAdvance = kUnavailable;
    ss.cdma.dbm = kUnavailable;
    ss.cdma.ecio = kUnavailable;
    ss.evdo.dbm = kUnavailable;
    ss.evdo.ecio = kUnavailable;
    ss.evdo.signalNoiseRatio = kUnavailable;
    ss.wcdma.signalStrength = 99;
    ss.wcdma.bitErrorRate = 99;
    ss.wcdma.rscp = 255;
    ss.wcdma.ecno = 255;
    ss.tdscdma.signalStrength = 99;
    ss.tdscdma.bitErrorRate = 99;
    ss.tdscdma.rscp = 255;
    ss.lte.signalStrength = 99;
    ss.lte.rsrp = kUnavailable;
    ss.lte.rsrq = kUnavailable;
    ss.lte.rssnr = kUnavailable;
    ss.lte.cqi = kUnavailable;
    ss.lte.timingAdvance = kUnavailable;
    ss.lte.cqiTableIndex = kUnavailable;
    ss.nr.ssRsrp = kUnavailable;
    ss.nr.ssRsrq = kUnavailable;
    ss.nr.ssSinr = kUnavailable;
    ss.nr.csiRsrp = kUnavailable;
    ss.nr.csiRsrq = kUnavailable;
    ss.nr.csiSinr = kUnavailable;
    ss.nr.csiCqiTableIndex = kUnavailable;
    ss.nr.timingAdvance = kUnavailable;
    return ss;
}

int32_t rssiDbmToAsu(int8_t dbm) {
    if (dbm <= -113) return 0;
    if (dbm >= -51) return 31;
    return (dbm + 113) / 2;
}

net::SignalStrength parseSigInfoTlvs(const qmi::Message& msg) {
    auto ss = makeUnavailableSignalStrength();
    // TLV 0x14: LTE sig info { int8 rssi, int8 rsrq, int16 rsrp, int16 snr (0.1 dB) }
    if (auto t = msg.findTlv(0x14); t && t->size() >= 6) {
        const int8_t rssi = static_cast<int8_t>((*t)[0]);
        const int8_t rsrq = static_cast<int8_t>((*t)[1]);
        int16_t rsrp = 0, snr = 0;
        std::memcpy(&rsrp, t->data() + 2, 2);
        std::memcpy(&snr, t->data() + 4, 2);
        ss.lte.signalStrength = rssiDbmToAsu(rssi);
        if (rsrp < 0 && rsrp >= -140) ss.lte.rsrp = -rsrp;
        if (rsrq < 0 && rsrq >= -34) ss.lte.rsrq = -rsrq;
        ss.lte.rssnr = snr;  // 0.1 dB units match Android LteSignalStrength::rssnr
    }
    // TLV 0x13: WCDMA sig info { int8 rssi, int16 ecio (-0.5 dB) }
    if (auto t = msg.findTlv(0x13); t && t->size() >= 3) {
        const int8_t rssi = static_cast<int8_t>((*t)[0]);
        int16_t ecio = 0;
        std::memcpy(&ecio, t->data() + 1, 2);
        ss.wcdma.signalStrength = rssiDbmToAsu(rssi);
        if (rssi <= -25 && rssi >= -120) ss.wcdma.rscp = rssi + 120;
        if (ecio <= 0 && ecio >= -48) ss.wcdma.ecno = ecio / -2;
    }
    // TLV 0x12: GSM sig info { int8 rssi }
    if (auto t = msg.findTlv(0x12); t && t->size() >= 1) {
        const int8_t rssi = static_cast<int8_t>((*t)[0]);
        ss.gsm.signalStrength = rssiDbmToAsu(rssi);
    }
    return ss;
}

struct ParsedServingSystem {
    uint8_t reg = 0;
    uint8_t cs_attach = 0;
    uint8_t ps_attach = 0;
    uint8_t roaming_ind = 1;  // 0=roaming, 1=home in QMI NAS
    RadioTechnology rat = RadioTechnology::UNKNOWN;
    std::string mcc;
    std::string mnc;
    std::string op_name;
    int32_t cell_id = kUnavailable;
    int32_t lac = kUnavailable;
    int32_t tac = kUnavailable;
};

ParsedServingSystem parseServingSystem(const qmi::Message& msg) {
    ParsedServingSystem out{};
    std::vector<uint8_t> data_caps;
    if (auto tc = msg.findTlv(0x14); tc && tc->size() >= 1) {
        const uint8_t n = (*tc)[0];
        for (uint8_t i = 0; i < n && 1u + i < tc->size(); ++i) data_caps.push_back((*tc)[1 + i]);
    }
    if (auto t01 = msg.findTlv(0x01); t01 && t01->size() >= 5) {
        out.reg = (*t01)[0];
        out.cs_attach = (*t01)[1];
        out.ps_attach = (*t01)[2];
        const uint8_t nr = (*t01)[4];
        if (nr > 0 && t01->size() >= 6) {
            out.rat = mapRadioIfAndCaps((*t01)[5], data_caps);
        }
    }
    if (auto t10 = msg.findTlv(0x10); t10 && t10->size() >= 1) {
        out.roaming_ind = (*t10)[0];
    }
    bool mnc_3digit = false;
    if (auto t1a = msg.findTlv(0x1A); t1a && t1a->size() >= 1) {
        mnc_3digit = ((*t1a)[0] != 0);
    }
    if (auto t12 = msg.findTlv(0x12); t12 && t12->size() >= 5) {
        uint16_t mcc = 0, mnc = 0;
        std::memcpy(&mcc, t12->data(), 2);
        std::memcpy(&mnc, t12->data() + 2, 2);
        const uint8_t dlen = (*t12)[4];
        if (mcc != 0 && mcc != 0xFFFF) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%03u", mcc);
            out.mcc = buf;
        }
        if (mnc != 0xFFFF) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), mnc_3digit ? "%03u" : "%02u", mnc);
            out.mnc = buf;
        }
        if (dlen > 0 && 5u + dlen <= t12->size()) {
            out.op_name.assign(reinterpret_cast<const char*>(t12->data() + 5), dlen);
        }
    }
    if (auto cid = msg.getScalar<uint32_t>(0x1D)) out.cell_id = static_cast<int32_t>(*cid);
    if (auto lac = msg.getScalar<uint16_t>(0x1E)) out.lac = static_cast<int32_t>(*lac);
    if (auto tac = msg.getScalar<uint16_t>(0x24)) out.tac = static_cast<int32_t>(*tac);
    return out;
}

net::RegStateResult buildRegStateResult(const ParsedServingSystem& ss, bool is_data) {
    net::RegStateResult res{};
    res.rat = ss.rat;
    res.registeredPlmn = ss.mcc + ss.mnc;

    const bool attached = is_data ? (ss.ps_attach == 1)
                                  : (ss.cs_attach == 1 ||
                                     (ss.rat == RadioTechnology::LTE && ss.ps_attach == 1));
    if (ss.reg == 1 && attached) {
        // QMI NAS roaming_ind: 0 = roaming, 1 = off (home)
        res.regState = (ss.roaming_ind == 0) ? net::RegState::REG_ROAMING : net::RegState::REG_HOME;
    } else if (ss.reg == 2) {
        res.regState = net::RegState::NOT_REG_MT_SEARCHING_OP;
    } else if (ss.reg == 3) {
        res.regState = net::RegState::REG_DENIED;
    } else {
        res.regState = net::RegState::NOT_REG_MT_NOT_SEARCHING_OP;
    }

    net::OperatorInfo op{};
    op.alphaLong = ss.op_name;
    op.alphaShort = ss.op_name;
    op.operatorNumeric = res.registeredPlmn;
    op.status = net::OperatorInfo::STATUS_CURRENT;

    if (ss.rat == RadioTechnology::LTE || ss.rat == RadioTechnology::LTE_CA) {
        net::CellIdentityLte lte{};
        lte.mcc = ss.mcc;
        lte.mnc = ss.mnc;
        lte.ci = ss.cell_id;
        lte.pci = kUnavailable;
        lte.tac = ss.tac;
        lte.earfcn = kUnavailable;
        lte.bandwidth = kUnavailable;
        lte.operatorNames = op;
        res.cellIdentity.set<net::CellIdentity::lte>(std::move(lte));
    } else if (ss.rat == RadioTechnology::UMTS || ss.rat == RadioTechnology::HSDPA ||
               ss.rat == RadioTechnology::HSUPA || ss.rat == RadioTechnology::HSPA ||
               ss.rat == RadioTechnology::HSPAP) {
        net::CellIdentityWcdma w{};
        w.mcc = ss.mcc;
        w.mnc = ss.mnc;
        w.lac = ss.lac;
        w.cid = ss.cell_id;
        w.psc = kUnavailable;
        w.uarfcn = kUnavailable;
        w.operatorNames = op;
        res.cellIdentity.set<net::CellIdentity::wcdma>(std::move(w));
    } else if (ss.rat == RadioTechnology::GSM || ss.rat == RadioTechnology::GPRS ||
               ss.rat == RadioTechnology::EDGE) {
        net::CellIdentityGsm g{};
        g.mcc = ss.mcc;
        g.mnc = ss.mnc;
        g.lac = ss.lac;
        g.cid = ss.cell_id;
        g.arfcn = kUnavailable;
        g.bsic = -1;
        g.operatorNames = op;
        res.cellIdentity.set<net::CellIdentity::gsm>(std::move(g));
    } else {
        res.cellIdentity.set<net::CellIdentity::noinit>(true);
    }
    res.accessTechnologySpecificInfo.set<net::AccessTechnologySpecificInfo::noinit>(true);
    return res;
}

uint16_t rafBitmapToQmiModePref(int32_t raf) {
    uint16_t mp = 0;
    const int32_t gsm_mask = static_cast<int32_t>(RadioAccessFamily::GSM) |
                             static_cast<int32_t>(RadioAccessFamily::GPRS) |
                             static_cast<int32_t>(RadioAccessFamily::EDGE);
    const int32_t umts_mask = static_cast<int32_t>(RadioAccessFamily::UMTS) |
                              static_cast<int32_t>(RadioAccessFamily::HSDPA) |
                              static_cast<int32_t>(RadioAccessFamily::HSUPA) |
                              static_cast<int32_t>(RadioAccessFamily::HSPA) |
                              static_cast<int32_t>(RadioAccessFamily::HSPAP);
    const int32_t lte_mask = static_cast<int32_t>(RadioAccessFamily::LTE) |
                             static_cast<int32_t>(RadioAccessFamily::LTE_CA);
    if (raf & gsm_mask) mp |= 0x0004;
    if (raf & umts_mask) mp |= 0x0008;
    if (raf & lte_mask) mp |= 0x0010;
    return mp ? mp : 0x001C;
}

int32_t qmiModePrefToRafBitmap(uint16_t mp) {
    int32_t raf = 0;
    if (mp & 0x0004) {
        raf |= static_cast<int32_t>(RadioAccessFamily::GSM) |
               static_cast<int32_t>(RadioAccessFamily::GPRS) |
               static_cast<int32_t>(RadioAccessFamily::EDGE);
    }
    if (mp & 0x0008) {
        raf |= static_cast<int32_t>(RadioAccessFamily::UMTS) |
               static_cast<int32_t>(RadioAccessFamily::HSDPA) |
               static_cast<int32_t>(RadioAccessFamily::HSUPA) |
               static_cast<int32_t>(RadioAccessFamily::HSPA) |
               static_cast<int32_t>(RadioAccessFamily::HSPAP);
    }
    if (mp & 0x0010) {
        raf |= static_cast<int32_t>(RadioAccessFamily::LTE) |
               static_cast<int32_t>(RadioAccessFamily::LTE_CA);
    }
    return raf;
}

}  // namespace

RadioNetwork::RadioNetwork(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    nas_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kNas);
    if (nas_) {
        nas_->setIndicationCallback([this](const qmi::Message& m) { onNasIndication(m); });
        nas_->setServiceStateCallback([this](bool avail) { onNasServiceState(avail); });
        if (nas_->isAvailable()) {
            onNasServiceState(true);
        }
    }
}

std::shared_ptr<net::IRadioNetworkResponse> RadioNetwork::response() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return resp_;
}

std::shared_ptr<net::IRadioNetworkIndication> RadioNetwork::indication() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return ind_;
}

void RadioNetwork::onNasServiceState(bool available) {
    if (!available) {
        ALOGW("NAS service unavailable");
        return;
    }
    ALOGI("NAS service available, registering serving-system/sig-info indications");
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x10, 1);  // system selection preference
    req.putScalar<uint8_t>(0x13, 1);  // serving system events
    req.putScalar<uint8_t>(0x15, 1);  // sys_info
    req.putScalar<uint8_t>(0x18, 1);  // sig_info
    nas_->sendAsync(kNasIndicationRegister, req.bytes(), 3000, [](qmi::Response) {});
}

void RadioNetwork::onNasIndication(const qmi::Message& msg) {
    auto i = indication();
    if (!i) return;
    if (msg.msg_id == kNasServingSystemInd || msg.msg_id == kNasSysInfoInd) {
        i->networkStateChanged(RadioIndicationType::UNSOLICITED);
    } else if (msg.msg_id == kNasSigInfoInd) {
        i->currentSignalStrength(RadioIndicationType::UNSOLICITED, parseSigInfoTlvs(msg));
    }
}

::ndk::ScopedAStatus RadioNetwork::setResponseFunctions(
        const std::shared_ptr<net::IRadioNetworkResponse>& radioNetworkResponse,
        const std::shared_ptr<net::IRadioNetworkIndication>& radioNetworkIndication) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        resp_ = radioNetworkResponse;
        ind_ = radioNetworkIndication;
    }
    ALOGI("IRadioNetwork response functions registered");
    return ::ndk::ScopedAStatus::ok();
}

void RadioNetwork::queryRegistrationState(int32_t serial, bool is_data) {
    auto reply = [this, serial, is_data](RadioError err, const net::RegStateResult& rsr) {
        if (auto r = response()) {
            if (is_data) r->getDataRegistrationStateResponse(makeResponseInfo(serial, err), rsr);
            else r->getVoiceRegistrationStateResponse(makeResponseInfo(serial, err), rsr);
        }
    };
    if (!nas_) {
        net::RegStateResult empty{};
        empty.cellIdentity.set<net::CellIdentity::noinit>(true);
        empty.accessTechnologySpecificInfo.set<net::AccessTechnologySpecificInfo::noinit>(true);
        reply(RadioError::RADIO_NOT_AVAILABLE, empty);
        return;
    }
    nas_->sendAsync(kNasGetServingSystem, {}, 3000, [reply, is_data](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        if (err != RadioError::NONE) {
            net::RegStateResult empty{};
            empty.cellIdentity.set<net::CellIdentity::noinit>(true);
            empty.accessTechnologySpecificInfo.set<net::AccessTechnologySpecificInfo::noinit>(true);
            reply(err, empty);
            return;
        }
        auto ss = parseServingSystem(resp.msg);
        reply(RadioError::NONE, buildRegStateResult(ss, is_data));
    });
}

::ndk::ScopedAStatus RadioNetwork::getVoiceRegistrationState(int32_t serial) {
    queryRegistrationState(serial, /*is_data=*/false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getDataRegistrationState(int32_t serial) {
    queryRegistrationState(serial, /*is_data=*/true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getOperator(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getOperatorResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), "", "", "");
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetServingSystem, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        std::string long_name, short_name, numeric;
        if (err == RadioError::NONE) {
            auto ss = parseServingSystem(resp.msg);
            numeric = ss.mcc + ss.mnc;
            long_name = ss.op_name.empty() ? numeric : ss.op_name;
            short_name = long_name;
        }
        if (auto r = response()) {
            r->getOperatorResponse(makeResponseInfo(serial, err), long_name, short_name, numeric);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getSignalStrength(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getSignalStrengthResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                         makeUnavailableSignalStrength());
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetSigInfo, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        auto ss = (err == RadioError::NONE) ? parseSigInfoTlvs(resp.msg)
                                            : makeUnavailableSignalStrength();
        if (auto r = response()) r->getSignalStrengthResponse(makeResponseInfo(serial, err), ss);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getVoiceRadioTechnology(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getVoiceRadioTechnologyResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                    RadioTechnology::UNKNOWN);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetServingSystem, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        auto rat = (err == RadioError::NONE) ? parseServingSystem(resp.msg).rat
                                             : RadioTechnology::UNKNOWN;
        if (auto r = response()) {
            r->getVoiceRadioTechnologyResponse(makeResponseInfo(serial, err), rat);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getCellInfoList(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getCellInfoListResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), {});
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetServingSystem, {}, 3000, [this, serial](qmi::Response resp) {
        std::vector<net::CellInfo> list;
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            auto ss = parseServingSystem(resp.msg);
            auto rsr = buildRegStateResult(ss, true);
            if (rsr.cellIdentity.getTag() == net::CellIdentity::lte) {
                net::CellInfo ci{};
                ci.registered = (ss.reg == 1);
                ci.connectionStatus = net::CellConnectionStatus::PRIMARY_SERVING;
                net::CellInfoLte lte{};
                lte.cellIdentityLte = rsr.cellIdentity.get<net::CellIdentity::lte>();
                lte.signalStrengthLte = makeUnavailableSignalStrength().lte;
                ci.ratSpecificInfo.set<net::CellInfoRatSpecificInfo::lte>(std::move(lte));
                list.push_back(std::move(ci));
            } else if (rsr.cellIdentity.getTag() == net::CellIdentity::wcdma) {
                net::CellInfo ci{};
                ci.registered = (ss.reg == 1);
                ci.connectionStatus = net::CellConnectionStatus::PRIMARY_SERVING;
                net::CellInfoWcdma w{};
                w.cellIdentityWcdma = rsr.cellIdentity.get<net::CellIdentity::wcdma>();
                w.signalStrengthWcdma = makeUnavailableSignalStrength().wcdma;
                ci.ratSpecificInfo.set<net::CellInfoRatSpecificInfo::wcdma>(std::move(w));
                list.push_back(std::move(ci));
            } else if (rsr.cellIdentity.getTag() == net::CellIdentity::gsm) {
                net::CellInfo ci{};
                ci.registered = (ss.reg == 1);
                ci.connectionStatus = net::CellConnectionStatus::PRIMARY_SERVING;
                net::CellInfoGsm g{};
                g.cellIdentityGsm = rsr.cellIdentity.get<net::CellIdentity::gsm>();
                g.signalStrengthGsm = makeUnavailableSignalStrength().gsm;
                ci.ratSpecificInfo.set<net::CellInfoRatSpecificInfo::gsm>(std::move(g));
                list.push_back(std::move(ci));
            }
        }
        if (auto r = response()) r->getCellInfoListResponse(makeResponseInfo(serial, err), list);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getAllowedNetworkTypesBitmap(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getAllowedNetworkTypesBitmapResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), 0);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetSysSelPref, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        int32_t raf = 0;
        if (err == RadioError::NONE) {
            if (auto mp = resp.msg.getScalar<uint16_t>(0x11)) {
                raf = qmiModePrefToRafBitmap(*mp);
            }
        }
        if (auto r = response()) {
            r->getAllowedNetworkTypesBitmapResponse(makeResponseInfo(serial, err), raf);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setAllowedNetworkTypesBitmap(int32_t serial,
                                                                int32_t networkTypeBitmap) {
    if (!nas_) {
        if (auto r = response()) {
            r->setAllowedNetworkTypesBitmapResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint16_t>(0x11, rafBitmapToQmiModePref(networkTypeBitmap));
    req.putScalar<uint8_t>(0x17, 0);  // change_duration = POWER_CYCLE (RAM-only, no NV write!)
    nas_->sendAsync(kNasSetSysSelPref, req.bytes(), 4000, [this, serial](qmi::Response resp) {
        if (auto r = response()) {
            r->setAllowedNetworkTypesBitmapResponse(makeResponseInfo(serial, qmiToRadioError(resp)));
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getNetworkSelectionMode(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getNetworkSelectionModeResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), false);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    nas_->sendAsync(kNasGetSysSelPref, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        bool manual = false;
        if (err == RadioError::NONE) {
            if (auto t = resp.msg.findTlv(0x16); t && t->size() >= 1) {
                manual = ((*t)[0] == 1);
            }
        }
        if (auto r = response()) {
            r->getNetworkSelectionModeResponse(makeResponseInfo(serial, err), manual);
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setNetworkSelectionModeAutomatic(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->setNetworkSelectionModeAutomaticResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 1);  // automatic registration
    nas_->sendAsync(kNasInitiateNetworkRegister, req.bytes(), 10000,
                    [this, serial](qmi::Response resp) {
                        if (auto r = response()) {
                            r->setNetworkSelectionModeAutomaticResponse(
                                    makeResponseInfo(serial, qmiToRadioError(resp)));
                        }
                    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setNetworkSelectionModeManual(int32_t serial,
                                                                 const std::string& operatorNumeric,
                                                                 AccessNetwork ran) {
    if (!nas_ || operatorNumeric.size() < 5) {
        if (auto r = response()) {
            r->setNetworkSelectionModeManualResponse(
                    makeResponseInfo(serial, nas_ ? RadioError::INVALID_ARGUMENTS
                                                  : RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    const uint16_t mcc = static_cast<uint16_t>(std::atoi(operatorNumeric.substr(0, 3).c_str()));
    const uint16_t mnc = static_cast<uint16_t>(std::atoi(operatorNumeric.substr(3).c_str()));
    uint8_t rat = 0x08;  // LTE
    if (ran == AccessNetwork::GERAN) rat = 0x04;
    else if (ran == AccessNetwork::UTRAN) rat = 0x05;

    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, 2);  // manual registration
    uint8_t manual_info[5];
    std::memcpy(manual_info, &mcc, 2);
    std::memcpy(manual_info + 2, &mnc, 2);
    manual_info[4] = rat;
    req.putBytes(0x10, manual_info);
    nas_->sendAsync(kNasInitiateNetworkRegister, req.bytes(), 15000,
                    [this, serial](qmi::Response resp) {
                        if (auto r = response()) {
                            r->setNetworkSelectionModeManualResponse(
                                    makeResponseInfo(serial, qmiToRadioError(resp)));
                        }
                    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getAvailableNetworks(int32_t serial) {
    if (!nas_) {
        if (auto r = response()) {
            r->getAvailableNetworksResponse(
                    makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), {});
        }
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x10, 0x07);  // GSM | UMTS | LTE
    nas_->sendAsync(kNasPerformNetworkScan, req.bytes(), 45000, [this, serial](qmi::Response resp) {
        std::vector<net::OperatorInfo> ops;
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            if (auto t = resp.msg.findTlv(0x10); t && t->size() >= 2) {
                uint16_t count = 0;
                std::memcpy(&count, t->data(), 2);
                const uint8_t* p = t->data() + 2;
                const uint8_t* end = t->data() + t->size();
                for (uint16_t i = 0; i < count && p + 6 <= end; ++i) {
                    uint16_t mcc = 0, mnc = 0;
                    std::memcpy(&mcc, p, 2);
                    std::memcpy(&mnc, p + 2, 2);
                    const uint8_t status_bits = p[4];
                    const uint8_t dlen = p[5];
                    p += 6;
                    if (p + dlen > end) break;
                    std::string desc(reinterpret_cast<const char*>(p), dlen);
                    p += dlen;
                    char num[12];
                    std::snprintf(num, sizeof(num), "%03u%02u", mcc, mnc);
                    net::OperatorInfo oi{};
                    oi.operatorNumeric = num;
                    oi.alphaLong = desc.empty() ? oi.operatorNumeric : desc;
                    oi.alphaShort = oi.alphaLong;
                    if (status_bits & 0x04) oi.status = net::OperatorInfo::STATUS_CURRENT;
                    else if (status_bits & 0x10) oi.status = net::OperatorInfo::STATUS_FORBIDDEN;
                    else oi.status = net::OperatorInfo::STATUS_AVAILABLE;
                    ops.push_back(std::move(oi));
                }
            }
        }
        if (auto r = response()) r->getAvailableNetworksResponse(makeResponseInfo(serial, err), ops);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getImsRegistrationState(int32_t serial) {
    if (auto r = response()) {
        r->getImsRegistrationStateResponse(makeResponseInfo(serial), /*isRegistered=*/false,
                                           RadioTechnologyFamily::THREE_GPP);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getBarringInfo(int32_t serial) {
    if (auto r = response()) {
        net::CellIdentity cid{};
        cid.set<net::CellIdentity::noinit>(true);
        r->getBarringInfoResponse(makeResponseInfo(serial), cid, {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getUsageSetting(int32_t serial) {
    net::UsageSetting u = net::UsageSetting::DATA_CENTRIC;
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        u = usage_setting_;
    }
    if (auto r = response()) r->getUsageSettingResponse(makeResponseInfo(serial), u);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setUsageSetting(int32_t serial, net::UsageSetting usageSetting) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        usage_setting_ = usageSetting;
    }
    if (auto r = response()) r->setUsageSettingResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setIndicationFilter(int32_t serial, int32_t) {
    if (auto r = response()) r->setIndicationFilterResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSignalStrengthReportingCriteria(
        int32_t serial, const std::vector<net::SignalThresholdInfo>&) {
    if (auto r = response()) r->setSignalStrengthReportingCriteriaResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setLinkCapacityReportingCriteria(
        int32_t serial, int32_t, int32_t, int32_t, const std::vector<int32_t>&,
        const std::vector<int32_t>&, AccessNetwork) {
    if (auto r = response()) r->setLinkCapacityReportingCriteriaResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setCellInfoListRate(int32_t serial, int32_t) {
    if (auto r = response()) r->setCellInfoListRateResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setLocationUpdates(int32_t serial, bool) {
    if (auto r = response()) r->setLocationUpdatesResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSuppServiceNotifications(int32_t serial, bool) {
    if (auto r = response()) r->setSuppServiceNotificationsResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getAvailableBandModes(int32_t serial) {
    if (auto r = response()) {
        r->getAvailableBandModesResponse(makeResponseInfo(serial), {net::RadioBandMode::BAND_MODE_UNSPECIFIED});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setBandMode(int32_t serial, net::RadioBandMode) {
    if (auto r = response()) {
        r->setBandModeResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setBarringPassword(int32_t serial, const std::string&,
                                                      const std::string&, const std::string&) {
    if (auto r = response()) {
        r->setBarringPasswordResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getCdmaRoamingPreference(int32_t serial) {
    if (auto r = response()) {
        r->getCdmaRoamingPreferenceResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                net::CdmaRoamingType::HOME_NETWORK);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setCdmaRoamingPreference(int32_t serial, net::CdmaRoamingType) {
    if (auto r = response()) {
        r->setCdmaRoamingPreferenceResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::getSystemSelectionChannels(int32_t serial) {
    if (auto r = response()) r->getSystemSelectionChannelsResponse(makeResponseInfo(serial), {});
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSystemSelectionChannels(
        int32_t serial, bool, const std::vector<net::RadioAccessSpecifier>&) {
    if (auto r = response()) r->setSystemSelectionChannelsResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isNrDualConnectivityEnabled(int32_t serial) {
    if (auto r = response()) {
        r->isNrDualConnectivityEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setNrDualConnectivityState(int32_t serial,
                                                              net::NrDualConnectivityState) {
    if (auto r = response()) {
        r->setNrDualConnectivityStateResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::startNetworkScan(int32_t serial, const net::NetworkScanRequest&) {
    if (auto r = response()) {
        r->startNetworkScanResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::stopNetworkScan(int32_t serial) {
    if (auto r = response()) r->stopNetworkScanResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::supplyNetworkDepersonalization(int32_t serial,
                                                                  const std::string&) {
    if (auto r = response()) {
        r->supplyNetworkDepersonalizationResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setEmergencyMode(int32_t serial, net::EmergencyMode) {
    if (auto r = response()) {
        r->setEmergencyModeResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                                    net::EmergencyRegResult{});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::triggerEmergencyNetworkScan(
        int32_t serial, const net::EmergencyNetworkScanTrigger&) {
    if (auto r = response()) {
        r->triggerEmergencyNetworkScanResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::cancelEmergencyNetworkScan(int32_t serial, bool) {
    if (auto r = response()) r->cancelEmergencyNetworkScanResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::exitEmergencyMode(int32_t serial) {
    if (auto r = response()) r->exitEmergencyModeResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setNullCipherAndIntegrityEnabled(int32_t serial, bool) {
    if (auto r = response()) {
        r->setNullCipherAndIntegrityEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isNullCipherAndIntegrityEnabled(int32_t serial) {
    if (auto r = response()) {
        r->isNullCipherAndIntegrityEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isN1ModeEnabled(int32_t serial) {
    if (auto r = response()) {
        r->isN1ModeEnabledResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setN1ModeEnabled(int32_t serial, bool) {
    if (auto r = response()) {
        r->setN1ModeEnabledResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isCellularIdentifierTransparencyEnabled(int32_t serial) {
    if (auto r = response()) {
        r->isCellularIdentifierTransparencyEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setCellularIdentifierTransparencyEnabled(int32_t serial, bool) {
    if (auto r = response()) {
        r->setCellularIdentifierTransparencyEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSecurityAlgorithmsUpdatedEnabled(int32_t serial, bool) {
    if (auto r = response()) {
        r->setSecurityAlgorithmsUpdatedEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isSecurityAlgorithmsUpdatedEnabled(int32_t serial) {
    if (auto r = response()) {
        r->isSecurityAlgorithmsUpdatedEnabledResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSatellitePlmn(int32_t serial, const std::vector<std::string>&,
                                                    const std::vector<std::string>&) {
    if (auto r = response()) {
        r->setSatellitePlmnResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::setSatelliteEnabledForCarrier(int32_t serial, bool) {
    if (auto r = response()) {
        r->setSatelliteEnabledForCarrierResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::isSatelliteEnabledForCarrier(int32_t serial) {
    if (auto r = response()) {
        r->isSatelliteEnabledForCarrierResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), false);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioNetwork::responseAcknowledgement() {
    return ::ndk::ScopedAStatus::ok();
}

}  // namespace t545::radio
