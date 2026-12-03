// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Module B: AIDL V4 IRadioMessaging over QMI WMS (Service 5).

#include "RadioMessaging.h"

// AOSP radio.messaging V4 AIDL tags SendSmsResult fields and legacy CDMA callbacks
// with @deprecated; silence only -Wdeprecated-declarations in this translation unit
// so the required V4 interface methods compile cleanly under -Wall -Wextra -Werror.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#include <cstring>
#include <optional>

namespace t545::radio {

namespace aidl_msg = ::aidl::android::hardware::radio::messaging;

namespace {

// QMI WMS (Service 5) message IDs
constexpr uint16_t kWmsSetEventReport = 0x0001;
constexpr uint16_t kWmsEventReportInd = 0x0001;
constexpr uint16_t kWmsRawSend = 0x0020;
constexpr uint16_t kWmsSendAck = 0x002E;
constexpr uint16_t kWmsGetSmscAddress = 0x0034;
constexpr uint16_t kWmsSetSmscAddress = 0x0035;

constexpr uint8_t kWmsFormatGwPp = 0x06;
constexpr uint8_t kWmsProtocolWcdma = 0x02;
constexpr uint8_t kWmsAckRequired = 0x00;
constexpr size_t kMaxPendingAcks = 32;

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::optional<std::vector<uint8_t>> hexToBytes(const std::string& hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hexNibble(hex[i]);
        int lo = hexNibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

// Inspects 3GPP TS 23.040 SMSC+TPDU buffer to determine if TP-MTI == 0x02 (SMS-STATUS-REPORT).
bool isStatusReportPdu(const uint8_t* data, size_t len) {
    if (len < 2) return false;
    size_t smsc_len = data[0];
    size_t tp_off = 1 + smsc_len;
    if (tp_off >= len) return false;
    return (data[tp_off] & 0x03U) == 0x02U;
}

}  // namespace

RadioMessaging::RadioMessaging(std::shared_ptr<RadioSlotContext> ctx) : ctx_(std::move(ctx)) {
    if (ctx_ && ctx_->qmiHub()) {
        wms_client_ = ctx_->qmiHub()->openClient(qmi::ServiceId::kWms);
        if (wms_client_) {
            wms_client_->setIndicationCallback(
                    [this](const qmi::Message& ind) { handleWmsIndication(ind); });
            wms_client_->setServiceStateCallback([this](bool available) {
                if (available && !shutting_down_.load()) {
                    registerEventReport();
                } else {
                    std::lock_guard<std::mutex> lock(ack_mu_);
                    pending_ack_txns_.clear();
                }
            });
            if (wms_client_->isAvailable()) {
                registerEventReport();
            }
        }
    }
}

RadioMessaging::~RadioMessaging() {
    shutting_down_.store(true);
    if (wms_client_) {
        wms_client_->setIndicationCallback(nullptr);
        wms_client_->setServiceStateCallback(nullptr);
        if (ctx_ && ctx_->qmiHub()) {
            ctx_->qmiHub()->closeClient(wms_client_);
        }
    }
}

std::shared_ptr<aidl_msg::IRadioMessagingResponse> RadioMessaging::getResponse() const {
    std::lock_guard<std::mutex> lock(cb_mu_);
    return response_;
}

std::shared_ptr<aidl_msg::IRadioMessagingIndication> RadioMessaging::getIndication() const {
    std::lock_guard<std::mutex> lock(cb_mu_);
    return indication_;
}

::ndk::ScopedAStatus RadioMessaging::setResponseFunctions(
        const std::shared_ptr<aidl_msg::IRadioMessagingResponse>& radioMessagingResponse,
        const std::shared_ptr<aidl_msg::IRadioMessagingIndication>& radioMessagingIndication) {
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        response_ = radioMessagingResponse;
        indication_ = radioMessagingIndication;
    }
    return ::ndk::ScopedAStatus::ok();
}

void RadioMessaging::registerEventReport() {
    if (!wms_client_ || !wms_client_->isAvailable()) return;
    // Gate 1 verified WMS_GET_ROUTES already delivers classes 0,1,3,4,5 as TRANSFER_ONLY
    // with transfer_status_report=1; only enable new_mt_message_indicator here.
    qmi::TlvWriter w;
    w.putScalar<uint8_t>(0x10, 1);  // new_mt_message_indicator = true
    wms_client_->sendAsync(kWmsSetEventReport, w.bytes(), 5000, [](qmi::Response) {});
}

void RadioMessaging::handleWmsIndication(const qmi::Message& ind) {
    if (shutting_down_.load() || ind.msg_id != kWmsEventReportInd) return;
    auto cb = getIndication();
    if (!cb) return;

    // TLV 0x11: transfer_route_mt_message
    //   uint8_t  ack_indicator (0 = send ACK, 1 = do not send ACK)
    //   uint32_t transaction_id (LE)
    //   uint8_t  format (0x06 = GW_PP)
    //   uint16_t length (LE)
    //   uint8_t  data[length]
    if (auto tlv = ind.findTlv(0x11); tlv && tlv->size() >= 8) {
        const uint8_t* p = tlv->data();
        uint8_t ack_ind = p[0];
        uint32_t txn_id = 0;
        std::memcpy(&txn_id, p + 1, 4);
        uint8_t format = p[5];
        uint16_t pdu_len = 0;
        std::memcpy(&pdu_len, p + 6, 2);

        if (format == kWmsFormatGwPp && 8U + pdu_len <= tlv->size()) {
            if (ack_ind == kWmsAckRequired) {
                std::lock_guard<std::mutex> lock(ack_mu_);
                if (pending_ack_txns_.size() >= kMaxPendingAcks) {
                    pending_ack_txns_.pop_front();
                }
                pending_ack_txns_.push_back(txn_id);
            }
            const uint8_t* pdu = p + 8;
            std::vector<uint8_t> bytes(pdu, pdu + pdu_len);
            if (isStatusReportPdu(pdu, pdu_len)) {
                cb->newSmsStatusReport(RadioIndicationType::UNSOLICITED, bytes);
            } else {
                cb->newSms(RadioIndicationType::UNSOLICITED, bytes);
            }
        }
        return;
    }

    // TLV 0x10: mt_message stored on SIM/NV { uint8_t storage_type, uint32_t storage_index }
    if (auto tlv = ind.findTlv(0x10); tlv && tlv->size() >= 5) {
        uint32_t storage_index = 0;
        std::memcpy(&storage_index, tlv->data() + 1, 4);
        cb->newSmsOnSim(RadioIndicationType::UNSOLICITED, static_cast<int32_t>(storage_index));
    }
}

void RadioMessaging::sendGsmSmsInternal(int32_t serial, const aidl_msg::GsmSmsMessage& message,
                                        bool expect_more) {
    auto reply = [this, serial, expect_more](RadioError err, const aidl_msg::SendSmsResult& res) {
        auto rsp = getResponse();
        if (!rsp) return;
        if (expect_more) {
            rsp->sendSmsExpectMoreResponse(makeResponseInfo(serial, err), res);
        } else {
            rsp->sendSmsResponse(makeResponseInfo(serial, err), res);
        }
    };

    if (!wms_client_ || !wms_client_->isAvailable()) {
        reply(RadioError::RADIO_NOT_AVAILABLE, {-1, "", -1});
        return;
    }

    auto tpdu = hexToBytes(message.pdu);
    if (!tpdu || tpdu->empty()) {
        reply(RadioError::INVALID_ARGUMENTS, {-1, "", -1});
        return;
    }

    std::vector<uint8_t> raw;
    if (message.smscPdu.empty()) {
        raw.push_back(0x00);  // Use SIM default SMSC
    } else {
        auto smsc = hexToBytes(message.smscPdu);
        if (!smsc) {
            reply(RadioError::INVALID_ARGUMENTS, {-1, "", -1});
            return;
        }
        raw.insert(raw.end(), smsc->begin(), smsc->end());
    }
    raw.insert(raw.end(), tpdu->begin(), tpdu->end());

    if (raw.size() > 0xFFFFU) {
        reply(RadioError::INVALID_ARGUMENTS, {-1, "", -1});
        return;
    }

    // TLV 0x01: raw_message_data { uint8_t format, uint16_t len (LE), uint8_t data[len] }
    std::vector<uint8_t> payload;
    payload.reserve(3 + raw.size());
    payload.push_back(kWmsFormatGwPp);
    uint16_t raw_len = static_cast<uint16_t>(raw.size());
    payload.push_back(static_cast<uint8_t>(raw_len & 0xFFU));
    payload.push_back(static_cast<uint8_t>((raw_len >> 8) & 0xFFU));
    payload.insert(payload.end(), raw.begin(), raw.end());

    qmi::TlvWriter w;
    w.putBytes(0x01, payload);

    wms_client_->sendAsync(
            kWmsRawSend, w.bytes(), 30000, [reply](qmi::Response resp) {
                aidl_msg::SendSmsResult res{};
                res.messageRef = -1;
                res.errorCode = -1;

                if (resp.ok()) {
                    res.messageRef =
                            static_cast<int32_t>(resp.msg.getScalar<uint16_t>(0x01).value_or(0));
                    reply(RadioError::NONE, res);
                    return;
                }

                if (auto tp = resp.msg.getScalar<uint8_t>(0x11)) {
                    res.errorCode = static_cast<int32_t>(*tp);
                } else if (auto rp = resp.msg.getScalar<uint16_t>(0x10)) {
                    res.errorCode = static_cast<int32_t>(*rp);
                }

                RadioError err = (resp.transport == qmi::TransportError::kTimeout ||
                                  resp.qmiError() == 14)
                                         ? RadioError::SMS_SEND_FAIL_RETRY
                                         : qmiToRadioError(resp);
                if (err == RadioError::NONE) err = RadioError::GENERIC_FAILURE;
                reply(err, res);
            });
}

::ndk::ScopedAStatus RadioMessaging::sendSms(int32_t serial,
                                             const aidl_msg::GsmSmsMessage& message) {
    sendGsmSmsInternal(serial, message, /*expect_more=*/false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::sendSmsExpectMore(int32_t serial,
                                                       const aidl_msg::GsmSmsMessage& message) {
    sendGsmSmsInternal(serial, message, /*expect_more=*/true);
    return ::ndk::ScopedAStatus::ok();
}

void RadioMessaging::acknowledgeGsmSmsInternal(int32_t serial, bool success, uint8_t tp_cause,
                                               bool with_pdu) {
    auto reply = [this, serial, with_pdu](RadioError err) {
        auto rsp = getResponse();
        if (!rsp) return;
        if (with_pdu) {
            rsp->acknowledgeIncomingGsmSmsWithPduResponse(makeResponseInfo(serial, err));
        } else {
            rsp->acknowledgeLastIncomingGsmSmsResponse(makeResponseInfo(serial, err));
        }
    };

    uint32_t txn_id = 0;
    {
        std::lock_guard<std::mutex> lock(ack_mu_);
        if (pending_ack_txns_.empty()) {
            reply(RadioError::NONE);
            return;
        }
        txn_id = pending_ack_txns_.front();
        pending_ack_txns_.pop_front();
    }

    if (!wms_client_ || !wms_client_->isAvailable()) {
        reply(RadioError::RADIO_NOT_AVAILABLE);
        return;
    }

    struct __attribute__((packed)) WmsAckInfo {
        uint32_t transaction_id;
        uint8_t message_protocol;
        uint8_t success;
    };

    qmi::TlvWriter w;
    WmsAckInfo ack{txn_id, kWmsProtocolWcdma, static_cast<uint8_t>(success ? 1 : 0)};
    w.putScalar<WmsAckInfo>(0x01, ack);

    if (!success) {
        struct __attribute__((packed)) Wms3gppFailure {
            uint8_t rp_cause;
            uint8_t tp_cause;
        };
        uint8_t rp = (tp_cause == 0xD3) ? 0x16 : 0x6F;  // MEMORY_CAPACITY_EXCEEDED or UNSPECIFIED
        Wms3gppFailure fail{rp, tp_cause};
        w.putScalar<Wms3gppFailure>(0x10, fail);
    }

    wms_client_->sendAsync(kWmsSendAck, w.bytes(), 5000, [reply](qmi::Response resp) {
        reply(resp.ok() ? RadioError::NONE : qmiToRadioError(resp));
    });
}

::ndk::ScopedAStatus RadioMessaging::acknowledgeLastIncomingGsmSms(
        int32_t serial, bool success, aidl_msg::SmsAcknowledgeFailCause cause) {
    acknowledgeGsmSmsInternal(serial, success, static_cast<uint8_t>(cause), /*with_pdu=*/false);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::acknowledgeIncomingGsmSmsWithPdu(
        int32_t serial, bool success, const std::string& /*ackPdu*/) {
    acknowledgeGsmSmsInternal(serial, success, 0xFF, /*with_pdu=*/true);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::getSmscAddress(int32_t serial) {
    if (!wms_client_ || !wms_client_->isAvailable()) {
        if (auto rsp = getResponse()) {
            rsp->getSmscAddressResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE),
                                        "");
        }
        return ::ndk::ScopedAStatus::ok();
    }

    wms_client_->sendAsync(kWmsGetSmscAddress, {}, 5000, [this, serial](qmi::Response resp) {
        auto rsp = getResponse();
        if (!rsp) return;
        if (!resp.ok()) {
            rsp->getSmscAddressResponse(makeResponseInfo(serial, qmiToRadioError(resp)), "");
            return;
        }
        std::string smsc;
        // TLV 0x01: { char type[3]; uint8_t digits_len; char digits[digits_len]; }
        if (auto tlv = resp.msg.findTlv(0x01); tlv && tlv->size() >= 4) {
            std::string type(reinterpret_cast<const char*>(tlv->data()), 3);
            uint8_t dlen = (*tlv)[3];
            if (4U + dlen <= tlv->size()) {
                std::string digits(reinterpret_cast<const char*>(tlv->data() + 4), dlen);
                if (type == "145" && !digits.empty() && digits[0] != '+') {
                    smsc = "+" + digits;
                } else {
                    smsc = digits;
                }
            }
        }
        rsp->getSmscAddressResponse(makeResponseInfo(serial), smsc);
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::setSmscAddress(int32_t serial, const std::string& smsc) {
    if (!wms_client_ || !wms_client_->isAvailable()) {
        if (auto rsp = getResponse()) {
            rsp->setSmscAddressResponse(makeResponseInfo(serial, RadioError::RADIO_NOT_AVAILABLE));
        }
        return ::ndk::ScopedAStatus::ok();
    }

    std::string digits = smsc;
    // Strip optional quotes used by Android SMSC UI strings (e.g. "\"+371...\",145").
    if (auto comma = digits.find(','); comma != std::string::npos) {
        digits = digits.substr(0, comma);
    }
    while (!digits.empty() && (digits.front() == '"' || digits.front() == ' ')) {
        digits.erase(digits.begin());
    }
    while (!digits.empty() && (digits.back() == '"' || digits.back() == ' ')) {
        digits.pop_back();
    }

    std::string type = "129";
    if (!digits.empty() && digits[0] == '+') {
        type = "145";
        digits.erase(digits.begin());
    }

    qmi::TlvWriter w;
    w.putString(0x01, digits);
    w.putString(0x10, type);
    wms_client_->sendAsync(kWmsSetSmscAddress, w.bytes(), 5000, [this, serial](qmi::Response resp) {
        if (auto rsp = getResponse()) {
            rsp->setSmscAddressResponse(
                    makeResponseInfo(serial, resp.ok() ? RadioError::NONE : qmiToRadioError(resp)));
        }
    });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::reportSmsMemoryStatus(int32_t serial, bool /*available*/) {
    if (auto rsp = getResponse()) {
        rsp->reportSmsMemoryStatusResponse(makeResponseInfo(serial));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::responseAcknowledgement() {
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::acknowledgeLastIncomingCdmaSms(
        int32_t serial, const aidl_msg::CdmaSmsAck& /*smsAck*/) {
    if (auto rsp = getResponse()) {
        rsp->acknowledgeLastIncomingCdmaSmsResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::deleteSmsOnRuim(int32_t serial, int32_t /*index*/) {
    if (auto rsp = getResponse()) {
        rsp->deleteSmsOnRuimResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::deleteSmsOnSim(int32_t serial, int32_t /*index*/) {
    if (auto rsp = getResponse()) {
        rsp->deleteSmsOnSimResponse(makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::getCdmaBroadcastConfig(int32_t serial) {
    if (auto rsp = getResponse()) {
        rsp->getCdmaBroadcastConfigResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::getGsmBroadcastConfig(int32_t serial) {
    if (auto rsp = getResponse()) {
        rsp->getGsmBroadcastConfigResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::sendCdmaSms(int32_t serial,
                                                 const aidl_msg::CdmaSmsMessage& /*sms*/) {
    if (auto rsp = getResponse()) {
        rsp->sendCdmaSmsResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {-1, "", -1});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::sendCdmaSmsExpectMore(
        int32_t serial, const aidl_msg::CdmaSmsMessage& /*sms*/) {
    if (auto rsp = getResponse()) {
        rsp->sendCdmaSmsExpectMoreResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {-1, "", -1});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::sendImsSms(int32_t serial,
                                                const aidl_msg::ImsSmsMessage& /*message*/) {
    if (auto rsp = getResponse()) {
        rsp->sendImsSmsResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), {-1, "", -1});
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::setCdmaBroadcastActivation(int32_t serial, bool /*activate*/) {
    if (auto rsp = getResponse()) {
        rsp->setCdmaBroadcastActivationResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::setCdmaBroadcastConfig(
        int32_t serial, const std::vector<aidl_msg::CdmaBroadcastSmsConfigInfo>& /*configInfo*/) {
    if (auto rsp = getResponse()) {
        rsp->setCdmaBroadcastConfigResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::setGsmBroadcastActivation(int32_t serial, bool /*activate*/) {
    if (auto rsp = getResponse()) {
        rsp->setGsmBroadcastActivationResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::setGsmBroadcastConfig(
        int32_t serial, const std::vector<aidl_msg::GsmBroadcastSmsConfigInfo>& /*configInfo*/) {
    if (auto rsp = getResponse()) {
        rsp->setGsmBroadcastConfigResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::writeSmsToRuim(
        int32_t serial, const aidl_msg::CdmaSmsWriteArgs& /*cdmaSms*/) {
    if (auto rsp = getResponse()) {
        rsp->writeSmsToRuimResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioMessaging::writeSmsToSim(
        int32_t serial, const aidl_msg::SmsWriteArgs& /*smsWriteArgs*/) {
    if (auto rsp = getResponse()) {
        rsp->writeSmsToSimResponse(
                makeResponseInfo(serial, RadioError::REQUEST_NOT_SUPPORTED), -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

std::shared_ptr<ndk::ICInterface> createRadioMessaging(std::shared_ptr<RadioSlotContext> ctx) {
    return ndk::SharedRefBase::make<RadioMessaging>(std::move(ctx));
}

}  // namespace t545::radio

#pragma clang diagnostic pop
