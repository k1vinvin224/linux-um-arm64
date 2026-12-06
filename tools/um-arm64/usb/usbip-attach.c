// usbip-attach.c - minimal USB/IP client for Podroid's usbipd.
//
// Alpine ships no usbip userspace, and the full usbip-utils need libudev.
// This tool only has to talk to podroid-usbipd, which always exports exactly
// one device on busid "1-1": connect, run the OP_REQ_IMPORT handshake (which
// switches usbipd into its URB data plane), then hand the socket to the
// guest's vhci via its sysfs attach attribute - the same interface the stock
// `usbip attach` uses (drivers/usb/usbip/vhci_sysfs.c attach_store:
// "<port> <sockfd> <devid> <speed>").
//
// usage: usbip-attach [-r host] [-p port] [-b busid]
//   host defaults to 10.0.2.2 (SLIRP's alias for the Android host), port to
//   3240, busid to 1-1 (the only busid podroid-usbipd ever answers with).

#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/stat.h>
#include <unistd.h>

#define USBIP_VERSION 0x0111
#define OP_REQ_IMPORT 0x8003
#define OP_REP_IMPORT 0x0003
#define WIRE_DEV_SIZE 312   // path[256] + busid[32] + 12 + 6 + 6

static int recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int send_all_retry(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)r;
    }
    return 0;
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// First vhci controller; CONFIG_USBIP_VHCI_NR_HCS=1 in Podroid's kernel.
#define VHCI_SYSFS "/sys/devices/platform/vhci_hcd.0"
#define MAX_PORTS  15          // CONFIG_USBIP_VHCI_HC_PORTS range is 1..15

static int try_attach(int sock, uint32_t devid, uint32_t speed, uint32_t port) {
    char path[256], buf[80];
    snprintf(path, sizeof(path), VHCI_SYSFS "/attach");
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "usbip-attach: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    snprintf(buf, sizeof(buf), "%u %d %u %u", port, sock, devid, speed);
    ssize_t w = write(fd, buf, strlen(buf));
    close(fd);
    if (w < 0) {
        // -EBUSY (port taken) and -EINVAL (bad args) are expected in the
        // port search; anything else is worth reporting.
        if (errno != EBUSY)
            fprintf(stderr, "usbip-attach: attach port %u: %s\n", port, strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *host = "10.0.2.2";
    const char *busid = "1-1";
    int tcp_port = 3240;
    int opt;
    while ((opt = getopt(argc, argv, "r:p:b:")) != -1) {
        switch (opt) {
        case 'r': host = optarg; break;
        case 'p': tcp_port = atoi(optarg); break;
        case 'b': busid = optarg; break;
        default:
            fprintf(stderr, "usage: usbip-attach [-r host] [-p port] [-b busid]\n");
            return 1;
        }
    }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)tcp_port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        fprintf(stderr, "usbip-attach: bad host %s\n", host);
        return 1;
    }
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        fprintf(stderr, "usbip-attach: connect %s:%d: %s\n", host, tcp_port, strerror(errno));
        return 1;
    }

    /* vhci inherits this socket; without NODELAY every small PDU waits for
     * the previous one to be ACKed. */
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    // OP_REQ_IMPORT: version u16, code u16, status u32 (big-endian) + busid[32]
    uint8_t req[8 + 32];
    req[0] = USBIP_VERSION >> 8; req[1] = USBIP_VERSION & 0xff;
    req[2] = OP_REQ_IMPORT >> 8; req[3] = OP_REQ_IMPORT & 0xff;
    memset(req + 4, 0, 4);
    memset(req + 8, 0, 32);
    memcpy(req + 8, busid, strnlen(busid, 31));
    if (send_all_retry(s, req, sizeof(req)) < 0) {
        perror("usbip-attach: send");
        return 1;
    }

    uint8_t rep[8 + WIRE_DEV_SIZE];
    if (recv_all(s, rep, sizeof(rep)) < 0) {
        fprintf(stderr, "usbip-attach: usbipd closed the connection\n");
        return 1;
    }
    if (rep[2] != OP_REP_IMPORT >> 8 || rep[3] != (OP_REP_IMPORT & 0xff)) {
        fprintf(stderr, "usbip-attach: unexpected op 0x%02x%02x\n", rep[2], rep[3]);
        return 1;
    }
    uint32_t status = be32(rep + 4);
    if (status != 0) {
        fprintf(stderr, "usbip-attach: usbipd refused import (status %u)\n", status);
        return 1;
    }
    const uint8_t *dev = rep + 8;
    uint32_t busnum = be32(dev + 288);
    uint32_t devnum = be32(dev + 292);
    uint32_t speed  = be32(dev + 296);
    uint32_t devid  = (busnum << 16) | devnum;
    printf("usbip-attach: importing %s (%02x%02x:%02x%02x) speed=%u devid=%08x\n",
           busid, dev[300], dev[301], dev[302], dev[303], speed, devid);

    // Kernel now owns the socket; try ports 0..MAX_PORTS-1 for a free one.
    for (uint32_t port = 0; port < MAX_PORTS; port++) {
        if (try_attach(s, devid, speed, port) == 0) {
            printf("usbip-attach: attached on vhci port %u\n", port);
            // Close our copy: the kernel holds its own socket reference.
            close(s);
            return 0;
        }
    }
    fprintf(stderr, "usbip-attach: no free vhci port\n");
    return 1;
}
