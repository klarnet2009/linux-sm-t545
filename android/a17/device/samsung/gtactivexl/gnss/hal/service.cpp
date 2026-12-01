// SPDX-License-Identifier: Apache-2.0
// T545: GNSS HAL service (AIDL IGnss/default over the modem's QMI LOC service).
#define LOG_TAG "t545-gnss"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Gnss.h"

using aidl::android::hardware::gnss::Gnss;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();

    std::shared_ptr<Gnss> gnss = ndk::SharedRefBase::make<Gnss>();
    const std::string instance = std::string(Gnss::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(gnss->asBinder().get(), instance.c_str()), STATUS_OK);

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // not reached
}
