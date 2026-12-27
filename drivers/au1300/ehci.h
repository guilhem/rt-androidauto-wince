/* Minimal EHCI host for one high-speed device on a root port: enough to switch an Android phone to
   accessory mode and move bulk data. No hubs, no full/low-speed devices, no interrupts (polled).
   It borrows a controller another driver has set up and keeps idle, and puts its state back.
   The platform supplies the register and DMA memory pointers, a delay and a tick count. Accessory
   negotiation and descriptor checks come from core/src/aoa.c, which needs to be linked in. */
#ifndef EHCI_H
#define EHCI_H
#include <stddef.h>
#include <stdint.h>

#define EHCI_MEM_SIZE 0xA000    /* uncached, physically contiguous, 4 KB aligned */
#define EHCI_BULK_MAX 16384     /* largest single bulk transfer */

/* Results (negative) */
enum { EHCI_OK = 0, EHCI_ERR = -1, EHCI_TIMEOUT = -2, EHCI_GONE = -3, EHCI_STALL = -4, EHCI_NODEV = -5,
       EHCI_NOAOA = -6 /* a device answered, but it has no accessory mode (a USB stick) */ };

typedef struct {
    /* set by the platform before ehci_start */
    volatile uint32_t *regs;    /* capability registers (operational ones follow CAPLENGTH) */
    uint8_t *mem;               /* EHCI_MEM_SIZE bytes, uncached */
    uint32_t mem_phys;          /* bus address of mem */
    void (*delay_ms)(unsigned ms);
    uint32_t (*now_ms)(void);   /* millisecond tick count; may wrap */
    void (*log)(const char *fmt, ...);
    void (*lock)(void *h), (*unlock)(void *h);  /* optional; needed when a reader and a writer thread can time out at once */
    void (*sync)(void);         /* optional; returns once everything written so far is in memory */
    const char *ident[6];       /* accessory strings: maker, model, description, version, URI, serial */

    /* state */
    volatile uint32_t *op;
    int ports, port;            /* root ports; the one the device is on (-1 none) */
    volatile int stop;          /* set from another thread to end waits; clear it before ehci_start */
    volatile int taken, busy;   /* the controller is ours; calls in progress */
    int tail[3];                /* per queue: its idle descriptor, where the next transfer goes */
    int toggle[3];              /* per bulk queue: the data toggle by our own count */
    volatile int broken;        /* a timeout left bulk data in doubt: connect again */
    unsigned troubles;          /* transfers that needed repeats or looked wrong; the first few are logged */
    uint32_t old_cmd, old_intr, old_async;  /* the stock driver's registers, put back by ehci_halt */
    uint16_t vid, pid;
    uint8_t ep_in, ep_out;
    uint16_t mps_in, mps_out;
    size_t read_pos, read_end;  /* remainder in IN_BUF, drained before resubmission */
} ehci;

int ehci_start(ehci *h);                            /* pause the stock driver's schedule and run ours */
int ehci_halt(ehci *h);  /* Only release DMA storage after successful handoff. */
int ehci_connect(ehci *h, unsigned timeout_ms);     /* wait for a phone, switch it to accessory mode, open bulk */
/* Bytes moved, or <0. timeout_ms 0 waits for ever. A timeout may move part of the data: that count is
   returned, and the caller continues from there. EHCI_TIMEOUT means nothing moved and the call may be
   repeated. When that cannot be known the call returns EHCI_ERR, and so does every bulk call until
   the next ehci_connect. */
int ehci_bulk(ehci *h, int in, uint8_t *buf, size_t len, unsigned timeout_ms);
size_t ehci_last_in(ehci *h, uint8_t *buf, size_t len); /* the DMA buffer of the last bulk read as it is now */
uint32_t ehci_portsc(ehci *h, int port);
int ehci_present(ehci *h);  /* a device on any root port, also before ehci_start; reads only */
/* The session's device has left its port. Still true once another device has taken its place. */
int ehci_unplugged(ehci *h);

#endif
