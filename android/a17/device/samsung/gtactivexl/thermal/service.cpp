// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "android.hardware.thermal-service.t545"

#include "Thermal.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::thermal::impl::t545::Thermal;

int main() {
    android::base::SetDefaultTag(LOG_TAG);
    ABinderProcess_setThreadPoolMaxThreadCount(2);

    auto thermal = ndk::SharedRefBase::make<Thermal>();
    const std::string instance = std::string(Thermal::descriptor) + "/default";
    binder_status_t status =
            AServiceManager_addService(thermal->asBinder().get(), instance.c_str());
    CHECK(status == STATUS_OK) << "Failed to register " << instance;

    LOG(INFO) << "Registered " << instance;
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
