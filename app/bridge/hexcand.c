/* hexcand - native macOS USB side of the Ross-Tech HEX-CAN (FTDI) bridge.
 * Talks to the FTDI chip with libusb and serves RTUS64.dll (running in Wine)
 * over TCP on 127.0.0.1 only. See README.md. */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libusb.h>
#include "proto.h"

/* Ross-Tech PIDs from RT-USB64.inf (all VID 0x0403). */
static const uint16_t PIDS[] = {0xFA20, 0xFA23, 0xFA24, 0xFA25};
#define RXCAP (256 * 1024)
#define MAXDEV 8

static void logf_(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    time_t t = time(NULL); char ts[32]; strftime(ts, sizeof ts, "%F %T", localtime(&t));
    fprintf(stderr, "%s ", ts); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
}

/* Passive byte trace for diagnostics: active only while the file "trace.on" exists next to hexcand
 * (main() changes into ~/Library/Application Support/hexcan-bridge). Records what VCDS writes to and reads from the cable; changes nothing. */
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;
static void trace(char dir, const uint8_t *p, uint32_t n) {
    if (!n || access("trace.on", F_OK)) return;
    pthread_mutex_lock(&trace_mu);
    FILE *f = fopen("trace.log", "a");
    if (f) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        fprintf(f, "%c %ld.%03ld", dir, (long)ts.tv_sec, ts.tv_nsec / 1000000);
        for (uint32_t i = 0; i < n; i++) fprintf(f, " %02x", p[i]);
        fputc('\n', f); fclose(f);
    }
    pthread_mutex_unlock(&trace_mu);
}

/* FTDI bulk IN packets start with 2 status bytes (modem, line) per max-packet chunk.
 * Copies payload to out, returns payload length. */
size_t strip_status(const uint8_t *in, size_t n, size_t maxpkt, uint8_t *out,
                    uint8_t *modem, uint8_t *line) {
    size_t o = 0;
    for (size_t p = 0; p < n; p += maxpkt) {
        size_t len = n - p < maxpkt ? n - p : maxpkt;
        if (len < 2) break;
        *modem = in[p]; *line = in[p + 1];
        memcpy(out + o, in + p + 2, len - 2);
        o += len - 2;
    }
    return o;
}

typedef struct {
    int used, gone, running;
    uint32_t token;
    libusb_device_handle *h;
    uint8_t ep_in, ep_out; uint16_t maxpkt;
    hc_dev info;
    pthread_t reader;
    pthread_mutex_t mu; pthread_cond_t cv;
    uint8_t *rx; size_t rxhead, rxlen;   /* ring buffer */
    uint8_t modem, line;
    unsigned events;                     /* bumps on modem/line change */
    unsigned long overflow;
} dev_t_;

static libusb_context *ctx;
static pthread_mutex_t tab_mu = PTHREAD_MUTEX_INITIALIZER;
static dev_t_ devs[MAXDEV];
static uint32_t next_token = 1;

static int is_rosstech(const struct libusb_device_descriptor *d) {
    if (d->idVendor != 0x0403) return 0;
    for (size_t i = 0; i < sizeof PIDS / sizeof *PIDS; i++) if (d->idProduct == PIDS[i]) return 1;
    return 0;
}

static uint32_t ftdi_type(uint16_t bcd) {
    switch (bcd >> 8) {
    case 0x02: return 1;  /* FT_DEVICE_AM */
    case 0x04: return 0;  /* FT_DEVICE_BM */
    case 0x05: return 4;  /* FT_DEVICE_2232C */
    case 0x06: return 5;  /* FT_DEVICE_232R */
    default:   return 3;  /* FT_DEVICE_UNKNOWN */
    }
}

static uint32_t locid_of(libusb_device *d) {
    return (uint32_t)libusb_get_bus_number(d) << 4 | libusb_get_port_number(d);
}

static int opened_locid(uint32_t loc) {
    for (int i = 0; i < MAXDEV; i++) if (devs[i].used && devs[i].info.locid == loc) return 1;
    return 0;
}

