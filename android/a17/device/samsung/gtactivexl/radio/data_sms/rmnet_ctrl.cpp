// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Data-plane rmnet/QMAP RTNETLINK controller implementation.

#include <t545radio/rmnet_ctrl.h>

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

// Fallback UAPI definitions in case user-space kernel headers predate RMNET_FLAGS_V5.
#ifndef RMNET_FLAGS_INGRESS_DEAGGREGATION
#define RMNET_FLAGS_INGRESS_DEAGGREGATION (1U << 0)
#define RMNET_FLAGS_INGRESS_MAP_COMMANDS  (1U << 1)
#define RMNET_FLAGS_INGRESS_MAP_CKSUMV4   (1U << 2)
#define RMNET_FLAGS_EGRESS_MAP_CKSUMV4    (1U << 3)
#define RMNET_FLAGS_INGRESS_MAP_CKSUMV5   (1U << 4)
#define RMNET_FLAGS_EGRESS_MAP_CKSUMV5    (1U << 5)
#define IFLA_RMNET_MUX_ID                 1
#define IFLA_RMNET_FLAGS                  2
struct ifla_rmnet_flags {
    uint32_t flags;
    uint32_t mask;
};
#endif

#ifndef RMNET_FLAGS_INGRESS_MAP_CKSUMV5
#define RMNET_FLAGS_INGRESS_MAP_CKSUMV5   (1U << 4)
#define RMNET_FLAGS_EGRESS_MAP_CKSUMV5    (1U << 5)
#endif

#ifndef IFA_F_NODAD
#define IFA_F_NODAD 0x02
#endif

