// SPDX-License-Identifier: Apache-2.0
// T545 Radio HAL — android.hardware.radio-service.t545 entrypoint
#define LOG_TAG "t545-radio-service"

#include "RadioConfig.h"
#include "RadioModem.h"
#include "RadioNetwork.h"
#include "RadioSim.h"

#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <log/log.h>
#include <t545radio/qmi_core.h>
#include <t545radio/radio_slot_context.h>

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace t545::radio {

namespace {

void registerService(const std::shared_ptr<ndk::ICInterface>& hal, const std::string& instance,
                     std::vector<std::shared_ptr<ndk::ICInterface>>& keepalive) {
    if (!hal) {
        ALOGE("Null HAL object for %s", instance.c_str());
        return;
    }
    keepalive.push_back(hal);
    const binder_status_t st = AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", instance.c_str(), st);
        std::abort();
    }
    ALOGI("Published %s", instance.c_str());
}

}  // namespace

}  // namespace t545::radio

int main() {
    using namespace t545::radio;

    ALOGI("SM-T545 AIDL V4 Radio HAL starting");
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto hub = qmi::QmiHub::create();
    if (!hub || !hub->start()) {
        ALOGE("Failed to start QmiHub");
        return EXIT_FAILURE;
    }

    auto ctx = std::make_shared<RadioSlotContext>(hub);
    std::vector<std::shared_ptr<ndk::ICInterface>> hals;

    // Module A — Core telephony HALs
    registerService(ndk::SharedRefBase::make<RadioConfig>(ctx),
                    "android.hardware.radio.config.IRadioConfig/default", hals);
    registerService(ndk::SharedRefBase::make<RadioModem>(ctx),
                    "android.hardware.radio.modem.IRadioModem/slot1", hals);
    registerService(ndk::SharedRefBase::make<RadioSim>(ctx),
                    "android.hardware.radio.sim.IRadioSim/slot1", hals);
    registerService(ndk::SharedRefBase::make<RadioNetwork>(ctx),
                    "android.hardware.radio.network.IRadioNetwork/slot1", hals);

    // Module B — Data + SMS HALs
    registerService(createRadioData(ctx),
                    "android.hardware.radio.data.IRadioData/slot1", hals);
    registerService(createRadioMessaging(ctx),
                    "android.hardware.radio.messaging.IRadioMessaging/slot1", hals);

    // Module C — CSFB Voice HAL
    registerService(createRadioVoice(ctx),
                    "android.hardware.radio.voice.IRadioVoice/slot1", hals);

    ALOGI("SM-T545 AIDL V4 Radio HAL operational (7 services registered)");
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
