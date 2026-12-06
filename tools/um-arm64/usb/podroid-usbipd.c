// podroid-usbipd.c - USB/IP server backed by an Android UsbManager-granted fd.
//
// The UML guest runs usbip-vhci. This process listens on TCP 127.0.0.1:3240 so
// the guest's stock `usbip attach -r 10.0.2.2` works unchanged (SLIRP maps
// 10.0.2.2 to the host's loopback). The real USB device is never opened by
// path - Android gives us an already-open usbdevfs fd over SCM_RIGHTS on the
// control unix socket named on the command line. Everything the guest asks for
// is translated to USBDEVFS_* ioctls on that fd.
//
// Protocol references, verified against the pinned tree
// (zalexdev/linux-um-arm64 @ 32e5e10b8):
//   drivers/usb/usbip/usbip_common.h   - usbip_header wire structs
//   include/uapi/linux/usbip.h         - USBIP_URB_* wire flag values
//   tools/usb/usbip/src/usbip_network.h - op_common, OP_REQ_*/OP_REP_*
//   tools/usb/usbip/configure.ac       - USBIP_VERSION 0x00000111
//   tools/usb/usbip/libsrc/usbip_common.h - usbip_usb_device layout
// All multi-byte wire fields are big-endian.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <stddef.h>

// Termux's kernel headers ship an older usbdevice_fs.h; define what's missing.
#ifndef USBDEVFS_DISCONNECT
#define USBDEVFS_DISCONNECT      _IO('U', 22)
#endif
#ifndef USBDEVFS_CLAIMINTERFACE
#define USBDEVFS_CLAIMINTERFACE  _IOR('U', 15, unsigned int)
#endif
#ifndef USBDEVFS_RELEASEINTERFACE
#define USBDEVFS_RELEASEINTERFACE _IOR('U', 16, unsigned int)
#endif
#ifndef USBDEVFS_REAPURBNDELAY
#define USBDEVFS_REAPURBNDELAY   _IOW('U', 13, void *)
#endif
#ifndef USBDEVFS_REAPURB
#define USBDEVFS_REAPURB         _IOW('U', 12, void *)
#endif
#ifndef USBDEVFS_SUBMITURB
#define USBDEVFS_SUBMITURB       _IOR('U', 10, struct usbdevfs_urb)
#endif
#ifndef USBDEVFS_DISCARDURB
#define USBDEVFS_DISCARDURB      _IO('U', 11)
#endif
#ifndef USBDEVFS_GET_SPEED
#define USBDEVFS_GET_SPEED       _IO('U', 31)
#endif
#ifndef USBDEVFS_DISCONNECT_CLAIM
struct usbdevfs_disconnect_claim {
    unsigned int interface;
    unsigned int flags;
    char driver[256];
};
#define USBDEVFS_DISCONNECT_CLAIM _IOR('U', 27, struct usbdevfs_disconnect_claim)
#endif
#ifndef USBDEVFS_DISCONNECT_CLAIM_IF_DRIVER
#define USBDEVFS_DISCONNECT_CLAIM_IF_DRIVER     0x01
#endif
#ifndef USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER
#define USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER 0x02
#endif
#include <sys/un.h>
#include <unistd.h>

#define USBIP_VERSION       0x0111
#define OP_REQ_DEVLIST      0x8005
#define OP_REP_DEVLIST      0x0005
#define OP_REQ_IMPORT       0x8003
#define OP_REP_IMPORT       0x0003
#define ST_OK               0
#define ST_NA               1
#define ST_DEV_BUSY         2
#define ST_DEV_ERR          3
#define ST_NODEV            4
#define ST_ERROR            5

#define USBIP_CMD_SUBMIT    0x0001
#define USBIP_CMD_UNLINK    0x0002
#define USBIP_RET_SUBMIT    0x0003
#define USBIP_RET_UNLINK    0x0004
#define USBIP_DIR_OUT       0x00
#define USBIP_DIR_IN        0x01
#define USBIP_MAX_ISO_PACKETS 1024

#define SYSFS_PATH_MAX      256
#define SYSFS_BUS_ID_SIZE   32

// Kernel URB flags we forward to usbdevfs (same numeric values as the wire).
#define URB_FLAGS_MASK (USBDEVFS_URB_SHORT_NOT_OK | USBDEVFS_URB_ISO_ASAP | USBDEVFS_URB_ZERO_PACKET)

#define MAX_URB_BUF (4u * 1024u * 1024u)
// The kernel reads/writes full usbip_header structs (base 20 + largest union
// member 24) for every pdu type, including RET_SUBMIT and RET_UNLINK - see
// vhci_rx.c / stub_rx.c usbip_recv(..., sizeof(struct usbip_header)).
/* base (20) + cmd_submit (28, including setup[8]); the kernel reads/writes
 * sizeof(struct usbip_header) = 48 for every PDU, not 44. */
#define HDR_SIZE    (20 + 28)

