// Copyright 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// t545: HIDL @1.2 variant of the V4L2 Codec2 service (the LOS23/A16 one), registered as instance "default1".
// The platform's Codec2 client stays on HIDL (media.c2.hal.selection unset, vendor API 28), so an AIDL-only
// store is invisible to it. "default1" (matrix regex default[0-9]*) keeps "default" free, as on the A16 image.

#define LOG_TAG "android.hardware.media.c2@1.2-service-v4l2"

#include <C2Component.h>
#include <codec2/hidl/1.2/ComponentStore.h>
#include <hidl/HidlTransportSupport.h>
#include <log/log.h>
#include <minijail.h>

#include <v4l2_codec2/v4l2/V4L2ComponentStore.h>

// Absolute on-device path of the prebuilt_etc module "android.hardware.media.c2-default-seccomp_policy".
static constexpr char kBaseSeccompPolicyPath[] =
        "/vendor/etc/seccomp_policy/"
        "android.hardware.media.c2-default-seccomp_policy";

// Additional seccomp permissions (installed by the device tree).
static constexpr char kExtSeccompPolicyPath[] =
        "/vendor/etc/seccomp_policy/"
        "android.hardware.media.c2-extended-seccomp_policy";

int main(int /* argc */, char** /* argv */) {
    ALOGD("Service starting...");

    signal(SIGPIPE, SIG_IGN);
    android::SetUpMinijail(kBaseSeccompPolicyPath, kExtSeccompPolicyPath);

    // Extra threads may be needed to handle a stacked IPC sequence that
    // contains alternating binder and hwbinder calls. (See b/35283480.)
    android::hardware::configureRpcThreadpool(16, true /* callerWillJoin */);

    {
        using namespace ::android::hardware::media::c2::V1_2;
        android::sp<IComponentStore> store =
                new utils::ComponentStore(android::V4L2ComponentStore::Create());
        if (store == nullptr) {
            ALOGE("Cannot create Codec2's IComponentStore service.");
        } else if (store->registerAsService("default1") != android::OK) {
            ALOGE("Cannot register Codec2's IComponentStore service.");
        } else {
            ALOGI("Codec2's IComponentStore service created.");
        }
    }

    android::hardware::joinRpcThreadpool();
    ALOGD("Service shutdown.");
    return 0;
}
