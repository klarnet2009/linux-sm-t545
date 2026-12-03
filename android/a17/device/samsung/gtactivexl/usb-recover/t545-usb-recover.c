/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * t545-usb-recover: lightweight event-driven USB gadget reconnect + dynamic
 * USB runtime-PM daemon for SM-T545 (dwc3@a600000 + s2mm005 PDIC + sm5705).
 *
 * 1) Dynamic USB runtime PM:
 *    BOOT_A1718+ leaves dwc3/USB2 PHY unpinned in stage-1 init so USB can
 *    runtime-suspend on battery. This daemon pins power/control="on" whenever
 *    PC USB VBUS is online (sm5705-usb/online == "1") or OTG host role is
 *    active (role == "host"), and releases back to "auto" when unplugged.
 *
 * 2) Gadget reconnect recovery after host PC sleep/wake:
 *    Watching uevents (typec partner add, sm5705-usb online=1) and POLLPRI on
 *    udc/state, triggers a clean soft_connect bounce (disconnect -> 200ms ->
 *    connect) only when:
 *      - USB role is "device"
 *      - /config/usb_gadget/g1/UDC is non-empty (no active mode switch)
 *      - sm5705-usb/online == "1" (USB host VBUS present, not unplugged or AC)
 *      - udc/state stays != "configured" for 1.5s
 *    Bounded to max 2 retries with a 10s cooldown between attempts.
 */

#define LOG_TAG "t545-usb-recover"

#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <log/log.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UDC_STATE_PATH \
    "/sys/devices/platform/soc@0/a6f8800.usb/a600000.dwc3/udc/a600000.dwc3/state"
#define UDC_SOFT_CONNECT_PATH \
    "/sys/devices/platform/soc@0/a6f8800.usb/a600000.dwc3/udc/a600000.dwc3/soft_connect"
#define USB_ROLE_PATH \
    "/sys/devices/platform/soc@0/a6f8800.usb/a600000.dwc3/usb_role/a600000.dwc3-role-switch/role"
#define GADGET_UDC_PATH "/config/usb_gadget/g1/UDC"
#define USB_ONLINE_PATH \
    "/sys/devices/platform/i2c-gpio-chg/i2c-0/0-0049/power_supply/sm5705-usb/online"

static const char *const kUsbRpmPaths[] = {
    "/sys/devices/platform/soc@0/a6f8800.usb/power/control",
    "/sys/devices/platform/soc@0/a6f8800.usb/a600000.dwc3/power/control",
    "/sys/devices/platform/soc@0/88e2000.phy/power/control",
};

#define GRACE_MS 1500
#define BOUNCE_MS 200
#define COOLDOWN_MS 10000
#define MAX_RETRIES 2

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool read_trimmed_fd(int fd, char *buf, size_t sz) {
    if (lseek(fd, 0, SEEK_SET) < 0) return false;
    ssize_t n = read(fd, buf, sz - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    return true;
}

static bool read_trimmed_file(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = read_trimmed_fd(fd, buf, sz);
    close(fd);
    return ok;
}

static bool write_str_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("open(%s) failed: %s", path, strerror(errno));
        return false;
    }
    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    int err = errno;
    close(fd);
    if (n != (ssize_t)len) {
        ALOGW("write(%s, %s) failed: %s", path, val, strerror(err));
        return false;
    }
    return true;
}

static void set_usb_rpm(bool keep_awake) {
    const char *mode = keep_awake ? "on" : "auto";
    for (size_t i = 0; i < sizeof(kUsbRpmPaths) / sizeof(kUsbRpmPaths[0]); i++) {
        write_str_file(kUsbRpmPaths[i], mode);
    }
}

static bool should_keep_usb_awake(void) {
    char buf[64];
    if (read_trimmed_file(USB_ONLINE_PATH, buf, sizeof(buf)) && strcmp(buf, "1") == 0) {
        return true;
    }
    if (read_trimmed_file(USB_ROLE_PATH, buf, sizeof(buf)) && strcmp(buf, "host") == 0) {
        return true;
    }
    return false;
}

static void sync_usb_rpm(int *last_awake, bool force) {
    bool awake = should_keep_usb_awake();
    if (force || *last_awake != (int)awake) {
        set_usb_rpm(awake);
        ALOGI("usb runtime PM -> %s", awake ? "on" : "auto");
        *last_awake = (int)awake;
    }
}

