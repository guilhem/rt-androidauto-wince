# rt-androidauto-wince

Connect a Windows CE 6 stream driver to the [rt-androidauto receiver](https://github.com/guilhem/rt-androidauto).
Firmware developers can test the transport on Linux, use it with their own USB host,
or build the optional Au1300 driver for a Windows CE MIPS II lab.

**The Au1300 driver takes control of a running USB controller.** It has only been
tested in emulation. Loading it on other hardware or while other clients are
using the bus could hang the unit or corrupt data. The default tests never load it.

## Test without a device

Use Git, Make, a C11 compiler and POSIX threads on Linux.

```sh
git clone --recurse-submodules https://github.com/guilhem/rt-androidauto-wince.git
cd rt-androidauto-wince
make check
```

Look for `Windows CE transport and driver contract passed` followed by the
EHCI controller model's `all ok`. The tests use the pinned core's actual
`rtaa_write_all` and Android Open Accessory (AOA) code. They need no SDK,
firmware, phone or TLS libraries.

## Choose a USB host

| Component | Responsibility |
| --- | --- |
| [Portable core](core) | AOA negotiation, framing, TLS and receiver state |
| [Windows CE transport](src/transport.c) | Map an open handle to `rtaa_transport`, with timed transfers, cancellation and a monotonic clock |
| [Stream driver helper](src/driver.c) | Validate requests and dispatch them to the driver's bulk callbacks |
| [Optional Au1300 driver](drivers/au1300) | Poll a high-speed EHCI root port, switch a phone to accessory mode and return the controller on shutdown |

On other boards, implement the bulk callbacks for the board's USB host and
call `rtaa_wince_ioctl` from its stream driver. See the [API](include/rtaa_wince.h)
and [driver contract](docs/driver.md). The firmware owns driver registration,
USB ownership, device matching, audio, video, input, credentials and deployment.

## Build for MIPS II

Use Clang Retro with the `mipsel-pc-wince6.0-gnu` target, LLD, llvm-lib and
llvm-dlltool. Set `CLANG_BIN` to their directory and `CE_INCLUDE` to a directory
with target-compatible `windows.h`, `winioctl.h` and `string.h` declarations.
The board driver also needs `pkfuncs.h`. SDK headers are external.

```sh
make mips      # build/rtaa_wince.lib
make au1300    # also build/rtaausb.dll for the Au1300 lab
```

Requests carry up to 4,096 bytes. To use the Au1300 driver's full 16 KiB
transfers, add `CFLAGS=-DRTAA_CE_CHUNK=16384u` and compile your application
with the same definition. The driver rejects larger requests than its own limit.

Link the transport library with your receiver, CE runtime and CoreDLL imports.
Keep the port alive until the receiver closes the transport. With a fresh
port and an exclusive handle already connected in accessory mode, use
`rtaa_wince_open(&port, handle, &config.transport)`. On `RTAA_OK` the transport
owns the handle. On failure the caller still owns it. If receiver creation
fails after opening, cancel and close the transport yourself.

The library does not install a driver or supply entropy, a UTC clock or a
complete runtime for TLS. See the [core TLS requirements](https://github.com/guilhem/rt-androidauto/blob/429c3969c399aaed91ff4b79f786f1b3b55c1bde/docs/tls-backends.md).

## License and origin

GPL-3.0-only. The Au1300 driver and controller model adapt MIT-licensed code
from [medianav-android-auto](https://github.com/EllieCZSK/medianav-android-auto/tree/2104a4322d5b96d3e65e9abd85e091792e55397d)
(`platform/wince/aausb.*`, `platform/ehci`, `tests/test_ehci.c`).
Keep the [original MIT notice](drivers/au1300/LICENSE) with those files.
