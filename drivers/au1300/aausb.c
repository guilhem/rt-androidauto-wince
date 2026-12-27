/* SPDX-License-Identifier: MIT
 * Derived from medianav-android-auto platform/wince/aausb.c. See LICENSE.
 * For an Au1300 with the stock host running and idle. Never probe other boards.
 */
#include <windows.h>
#include <pkfuncs.h>
#include <string.h>
#include "aausb.h"
#include "ehci.h"
#include "rtaa_wince.h"

#define KSEG1(phys) ((volatile uint32_t *)(0xA0000000u | (phys)))
#define EHCI_PHYS 0x14020000u
#define CTL_PHYS 0x14021000u
#define HOST_CLOCKS 0xE0000u

static const char *const ident[6] = {
    "Android", "Android Auto", "Android Auto", "2.0.1", "https://github.com/", "HU-AAAAAA001"
};
_Static_assert(RTAA_CE_CHUNK <= EHCI_BULK_MAX, "one request is at most one bulk transfer");
static ehci host;
static void *dma;
static CRITICAL_SECTION io;
static int opened, connected;

static void delay(unsigned ms) { Sleep(ms); }
static uint32_t ticks(void) { return GetTickCount(); }
static void barrier(void) { __asm__ volatile("sync" ::: "memory"); }

DWORD AAU_Init(LPCTSTR key, LPCVOID bus)
{
    ULONG phys;
    (void)key;
    (void)bus;
    EnterCriticalSection(&io);
    if (dma)
        goto fail;
    dma = AllocPhysMem(EHCI_MEM_SIZE, PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &phys);
    if (!dma)
        goto fail;
    if (phys > 0x20000000u - EHCI_MEM_SIZE || (phys & 0xFFF)) {
        FreePhysMem(dma);
        dma = NULL;
        goto fail;
    }
    memset(&host, 0, sizeof(host));
    host.regs = KSEG1(EHCI_PHYS);
    host.mem = (uint8_t *)KSEG1(phys);
    host.mem_phys = phys;
    host.delay_ms = delay;
    host.now_ms = ticks;
    host.sync = barrier;
    memcpy(host.ident, ident, sizeof(ident));
    host.port = -1;
    LeaveCriticalSection(&io);
    return 1;
fail:
    LeaveCriticalSection(&io);
    return 0;
}

static int stop(void)
{
    connected = 0;
    return ehci_halt(&host);
}

BOOL AAU_Deinit(DWORD ctx)
{
    (void)ctx;
    host.stop = 1;
    EnterCriticalSection(&io);
    opened = 0;
    /* Never free a DMA buffer if the controller may still reference it. */
    if (stop() != EHCI_OK) {
        LeaveCriticalSection(&io);
        return FALSE;
    }
    if (dma)
        FreePhysMem(dma);
    dma = NULL;
    LeaveCriticalSection(&io);
    return TRUE;
}

DWORD AAU_Open(DWORD ctx, DWORD access, DWORD share)
{
    (void)access;
    (void)share;
    EnterCriticalSection(&io);
    DWORD result = dma && !opened && !host.taken ? ctx : 0;
    if (result)
        opened = 1;
    LeaveCriticalSection(&io);
    return result;
}

BOOL AAU_Close(DWORD ctx)
{
    (void)ctx;
    host.stop = 1;
    EnterCriticalSection(&io);
    int result = stop();
    opened = 0;
    LeaveCriticalSection(&io);
    return result == EHCI_OK;
}

/* Data flows only through timed requests. */
DWORD AAU_Read(DWORD ctx, LPVOID buf, DWORD len)
{
    (void)ctx; (void)buf; (void)len;
    SetLastError(ERROR_INVALID_PARAMETER);
    return (DWORD)-1;
}
DWORD AAU_Write(DWORD ctx, LPCVOID buf, DWORD len)
{
    return AAU_Read(ctx, (LPVOID)buf, len);
}
DWORD AAU_Seek(DWORD ctx, long pos, DWORD type)
{
    (void)pos; (void)type;
    return AAU_Read(ctx, NULL, 0);
}