static bool guards_ok(void) {
    char buf[64];
    if (!read_trimmed_file(USB_ROLE_PATH, buf, sizeof(buf)) || strcmp(buf, "device") != 0) {
        return false;
    }
    if (!read_trimmed_file(GADGET_UDC_PATH, buf, sizeof(buf)) || buf[0] == '\0') {
        return false;
    }
    if (!read_trimmed_file(USB_ONLINE_PATH, buf, sizeof(buf)) || strcmp(buf, "1") != 0) {
        return false;
    }
    return true;
}

static void parse_uevent(const char *buf, ssize_t len, bool *is_rpm_evt, bool *is_recover_trigger) {
    const char *action = NULL;
    const char *subsystem = NULL;
    const char *devtype = NULL;
    const char *devpath = NULL;
    const char *ps_name = NULL;
    const char *ps_online = NULL;

    *is_rpm_evt = false;
    *is_recover_trigger = false;

    ssize_t pos = 0;
    while (pos < len) {
        const char *line = buf + pos;
        size_t slen = strnlen(line, (size_t)(len - pos));
        if (strncmp(line, "ACTION=", 7) == 0) action = line + 7;
        else if (strncmp(line, "SUBSYSTEM=", 10) == 0) subsystem = line + 10;
        else if (strncmp(line, "DEVTYPE=", 8) == 0) devtype = line + 8;
        else if (strncmp(line, "DEVPATH=", 8) == 0) devpath = line + 8;
        else if (strncmp(line, "POWER_SUPPLY_NAME=", 18) == 0) ps_name = line + 18;
        else if (strncmp(line, "POWER_SUPPLY_ONLINE=", 20) == 0) ps_online = line + 20;
        pos += (ssize_t)slen + 1;
    }

    if (!subsystem) return;

    if (strcmp(subsystem, "typec") == 0 || strcmp(subsystem, "usb_role") == 0) {
        *is_rpm_evt = true;
        if (strcmp(subsystem, "typec") == 0 && action && strcmp(action, "add") == 0) {
            if ((devtype && strcmp(devtype, "typec_partner") == 0) ||
                (devpath && strstr(devpath, "partner") != NULL)) {
                *is_recover_trigger = true;
            }
        }
        return;
    }

    if (strcmp(subsystem, "power_supply") == 0) {
        if ((ps_name && strcmp(ps_name, "sm5705-usb") == 0) ||
            (devpath && strstr(devpath, "sm5705-usb") != NULL)) {
            *is_rpm_evt = true;
            if (ps_online && strcmp(ps_online, "1") == 0) {
                *is_recover_trigger = true;
            }
        }
    }
}