namespace t545::radio {

namespace {

constexpr uint32_t kAllRmnetFlagsMask =
    RMNET_FLAGS_INGRESS_DEAGGREGATION |
    RMNET_FLAGS_INGRESS_MAP_COMMANDS |
    RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
    RMNET_FLAGS_EGRESS_MAP_CKSUMV4 |
    RMNET_FLAGS_INGRESS_MAP_CKSUMV5 |
    RMNET_FLAGS_EGRESS_MAP_CKSUMV5;

constexpr size_t kNlBufCap = 4096;

struct UniqueFd {
    int fd = -1;
    explicit UniqueFd(int f) : fd(f) {}
    ~UniqueFd() {
        if (fd >= 0) ::close(fd);
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
};

int openRtnlSocket() {
    int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return -1;

    timeval tv{};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_nl local{};
    local.nl_family = AF_NETLINK;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

bool appendRta(nlmsghdr* nlh, size_t cap, uint16_t type,
               const void* data, size_t len) {
    const size_t rta_len = RTA_LENGTH(len);
    const size_t aligned_nl = NLMSG_ALIGN(nlh->nlmsg_len);
    if (aligned_nl + RTA_ALIGN(rta_len) > cap) return false;

    auto* rta = reinterpret_cast<rtattr*>(
        reinterpret_cast<uint8_t*>(nlh) + aligned_nl);
    rta->rta_type = type;
    rta->rta_len = static_cast<uint16_t>(rta_len);
    if (len > 0 && data != nullptr) {
        std::memcpy(RTA_DATA(rta), data, len);
    }
    nlh->nlmsg_len = static_cast<uint32_t>(aligned_nl + RTA_ALIGN(rta_len));
    return true;
}

rtattr* beginNestedRta(nlmsghdr* nlh, size_t cap, uint16_t type) {
    const size_t aligned_nl = NLMSG_ALIGN(nlh->nlmsg_len);
    if (aligned_nl + RTA_LENGTH(0) > cap) return nullptr;

    auto* rta = reinterpret_cast<rtattr*>(
        reinterpret_cast<uint8_t*>(nlh) + aligned_nl);
    rta->rta_type = type;
    rta->rta_len = RTA_LENGTH(0);
    nlh->nlmsg_len = static_cast<uint32_t>(aligned_nl + RTA_ALIGN(RTA_LENGTH(0)));
    return rta;
}

void endNestedRta(nlmsghdr* nlh, rtattr* nest) {
    auto* end_ptr = reinterpret_cast<uint8_t*>(nlh) + nlh->nlmsg_len;
    auto* start_ptr = reinterpret_cast<uint8_t*>(nest);
    nest->rta_len = static_cast<uint16_t>(end_ptr - start_ptr);
}

std::string errnoString(const char* prefix, int err) {
    return std::string(prefix) + ": " + std::strerror(err) +
           " (errno=" + std::to_string(err) + ")";
}

}  // namespace

RmnetCtrl::RmnetCtrl(std::string phys_dev) : phys_dev_(std::move(phys_dev)) {}

std::string RmnetCtrl::muxIfName(int32_t cid) {
    return "rmnet_data" + std::to_string(cid);
}

uint32_t RmnetCtrl::rmnetFlagsForMode(QmapMode mode) {
    uint32_t flags = RMNET_FLAGS_INGRESS_DEAGGREGATION |
                     RMNET_FLAGS_INGRESS_MAP_COMMANDS;
    if (mode == QmapMode::kQmapV4) {
        flags |= RMNET_FLAGS_INGRESS_MAP_CKSUMV4 |
                 RMNET_FLAGS_EGRESS_MAP_CKSUMV4;
    }
    return flags;
}

std::string RmnetCtrl::lastError() const {
    std::lock_guard<std::mutex> lock(mu_);
    return last_error_;
}

void RmnetCtrl::setErrorLocked(const std::string& msg) {
    last_error_ = msg;
}

bool RmnetCtrl::isPhysReady() const {
    return ::if_nametoindex(phys_dev_.c_str()) != 0;
}

bool RmnetCtrl::bringUpPhys(uint32_t mtu) {
    std::lock_guard<std::mutex> lock(mu_);
    unsigned int idx = ::if_nametoindex(phys_dev_.c_str());
    if (idx == 0) {
        setErrorLocked("physical interface " + phys_dev_ + " not present");
        return false;
    }
    return setLinkStateLocked(idx, /*set_flags=*/true, /*up=*/true,
                              /*set_mtu=*/mtu > 0, mtu);
}

bool RmnetCtrl::ensureMuxInterface(int32_t cid, uint8_t mux_id, QmapMode mode,
                                   uint32_t mtu, std::string* out_ifname) {
    std::lock_guard<std::mutex> lock(mu_);
    if (cid < 0 || static_cast<uint32_t>(cid) >= IpaDataFormatDefaults::kMaxPdns) {
        setErrorLocked("cid out of range: " + std::to_string(cid));
        return false;
    }
    if (mux_id == 0 || mux_id == 0xff) {
        setErrorLocked("invalid QMAP mux_id: " + std::to_string(mux_id));
        return false;
    }

    unsigned int phys_idx = ::if_nametoindex(phys_dev_.c_str());
    if (phys_idx == 0) {
        setErrorLocked("physical interface " + phys_dev_ + " not present");
        return false;
    }

    // Ensure master IPA interface is UP before attaching rmnet VLANs.
    if (!setLinkStateLocked(phys_idx, true, true, false, 0)) {
        return false;
    }

    const std::string ifname = muxIfName(cid);
    auto& slot = tracked_[static_cast<size_t>(cid)];
    unsigned int existing_idx = ::if_nametoindex(ifname.c_str());

    if (existing_idx != 0 && slot.active &&
        slot.mux_id == mux_id && slot.mode == mode) {
        // Already configured with matching parameters; ensure MTU + IFF_UP.
        if (!setLinkStateLocked(existing_idx, true, true, mtu > 0, mtu)) {
            return false;
        }
        if (out_ifname) *out_ifname = ifname;
        return true;
    }

    // Tear down any stale or mismatched rmnet_data<cid> interface first.
    if (existing_idx != 0) {
        (void)flushAddressesLocked(ifname);
        (void)setLinkStateLocked(existing_idx, true, false, false, 0);
        if (!deleteLinkByNameLocked(ifname)) {
            return false;
        }
    }

    if (!createRmnetLinkLocked(ifname, phys_idx, mux_id, mode)) {
        return false;
    }

    unsigned int new_idx = ::if_nametoindex(ifname.c_str());
    if (new_idx == 0) {
        setErrorLocked("created " + ifname + " but if_nametoindex failed");
        return false;
    }

    if (!setLinkStateLocked(new_idx, true, true, mtu > 0, mtu)) {
        return false;
    }

    slot.active = true;
    slot.mux_id = mux_id;
    slot.mode = mode;
    if (out_ifname) *out_ifname = ifname;
    return true;
}

bool RmnetCtrl::setIpv4Address(const std::string& ifname,
                               const std::string& addr, uint8_t prefix_len) {
    std::lock_guard<std::mutex> lock(mu_);
    if (prefix_len > 32) {
        setErrorLocked("invalid IPv4 prefix length: " + std::to_string(prefix_len));
        return false;
    }
    in_addr v4{};
    if (::inet_pton(AF_INET, addr.c_str(), &v4) != 1) {
        setErrorLocked("invalid IPv4 address: " + addr);
        return false;
    }
    return setAddrLocked(ifname, AF_INET, &v4, sizeof(v4), prefix_len,
                         IFA_F_PERMANENT);
}

bool RmnetCtrl::setIpv6Address(const std::string& ifname,
                               const std::string& addr, uint8_t prefix_len) {
    std::lock_guard<std::mutex> lock(mu_);
    if (prefix_len > 128) {
        setErrorLocked("invalid IPv6 prefix length: " + std::to_string(prefix_len));
        return false;
    }
    in6_addr v6{};
    if (::inet_pton(AF_INET6, addr.c_str(), &v6) != 1) {
        setErrorLocked("invalid IPv6 address: " + addr);
        return false;
    }
    // Raw-IP cellular links have no L2 multicast/DAD; IFA_F_NODAD makes the
    // address immediately usable without a 1s tentative DAD delay.
    return setAddrLocked(ifname, AF_INET6, &v6, sizeof(v6), prefix_len,
                         IFA_F_PERMANENT | IFA_F_NODAD);
}

bool RmnetCtrl::flushAddresses(const std::string& ifname) {
    std::lock_guard<std::mutex> lock(mu_);
    return flushAddressesLocked(ifname);
}

bool RmnetCtrl::setMtu(const std::string& ifname, uint32_t mtu) {
    std::lock_guard<std::mutex> lock(mu_);
    unsigned int idx = ::if_nametoindex(ifname.c_str());
    if (idx == 0) {
        setErrorLocked("interface not found: " + ifname);
        return false;
    }
    return setLinkStateLocked(idx, false, false, true, mtu);
}

bool RmnetCtrl::setLinkUp(const std::string& ifname, bool up) {
    std::lock_guard<std::mutex> lock(mu_);
    unsigned int idx = ::if_nametoindex(ifname.c_str());
    if (idx == 0) {
        setErrorLocked("interface not found: " + ifname);
        return false;
    }
    return setLinkStateLocked(idx, true, up, false, 0);
}

bool RmnetCtrl::destroyMuxInterface(int32_t cid) {
    std::lock_guard<std::mutex> lock(mu_);
    if (cid < 0 || static_cast<uint32_t>(cid) >= IpaDataFormatDefaults::kMaxPdns) {
        setErrorLocked("cid out of range: " + std::to_string(cid));
        return false;
    }
    tracked_[static_cast<size_t>(cid)] = {};

    const std::string ifname = muxIfName(cid);
    unsigned int idx = ::if_nametoindex(ifname.c_str());
    if (idx == 0) {
        return true;  // Already absent
    }

    (void)flushAddressesLocked(ifname);
    (void)setLinkStateLocked(idx, true, false, false, 0);
    return deleteLinkByNameLocked(ifname);
}

void RmnetCtrl::destroyAll() {
    for (int32_t cid = 0; cid < static_cast<int32_t>(IpaDataFormatDefaults::kMaxPdns); ++cid) {
        (void)destroyMuxInterface(cid);
    }
}

bool RmnetCtrl::sendRtnlRequest(void* msg, size_t len, bool ignore_eexist) {
    UniqueFd sock(openRtnlSocket());
    if (sock.fd < 0) {
        setErrorLocked(errnoString("open NETLINK_ROUTE socket failed", errno));
        return false;
    }

    auto* nlh = reinterpret_cast<nlmsghdr*>(msg);
    const uint32_t seq = nl_seq_++;
    nlh->nlmsg_seq = seq;
    nlh->nlmsg_pid = 0;

    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;

    ssize_t sent;
    do {
        sent = ::sendto(sock.fd, msg, len, 0,
                        reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel));
    } while (sent < 0 && errno == EINTR);
    if (sent < 0 || static_cast<size_t>(sent) != len) {
        setErrorLocked(errnoString("RTNETLINK sendto failed", errno));
        return false;
    }

