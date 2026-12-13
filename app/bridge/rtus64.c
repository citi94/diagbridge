/* RTUS64.dll replacement for VCDS-64 under Wine on Apple Silicon.
 * Ross-Tech's RTUS64.dll is FTDI's D2XX library (ftd2xx64.dll, v2.10) renamed;
 * it needs FTDI's Windows kernel driver, which Wine cannot run. This DLL exports
 * the same D2XX API (same ordinals) and forwards it to hexcand on 127.0.0.1. */
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include "proto.h"
#include "ftdi.h"

typedef DWORD FT_STATUS;
typedef struct {
    SOCKET s;
    CRITICAL_SECTION cs;
    uint32_t token;
    hc_dev info;
    DWORD rto, wto;          /* ms, 0 = infinite (D2XX default) */
    WORD datachar;           /* last SetDataCharacteristics value, for break on/off */
    HANDLE ev, evthread;
    DWORD evmask;
    volatile LONG evstop;
} ftdev;

#define MAXH 8
static ftdev *handles[MAXH];
static CRITICAL_SECTION gcs;
static char logpath[MAX_PATH];

/* ---- logging: first call of every function and every failure ---- */
static void logmsg(const char *fmt, ...) {
    FILE *f = logpath[0] ? fopen(logpath, "a") : NULL;
    if (!f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}
#define RET(st) do { FT_STATUS st_ = (st); static int seen_; \
    if (!seen_ || st_) { seen_ = 1; logmsg("%s -> %lu", __func__, (unsigned long)st_); } return st_; } while (0)

BOOL WINAPI DllMain(HINSTANCE inst, DWORD why, LPVOID r) {
    (void)r;
    if (why == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&gcs);
        WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
        DWORD n = GetModuleFileNameA(inst, logpath, MAX_PATH);
        char *slash = strrchr(logpath, '\\');
        if (n && slash) strcpy(slash + 1, "hexcan-bridge.log"); else logpath[0] = 0;
        logmsg("---- RTUS64 bridge loaded");
    }
    return TRUE;
}

/* ---- transport ---- */
static SOCKET connect_helper(void) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(HEXCAN_PORT); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a)) {
        logmsg("cannot reach hexcand on 127.0.0.1:%d (is the LaunchAgent running?)", HEXCAN_PORT);
        closesocket(s); return INVALID_SOCKET;
    }
    int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one);
    return s;
}
static int sendall(SOCKET s, const void *p, int n) {
    for (int o = 0; o < n;) { int r = send(s, (const char *)p + o, n - o, 0); if (r <= 0) return -1; o += r; }
    return 0;
}
static int recvall(SOCKET s, void *p, int n) {
    for (int o = 0; o < n;) { int r = recv(s, (char *)p + o, n - o, 0); if (r <= 0) return -1; o += r; }
    return 0;
}
/* One request/response. Returns FT status; *outlen gets payload size (payload beyond cap is dropped). */
static FT_STATUS rpc(SOCKET s, uint32_t cmd, const void *in, uint32_t inlen, void *out, uint32_t cap, uint32_t *outlen) {
    uint32_t h[2] = {cmd, inlen};
    if (sendall(s, h, 8) || (inlen && sendall(s, in, (int)inlen)) || recvall(s, h, 8)) return FT_IO_ERROR;
    uint32_t n = h[1], keep = n < cap ? n : cap;
    if (keep && recvall(s, out, (int)keep)) return FT_IO_ERROR;
    for (uint32_t left = n - keep; left;) { char junk[256]; int c = left < 256 ? (int)left : 256; if (recvall(s, junk, c)) return FT_IO_ERROR; left -= (uint32_t)c; }
    if (outlen) *outlen = keep;
    return h[0];
}
static FT_STATUS hrpc(ftdev *d, uint32_t cmd, const void *in, uint32_t inlen, void *out, uint32_t cap, uint32_t *outlen) {
    EnterCriticalSection(&d->cs);
    FT_STATUS st = rpc(d->s, cmd, in, inlen, out, cap, outlen);
    LeaveCriticalSection(&d->cs);
    return st;
}
static ftdev *H(void *h) {
    EnterCriticalSection(&gcs);
    ftdev *r = NULL;
    for (int i = 0; i < MAXH; i++) if (handles[i] && handles[i] == h) r = h;
    LeaveCriticalSection(&gcs);
    return r;
}
static FT_STATUS ctrl(ftdev *d, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len) {
    uint8_t b[8 + 64] = {type, req, (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)idx, (uint8_t)(idx >> 8), (uint8_t)len, (uint8_t)(len >> 8)};
    if (len > 64) return FT_INVALID_PARAMETER;
    int in = type & 0x80;
    if (!in && len) memcpy(b + 8, data, len);
    return hrpc(d, C_CTRL, b, in ? 8 : 8u + len, in ? data : NULL, in ? len : 0, NULL);
}
#define VOUT(req, val, idx) ctrl(d, 0x40, req, val, idx, NULL, 0)

