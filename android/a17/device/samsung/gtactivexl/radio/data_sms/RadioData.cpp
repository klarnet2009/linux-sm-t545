// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module B: AIDL V4 IRadioData over QMI WDA/WDS + RmnetCtrl.

#include "RadioData.h"

#include <aidl/android/hardware/radio/RadioConst.h>
#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <thread>

namespace t545::radio {

namespace aidl_data = ::aidl::android::hardware::radio::data;
namespace aidl_radio = ::aidl::android::hardware::radio;

namespace {

// QMI WDA (Service 26) message IDs
constexpr uint16_t kWdaSetDataFormat = 0x0020;

// QMI WDS (Service 1) message IDs
constexpr uint16_t kWdsStartNetworkInterface = 0x0020;
constexpr uint16_t kWdsStopNetworkInterface = 0x0021;
constexpr uint16_t kWdsPktSrvcStatusInd = 0x0022;
constexpr uint16_t kWdsGetRuntimeSettings = 0x002D;
constexpr uint16_t kWdsSetClientIpFamilyPref = 0x004D;
constexpr uint16_t kWdsBindMuxDataPort = 0x00A2;

constexpr uint8_t kIpFamilyV4 = 4;
constexpr uint8_t kIpFamilyV6 = 6;
constexpr uint8_t kWdsPktStatusDisconnected = 1;

// WDS_GET_RUNTIME_SETTINGS requested bitmask:
// IPv4 addr/subnet/gw/DNS + IPv6 addr/gw/DNS + MTU + PCSCF.
constexpr uint32_t kWdsRuntimeSettingsMask = 0x000023FFU;

struct __attribute__((packed)) QmiDataEpId {
    uint32_t ep_type;
    uint32_t iface_id;
};

struct __attribute__((packed)) QmiWdsIpv6Addr {
    uint8_t addr[16];
    uint8_t prefix_len;
};

std::string ipv4FromQmiU32(uint32_t host_le_ip) {
    uint32_t net = htonl(host_le_ip);
    char buf[INET_ADDRSTRLEN]{};
    if (!::inet_ntop(AF_INET, &net, buf, sizeof(buf))) return {};
    return std::string(buf);
}

std::string ipv6FromBytes(const uint8_t bytes[16]) {
    char buf[INET6_ADDRSTRLEN]{};
    if (!::inet_ntop(AF_INET6, bytes, buf, sizeof(buf))) return {};
    return std::string(buf);
}

uint8_t prefixLenFromIpv4Mask(uint32_t mask) {
    if (mask == 0) return 32;
    return static_cast<uint8_t>(__builtin_popcount(mask));
}

uint8_t mapAuthPref(aidl_data::ApnAuthType auth) {
    switch (auth) {
        case aidl_data::ApnAuthType::NO_PAP_NO_CHAP:
            return 0x00;
        case aidl_data::ApnAuthType::PAP_NO_CHAP:
            return 0x01;
        case aidl_data::ApnAuthType::NO_PAP_CHAP:
            return 0x02;
        case aidl_data::ApnAuthType::PAP_CHAP:
            return 0x03;
    }
    return 0x00;
}

aidl_data::DataCallFailCause mapWdsFailCause(const qmi::Response& resp) {
    if (resp.transport != qmi::TransportError::kOk) {
        return aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
    }
    // TLV 0x11: verbose call end reason { uint16_t type, uint16_t reason }
    // Type 6 = 3GPP ESM/SM spec-defined cause codes (directly match DataCallFailCause values).
    if (auto v = resp.msg.findTlv(0x11); v && v->size() >= 4) {
        uint16_t type = 0;
        uint16_t reason = 0;
        std::memcpy(&type, v->data(), 2);
        std::memcpy(&reason, v->data() + 2, 2);
        if (type == 6 && reason != 0) {
            return static_cast<aidl_data::DataCallFailCause>(reason);
        }
    }
    if (resp.qmiError() == 14) {  // QMI_ERR_CALL_FAILED
        return aidl_data::DataCallFailCause::ACTIVATION_REJECT_UNSPECIFIED;
    }
    return aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
}

aidl_data::SetupDataCallResult makeFailedCallResult(aidl_data::DataCallFailCause cause,
                                                    int64_t retry_ms = 3000) {
    aidl_data::SetupDataCallResult res{};
    res.cause = cause;
    res.suggestedRetryTime = retry_ms;
    res.cid = -1;
    res.active = aidl_data::SetupDataCallResult::DATA_CONNECTION_STATUS_INACTIVE;
    res.type = aidl_data::PdpProtocolType::UNKNOWN;
    res.handoverFailureMode = aidl_data::SetupDataCallResult::HANDOVER_FAILURE_MODE_LEGACY;
    return res;
}

}  // namespace

RadioData::RadioData(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    if (ctx_ && ctx_->qmiHub()) {
        wda_client_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kWda);
        if (wda_client_) {
            wda_client_->setServiceStateCallback([this](bool available) {
                if (!available && !shutting_down_.load()) {
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        wda_configured_ = false;
                    }
                    teardownAllPdns(/*notify_framework=*/true);
                }
            });
        }
        ctx_->addRadioStateListener([this](RadioState state) {
            if ((state == RadioState::OFF || state == RadioState::UNAVAILABLE) &&
                !shutting_down_.load()) {
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    wda_configured_ = false;
                }
                teardownAllPdns(/*notify_framework=*/true);
            }
        });
    }
}

