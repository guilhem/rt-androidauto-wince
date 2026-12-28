# rt-androidauto-wince

Connect a Windows CE 6 stream driver to the Android Auto receiver. This library gives firmware developers timed USB reads and writes that can be cancelled. Test it on Linux, use your own USB host or build the optional Au1300 driver for a MIPS II lab.

[Receiver library](https://github.com/guilhem/rt-androidauto) · [Media Nav firmware](https://github.com/guilhem/medianav-firmware) · [Driver contract](docs/driver.md)

## Test without a device

You need Linux with Git, Make, a C11 compiler and POSIX threads.

```sh
git clone --recurse-submodules \
  https://github.com/guilhem/rt-androidauto-wince.git
cd rt-androidauto-wince
make check
```

A successful run prints `Windows CE transport and driver contract passed`, then the EHCI controller model ends with `all ok`. The tests run the pinned core's actual `rtaa_write_all` and Android Open Accessory (AOA) code against Windows API stand-ins and a software controller. They need no SDK, firmware, phone or TLS library.

In an existing clone, fetch the pinned core with `git submodule update --init`.

## Choose a USB host

> [!CAUTION]
> The Au1300 driver takes control of a running USB controller. It has only been tested in emulation. Loading it on other hardware, or while other clients use the bus, could hang the unit or corrupt data. The host tests never load it.

```mermaid
flowchart TB
    app[Receiver application] --> transport[Windows CE transport]
    transport -->|DeviceIoControl| driver[Your stream driver]
    transport -->|DeviceIoControl| lab[Au1300 lab driver]
```

| Component | Responsibility |
| --- | --- |
| [Receiver core](https://github.com/guilhem/rt-androidauto) (submodule `core`) | AOA negotiation, framing, TLS and receiver state |
| [Windows CE transport](src/transport.c) | Map an open handle to `rtaa_transport`, with timed transfers, cancellation and a monotonic clock |
| [Stream driver helper](src/driver.c) | Validate requests and dispatch them to the driver's bulk callbacks |
| [Optional Au1300 driver](drivers/au1300) | Poll a high-speed EHCI root port, switch a phone to accessory mode and return the controller on shutdown |

On other boards, implement the bulk callbacks for your USB host and call `rtaa_wince_ioctl` from your stream driver. The [API](include/rtaa_wince.h) and [driver contract](docs/driver.md) define the requests. Your firmware owns driver registration, USB ownership, device matching, audio, video, input, credentials and deployment.

## Build for MIPS II

You need [Clang Retro](https://github.com/clang-retro) with the `mipsel-pc-wince6.0-gnu` target, LLD, llvm-lib and llvm-dlltool. Set `CLANG_BIN` to their directory. Set `CE_INCLUDE` to a directory with target-compatible `windows.h`, `winioctl.h` and `string.h`. The Au1300 driver also needs `pkfuncs.h`. These SDK headers are not part of this repository.

```sh
export CLANG_BIN=/path/to/clang-retro/bin
export CE_INCLUDE=/path/to/ce/include
make mips      # build/rtaa_wince.lib
make au1300    # also build/rtaausb.dll
```

Requests carry up to 4,096 bytes. For the Au1300 driver's full 16 KiB transfers, run `make au1300 CFLAGS=-DRTAA_CE_CHUNK=16384u` and compile your application with the same definition. The driver rejects requests larger than its own limit.

## Connect it to the receiver

Link the transport library with your receiver, CE runtime and CoreDLL imports. Open an exclusive handle to a device already in accessory mode, then pass a zero-initialized port to the transport.

```c
static rtaa_wince port;
int rc = rtaa_wince_open(&port, handle,
                         &config.transport);
```

- On `RTAA_OK` the transport owns the handle. On failure you still own it.
- Keep `port` alive until the receiver closes the transport.
- If receiver creation fails after a successful open, cancel and close the transport yourself.
- Serialize reads and writes. Only cancel may run concurrently, and all callers must finish before close.

The library installs no driver and supplies no entropy, UTC clock or TLS runtime. Your application provides these and the head-unit credentials. See the [core TLS requirements](https://github.com/guilhem/rt-androidauto/blob/89fbfa50ce4685d6793c3234cec4c666046e85ba/docs/tls-backends.md). The [Media Nav firmware](https://github.com/guilhem/medianav-firmware) uses this library, and its [build rules](https://github.com/guilhem/medianav-firmware/blob/main/projection/rt.mk) show one BearSSL integration with 16 KiB transfers.

## What the tests cover

Host tests cover the request contract and a software EHCI model. A [private QEMU lab](docs/driver.md#evidence-and-limits) also exercised the driver on Windows CE 6 MIPS with a simulated phone. That lab is outside this repository. Real USB timing, DMA coherency, power transitions, audio, video and an end-to-end phone session remain unverified.

## License and origin

[GPL-3.0-only](LICENSE). The Au1300 driver and controller model adapt MIT-licensed code from [medianav-android-auto](https://github.com/EllieCZSK/medianav-android-auto/tree/2104a4322d5b96d3e65e9abd85e091792e55397d) (`platform/wince/aausb.*`, `platform/ehci`, `tests/test_ehci.c`). Keep the [original MIT notice](drivers/au1300/LICENSE) with those files.