/* Enumerate Ross-Tech FTDI devices. Fills up to max entries (and their libusb_device, ref'd). */
static int enumerate(hc_dev *out, libusb_device **ldev, int max) {
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    int k = 0;
    for (ssize_t i = 0; i < n && k < max; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) || !is_rosstech(&dd)) continue;
        hc_dev *e = &out[k];
        memset(e, 0, sizeof *e);
        e->type = ftdi_type(dd.bcdDevice);
        e->id = (uint32_t)dd.idVendor << 16 | dd.idProduct;
        e->locid = locid_of(list[i]);
        pthread_mutex_lock(&tab_mu);
        int busy = opened_locid(e->locid);
        for (int j = 0; busy && j < MAXDEV; j++)
            if (devs[j].used && devs[j].info.locid == e->locid) { *e = devs[j].info; e->flags = 1; }
        pthread_mutex_unlock(&tab_mu);
        if (!busy) {
            libusb_device_handle *h;
            if (libusb_open(list[i], &h) == 0) {
                libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)e->serial, sizeof e->serial - 1);
                libusb_get_string_descriptor_ascii(h, dd.iProduct, (unsigned char *)e->desc, sizeof e->desc - 1);
                libusb_close(h);
            } else {
                logf_("cannot read strings of %04x:%04x (in use by another driver?)", dd.idVendor, dd.idProduct);
            }
        }
        if (ldev) ldev[k] = libusb_ref_device(list[i]);
        k++;
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    return k;
}

static void *reader_main(void *arg) {
    dev_t_ *d = arg;
    uint8_t buf[4096], pay[4096];
    while (d->running) {
        int got = 0;
        int r = libusb_bulk_transfer(d->h, d->ep_in, buf, sizeof buf, &got, 50);
        if (r == LIBUSB_ERROR_NO_DEVICE) {
            logf_("device %s unplugged", d->info.serial);
            pthread_mutex_lock(&d->mu); d->gone = 1; pthread_cond_broadcast(&d->cv); pthread_mutex_unlock(&d->mu);
            break;
        }
        if (r && r != LIBUSB_ERROR_TIMEOUT) { usleep(1000); continue; }
        if (got <= 0) continue;
        uint8_t modem = 0, line = 0;
        size_t n = strip_status(buf, (size_t)got, d->maxpkt, pay, &modem, &line);
        pthread_mutex_lock(&d->mu);
        if ((modem & 0xF0) != (d->modem & 0xF0) || (line & 0x1E)) d->events++;
        d->modem = modem; d->line = line;
        for (size_t i = 0; i < n; i++) {
            if (d->rxlen == RXCAP) { d->overflow++; break; }
            d->rx[(d->rxhead + d->rxlen++) % RXCAP] = pay[i];
        }
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->mu);
    }
    return NULL;
}