RadioData::~RadioData() {
    shutting_down_.store(true);
    teardownAllPdns(/*notify_framework=*/false);
    if (ctx_ && ctx_->qmiHub() && wda_client_) {
        ctx_->qmiHub()->closeClient(wda_client_);
    }
}

std::shared_ptr<aidl_data::IRadioDataResponse> RadioData::getResponse() const {
    std::lock_guard<std::mutex> lock(cb_mu_);
    return response_;
}

std::shared_ptr<aidl_data::IRadioDataIndication> RadioData::getIndication() const {
    std::lock_guard<std::mutex> lock(cb_mu_);
    return indication_;
}

::ndk::ScopedAStatus RadioData::setResponseFunctions(
        const std::shared_ptr<aidl_data::IRadioDataResponse>& radioDataResponse,
        const std::shared_ptr<aidl_data::IRadioDataIndication>& radioDataIndication) {
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        response_ = radioDataResponse;
        indication_ = radioDataIndication;
    }
    return ::ndk::ScopedAStatus::ok();
}

bool RadioData::ensureWdaDataFormat() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (wda_configured_ && rmnet_.isPhysReady()) return true;
    }

    if (!rmnet_.isPhysReady()) {
        return false;
    }
    if (!rmnet_.bringUpPhys(IpaDataFormatDefaults::kDefaultMtu)) {
        return false;
    }
    if (!wda_client_ || !wda_client_->isAvailable()) {
        return false;
    }

    auto tryFormat = [this](uint32_t qmap_proto) -> std::optional<QmapMode> {
        qmi::TlvWriter w;
        w.putScalar<uint8_t>(0x10, IpaDataFormatDefaults::kQosFormatDisabled);
        w.putScalar<uint32_t>(0x11, IpaDataFormatDefaults::kLinkProtRawIp);
        w.putScalar<uint32_t>(0x12, qmap_proto);
        w.putScalar<uint32_t>(0x13, qmap_proto);
        w.putScalar<uint32_t>(0x15, IpaDataFormatDefaults::kDlMaxDatagrams);
        w.putScalar<uint32_t>(0x16, IpaDataFormatDefaults::kDlMaxSize);
        QmiDataEpId ep{IpaDataFormatDefaults::kEpTypeEmbedded, IpaDataFormatDefaults::kIfaceId};
        w.putScalar<QmiDataEpId>(0x17, ep);

        auto resp = wda_client_->sendSync(kWdaSetDataFormat, w.bytes(), 5000);
        if (!resp.ok()) return std::nullopt;

        uint32_t ul = resp.msg.getScalar<uint32_t>(0x12).value_or(qmap_proto);
        uint32_t dl = resp.msg.getScalar<uint32_t>(0x13).value_or(qmap_proto);
        if (ul == static_cast<uint32_t>(QmapMode::kQmapV4) &&
            dl == static_cast<uint32_t>(QmapMode::kQmapV4)) {
            return QmapMode::kQmapV4;
        }
        return QmapMode::kQmapV1;
    };

    auto mode = tryFormat(IpaDataFormatDefaults::kUlAggrProtQmapV4);
    if (!mode) {
        mode = tryFormat(static_cast<uint32_t>(QmapMode::kQmapV1));
    }
    if (!mode) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mu_);
    qmap_mode_ = *mode;
    wda_configured_ = true;
    return true;
}

