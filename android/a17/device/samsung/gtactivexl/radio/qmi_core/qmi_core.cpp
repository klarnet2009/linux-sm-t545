// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — Non-blocking AF_QIPCRTR epoll QMI Hub & Client
// Privacy: never logs payload bytes or subscriber/device identifiers.
#define LOG_TAG "t545-qmi-core"

#include <t545radio/qmi_core.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <linux/qrtr.h>
#include <log/log.h>
#include <map>
#include <mutex>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace t545::radio::qmi {

namespace {

constexpr uint8_t kQmiFlagReq = 0x00;
constexpr uint8_t kQmiFlagResp = 0x02;
constexpr uint8_t kQmiFlagInd = 0x04;
constexpr size_t kQmiHdrLen = 7;
constexpr size_t kMaxQrtrPacket = 16384;
constexpr int kMaxEpollEvents = 32;
constexpr size_t kWorkerThreads = 2;

using SteadyClock = std::chrono::steady_clock;

struct ServiceKey {
    uint32_t service;
    uint32_t instance;
    bool operator<(const ServiceKey& o) const {
        return service != o.service ? service < o.service : instance < o.instance;
    }
};

struct ServiceAddr {
    uint32_t node = 0;
    uint32_t port = 0;
    uint32_t version = 0;
};

struct PendingTxn {
    uint16_t msg_id = 0;
    SteadyClock::time_point deadline;
    ResponseCallback cb;
};

class QmiHubImpl;

class QmiClientImpl final : public QmiClient, public std::enable_shared_from_this<QmiClientImpl> {
  public:
    QmiClientImpl(std::weak_ptr<QmiHubImpl> hub, ServiceId svc, uint32_t instance_filter, int fd)
        : hub_(std::move(hub)), service_(svc), instance_filter_(instance_filter), fd_(fd) {}

    ~QmiClientImpl() override { closeFd(); }

    ServiceId serviceId() const override { return service_; }
    uint32_t instanceFilter() const { return instance_filter_; }
    int fd() const { return fd_.load(std::memory_order_acquire); }

    bool isAvailable() const override {
        std::lock_guard<std::mutex> l(mu_);
        return available_ && !closed_;
    }

    void setEndpoint(bool avail, uint32_t node, uint32_t port);
    void onReadable();
    void sweepTimeouts(SteadyClock::time_point now);
    void cancelAll(TransportError err);
    void closeFd();

    void sendAsync(uint16_t msg_id, const std::vector<uint8_t>& tlvs, uint32_t timeout_ms,
                   ResponseCallback cb) override;

    Response sendSync(uint16_t msg_id, const std::vector<uint8_t>& tlvs,
                      uint32_t timeout_ms) override;

    void setIndicationCallback(IndicationCallback cb) override {
        std::lock_guard<std::mutex> l(mu_);
        ind_cb_ = std::move(cb);
    }

    void setServiceStateCallback(ServiceStateCallback cb) override {
        std::lock_guard<std::mutex> l(mu_);
        state_cb_ = std::move(cb);
    }

  private:
    void postWork(std::function<void()> fn);

    std::weak_ptr<QmiHubImpl> hub_;
    const ServiceId service_;
    const uint32_t instance_filter_;
    std::atomic<int> fd_{-1};

    mutable std::mutex mu_;
    bool closed_ = false;
    bool available_ = false;
    struct sockaddr_qrtr dest_ {};
    uint16_t next_txn_ = 1;
    std::unordered_map<uint16_t, PendingTxn> pending_;
    IndicationCallback ind_cb_;
    ServiceStateCallback state_cb_;
};

class QmiHubImpl final : public QmiHub, public std::enable_shared_from_this<QmiHubImpl> {
  public:
    QmiHubImpl() = default;
    ~QmiHubImpl() override { stop(); }

    bool start() override {
        std::lock_guard<std::mutex> l(mu_);
        if (running_) return true;

        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd_ < 0) {
            ALOGE("epoll_create1 failed: %s", strerror(errno));
            return false;
        }
        event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        ctrl_fd_ = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (event_fd_ < 0 || timer_fd_ < 0 || ctrl_fd_ < 0) {
            ALOGE("Failed to create QmiHub fds: %s", strerror(errno));
            cleanupFdsLocked();
            return false;
        }

        struct itimerspec its {};
        its.it_interval.tv_nsec = 100 * 1000 * 1000;  // 100 ms timeout sweep
        its.it_value.tv_nsec = 100 * 1000 * 1000;
        timerfd_settime(timer_fd_, 0, &its, nullptr);

