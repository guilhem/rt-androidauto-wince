/* SPDX-License-Identifier: GPL-3.0-only */
#define FILE_DEVICE_UNKNOWN 0x22
#define METHOD_BUFFERED 0
#define FILE_ANY_ACCESS 0
#define CTL_CODE(device, func, method, access) \
    (((device) << 16) | ((access) << 14) | ((func) << 2) | (method))
