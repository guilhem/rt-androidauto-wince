/* SPDX-License-Identifier: MIT */
#ifndef AAUSB_H
#define AAUSB_H
#include <windows.h>
#include <winioctl.h>

/* Au1300 only. Each successful request returns one signed 32-bit EHCI result. */
#define AAU_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_AAU_START   AAU_IOCTL(1)
#define IOCTL_AAU_CONNECT AAU_IOCTL(2) /* in: DWORD phone detection timeout in ms */
#define IOCTL_AAU_STOP    AAU_IOCTL(3)

#endif