static int list_devices(hc_dev *l, int max) {
    SOCKET s = connect_helper();
    if (s == INVALID_SOCKET) return 0;
    uint32_t n = 0;
    FT_STATUS st = rpc(s, C_LIST, NULL, 0, l, (uint32_t)(max * sizeof *l), &n);
    closesocket(s);
    return st ? 0 : (int)(n / sizeof *l);
}

/* ---- open / close ---- */
static FT_STATUS do_open(uint32_t cmd, const void *arg, uint32_t len, void **out) {
    if (!out) return FT_INVALID_PARAMETER;
    SOCKET s = connect_helper();
    if (s == INVALID_SOCKET) return FT_DEVICE_NOT_FOUND;
    ftdev *d = calloc(1, sizeof *d);
    d->s = s;
    InitializeCriticalSection(&d->cs);
    FT_STATUS st = rpc(s, cmd, arg, len, &d->token, 4, NULL);
    if (!st) st = rpc(s, C_INFO, NULL, 0, &d->info, sizeof d->info, NULL);
    if (st) { closesocket(s); DeleteCriticalSection(&d->cs); free(d); return st; }
    d->datachar = 8;
    EnterCriticalSection(&gcs);
    int i = 0;
    while (i < MAXH && handles[i]) i++;
    if (i < MAXH) handles[i] = d;
    LeaveCriticalSection(&gcs);
    if (i == MAXH) { closesocket(s); free(d); return FT_OTHER_ERROR; }
    logmsg("opened %s \"%s\" type=%lu", d->info.serial, d->info.desc, (unsigned long)d->info.type);
    *out = d;
    return FT_OK;
}

static void stop_events(ftdev *d) {
    if (!d->evthread) return;
    InterlockedExchange(&d->evstop, 1);
    WaitForSingleObject(d->evthread, 2000);
    CloseHandle(d->evthread);
    d->evthread = NULL;
}

FT_STATUS WINAPI FT_Open(int idx, void **h) { RET(do_open(C_OPEN_INDEX, &idx, 4, h)); }

#define FT_OPEN_BY_SERIAL_NUMBER 1
#define FT_OPEN_BY_DESCRIPTION 2
#define FT_OPEN_BY_LOCATION 4
FT_STATUS WINAPI FT_OpenEx(void *arg, DWORD flags, void **h) {
    if (flags & FT_OPEN_BY_LOCATION) { uint32_t loc = (uint32_t)(uintptr_t)arg; RET(do_open(C_OPEN_LOC, &loc, 4, h)); }
    if (!arg) RET(FT_INVALID_PARAMETER);
    uint32_t cmd = flags & FT_OPEN_BY_DESCRIPTION ? C_OPEN_DESC : C_OPEN_SERIAL;
    RET(do_open(cmd, arg, (uint32_t)strlen(arg) + 1, h));
}

FT_STATUS WINAPI FT_Close(void *h) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    stop_events(d);
    hrpc(d, C_CLOSE, NULL, 0, NULL, 0, NULL);
    EnterCriticalSection(&gcs);
    for (int i = 0; i < MAXH; i++) if (handles[i] == d) handles[i] = NULL;
    LeaveCriticalSection(&gcs);
    closesocket(d->s);
    DeleteCriticalSection(&d->cs);
    free(d);
    RET(FT_OK);
}