RadioData::FamilyRuntime RadioData::startFamilySession(
        int32_t cid, uint8_t mux_id, uint8_t ip_family,
        const aidl_data::DataProfileInfo& profile) {
    FamilyRuntime rt{};
    if (!ctx_ || !ctx_->qmiHub()) {
        rt.fail_cause = aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
        return rt;
    }

    auto client = ctx_->qmiHub()->openClient(qmi::ServiceId::kWds);
    if (!client) {
        rt.fail_cause = aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
        return rt;
    }

    client->setIndicationCallback([this, cid, ip_family](const qmi::Message& ind) {
        handleWdsPktStatusInd(cid, ip_family, ind);
    });

    // 1. Bind WDS client to IPA embedded endpoint + QMAP mux_id.
    {
        qmi::TlvWriter w;
        QmiDataEpId ep{IpaDataFormatDefaults::kEpTypeEmbedded, IpaDataFormatDefaults::kIfaceId};
        w.putScalar<QmiDataEpId>(0x10, ep);
        w.putScalar<uint8_t>(0x11, mux_id);
        auto resp = client->sendSync(kWdsBindMuxDataPort, w.bytes(), 5000);
        if (!resp.ok()) {
            ctx_->qmiHub()->closeClient(client);
            rt.fail_cause = mapWdsFailCause(resp);
            return rt;
        }
    }

    // 2. Select IPv4 or IPv6 family on this WDS client.
    {
        qmi::TlvWriter w;
        w.putScalar<uint8_t>(0x01, ip_family);
        auto resp = client->sendSync(kWdsSetClientIpFamilyPref, w.bytes(), 5000);
        if (!resp.ok()) {
            ctx_->qmiHub()->closeClient(client);
            rt.fail_cause = mapWdsFailCause(resp);
            return rt;
        }
    }

    // 3. Start network interface (PDN activation).
    uint32_t pkt_handle = 0;
    {
        qmi::TlvWriter w;
        if (!profile.apn.empty()) {
            w.putString(0x14, profile.apn);
        }
        uint8_t auth = mapAuthPref(profile.authType);
        if (auth != 0) {
            w.putScalar<uint8_t>(0x16, auth);
            if (!profile.user.empty()) w.putString(0x17, profile.user);
            if (!profile.password.empty()) w.putString(0x18, profile.password);
        }
        w.putScalar<uint8_t>(0x19, ip_family);

        auto resp = client->sendSync(kWdsStartNetworkInterface, w.bytes(), 30000);
        if (!resp.ok()) {
            ctx_->qmiHub()->closeClient(client);
            rt.fail_cause = mapWdsFailCause(resp);
            return rt;
        }
        auto h = resp.msg.getScalar<uint32_t>(0x01);
        if (!h) {
            ctx_->qmiHub()->closeClient(client);
            rt.fail_cause = aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
            return rt;
        }
        pkt_handle = *h;
    }

    // 4. Query runtime IP / subnet / gateway / DNS / MTU settings.
    {
        qmi::TlvWriter w;
        w.putScalar<uint32_t>(0x10, kWdsRuntimeSettingsMask);
        auto resp = client->sendSync(kWdsGetRuntimeSettings, w.bytes(), 5000);
        if (resp.ok()) {
            if (ip_family == kIpFamilyV4) {
                if (auto ip = resp.msg.getScalar<uint32_t>(0x1E)) {
                    rt.ip_addr = ipv4FromQmiU32(*ip);
                }
                auto mask = resp.msg.getScalar<uint32_t>(0x21).value_or(0xFFFFFFFFU);
                rt.prefix_len = prefixLenFromIpv4Mask(mask);
                if (auto gw = resp.msg.getScalar<uint32_t>(0x20)) {
                    rt.gateway = ipv4FromQmiU32(*gw);
                }
                if (auto d1 = resp.msg.getScalar<uint32_t>(0x15); d1 && *d1 != 0) {
                    rt.dnses.push_back(ipv4FromQmiU32(*d1));
                }
                if (auto d2 = resp.msg.getScalar<uint32_t>(0x16); d2 && *d2 != 0) {
                    rt.dnses.push_back(ipv4FromQmiU32(*d2));
                }
            } else {
                if (auto v6 = resp.msg.getScalar<QmiWdsIpv6Addr>(0x25)) {
                    rt.ip_addr = ipv6FromBytes(v6->addr);
                    rt.prefix_len = v6->prefix_len ? v6->prefix_len : 64;
                }
                if (auto gw6 = resp.msg.getScalar<QmiWdsIpv6Addr>(0x26)) {
                    rt.gateway = ipv6FromBytes(gw6->addr);
                }
                if (auto d1 = resp.msg.findTlv(0x27); d1 && d1->size() == 16) {
                    rt.dnses.push_back(ipv6FromBytes(d1->data()));
                }
                if (auto d2 = resp.msg.findTlv(0x28); d2 && d2->size() == 16) {
                    rt.dnses.push_back(ipv6FromBytes(d2->data()));
                }
            }
            if (auto m = resp.msg.getScalar<uint32_t>(0x29)) {
                rt.mtu = *m;
            }
        }
    }

    if (rt.ip_addr.empty()) {
        stopWdsClient(client, pkt_handle);
        rt.fail_cause = aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
        return rt;
    }

    rt.connected = true;
    rt.pkt_handle = pkt_handle;
    rt.wds_client = std::move(client);
    return rt;
}