        addEpollLocked(event_fd_);
        addEpollLocked(timer_fd_);
        addEpollLocked(ctrl_fd_);

        if (!sendLookupAllLocked()) {
            ALOGW("Initial QRTR NEW_LOOKUP failed: %s", strerror(errno));
        }

        running_ = true;
        stopping_ = false;
        for (size_t i = 0; i < kWorkerThreads; ++i) {
            workers_.emplace_back([this] { workerLoop(); });
        }
        io_thread_ = std::thread([this] { ioLoop(); });
        ALOGI("QmiHub started");
        return true;
    }

    void stop() override {
        {
            std::lock_guard<std::mutex> l(mu_);
            if (!running_) return;
            running_ = false;
            stopping_ = true;
        }
        wakeIo();
        if (io_thread_.joinable()) io_thread_.join();

        {
            std::lock_guard<std::mutex> wl(work_mu_);
            work_stop_ = true;
        }
        work_cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
        workers_.clear();

        std::lock_guard<std::mutex> l(mu_);
        for (auto& [fd, client] : clients_) {
            client->cancelAll(TransportError::kCancelled);
            client->closeFd();
        }
        clients_.clear();
        cleanupFdsLocked();
    }

    std::shared_ptr<QmiClient> openClient(ServiceId service, uint32_t instance_filter) override {
        int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            ALOGE("openClient(%u): AF_QIPCRTR socket failed: %s",
                  static_cast<uint32_t>(service), strerror(errno));
            return nullptr;
        }
        auto client = std::make_shared<QmiClientImpl>(shared_from_this(), service,
                                                      instance_filter, fd);
        bool found = false;
        ServiceAddr addr{};
        {
            std::lock_guard<std::mutex> l(mu_);
            clients_[fd] = client;
            if (epoll_fd_ >= 0) addEpollLocked(fd);
            auto it = services_.find(ServiceKey{static_cast<uint32_t>(service), instance_filter});
            if (it != services_.end()) {
                found = true;
                addr = it->second;
            }
        }
        if (found) {
            client->setEndpoint(true, addr.node, addr.port);
        }
        wakeIo();
        return client;
    }

    void closeClient(const std::shared_ptr<QmiClient>& client) override {
        if (!client) return;
        auto impl = std::static_pointer_cast<QmiClientImpl>(client);
        const int fd = impl->fd();
        {
            std::lock_guard<std::mutex> l(mu_);
            if (fd >= 0) {
                if (epoll_fd_ >= 0) epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                clients_.erase(fd);
            }
        }
        impl->cancelAll(TransportError::kCancelled);
        impl->closeFd();
    }

    uint64_t ssrEpoch() const override { return ssr_epoch_.load(std::memory_order_acquire); }

    void enqueueWork(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> l(work_mu_);
            if (work_stop_) return;
            work_queue_.push_back(std::move(fn));
        }
        work_cv_.notify_one();
    }

  private:
    void addEpollLocked(int fd) {
        struct epoll_event ev {};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
            ALOGE("epoll_ctl ADD fd=%d failed: %s", fd, strerror(errno));
        }
    }

    void cleanupFdsLocked() {
        if (ctrl_fd_ >= 0) { close(ctrl_fd_); ctrl_fd_ = -1; }
        if (timer_fd_ >= 0) { close(timer_fd_); timer_fd_ = -1; }
        if (event_fd_ >= 0) { close(event_fd_); event_fd_ = -1; }
        if (epoll_fd_ >= 0) { close(epoll_fd_); epoll_fd_ = -1; }
    }

    void wakeIo() {
        if (event_fd_ >= 0) {
            uint64_t one = 1;
            (void)write(event_fd_, &one, sizeof(one));
        }
    }

    bool sendLookupAllLocked() {
        struct sockaddr_qrtr sq {};
        socklen_t sl = sizeof(sq);
        if (getsockname(ctrl_fd_, reinterpret_cast<struct sockaddr*>(&sq), &sl) < 0) return false;
        struct qrtr_ctrl_pkt pkt {};
        pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
        pkt.server.service = 0;  // wildcard: receive all current and future services
        sq.sq_port = QRTR_PORT_CTRL;
        return sendto(ctrl_fd_, &pkt, sizeof(pkt), MSG_DONTWAIT,
                      reinterpret_cast<struct sockaddr*>(&sq), sizeof(sq)) >= 0;
    }

    void handleCtrlReadable() {
        for (;;) {
            struct qrtr_ctrl_pkt pkt {};
            struct sockaddr_qrtr from {};
            socklen_t fl = sizeof(from);
            const ssize_t n = recvfrom(ctrl_fd_, &pkt, sizeof(pkt), MSG_DONTWAIT,
                                       reinterpret_cast<struct sockaddr*>(&from), &fl);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                ALOGW("QRTR ctrl recvfrom: %s", strerror(errno));
                break;
            }
            if (static_cast<size_t>(n) < sizeof(pkt)) continue;
            const uint32_t svc = pkt.server.service;
            const uint32_t ver = pkt.server.instance & 0xffu;
            const uint32_t inst = pkt.server.instance >> 8;
            if (!svc && !pkt.server.instance && !pkt.server.node && !pkt.server.port) {
                continue;  // end-of-lookup sentinel
            }

            if (pkt.cmd == QRTR_TYPE_NEW_SERVER) {
                std::vector<std::shared_ptr<QmiClientImpl>> affected;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    services_[ServiceKey{svc, inst}] = ServiceAddr{pkt.server.node, pkt.server.port, ver};
                    for (auto& [fd, c] : clients_) {
                        if (static_cast<uint32_t>(c->serviceId()) == svc &&
                            c->instanceFilter() == inst) {
                            affected.push_back(c);
                        }
                    }
                }
                if (svc <= 50) {
                    ALOGI("QRTR NEW_SERVER svc=%u ver=%u inst=%u node=%u port=%u",
                          svc, ver, inst, pkt.server.node, pkt.server.port);
                }
                for (auto& c : affected) {
                    c->setEndpoint(true, pkt.server.node, pkt.server.port);
                }
            } else if (pkt.cmd == QRTR_TYPE_DEL_SERVER) {
                std::vector<std::shared_ptr<QmiClientImpl>> affected;
                bool core_down = false;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    auto it = services_.find(ServiceKey{svc, inst});
                    if (it != services_.end() && it->second.node == pkt.server.node &&
                        it->second.port == pkt.server.port) {
                        services_.erase(it);
                    }
                    for (auto& [fd, c] : clients_) {
                        if (static_cast<uint32_t>(c->serviceId()) == svc &&
                            c->instanceFilter() == inst) {
                            affected.push_back(c);
                        }
                    }
                    core_down = (svc == static_cast<uint32_t>(ServiceId::kDms) ||
                                 svc == static_cast<uint32_t>(ServiceId::kNas) ||
                                 svc == static_cast<uint32_t>(ServiceId::kUim));
                }
                if (core_down) {
                    ssr_epoch_.fetch_add(1, std::memory_order_acq_rel);
                }
                ALOGW("QRTR DEL_SERVER svc=%u inst=%u node=%u port=%u",
                      svc, inst, pkt.server.node, pkt.server.port);
                for (auto& c : affected) {
                    c->setEndpoint(false, 0, 0);
                }
            }
        }
    }

    void ioLoop() {
        struct epoll_event events[kMaxEpollEvents];
        while (true) {
            {
                std::lock_guard<std::mutex> l(mu_);
                if (stopping_) break;
            }
            const int nfds = epoll_wait(epoll_fd_, events, kMaxEpollEvents, -1);
            if (nfds < 0) {
                if (errno == EINTR) continue;
                ALOGE("epoll_wait failed: %s", strerror(errno));
                break;
            }
            for (int i = 0; i < nfds; ++i) {
                const int fd = events[i].data.fd;
                if (fd == event_fd_) {
                    uint64_t v = 0;
                    while (read(event_fd_, &v, sizeof(v)) > 0) {}
                    continue;
                }
                if (fd == timer_fd_) {
                    uint64_t ticks = 0;
                    while (read(timer_fd_, &ticks, sizeof(ticks)) > 0) {}
                    const auto now = SteadyClock::now();
                    std::vector<std::shared_ptr<QmiClientImpl>> snap;
                    {
                        std::lock_guard<std::mutex> l(mu_);
                        snap.reserve(clients_.size());
                        for (auto& [cfd, c] : clients_) snap.push_back(c);
                    }
                    for (auto& c : snap) c->sweepTimeouts(now);
                    continue;
                }
                if (fd == ctrl_fd_) {
                    handleCtrlReadable();
                    continue;
                }
                std::shared_ptr<QmiClientImpl> client;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    auto it = clients_.find(fd);
                    if (it != clients_.end()) client = it->second;
                }
                if (client) client->onReadable();
            }
        }
    }

    void workerLoop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> l(work_mu_);
                work_cv_.wait(l, [this] { return work_stop_ || !work_queue_.empty(); });
                if (work_stop_ && work_queue_.empty()) return;
                task = std::move(work_queue_.front());
                work_queue_.pop_front();
            }
            if (task) task();
        }
    }

    std::mutex mu_;
    bool running_ = false;
    bool stopping_ = false;
    int epoll_fd_ = -1;
    int event_fd_ = -1;
    int timer_fd_ = -1;
    int ctrl_fd_ = -1;
    std::map<ServiceKey, ServiceAddr> services_;
    std::unordered_map<int, std::shared_ptr<QmiClientImpl>> clients_;
    std::atomic<uint64_t> ssr_epoch_{0};
    std::thread io_thread_;

    std::mutex work_mu_;
    std::condition_variable work_cv_;
    bool work_stop_ = false;
    std::deque<std::function<void()>> work_queue_;
    std::vector<std::thread> workers_;
};

