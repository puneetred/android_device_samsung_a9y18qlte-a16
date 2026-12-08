#include <errno.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <android/log.h>

#define LOG_TAG "a9_diag_router"
#define DIAG_SVC_ID 0x1001U

static const uint32_t kInstances[] = {
    0, 2, 4,       /* Modem: CNTL, DATA, DCI */
    64, 66, 68,    /* LPASS/ADSP: CNTL, DATA, DCI */
    256, 258, 260, /* CDSP: CNTL, DATA, DCI */
};

#define NUM_ENDPOINTS ((int)(sizeof(kInstances) / sizeof(kInstances[0])))

static int open_diag_endpoint(uint32_t svc, uint32_t inst) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "socket(AF_QIPCRTR) failed for inst=%u: %s", inst, strerror(errno));
        return -1;
    }

    struct sockaddr_qrtr sq;
    socklen_t len = sizeof(sq);
    memset(&sq, 0, sizeof(sq));
    if (getsockname(fd, (struct sockaddr *)&sq, &len) < 0 ||
        bind(fd, (struct sockaddr *)&sq, sizeof(sq)) < 0 ||
        getsockname(fd, (struct sockaddr *)&sq, &len) < 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "bind/getsockname failed for inst=%u: %s", inst, strerror(errno));
        close(fd);
        return -1;
    }

    struct sockaddr_qrtr ns;
    memset(&ns, 0, sizeof(ns));
    ns.sq_family = AF_QIPCRTR;
    ns.sq_node = sq.sq_node;
    ns.sq_port = QRTR_PORT_CTRL;

    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_SERVER;
    pkt.server.service = svc;
    pkt.server.instance = inst;
    pkt.server.node = sq.sq_node;
    pkt.server.port = sq.sq_port;

    if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ns, sizeof(ns)) < 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG,
                            "NEW_SERVER failed for svc=%u inst=%u: %s", svc, inst, strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

int main(void) {
    struct pollfd pfds[NUM_ENDPOINTS];
    int opened = 0;

    for (int i = 0; i < NUM_ENDPOINTS; i++) {
        pfds[i].fd = open_diag_endpoint(DIAG_SVC_ID, kInstances[i]);
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
        if (pfds[i].fd >= 0) opened++;
    }

    __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                        "Registered %d/%d QRTR diag endpoints (svc=0x%x)",
                        opened, NUM_ENDPOINTS, DIAG_SVC_ID);
    if (opened == 0) return 1;

    uint8_t buf[8192];
    for (;;) {
        int rc = poll(pfds, NUM_ENDPOINTS, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "poll failed: %s", strerror(errno));
            return 1;
        }
        for (int i = 0; i < NUM_ENDPOINTS; i++) {
            if (pfds[i].fd < 0 || !(pfds[i].revents & POLLIN)) continue;
            struct sockaddr_qrtr src;
            socklen_t slen = sizeof(src);
            ssize_t n = recvfrom(pfds[i].fd, buf, sizeof(buf), MSG_DONTWAIT,
                                 (struct sockaddr *)&src, &slen);
            (void)n;
        }
    }
    return 0;
}
