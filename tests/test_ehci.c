/* Tests platform/ehci against a software model of an EHCI controller with a fake Android phone on a
   root port. The model runs whenever the driver waits (delay_ms), walks the async schedule the
   driver built in memory and carries out its transfer descriptors the way the spec describes:
   overlay fetch, data toggles from the queue head or the descriptor, short packets to the alternate
   next pointer, halts on stall. It checks what a real controller would silently get wrong. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ehci.h"

#define FAIL(...) do { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)
#define CHECK(c) do { if (!(c)) FAIL("%s", #c); } while (0)

/* ---- controller model ---- */
static uint32_t regs[64];
#define OP (regs + 4)               /* CAPLENGTH 0x10 */
static uint8_t pool[EHCI_MEM_SIZE + 4096];
static uint8_t *mem;
#define PHYS 0x20000000u
#define NPORTS 2
#define PHONE_PORT 1
#define STOCK_CMD 0x00020031u        /* what the unit's own driver leaves running (visit 2) */
#define STOCK_LIST 0x01234560u
static int resetting[NPORTS];
static unsigned now;                /* ms */
static unsigned step = 1;           /* what one delay_ms(1) really takes */
static uint32_t tick_base;

static uint32_t *ptr(uint32_t phys)
{
    if (phys < PHYS || phys >= PHYS + EHCI_MEM_SIZE) FAIL("pointer %08x outside the DMA memory", phys);
    return (uint32_t *)(mem + (phys - PHYS));
}

/* ---- fake phone ---- */
static struct {
    int attached, accessory, addr, configured, stall_out, no_aoa, vendor;  /* no_aoa: a USB stick; vendor: requests only phones know */
    unsigned gone_at, back_at;      /* drops off the bus, then comes back in accessory mode (0 none) */
    int toggle[16][2];              /* [ep][in] */
    uint8_t setup[8];
    int pending_addr;
    char ident[6][64];
    int start_seen;
    uint8_t rx[65536]; size_t nrx;  /* bulk OUT received */
    uint8_t tx[65536]; size_t ntx, txpos;  /* bulk IN queued */
    int zlps;
    int late;                       /* 64 bytes of the next bulk IN reach memory this many ms after its status */
    int late_tail;                  /* or its last 3 bytes */
    int port_late;                  /* the port notices an unplugged phone this many ms late */
    int hold;                       /* bulk pauses between packets and leaves the transfer running */
    size_t room;                    /* with hold: bytes the phone still takes */
    int errors;                     /* with hold: the pause comes with a transaction error */
    int small;                      /* accessory endpoints claim 64 byte packets */
    int never_back, decoy;          /* stays away after start; something else is on port 0 meanwhile */
} ph;
static uint8_t late_data[64], *late_to;
static size_t late_n;

static const uint8_t dev_desc[18] = { 18, 1, 0, 2, 0, 0, 0, 64, 0xD1, 0x18, 0xE7, 0x4E, 0, 1, 1, 2, 3, 1 };
static const uint8_t mtp_cfg[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 250,
    9, 4, 0, 0, 2, 6, 1, 1, 0,
    7, 5, 0x81, 2, 0, 2, 0,  7, 5, 0x01, 2, 0, 2, 0 };
static const uint8_t stick_cfg[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 250,
    9, 4, 0, 0, 2, 8, 6, 80, 0,
    7, 5, 0x81, 2, 0, 2, 0,  7, 5, 0x01, 2, 0, 2, 0 };
/* accessory + ADB, endpoints listed out before in, to check the parser does not rely on order */
static const uint8_t acc_cfg[] = { 9, 2, 55, 0, 2, 1, 0, 0x80, 250,
    9, 4, 0, 0, 2, 0xFF, 0xFF, 0, 0,
    7, 5, 0x01, 2, 0, 2, 0,  7, 5, 0x81, 2, 0, 2, 0,
    9, 4, 1, 0, 2, 0xFF, 0x42, 1, 0,
    7, 5, 0x82, 2, 0, 2, 0,  7, 5, 0x02, 2, 0, 2, 0 };

