/*
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "android.hardware.gatekeeper-service.t545"

#include "T545Gatekeeper.h"

#include <android-base/logging.h>
#include <dlfcn.h>
#include <endian.h>
#include <gatekeeper/password_handle.h>
#include <hardware/hw_auth_token.h>
#include <keymaster/km_openssl/hmac.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace aidl::android::hardware::gatekeeper {

namespace {

constexpr const char* kGatekeeperSoPath = "/vendor/lib64/hw/gatekeeper.mdfpp.so";
constexpr const char* kQseeComSoPath = "libQSEEComAPI.so";
constexpr const char* kFirmwarePath = "/vendor/firmware_mnt/image";
constexpr const char* kSkeymastName = "skeymast";
constexpr uint32_t kSkeymastSbLen = 0x4100;

using QseeStartAppFn = int (*)(void** handle, const char* path, const char* fname, uint32_t sb_size);
using QseeShutdownAppFn = int (*)(void** handle);

void authTokenToAidl(const hw_auth_token_t& tok,
                     aidl::android::hardware::security::keymint::HardwareAuthToken* aidlToken) {
    aidlToken->challenge = static_cast<int64_t>(tok.challenge);
    aidlToken->userId = static_cast<int64_t>(tok.user_id);
    aidlToken->authenticatorId = static_cast<int64_t>(tok.authenticator_id);
    aidlToken->authenticatorType =
            static_cast<aidl::android::hardware::security::keymint::HardwareAuthenticatorType>(
                    be32toh(tok.authenticator_type));
    aidlToken->timestamp.milliSeconds = static_cast<int64_t>(be64toh(tok.timestamp));
    aidlToken->mac.assign(tok.hmac, tok.hmac + sizeof(tok.hmac));
}

}  // namespace

T545Gatekeeper::T545Gatekeeper(const security::sharedsecret::SoftSharedSecret& shared_secret)
    : shared_secret_(shared_secret) {}

T545Gatekeeper::~T545Gatekeeper() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ != nullptr && device_->common.close != nullptr) {
        device_->common.close(&device_->common);
        device_ = nullptr;
    }
    if (skeymast_handle_ != nullptr && qsee_dl_ != nullptr) {
        auto shutdown_fn = reinterpret_cast<QseeShutdownAppFn>(
                dlsym(qsee_dl_, "QSEECom_shutdown_app"));
        if (shutdown_fn != nullptr) {
            shutdown_fn(&skeymast_handle_);
        }
        skeymast_handle_ = nullptr;
    }
    if (gk_dl_ != nullptr) {
        dlclose(gk_dl_);
        gk_dl_ = nullptr;
    }
    if (qsee_dl_ != nullptr) {
        dlclose(qsee_dl_);
        qsee_dl_ = nullptr;
    }
}

void T545Gatekeeper::pinSkeymastLocked() {
    if (skeymast_handle_ != nullptr) return;

    if (qsee_dl_ == nullptr) {
        qsee_dl_ = dlopen(kQseeComSoPath, RTLD_NOW);
        if (qsee_dl_ == nullptr) {
            LOG(ERROR) << "dlopen(" << kQseeComSoPath << ") failed: " << dlerror();
            return;
        }
    }
    auto start_fn = reinterpret_cast<QseeStartAppFn>(dlsym(qsee_dl_, "QSEECom_start_app"));
    if (start_fn == nullptr) {
        LOG(ERROR) << "dlsym(QSEECom_start_app) failed";
        return;
    }

    for (int attempt = 0; attempt < 50; ++attempt) {
        int rc = start_fn(&skeymast_handle_, kFirmwarePath, kSkeymastName, kSkeymastSbLen);
        if (rc == 0 && skeymast_handle_ != nullptr) {
            LOG(INFO) << "Pinned skeymast TA resident (attempt " << attempt << ")";
            return;
        }
        skeymast_handle_ = nullptr;
        usleep(100000);
    }
    LOG(WARNING) << "Failed to pin skeymast resident after retries";
}

bool T545Gatekeeper::init() {
    std::lock_guard<std::mutex> lock(mutex_);

    // Pin skeymast resident first so fingerprint's BAuth_GetK_From_KM attaches to the
    // exact same TA instance and HMAC key for the entire boot uptime.
    pinSkeymastLocked();

    gk_dl_ = dlopen(kGatekeeperSoPath, RTLD_NOW);
    if (gk_dl_ == nullptr) {
        LOG(ERROR) << "dlopen(" << kGatekeeperSoPath << ") failed: " << dlerror();
        return false;
    }
    auto* mod = reinterpret_cast<const hw_module_t*>(dlsym(gk_dl_, HAL_MODULE_INFO_SYM_AS_STR));
    if (mod == nullptr || mod->methods == nullptr || mod->methods->open == nullptr) {
        LOG(ERROR) << "Invalid HMI symbol in " << kGatekeeperSoPath;
        return false;
    }

    hw_device_t* raw_dev = nullptr;
    int rc = mod->methods->open(mod, HARDWARE_GATEKEEPER, &raw_dev);
    if (rc != 0 || raw_dev == nullptr) {
        LOG(ERROR) << "gatekeeper.mdfpp.so open() failed: rc=" << rc;
        return false;
    }
    device_ = reinterpret_cast<gatekeeper_device_t*>(raw_dev);
    LOG(INFO) << "Opened " << kGatekeeperSoPath << " successfully";
    return true;
}

::ndk::ScopedAStatus T545Gatekeeper::enroll(int32_t uid,
                                            const std::vector<uint8_t>& currentPasswordHandle,
                                            const std::vector<uint8_t>& currentPassword,
                                            const std::vector<uint8_t>& desiredPassword,
                                            GatekeeperEnrollResponse* rsp) {
    if (desiredPassword.empty()) {
        LOG(ERROR) << "enroll: desiredPassword is empty";
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == nullptr || device_->enroll == nullptr) {
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
    }
    pinSkeymastLocked();

    uint8_t* enrolled_handle = nullptr;
    uint32_t enrolled_handle_len = 0;

    int ret = device_->enroll(
            device_, static_cast<uint32_t>(uid),
            currentPasswordHandle.empty() ? nullptr : currentPasswordHandle.data(),
            static_cast<uint32_t>(currentPasswordHandle.size()),
            currentPassword.empty() ? nullptr : currentPassword.data(),
            static_cast<uint32_t>(currentPassword.size()),
            desiredPassword.data(), static_cast<uint32_t>(desiredPassword.size()),
            &enrolled_handle, &enrolled_handle_len);

    if (ret == 0) {
        if (enrolled_handle == nullptr ||
            enrolled_handle_len < sizeof(::gatekeeper::password_handle_t)) {
            LOG(ERROR) << "enroll: invalid password handle len=" << enrolled_handle_len;
            free(enrolled_handle);
            return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
        }
        const auto* ph =
                reinterpret_cast<const ::gatekeeper::password_handle_t*>(enrolled_handle);
        rsp->statusCode = STATUS_OK;
        rsp->timeoutMs = 0;
        rsp->secureUserId = static_cast<int64_t>(ph->user_id);
        rsp->data.assign(enrolled_handle, enrolled_handle + enrolled_handle_len);
        free(enrolled_handle);
        return ndk::ScopedAStatus::ok();
    }
    free(enrolled_handle);
    if (ret > 0) {
        rsp->statusCode = ERROR_RETRY_TIMEOUT;
        rsp->timeoutMs = ret;
        return ndk::ScopedAStatus::ok();
    }
    LOG(ERROR) << "enroll failed: ret=" << ret;
    return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
}

::ndk::ScopedAStatus T545Gatekeeper::verify(int32_t uid, int64_t challenge,
                                            const std::vector<uint8_t>& enrolledPasswordHandle,
                                            const std::vector<uint8_t>& providedPassword,
                                            GatekeeperVerifyResponse* rsp) {
    if (enrolledPasswordHandle.empty() || providedPassword.empty()) {
        LOG(ERROR) << "verify: empty handle or password";
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == nullptr || device_->verify == nullptr) {
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
    }
    pinSkeymastLocked();

    uint8_t* auth_token = nullptr;
    uint32_t auth_token_len = 0;
    bool request_reenroll = false;

    int ret = device_->verify(
            device_, static_cast<uint32_t>(uid), static_cast<uint64_t>(challenge),
            enrolledPasswordHandle.data(), static_cast<uint32_t>(enrolledPasswordHandle.size()),
            providedPassword.data(), static_cast<uint32_t>(providedPassword.size()),
            &auth_token, &auth_token_len, &request_reenroll);

    if (ret == 0) {
        if (auth_token == nullptr || auth_token_len != sizeof(hw_auth_token_t)) {
            LOG(ERROR) << "verify: unexpected auth_token_len=" << auth_token_len;
            free(auth_token);
            return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
        }
        hw_auth_token_t tok{};
        std::memcpy(&tok, auth_token, sizeof(hw_auth_token_t));
        free(auth_token);

        if (challenge == 0) {
            // LockSettings PIN/password unlock feeds challenge==0 HAT into Keystore2/KeyMint
            // (keymint-service.nonsecure), which verifies HMAC with SoftSharedSecret's key.
            // Re-sign only tok.hmac with SoftSharedSecret::HmacKey() while keeping the
            // skeymast-verified userId/timestamp/version intact.
            auto key = shared_secret_.HmacKey();
            if (key.key_material != nullptr && key.key_material_size > 0) {
                ::keymaster::HmacSha256 hmac;
                if (hmac.Init(key.key_material, key.key_material_size)) {
                    constexpr size_t kHashableLen = offsetof(hw_auth_token_t, hmac);
                    static_assert(kHashableLen == 37, "hw_auth_token_t layout mismatch");
                    if (!hmac.Sign(reinterpret_cast<const uint8_t*>(&tok), kHashableLen,
                                   tok.hmac, sizeof(tok.hmac))) {
                        LOG(ERROR) << "verify: SoftSharedSecret HMAC Sign failed";
                    }
                } else {
                    LOG(ERROR) << "verify: SoftSharedSecret HMAC Init failed";
                }
            } else {
                LOG(WARNING) << "verify(challenge==0): SoftSharedSecret HmacKey not yet negotiated";
            }
        }
        // For challenge != 0 (fingerprint enrollment via IFingerprint::generateChallenge()),
        // preserve skeymast's original TZ HMAC untouched so securefp accepts it.

        authTokenToAidl(tok, &rsp->hardwareAuthToken);
        rsp->statusCode = request_reenroll ? STATUS_REENROLL : STATUS_OK;
        rsp->timeoutMs = 0;
        return ndk::ScopedAStatus::ok();
    }
    free(auth_token);
    if (ret > 0) {
        rsp->statusCode = ERROR_RETRY_TIMEOUT;
        rsp->timeoutMs = ret;
        return ndk::ScopedAStatus::ok();
    }
    LOG(WARNING) << "verify rejected/failed: ret=" << ret;
    return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
}

::ndk::ScopedAStatus T545Gatekeeper::deleteUser(int32_t uid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == nullptr || device_->delete_user == nullptr) {
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_NOT_IMPLEMENTED);
    }
    int ret = device_->delete_user(device_, static_cast<uint32_t>(uid));
    if (ret == 0) {
        return ndk::ScopedAStatus::ok();
    }
    return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
}

::ndk::ScopedAStatus T545Gatekeeper::deleteAllUsers() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == nullptr || device_->delete_all_users == nullptr) {
        return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_NOT_IMPLEMENTED);
    }
    int ret = device_->delete_all_users(device_);
    if (ret == 0) {
        return ndk::ScopedAStatus::ok();
    }
    return ndk::ScopedAStatus::fromServiceSpecificError(ERROR_GENERAL_FAILURE);
}

}  // namespace aidl::android::hardware::gatekeeper
