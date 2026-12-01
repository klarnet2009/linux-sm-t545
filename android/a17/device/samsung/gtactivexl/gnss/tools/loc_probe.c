// SPDX-License-Identifier: Apache-2.0
// T545: QMI LOC probe (debug tool, not shipped). Prints message ids, TLV types/lengths and satellite
// C/N0 only: never position values or NMEA text.
// usage: t545-loc-probe [seconds]
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int fd; static struct sockaddr_qrtr loc; static uint16_t txn = 1;

static int lookup(void) {
    struct sockaddr_qrtr sq; socklen_t sl = sizeof(sq);
    getsockname(fd, (struct sockaddr*)&sq, &sl);
    struct qrtr_ctrl_pkt pkt; memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = 16;
    sq.sq_port = QRTR_PORT_CTRL;
    sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr*)&sq, sizeof(sq));
    for (;;) {
        ssize_t n = recv(fd, &pkt, sizeof(pkt), 0);
        if (n < (ssize_t)sizeof(pkt) || pkt.cmd != QRTR_TYPE_NEW_SERVER || !pkt.server.service) return -1;
        loc.sq_family = AF_QIPCRTR; loc.sq_node = pkt.server.node; loc.sq_port = pkt.server.port;
        printf("LOC service at node %u port %u version %u\n", loc.sq_node, loc.sq_port, pkt.server.instance & 0xff);
        return 0;
    }
}
static void req(uint16_t msg, const uint8_t* tlv, uint16_t len) {
    uint8_t b[512]; b[0] = 0; memcpy(b + 1, &txn, 2); memcpy(b + 3, &msg, 2); memcpy(b + 5, &len, 2);
    if (len) memcpy(b + 7, tlv, len);
    txn++;
    if (sendto(fd, b, 7 + len, 0, (struct sockaddr*)&loc, sizeof(loc)) < 0) perror("sendto");
}
static uint8_t* put(uint8_t* p, uint8_t t, const void* v, uint16_t l) { *p++ = t; memcpy(p, &l, 2); p += 2; memcpy(p, v, l); return p + l; }

int main(int argc, char** argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 120;
    fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct timeval tv = {1, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (lookup()) { printf("no LOC service\n"); return 1; }
    uint8_t t[128], *p; uint32_t u32; uint64_t u64; uint8_t u8;
    u32 = 2; p = put(t, 0x01, &u32, 4); req(0x0020, t, p - t);          // INFORM_CLIENT_REVISION
    req(0x003B, NULL, 0);                                                // GET_ENGINE_LOCK
    req(0x004B, NULL, 0);                                                // GET_OPERATION_MODE
    u64 = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x183; p = put(t, 0x01, &u64, 8); req(0x0021, t, p - t); // REG_EVENTS
    if (argc > 3) {                                                      // INJECT_UTC_TIME (aiding, not a setting)
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        u64 = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; p = put(t, 0x01, &u64, 8);
        u32 = 100; p = put(p, 0x02, &u32, 4); req(0x0038, t, p - t);
    }
    u8 = 1; p = put(t, 0x01, &u8, 1);
    u32 = 1; p = put(p, 0x10, &u32, 4); u32 = 3; p = put(p, 0x11, &u32, 4);
    u32 = 1; p = put(p, 0x12, &u32, 4); u32 = 1000; p = put(p, 0x13, &u32, 4);
    req(0x0022, t, p - t);                                               // START
    time_t end = time(NULL) + secs; int nsv = 0, npos = 0;
    while (time(NULL) < end) {
        uint8_t b[8192]; struct sockaddr_qrtr from; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(fd, b, sizeof(b), 0, (struct sockaddr*)&from, &fl);
        if (n < 7 || from.sq_port == QRTR_PORT_CTRL) continue;
        uint16_t msg, len; memcpy(&msg, b + 3, 2); memcpy(&len, b + 5, 2);
        static int nnmea; int quiet = (msg == 0x0025 && nsv++ % 10) || (msg == 0x0024 && npos++ % 10) || (msg == 0x0026 && nnmea++ % 40 > 3 && memcmp(b + 10 + 3, "GSV", 3));
        if (!quiet) printf("%s msg 0x%04x len %u:", b[0] == 2 ? "RESP" : b[0] == 4 ? "IND " : "??? ", msg, len);
        for (uint8_t* q = b + 7; q + 3 <= b + n;) {
            uint8_t ty = q[0]; uint16_t l; memcpy(&l, q + 1, 2); uint8_t* v = q + 3; q = v + l;
            if (quiet) continue;
            printf(" [%02x:%u", ty, l);
            int pos = msg == 0x0024;
            if (ty == 0x02 && b[0] == 2 && l == 4) { uint16_t r, e; memcpy(&r, v, 2); memcpy(&e, v + 2, 2); printf(" result=%u err=%u", r, e); }
            else if ((!pos || ty == 0x01) && l == 4) { memcpy(&u32, v, 4); printf(" =%u", u32); }
            else if ((!pos || ty == 0x02) && l == 1) printf(" =%u", v[0]);
            else if (msg == 0x0026 && ty == 0x01) {   // NMEA: sentence type only, plus sats in view for GSV
                char h[8] = {0}; memcpy(h, v, l < 6 ? l : 6); printf(" %s", h);
                // PQWM1 is the Qualcomm RF/measurement engine status sentence (no position in it)
                if (l > 6 && !memcmp(v, "$PQWM1", 6)) printf(" %.*s", l - 2, v);
                if (l > 12 && !memcmp(v + 3, "GSV", 3)) { int c = 0; for (int i = 0; i < l; i++) { if (v[i] == ',' && ++c == 3) { printf(" inView=%.2s", v + i + 1); break; } } }
            }
            else if (msg == 0x0026) { }
            else if (pos && ty == 0x12 && l == 4) { float f; memcpy(&f, v, 4); printf(" horUnc=%.0fm", f); }
            else if (msg == 0x0025 && ty == 0x10 && l >= 1) {
                int cnt = v[0]; printf(" svCount=%d recSize=%d:", cnt, cnt ? (l - 1) / cnt : 0);
                for (int i = 0; i < cnt && (l - 1) / cnt == 28; i++) {
                    uint8_t* s = v + 1 + i * 28; uint32_t sys, st, vm; uint16_t id; float snr; memcpy(&vm, s, 4);
                    memcpy(&sys, s + 4, 4); memcpy(&id, s + 8, 2); memcpy(&st, s + 11, 4); memcpy(&snr, s + 24, 4);
                    printf(" %u/%u/st%u/%.0f/v%x/i%x", sys, id, st, snr, vm, s[15]);
                }
            }
            printf("]");
        }
        if (!quiet) { printf("\n"); fflush(stdout); }
    }
    u8 = 1; p = put(t, 0x01, &u8, 1); req(0x0023, t, p - t);             // STOP
    usleep(300000);
    printf("done: %d sv reports, %d position reports\n", nsv, npos);
    return 0;
}