#define die(fmt, ...) do { fprintf(stderr, "usbipd: fatal: " fmt "\n", ##__VA_ARGS__); exit(1); } while (0)
#define loge(fmt, ...) fprintf(stderr, "usbipd: " fmt "\n", ##__VA_ARGS__)
#ifdef USBIPD_DEBUG
#define logd(fmt, ...) fprintf(stderr, "usbipd: debug: " fmt "\n", ##__VA_ARGS__)
#else
#define logd(fmt, ...) do {} while (0)
#endif

static int g_usb_fd = -1;

// Wire structs (all big-endian on the wire; we keep host order and swap fields
// explicitly, mirroring what the kernel's correct_endian helpers do).
struct op_common {
    uint16_t version;
    uint16_t code;
    uint32_t status;
} __attribute__((packed));

struct usbip_usb_device {
    char path[SYSFS_PATH_MAX];
    char busid[SYSFS_BUS_ID_SIZE];
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bConfigurationValue;
    uint8_t bNumConfigurations;
    uint8_t bNumInterfaces;
} __attribute__((packed));

struct usbip_usb_interface {
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t padding;
} __attribute__((packed));

struct usbip_iso_packet_descriptor {
    uint32_t offset;
    uint32_t length;
    uint32_t actual_length;
    uint32_t status;
} __attribute__((packed));

// ---------------------------------------------------------------------------
// byte swapping helpers
// ---------------------------------------------------------------------------

