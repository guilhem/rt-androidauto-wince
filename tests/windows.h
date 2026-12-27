/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef TEST_WINDOWS_H
#define TEST_WINDOWS_H
#include <stdint.h>
typedef void *HANDLE;
typedef int BOOL;
typedef uint32_t DWORD, *PDWORD;
typedef uint8_t *PBYTE;
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define ERROR_INVALID_PARAMETER 87
DWORD GetTickCount(void);
void SetLastError(DWORD error);
BOOL CloseHandle(HANDLE handle);
BOOL DeviceIoControl(HANDLE handle, DWORD code, void *in, DWORD in_len,
                     void *out, DWORD out_len, PDWORD got, void *overlapped);
#endif