/* ---- data ---- */
FT_STATUS WINAPI FT_Read(void *h, void *buf, DWORD n, DWORD *got) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    if (!got) RET(FT_INVALID_PARAMETER);
    *got = 0;
    DWORD done = 0, start = GetTickCount();
    FT_STATUS st = FT_OK;
    while (done < n && !st) {
        uint32_t want = n - done > 65536 ? 65536 : n - done, to = d->rto, req[2], k = 0;
        if (to) { DWORD el = GetTickCount() - start; if (el >= to) break; to -= el; }
        req[0] = want; req[1] = to;
        st = hrpc(d, C_READ, req, 8, (char *)buf + done, want, &k);
        done += k;
        if (k < want && d->rto) break;   /* timed out */
    }
    *got = done;
    RET(st);
}

FT_STATUS WINAPI FT_Write(void *h, void *buf, DWORD n, DWORD *sent) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    if (!sent) RET(FT_INVALID_PARAMETER);
    *sent = 0;
    FT_STATUS st = FT_OK;
    while (*sent < n && !st) {
        uint32_t chunk = n - *sent > 65536 ? 65536 : n - *sent, k = 0;
        st = hrpc(d, C_WRITE, (char *)buf + *sent, chunk, &k, 4, NULL);
        *sent += k;
    }
    RET(st);
}

static FT_STATUS status(ftdev *d, uint32_t *rx, uint32_t *ml) {
    uint32_t st2[2] = {0, 0}, to = 0;
    FT_STATUS st = hrpc(d, C_STATUS, &to, 4, st2, 8, NULL);
    if (rx) *rx = st2[0];
    if (ml) *ml = st2[1];
    return st;
}
FT_STATUS WINAPI FT_GetQueueStatus(void *h, DWORD *rx) {
    ftdev *d = H(h); uint32_t r = 0;
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = status(d, &r, NULL);
    if (rx) *rx = r;
    RET(st);
}
FT_STATUS WINAPI FT_GetQueueStatusEx(void *h, DWORD *rx) { return FT_GetQueueStatus(h, rx); }
FT_STATUS WINAPI FT_GetStatus(void *h, DWORD *rx, DWORD *tx, DWORD *ev) {
    ftdev *d = H(h); uint32_t r = 0;
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = status(d, &r, NULL);
    if (rx) *rx = r;
    if (tx) *tx = 0;
    if (ev) *ev = r ? 1 : 0;
    RET(st);
}
FT_STATUS WINAPI FT_GetEventStatus(void *h, DWORD *ev) {
    ftdev *d = H(h); uint32_t r = 0;
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = status(d, &r, NULL);
    if (ev) *ev = r ? 1 : 0;
    RET(st);
}
FT_STATUS WINAPI FT_GetModemStatus(void *h, DWORD *ms) {
    ftdev *d = H(h); uint32_t m = 0;
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = status(d, NULL, &m);
    if (ms) *ms = m;
    RET(st);
}

/* Event notification: a second connection waits for RX/modem changes and sets the Win32 event. */
static DWORD WINAPI ev_main(void *p) {
    ftdev *d = p;
    SOCKET s = connect_helper();
    if (s == INVALID_SOCKET || rpc(s, C_ATTACH, &d->token, 4, NULL, 0, NULL)) { if (s != INVALID_SOCKET) closesocket(s); return 1; }
    uint32_t lastrx = 0, lastml = 0xFFFFFFFF;
    while (!d->evstop) {
        uint32_t to = 100, st2[2];
        if (rpc(s, C_WAITRX, &to, 4, st2, 8, NULL)) break;
        int fire = 0;
        if ((d->evmask & 1) && st2[0] && st2[0] != lastrx) fire = 1;
        if ((d->evmask & 2) && lastml != 0xFFFFFFFF && (st2[1] & 0xF0) != (lastml & 0xF0)) fire = 1;
        if (fire) SetEvent(d->ev);
        else if (st2[0] && st2[0] == lastrx) Sleep(1);   /* data waiting but unread: don't spin */
        lastrx = st2[0]; lastml = st2[1];
    }
    closesocket(s);
    return 0;
}
FT_STATUS WINAPI FT_SetEventNotification(void *h, DWORD mask, void *param) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    stop_events(d);
    d->evmask = mask; d->ev = param; d->evstop = 0;
    if (mask && param) d->evthread = CreateThread(NULL, 0, ev_main, d, 0, NULL);
    RET(FT_OK);
}