// Store big-endian fields into a wire buffer.
static void st16(void *dst, uint16_t v) { uint16_t t = htons(v); memcpy(dst, &t, 2); }
static void st32(void *dst, uint32_t v) { uint32_t t = htonl(v); memcpy(dst, &t, 4); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// ---------------------------------------------------------------------------
// fd streaming: recv/send with proper partial-read handling
// ---------------------------------------------------------------------------

static int recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t len) {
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

// ---------------------------------------------------------------------------
// usbdevfs plumbing
// ---------------------------------------------------------------------------

// Synchronous control transfer (usbdevfs control URBs complete inline).
static int usb_control(uint8_t requesttype, uint8_t request, uint16_t value,
                       uint16_t index, uint16_t length, void *data) {
    struct usbdevfs_ctrltransfer ct = {
        .bRequestType = requesttype,
        .bRequest = request,
        .wValue = value,
        .wIndex = index,
        .wLength = length,
        .timeout = 5000,
        .data = data,
    };
    return ioctl(g_usb_fd, USBDEVFS_CONTROL, &ct);
}

static int usb_claim_all_interfaces(void) {
    uint8_t cfg[9] = {0};
    if (usb_control(USB_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                    USB_DT_CONFIG << 8, 0, sizeof(cfg), cfg) < 9) {
        loge("GET_DESCRIPTOR(config) failed: %s", strerror(errno));
        return -1;
    }
    uint8_t raw[512];
    uint16_t total = cfg[2] | (cfg[3] << 8);
    if (total > sizeof(raw)) total = sizeof(raw);
    if (usb_control(USB_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                    USB_DT_CONFIG << 8, 0, total, raw) < (int)total) {
        loge("full config read failed: %s", strerror(errno));
        return -1;
    }
    // Walk descriptors; claim every interface (after politely asking any
    // Android-side kernel driver to let go - harmless if none).
    int nif = 0;
    for (uint16_t off = 0; off + 2 <= total;) {
        uint8_t len = raw[off], type = raw[off + 1];
        if (len < 2) break;
        if (type == USB_DT_INTERFACE) {
            uint8_t ifnum = raw[off + 2];
            struct usbdevfs_disconnect_claim dc;

            /* Disconnect whatever host driver owns the interface, then
             * claim it for usbfs.  The old DISCONNECT+CLAIM sequence is a
             * no-op on modern kernels and leaves the endpoint busy, so the
             * first bulk URB fails with EBUSY. */
            memset(&dc, 0, sizeof(dc));
            dc.interface = ifnum;
            dc.flags = 0;
            if (ioctl(g_usb_fd, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0) {
                logd("disconnect_claim if %u failed: %s; trying plain claim",
                     ifnum, strerror(errno));
                if (ioctl(g_usb_fd, USBDEVFS_CLAIMINTERFACE, &ifnum) < 0)
                    logd("claim if %u failed: %s", ifnum, strerror(errno));
            }
            nif++;
        }
        off += len;
    }
    logd("claimed %d interface(s)", nif);
    return nif > 0 ? 0 : -1;
}

// Fill the DEVLIST/IMPORT device block from live descriptors on the fd.
static int fill_device_info(struct usbip_usb_device *u) {
    memset(u, 0, sizeof(*u));
    uint8_t dev[64] = {0};
    int r = usb_control(USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8,
                        0, sizeof(dev), dev);
    if (r < 8) {
        loge("GET_DESCRIPTOR(device) failed: r=%d, %s", r, strerror(errno));
        /* The device re-enumerated and our fd is stale. Exit so the host
         * supervisor can re-request the new node; staying alive would keep
         * the TCP port occupied with a dead fd. */
        if (errno == ENODEV)
            _exit(1);
        return -1;
    }
    snprintf(u->path, sizeof(u->path), "/usbipd/podroid");
    snprintf(u->busid, sizeof(u->busid), "1-1");
    /* bcdUSB is the USB spec version, not the link speed: a 0x0210 (USB 2.1)
     * device fell through to UNKNOWN, and vhci rejects an attach with speed 0.
     * Ask usbfs for the real speed; fall back to bcdUSB if that fails. */
    int sp = ioctl(g_usb_fd, USBDEVFS_GET_SPEED);
    if (sp > 0) {
        u->speed = (uint32_t)sp;
    } else {
        uint16_t bcdUSB = dev[2] | (dev[3] << 8);
        if (bcdUSB >= 0x0300) u->speed = 5;
        else if (bcdUSB >= 0x0200) u->speed = 3;
        else if (bcdUSB >= 0x0110) u->speed = 2;
        else u->speed = 1;
    }
    u->busnum = 1;
    u->devnum = 2;
    u->idVendor = dev[8] | (dev[9] << 8);
    u->idProduct = dev[10] | (dev[11] << 8);
    u->bcdDevice = dev[12] | (dev[13] << 8);
    u->bDeviceClass = dev[4];
    u->bDeviceSubClass = dev[5];
    u->bDeviceProtocol = dev[6];
    u->bConfigurationValue = dev[16];
    u->bNumConfigurations = dev[17];

    uint8_t cfg[9] = {0};
    if (usb_control(USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0,
                    sizeof(cfg), cfg) == 9) {
        uint8_t raw[512];
        uint16_t total = cfg[2] | (cfg[3] << 8);
        if (total > sizeof(raw)) total = sizeof(raw);
        if (usb_control(USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8,
                        0, total, raw) == (int)total) {
            u->bNumInterfaces = raw[4];
        }
    }
    return 0;
}

static void fill_interface_info(struct usbip_usb_interface *ui) {
    memset(ui, 0, sizeof(*ui));
}

// ---------------------------------------------------------------------------
// per-connection state
// ---------------------------------------------------------------------------

struct pending_urb {
    struct usbdevfs_urb *fs;   // alloc'd with trailing iso_frame_desc[]
    uint32_t seqnum;
    uint32_t direction;     // wire direction
    uint8_t *buf;           // transfer buffer (setup+data for control)
    struct wire_iso {
        uint32_t offset, length, actual_length, status;
    } *iso;
    int unlink_pending;     // RET_UNLINK instead of RET_SUBMIT when reaped
    uint32_t unlink_seq;    // the CMD_UNLINK's own seqnum (what the reply echoes)
    struct pending_urb *next;
};

struct conn {
    int sock;
    pthread_mutex_t wr_lock;    // serializes socket writes
    pthread_mutex_t pend_lock;  // guards pending list
    struct pending_urb *pending;
    volatile int shutdown;
};

static void conn_free_pending(struct conn *c) {
    pthread_mutex_lock(&c->pend_lock);
    struct pending_urb *p = c->pending;
    while (p) {
        struct pending_urb *n = p->next;
        free(p->buf);
        free(p->iso);
        free(p->fs);
        free(p);
        p = n;
    }
    c->pending = NULL;
    pthread_mutex_unlock(&c->pend_lock);
}

static struct pending_urb *conn_find(struct conn *c, uint32_t seqnum) {
    struct pending_urb *p;
    pthread_mutex_lock(&c->pend_lock);
    for (p = c->pending; p; p = p->next)
        if (p->seqnum == seqnum) break;
    pthread_mutex_unlock(&c->pend_lock);
    return p;
}

// ---------------------------------------------------------------------------
// completion path (reaper thread)
// ---------------------------------------------------------------------------

static void send_ret_submit(struct conn *c, struct pending_urb *p) {
    uint8_t hdr[HDR_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint8_t *u = hdr + 20;
    st32(hdr + 0, USBIP_RET_SUBMIT);
    st32(hdr + 4, p->seqnum);
    st32(hdr + 8, 0);                  // devid
    st32(hdr + 12, p->direction);
    st32(hdr + 16, p->fs->endpoint & 0x0f);
    st32(u + 0, (uint32_t)p->fs->status);
    st32(u + 4, (uint32_t)p->fs->actual_length);
    st32(u + 8, (uint32_t)p->fs->start_frame);
    st32(u + 12, (uint32_t)p->fs->number_of_packets);
    st32(u + 16, (uint32_t)p->fs->error_count);

    pthread_mutex_lock(&c->wr_lock);
    // Full 44-byte header: the kernel's recv side always reads sizeof
    // (usbip_header); the unused tail of the union stays zero.
    int bad = send_all(c->sock, hdr, HDR_SIZE);
    /* For IN transfers the kernel's vhci_recv_ret_submit() calls
     * usbip_recv_xbuff() and reads actual_length bytes right after the
     * header (before any iso descriptors).  Without this payload the guest
     * waits forever at the first descriptor read. */
    if (!bad && p->direction == USBIP_DIR_IN && p->fs->actual_length > 0) {
        size_t off = (p->fs->type == USBDEVFS_URB_TYPE_CONTROL) ? 8 : 0;
        bad = send_all(c->sock, p->buf + off, p->fs->actual_length);
    }
    if (!bad && p->fs->number_of_packets > 0 && p->iso) {
        // usbdevfs iso descriptors carry no offset field; the wire format
        // does, so recompute it as the running sum of actual lengths (same
        // as what the stub sees on a real HCD).
        uint32_t off = 0;
        for (int i = 0; i < p->fs->number_of_packets && !bad; i++) {
            uint8_t iso[16];
            p->iso[i].actual_length = p->fs->iso_frame_desc[i].actual_length;
            p->iso[i].status = (uint32_t)p->fs->iso_frame_desc[i].status;
            st32(iso + 0, off);
            st32(iso + 4, p->iso[i].length);
            st32(iso + 8, p->iso[i].actual_length);
            st32(iso + 12, p->iso[i].status);
            off += p->iso[i].actual_length;
            bad = send_all(c->sock, iso, sizeof(iso));
        }
    }
    pthread_mutex_unlock(&c->wr_lock);
    if (bad) c->shutdown = 1;
}

static void send_ret_unlink(struct conn *c, uint32_t seqnum, int status) {
    uint8_t hdr[HDR_SIZE];
    memset(hdr, 0, sizeof(hdr));
    st32(hdr + 0, USBIP_RET_UNLINK);
    st32(hdr + 4, seqnum);
    st32(hdr + 20, (uint32_t)-status);
    pthread_mutex_lock(&c->wr_lock);
    if (send_all(c->sock, hdr, HDR_SIZE) < 0) c->shutdown = 1;
    pthread_mutex_unlock(&c->wr_lock);
}

static void *reaper_thread(void *arg) {
    struct conn *c = arg;
    while (!c->shutdown) {
        struct usbdevfs_urb *reaped = NULL;
        int r = ioctl(g_usb_fd, USBDEVFS_REAPURBNDELAY, &reaped);
        if (r < 0) {
            if (errno == EAGAIN) {
                /* usbfs reports completed URBs as POLLOUT on this fd.
                 * Sleeping 2 ms here put a 2 ms tax on every transfer. */
                struct pollfd pf = { .fd = g_usb_fd, .events = POLLOUT };
                int pr = poll(&pf, 1, 100);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    logd("poll: %s", strerror(errno));
                    c->shutdown = 1;
                    break;
                }
                if (pr > 0 && (pf.revents & (POLLHUP | POLLERR))) {
                    loge("usbfs device gone");
                    _exit(1);
                }
                continue;
            }
            if (errno == EINTR) continue;
            loge("REAPURB failed: %s", strerror(errno));
            if (errno == ENODEV)
                _exit(1);
            c->shutdown = 1;
            break;
        }
        logd("REAPURB reaped=%p status=%d actual=%d",
             (void *)reaped, reaped->status, reaped->actual_length);
        struct pending_urb *found = NULL;
        pthread_mutex_lock(&c->pend_lock);
        for (struct pending_urb *p = c->pending; p; p = p->next) {
            if (p->fs == reaped) {
                found = p;
                if (p->unlink_pending) {
                    // unlink map is looked up by caller-side seqnum; the
                    // unlinking thread marked it before DISCARDURB.
                }
                break;
            }
        }
        if (found) {
            // remove from list now; reply outside the lock
            struct pending_urb **pp = &c->pending;
            while (*pp && *pp != found) pp = &(*pp)->next;
            if (*pp) *pp = found->next;
        }
        pthread_mutex_unlock(&c->pend_lock);
        if (!found) {
            logd("REAPURB no pending urb for %p", (void *)reaped);
            continue;
        }
        if (found->unlink_pending) {
            // Mirrors stub_send_ret_unlink: echo the unlink command's seqnum.
            send_ret_unlink(c, found->unlink_seq, found->fs->status);
        } else {
            send_ret_submit(c, found);
        }
        free(found->buf);
        free(found->iso);
        free(found->fs);
        free(found);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// submit path
// ---------------------------------------------------------------------------

// Reply with an error RET_SUBMIT for a submit we refuse before any URB exists.
static void send_error_reply(struct conn *c, uint32_t seqnum,
                             uint32_t direction, uint32_t ep) {
    struct pending_urb fake;
    memset(&fake, 0, sizeof(fake));
    fake.seqnum = seqnum;
    fake.direction = direction;
    struct usbdevfs_urb *fake_urb = calloc(1, sizeof(struct usbdevfs_urb));
    if (fake_urb) {
        fake_urb->status = -EINVAL;
        fake_urb->endpoint = (uint8_t)(ep & 0x0f);
        fake_urb->actual_length = 0;
    }
    fake.fs = fake_urb;
    send_ret_submit(c, &fake);
    free(fake_urb);
}

static void handle_submit(struct conn *c, const uint8_t *hdr,
                          const struct usbip_iso_packet_descriptor *wire_iso,
                          const uint8_t *wire_out, int32_t wire_out_len) {
    uint32_t seqnum = get32(hdr + 4);
    uint32_t direction = get32(hdr + 12);
    uint32_t ep = get32(hdr + 16);
    uint32_t flags = get32(hdr + 20);
    int32_t buf_len = (int32_t)get32(hdr + 24);
    int32_t n_pkts = (int32_t)get32(hdr + 32);
    int32_t interval = (int32_t)get32(hdr + 36);
    const uint8_t *setup = hdr + 40;

    if (n_pkts < 0 || n_pkts > USBIP_MAX_ISO_PACKETS) n_pkts = 0;
    if (buf_len < 0 || (uint32_t)buf_len > MAX_URB_BUF) {
        send_error_reply(c, seqnum, direction, ep);
        return;
    }

    uint8_t type;
    size_t buf_alloc = (size_t)buf_len;
    // Determine transfer type from wire shape: iso when n_pkts>0; otherwise
    // control when setup is non-zero (all-zero setups are not legal USB);
    // else interrupt (wire interval > 0) vs bulk (interval == 0). The kernel
    // stub makes the same distinction: it copies interval through and only
    // bulk traffic from RTL88xx-class devices carries interval 0.
    if (n_pkts > 0) {
        type = USBDEVFS_URB_TYPE_ISO;
    } else if (setup[0] != 0 || setup[1] != 0) {
        type = USBDEVFS_URB_TYPE_CONTROL;
        buf_alloc = 8 + (size_t)buf_len;
    } else if (interval > 0) {
        type = USBDEVFS_URB_TYPE_INTERRUPT;
    } else {
        type = USBDEVFS_URB_TYPE_BULK;
    }

    if (type == USBDEVFS_URB_TYPE_CONTROL)
        logd("CTRL seq %u dir=%u setup=%02x %02x %04x %04x %04x len=%d out=%d",
             seqnum, direction, setup[0], setup[1],
             (unsigned)get16(setup + 2), (unsigned)get16(setup + 4),
             (unsigned)get16(setup + 6), buf_len, wire_out_len);

    // usbdevfs_urb ends in a variable-length iso_frame_desc[] array, so the
    // urb itself is allocated together with the iso descriptors.
    size_t fs_size = sizeof(struct usbdevfs_urb) +
                     (size_t)n_pkts * sizeof(struct usbdevfs_iso_packet_desc);
    struct pending_urb *p = calloc(1, sizeof(*p));
    if (!p) { send_error_reply(c, seqnum, direction, ep); return; }
    p->seqnum = seqnum;
    p->direction = direction;
    p->buf = malloc(buf_alloc ? buf_alloc : 1);
    if (!p->buf) { free(p); send_error_reply(c, seqnum, direction, ep); return; }
    memset(p->buf, 0, buf_alloc);
    p->fs = calloc(1, fs_size);
    if (!p->fs) { free(p->buf); free(p); send_error_reply(c, seqnum, direction, ep); return; }

    if (n_pkts > 0) {
        p->iso = calloc((size_t)n_pkts, sizeof(*p->iso));
        if (!p->iso) { free(p->buf); free(p->fs); free(p); send_error_reply(c, seqnum, direction, ep); return; }
        for (int i = 0; i < n_pkts; i++) {
            // wire iso descriptors are 16-byte BE records: offset, length
            p->iso[i].offset = get32((const uint8_t *)&wire_iso[i]);
            p->iso[i].length = get32((const uint8_t *)&wire_iso[i] + 4);
            p->fs->iso_frame_desc[i].length = p->iso[i].length;
        }
    }

    struct usbdevfs_urb *fs = p->fs;
    fs->type = type;
    /* Control transfers always use endpoint 0; the direction lives in the
     * setup packet's bmRequestType, not in the endpoint address.  OR-ing
     * 0x80 in here makes usbfs reject the URB with EINVAL. */
    if (type == USBDEVFS_URB_TYPE_CONTROL)
        fs->endpoint = (uint8_t)(ep & 0x0f);
    else
        fs->endpoint = (uint8_t)(ep |
                      (direction == USBIP_DIR_IN ? 0x80 : 0));
    fs->flags = flags & URB_FLAGS_MASK;
    fs->buffer = p->buf;
    /* usbfs counts the 8-byte setup packet in buffer_length for control
     * URBs: it checks buffer_length >= wLength + 8 and then advances the
     * buffer past the setup.  Passing only the data length makes every
     * control URB fail with EINVAL. */
    fs->buffer_length = (type == USBDEVFS_URB_TYPE_CONTROL) ?
                        (int)(8 + buf_len) : buf_len;
    fs->number_of_packets = n_pkts;
    fs->error_count = 0;
    if (type == USBDEVFS_URB_TYPE_CONTROL) {
        memcpy(p->buf, setup, 8);
    }
    // OUT payload: full buffer for bulk/int/iso, data-only for control.
    if (wire_out && wire_out_len > 0) {
        size_t off = (type == USBDEVFS_URB_TYPE_CONTROL) ? 8 : 0;
        memcpy(p->buf + off, wire_out, (size_t)wire_out_len);
    }
    // usbdevfs_urb has no interval field: for interrupt/iso URBs the kernel
    // uses the endpoint's descriptor interval, so the wire interval is only
    // forwarded when it changes the meaning (bulk interval is ignored anyway).
    (void)interval;

    pthread_mutex_lock(&c->pend_lock);
    p->next = c->pending;
    c->pending = p;
    pthread_mutex_unlock(&c->pend_lock);

    if (ioctl(g_usb_fd, USBDEVFS_SUBMITURB, fs) < 0) {
        int err = errno;
        logd("SUBMITURB seq %u failed: %s", seqnum, strerror(err));
        // remove from pending; reaper will never see it
        pthread_mutex_lock(&c->pend_lock);
        struct pending_urb **pp = &c->pending;
        while (*pp && *pp != p) pp = &(*pp)->next;
        if (*pp) *pp = p->next;
        pthread_mutex_unlock(&c->pend_lock);
        fs->status = (err == EPIPE) ? -EPIPE : -EIO;
        fs->actual_length = 0;
        send_ret_submit(c, p);
        free(p->buf);
        free(p->iso);
        free(p->fs);
        free(p);
        return;
    }
    logd("SUBMITURB seq %u ok type=%d ep=%d len=%d",
         seqnum, type, fs->endpoint, fs->buffer_length);
    // Success: completion is sent by the reaper thread.
}

static void handle_unlink(struct conn *c, const uint8_t *hdr) {
    uint32_t unlink_seq = get32(hdr + 4);
    uint32_t target_seq = get32(hdr + 20);
    struct pending_urb *p = conn_find(c, target_seq);
    if (!p) {
        // Already completed; kernel stub replies with -ENOENT equivalent.
        send_ret_unlink(c, unlink_seq, -ENOENT);
        return;
    }
    pthread_mutex_lock(&c->pend_lock);
    p->unlink_pending = 1;
    p->unlink_seq = unlink_seq;
    pthread_mutex_unlock(&c->pend_lock);
    if (ioctl(g_usb_fd, USBDEVFS_DISCARDURB, p->fs) < 0)
        logd("DISCARDURB seq %u: %s", target_seq, strerror(errno));
    // RET_UNLINK is sent by the reaper when the discarded URB surfaces.
}

// ---------------------------------------------------------------------------
// control-plane: DEVLIST / IMPORT handshakes
// ---------------------------------------------------------------------------

#define WIRE_DEV_SIZE (SYSFS_PATH_MAX + SYSFS_BUS_ID_SIZE + 4 + 4 + 4 + 2 + 2 + 2 + 6)

static void wire_pack_device(uint8_t out[WIRE_DEV_SIZE],
                             const struct usbip_usb_device *u) {
    size_t off = 0;
    memset(out, 0, WIRE_DEV_SIZE);
    memcpy(out, u->path, SYSFS_PATH_MAX);
    off += SYSFS_PATH_MAX;
    memcpy(out + off, u->busid, SYSFS_BUS_ID_SIZE);
    off += SYSFS_BUS_ID_SIZE;
    st32(out + off, u->busnum); off += 4;
    st32(out + off, u->devnum); off += 4;
    st32(out + off, u->speed); off += 4;
    st16(out + off, u->idVendor); off += 2;
    st16(out + off, u->idProduct); off += 2;
    st16(out + off, u->bcdDevice); off += 2;
    out[off++] = u->bDeviceClass;
    out[off++] = u->bDeviceSubClass;
    out[off++] = u->bDeviceProtocol;
    out[off++] = u->bConfigurationValue;
    out[off++] = u->bNumConfigurations;
    out[off++] = u->bNumInterfaces;
}

static void send_op_common(int sock, uint16_t code, uint32_t status) {
    uint8_t b[8];
    st16(b + 0, USBIP_VERSION);
    st16(b + 2, code);
    st32(b + 4, status);
    send_all(sock, b, sizeof(b));
}

static int handle_connection(int sock) {
    uint8_t hdr[HDR_SIZE];
    struct usbip_usb_device udev;

    for (;;) {
        memset(hdr, 0, sizeof(hdr));
        if (recv_all(sock, hdr, 8) < 0) return -1;
        uint16_t version = get16(hdr);
        uint16_t code = get16(hdr + 2);
        (void)get32(hdr + 4);
        if (version != USBIP_VERSION) {
            loge("client version 0x%04x != 0x%04x", version, USBIP_VERSION);
            send_op_common(sock, code, ST_ERROR);
            return -1;
        }

        if (code == OP_REQ_DEVLIST) {
            if (fill_device_info(&udev) < 0) {
                send_op_common(sock, OP_REP_DEVLIST, ST_NODEV);
                return -1;
            }
            send_op_common(sock, OP_REP_DEVLIST, ST_OK);
            uint8_t nb[4];
            st32(nb, 1);
            send_all(sock, nb, 4);
            uint8_t dev[WIRE_DEV_SIZE];
            wire_pack_device(dev, &udev);
            send_all(sock, dev, WIRE_DEV_SIZE);
            struct usbip_usb_interface ui;
            for (int i = 0; i < udev.bNumInterfaces; i++) {
                fill_interface_info(&ui);
                uint8_t ifb[4] = { ui.bInterfaceClass, ui.bInterfaceSubClass,
                                   ui.bInterfaceProtocol, 0 };
                send_all(sock, ifb, 4);
            }
            continue;
        }

        if (code == OP_REQ_IMPORT) {
            char busid[SYSFS_BUS_ID_SIZE];
            if (recv_all(sock, busid, sizeof(busid)) < 0) return -1;
            busid[sizeof(busid) - 1] = 0;
            if (fill_device_info(&udev) < 0) {
                send_op_common(sock, OP_REP_IMPORT, ST_NODEV);
                return -1;
            }
            if (usb_claim_all_interfaces() < 0) {
                send_op_common(sock, OP_REP_IMPORT, ST_DEV_ERR);
                return -1;
            }
            logd("attach from guest (busid=%s), interfaces claimed", busid);
            send_op_common(sock, OP_REP_IMPORT, ST_OK);
            uint8_t dev[WIRE_DEV_SIZE];
            wire_pack_device(dev, &udev);
            send_all(sock, dev, WIRE_DEV_SIZE);
            return 0;   // data plane follows on the same socket
        }

        loge("unexpected op 0x%04x", code);
        send_op_common(sock, code, ST_ERROR);
        return -1;
    }
}

// ---------------------------------------------------------------------------
// data plane for one attached device
// ---------------------------------------------------------------------------

static void *connection_thread(void *arg) {
    int sock = (int)(intptr_t)arg;
    struct conn c;
    memset(&c, 0, sizeof(c));
    c.sock = sock;
    pthread_mutex_init(&c.wr_lock, NULL);
    pthread_mutex_init(&c.pend_lock, NULL);

    if (handle_connection(sock) < 0) goto out;

    pthread_t reaper;
    pthread_create(&reaper, NULL, reaper_thread, &c);

    for (;;) {
        // The kernel always sends a full 44-byte usbip_header regardless of
        // pdu type (stub_rx.c reads sizeof(struct usbip_header)).
        uint8_t hdr[HDR_SIZE];
        memset(hdr, 0, sizeof(hdr));
        if (recv_all(sock, hdr, HDR_SIZE) < 0) break;
        uint32_t cmd = get32(hdr);
        if (cmd != USBIP_CMD_SUBMIT && cmd != USBIP_CMD_UNLINK) {
            loge("bad cmd %u", cmd);
            break;
        }
        if (cmd == USBIP_CMD_UNLINK) {
            handle_unlink(&c, hdr);
            continue;
        }
        int32_t n_pkts = (int32_t)get32(hdr + 32);
        int32_t buf_len = (int32_t)get32(hdr + 24);
        if (buf_len < 0 || (uint32_t)buf_len > MAX_URB_BUF ||
            n_pkts < 0 || n_pkts > USBIP_MAX_ISO_PACKETS) {
            loge("submit seq %u: bad sizes (len=%d pkts=%d)",
                 get32(hdr + 4), buf_len, n_pkts);
            break;
        }
        // Wire order for CMD_SUBMIT: header, iso descriptors (iso only),
        // then the OUT payload (nothing for IN).
        struct usbip_iso_packet_descriptor *wire_iso = NULL;
        if (n_pkts > 0) {
            wire_iso = calloc((size_t)n_pkts, sizeof(*wire_iso));
            if (!wire_iso || recv_all(sock, wire_iso, (size_t)n_pkts * 12) < 0) {
                free(wire_iso);
                break;
            }
        }
        uint8_t *wire_out = NULL;
        if (buf_len > 0 && get32(hdr + 12) == USBIP_DIR_OUT) {
            wire_out = malloc((size_t)buf_len);
            if (!wire_out || recv_all(sock, wire_out, (size_t)buf_len) < 0) {
                free(wire_out);
                free(wire_iso);
                break;
            }
        }
        handle_submit(&c, hdr, wire_iso, wire_out, wire_out ? buf_len : 0);
        free(wire_out);
        free(wire_iso);
        if (c.shutdown) break;
    }

    c.shutdown = 1;
    pthread_join(reaper, NULL);
    conn_free_pending(&c);
out:
    close(sock);
    pthread_mutex_destroy(&c.wr_lock);
    pthread_mutex_destroy(&c.pend_lock);
    logd("connection closed");
    return NULL;
}

// ---------------------------------------------------------------------------
// listener + fd receiver
// ---------------------------------------------------------------------------

static int open_tcp_listener(const char *addr, uint16_t port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("tcp socket: %s", strerror(errno));
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!addr || !*addr || !strcmp(addr, "localhost") || !strcmp(addr, "127.0.0.1"))
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else if (inet_pton(AF_INET, addr, &a.sin_addr) != 1)
        die("bad listen address: %s", addr);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0)
        die("bind: %s", strerror(errno));
    if (listen(s, 4) < 0) die("listen: %s", strerror(errno));
    return s;
}

// Receives the usbdevfs fd over SCM_RIGHTS from the app. The daemon listens
// and the app connects (it owns the granted fd and the lifecycle). Paths
// starting with '@' are Linux abstract-namespace sockets, which is what the
// app's LocalSocket(Namespace.ABSTRACT) creates.
static int receive_fd(const char *path) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) die("unix socket: %s", strerror(errno));
    struct sockaddr_un a = {0};
    a.sun_family = AF_UNIX;
    const char *name = path;
    size_t name_off = 0;
    if (*path == '@') {
        name = path + 1;                 // abstract: sun_path[0] stays NUL
        name_off = 1;
    }
    if (strlen(name) + name_off >= sizeof(a.sun_path)) die("control name too long");
    strcpy(a.sun_path + name_off, name);
    // Abstract-namespace names are compared over the full address length,
    // so pass exactly offsetof(sun_path) + 1 + strlen(name) - the same
    // convention Android's LocalSocketAddress(Namespace.ABSTRACT) uses.
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                 name_off + strlen(name));
    if (bind(s, (struct sockaddr *)&a, alen) < 0)
        die("bind control socket %s: %s", path, strerror(errno));
    if (listen(s, 1) < 0) die("listen: %s", strerror(errno));
    int conn = accept(s, NULL, NULL);
    if (conn < 0) die("accept: %s", strerror(errno));
    s = conn;

    struct msghdr msg = {0};
    uint8_t cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    char ack[2];
    struct iovec iov = { .iov_base = ack, .iov_len = sizeof(ack) };
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);
    ssize_t r = recvmsg(s, &msg, 0);
    if (r < 0) die("recvmsg: %s", strerror(errno));
    int fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
            memcpy(&fd, CMSG_DATA(cm), sizeof(fd));
    }
    close(s);
    if (fd < 0) die("control peer sent no fd");
    return fd;
}