static uint8_t small_cfg[sizeof acc_cfg];

static void phone_plug(int accessory)
{
    int keep_stall = ph.stall_out;
    memset(ph.toggle, 0, sizeof ph.toggle);
    ph.attached = 1; ph.accessory = accessory; ph.addr = 0; ph.configured = 0; ph.gone_at = ph.back_at = 0;
    ph.stall_out = keep_stall;
}

/* One control transaction stage. Returns bytes moved, -1 stall. */
static int phone_control(int pid, uint8_t *buf, int len)
{
    int type = ph.setup[0], req = ph.setup[1];
    int value = ph.setup[2] | ph.setup[3] << 8, index = ph.setup[4] | ph.setup[5] << 8;
    int wlen = ph.setup[6] | ph.setup[7] << 8;
    if (pid == 2) {
        if (len != 8) FAIL("setup of %d bytes", len);
        memcpy(ph.setup, buf, 8);
        ph.vendor += (ph.setup[0] & 0x60) == 0x40;
        return 8;
    }
    if (pid == 1 && (type & 0x80)) {    /* IN data stage */
        const uint8_t *d = NULL;
        int n = 0;
        if (type == 0x80 && req == 6 && value == 0x0100) { d = dev_desc; n = 18; }
        else if (type == 0x80 && req == 6 && value == 0x0200) {
            d = ph.accessory ? acc_cfg : ph.no_aoa ? stick_cfg : mtp_cfg;
            n = ph.accessory ? (int)sizeof acc_cfg : (int)sizeof mtp_cfg;
            if (ph.small && ph.accessory) d = small_cfg;
        } else if (type == 0xC0 && req == 51 && !ph.accessory && !ph.no_aoa) {
            static const uint8_t v[2] = { 2, 0 };
            d = v; n = 2;
        } else return -1;
        if (n > wlen) n = wlen;
        if (n > len) n = len;
        memcpy(buf, d, (size_t)n);
        if (d == dev_desc && ph.accessory) { buf[10] = 0x01; buf[11] = 0x2D; }
        return n;
    }
    if (pid == 0 && !(type & 0x80) && wlen) {   /* OUT data stage */
        if (type == 0x40 && req == 52 && index < 6 && len <= 63) {
            memcpy(ph.ident[index], buf, (size_t)len);
            if (buf[len - 1] != 0) FAIL("accessory string %d not NUL terminated", index);
            return len;
        }
        return -1;
    }
    /* status stage: the request takes effect */
    if (type == 0 && req == 5) ph.pending_addr = value, ph.addr = value;
    else if (type == 0 && req == 9) {
        ph.configured = value;
        memset(ph.toggle, 0, sizeof ph.toggle);
    } else if (type == 0x40 && req == 53) {
        int i;
        for (i = 0; i < 6; i++) if (!ph.ident[i][0]) FAIL("start before string %d", i);
        ph.start_seen++;
        ph.gone_at = now + 50;
        ph.back_at = ph.never_back ? 0 : now + 400;
    }
    return 0;
}

/* ---- schedule execution ---- */
static void port_step(void)
{
    int p;
    for (p = 0; p < NPORTS; p++) {
        uint32_t *ps = &OP[17 + p];
        int here = p == PHONE_PORT && (ph.attached || (ph.port_late && ph.port_late--));
        /* change bits are not modelled: a plain array cannot do write-1-to-clear */
        if (p == 0) here = ph.decoy && !ph.attached;
        if (here && !(*ps & 1)) *ps |= 1;
        if (!here && (*ps & 1)) *ps &= ~(1u | 4u);
        if (*ps & 0x100) { resetting[p] = 1; *ps &= ~4u; }
        else if (resetting[p]) {
            resetting[p] = 0;
            if (here && p == PHONE_PORT) {
                *ps |= 4;
                phone_plug(ph.accessory);
            }
        }
    }
}

