// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Data-plane rmnet/QMAP RTNETLINK controller
// Coordinates with QMI WDA_SET_DATA_FORMAT + WDS_BIND_MUX_DATA_PORT on SDM670 IPA v3.5.1.
#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>

namespace t545::radio {

// Negotiated QMAP mode between QMI WDA_SET_DATA_FORMAT and IPA v3.5.1 (rmnet_ipa0).
// Note: mainline 6.19 ipa_data-v3.5.1.c enables .qmap = true and .checksum = true
// unconditionally on AP_MODEM_TX (UL csum header) and AP_MODEM_RX (DL csum trailer),
// matching Qualcomm Warlock netmgr_config.xml (ul/dl_data_aggregation_protocol = 8).
enum class QmapMode : uint8_t {
    kQmapV1 = 5,  // RMNET_FLAGS_INGRESS_DEAGGREGATION | RMNET_FLAGS_INGRESS_MAP_COMMANDS
    kQmapV4 = 8,  // + RMNET_FLAGS_INGRESS_MAP_CKSUMV4 | RMNET_FLAGS_EGRESS_MAP_CKSUMV4
};

// Verified SDM670 (Warlock) IPA v3.5.1 embedded endpoint & QMAPv4 parameters.
// Sources: mainline drivers/net/ipa/data/ipa_data-v3.5.1.c + stock netmgr_config.xml.
struct IpaDataFormatDefaults {
    static constexpr uint32_t kEpTypeEmbedded = 5;   // DATA_EP_TYPE_EMBEDDED
    static constexpr uint32_t kIfaceId = 1;
    static constexpr uint32_t kQosFormatDisabled = 0;
    static constexpr uint32_t kLinkProtRawIp = 2;    // WDA_LINK_LAYER_RAW_IP
    static constexpr uint32_t kUlAggrProtQmapV4 = 8; // WDA_UL_DATA_AGG_QMAPV4
    static constexpr uint32_t kDlAggrProtQmapV4 = 8; // WDA_DL_DATA_AGG_QMAPV4
    static constexpr uint32_t kDlMaxDatagrams = 10;
    static constexpr uint32_t kDlMaxSize = 8192;     // matches ipa_data-v3.5.1.c rx.buffer_size
    static constexpr uint32_t kDefaultMtu = 1500;    // IPA_MTU = ETH_DATA_LEN
    static constexpr const char* kPhysNetDev = "rmnet_ipa0";
    static constexpr uint32_t kMaxPdns = 4;          // rmnet_data0..rmnet_data3 (mux_id 1..4)
};

class RmnetCtrl {
  public:
    explicit RmnetCtrl(std::string phys_dev = IpaDataFormatDefaults::kPhysNetDev);
    ~RmnetCtrl() = default;

    RmnetCtrl(const RmnetCtrl&) = delete;
    RmnetCtrl& operator=(const RmnetCtrl&) = delete;

    // Checks whether the physical IPA master interface (rmnet_ipa0) exists in the kernel.
    bool isPhysReady() const;

    // Brings rmnet_ipa0 IFF_UP with the requested MTU (default 1500 = IPA_MTU).
    bool bringUpPhys(uint32_t mtu = IpaDataFormatDefaults::kDefaultMtu);

    // Creates (if absent) rmnet_data<cid> over rmnet_ipa0 with IFLA_RMNET_MUX_ID = mux_id
    // (1..254) and IFLA_RMNET_FLAGS matching `mode`, sets MTU, and brings it IFF_UP.
    // Idempotent if rmnet_data<cid> is already tracked with the same (mux_id, mode).
    bool ensureMuxInterface(int32_t cid, uint8_t mux_id, QmapMode mode,
                            uint32_t mtu, std::string* out_ifname);

    // Assigns an IPv4 address/prefix to `ifname` via RTNETLINK RTM_NEWADDR (AF_INET).
    // Required before returning SetupDataCallResult: Android 17 ConnectivityService adds
    // routes and DNS via netd, but expects the Radio HAL to have configured the link IP.
    bool setIpv4Address(const std::string& ifname, const std::string& addr,
                        uint8_t prefix_len);

    // Assigns an IPv6 address/prefix to `ifname` via RTNETLINK RTM_NEWADDR (AF_INET6,
    // IFA_F_NODAD | IFA_F_PERMANENT for raw-IP point-to-point cellular links).
    bool setIpv6Address(const std::string& ifname, const std::string& addr,
                        uint8_t prefix_len);

    // Removes all non-link-local IPv4/IPv6 addresses from `ifname` via RTM_DELADDR.
    bool flushAddresses(const std::string& ifname);

    // Sets MTU and/or administrative UP/DOWN state on an existing interface.
    bool setMtu(const std::string& ifname, uint32_t mtu);
    bool setLinkUp(const std::string& ifname, bool up);

    // Flushes addresses, brings rmnet_data<cid> IFF_DOWN, and deletes the rmnet link.
    bool destroyMuxInterface(int32_t cid);

    // Destroys all rmnet_data0..(kMaxPdns-1) links (called on SSR or RadioState::OFF).
    void destroyAll();

    // Returns the last human-readable error string (thread-safe copy).
    std::string lastError() const;

    // Helper: returns canonical interface name "rmnet_data<cid>".
    static std::string muxIfName(int32_t cid);

    // Helper: returns IFLA_RMNET_FLAGS value for a given QmapMode.
    static uint32_t rmnetFlagsForMode(QmapMode mode);

  private:
    struct TrackedMux {
        bool active = false;
        uint8_t mux_id = 0;
        QmapMode mode = QmapMode::kQmapV4;
    };

    bool sendRtnlRequest(void* msg, size_t len, bool ignore_eexist = false);
    bool createRmnetLinkLocked(const std::string& ifname, unsigned int phys_ifindex,
                               uint8_t mux_id, QmapMode mode);
    bool deleteLinkByNameLocked(const std::string& ifname);
    bool setLinkStateLocked(unsigned int ifindex, bool set_flags, bool up,
                            bool set_mtu, uint32_t mtu);
    bool setAddrLocked(const std::string& ifname, int family,
                       const void* addr_bytes, size_t addr_len,
                       uint8_t prefix_len, uint32_t ifa_flags);
    bool flushAddressesLocked(const std::string& ifname);
    void setErrorLocked(const std::string& msg);

    std::string phys_dev_;
    mutable std::mutex mu_;
    uint32_t nl_seq_ = 1;
    std::array<TrackedMux, IpaDataFormatDefaults::kMaxPdns> tracked_{};
    std::string last_error_;
};

}  // namespace t545::radio
