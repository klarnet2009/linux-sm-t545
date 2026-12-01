// SPDX-License-Identifier: Apache-2.0
// T545 vibrator check without a person: accelerometer magnitude spread with the motor off, then on.
// usage: t545_vibtest [ms] [mode]   mode "sysfs" (default) writes /sys/class/timed_output/vibrator/enable,
//        mode "none" only samples (no vibration; for an external trigger such as "cmd vibrator_manager").
// Run as root (adbd root). Prints samples, rate and the standard deviation of |a| per window.
#include <android/looper.h>
#include <android/sensor.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <vector>

static double now_s() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void collect(ASensorEventQueue* q, double secs, std::vector<double>* mags) {
    double end = now_s() + secs;
    ASensorEvent ev[32];
    while (now_s() < end) {
        ALooper_pollOnce(50, nullptr, nullptr, nullptr);
        ssize_t n;
        while ((n = ASensorEventQueue_getEvents(q, ev, 32)) > 0) {
            for (ssize_t i = 0; i < n; i++) {
                if (ev[i].type != ASENSOR_TYPE_ACCELEROMETER) continue;
                const float* v = ev[i].acceleration.v;
                mags->push_back(std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]));
            }
        }
    }
}

static void report(const char* name, const std::vector<double>& m, double secs) {
    if (m.empty()) {
        printf("%s: no samples\n", name);
        return;
    }
    double sum = 0, sq = 0;
    for (double x : m) sum += x;
    double mean = sum / m.size();
    for (double x : m) sq += (x - mean) * (x - mean);
    printf("%s: %zu samples (%.0f Hz), mean %.4f m/s2, stddev %.5f m/s2\n", name, m.size(), m.size() / secs, mean,
           std::sqrt(sq / m.size()));
}

int main(int argc, char** argv) {
    int ms = argc > 1 ? atoi(argv[1]) : 1500;
    const char* mode = argc > 2 ? argv[2] : "sysfs";
    double secs = ms / 1000.0;
    ASensorManager* sm = ASensorManager_getInstanceForPackage("org.t545.vibtest");
    const ASensor* acc = ASensorManager_getDefaultSensor(sm, ASENSOR_TYPE_ACCELEROMETER);
    if (!acc) {
        printf("no accelerometer\n");
        return 1;
    }
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ASensorEventQueue* q = ASensorManager_createEventQueue(sm, looper, 1, nullptr, nullptr);
    int period = ASensor_getMinDelay(acc);
    if (period < 5000) period = 5000;  // 200 Hz without HIGH_SAMPLING_RATE_SENSORS
    if (ASensorEventQueue_registerSensor(q, acc, period, 0) < 0) {
        printf("register failed\n");
        return 1;
    }
    std::vector<double> warm, off, on, after;
    collect(q, 0.5, &warm);  // sensor start-up
    collect(q, secs, &off);
    if (!strcmp(mode, "sysfs")) {
        FILE* f = fopen("/sys/class/timed_output/vibrator/enable", "w");
        if (!f) {
            printf("cannot open enable\n");
            return 1;
        }
        fprintf(f, "%d\n", ms);
        fclose(f);
    }
    collect(q, secs, &on);
    collect(q, secs, &after);
    report("off   ", off, secs);
    report("on    ", on, secs);
    report("after ", after, secs);
    ASensorEventQueue_disableSensor(q, acc);
    ASensorManager_destroyEventQueue(sm, q);
    return 0;
}