void QmiClientImpl::postWork(std::function<void()> fn) {
    if (auto hub = hub_.lock()) {
        hub->enqueueWork(std::move(fn));
    }
}

void QmiClientImpl::closeFd() {
    std::lock_guard<std::mutex> l(mu_);
    closed_ = true;
    available_ = false;
    int fd = fd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) close(fd);
}

void QmiClientImpl::cancelAll(TransportError err) {
    std::vector<ResponseCallback> cbs;
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto& [txn, p] : pending_) {
            if (p.cb) cbs.push_back(std::move(p.cb));
        }
        pending_.clear();
    }
    for (auto& cb : cbs) {
        postWork([cb = std::move(cb), err]() mutable {
            Response r{};
            r.transport = err;
            cb(std::move(r));
        });
    }
}

void QmiClientImpl::setEndpoint(bool avail, uint32_t node, uint32_t port) {
    ServiceStateCallback scb;
    std::vector<ResponseCallback> failed;
    bool notify = false;
    {
        std::lock_guard<std::mutex> l(mu_);
        if (closed_) return;
        const bool was = available_;
        available_ = avail;
        if (avail) {
            dest_ = {};
            dest_.sq_family = AF_QIPCRTR;
            dest_.sq_node = node;
            dest_.sq_port = port;
        } else {
            for (auto& [txn, p] : pending_) {
                if (p.cb) failed.push_back(std::move(p.cb));
            }
            pending_.clear();
        }
        if (was != avail) {
            notify = true;
            scb = state_cb_;
        }
    }
    for (auto& cb : failed) {
        postWork([cb = std::move(cb)]() mutable {
            Response r{};
            r.transport = TransportError::kServiceDown;
            cb(std::move(r));
        });
    }
    if (notify && scb) {
        postWork([scb = std::move(scb), avail] { scb(avail); });
    }
}

