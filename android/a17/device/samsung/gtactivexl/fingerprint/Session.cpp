/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <chrono>
#include <format>
#include <thread>

#include "Legacy2Aidl.h"
#include "Session.h"

#include "CancellationSignal.h"

namespace aidl::android::hardware::biometrics::fingerprint {

namespace {
constexpr auto kCancelTotalTimeout = std::chrono::milliseconds(3000);
constexpr auto kCancelRetryInterval = std::chrono::milliseconds(150);
}  // namespace

void onClientDeath(void* cookie) {
    ALOGI("FingerprintService has died");
    Session* session = static_cast<Session*>(cookie);
    if (session && !session->isClosed()) {
        session->close();
    }
}

Session::Session(fingerprint_device_t* device, int userId, std::shared_ptr<ISessionCallback> cb,
                 LockoutTracker lockoutTracker)
    : mDevice(device), mLockoutTracker(lockoutTracker), mUserId(userId), mCb(cb) {
    mDeathRecipient = AIBinder_DeathRecipient_new(onClientDeath);

    auto path = std::format(FPDATA_PATH, userId);
    mDevice->set_active_group(mDevice, mUserId, path.c_str());
}

void Session::ensureOpIdle() {
    std::unique_lock<std::mutex> lock(mOpMutex);
    if (!mOpActive) return;

    ALOGI("ensureOpIdle: cancelling active async op before synchronous HAL call");
    mSuppressCallbacks = true;
    const auto deadline = std::chrono::steady_clock::now() + kCancelTotalTimeout;
    while (mOpActive) {
        lock.unlock();
        mDevice->cancel(mDevice);
        lock.lock();
        if (!mOpActive) break;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            ALOGW("ensureOpIdle: timed out after 3000ms waiting for async op completion");
            mOpActive = false;
            mCancelPending = false;
            break;
        }
        const auto waitUntil = std::min(deadline, now + kCancelRetryInterval);
        mOpDoneCv.wait_until(lock, waitUntil, [this]() { return !mOpActive; });
    }
    mSuppressCallbacks = false;
}