/* ---- line settings (FTDI vendor requests; index 1 = port A) ---- */
FT_STATUS WINAPI FT_SetBaudRate(void *h, DWORD baud) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    if (!baud) RET(FT_INVALID_PARAMETER);
    uint32_t e = ftdi_divisor(baud);
    RET(VOUT(3, (uint16_t)e, (uint16_t)(e >> 16)));
}
FT_STATUS WINAPI FT_SetDivisor(void *h, USHORT div) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(3, div, 0)); }
FT_STATUS WINAPI FT_SetDataCharacteristics(void *h, UCHAR bits, UCHAR stop, UCHAR parity) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    d->datachar = (WORD)(bits | parity << 8 | stop << 11);
    RET(VOUT(4, d->datachar, 1));
}
FT_STATUS WINAPI FT_SetBreakOn(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(4, d->datachar | 0x4000, 1)); }
FT_STATUS WINAPI FT_SetBreakOff(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(4, d->datachar, 1)); }
FT_STATUS WINAPI FT_SetFlowControl(void *h, USHORT flow, UCHAR xon, UCHAR xoff) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    RET(VOUT(2, flow == 0x0400 ? (uint16_t)(xon | xoff << 8) : 0, (uint16_t)(flow | 1)));
}
FT_STATUS WINAPI FT_SetDtr(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(1, 0x0101, 1)); }
FT_STATUS WINAPI FT_ClrDtr(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(1, 0x0100, 1)); }
FT_STATUS WINAPI FT_SetRts(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(1, 0x0202, 1)); }
FT_STATUS WINAPI FT_ClrRts(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(1, 0x0200, 1)); }
FT_STATUS WINAPI FT_SetChars(void *h, UCHAR ev, UCHAR evon, UCHAR err, UCHAR erron) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = VOUT(6, (uint16_t)(ev | evon << 8), 1);
    if (!st) st = VOUT(7, (uint16_t)(err | erron << 8), 1);
    RET(st);
}
FT_STATUS WINAPI FT_Purge(void *h, DWORD mask) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    FT_STATUS st = FT_OK;
    if (mask & 1) st = VOUT(0, 1, 1);
    if (!st && (mask & 2)) st = VOUT(0, 2, 1);
    RET(st);
}
FT_STATUS WINAPI FT_ResetDevice(void *h) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(0, 0, 1)); }
FT_STATUS WINAPI FT_ResetPort(void *h) { return FT_ResetDevice(h); }
FT_STATUS WINAPI FT_CyclePort(void *h) { return FT_ResetDevice(h); }
FT_STATUS WINAPI FT_SetTimeouts(void *h, DWORD rto, DWORD wto) {
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    d->rto = rto; d->wto = wto;
    RET(FT_OK);
}
FT_STATUS WINAPI FT_SetLatencyTimer(void *h, UCHAR t) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(9, t, 1)); }
FT_STATUS WINAPI FT_GetLatencyTimer(void *h, UCHAR *t) { ftdev *d = H(h); if (!d || !t) RET(FT_INVALID_HANDLE); RET(ctrl(d, 0xC0, 0x0A, 0, 1, t, 1)); }
FT_STATUS WINAPI FT_SetBitMode(void *h, UCHAR mask, UCHAR mode) { ftdev *d = H(h); if (!d) RET(FT_INVALID_HANDLE); RET(VOUT(0x0B, (uint16_t)(mask | mode << 8), 1)); }
FT_STATUS WINAPI FT_GetBitMode(void *h, UCHAR *m) { ftdev *d = H(h); if (!d || !m) RET(FT_INVALID_HANDLE); RET(ctrl(d, 0xC0, 0x0C, 0, 1, m, 1)); }
FT_STATUS WINAPI FT_ReadEE(void *h, DWORD off, WORD *v) { ftdev *d = H(h); if (!d || !v) RET(FT_INVALID_HANDLE); RET(ctrl(d, 0xC0, 0x90, 0, (uint16_t)off, v, 2)); }