    alignas(4) uint8_t resp[4096];
    for (;;) {
        ssize_t n;
        do {
            n = ::recv(sock.fd, resp, sizeof(resp), 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            setErrorLocked(errnoString("RTNETLINK recv ACK failed", errno));
            return false;
        }

        for (auto* hdr = reinterpret_cast<nlmsghdr*>(resp);
             NLMSG_OK(hdr, static_cast<size_t>(n));
             hdr = NLMSG_NEXT(hdr, n)) {
            if (hdr->nlmsg_seq != seq) continue;
            if (hdr->nlmsg_type == NLMSG_ERROR) {
                auto* err = reinterpret_cast<nlmsgerr*>(NLMSG_DATA(hdr));
                if (err->error == 0) return true;
                int code = -err->error;
                if (ignore_eexist && code == EEXIST) return true;
                setErrorLocked(errnoString("RTNETLINK kernel rejected request", code));
                return false;
            }
        }
    }
}

bool RmnetCtrl::createRmnetLinkLocked(const std::string& ifname,
                                      unsigned int phys_ifindex,
                                      uint8_t mux_id, QmapMode mode) {
    alignas(4) uint8_t buf[kNlBufCap]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    nlh->nlmsg_type = RTM_NEWLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;

    auto* ifi = reinterpret_cast<ifinfomsg*>(NLMSG_DATA(nlh));
    ifi->ifi_family = AF_UNSPEC;

    uint32_t link_idx = static_cast<uint32_t>(phys_ifindex);
    if (!appendRta(nlh, sizeof(buf), IFLA_LINK, &link_idx, sizeof(link_idx)) ||
        !appendRta(nlh, sizeof(buf), IFLA_IFNAME, ifname.c_str(), ifname.size() + 1)) {
        setErrorLocked("RTNETLINK buffer overflow building IFLA_LINK/IFNAME");
        return false;
    }

    rtattr* linkinfo = beginNestedRta(nlh, sizeof(buf), IFLA_LINKINFO);
    if (!linkinfo) return false;

    static constexpr char kKind[] = "rmnet";
    if (!appendRta(nlh, sizeof(buf), IFLA_INFO_KIND, kKind, sizeof(kKind))) {
        return false;
    }

    rtattr* infodata = beginNestedRta(nlh, sizeof(buf), IFLA_INFO_DATA);
    if (!infodata) return false;

    // rmnet_config.c rmnet_policy specifies IFLA_RMNET_MUX_ID as NLA_U16.
    uint16_t mux_u16 = mux_id;
    ifla_rmnet_flags rflags{};
    rflags.flags = rmnetFlagsForMode(mode);
    rflags.mask = kAllRmnetFlagsMask;

    if (!appendRta(nlh, sizeof(buf), IFLA_RMNET_MUX_ID, &mux_u16, sizeof(mux_u16)) ||
        !appendRta(nlh, sizeof(buf), IFLA_RMNET_FLAGS, &rflags, sizeof(rflags))) {
        return false;
    }

    endNestedRta(nlh, infodata);
    endNestedRta(nlh, linkinfo);

    return sendRtnlRequest(buf, nlh->nlmsg_len);
}

bool RmnetCtrl::deleteLinkByNameLocked(const std::string& ifname) {
    alignas(4) uint8_t buf[512]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    nlh->nlmsg_type = RTM_DELLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;

    auto* ifi = reinterpret_cast<ifinfomsg*>(NLMSG_DATA(nlh));
    ifi->ifi_family = AF_UNSPEC;

    if (!appendRta(nlh, sizeof(buf), IFLA_IFNAME, ifname.c_str(), ifname.size() + 1)) {
        return false;
    }
    return sendRtnlRequest(buf, nlh->nlmsg_len);
}

bool RmnetCtrl::setLinkStateLocked(unsigned int ifindex, bool set_flags, bool up,
                                   bool set_mtu, uint32_t mtu) {
    alignas(4) uint8_t buf[512]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    nlh->nlmsg_type = RTM_SETLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;

    auto* ifi = reinterpret_cast<ifinfomsg*>(NLMSG_DATA(nlh));
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = static_cast<int>(ifindex);
    if (set_flags) {
        ifi->ifi_change = IFF_UP;
        ifi->ifi_flags = up ? IFF_UP : 0;
    }

    if (set_mtu && !appendRta(nlh, sizeof(buf), IFLA_MTU, &mtu, sizeof(mtu))) {
        return false;
    }
    return sendRtnlRequest(buf, nlh->nlmsg_len);
}

bool RmnetCtrl::setAddrLocked(const std::string& ifname, int family,
                              const void* addr_bytes, size_t addr_len,
                              uint8_t prefix_len, uint32_t ifa_flags) {
    unsigned int idx = ::if_nametoindex(ifname.c_str());
    if (idx == 0) {
        setErrorLocked("interface not found for address assignment: " + ifname);
        return false;
    }

    alignas(4) uint8_t buf[512]{};
    auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
    nlh->nlmsg_type = RTM_NEWADDR;
    nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;

    auto* ifa = reinterpret_cast<ifaddrmsg*>(NLMSG_DATA(nlh));
    ifa->ifa_family = static_cast<uint8_t>(family);
    ifa->ifa_prefixlen = prefix_len;
    ifa->ifa_flags = static_cast<uint8_t>(ifa_flags & 0xffU);
    ifa->ifa_scope = RT_SCOPE_UNIVERSE;
    ifa->ifa_index = static_cast<uint32_t>(idx);

    if (!appendRta(nlh, sizeof(buf), IFA_LOCAL, addr_bytes, addr_len) ||
        !appendRta(nlh, sizeof(buf), IFA_ADDRESS, addr_bytes, addr_len) ||
        !appendRta(nlh, sizeof(buf), IFA_FLAGS, &ifa_flags, sizeof(ifa_flags))) {
        return false;
    }
    return sendRtnlRequest(buf, nlh->nlmsg_len, /*ignore_eexist=*/true);
}

bool RmnetCtrl::flushAddressesLocked(const std::string& ifname) {
    unsigned int idx = ::if_nametoindex(ifname.c_str());
    if (idx == 0) return true;

    struct AddrEntry {
        uint8_t family;
        uint8_t prefixlen;
        std::vector<uint8_t> bytes;
    };
    std::vector<AddrEntry> to_delete;

    {
        UniqueFd sock(openRtnlSocket());
        if (sock.fd < 0) {
            setErrorLocked(errnoString("open NETLINK_ROUTE for dump failed", errno));
            return false;
        }

        alignas(4) uint8_t req[256]{};
        auto* nlh = reinterpret_cast<nlmsghdr*>(req);
        nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
        nlh->nlmsg_type = RTM_GETADDR;
        nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
        const uint32_t seq = nl_seq_++;
        nlh->nlmsg_seq = seq;

        auto* ifa = reinterpret_cast<ifaddrmsg*>(NLMSG_DATA(nlh));
        ifa->ifa_family = AF_UNSPEC;

        sockaddr_nl kernel{};
        kernel.nl_family = AF_NETLINK;
        ssize_t sent;
        do {
            sent = ::sendto(sock.fd, req, nlh->nlmsg_len, 0,
                            reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel));
        } while (sent < 0 && errno == EINTR);
        if (sent < 0) {
            setErrorLocked(errnoString("RTM_GETADDR sendto failed", errno));
            return false;
        }

        alignas(4) uint8_t resp[8192];
        bool done = false;
        while (!done) {
            ssize_t n;
            do {
                n = ::recv(sock.fd, resp, sizeof(resp), 0);
            } while (n < 0 && errno == EINTR);
            if (n <= 0) break;

            for (auto* hdr = reinterpret_cast<nlmsghdr*>(resp);
                 NLMSG_OK(hdr, static_cast<size_t>(n));
                 hdr = NLMSG_NEXT(hdr, n)) {
                if (hdr->nlmsg_seq != seq) continue;
                if (hdr->nlmsg_type == NLMSG_DONE) {
                    done = true;
                    break;
                }
                if (hdr->nlmsg_type == NLMSG_ERROR) {
                    done = true;
                    break;
                }
                if (hdr->nlmsg_type != RTM_NEWADDR) continue;

                auto* msg = reinterpret_cast<ifaddrmsg*>(NLMSG_DATA(hdr));
                if (msg->ifa_index != idx) continue;
                // Keep link-local IPv6 (fe80::) intact; remove global/site/v4 addresses.
                if (msg->ifa_family == AF_INET6 && msg->ifa_scope == RT_SCOPE_LINK) {
                    continue;
                }

                int attr_len = static_cast<int>(hdr->nlmsg_len) -
                               static_cast<int>(NLMSG_LENGTH(sizeof(ifaddrmsg)));
                const void* local_ptr = nullptr;
                size_t local_len = 0;
                const void* addr_ptr = nullptr;
                size_t addr_len = 0;
                for (auto* rta = IFA_RTA(msg); RTA_OK(rta, attr_len);
                     rta = RTA_NEXT(rta, attr_len)) {
                    if (rta->rta_type == IFA_LOCAL) {
                        local_ptr = RTA_DATA(rta);
                        local_len = RTA_PAYLOAD(rta);
                    } else if (rta->rta_type == IFA_ADDRESS) {
                        addr_ptr = RTA_DATA(rta);
                        addr_len = RTA_PAYLOAD(rta);
                    }
                }
                const void* chosen = local_ptr ? local_ptr : addr_ptr;
                size_t chosen_len = local_ptr ? local_len : addr_len;
                if (chosen && chosen_len > 0) {
                    AddrEntry e{};
                    e.family = msg->ifa_family;
                    e.prefixlen = msg->ifa_prefixlen;
                    const auto* p = static_cast<const uint8_t*>(chosen);
                    e.bytes.assign(p, p + chosen_len);
                    to_delete.push_back(std::move(e));
                }
            }
        }
    }

    bool all_ok = true;
    for (const auto& entry : to_delete) {
        alignas(4) uint8_t buf[512]{};
        auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
        nlh->nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
        nlh->nlmsg_type = RTM_DELADDR;
        nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;

        auto* ifa = reinterpret_cast<ifaddrmsg*>(NLMSG_DATA(nlh));
        ifa->ifa_family = entry.family;
        ifa->ifa_prefixlen = entry.prefixlen;
        ifa->ifa_index = static_cast<uint32_t>(idx);

        if (!appendRta(nlh, sizeof(buf), IFA_LOCAL, entry.bytes.data(), entry.bytes.size()) ||
            !appendRta(nlh, sizeof(buf), IFA_ADDRESS, entry.bytes.data(), entry.bytes.size())) {
            all_ok = false;
            continue;
        }
        if (!sendRtnlRequest(buf, nlh->nlmsg_len)) {
            all_ok = false;
        }
    }
    return all_ok;
}

}  // namespace t545::radio