/* The transfer stays active after n bytes, as after a NAK: only the overlay shows them. */
static int pause_td(uint32_t *q, int len, int n, int mps, int *t)
{
    uint32_t tok = q[6];
    int flips = n / mps & 1;
    *t ^= flips;
    tok ^= (uint32_t)flips << 31;
    tok = (tok & ~0x7FFF0000u) | (uint32_t)(len - n) << 16;
    if (!((tok >> 8) & 3)) tok |= 1;       /* high-speed OUT is left in the PING state: no error */
    if (ph.errors) tok = (tok & ~0xC00u) | 0x800 | 0x08;
    q[6] = tok;
    q[7] += (uint32_t)n;
    return 0;
}

/* Executes the overlay's descriptor completely, or leaves it active on NAK. Returns 1 if it finished. */
static int exec_td(uint32_t *q)
{
    uint32_t tok = q[6];
    int pid = (tok >> 8) & 3, len = (tok >> 16) & 0x7FFF, dt = tok >> 31;
    int addr = q[1] & 0x7F, ep = (q[1] >> 8) & 0xF, dtc = (q[1] >> 14) & 1, mps = (q[1] >> 16) & 0x7FF;
    int in = pid == 1, n, i, packets, done;
    uint32_t start = q[7];
    uint8_t *buf = len ? (uint8_t *)ptr(start) : NULL;
    if (((q[1] >> 12) & 3) != 2) FAIL("queue head not high speed");
    if (!(q[2] & 0xC0000000u)) FAIL("queue head mult 0");
    /* the buffer page list must cover the bytes */
    for (i = 1; i < 5; i++)
        if (len && (start & 0xFFF) + (uint32_t)len > (uint32_t)i * 0x1000 && q[7 + i] != (start & ~0xFFFu) + (uint32_t)i * 0x1000)
            FAIL("buffer page %d wrong", i);
    if (!ph.attached || !(OP[17 + PHONE_PORT] & 4) || addr != ph.addr) {
        q[6] = (tok & ~0x80u) | 0x40 | 0x08;    /* halted, transaction error */
        return 1;
    }
    if (ep == 0) {
        int want = pid == 2 ? 0 : 1;
        if (!dtc) FAIL("control queue head without DTC");
        if (dt != want) FAIL("control stage toggle %d, want %d (pid %d)", dt, want, pid);
        n = phone_control(pid, buf, len);
        if (n < 0) { q[6] = (tok & ~0x80u) | 0x40; return 1; }
        done = n;
    } else {
        int *t = &ph.toggle[ep][in];
        if (dtc) FAIL("bulk queue head with DTC");
        if (!ph.configured) FAIL("bulk before SET_CONFIGURATION");
        if (dt != *t) FAIL("bulk ep %d %s toggle %d, device expects %d", ep, in ? "in" : "out", dt, *t);
        if (!in && ph.stall_out) { q[6] = (tok & ~0x80u) | 0x40; return 1; }
        if (in) {
            if (len % mps) FAIL("bulk IN cannot fit whole packets");
            if (ph.txpos == ph.ntx) return 0;    /* NAK */
            n = (int)(ph.ntx - ph.txpos);
            if (n > len) n = len;
            if (ph.hold && n < len && !(n % mps)) {
                memcpy(buf, ph.tx + ph.txpos, (size_t)n);
                ph.txpos += (size_t)n;
                return pause_td(q, len, n, mps, t);
            }
            if (ph.late) {
                memcpy(late_data, ph.tx + ph.txpos + 1024, 64);
                late_to = buf + 1024;
                late_n = 64;
                memcpy(buf, ph.tx + ph.txpos, 1024);
                memcpy(buf + 1088, ph.tx + ph.txpos + 1088, (size_t)n - 1088);
            } else if (ph.late_tail) {
                memcpy(late_data, ph.tx + ph.txpos + n - 3, 3);
                late_to = buf + n - 3;
                late_n = 3;
                ph.late = ph.late_tail;
                ph.late_tail = 0;
                memcpy(buf, ph.tx + ph.txpos, (size_t)n - 3);
            } else memcpy(buf, ph.tx + ph.txpos, (size_t)n);
            ph.txpos += (size_t)n;
        } else {
            n = len;
            if (ph.hold) {
                if ((size_t)n > ph.room) n = (int)(ph.room - ph.room % (size_t)mps);
                if (n < len || (!len && !ph.room)) {
                    if (n) memcpy(ph.rx + ph.nrx, buf, (size_t)n);
                    ph.nrx += (size_t)n;
                    ph.room -= (size_t)n;
                    return pause_td(q, len, n, mps, t);
                }
                ph.room -= (size_t)n;
            }
            if (!n) ph.zlps++;
            if (ph.nrx + (size_t)n > sizeof ph.rx) FAIL("rx overflow");
            if (n) memcpy(ph.rx + ph.nrx, buf, (size_t)n);
            ph.nrx += (size_t)n;
        }
        done = n;
        packets = n ? (n + mps - 1) / mps : 1;
        *t ^= packets & 1;
        dt ^= packets & 1;
    }
    q[6] = (tok & ~(0x80000000u | 0x7FFF0000u | 0x80u)) | (uint32_t)dt << 31 | (uint32_t)(len - done) << 16;
    q[7] = start + (uint32_t)done;
    return 1;
}

