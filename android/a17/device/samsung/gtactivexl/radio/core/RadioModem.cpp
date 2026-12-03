// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — IRadioModem/slot1 implementation (QMI DMS=2)
// Safety: NEVER writes NV items; NEVER logs IMEI/IMEISV/ESN/MEID.
#define LOG_TAG "t545-radio-modem"

#include "RadioModem.h"

#include <aidl/android/hardware/radio/RadioAccessFamily.h>
#include <aidl/android/hardware/radio/RadioTechnology.h>
#include <log/log.h>

namespace t545::radio {

namespace modem = ::aidl::android::hardware::radio::modem;
using ::aidl::android::hardware::radio::RadioAccessFamily;
using ::aidl::android::hardware::radio::RadioTechnology;

namespace {

constexpr uint16_t kDmsSetEventReport = 0x0001;
constexpr uint16_t kDmsEventReportInd = 0x0001;
constexpr uint16_t kDmsGetDeviceRevId = 0x0023;
constexpr uint16_t kDmsGetDeviceSerialNumbers = 0x0025;
constexpr uint16_t kDmsGetOperatingMode = 0x002D;
constexpr uint16_t kDmsSetOperatingMode = 0x002E;

constexpr uint8_t kDmsModeOnline = 0;
constexpr uint8_t kDmsModeLowPower = 1;

constexpr int32_t kT545RafBitmap =
        static_cast<int32_t>(RadioAccessFamily::GSM) |
        static_cast<int32_t>(RadioAccessFamily::GPRS) |
        static_cast<int32_t>(RadioAccessFamily::EDGE) |
        static_cast<int32_t>(RadioAccessFamily::UMTS) |
        static_cast<int32_t>(RadioAccessFamily::HSDPA) |
        static_cast<int32_t>(RadioAccessFamily::HSUPA) |
        static_cast<int32_t>(RadioAccessFamily::HSPA) |
        static_cast<int32_t>(RadioAccessFamily::HSPAP) |
        static_cast<int32_t>(RadioAccessFamily::LTE) |
        static_cast<int32_t>(RadioAccessFamily::LTE_CA);

RadioState dmsModeToRadioState(uint8_t mode) {
    return (mode == kDmsModeOnline) ? RadioState::ON : RadioState::OFF;
}

}  // namespace

RadioModem::RadioModem(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    dms_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kDms);
    if (dms_) {
        dms_->setIndicationCallback([this](const qmi::Message& m) { onDmsIndication(m); });
        dms_->setServiceStateCallback([this](bool avail) { onDmsServiceState(avail); });
        if (dms_->isAvailable()) {
            onDmsServiceState(true);
        }
    }
}

std::shared_ptr<modem::IRadioModemResponse> RadioModem::response() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return resp_;
}

std::shared_ptr<modem::IRadioModemIndication> RadioModem::indication() const {
    std::lock_guard<std::mutex> l(cb_mu_);
    return ind_;
}

modem::RadioCapability RadioModem::makeDefaultCapability(int32_t session) const {
    modem::RadioCapability rc{};
    rc.session = session;
    rc.phase = modem::RadioCapability::PHASE_CONFIGURED;
    rc.raf = kT545RafBitmap;
    rc.logicalModemUuid = "modem0";
    rc.status = modem::RadioCapability::STATUS_SUCCESS;
    return rc;
}

void RadioModem::onDmsServiceState(bool available) {
    if (!available) {
        ALOGW("DMS service unavailable (SSR)");
        ctx_->setRadioState(RadioState::UNAVAILABLE);
        if (auto i = indication()) {
            i->radioStateChanged(RadioIndicationType::UNSOLICITED, RadioState::UNAVAILABLE);
            i->modemReset(RadioIndicationType::UNSOLICITED, "mpss_ssr");
        }
        return;
    }

    ALOGI("DMS service available, subscribing to operating-mode events");
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x14, 1);  // report_oprt_mode_state = 1
    dms_->sendAsync(kDmsSetEventReport, req.bytes(), 3000, [](qmi::Response) {});
    syncOperatingMode();
}

void RadioModem::syncOperatingMode() {
    if (!dms_) return;
    dms_->sendAsync(kDmsGetOperatingMode, {}, 3000, [this](qmi::Response resp) {
        RadioState st = RadioState::OFF;
        if (resp.ok()) {
            if (auto m = resp.msg.getScalar<uint8_t>(0x01)) {
                st = dmsModeToRadioState(*m);
                ALOGI("DMS operating mode=%u -> RadioState=%d", *m, static_cast<int>(st));
            }
        }
        ctx_->setRadioState(st);
        if (auto i = indication()) {
            i->radioStateChanged(RadioIndicationType::UNSOLICITED, st);
        }
    });
}