void QmiClientImpl::sendAsync(uint16_t msg_id, const std::vector<uint8_t>& tlvs,
                              uint32_t timeout_ms, ResponseCallback cb) {
    if (tlvs.size() > 0xFFFFu) {
        if (cb) {
            postWork([cb = std::move(cb)]() mutable {
                Response r{};
                r.transport = TransportError::kInvalidArg;
                cb(std::move(r));
            });
        }
        return;
    }

    std::vector<uint8_t> pkt(kQmiHdrLen + tlvs.size());
    struct sockaddr_qrtr dst {};
    int sock = -1;
    uint16_t txn = 0;

    {
        std::lock_guard<std::mutex> l(mu_);
        sock = fd_.load(std::memory_order_acquire);
        if (closed_ || sock < 0 || !available_) {
            if (cb) {
                postWork([cb = std::move(cb)]() mutable {
                    Response r{};
                    r.transport = TransportError::kServiceDown;
                    cb(std::move(r));
                });
            }
            return;
        }
        do {
            txn = next_txn_++;
            if (txn == 0) txn = next_txn_++;
        } while (pending_.find(txn) != pending_.end());

        const uint16_t tlv_len = static_cast<uint16_t>(tlvs.size());
        pkt[0] = kQmiFlagReq;
        std::memcpy(&pkt[1], &txn, 2);
        std::memcpy(&pkt[3], &msg_id, 2);
        std::memcpy(&pkt[5], &tlv_len, 2);
        if (!tlvs.empty()) {
            std::memcpy(&pkt[kQmiHdrLen], tlvs.data(), tlvs.size());
        }
        dst = dest_;
        pending_[txn] = PendingTxn{
            msg_id,
            SteadyClock::now() + std::chrono::milliseconds(timeout_ms ? timeout_ms : 5000),
            std::move(cb),
        };
    }

    const ssize_t sent = sendto(sock, pkt.data(), pkt.size(), MSG_DONTWAIT,
                                reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
    if (sent < 0) {
        const int err = errno;
        ALOGW("QMI sendto svc=%u msg=0x%04x failed: %s",
              static_cast<uint32_t>(service_), msg_id, strerror(err));
        ResponseCallback fail_cb;
        {
            std::lock_guard<std::mutex> l(mu_);
            auto it = pending_.find(txn);
            if (it != pending_.end()) {
                fail_cb = std::move(it->second.cb);
                pending_.erase(it);
            }
        }
        if (fail_cb) {
            postWork([cb = std::move(fail_cb), err]() mutable {
                Response r{};
                r.transport = (err == ENETRESET || err == EHOSTUNREACH)
                                  ? TransportError::kServiceDown
                                  : TransportError::kIoError;
                cb(std::move(r));
            });
        }
    }
}

Response QmiClientImpl::sendSync(uint16_t msg_id, const std::vector<uint8_t>& tlvs,
                                 uint32_t timeout_ms) {
    struct SyncState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        Response resp;
    };
    auto st = std::make_shared<SyncState>();
    sendAsync(msg_id, tlvs, timeout_ms, [st](Response r) {
        {
            std::lock_guard<std::mutex> l(st->mu);
            st->resp = std::move(r);
            st->done = true;
        }
        st->cv.notify_one();
    });
    std::unique_lock<std::mutex> l(st->mu);
    st->cv.wait(l, [&st] { return st->done; });
    return std::move(st->resp);
}