void RadioData::stopWdsClient(std::shared_ptr<qmi::QmiClient> client, uint32_t handle) {
    if (!client) return;
    client->setIndicationCallback(nullptr);
    if (handle != 0 && client->isAvailable()) {
        qmi::TlvWriter w;
        w.putScalar<uint32_t>(0x01, handle);
        (void)client->sendSync(kWdsStopNetworkInterface, w.bytes(), 3000);
    }
    if (ctx_ && ctx_->qmiHub()) {
        ctx_->qmiHub()->closeClient(client);
    }
}

void RadioData::handleWdsPktStatusInd(int32_t cid, uint8_t /*ip_family*/,
                                      const qmi::Message& ind) {
    if (shutting_down_.load() || ind.msg_id != kWdsPktSrvcStatusInd) return;
    auto tlv = ind.findTlv(0x01);
    if (!tlv || tlv->size() < 2) return;
    uint8_t conn_status = (*tlv)[0];
    if (conn_status == kWdsPktStatusDisconnected) {
        std::thread([this, cid]() {
            if (!shutting_down_.load()) {
                teardownPdn(cid, /*notify_framework=*/true);
            }
        }).detach();
    }
}

void RadioData::teardownPdn(int32_t cid, bool notify_framework) {
    if (cid < 0 || static_cast<uint32_t>(cid) >= IpaDataFormatDefaults::kMaxPdns) return;

    std::shared_ptr<qmi::QmiClient> c4;
    std::shared_ptr<qmi::QmiClient> c6;
    uint32_t h4 = 0;
    uint32_t h6 = 0;
    bool was_in_use = false;

    {
        std::lock_guard<std::mutex> lock(mu_);
        auto& s = sessions_[static_cast<size_t>(cid)];
        was_in_use = s.in_use;
        c4 = std::move(s.wds_v4);
        c6 = std::move(s.wds_v6);
        h4 = s.handle_v4;
        h6 = s.handle_v6;
        s = PdnSession{};
    }

    stopWdsClient(std::move(c4), h4);
    stopWdsClient(std::move(c6), h6);
    (void)rmnet_.destroyMuxInterface(cid);

    if (was_in_use && notify_framework) {
        emitDataCallListChanged();
    }
}

void RadioData::teardownAllPdns(bool notify_framework) {
    bool any = false;
    for (int32_t cid = 0; cid < static_cast<int32_t>(IpaDataFormatDefaults::kMaxPdns); ++cid) {
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            active = sessions_[static_cast<size_t>(cid)].in_use;
        }
        if (active) {
            any = true;
            teardownPdn(cid, /*notify_framework=*/false);
        }
    }
    rmnet_.destroyAll();
    if (any && notify_framework) {
        emitDataCallListChanged();
    }
}