void RadioModem::onDmsIndication(const qmi::Message& msg) {
    if (msg.msg_id != kDmsEventReportInd) return;
    if (auto m = msg.getScalar<uint8_t>(0x14)) {
        const auto st = dmsModeToRadioState(*m);
        ALOGI("DMS operating mode ind=%u -> RadioState=%d", *m, static_cast<int>(st));
        ctx_->setRadioState(st);
        if (auto i = indication()) {
            i->radioStateChanged(RadioIndicationType::UNSOLICITED, st);
        }
    }
}

::ndk::ScopedAStatus RadioModem::setResponseFunctions(
        const std::shared_ptr<modem::IRadioModemResponse>& radioModemResponse,
        const std::shared_ptr<modem::IRadioModemIndication>& radioModemIndication) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        resp_ = radioModemResponse;
        ind_ = radioModemIndication;
    }
    ALOGI("IRadioModem response functions registered");
    if (auto i = indication()) {
        i->rilConnected(RadioIndicationType::UNSOLICITED);
        i->radioStateChanged(RadioIndicationType::UNSOLICITED, ctx_->radioState());
    }
    if (dms_ && dms_->isAvailable()) {
        syncOperatingMode();
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::enableModem(int32_t serial, bool on) {
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        stack_enabled_ = on;
    }
    if (!dms_) {
        if (auto r = response()) r->enableModemResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, on ? kDmsModeOnline : kDmsModeLowPower);
    dms_->sendAsync(kDmsSetOperatingMode, req.bytes(), 5000, [this, serial, on](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            const auto st = on ? RadioState::ON : RadioState::OFF;
            ctx_->setRadioState(st);
            if (auto i = indication()) i->radioStateChanged(RadioIndicationType::UNSOLICITED, st);
        }
        if (auto r = response()) r->enableModemResponse(makeResponseInfo(serial, err));
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getBasebandVersion(int32_t serial) {
    if (!dms_) {
        if (auto r = response()) {
            r->getBasebandVersionResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), "");
        }
        return ::ndk::ScopedAStatus::ok();
    }
    dms_->sendAsync(kDmsGetDeviceRevId, {}, 3000, [this, serial](qmi::Response resp) {
        std::string rev;
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            if (auto s = resp.msg.getString(0x01)) rev = *s;
        }
        if (auto r = response()) r->getBasebandVersionResponse(makeResponseInfo(serial, err), rev);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getDeviceIdentity(int32_t serial) {
    if (!dms_) {
        if (auto r = response()) {
            r->getDeviceIdentityResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                         "", "", "", "");
        }
        return ::ndk::ScopedAStatus::ok();
    }
    dms_->sendAsync(kDmsGetDeviceSerialNumbers, {}, 3000, [this, serial](qmi::Response resp) {
        std::string imei, imeisv;
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            // Privacy: never log IMEI or IMEISV strings.
            if (auto s = resp.msg.getString(0x11)) imei = *s;
            if (auto s = resp.msg.getString(0x13)) imeisv = *s;
        }
        if (auto r = response()) {
            r->getDeviceIdentityResponse(makeResponseInfo(serial, err), imei, imeisv, "", "");
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getImei(int32_t serial) {
    if (!dms_) {
        if (auto r = response()) {
            r->getImeiResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE), std::nullopt);
        }
        return ::ndk::ScopedAStatus::ok();
    }
    dms_->sendAsync(kDmsGetDeviceSerialNumbers, {}, 3000, [this, serial](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        std::optional<modem::ImeiInfo> info;
        if (err == RadioError::NONE) {
            if (auto s = resp.msg.getString(0x11); s && !s->empty()) {
                modem::ImeiInfo ii{};
                ii.type = modem::ImeiInfo::ImeiType::PRIMARY;
                ii.imei = *s;
                if (auto sv = resp.msg.getString(0x13)) ii.svn = *sv;
                info = std::move(ii);
            }
        }
        if (auto r = response()) r->getImeiResponse(makeResponseInfo(serial, err), info);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getHardwareConfig(int32_t serial) {
    if (auto r = response()) {
        modem::HardwareConfig m{};
        m.type = modem::HardwareConfig::TYPE_MODEM;
        m.uuid = "modem0";
        m.state = modem::HardwareConfig::STATE_ENABLED;
        modem::HardwareConfigModem mc{};
        mc.rilModel = 0;  // single
        mc.rat = RadioTechnology::LTE;
        mc.maxVoiceCalls = 1;
        mc.maxDataCalls = 4;
        mc.maxStandby = 1;
        m.modem.push_back(mc);

        modem::HardwareConfig s{};
        s.type = modem::HardwareConfig::TYPE_SIM;
        s.uuid = "sim0";
        s.state = modem::HardwareConfig::STATE_ENABLED;
        modem::HardwareConfigSim sc{};
        sc.modemUuid = "modem0";
        s.sim.push_back(sc);

        r->getHardwareConfigResponse(makeResponseInfo(serial), {std::move(m), std::move(s)});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getModemActivityInfo(int32_t serial) {
    if (auto r = response()) {
        modem::ActivityStatsInfo stats{};
        r->getModemActivityInfoResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED),
                                        stats);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getModemStackStatus(int32_t serial) {
    bool enabled = true;
    {
        std::lock_guard<std::mutex> l(cb_mu_);
        enabled = stack_enabled_;
    }
    if (auto r = response()) {
        r->getModemStackStatusResponse(makeResponseInfo(serial), enabled);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::getRadioCapability(int32_t serial) {
    if (auto r = response()) {
        r->getRadioCapabilityResponse(makeResponseInfo(serial), makeDefaultCapability(0));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::setRadioCapability(int32_t serial, const modem::RadioCapability& rc) {
    auto out = makeDefaultCapability(rc.session);
    if (auto r = response()) {
        r->setRadioCapabilityResponse(makeResponseInfo(serial), out);
    }
    if (auto i = indication()) {
        i->radioCapabilityIndication(RadioIndicationType::UNSOLICITED, out);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::setRadioPower(int32_t serial, bool powerOn,
                                               bool /*forEmergencyCall*/,
                                               bool /*preferredForEmergencyCall*/) {
    if (!dms_) {
        if (auto r = response()) {
            r->setRadioPowerResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }
    ALOGI("setRadioPower(%s)", powerOn ? "ON" : "OFF");
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, powerOn ? kDmsModeOnline : kDmsModeLowPower);
    dms_->sendAsync(kDmsSetOperatingMode, req.bytes(), 5000, [this, serial, powerOn](qmi::Response resp) {
        const auto err = qmiToRadioError(resp);
        if (err == RadioError::NONE) {
            const auto st = powerOn ? RadioState::ON : RadioState::OFF;
            ctx_->setRadioState(st);
            if (auto i = indication()) {
                i->radioStateChanged(RadioIndicationType::UNSOLICITED, st);
            }
        }
        if (auto r = response()) r->setRadioPowerResponse(makeResponseInfo(serial, err));
    });
    return ::ndk::ScopedAStatus::ok();
}

// NV read/write/reset strictly blocked per safety policy.
::ndk::ScopedAStatus RadioModem::nvReadItem(int32_t serial, modem::NvItem) {
    if (auto r = response()) {
        r->nvReadItemResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), "");
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::nvResetConfig(int32_t serial, modem::ResetNvType) {
    if (auto r = response()) {
        r->nvResetConfigResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::nvWriteCdmaPrl(int32_t serial, const std::vector<uint8_t>&) {
    if (auto r = response()) {
        r->nvWriteCdmaPrlResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::nvWriteItem(int32_t serial, const modem::NvWriteItem&) {
    if (auto r = response()) {
        r->nvWriteItemResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::requestShutdown(int32_t serial) {
    if (!dms_) {
        if (auto r = response()) r->requestShutdownResponse(makeResponseInfo(serial));
        return ::ndk::ScopedAStatus::ok();
    }
    qmi::TlvWriter req;
    req.putScalar<uint8_t>(0x01, kDmsModeLowPower);
    dms_->sendAsync(kDmsSetOperatingMode, req.bytes(), 3000, [this, serial](qmi::Response) {
        ctx_->setRadioState(RadioState::OFF);
        if (auto r = response()) r->requestShutdownResponse(makeResponseInfo(serial));
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::sendDeviceState(int32_t serial, modem::DeviceStateType, bool) {
    if (auto r = response()) r->sendDeviceStateResponse(makeResponseInfo(serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioModem::responseAcknowledgement() {
    return ::ndk::ScopedAStatus::ok();
}

}  // namespace t545::radio
