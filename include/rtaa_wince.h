/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef RTAA_WINCE_H
#define RTAA_WINCE_H

#include <windows.h>
#include <winioctl.h>
#include <rtaa/core.h>

/* Version 1. Reserve new function codes for incompatible wire formats. */
#define RTAA_CE_READ   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x910, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RTAA_CE_WRITE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x911, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define RTAA_CE_CANCEL CTL_CODE(FILE_DEVICE_UNKNOWN, 0x912, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Largest payload of one request. Build the application and the driver with the same value. */
#ifndef RTAA_CE_CHUNK
#define RTAA_CE_CHUNK 4096u
#endif

typedef struct
{
    HANDLE handle;
    uint64_t ticks;
    uint8_t packet[sizeof(uint32_t) + RTAA_CE_CHUNK];
} rtaa_wince;

#ifdef __cplusplus
extern "C" {
#endif

/* Supply a fresh port and an exclusive, connected stream handle. On success
 * the transport owns the handle. Serialize I/O, join before close. Only
 * cancel may run concurrently with an I/O operation. */
int rtaa_wince_open(rtaa_wince *port, HANDLE handle, rtaa_transport *out);

/* Call from XXX_IOControl with a per-open backend. Provide read, write and
 * sticky cancel. The stream driver owns synchronization, detach and cleanup. */
BOOL rtaa_wince_ioctl(const rtaa_transport *bulk, DWORD code, PBYTE in, DWORD in_len,
                      PBYTE out, DWORD out_len, PDWORD got);

#ifdef __cplusplus
}
#endif
#endif