/* The queue heads as the controller left them. While the schedule runs they belong to it: a driver
   that writes one can undo a data toggle change, and the next packet is then silently dropped. */
static uint32_t left[3][12];
static int left_valid;

static void qh_owned(uint32_t head, int check)
{
    uint32_t qp = head;
    int i;
    for (i = 0; i < 3; i++) {
        uint32_t *q = ptr(qp & ~0x1Fu);
        if (check && memcmp(left[i], q, sizeof left[i])) FAIL("queue head %d changed while the schedule runs", i);
        memcpy(left[i], q, sizeof left[i]);
        qp = q[0];
    }
}

static void async_step(void)
{
    uint32_t head = OP[6], qp = head;
    int guard;
    if (!(OP[0] & 1) || !(OP[0] & 0x20) || head == STOCK_LIST) {    /* off, or the stock driver's idle schedule */
        left_valid = 0;
        return;
    }
    if (left_valid) qh_owned(head, 1);
    for (guard = 0; guard < 8; guard++) {
        uint32_t *q = ptr(qp & ~0x1Fu);
        int k;
        if (guard && (qp & 6) != 2) FAIL("link type not QH");
        for (k = 0; k < 8; k++) {
            uint32_t *td, tok;
            int shortp;
            if (q[6] & 0x40) break;                 /* halted */
            if (!(q[6] & 0x80)) {                   /* fetch the next descriptor */
                if (q[4] & 1) break;
                td = ptr(q[4] & ~0x1Fu);
                if (!(td[2] & 0x80)) break;
                q[3] = q[4] & ~0x1Fu;
                q[4] = td[0]; q[5] = td[1];
                tok = td[2];
                if (!((q[1] >> 14) & 1)) tok = (tok & 0x7FFFFFFFu) | (q[6] & 0x80000000u);
                q[6] = tok;
                memcpy(&q[7], &td[3], 5 * 4);
            }
            if (!exec_td(q)) break;
            td = ptr(q[3]);
            td[2] = q[6];
            td[3] = q[7];
            shortp = ((q[6] >> 8) & 3) == 1 && ((q[6] >> 16) & 0x7FFF) != 0;
            if (q[6] & 0x40) break;
            if (shortp && !(q[5] & 1)) q[4] = q[5];
            else if (shortp) q[4] = 1;
            if (q[6] & 0x8000) OP[1] |= 1;      /* USBINT */
        }
        qp = q[0];
        if ((qp & ~0x1Fu) == (head & ~0x1Fu)) break;
    }
    if (guard == 8) FAIL("async ring does not close");
    qh_owned(head, 0);
    left_valid = 1;
}