static int open_uevent_socket(void) {
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    struct sockaddr_nl addr;
    memset(&addr, 0, sizeof(addr));
    addr.nl_family = AF_NETLINK;
    addr.nl_pid = 0;
    addr.nl_groups = 1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void arm_deadline(int64_t *deadline_ms, int64_t last_bounce_ms, int retries) {
    if (retries >= MAX_RETRIES) return;
    int64_t now = now_ms();
    int64_t earliest = now + GRACE_MS;
    if (last_bounce_ms > 0 && last_bounce_ms + COOLDOWN_MS > earliest) {
        earliest = last_bounce_ms + COOLDOWN_MS;
    }
    if (*deadline_ms == 0 || earliest < *deadline_ms) {
        *deadline_ms = earliest;
    }
}

int main(void) {
    int last_awake = -1;
    /* Apply dynamic USB runtime PM immediately at startup before dwc3 can autosuspend. */
    sync_usb_rpm(&last_awake, true);

    int uevent_fd = open_uevent_socket();
    if (uevent_fd < 0) {
        ALOGE("open_uevent_socket failed: %s", strerror(errno));
        return 1;
    }

    int state_fd = -1;
    for (int i = 0; i < 30 && state_fd < 0; i++) {
        state_fd = open(UDC_STATE_PATH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (state_fd < 0) usleep(500000);
    }
    if (state_fd < 0) {
        ALOGE("open(%s) failed: %s", UDC_STATE_PATH, strerror(errno));
        close(uevent_fd);
        return 1;
    }

    sync_usb_rpm(&last_awake, false);

    char state[64] = {0};
    read_trimmed_fd(state_fd, state, sizeof(state));
    ALOGI("started (initial udc state='%s', usb_rpm='%s')", state,
          last_awake == 1 ? "on" : "auto");

    int64_t deadline_ms = 0;
    int64_t last_bounce_ms = 0;
    int64_t ignore_until_ms = 0;
    int retries = 0;

    if (strcmp(state, "configured") != 0 && guards_ok()) {
        arm_deadline(&deadline_ms, last_bounce_ms, retries);
    }

    struct pollfd pfds[2];
    pfds[0].fd = uevent_fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = state_fd;
    pfds[1].events = POLLPRI | POLLERR;

    char ubuf[4096];
    for (;;) {
        int timeout = -1;
        if (deadline_ms > 0) {
            int64_t rem = deadline_ms - now_ms();
            timeout = rem > 0 ? (int)(rem > 60000 ? 60000 : rem) : 0;
        }

        int ret = poll(pfds, 2, timeout);
        if (ret < 0) {
            if (errno == EINTR) continue;
            ALOGE("poll failed: %s", strerror(errno));
            usleep(200000);
            continue;
        }

        int64_t now = now_ms();

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                ssize_t n = recv(uevent_fd, ubuf, sizeof(ubuf) - 1, MSG_DONTWAIT);
                if (n <= 0) break;
                ubuf[n] = '\0';
                bool is_rpm_evt = false;
                bool is_recover_trigger = false;
                parse_uevent(ubuf, n, &is_rpm_evt, &is_recover_trigger);
                if (is_rpm_evt) {
                    sync_usb_rpm(&last_awake, false);
                }
                if (now >= ignore_until_ms && is_recover_trigger) {
                    retries = 0;
                    if (read_trimmed_fd(state_fd, state, sizeof(state)) &&
                        strcmp(state, "configured") != 0 && guards_ok()) {
                        ALOGI("trigger uevent while udc state='%s'; arming recovery", state);
                        arm_deadline(&deadline_ms, last_bounce_ms, retries);
                    }
                }
            }
        }

        if (pfds[1].revents & (POLLPRI | POLLERR)) {
            sync_usb_rpm(&last_awake, false);
            if (read_trimmed_fd(state_fd, state, sizeof(state))) {
                if (strcmp(state, "configured") == 0) {
                    if (deadline_ms != 0 || retries != 0) {
                        ALOGI("udc reached configured; clearing recovery state");
                    }
                    deadline_ms = 0;
                    retries = 0;
                } else if (now >= ignore_until_ms) {
                    if (guards_ok()) {
                        arm_deadline(&deadline_ms, last_bounce_ms, retries);
                    } else {
                        /* Cable removed, host role, or gadget UDC cleared for mode switch. */
                        deadline_ms = 0;
                    }
                }
            }
        }

        if (deadline_ms > 0 && now_ms() >= deadline_ms) {
            deadline_ms = 0;
            if (!read_trimmed_fd(state_fd, state, sizeof(state)) ||
                strcmp(state, "configured") == 0) {
                retries = 0;
                continue;
            }
            if (!guards_ok()) {
                sync_usb_rpm(&last_awake, false);
                continue;
            }
            if (retries >= MAX_RETRIES) {
                continue;
            }

            /* Keep USB awake across soft_connect bounce so dwc3 never re-suspends mid-enum. */
            set_usb_rpm(true);
            last_awake = 1;

            retries++;
            ALOGW("udc stuck in '%s' (role=device, g1 bound, vbus=1); "
                  "bouncing soft_connect (attempt %d/%d)",
                  state, retries, MAX_RETRIES);
            if (write_str_file(UDC_SOFT_CONNECT_PATH, "disconnect")) {
                usleep(BOUNCE_MS * 1000);
                /* Re-check g1/UDC before reconnecting so we never race a mode switch. */
                char udc_buf[64];
                if (read_trimmed_file(GADGET_UDC_PATH, udc_buf, sizeof(udc_buf)) &&
                    udc_buf[0] != '\0') {
                    write_str_file(UDC_SOFT_CONNECT_PATH, "connect");
                }
            }
            last_bounce_ms = now_ms();
            ignore_until_ms = last_bounce_ms + 500;
            /* Consume any sysfs_notify generated by our own bounce. */
            read_trimmed_fd(state_fd, state, sizeof(state));
            if (strcmp(state, "configured") != 0 && retries < MAX_RETRIES && guards_ok()) {
                arm_deadline(&deadline_ms, last_bounce_ms, retries);
            }
        }
    }
    return 0;
}