static int transfer(int in, uint8_t *buf, size_t size, uint32_t timeout)
{
    if (host.broken)
        return RTAA_EIO;
    if (host.stop)
        return RTAA_ECANCEL;
    if (!connected)
        return RTAA_EIO;
    int n = ehci_bulk(&host, in, buf, size, timeout);
    if (n >= 0)
        return n;
    if (!host.stop && ehci_unplugged(&host)) {
        connected = 0;
        return RTAA_EDETACHED;
    }
    if (host.broken)
        return RTAA_EIO;
    if (host.stop)
        return RTAA_ECANCEL;
    if (in && n == EHCI_TIMEOUT)
        return 0; /* Idle poll. Negative read results end a receiver session. */
    connected = 0;
    return n == EHCI_TIMEOUT ? RTAA_ETIMEOUT : RTAA_EIO;
}

static int read_bulk(void *ctx, uint8_t *buf, size_t size, uint32_t timeout)
{
    (void)ctx;
    return transfer(1, buf, size, timeout);
}
static int write_bulk(void *ctx, const uint8_t *buf, size_t size, uint32_t timeout)
{
    (void)ctx;
    return transfer(0, (uint8_t *)buf, size, timeout);
}
static void cancel(void *ctx)
{
    (void)ctx;
    host.stop = 1;
}
static const rtaa_transport bulk = {NULL, read_bulk, write_bulk, NULL, cancel, NULL};

/* The EHCI registers answer only while the host clocks run. */
static int controller_ready(void)
{
    return (KSEG1(CTL_PHYS)[0x1C / 4] & HOST_CLOCKS) == HOST_CLOCKS &&
           (host.regs[0] & 0xFFFF00FFu) == 0x01000010u;
}

static BOOL control(DWORD code, PBYTE in, DWORD in_len, PBYTE out, DWORD out_len, PDWORD got)
{
    if (got)
        *got = 0;
    if (code != IOCTL_AAU_START && code != IOCTL_AAU_CONNECT && code != IOCTL_AAU_STOP &&
        code != IOCTL_AAU_PORT)
        return rtaa_wince_ioctl(&bulk, code, in, in_len, out, out_len, got);

    int32_t result;
    DWORD timeout;
    if (!opened || !out || out_len != sizeof(result) || !got)
        goto invalid;
    if (code == IOCTL_AAU_CONNECT) {
        if (!host.taken || host.stop || host.broken || connected || !in || in_len != sizeof(timeout))
            goto invalid;
        memcpy(&timeout, in, sizeof(timeout));
        if (!timeout || timeout > INT32_MAX)
            goto invalid;
        result = ehci_connect(&host, timeout);
        connected = result == EHCI_OK;
    } else if (in_len) {
        goto invalid;
    } else if (code == IOCTL_AAU_PORT) {
        result = host.taken || !controller_ready() ? AAU_PORT_UNAVAILABLE :
                 ehci_present(&host) ? AAU_PORT_PRESENT : AAU_PORT_ABSENT;
    } else if (code == IOCTL_AAU_START) {
        if (host.taken)
            goto invalid;
        if (!controller_ready())
            result = EHCI_NODEV;
        else {
            host.stop = 0;
            result = ehci_start(&host);
        }
    } else {
        result = stop();
    }
    memcpy(out, &result, sizeof(result));
    *got = sizeof(result);
    return TRUE;
invalid:
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL AAU_IOControl(DWORD ctx, DWORD code, PBYTE in, DWORD in_len, PBYTE out, DWORD out_len, PDWORD got)
{
    (void)ctx;
    /* Cancellation must reach the polling loop while the caller owns io. */
    if (code == RTAA_CE_CANCEL)
        return rtaa_wince_ioctl(&bulk, code, in, in_len, out, out_len, got);
    EnterCriticalSection(&io);
    BOOL ok = control(code, in, in_len, out, out_len, got);
    LeaveCriticalSection(&io);
    return ok;
}

BOOL WINAPI DllMain(HANDLE module, DWORD reason, LPVOID reserved)
{
    (void)module;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        InitializeCriticalSection(&io);
    else if (reason == DLL_PROCESS_DETACH)
        DeleteCriticalSection(&io);
    return TRUE;
}
