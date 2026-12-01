// SPDX-License-Identifier: Apache-2.0
// T545: list the QMI services registered with the kernel QRTR name service (debug tool, not shipped)
#include <linux/qrtr.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int main(void) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_qrtr sq; socklen_t sl = sizeof(sq);
    if (getsockname(fd, (struct sockaddr*)&sq, &sl)) { perror("getsockname"); return 1; }
    struct qrtr_ctrl_pkt pkt; memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    sq.sq_port = QRTR_PORT_CTRL;
    if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr*)&sq, sizeof(sq)) < 0) { perror("sendto"); return 1; }
    struct timeval tv = {1, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    printf("service version instance node port\n");
    for (;;) {
        ssize_t n = recv(fd, &pkt, sizeof(pkt), 0);
        if (n < (ssize_t)sizeof(pkt) || pkt.cmd != QRTR_TYPE_NEW_SERVER) break;
        if (!pkt.server.service && !pkt.server.instance && !pkt.server.node && !pkt.server.port) break;
        printf("%7u %7u %8u %4u %4u\n", pkt.server.service, pkt.server.instance & 0xff, pkt.server.instance >> 8, pkt.server.node, pkt.server.port);
    }
    return 0;
}
