/* SPDX-License-Identifier: GPL-3.0-only */
#include "rtaa_wince.h"
#include <string.h>

static uint64_t now_ms(void *ctx)
{
    rtaa_wince *port = ctx;
    /* Sample at least once per 32-bit tick period while the stream is open. */
    port->ticks += (uint32_t)(GetTickCount() - (uint32_t)port->ticks);
    return port->ticks;
}

static int transfer(rtaa_wince *port, uint8_t *dst, const uint8_t *src, size_t size, uint32_t timeout)
{
    if (!port->handle)
        return RTAA_ESTATE;
    if (!timeout || timeout > INT32_MAX || (!dst && !src && size))
        return RTAA_EINVAL;
    if (!size)
        return 0;
    DWORD count = size > RTAA_CE_CHUNK ? RTAA_CE_CHUNK : (DWORD)size;
    DWORD got = 0;
    int32_t result;
    BOOL ok;
    if (src)
    {
        memcpy(port->packet, &timeout, sizeof(timeout));
        memcpy(port->packet + sizeof(timeout), src, count);
        ok = DeviceIoControl(port->handle, RTAA_CE_WRITE, port->packet, sizeof(timeout) + count,
                             &result, sizeof(result), &got, NULL);
    }
    else
    {
        ok = DeviceIoControl(port->handle, RTAA_CE_READ, &timeout, sizeof(timeout),
                             port->packet, sizeof(result) + count, &got, NULL);
        if (ok && got >= sizeof(result))
            memcpy(&result, port->packet, sizeof(result));
    }
    if (!ok || got < sizeof(result) || result > (int32_t)count)
        return RTAA_EIO;
    DWORD bytes = dst && result > 0 ? (DWORD)result : 0;
    if (got != sizeof(result) + bytes)
        return RTAA_EIO;
    if (bytes)
        memcpy(dst, port->packet + sizeof(result), bytes);
    return result;
}

static int read_bulk(void *ctx, uint8_t *data, size_t size, uint32_t timeout)
{
    return transfer(ctx, data, NULL, size, timeout);
}

static int write_bulk(void *ctx, const uint8_t *data, size_t size, uint32_t timeout)
{
    return transfer(ctx, NULL, data, size, timeout);
}

static void cancel(void *ctx)
{
    rtaa_wince *port = ctx;
    DWORD got = 0;
    if (port->handle)
        DeviceIoControl(port->handle, RTAA_CE_CANCEL, NULL, 0, NULL, 0, &got, NULL);
}

static void close_stream(void *ctx)
{
    rtaa_wince *port = ctx;
    if (port->handle)
    {
        CloseHandle(port->handle);
        port->handle = NULL;
    }
}

int rtaa_wince_open(rtaa_wince *port, HANDLE handle, rtaa_transport *out)
{
    if (!port || !handle || handle == INVALID_HANDLE_VALUE || !out)
        return RTAA_EINVAL;
    port->handle = handle;
    port->ticks = GetTickCount();
    *out = (rtaa_transport){port, read_bulk, write_bulk, now_ms, cancel, close_stream};
    return RTAA_OK;
}