void QmiClientImpl::onReadable() {
    uint8_t buf[kMaxQrtrPacket];
    for (;;) {
        const int sock = fd_.load(std::memory_order_acquire);
        if (sock < 0) break;
        struct sockaddr_qrtr from {};
        socklen_t fl = sizeof(from);
        const ssize_t n = recvfrom(sock, buf, sizeof(buf), MSG_DONTWAIT,
                                   reinterpret_cast<struct sockaddr*>(&from), &fl);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
            if (errno == ENETRESET) {
                ALOGW("QMI svc=%u ENETRESET (SSR)", static_cast<uint32_t>(service_));
                setEndpoint(false, 0, 0);
            }
            break;
        }
        if (from.sq_port == QRTR_PORT_CTRL || static_cast<size_t>(n) < kQmiHdrLen) continue;

        const uint8_t flags = buf[0];
        uint16_t txn = 0, msg_id = 0, tlv_len = 0;
        std::memcpy(&txn, buf + 1, 2);
        std::memcpy(&msg_id, buf + 3, 2);
        std::memcpy(&tlv_len, buf + 5, 2);
        const size_t avail = static_cast<size_t>(n) - kQmiHdrLen;
        if (tlv_len > avail) tlv_len = static_cast<uint16_t>(avail);

        Message msg{};
        msg.msg_id = msg_id;
        msg.txn_id = txn;
        msg.is_indication = (flags == kQmiFlagInd);
        msg.raw_tlvs.assign(buf + kQmiHdrLen, buf + kQmiHdrLen + tlv_len);

        if (flags == kQmiFlagResp) {
            ResponseCallback cb;
            {
                std::lock_guard<std::mutex> l(mu_);
                auto it = pending_.find(txn);
                if (it != pending_.end() && it->second.msg_id == msg_id) {
                    cb = std::move(it->second.cb);
                    pending_.erase(it);
                }
            }
            if (cb) {
                postWork([cb = std::move(cb), msg = std::move(msg)]() mutable {
                    Response r{};
                    r.transport = TransportError::kOk;
                    r.msg = std::move(msg);
                    cb(std::move(r));
                });
            }
        } else if (flags == kQmiFlagInd) {
            IndicationCallback icb;
            {
                std::lock_guard<std::mutex> l(mu_);
                icb = ind_cb_;
            }
            if (icb) {
                postWork([icb = std::move(icb), msg = std::move(msg)]() mutable { icb(msg); });
            }
        }
    }
}

void QmiClientImpl::sweepTimeouts(SteadyClock::time_point now) {
    std::vector<ResponseCallback> timed_out;
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (now >= it->second.deadline) {
                ALOGW("QMI timeout svc=%u msg=0x%04x txn=%u",
                      static_cast<uint32_t>(service_), it->second.msg_id, it->first);
                if (it->second.cb) timed_out.push_back(std::move(it->second.cb));
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& cb : timed_out) {
        postWork([cb = std::move(cb)]() mutable {
            Response r{};
            r.transport = TransportError::kTimeout;
            cb(std::move(r));
        });
    }
}

}  // namespace

std::shared_ptr<QmiHub> QmiHub::create() {
    return std::make_shared<QmiHubImpl>();
}

}  // namespace t545::radio::qmi