std::vector<aidl_data::SetupDataCallResult> RadioData::snapshotCallsLocked() const {
    std::vector<aidl_data::SetupDataCallResult> out;
    for (const auto& s : sessions_) {
        if (s.in_use) out.push_back(s.result);
    }
    return out;
}

void RadioData::emitDataCallListChanged() {
    auto ind = getIndication();
    if (!ind) return;
    std::vector<aidl_data::SetupDataCallResult> list;
    {
        std::lock_guard<std::mutex> lock(mu_);
        list = snapshotCallsLocked();
    }
    ind->dataCallListChanged(RadioIndicationType::UNSOLICITED, list);
}

::ndk::ScopedAStatus RadioData::setupDataCall(
        int32_t serial, aidl_radio::AccessNetwork /*accessNetwork*/,
        const aidl_data::DataProfileInfo& dataProfileInfo, bool /*roamingAllowed*/,
        aidl_data::DataRequestReason /*reason*/,
        const std::vector<aidl_data::LinkAddress>& /*addresses*/,
        const std::vector<std::string>& /*dnses*/, int32_t pduSessionId,
        const std::optional<aidl_data::SliceInfo>& /*sliceInfo*/, bool /*matchAllRuleAllowed*/) {
    std::thread([this, serial, profile = dataProfileInfo, pduSessionId]() {
        auto rsp = getResponse();
        if (!rsp) return;

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!data_allowed_) {
                rsp->setupDataCallResponse(
                        makeResponseInfo(serial),
                        makeFailedCallResult(aidl_data::DataCallFailCause::ERROR_UNSPECIFIED));
                return;
            }
        }

        if (!ensureWdaDataFormat()) {
            rsp->setupDataCallResponse(
                    makeResponseInfo(serial),
                    makeFailedCallResult(aidl_data::DataCallFailCause::ERROR_UNSPECIFIED, 5000));
            return;
        }

        int32_t cid = -1;
        QmapMode mode = QmapMode::kQmapV4;
        {
            std::lock_guard<std::mutex> lock(mu_);
            mode = qmap_mode_;
            for (int32_t i = 0; i < static_cast<int32_t>(IpaDataFormatDefaults::kMaxPdns); ++i) {
                if (!sessions_[static_cast<size_t>(i)].in_use) {
                    cid = i;
                    sessions_[static_cast<size_t>(i)].in_use = true;
                    sessions_[static_cast<size_t>(i)].cid = i;
                    sessions_[static_cast<size_t>(i)].mux_id = static_cast<uint8_t>(i + 1);
                    break;
                }
            }
        }

        if (cid < 0) {
            rsp->setupDataCallResponse(
                    makeResponseInfo(serial),
                    makeFailedCallResult(
                            aidl_data::DataCallFailCause::MAX_ACTIVE_PDP_CONTEXT_REACHED));
            return;
        }

        const uint8_t mux_id = static_cast<uint8_t>(cid + 1);
        const uint32_t req_mtu =
                profile.mtuV4 > 0 ? static_cast<uint32_t>(profile.mtuV4)
                                  : IpaDataFormatDefaults::kDefaultMtu;
        std::string ifname;
        if (!rmnet_.ensureMuxInterface(cid, mux_id, mode, req_mtu, &ifname)) {
            teardownPdn(cid, false);
            rsp->setupDataCallResponse(
                    makeResponseInfo(serial),
                    makeFailedCallResult(aidl_data::DataCallFailCause::ERROR_UNSPECIFIED));
            return;
        }

        const bool want_v4 = (profile.protocol == aidl_data::PdpProtocolType::IP ||
                              profile.protocol == aidl_data::PdpProtocolType::IPV4V6 ||
                              profile.protocol == aidl_data::PdpProtocolType::UNKNOWN);
        const bool want_v6 = (profile.protocol == aidl_data::PdpProtocolType::IPV6 ||
                              profile.protocol == aidl_data::PdpProtocolType::IPV4V6);

        FamilyRuntime rt4{};
        FamilyRuntime rt6{};
        if (want_v4) {
            rt4 = startFamilySession(cid, mux_id, kIpFamilyV4, profile);
        }
        if (want_v6) {
            rt6 = startFamilySession(cid, mux_id, kIpFamilyV6, profile);
        }

        if (!rt4.connected && !rt6.connected) {
            teardownPdn(cid, false);
            auto cause = want_v4 ? rt4.fail_cause : rt6.fail_cause;
            if (cause == aidl_data::DataCallFailCause::NONE) {
                cause = aidl_data::DataCallFailCause::ERROR_UNSPECIFIED;
            }
            rsp->setupDataCallResponse(makeResponseInfo(serial), makeFailedCallResult(cause));
            return;
        }

        // Assign IPv4/IPv6 addresses + negotiated MTU directly on rmnet_data<cid>
        // before returning SetupDataCallResult (required by Android 17 ConnectivityService).
        uint32_t eff_mtu_v4 = rt4.mtu ? rt4.mtu : req_mtu;
        uint32_t eff_mtu_v6 = rt6.mtu ? rt6.mtu : req_mtu;
        uint32_t link_mtu = std::max(rt4.connected ? eff_mtu_v4 : 0U,
                                     rt6.connected ? eff_mtu_v6 : 0U);
        if (link_mtu > 0) {
            (void)rmnet_.setMtu(ifname, link_mtu);
        }
        bool ip_ok = true;
        if (rt4.connected) {
            ip_ok = rmnet_.setIpv4Address(ifname, rt4.ip_addr, rt4.prefix_len) && ip_ok;
        }
        if (rt6.connected) {
            ip_ok = rmnet_.setIpv6Address(ifname, rt6.ip_addr, rt6.prefix_len) && ip_ok;
        }
        ip_ok = rmnet_.setLinkUp(ifname, true) && ip_ok;
        if (!ip_ok) {
            stopWdsClient(std::move(rt4.wds_client), rt4.pkt_handle);
            stopWdsClient(std::move(rt6.wds_client), rt6.pkt_handle);
            teardownPdn(cid, false);
            rsp->setupDataCallResponse(
                    makeResponseInfo(serial),
                    makeFailedCallResult(aidl_data::DataCallFailCause::ERROR_UNSPECIFIED));
            return;
        }

        aidl_data::SetupDataCallResult result{};
        result.cause = aidl_data::DataCallFailCause::NONE;
        result.suggestedRetryTime = aidl_radio::RadioConst::VALUE_UNAVAILABLE_LONG;
        result.cid = cid;
        result.active = aidl_data::SetupDataCallResult::DATA_CONNECTION_STATUS_ACTIVE;
        if (rt4.connected && rt6.connected) {
            result.type = aidl_data::PdpProtocolType::IPV4V6;
        } else if (rt6.connected) {
            result.type = aidl_data::PdpProtocolType::IPV6;
        } else {
            result.type = aidl_data::PdpProtocolType::IP;
        }
        result.ifname = ifname;
        result.mtuV4 = rt4.connected ? static_cast<int32_t>(eff_mtu_v4) : 0;
        result.mtuV6 = rt6.connected ? static_cast<int32_t>(eff_mtu_v6) : 0;
        result.handoverFailureMode =
                aidl_data::SetupDataCallResult::HANDOVER_FAILURE_MODE_LEGACY;
        result.pduSessionId = pduSessionId;

        if (rt4.connected) {
            aidl_data::LinkAddress la{};
            la.address = rt4.ip_addr + "/" + std::to_string(rt4.prefix_len);
            la.addressProperties = aidl_data::LinkAddress::ADDRESS_PROPERTY_NONE;
            la.deprecationTime = aidl_radio::RadioConst::VALUE_UNAVAILABLE_LONG;
            la.expirationTime = aidl_radio::RadioConst::VALUE_UNAVAILABLE_LONG;
            result.addresses.push_back(std::move(la));
            if (!rt4.gateway.empty()) result.gateways.push_back(rt4.gateway);
            for (const auto& d : rt4.dnses) result.dnses.push_back(d);
        }
        if (rt6.connected) {
            aidl_data::LinkAddress la{};
            la.address = rt6.ip_addr + "/" + std::to_string(rt6.prefix_len);
            la.addressProperties = aidl_data::LinkAddress::ADDRESS_PROPERTY_NONE;
            la.deprecationTime = aidl_radio::RadioConst::VALUE_UNAVAILABLE_LONG;
            la.expirationTime = aidl_radio::RadioConst::VALUE_UNAVAILABLE_LONG;
            result.addresses.push_back(std::move(la));
            if (!rt6.gateway.empty()) result.gateways.push_back(rt6.gateway);
            for (const auto& d : rt6.dnses) result.dnses.push_back(d);
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            auto& s = sessions_[static_cast<size_t>(cid)];
            s.ifname = ifname;
            s.wds_v4 = std::move(rt4.wds_client);
            s.wds_v6 = std::move(rt6.wds_client);
            s.handle_v4 = rt4.pkt_handle;
            s.handle_v6 = rt6.pkt_handle;
            s.result = result;
        }

        rsp->setupDataCallResponse(makeResponseInfo(serial), result);
        emitDataCallListChanged();
    }).detach();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::deactivateDataCall(int32_t serial, int32_t cid,
                                                   aidl_data::DataRequestReason /*reason*/) {
    std::thread([this, serial, cid]() {
        teardownPdn(cid, /*notify_framework=*/true);
        if (auto rsp = getResponse()) {
            rsp->deactivateDataCallResponse(makeResponseInfo(serial));
        }
    }).detach();
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::getDataCallList(int32_t serial) {
    if (auto rsp = getResponse()) {
        std::vector<aidl_data::SetupDataCallResult> list;
        {
            std::lock_guard<std::mutex> lock(mu_);
            list = snapshotCallsLocked();
        }
        rsp->getDataCallListResponse(makeResponseInfo(serial), list);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setDataAllowed(int32_t serial, bool allow) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        data_allowed_ = allow;
    }
    if (!allow) {
        std::thread([this]() {
            if (!shutting_down_.load()) teardownAllPdns(/*notify_framework=*/true);
        }).detach();
    }
    if (auto rsp = getResponse()) {
        rsp->setDataAllowedResponse(makeResponseInfo(serial));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setDataProfile(
        int32_t serial, const std::vector<aidl_data::DataProfileInfo>& profiles) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        data_profiles_ = profiles;
    }
    if (auto rsp = getResponse()) {
        rsp->setDataProfileResponse(makeResponseInfo(serial));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setInitialAttachApn(
        int32_t serial, const std::optional<aidl_data::DataProfileInfo>& dpInfo) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        initial_attach_apn_ = dpInfo;
    }
    if (auto rsp = getResponse()) {
        rsp->setInitialAttachApnResponse(makeResponseInfo(serial));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setDataThrottling(
        int32_t serial, aidl_data::DataThrottlingAction /*action*/, int64_t /*durationMs*/) {
    if (auto rsp = getResponse()) {
        rsp->setDataThrottlingResponse(makeResponseInfo(serial));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::getSlicingConfig(int32_t serial) {
    if (auto rsp = getResponse()) {
        rsp->getSlicingConfigResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::allocatePduSessionId(int32_t serial) {
    if (auto rsp = getResponse()) {
        rsp->allocatePduSessionIdResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), 0);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::releasePduSessionId(int32_t serial, int32_t /*id*/) {
    if (auto rsp = getResponse()) {
        rsp->releasePduSessionIdResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::startHandover(int32_t serial, int32_t /*callId*/) {
    if (auto rsp = getResponse()) {
        rsp->startHandoverResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::cancelHandover(int32_t serial, int32_t /*callId*/) {
    if (auto rsp = getResponse()) {
        rsp->cancelHandoverResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::startKeepalive(int32_t serial,
                                               const aidl_data::KeepaliveRequest& /*keepalive*/) {
    if (auto rsp = getResponse()) {
        rsp->startKeepaliveResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::stopKeepalive(int32_t serial, int32_t /*sessionHandle*/) {
    if (auto rsp = getResponse()) {
        rsp->stopKeepaliveResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::responseAcknowledgement() {
    return ::ndk::ScopedAStatus::ok();
}

std::shared_ptr<ndk::ICInterface> createRadioData(std::shared_ptr<RadioSlotContext> ctx) {
    return ndk::SharedRefBase::make<RadioData>(std::move(ctx));
}

}  // namespace t545::radio
