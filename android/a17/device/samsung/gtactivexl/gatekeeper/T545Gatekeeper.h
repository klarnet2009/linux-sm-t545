/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <aidl/android/hardware/gatekeeper/BnGatekeeper.h>
#include <hardware/gatekeeper.h>
#include <mutex>

#include "SharedSecret.h"

namespace aidl::android::hardware::gatekeeper {

class T545Gatekeeper : public BnGatekeeper {
  public:
    explicit T545Gatekeeper(const security::sharedsecret::SoftSharedSecret& shared_secret);
    ~T545Gatekeeper() override;

    bool init();

    ::ndk::ScopedAStatus deleteAllUsers() override;
    ::ndk::ScopedAStatus deleteUser(int32_t uid) override;
    ::ndk::ScopedAStatus enroll(int32_t uid, const std::vector<uint8_t>& currentPasswordHandle,
                                const std::vector<uint8_t>& currentPassword,
                                const std::vector<uint8_t>& desiredPassword,
                                GatekeeperEnrollResponse* rsp) override;
    ::ndk::ScopedAStatus verify(int32_t uid, int64_t challenge,
                                const std::vector<uint8_t>& enrolledPasswordHandle,
                                const std::vector<uint8_t>& providedPassword,
                                GatekeeperVerifyResponse* rsp) override;

  private:
    void pinSkeymastLocked();

    const security::sharedsecret::SoftSharedSecret& shared_secret_;
    std::mutex mutex_;
    void* gk_dl_ = nullptr;
    gatekeeper_device_t* device_ = nullptr;
    void* qsee_dl_ = nullptr;
    void* skeymast_handle_ = nullptr;
};

}  // namespace aidl::android::hardware::gatekeeper