static void usage(void) {
    fprintf(stderr,
        "usage: podroid-usbipd (-c CONTROL_SOCKET | -f FD) -l [ADDR:]PORT [-d]\n"
        "  -c  unix socket to receive the Android-granted usbdevfs fd (SCM_RIGHTS)\n"
        "  -f  use an already-inherited usbdevfs fd (e.g. from termux-usb)\n"
        "  -l  TCP listener; UML guest reaches it via SLIRP at 10.0.2.2\n"
        "  -d  debug logging\n");
}

int main(int argc, char **argv) {
    const char *control = NULL, *addr = "127.0.0.1";
    uint16_t port = 3240;
    int usbfd = -1;
    int opt;
    while ((opt = getopt(argc, argv, "c:f:l:d")) != -1) {
        switch (opt) {
        case 'c': control = optarg; break;
        case 'f': usbfd = atoi(optarg); break;
        case 'l': {
            char *colon = strrchr(optarg, ':');
            if (colon) {
                *colon = 0;
                port = (uint16_t)atoi(colon + 1);
                addr = optarg;
            } else {
                port = (uint16_t)atoi(optarg);
            }
            break;
        }
        case 'd':
#ifdef USBIPD_DEBUG
            break;
#else
            // compiled without debug; accept and ignore to keep the app side simple
            break;
#endif
        default: usage(); return 1;
        }
    }
    if (!control && usbfd < 0) { usage(); return 1; }

    signal(SIGPIPE, SIG_IGN);

    if (usbfd >= 0) {
        g_usb_fd = usbfd;
        logd("usbdevfs fd %d inherited", g_usb_fd);
    } else {
        g_usb_fd = receive_fd(control);
        logd("usbdevfs fd %d received", g_usb_fd);
    }

    int lsock = open_tcp_listener(addr, port);
    loge("listening on %s:%u", addr, port);

    for (;;) {
        int cs = accept(lsock, NULL, NULL);
        if (cs < 0) {
            if (errno == EINTR) continue;
            die("accept: %s", strerror(errno));
        }
        /* USB/IP is a stream of tiny request/response PDUs; Nagle just
         * adds a round-trip delay to every register access. */
        int one = 1;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        pthread_t t;
        pthread_create(&t, NULL, connection_thread, (void *)(intptr_t)cs);
        pthread_detach(t);
    }
}
