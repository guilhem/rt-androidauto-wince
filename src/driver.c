/* SPDX-License-Identifier: GPL-3.0-only */
#include "rtaa_wince.h"
#include <string.h>

BOOL rtaa_wince_ioctl(const rtaa_transport *bulk, DWORD code, PBYTE in, DWORD in_len,
                      PBYTE out, DWORD out_len, PDWORD got)
{
    uint32_t timeout;
    int32_t result;
    DWORD count;

    if (got)
        *got = 0;
    if (!bulk || !bulk->cancel || !bulk->read || !bulk->write)
        goto invalid;
    if (code == RTAA_CE_CANCEL && !in_len && !out_len)
    {
        bulk->cancel(bulk->ctx);
        return TRUE;
    }
    if (!got || !in || in_len < sizeof(timeout) || !out || out_len < sizeof(result))
        goto invalid;
    /* Caller buffers need not be word-aligned on MIPS. */
    memcpy(&timeout, in, sizeof(timeout));
    if (!timeout || timeout > INT32_MAX)
        goto invalid;
    if (code == RTAA_CE_READ && in_len == sizeof(timeout))
    {
        count = out_len - sizeof(result);
        if (!count || count > RTAA_CE_CHUNK)
            goto invalid;
        result = bulk->read(bulk->ctx, out + sizeof(result), count, timeout);
    }
    else if (code == RTAA_CE_WRITE && out_len == sizeof(result))
    {
        count = in_len - sizeof(timeout);
        if (!count || count > RTAA_CE_CHUNK)
            goto invalid;
        result = bulk->write(bulk->ctx, in + sizeof(timeout), count, timeout);
    }
    else
        goto invalid;

    if (result > (int32_t)count)
        result = RTAA_EIO;
    memcpy(out, &result, sizeof(result));
    *got = sizeof(result);
    if (code == RTAA_CE_READ && result > 0)
        *got += (DWORD)result;
    return TRUE;

invalid:
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}