/* Accepted and ignored: these tune the Windows kernel driver, which does not exist here. */
FT_STATUS WINAPI FT_SetUSBParameters(void *h, DWORD in, DWORD out) { (void)in; (void)out; RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_SetDeadmanTimeout(void *h, DWORD t) { (void)t; RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_SetResetPipeRetryCount(void *h, DWORD c) { (void)c; RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_StopInTask(void *h) { RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_RestartInTask(void *h) { RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_ComPortIdle(void *h) { RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_ComPortCancelIdle(void *h) { RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_Rescan(void) { RET(FT_OK); }
FT_STATUS WINAPI FT_Reload(WORD vid, WORD pid) { (void)vid; (void)pid; RET(FT_OK); }
FT_STATUS WINAPI FT_GetComPortNumber(void *h, LONG *n) { if (n) *n = -1; RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
/* Library: the latest D2XX version VCDS 25.3 knows (3.01.19), else it asks to update.
 * Driver: same as the Ross-Tech driver this replaces (2.10.00). */
FT_STATUS WINAPI FT_GetDriverVersion(void *h, DWORD *v) { if (v) *v = 0x00021000; RET(H(h) ? FT_OK : FT_INVALID_HANDLE); }
FT_STATUS WINAPI FT_GetLibraryVersion(DWORD *v) { if (v) *v = 0x00030119; RET(FT_OK); }

/* ---- enumeration ---- */
FT_STATUS WINAPI FT_GetDeviceInfo(void *h, DWORD *type, DWORD *id, char *serial, char *desc, void *dummy) {
    (void)dummy;
    ftdev *d = H(h);
    if (!d) RET(FT_INVALID_HANDLE);
    if (type) *type = d->info.type;
    if (id) *id = d->info.id;
    if (serial) strcpy(serial, d->info.serial);
    if (desc) strcpy(desc, d->info.desc);
    RET(FT_OK);
}

#define FT_LIST_NUMBER_ONLY 0x80000000
#define FT_LIST_BY_INDEX 0x40000000
#define FT_LIST_ALL 0x20000000
static void copy_field(hc_dev *e, DWORD flags, void *dst) {
    if (flags & FT_OPEN_BY_LOCATION) *(DWORD *)dst = e->locid;
    else strcpy(dst, flags & FT_OPEN_BY_DESCRIPTION ? e->desc : e->serial);
}
FT_STATUS WINAPI FT_ListDevices(void *a1, void *a2, DWORD flags) {
    hc_dev l[MAXH];
    int n = list_devices(l, MAXH);
    if (flags & FT_LIST_NUMBER_ONLY) { if (!a1) RET(FT_INVALID_PARAMETER); *(DWORD *)a1 = (DWORD)n; RET(FT_OK); }
    if (flags & FT_LIST_BY_INDEX) {
        DWORD i = (DWORD)(uintptr_t)a1;
        if (i >= (DWORD)n) RET(FT_DEVICE_NOT_FOUND);
        copy_field(&l[i], flags, a2);
        RET(FT_OK);
    }
    if (flags & FT_LIST_ALL) {
        for (int i = 0; i < n; i++) {
            if (flags & FT_OPEN_BY_LOCATION) ((DWORD *)a1)[i] = l[i].locid;
            else copy_field(&l[i], flags, ((char **)a1)[i]);
        }
        if (!(flags & FT_OPEN_BY_LOCATION)) ((char **)a1)[n] = NULL;
        if (a2) *(DWORD *)a2 = (DWORD)n;
        RET(FT_OK);
    }
    RET(FT_INVALID_PARAMETER);
}

static hc_dev cache[MAXH];
static int ncache;
static void *handle_for(uint32_t loc) {
    void *r = NULL;
    EnterCriticalSection(&gcs);
    for (int i = 0; i < MAXH; i++) if (handles[i] && handles[i]->info.locid == loc) r = handles[i];
    LeaveCriticalSection(&gcs);
    return r;
}
FT_STATUS WINAPI FT_CreateDeviceInfoList(DWORD *n) {
    ncache = list_devices(cache, MAXH);
    if (n) *n = (DWORD)ncache;
    RET(FT_OK);
}
typedef struct { ULONG Flags, Type, ID; DWORD LocId; char SerialNumber[16]; char Description[64]; void *ftHandle; } FT_DEVICE_LIST_INFO_NODE;
FT_STATUS WINAPI FT_GetDeviceInfoList(FT_DEVICE_LIST_INFO_NODE *dst, DWORD *n) {
    if (!dst || !n) RET(FT_INVALID_PARAMETER);
    for (int i = 0; i < ncache; i++) {
        dst[i].Flags = cache[i].flags; dst[i].Type = cache[i].type; dst[i].ID = cache[i].id; dst[i].LocId = cache[i].locid;
        memcpy(dst[i].SerialNumber, cache[i].serial, 16); memcpy(dst[i].Description, cache[i].desc, 64);
        dst[i].ftHandle = handle_for(cache[i].locid);
    }
    *n = (DWORD)ncache;
    RET(FT_OK);
}
FT_STATUS WINAPI FT_GetDeviceInfoDetail(DWORD i, DWORD *flags, DWORD *type, DWORD *id, DWORD *loc, char *serial, char *desc, void **h) {
    if (i >= (DWORD)ncache) RET(FT_DEVICE_NOT_FOUND);
    hc_dev *e = &cache[i];
    if (flags) *flags = e->flags;
    if (type) *type = e->type;
    if (id) *id = e->id;
    if (loc) *loc = e->locid;
    if (serial) memcpy(serial, e->serial, 16);
    if (desc) memcpy(desc, e->desc, 64);
    if (h) *h = handle_for(e->locid);
    RET(FT_OK);
}

/* ---- not supported. EEPROM writes are refused on purpose (cable safety). The log
 * shows if VCDS needs any of these. ---- */
#define UNSUP(name) FT_STATUS WINAPI name(void) { RET(FT_NOT_SUPPORTED); }
UNSUP(FT_IoCtl) UNSUP(FT_SetWaitMask) UNSUP(FT_WaitOnMask)
UNSUP(FT_EraseEE) UNSUP(FT_WriteEE) UNSUP(FT_EE_Program) UNSUP(FT_EE_ProgramEx) UNSUP(FT_EE_UAWrite)
UNSUP(FT_EE_WriteConfig) UNSUP(FT_EEPROM_Program)
UNSUP(FT_EE_Read) UNSUP(FT_EE_ReadEx) UNSUP(FT_EE_UARead) UNSUP(FT_EE_UASize) UNSUP(FT_EE_ReadConfig)
UNSUP(FT_EE_ReadECC) UNSUP(FT_EEPROM_Read)
/* ---- FT_W32_* (Win32-style API). In D2XX these work on the same handles as FT_Open
 * (VCDS opens with FT_Open and closes with FT_W32_CloseHandle), so they wrap the calls above. ---- */
static DWORD w32err;
static DCB w32dcb = {.DCBlength = sizeof(DCB), .BaudRate = 9600, .fBinary = 1, .ByteSize = 8};
static COMMTIMEOUTS w32to;
static BOOL w32(FT_STATUS st) { w32err = st ? ERROR_GEN_FAILURE : 0; return st == FT_OK; }
#define W32LOG(ok) do { BOOL ok_ = (ok); static int seen_; \
    if (!seen_ || !ok_) { seen_ = 1; logmsg("%s -> %s", __func__, ok_ ? "TRUE" : "FALSE"); } return ok_; } while (0)

#define FT_OPEN_BY_SERIAL_NUMBER_ 1
HANDLE WINAPI FT_W32_CreateFile(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD create, DWORD attrs, HANDLE tmpl) {
    (void)access; (void)share; (void)sa; (void)create; (void)tmpl;
    void *h = NULL;
    FT_STATUS st = FT_OpenEx((void *)name, attrs & (FT_OPEN_BY_SERIAL_NUMBER | FT_OPEN_BY_DESCRIPTION | FT_OPEN_BY_LOCATION), &h);
    w32(st);
    logmsg("FT_W32_CreateFile -> %lu", (unsigned long)st);
    return st ? INVALID_HANDLE_VALUE : h;
}
BOOL WINAPI FT_W32_CloseHandle(void *h) { W32LOG(w32(FT_Close(h))); }
BOOL WINAPI FT_W32_ReadFile(void *h, void *buf, DWORD n, DWORD *got, LPOVERLAPPED ov) {
    (void)ov; DWORD g = 0; BOOL ok = w32(FT_Read(h, buf, n, &g)); if (got) *got = g; W32LOG(ok);
}
BOOL WINAPI FT_W32_WriteFile(void *h, void *buf, DWORD n, DWORD *sent, LPOVERLAPPED ov) {
    (void)ov; DWORD k = 0; BOOL ok = w32(FT_Write(h, buf, n, &k)); if (sent) *sent = k; W32LOG(ok);
}
BOOL WINAPI FT_W32_GetOverlappedResult(void *h, LPOVERLAPPED ov, DWORD *n, BOOL wait) {
    (void)h; (void)ov; (void)wait; if (n) *n = 0; W32LOG(FALSE);   /* overlapped I/O not supported */
}
BOOL WINAPI FT_W32_PurgeComm(void *h, DWORD flags) {
    DWORD m = (flags & PURGE_RXCLEAR ? 1 : 0) | (flags & PURGE_TXCLEAR ? 2 : 0);
    W32LOG(m ? w32(FT_Purge(h, m)) : (H(h) != NULL));
}
BOOL WINAPI FT_W32_GetCommModemStatus(void *h, DWORD *st) {
    DWORD m = 0; BOOL ok = w32(FT_GetModemStatus(h, &m)); if (st) *st = m & 0xF0; W32LOG(ok);
}
BOOL WINAPI FT_W32_ClearCommError(void *h, DWORD *errs, LPCOMSTAT cs) {
    DWORD rx = 0; BOOL ok = w32(FT_GetQueueStatus(h, &rx));
    if (errs) *errs = 0;
    if (cs) { memset(cs, 0, sizeof *cs); cs->cbInQue = rx; }
    W32LOG(ok);
}
BOOL WINAPI FT_W32_EscapeCommFunction(void *h, DWORD f) {
    FT_STATUS st = FT_INVALID_PARAMETER;
    switch (f) {
    case SETDTR: st = FT_SetDtr(h); break;   case CLRDTR: st = FT_ClrDtr(h); break;
    case SETRTS: st = FT_SetRts(h); break;   case CLRRTS: st = FT_ClrRts(h); break;
    case SETBREAK: st = FT_SetBreakOn(h); break; case CLRBREAK: st = FT_SetBreakOff(h); break;
    }
    W32LOG(w32(st));
}
BOOL WINAPI FT_W32_SetCommBreak(void *h) { W32LOG(w32(FT_SetBreakOn(h))); }
BOOL WINAPI FT_W32_ClearCommBreak(void *h) { W32LOG(w32(FT_SetBreakOff(h))); }
BOOL WINAPI FT_W32_SetCommState(void *h, LPDCB d) {
    if (!d) W32LOG(FALSE);
    /* DCB StopBits: 0=1, 1=1.5, 2=2; D2XX: 0=1, 2=2. Parity values are the same. */
    FT_STATUS st = FT_SetBaudRate(h, d->BaudRate);
    if (!st) st = FT_SetDataCharacteristics(h, d->ByteSize, d->StopBits == ONESTOPBIT ? 0 : 2, d->Parity);
    if (!st) st = FT_SetFlowControl(h, d->fOutxCtsFlow ? 0x0100 : d->fOutxDsrFlow ? 0x0200 : d->fOutX ? 0x0400 : 0, d->XonChar, d->XoffChar);
    if (!st) w32dcb = *d;
    W32LOG(w32(st));
}
BOOL WINAPI FT_W32_GetCommState(void *h, LPDCB d) { if (!d || !H(h)) W32LOG(FALSE); *d = w32dcb; W32LOG(TRUE); }
BOOL WINAPI FT_W32_SetCommTimeouts(void *h, LPCOMMTIMEOUTS t) {
    if (!t) W32LOG(FALSE);
    w32to = *t;
    W32LOG(w32(FT_SetTimeouts(h, t->ReadTotalTimeoutConstant, t->WriteTotalTimeoutConstant)));
}
BOOL WINAPI FT_W32_GetCommTimeouts(void *h, LPCOMMTIMEOUTS t) { if (!t || !H(h)) W32LOG(FALSE); *t = w32to; W32LOG(TRUE); }
BOOL WINAPI FT_W32_SetupComm(void *h, DWORD in, DWORD out) { (void)in; (void)out; W32LOG(H(h) != NULL); }
BOOL WINAPI FT_W32_CancelIo(void *h) { W32LOG(H(h) != NULL); }
static DWORD w32mask;
BOOL WINAPI FT_W32_SetCommMask(void *h, DWORD m) { w32mask = m; W32LOG(H(h) != NULL); }
BOOL WINAPI FT_W32_GetCommMask(void *h, DWORD *m) { if (m) *m = w32mask; W32LOG(H(h) != NULL); }
BOOL WINAPI FT_W32_WaitCommEvent(void *h, DWORD *ev, LPOVERLAPPED ov) { (void)h; (void)ev; (void)ov; W32LOG(FALSE); }
DWORD WINAPI FT_W32_GetLastError(void *h) { (void)h; return w32err; }
