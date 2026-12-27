# Windows CE driver contract

## Generic stream interface

Use one exclusive handle per session. The firmware must restrict access to
trusted callers. Finish USB configuration before passing the handle to
`rtaa_wince_open`. The call sets up callbacks locally and does not probe the
device. Do not mix the version 1 IOCTLs with the original AAU driver's
`ReadFile` and `WriteFile` interface.

The [IOCTL codes](../include/rtaa_wince.h) select the wire format. Each
integer is a little-endian 32-bit value. There are no embedded pointers.

| Request | Input | Output |
| --- | --- | --- |
| RTAA_CE_READ | Timeout in ms | Signed result followed by that many bytes if positive |
| RTAA_CE_WRITE | Timeout in ms followed by payload | Signed result |
| RTAA_CE_CANCEL | Empty | Empty |

The timeout range is 1 through 2147483647 ms. The payload or requested read
capacity is 1 through `RTAA_CE_CHUNK` bytes per request, 4096 by default. A result is a byte count or a
negative RTAA error. Return zero for an idle receiver poll. The receiver ends
its session on a negative read. Return `RTAA_EDETACHED` when the device left the
port, even if another one is already there. Use `rtaa_write_all` to continue short writes
under a single deadline. Never replay a failed transfer automatically.

Serialize data calls. A second thread may cancel a blocked call. Cancellation
must interrupt the backend and remain effective until a new session. Join all
callers before closing or unloading. Sample the port clock at least once
per 32-bit tick period (about 49 days) to track wraps.

## Optional Au1300 lab driver

This controller has fixed physical register addresses and uses uncached
MIPS DMA memory. It assumes the Media Nav 9.1.3 controller layout and a
running, idle Jungo host stack. It cannot determine whether other clients
are using the bus. Run from RAM, remove external storage, allow the stock
stack to settle and ensure exclusive use before takeover. Keep Jungo loaded.
Do not use a hub, suspend the unit or start another USB client during a session.

Before a session, `IOCTL_AAU_PORT` without input tells whether a root port has
a device. It returns `AAU_PORT_ABSENT`, `AAU_PORT_PRESENT` or
`AAU_PORT_UNAVAILABLE`. The last one means the controller is unclocked or a
session holds it, so keep the previous state. The request only reads registers.

1. With the stream driver registered and opened exclusively, issue
   `IOCTL_AAU_START` without input. Check both the Win32 result and the
   signed 32-bit EHCI status. Only `EHCI_OK` means success.
2. Issue `IOCTL_AAU_CONNECT` with a positive 32-bit detection timeout in ms.
   USB reset, control transfers and AOA re-enumeration take additional time.
   The driver negotiates AOA through the core. Reattachment must use the same
   root port. Do not negotiate a second time in the application.
3. On success use the generic transport. Cancel and join any blocked caller
   before shutdown. `IOCTL_AAU_STOP` returns the controller and reports its
   status. Closing the handle also attempts that cleanup. Deregister only
   after close. After an uncertain transfer, the driver rejects further
   data and CONNECT requests. To recover on an open handle, issue STOP,
   then START and CONNECT. Check the result of each step.
4. If the controller fails to halt, the driver retains its DMA allocation
   and reports failure. Stop using the port. Lab recovery may require a
   power cycle. Recovery on physical hardware is unverified.

## Evidence and limits

The host tests exercise the IOCTL contract and a software EHCI model.
A separate private QEMU lab booted Windows CE 6 MIPS, registered the driver,
negotiated AOA with a simulated phone, compared a 513-byte echo, cancelled a
blocked read and restarted. It also read a 1024-byte echo in two calls
(513 and 511 bytes), detected unplug during a read and verified that the
stock stack could read a marker from a virtual USB stick after handoff.
The lab image, emulator extensions and SDK are outside this repository.

The echo peer does not run Android Auto. Real USB timing, DMA coherency,
power transitions, process death, audio, video and an end-to-end phone
session remain unverified. In particular, emulation cannot rule out the
intermittent final-word corruption seen on the original hardware.