static int refuse_halt, refuse_pause;
static void model_step(void)
{
    if (OP[0] & 2) FAIL("the controller was reset under the stock driver");
    if (OP[16] != 1) FAIL("the ports were taken from the stock driver");
    if (OP[6] != STOCK_LIST && OP[2]) FAIL("interrupts on while the controller is ours");
    if (refuse_halt || (OP[0] & 1)) OP[1] &= ~0x1000u; else OP[1] |= 0x1000;
    if (refuse_pause || (OP[0] & 0x21) == 0x21) OP[1] |= 0x8000; else OP[1] &= ~0x8000u;
    if ((OP[0] & 0x11) == 0x11) OP[1] |= 0x4000; else OP[1] &= ~0x4000u;
    if (ph.gone_at && now >= ph.gone_at) { ph.attached = 0; ph.gone_at = 0; }
    if (ph.back_at && now >= ph.back_at) phone_plug(1);
    port_step();
    if (late_to && --ph.late == 0) { memcpy(late_to, late_data, late_n); late_to = NULL; }
    async_step();
}

static void delay(unsigned ms)
{
    unsigned i;
    while (ms--) for (i = 0; i < step; i++) { now++; model_step(); }
}

static int oddities;                /* driver lines about repeats, toggles or changed data */

static void logf_(const char *fmt, ...)
{
    va_list ap;
    if (strstr(fmt, "queue %d") || strstr(fmt, "changed after") || strstr(fmt, "missing from") || strstr(fmt, "came late")) oddities++;
    va_start(ap, fmt);
    printf("  ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static uint32_t ticks(void) { return tick_base + now; }

static ehci h;
static int syncs;
static void sync_(void) { syncs++; }

static void start(void)
{
    memset(regs, 0, sizeof regs);
    regs[0] = 0x01000010;
    regs[1] = 0x10 | NPORTS;
    OP[0] = STOCK_CMD;
    OP[1] = 0xC000;
    OP[2] = 0x37;
    OP[6] = STOCK_LIST;
    OP[16] = 1;
    OP[17] = 0x3000;
    OP[18] = 0x1000;
    memset(&h, 0, sizeof h);
    h.regs = regs;
    h.mem = mem;
    h.mem_phys = PHYS;
    h.delay_ms = delay;
    h.now_ms = ticks;
    h.log = logf_;
    h.sync = sync_;
    h.ident[0] = "Hope"; h.ident[1] = "MediaNav"; h.ident[2] = "Android Auto";
    h.ident[3] = "1.0"; h.ident[4] = "https://example.invalid/"; h.ident[5] = "0001";
    CHECK(ehci_start(&h) == EHCI_OK);
    CHECK(OP[6] == PHYS && !(OP[0] & 0x10));
    CHECK(h.ports == NPORTS);
}

/* Everything the stock driver had is back. */
static void give_back(void)
{
    CHECK(ehci_halt(&h) == EHCI_OK);
    CHECK(OP[0] == STOCK_CMD && OP[2] == 0x37 && OP[6] == STOCK_LIST && OP[16] == 1);
    CHECK(!(OP[1] & 0x1000));
}

static void queue_in(size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) ph.tx[ph.ntx + i] = (uint8_t)(ph.ntx + i);
    ph.ntx += n;
}

/* A fresh accessory, connected. */
static void accessory(void)
{
    memset(&ph, 0, sizeof ph);
    phone_plug(1);
    start();
    CHECK(ehci_connect(&h, 5000) == EHCI_OK);
}

static void timeouts(void)
{
    static uint8_t buf[EHCI_BULK_MAX], out[4096];
    unsigned t;
    int i, before;
    for (i = 0; i < (int)sizeof out; i++) out[i] = (uint8_t)(i * 11);

    /* The limit is in ticks, also across their wrap and when a delay takes longer than asked. */
    accessory();
    before = oddities;
    tick_base = 0xFFFFFFF0u - now;
    t = now;
    CHECK(ehci_bulk(&h, 1, buf, 512, 100) == EHCI_TIMEOUT && now - t >= 100 && now - t < 120);
    step = 16;
    t = now;
    CHECK(ehci_bulk(&h, 1, buf, 512, 160) == EHCI_TIMEOUT && now - t >= 160 && now - t < 300);
    step = 1;
    tick_base = 0;

    /* A read that stops after three packets returns them; the next one carries on. */
    ph.hold = 1;
    queue_in(1536);
    CHECK(ehci_bulk(&h, 1, buf, 4096, 50) == 1536);
    for (i = 0; i < 1536; i++) if (buf[i] != (uint8_t)i) FAIL("partial data at %d", i);
    ph.hold = 0;
    queue_in(3);
    CHECK(ehci_bulk(&h, 1, buf, 512, 50) == 3 && buf[0] == (uint8_t)1536);

    /* The same for a write: the caller sends the rest. */
    ph.hold = 1;
    ph.room = 1536;
    CHECK(ehci_bulk(&h, 0, out, 4000, 50) == 1536);
    CHECK(ehci_bulk(&h, 0, out + 1536, 4000 - 1536, 50) == EHCI_TIMEOUT);   /* nothing moved: may be repeated */
    ph.hold = 0;
    CHECK(ehci_bulk(&h, 0, out + 1536, 4000 - 1536, 50) == 4000 - 1536);
    CHECK(ph.nrx == 4000 && memcmp(ph.rx, out, 4000) == 0);
    CHECK(oddities == before && !h.broken);

    /* All data taken but not the zero-length packet: in doubt. */
    ph.hold = 1;
    ph.room = 1024;
    CHECK(ehci_bulk(&h, 0, out, 1024, 50) == EHCI_ERR && h.broken);
    ph.hold = 0;
    queue_in(3);
    CHECK(ehci_bulk(&h, 1, buf, 512, 50) == EHCI_ERR);
    CHECK(ehci_bulk(&h, 0, out, 10, 50) == EHCI_ERR);
    CHECK(ehci_connect(&h, 5000) == EHCI_OK && !h.broken);
    queue_in(0);
    CHECK(ehci_bulk(&h, 1, buf, 512, 50) == 3);
    give_back();

    /* A transfer that stopped with a transaction error: in doubt. */
    accessory();
    ph.hold = ph.errors = 1;
    queue_in(1024);
    CHECK(ehci_bulk(&h, 1, buf, 4096, 50) == EHCI_ERR && h.broken);
    give_back();
}

static void reenumeration(void)
{
    unsigned t;

    /* The phone comes back on its own port, whatever shows up elsewhere meanwhile. */
    memset(&ph, 0, sizeof ph);
    ph.decoy = 1;
    phone_plug(0);
    start();
    CHECK(ehci_connect(&h, 5000) == EHCI_OK && h.port == PHONE_PORT);
    give_back();

    /* One that does not come back is given up after aoa.c's 10 s. */
    memset(&ph, 0, sizeof ph);
    ph.never_back = 1;
    phone_plug(0);
    start();
    t = now;
    CHECK(ehci_connect(&h, 100) == EHCI_NODEV && now - t >= 10000 && now - t < 11000);
    give_back();

    /* High speed means 512 byte bulk packets. */
    memcpy(small_cfg, acc_cfg, sizeof acc_cfg);
    small_cfg[9 + 9 + 4] = 64; small_cfg[9 + 9 + 5] = 0;
    memset(&ph, 0, sizeof ph);
    ph.small = 1;
    phone_plug(1);
    start();
    CHECK(ehci_connect(&h, 5000) == EHCI_ERR && !h.mps_in);
    give_back();

    /* Without a tick count the controller is left alone. */
    start();
    give_back();
    h.stop = 0;
    h.now_ms = NULL;
    CHECK(ehci_start(&h) == EHCI_ERR && !h.taken && OP[0] == STOCK_CMD);
}

int main(void)
{
    uint8_t buf[EHCI_BULK_MAX], big[EHCI_BULK_MAX];
    int r, i;
    mem = pool + (4096 - ((size_t)pool & 4095));

    /* A phone in normal mode on port 1: switched to accessory mode and opened. */
    memset(&ph, 0, sizeof ph);
    phone_plug(0);
    start();
    r = ehci_connect(&h, 5000);
    CHECK(r == EHCI_OK);
    CHECK(ph.start_seen == 1);
    CHECK(strcmp(ph.ident[2], "Android Auto") == 0);
    CHECK(h.port == PHONE_PORT && h.vid == 0x18D1 && h.pid == 0x2D01);
    CHECK(h.ep_in == 0x81 && h.ep_out == 0x01 && h.mps_in == 512 && h.mps_out == 512);
    CHECK(ph.addr == 1 && ph.configured == 1);

    /* Bulk both ways; toggles are checked by the model on every transfer. */
    memcpy(buf, "\x00\x03\x00\x06\x00\x01\x00\x01\x00\x01", 10);
    CHECK(ehci_bulk(&h, 0, buf, 10, 1000) == 10);
    CHECK(ph.nrx == 10 && memcmp(ph.rx, buf, 10) == 0);
    queue_in(20000);
    CHECK(ehci_bulk(&h, 1, buf, sizeof buf, 1000) == EHCI_BULK_MAX);
    for (i = 0; i < EHCI_BULK_MAX; i++) if (buf[i] != (uint8_t)i) FAIL("in data at %d", i);
    CHECK(ehci_bulk(&h, 1, buf, sizeof buf, 1000) == 20000 - EHCI_BULK_MAX);
    CHECK(buf[0] == (uint8_t)EHCI_BULK_MAX);

    /* An odd-sized read (odd packet count) then more, so the toggle has to carry over. */
    queue_in(700);
    CHECK(ehci_bulk(&h, 1, buf, 700, 1000) == 700);
    queue_in(100);
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == 100);

    /* A write that ends on a packet boundary is followed by a zero-length packet. */
    for (i = 0; i < EHCI_BULK_MAX; i++) big[i] = (uint8_t)(i * 7);
    CHECK(ehci_bulk(&h, 0, big, 1024, 1000) == 1024);
    CHECK(ph.zlps == 1);
    CHECK(ehci_bulk(&h, 0, big, 1000, 1000) == 1000);
    CHECK(ph.zlps == 1);
    CHECK(ehci_bulk(&h, 0, big, 3000, 1000) == 3000);
    CHECK(memcmp(ph.rx + 10 + 1024 + 1000, big, 3000) == 0);

    /* Nothing to read: times out, and the next read still works (toggle kept, queue clean). */
    CHECK(ehci_bulk(&h, 1, buf, 512, 20) == EHCI_TIMEOUT);
    queue_in(3);
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == 3);

    /* A toggle that went wrong behind the driver's back is corrected before it costs a packet. */
    CHECK(oddities == 0);
    ((uint32_t *)mem)[0x80 / 4 + 6] ^= 0x80000000u;
    left_valid = 0;
    queue_in(3);
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == 3 && oddities == 1);

    /* Data that reaches memory after the transfer's status is waited for. */
    ph.late = 3;
    queue_in(5000);
    CHECK(ehci_bulk(&h, 1, buf, sizeof buf, 1000) == 5000 && oddities == 2);
    CHECK(memcmp(buf, ph.tx + ph.ntx - 5000, 5000) == 0);
    CHECK(ehci_last_in(&h, big, 5000) == 5000 && memcmp(big, buf, 5000) == 0);

    /* So are the odd bytes at its end; if they never come, the read ends all the same. */
    ph.late_tail = 2;
    queue_in(4003);
    CHECK(ehci_bulk(&h, 1, buf, sizeof buf, 1000) == 4003 && oddities == 3);
    CHECK(memcmp(buf, ph.tx + ph.ntx - 4003, 4003) == 0);
    ph.late_tail = 10;
    queue_in(4003);
    CHECK(ehci_bulk(&h, 1, buf, sizeof buf, 1000) == 4003 && oddities == 3);
    CHECK(memcmp(buf, ph.tx + ph.ntx - 4003, 4000) == 0 && buf[4000] == 0x3C);
    delay(10);

    /* Everything is in memory before the controller may see it. */
    CHECK(syncs > 0);

    /* A stalled endpoint is reported. */
    ph.stall_out = 1;
    CHECK(ehci_bulk(&h, 0, buf, 10, 1000) == EHCI_STALL);
    ph.stall_out = 0;

    /* Unplugged during a read. */
    ph.attached = 0;
    CHECK(ehci_bulk(&h, 1, buf, 512, 0) == EHCI_GONE);
    CHECK(ehci_unplugged(&h) && !ehci_present(&h));
    give_back();
    /* Late callers must not touch a controller that is no longer ours. */
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == EHCI_GONE);
    CHECK(ehci_connect(&h, 10) == EHCI_GONE);
    CHECK(OP[0] == STOCK_CMD);

    /* A phone already in accessory mode is opened directly; stop ends a wait. */
    memset(&ph, 0, sizeof ph);
    phone_plug(1);
    start();
    CHECK(ehci_connect(&h, 5000) == EHCI_OK);
    CHECK(ph.start_seen == 0 && h.pid == 0x2D01);
    CHECK(!ehci_unplugged(&h) && ehci_present(&h));
    /* A replacement on the same port leaves the latched change behind. */
    OP[17 + PHONE_PORT] |= 2;
    CHECK(ehci_unplugged(&h) && ehci_present(&h));
    OP[17 + PHONE_PORT] &= ~2u;
    queue_in(1);
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == 1);

    /* Unplugged, and the transfer fails before the port shows it. */
    ph.port_late = 10;
    ph.attached = 0;
    CHECK(ehci_bulk(&h, 1, buf, 512, 1000) == EHCI_GONE);

    /* Back again: the time limit is for finding a phone, not for its change to accessory mode. */
    phone_plug(0);
    CHECK(ehci_connect(&h, 100) == EHCI_OK && h.pid == 0x2D01);

    /* A USB stick: recognized, and never sent a request meant for phones. */
    memset(&ph, 0, sizeof ph);
    ph.no_aoa = 1;
    phone_plug(0);
    start();
    CHECK(ehci_connect(&h, 5000) == EHCI_NOAOA);
    CHECK(ph.addr == 1 && ph.start_seen == 0 && ph.vendor == 0);
    give_back();

    /* No phone: connect times out. */
    memset(&ph, 0, sizeof ph);
    start();
    CHECK(!ehci_present(&h) && !ehci_unplugged(&h));
    CHECK(ehci_connect(&h, 200) == EHCI_NODEV);
    give_back();

    /* A controller nobody runs is left alone. */
    OP[0] = 0;
    h.stop = 0;
    CHECK(ehci_start(&h) == EHCI_ERR && OP[0] == 0 && OP[2] == 0x37);

    CHECK(oddities == 3);
    timeouts();
    reenumeration();

    /* Small reads drain the previous transfer without losing or replaying a byte. */
    accessory();
    queue_in(1024);
    CHECK(ehci_bulk(&h, 1, buf, 513, 1000) == 513 && ph.txpos == 1024);
    CHECK(ehci_bulk(&h, 1, buf + 513, 1, 1000) == 1);
    CHECK(ehci_bulk(&h, 1, buf + 514, 512, 1000) == 510);
    for (i = 0; i < 1024; i++) CHECK(buf[i] == (uint8_t)i);
    queue_in(512);
    CHECK(ehci_bulk(&h, 1, buf, 1, 1000) == 1);
    CHECK(ehci_connect(&h, 1000) == EHCI_OK);
    CHECK(ehci_bulk(&h, 1, buf, 1, 20) == EHCI_TIMEOUT);
    refuse_pause = 1;
    CHECK(ehci_bulk(&h, 1, buf, 512, 20) == EHCI_ERR && h.stop && h.broken);
    refuse_pause = 0;
    give_back();

    /* No handoff or DMA reuse until the controller acknowledges the halt. */
    start();
    refuse_halt = 1;
    CHECK(ehci_halt(&h) == EHCI_ERR && h.taken && h.stop);
    CHECK(OP[6] == PHYS && OP[2] == 0 && ehci_start(&h) == EHCI_ERR);
    refuse_halt = 0;
    give_back();
    printf("all ok\n");
    return 0;
}