static void deadline_in(struct timespec *ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000; ts->tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

/* Open by enumeration index / serial / description / location. Returns slot or -FT_status. */
static int dev_open(int how, uint32_t num, const char *str) {
    hc_dev list[MAXDEV]; libusb_device *ld[MAXDEV];
    int n = enumerate(list, ld, MAXDEV), pick = -1;
    for (int i = 0; i < n && pick < 0; i++) {
        if ((how == C_OPEN_INDEX && (uint32_t)i == num) ||
            (how == C_OPEN_SERIAL && !strcmp(list[i].serial, str)) ||
            (how == C_OPEN_DESC && !strcmp(list[i].desc, str)) ||
            (how == C_OPEN_LOC && list[i].locid == num)) pick = i;
    }
    int ret = -FT_DEVICE_NOT_FOUND;
    if (pick >= 0 && list[pick].flags & 1) { ret = -FT_DEVICE_NOT_OPENED; pick = -1; }
    if (pick >= 0) {
        libusb_device_handle *h = NULL;
        int r = libusb_open(ld[pick], &h);
        if (!r) {
            libusb_set_auto_detach_kernel_driver(h, 1);
            r = libusb_claim_interface(h, 0);
        }
        if (r) {
            logf_("open %s failed: %s", list[pick].serial, libusb_error_name(r));
            if (h) libusb_close(h);
            ret = -FT_DEVICE_NOT_OPENED;
        } else {
            struct libusb_config_descriptor *cfg;
            uint8_t ep_in = 0x81, ep_out = 0x02; uint16_t mp = 64;
            if (!libusb_get_active_config_descriptor(ld[pick], &cfg)) {
                const struct libusb_interface_descriptor *id = &cfg->interface[0].altsetting[0];
                for (int e = 0; e < id->bNumEndpoints; e++) {
                    const struct libusb_endpoint_descriptor *ep = &id->endpoint[e];
                    if ((ep->bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
                    if (ep->bEndpointAddress & 0x80) { ep_in = ep->bEndpointAddress; mp = ep->wMaxPacketSize; }
                    else ep_out = ep->bEndpointAddress;
                }
                libusb_free_config_descriptor(cfg);
            }
            pthread_mutex_lock(&tab_mu);
            int s = 0;
            while (s < MAXDEV && devs[s].used) s++;
            if (s == MAXDEV) { pthread_mutex_unlock(&tab_mu); libusb_release_interface(h, 0); libusb_close(h); ret = -FT_OTHER_ERROR; }
            else {
                dev_t_ *d = &devs[s];
                memset(d, 0, sizeof *d);
                d->used = 1; d->running = 1; d->token = next_token++; d->h = h;
                d->ep_in = ep_in; d->ep_out = ep_out; d->maxpkt = mp ? mp : 64;
                d->info = list[pick]; d->info.flags = 1;
                d->rx = malloc(RXCAP);
                pthread_mutex_init(&d->mu, NULL); pthread_cond_init(&d->cv, NULL);
                pthread_create(&d->reader, NULL, reader_main, d);
                pthread_mutex_unlock(&tab_mu);
                logf_("opened %s \"%s\" type=%u ep_in=%02x ep_out=%02x maxpkt=%u",
                      d->info.serial, d->info.desc, d->info.type, ep_in, ep_out, d->maxpkt);
                ret = s;
            }
        }
    }
    for (int i = 0; i < n; i++) libusb_unref_device(ld[i]);
    return ret;
}

static void dev_close(int s) {
    dev_t_ *d = &devs[s];
    d->running = 0;
    pthread_join(d->reader, NULL);
    libusb_release_interface(d->h, 0);
    libusb_close(d->h);
    logf_("closed %s (rx overflow bytes dropped: %lu)", d->info.serial, d->overflow);
    pthread_mutex_lock(&tab_mu);
    free(d->rx);
    pthread_mutex_destroy(&d->mu); pthread_cond_destroy(&d->cv);
    d->used = 0;
    pthread_mutex_unlock(&tab_mu);
}

/* ---- connection handling ---- */
static int rd_all(int fd, void *p, size_t n) {
    for (size_t o = 0; o < n;) { ssize_t r = read(fd, (char *)p + o, n - o); if (r <= 0) return -1; o += (size_t)r; }
    return 0;
}
static int wr_all(int fd, const void *p, size_t n) {
    for (size_t o = 0; o < n;) { ssize_t r = write(fd, (const char *)p + o, n - o); if (r <= 0) return -1; o += (size_t)r; }
    return 0;
}
static int reply(int fd, int32_t st, const void *p, uint32_t n) {
    uint32_t h[2] = {(uint32_t)st, n};
    return wr_all(fd, h, 8) || (n && wr_all(fd, p, n)) ? -1 : 0;
}
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void *conn_main(void *arg) {
    int fd = (int)(intptr_t)arg, slot = -1, owner = 0;
    uint8_t *buf = malloc(70000), *out = malloc(70000);
    for (;;) {
        uint32_t h[2];
        if (rd_all(fd, h, 8) || h[1] > 65536 || rd_all(fd, buf, h[1])) break;
        uint32_t cmd = h[0], len = h[1];
        buf[len] = 0;
        dev_t_ *d = slot >= 0 ? &devs[slot] : NULL;
        if (d && d->gone && cmd != C_CLOSE) { if (reply(fd, FT_IO_ERROR, NULL, 0)) break; continue; }
        int rc = 0;
        switch (cmd) {
        case C_LIST: {
            hc_dev l[MAXDEV]; int n = enumerate(l, NULL, MAXDEV);
            rc = reply(fd, FT_OK, l, (uint32_t)(n * sizeof *l));
            break;
        }
        case C_OPEN_INDEX: case C_OPEN_SERIAL: case C_OPEN_DESC: case C_OPEN_LOC: {
            if (slot >= 0) { rc = reply(fd, FT_DEVICE_NOT_OPENED, NULL, 0); break; }
            int s = dev_open((int)cmd, len >= 4 ? u32(buf) : 0, (char *)buf);
            if (s < 0) { rc = reply(fd, -s, NULL, 0); break; }
            slot = s; owner = 1;
            rc = reply(fd, FT_OK, &devs[s].token, 4);
            break;
        }
        case C_ATTACH: {
            int s = -1;
            pthread_mutex_lock(&tab_mu);
            for (int i = 0; i < MAXDEV; i++) if (devs[i].used && devs[i].token == u32(buf)) s = i;
            pthread_mutex_unlock(&tab_mu);
            slot = s;
            rc = reply(fd, s >= 0 ? FT_OK : FT_INVALID_HANDLE, NULL, 0);
            break;
        }
        case C_CLOSE:
            if (d && owner) { dev_close(slot); slot = -1; owner = 0; }
            rc = reply(fd, d ? FT_OK : FT_INVALID_HANDLE, NULL, 0);
            break;
        case C_INFO:
            rc = d ? reply(fd, FT_OK, &d->info, sizeof d->info) : reply(fd, FT_INVALID_HANDLE, NULL, 0);
            break;
        case C_WRITE: {
            if (!d) { rc = reply(fd, FT_INVALID_HANDLE, NULL, 0); break; }
            uint32_t done = 0; int r = 0;
            while (done < len && !r) {
                int got = 0;
                r = libusb_bulk_transfer(d->h, d->ep_out, buf + done, (int)(len - done), &got, 5000);
                done += (uint32_t)got;
            }
            trace('W', buf, done);
            rc = reply(fd, r ? FT_IO_ERROR : FT_OK, &done, 4);
            break;
        }
        case C_READ: case C_WAITRX: case C_STATUS: {
            if (!d) { rc = reply(fd, FT_INVALID_HANDLE, NULL, 0); break; }
            uint32_t want = cmd == C_READ ? u32(buf) : 1, to = cmd == C_STATUS ? 1 : u32(buf + (cmd == C_READ ? 4 : 0));
            if (want > 65536) want = 65536;
            struct timespec dl; deadline_in(&dl, to);
            pthread_mutex_lock(&d->mu);
            unsigned ev0 = d->events;
            if (cmd != C_STATUS)
                while (d->rxlen < want && !d->gone && (cmd != C_WAITRX || d->events == ev0)) {
                    if (to == 0 && cmd == C_READ) pthread_cond_wait(&d->cv, &d->mu);
                    else if (pthread_cond_timedwait(&d->cv, &d->mu, &dl) == ETIMEDOUT) break;
                }
            uint32_t n = 0, st[2] = {(uint32_t)d->rxlen, (uint32_t)(d->modem & 0xF0) | (uint32_t)d->line << 8};
            if (cmd == C_READ) {
                n = d->rxlen < want ? (uint32_t)d->rxlen : want;
                for (uint32_t i = 0; i < n; i++) out[i] = d->rx[(d->rxhead + i) % RXCAP];
                d->rxhead = (d->rxhead + n) % RXCAP; d->rxlen -= n;
            }
            pthread_mutex_unlock(&d->mu);
            if (cmd == C_READ) trace('R', out, n);
            rc = cmd == C_READ ? reply(fd, FT_OK, out, n) : reply(fd, FT_OK, st, 8);
            break;
        }
        case C_CTRL: {
            if (!d || len < 8) { rc = reply(fd, d ? FT_INVALID_PARAMETER : FT_INVALID_HANDLE, NULL, 0); break; }
            uint8_t type = buf[0], req = buf[1];
            uint16_t val = buf[2] | buf[3] << 8, idx = buf[4] | buf[5] << 8, wl = buf[6] | buf[7] << 8;
            /* Never touch the cable's EEPROM: write (0x91) and erase (0x92) are refused. */
            if (type == 0x40 && (req == 0x91 || req == 0x92)) { rc = reply(fd, FT_NOT_SUPPORTED, NULL, 0); break; }
            int in = type & 0x80;
            if (!in) memcpy(out, buf + 8, wl <= len - 8 ? wl : len - 8);
            int r = libusb_control_transfer(d->h, type, req, val, idx, out, wl, 1000);
            if (r >= 0 && type == 0x40 && req == 0 && (val == 0 || val == 1)) {  /* reset / purge RX */
                pthread_mutex_lock(&d->mu); d->rxlen = 0; pthread_mutex_unlock(&d->mu);
            }
            rc = r < 0 ? reply(fd, FT_IO_ERROR, NULL, 0) : reply(fd, FT_OK, out, in ? (uint32_t)r : 0);
            break;
        }
        default:
            rc = reply(fd, FT_NOT_SUPPORTED, NULL, 0);
        }
        if (rc) break;
    }
    if (slot >= 0 && owner) dev_close(slot);   /* client vanished: release the cable */
    close(fd); free(buf); free(out);
    return NULL;
}

#ifndef HEXCAN_TEST
int main(void) {
    { char d[1024]; const char *h = getenv("HOME");
      if (h) { snprintf(d, sizeof d, "%s/Library/Application Support/hexcan-bridge", h); if (chdir(d)) {} } }
    signal(SIGPIPE, SIG_IGN);
    int r = libusb_init(&ctx);
    if (r) { logf_("libusb_init: %s", libusb_error_name(r)); return 1; }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(HEXCAN_PORT),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};   /* local only */
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16)) { logf_("bind 127.0.0.1:%d: %s", HEXCAN_PORT, strerror(errno)); return 1; }
    logf_("hexcand listening on 127.0.0.1:%d", HEXCAN_PORT);
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) continue;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_t t; pthread_create(&t, NULL, conn_main, (void *)(intptr_t)fd); pthread_detach(t);
    }
}
#endif
