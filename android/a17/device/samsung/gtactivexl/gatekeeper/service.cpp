/*
 * SPDX-License-Identifier: Apache-2.0
 */
#define LOG_TAG "android.hardware.gatekeeper-service.t545"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "SharedSecret.h"
#include "T545Gatekeeper.h"

using aidl::android::hardware::gatekeeper::T545Gatekeeper;
using aidl::android::hardware::security::sharedsecret::SoftSharedSecret;

int main(int, char** argv) {
    ::android::base::InitLogging(argv, ::android::base::KernelLogger);
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto secret = ndk::SharedRefBase::make<SoftSharedSecret>();
    std::string secret_instance = std::string(SoftSharedSecret::descriptor) + "/gatekeeper";
    auto status = AServiceManager_addService(secret->asBinder().get(), secret_instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    auto gatekeeper = ndk::SharedRefBase::make<T545Gatekeeper>(*secret);
    CHECK(gatekeeper->init());
    std::string gk_instance = std::string(T545Gatekeeper::descriptor) + "/default";
    status = AServiceManager_addService(gatekeeper->asBinder().get(), gk_instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    ABinderProcess_joinThreadPool();
    return -1;
}