ndk::ScopedAStatus Session::generateChallenge() {
    ensureOpIdle();
    uint64_t challenge = mDevice->pre_enroll(mDevice);
    ALOGI("generateChallenge: %ld", challenge);
    mCb->onChallengeGenerated(challenge);

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::revokeChallenge(int64_t challenge) {
    ensureOpIdle();
    ALOGI("revokeChallenge: %ld", challenge);
    mDevice->post_enroll(mDevice);
    mCb->onChallengeRevoked(challenge);

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::enroll(const HardwareAuthToken& hat,
                                   std::shared_ptr<ICancellationSignal>* out) {
    ensureOpIdle();
    hw_auth_token_t authToken;
    translate(hat, authToken);
    {
        std::lock_guard<std::mutex> lock(mOpMutex);
        mOpActive = true;
        mCancelPending = false;
    }
    int error = mDevice->enroll(mDevice, &authToken, mUserId, 60);
    if (error) {
        {
            std::lock_guard<std::mutex> lock(mOpMutex);
            mOpActive = false;
            mCancelPending = false;
        }
        mOpDoneCv.notify_all();
        ALOGE("enroll failed: %d", error);
        mCb->onError(Error::UNABLE_TO_PROCESS, error);
    }

    *out = SharedRefBase::make<CancellationSignal>(this);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::authenticate(int64_t operationId,
                                         std::shared_ptr<ICancellationSignal>* out) {
    if (checkSensorLockout()) {
        *out = SharedRefBase::make<CancellationSignal>(this);
        return ndk::ScopedAStatus::ok();
    }
    ensureOpIdle();
    {
        std::lock_guard<std::mutex> lock(mOpMutex);
        mOpActive = true;
        mCancelPending = false;
    }
    int error = mDevice->authenticate(mDevice, operationId, mUserId);
    if (error) {
        {
            std::lock_guard<std::mutex> lock(mOpMutex);
            mOpActive = false;
            mCancelPending = false;
        }
        mOpDoneCv.notify_all();
        ALOGE("authenticate failed: %d", error);
        mCb->onError(Error::UNABLE_TO_PROCESS, error);
    }

    *out = SharedRefBase::make<CancellationSignal>(this);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::detectInteraction(std::shared_ptr<ICancellationSignal>* out) {
    ALOGD("Detect interaction is not supported");
    mCb->onError(Error::UNABLE_TO_PROCESS, 0 /* vendorCode */);

    *out = SharedRefBase::make<CancellationSignal>(this);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::enumerateEnrollments() {
    ensureOpIdle();
    int error = mDevice->enumerate(mDevice);
    if (error) {
        ALOGE("enumerate failed: %d", error);
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::removeEnrollments(const std::vector<int32_t>& enrollmentIds) {
    ensureOpIdle();
    ALOGI("removeEnrollments, size: %zu", enrollmentIds.size());

    for (int32_t fid : enrollmentIds) {
        int error = mDevice->remove(mDevice, mUserId, fid);
        if (error) {
            ALOGE("remove failed: %d", error);
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::getAuthenticatorId() {
    ensureOpIdle();
    uint64_t auth_id = mDevice->get_authenticator_id(mDevice);
    ALOGI("getAuthenticatorId: %ld", auth_id);
    mCb->onAuthenticatorIdRetrieved(auth_id);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::invalidateAuthenticatorId() {
    ensureOpIdle();
    uint64_t auth_id = mDevice->get_authenticator_id(mDevice);
    ALOGI("invalidateAuthenticatorId: %ld", auth_id);
    mCb->onAuthenticatorIdInvalidated(auth_id);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::resetLockout(const HardwareAuthToken& /*hat*/) {
    ensureOpIdle();
    clearLockout(true);
    if (mIsLockoutTimerStarted) mIsLockoutTimerAborted = true;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::onPointerDown(int32_t /*pointerId*/, int32_t /*x*/, int32_t /*y*/,
                                          float /*minor*/, float /*major*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::onPointerUp(int32_t /*pointerId*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::onUiReady() {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::authenticateWithContext(
        int64_t operationId, const common::OperationContext& /*context*/,
        std::shared_ptr<common::ICancellationSignal>* out) {
    return authenticate(operationId, out);
}

ndk::ScopedAStatus Session::enrollWithContext(const keymaster::HardwareAuthToken& hat,
                                              const common::OperationContext& /*context*/,
                                              std::shared_ptr<common::ICancellationSignal>* out) {
    return enroll(hat, out);
}

ndk::ScopedAStatus Session::detectInteractionWithContext(
        const common::OperationContext& /*context*/,
        std::shared_ptr<common::ICancellationSignal>* out) {
    return detectInteraction(out);
}

ndk::ScopedAStatus Session::onPointerDownWithContext(const PointerContext& context) {
    return onPointerDown(context.pointerId, context.x, context.y, context.minor, context.major);
}

ndk::ScopedAStatus Session::onPointerUpWithContext(const PointerContext& context) {
    return onPointerUp(context.pointerId);
}

ndk::ScopedAStatus Session::onContextChanged(const common::OperationContext& /*context*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::onPointerCancelWithContext(const PointerContext& /*context*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::setIgnoreDisplayTouches(bool /*shouldIgnore*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::cancel() {
    std::unique_lock<std::mutex> lock(mOpMutex);
    if (!mOpActive) {
        lock.unlock();
        int ret = mDevice->cancel(mDevice);
        ALOGI("cancel (idle): mDevice->cancel ret=%d", ret);
        mCb->onError(Error::CANCELED, 0 /* vendorCode */);
        return ndk::ScopedAStatus::ok();
    }

    mCancelPending = true;
    const auto deadline = std::chrono::steady_clock::now() + kCancelTotalTimeout;
    int lastRet = 0;
    while (mOpActive && mCancelPending) {
        lock.unlock();
        lastRet = mDevice->cancel(mDevice);
        lock.lock();
        if (!mOpActive || !mCancelPending) break;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            ALOGW("cancel: timed out after 3000ms waiting for async cancel completion");
            break;
        }
        const auto waitUntil = std::min(deadline, now + kCancelRetryInterval);
        mOpDoneCv.wait_until(lock, waitUntil,
                             [this]() { return !mOpActive || !mCancelPending; });
    }

    const bool needSyntheticCallback = mCancelPending;
    mOpActive = false;
    mCancelPending = false;
    lock.unlock();

    if (needSyntheticCallback) {
        ALOGW("cancel: sending fallback onError(CANCELED) (lastRet=%d)", lastRet);
        mCb->onError(Error::CANCELED, 0 /* vendorCode */);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::close() {
    ensureOpIdle();
    mClosed = true;
    mCb->onSessionClosed();
    AIBinder_DeathRecipient_delete(mDeathRecipient);
    return ndk::ScopedAStatus::ok();
}

binder_status_t Session::linkToDeath(AIBinder* binder) {
    return AIBinder_linkToDeath(binder, mDeathRecipient, this);
}

bool Session::isClosed() {
    return mClosed;
}

Error Session::VendorErrorFilter(int32_t error, int32_t* vendorCode) {
    *vendorCode = 0;

    switch (error) {
        case FINGERPRINT_ERROR_HW_UNAVAILABLE:
            return Error::HW_UNAVAILABLE;
        case FINGERPRINT_ERROR_UNABLE_TO_PROCESS:
            return Error::UNABLE_TO_PROCESS;
        case FINGERPRINT_ERROR_TIMEOUT:
            return Error::TIMEOUT;
        case FINGERPRINT_ERROR_NO_SPACE:
            return Error::NO_SPACE;
        case FINGERPRINT_ERROR_CANCELED:
            return Error::CANCELED;
        case FINGERPRINT_ERROR_UNABLE_TO_REMOVE:
            return Error::UNABLE_TO_REMOVE;
        case FINGERPRINT_ERROR_LOCKOUT: {
            *vendorCode = FINGERPRINT_ERROR_LOCKOUT;
            return Error::VENDOR;
        }
        default:
            if (error >= FINGERPRINT_ERROR_VENDOR_BASE) {
                *vendorCode = error - FINGERPRINT_ERROR_VENDOR_BASE;
                return Error::VENDOR;
            }
    }
    ALOGE("Unknown error from fingerprint vendor library: %d", error);
    return Error::UNABLE_TO_PROCESS;
}

AcquiredInfo Session::VendorAcquiredFilter(int32_t info, int32_t* vendorCode) {
    *vendorCode = 0;

    switch (info) {
        case FINGERPRINT_ACQUIRED_GOOD:
            return AcquiredInfo::GOOD;
        case FINGERPRINT_ACQUIRED_PARTIAL:
            return AcquiredInfo::PARTIAL;
        case FINGERPRINT_ACQUIRED_INSUFFICIENT:
            return AcquiredInfo::INSUFFICIENT;
        case FINGERPRINT_ACQUIRED_IMAGER_DIRTY:
            return AcquiredInfo::SENSOR_DIRTY;
        case FINGERPRINT_ACQUIRED_TOO_SLOW:
            return AcquiredInfo::TOO_SLOW;
        case FINGERPRINT_ACQUIRED_TOO_FAST:
            return AcquiredInfo::TOO_FAST;
        default:
            if (info >= FINGERPRINT_ACQUIRED_VENDOR_BASE) {
                *vendorCode = info - FINGERPRINT_ACQUIRED_VENDOR_BASE;
                return AcquiredInfo::VENDOR;
            }
    }
    ALOGE("Unknown acquired message from fingerprint vendor library: %d", info);
    return AcquiredInfo::UNKNOWN;
}

bool Session::checkSensorLockout() {
    LockoutTracker::LockoutMode lockoutMode = mLockoutTracker.getMode();
    if (lockoutMode == LockoutTracker::LockoutMode::kPermanent) {
        ALOGE("Fail: lockout permanent");
        mCb->onLockoutPermanent();
        mIsLockoutTimerAborted = true;
        return true;
    }
    if (lockoutMode == LockoutTracker::LockoutMode::kTimed) {
        int64_t timeLeft = mLockoutTracker.getLockoutTimeLeft();
        ALOGE("Fail: lockout timed: %ld", timeLeft);
        mCb->onLockoutTimed(timeLeft);
        if (!mIsLockoutTimerStarted) startLockoutTimer(timeLeft);
        return true;
    }
    return false;
}

void Session::clearLockout(bool clearAttemptCounter) {
    mLockoutTracker.reset(clearAttemptCounter);
    mCb->onLockoutCleared();
}

void Session::startLockoutTimer(int64_t timeout) {
    std::function<void()> action = std::bind(&Session::lockoutTimerExpired, this);
    std::thread([timeout, action]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
        action();
    }).detach();

    mIsLockoutTimerStarted = true;
}

void Session::lockoutTimerExpired() {
    if (!mClosed) ensureOpIdle();
    if (!mIsLockoutTimerAborted) clearLockout(false);

    mIsLockoutTimerStarted = false;
    mIsLockoutTimerAborted = false;
}

void Session::notify(const fingerprint_msg_t* msg) {
    switch (msg->type) {
        case FINGERPRINT_ERROR: {
            int32_t vendorCode = 0;
            Error result = VendorErrorFilter(msg->data.error, &vendorCode);
            bool suppress = false;
            {
                std::lock_guard<std::mutex> lock(mOpMutex);
                suppress = mSuppressCallbacks;
                mOpActive = false;
                mCancelPending = false;
            }
            mOpDoneCv.notify_all();
            if (suppress) {
                ALOGD("onError(%hhd, %d) suppressed during internal ensureOpIdle", result,
                      vendorCode);
            } else {
                ALOGD("onError(%hhd, %d)", result, vendorCode);
                mCb->onError(result, vendorCode);
            }
        } break;
        case FINGERPRINT_ACQUIRED: {
            int32_t vendorCode = 0;
            AcquiredInfo result =
                    VendorAcquiredFilter(msg->data.acquired.acquired_info, &vendorCode);
            bool suppress = false;
            {
                std::lock_guard<std::mutex> lock(mOpMutex);
                suppress = mSuppressCallbacks;
            }
            if (suppress) {
                ALOGD("onAcquired(%hhd, %d) suppressed during internal ensureOpIdle", result,
                      vendorCode);
            } else {
                ALOGD("onAcquired(%hhd, %d)", result, vendorCode);
                mCb->onAcquired(result, vendorCode);
            }
        } break;
        case FINGERPRINT_TEMPLATE_ENROLLING: {
            ALOGD("onEnrollResult(fid=%d, gid=%d, rem=%d)", msg->data.enroll.finger.fid,
                  msg->data.enroll.finger.gid, msg->data.enroll.samples_remaining);
            if (msg->data.enroll.samples_remaining == 0) {
                {
                    std::lock_guard<std::mutex> lock(mOpMutex);
                    mOpActive = false;
                    mCancelPending = false;
                }
                mOpDoneCv.notify_all();
            }
            mCb->onEnrollmentProgress(msg->data.enroll.finger.fid,
                                      msg->data.enroll.samples_remaining);
        } break;
        case FINGERPRINT_TEMPLATE_REMOVED: {
            ALOGD("onRemove(fid=%d, gid=%d, rem=%d)", msg->data.removed.finger.fid,
                  msg->data.removed.finger.gid, msg->data.removed.remaining_templates);
            std::vector<int> enrollments;
            enrollments.push_back(msg->data.removed.finger.fid);
            mCb->onEnrollmentsRemoved(enrollments);
        } break;
        case FINGERPRINT_AUTHENTICATED: {
            ALOGD("onAuthenticated(fid=%d, gid=%d)", msg->data.authenticated.finger.fid,
                  msg->data.authenticated.finger.gid);
            if (msg->data.authenticated.finger.fid != 0) {
                bool suppress = false;
                {
                    std::lock_guard<std::mutex> lock(mOpMutex);
                    suppress = mSuppressCallbacks;
                    mOpActive = false;
                    mCancelPending = false;
                }
                mOpDoneCv.notify_all();
                if (!suppress) {
                    const hw_auth_token_t hat = msg->data.authenticated.hat;
                    HardwareAuthToken authToken;
                    translate(hat, authToken);

                    mCb->onAuthenticationSucceeded(msg->data.authenticated.finger.fid, authToken);
                    mLockoutTracker.reset(true);
                }
            } else {
                bool suppress = false;
                {
                    std::lock_guard<std::mutex> lock(mOpMutex);
                    suppress = mSuppressCallbacks;
                }
                if (!suppress) {
                    // fid == 0 (rejected finger): identify() keeps looping, so keep mOpActive = true!
                    mCb->onAuthenticationFailed();
                    mLockoutTracker.addFailedAttempt();
                    checkSensorLockout();
                }
            }
        } break;
        case FINGERPRINT_TEMPLATE_ENUMERATING: {
            ALOGD("onEnumerate(fid=%d, gid=%d, rem=%d)", msg->data.enumerated.finger.fid,
                  msg->data.enumerated.finger.gid, msg->data.enumerated.remaining_templates);
            static std::vector<int> enrollments;
            enrollments.push_back(msg->data.enumerated.finger.fid);
            if (msg->data.enumerated.remaining_templates == 0) {
                mCb->onEnrollmentsEnumerated(enrollments);
                enrollments.clear();
            }
        } break;
    }
}

}  // namespace aidl::android::hardware::biometrics::fingerprint
