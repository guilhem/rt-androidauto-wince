/* SPDX-License-Identifier: GPL-3.0-only */
#include "rtaa_wince.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>

#ifdef NDEBUG
#error Tests require assertions
#endif

static rtaa_transport stream;
static rtaa_wince port;
static DWORD ticks = UINT32_MAX - 2, closed, calls, budget;
static int progress, fault;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event = PTHREAD_COND_INITIALIZER;
static int waiting, cancelled, block_read;

DWORD GetTickCount(void) { return ticks; }
void SetLastError(DWORD error) { assert(error == ERROR_INVALID_PARAMETER); }
BOOL CloseHandle(HANDLE h)
{
    assert(h == &port);
    ++closed;
    return TRUE;
}

static int read_usb(void *ctx, uint8_t *data, size_t size, uint32_t timeout)
{
    assert(ctx == &port && size && timeout);
    pthread_mutex_lock(&lock);
    if (block_read)
    {
        waiting = 1;
        pthread_cond_signal(&event);
        while (!cancelled)
            pthread_cond_wait(&event, &lock);
    }
    int result = cancelled ? RTAA_ECANCEL : progress;
    pthread_mutex_unlock(&lock);
    if (result > 0 && (size_t)result <= size)
        memset(data, 42, (size_t)result);
    return result;
}

static int write_usb(void *ctx, const uint8_t *data, size_t size, uint32_t timeout)
{
    assert(ctx == &port && size <= RTAA_CE_CHUNK && timeout == budget);
    assert(*data == (uint8_t)calls);
    ++calls;
    ticks += 2;
    budget -= 2;
    return progress;
}

static void cancel_usb(void *ctx)
{
    assert(ctx == &port);
    pthread_mutex_lock(&lock);
    cancelled = 1;
    pthread_cond_signal(&event);
    pthread_mutex_unlock(&lock);
}

static const rtaa_transport backend = {&port, read_usb, write_usb, NULL, cancel_usb, NULL};

BOOL DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD in_len, void *out,
                     DWORD out_len, PDWORD got, void *overlapped)
{
    assert(h == &port && !overlapped);
    if (fault == 1)
        return FALSE;
    BOOL ok = rtaa_wince_ioctl(&backend, code, in, in_len, out, out_len, got);
    if (fault == 2)
        *got = 3;
    if (fault == 3)
        ++*got;
    return ok;
}

static void *blocked_reader(void *unused)
{
    (void)unused;
    uint8_t byte;
    assert(stream.read(stream.ctx, &byte, 1, 1000) == RTAA_ECANCEL);
    return NULL;
}

int main(void)
{
    alarm(10);
    uint8_t data[RTAA_CE_CHUNK + 5] = {0, 1, 2};
    assert(rtaa_wince_open(&port, INVALID_HANDLE_VALUE, &stream) == RTAA_EINVAL);
    assert(rtaa_wince_open(&port, &port, &stream) == RTAA_OK);
    assert(stream.write(stream.ctx, NULL, 1, 10) == RTAA_EINVAL);
    assert(stream.read(stream.ctx, NULL, 0, 10) == 0);
    assert(stream.read(stream.ctx, data, 1, 0) == RTAA_EINVAL);
    assert(stream.read(stream.ctx, data, 1, UINT32_MAX) == RTAA_EINVAL);
    uint64_t before = stream.now_ms(stream.ctx);
    progress = 1;
    budget = 10;
    assert(rtaa_write_all(&stream, data, 3, 10) == RTAA_OK);
    assert(calls == 3 && stream.now_ms(stream.ctx) == before + 6);
    calls = 0;
    budget = 2;
    assert(rtaa_write_all(&stream, data, 2, 2) == RTAA_ETIMEOUT && calls == 1);
    calls = 0;
    budget = 20;
    progress = RTAA_CE_CHUNK;
    assert(stream.write(stream.ctx, data, sizeof(data), 20) == progress);
    progress = 2;
    assert(stream.read(stream.ctx, data, 3, 10) == 2 && data[0] == 42 && data[1] == 42 && data[2] == 2);
    assert(stream.read(stream.ctx, data, 1, 10) == RTAA_EIO);
    progress = 0;
    assert(stream.read(stream.ctx, data, 1, 10) == 0);
    progress = RTAA_ETIMEOUT;
    assert(stream.read(stream.ctx, data, 1, 10) == RTAA_ETIMEOUT);
    for (fault = 1; fault <= 3; ++fault)
        assert(stream.read(stream.ctx, data, 1, 10) == RTAA_EIO);
    fault = 0;

    DWORD got = 9;
    uint8_t request[6] = {0};
    assert(!rtaa_wince_ioctl(&backend, RTAA_CE_READ, request, 4, data, 5, &got) && !got);
    request[1] = 1;
    assert(!rtaa_wince_ioctl(&backend, RTAA_CE_READ, request + 1, 3, data, 5, &got));
    assert(!rtaa_wince_ioctl(&backend, RTAA_CE_READ, request + 1, 4, data, RTAA_CE_CHUNK + 5, &got));
    assert(!rtaa_wince_ioctl(&backend, RTAA_CE_WRITE, request + 1, 4, data, 4, &got));
    assert(!rtaa_wince_ioctl(&backend, 0, request + 1, 4, data, 5, &got));
    progress = 1;
    assert(rtaa_wince_ioctl(&backend, RTAA_CE_READ, request + 1, 4, data + 1, 5, &got));
    assert(got == 5 && data[5] == 42);

    pthread_t thread;
    block_read = 1;
    assert(!pthread_create(&thread, NULL, blocked_reader, NULL));
    pthread_mutex_lock(&lock);
    while (!waiting)
        pthread_cond_wait(&event, &lock);
    pthread_mutex_unlock(&lock);
    stream.cancel(stream.ctx);
    assert(!pthread_join(thread, NULL));
    assert(stream.read(stream.ctx, data, 1, 10) == RTAA_ECANCEL);
    stream.close(stream.ctx);
    stream.close(stream.ctx);
    assert(closed == 1 && stream.read(stream.ctx, data, 1, 10) == RTAA_ESTATE);
    puts("Windows CE transport and driver contract passed");
    return 0;
}
