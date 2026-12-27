/* Minimal polled EHCI host (see ehci.h). Register and structure layouts follow the EHCI 1.0 spec.
   The async schedule is a fixed ring of three queue heads: control (head of the list), bulk in and
   bulk out. Each has its own transfer descriptors and bounce buffer, so a reader thread and a writer
   thread can use the two bulk queues at the same time.
   A running queue head belongs to the controller, which keeps the data toggle in it. So it is
   written only with the schedule stopped: a queue always ends in an idle descriptor, and a transfer
   starts when that one is filled in. */
#include <string.h>
#include "ehci.h"
#include "rtaa/core.h"

/* operational registers, as 32-bit word indices */
enum { USBCMD = 0, USBSTS = 1, USBINTR = 2, ASYNCLIST = 6, CONFIGFLAG = 16, PORTSC0 = 17 };
#define CMD_RS 1u
#define CMD_RESET 2u
#define CMD_PSE 0x10u
#define CMD_ASE 0x20u
#define CMD_IAAD 0x40u
#define STS_HALTED 0x1000u
#define STS_PSS 0x4000u
#define STS_ASS 0x8000u
#define PS_CCS 1u
#define PS_CSC 2u
#define PS_PE 4u
#define PS_PEC 8u
#define PS_OCC 0x20u
#define PS_PR 0x100u
#define PS_W1C (PS_CSC | PS_PEC | PS_OCC)
#define T_BIT 1u                    /* link pointer terminate */
#define TOK_ACTIVE 0x80u
#define TOK_HALTED 0x40u
#define TOK_ERRORS 0x3Cu            /* buffer error, babble, transaction error, missed micro-frame */
#define PID_OUT 0
#define PID_IN 1
#define PID_SETUP 2

/* layout of the DMA memory */
enum { Q_CTL, Q_IN, Q_OUT, QUEUES };
#define QH(q) ((unsigned)(q) * 0x80)
#define TDS 4                       /* descriptors per queue, a ring: up to 3 stages and the idle one */
#define TD(q, i) (0x200 + (unsigned)(q) * 0x100 + (unsigned)(i) % TDS * 0x40)
#define SETUP_BUF 0x600
#define CTL_BUF 0x1000
#define CTL_MAX 0x1000
#define IN_BUF 0x2000
#define OUT_BUF 0x6000

#define ADDR 1                      /* the one device's address */

static void nolog(const char *fmt, ...) { (void)fmt; }

static volatile uint32_t *at(ehci *h, unsigned off) { return (volatile uint32_t *)(h->mem + off); }
static uint32_t phys(ehci *h, volatile uint32_t *p) { return h->mem_phys + (uint32_t)((uint8_t *)p - h->mem); }
static uint32_t physb(ehci *h, const uint8_t *p) { return h->mem_phys + (uint32_t)(p - h->mem); }

uint32_t ehci_portsc(ehci *h, int port) { return h->op[PORTSC0 + port]; }

int ehci_present(ehci *h)
{
    volatile uint32_t *op = h->regs + (h->regs[0] & 0xFF) / 4;
    int i, ports = (int)(h->regs[1] & 0xF);
    for (i = 0; i < ports; i++)
        if (op[PORTSC0 + i] & PS_CCS) return 1;
    return 0;
}

/* port_reset clears the change bit, so finding it set means the port was empty since then. */
int ehci_unplugged(ehci *h)
{
    return h->port >= 0 && (ehci_portsc(h, h->port) & (PS_CCS | PS_CSC)) != PS_CCS;
}

/* Waits until (reg & mask) == want; returns 0, or EHCI_TIMEOUT after about ms milliseconds. */
static int wait_reg(ehci *h, int reg, uint32_t mask, uint32_t want, unsigned ms)
{
    unsigned t;
    for (t = 0; t <= ms; t++) {
        if ((h->op[reg] & mask) == want) return EHCI_OK;
        h->delay_ms(1);
    }
    return EHCI_TIMEOUT;
}

static int async_on(ehci *h, int on)
{
    if (on) h->op[USBCMD] |= CMD_ASE;
    else h->op[USBCMD] &= ~CMD_ASE;
    if (wait_reg(h, USBSTS, STS_ASS, on ? STS_ASS : 0, 50)) {
        h->broken = 1;
        h->stop = 1;      /* Queue ownership is uncertain until a full halt. */
        return EHCI_ERR;
    }
    return EHCI_OK;
}

/* On the unit data has arrived damaged for no known reason, so whatever looks odd is logged. */
static int trouble(ehci *h) { return ++h->troubles <= 20; }

/* Points a stopped queue at its idle descriptor. */
static void rewind_queue(ehci *h, int queue)
{
    volatile uint32_t *q = at(h, QH(queue));
    int i;
    for (i = 0; i < TDS; i++) at(h, TD(queue, i))[2] = 0;
    q[3] = 0;                       /* so expire() cannot take an old overlay for the next transfer's */
    q[4] = phys(h, at(h, TD(queue, h->tail[queue])));
    q[5] = T_BIT;
    q[6] &= 0x80000000u;            /* keep the data toggle, drop active/halted */
    h->toggle[queue] = (int)(q[6] >> 31);
}

/* Sets a queue up for an endpoint, data toggle 0. */
static int qh_set(ehci *h, int queue, int addr, int ep, unsigned mps, int dtc)
{
    volatile uint32_t *q = at(h, QH(queue));
    int running = (h->op[USBSTS] & STS_ASS) != 0;
    if (running && async_on(h, 0)) return EHCI_ERR;
    q[1] = (uint32_t)addr | (uint32_t)ep << 8 | 2u << 12 | (uint32_t)dtc << 14 | (queue == Q_CTL ? 1u << 15 : 0) |
           (uint32_t)mps << 16;
    q[2] = 1u << 30;                /* one transaction per micro-frame */
    q[3] = 0;
    q[6] = 0;
    rewind_queue(h, queue);
    return running ? async_on(h, 1) : EHCI_OK;
}

typedef struct { int pid, toggle; const uint8_t *buf; size_t len; } stage;

static void td_fill(ehci *h, int queue, int i, const stage *s, int ioc)
{
    volatile uint32_t *td = at(h, TD(queue, i));
    uint32_t p = s->buf ? physb(h, s->buf) : 0;
    int k;
    td[0] = td[1] = phys(h, at(h, TD(queue, i + 1)));   /* a short packet goes on to the next one too */
    td[3] = p;
    for (k = 1; k < 5; k++) td[3 + k] = s->buf ? (p & ~0xFFFu) + (uint32_t)k * 0x1000u : 0;
    for (k = 8; k < 13; k++) td[k] = 0;     /* high halves on 64-bit capable controllers */
    if (h->sync) h->sync();         /* the data and the rest of the descriptor first */
    td[2] = (uint32_t)s->toggle << 31 | (uint32_t)s->len << 16 | (uint32_t)ioc << 15 | 3u << 10 |
            (uint32_t)s->pid << 8 | TOK_ACTIVE;     /* last: from here on it is the controller's */
}

static void cancel(ehci *h, int queue)
{
    if (h->lock) h->lock(h);
    if (!async_on(h, 0)) {
        rewind_queue(h, queue);
        async_on(h, 1);
    }
    if (h->lock) h->unlock(h);
}

/* A transaction error on a port that has lost its device means the phone was unplugged. The port may show it a little
   later than the transfer. */
static int halted(ehci *h, uint32_t tok)
{
    int i;
    if (!(tok & TOK_ERRORS)) return EHCI_STALL;
    for (i = 0; h->port >= 0 && i < 50; i++) {
        if (!(ehci_portsc(h, h->port) & PS_CCS)) return EHCI_GONE;
        h->delay_ms(1);
    }
    return EHCI_ERR;
}

/* A bulk transfer ran out of time. With the schedule stopped, sees what really happened before the
   queue is rewound. Returns the bytes not moved (*partial: it stopped between two packets),
   EHCI_TIMEOUT when nothing moved, or EHCI_ERR when the two ends may disagree about the data. */
static int expire(ehci *h, int queue, int first, int n, size_t len, int *partial)
{
    volatile uint32_t *q = at(h, QH(queue)), *td = at(h, TD(queue, first));
    unsigned mps = queue == Q_IN ? h->mps_in : h->mps_out;
    int r = EHCI_ERR, toggle = h->toggle[queue];
    if (h->lock) h->lock(h);
    if (async_on(h, 0) == EHCI_OK) {
        uint32_t tok = td[2];
        size_t left, moved;
        /* until the descriptor is retired, the progress is in the queue head's overlay */
        if ((tok & TOK_ACTIVE) && (q[3] & ~0x1Fu) == phys(h, td)) tok = q[6];
        left = tok >> 16 & 0x7FFF;
        moved = len - left;
        if (left > len || (tok & TOK_HALTED)) r = EHCI_ERR;
        else if (!(tok & TOK_ACTIVE))      /* done just in time, unless the zero-length packet is not */
            r = n == 2 && (at(h, TD(queue, first + 1))[2] & (TOK_ACTIVE | TOK_HALTED)) ? EHCI_ERR : (int)left;
        else if ((tok & TOK_ERRORS) || (tok >> 10 & 3) != 3) r = EHCI_ERR;  /* a packet may have been lost */
        else if (!moved) r = EHCI_TIMEOUT;
        else if (moved < len && !(moved % mps) && (int)(q[6] >> 31) == (toggle ^ (int)(moved / mps & 1))) {
            r = (int)left;
            *partial = 1;
        }
        rewind_queue(h, queue);
        if (r >= 0) h->toggle[queue] = toggle;  /* bulk() counts the packets itself */
        if (async_on(h, 1) != EHCI_OK) r = EHCI_ERR;
    }
    if (r == EHCI_ERR) {
        h->broken = 1;
        h->log("ehci: queue %d timed out with the data in doubt, session over", queue);
    }
    if (h->unlock) h->unlock(h);
    return r;
}

/* Queues n stages and waits for them; timeout_ms 0 waits until done, unplugged or stopped. Returns
   the bytes the data stage (the one after a setup packet, or the first) did not move, or <0. */
static int run(ehci *h, int queue, const stage *s, int n, unsigned timeout_ms, int *partial)
{
    uint32_t start = h->now_ms();
    int first = h->tail[queue], i, r;
    if (h->stop) return EHCI_GONE;
    h->tail[queue] = (first + n) % TDS;
    at(h, TD(queue, first + n))[2] = 0;
    for (i = n; i-- > 0;) td_fill(h, queue, first + i, &s[i], i == n - 1);   /* the first one starts it */
    if (h->sync) h->sync();
    for (;;) {
        for (i = 0; i < n; i++) {
            uint32_t tok = at(h, TD(queue, first + i))[2];
            if (tok & TOK_ACTIVE) break;
            if (tok & TOK_HALTED) {
                r = halted(h, tok);
                cancel(h, queue);
                return r;
            }
        }
        if (i == n) {
            for (i = 0; i < n; i++) {
                uint32_t tok = at(h, TD(queue, first + i))[2];
                if (((tok & TOK_ERRORS) || (tok >> 10 & 3) != 3) && trouble(h))
                    h->log("ehci: queue %d needed repeats, token %08lx", queue, (unsigned long)tok);
            }
            break;
        }
        if (h->stop || (h->port >= 0 && !(ehci_portsc(h, h->port) & PS_CCS))) {
            cancel(h, queue);
            return EHCI_GONE;
        }
        if (queue != Q_CTL && h->broken) {      /* the other direction gave the session up */
            cancel(h, queue);
            return EHCI_ERR;
        }
        if (timeout_ms && (uint32_t)(h->now_ms() - start) >= timeout_ms) {
            if (queue != Q_CTL) return expire(h, queue, first, n, s[0].len, partial);
            cancel(h, queue);
            return EHCI_TIMEOUT;
        }
        h->delay_ms(1);
    }
    i = s[0].pid == PID_SETUP;
    r = (int)((at(h, TD(queue, first + i))[2] >> 16) & 0x7FFF);
    return (size_t)r <= s[i].len ? r : EHCI_ERR;
}

/* Control transfer on the default pipe; returns the bytes of the data stage, or <0. */
static int control(ehci *h, int type, int req, int value, int index, uint8_t *data, int len)
{
    uint8_t *s = h->mem + SETUP_BUF, *b = h->mem + CTL_BUF;
    int in = (type & 0x80) != 0, r, n = 0;
    stage st[3];
    if (len > CTL_MAX) return EHCI_ERR;
    s[0] = (uint8_t)type; s[1] = (uint8_t)req;
    s[2] = (uint8_t)value; s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index; s[5] = (uint8_t)(index >> 8);
    s[6] = (uint8_t)len; s[7] = (uint8_t)(len >> 8);
    if (len && !in) memcpy(b, data, (size_t)len);
    st[n].pid = PID_SETUP; st[n].toggle = 0; st[n].buf = s; st[n++].len = 8;
    if (len) { st[n].pid = in ? PID_IN : PID_OUT; st[n].toggle = 1; st[n].buf = b; st[n++].len = (size_t)len; }
    st[n].pid = (len && in) ? PID_OUT : PID_IN; st[n].toggle = 1; st[n].buf = NULL; st[n++].len = 0;
    r = run(h, Q_CTL, st, n, 1000, NULL);
    if (r < 0) return r;
    r = len - r;
    if (in && len) memcpy(data, b, (size_t)r);
    return r;
}

/* Calls that use the controller are counted: ehci_halt waits for them, because afterwards the
   registers belong to the stock driver again. */
static int enter(ehci *h)
{
    int ok;
    if (h->lock) h->lock(h);
    ok = h->taken && !h->stop;
    if (ok) h->busy++;
    if (h->lock) h->unlock(h);
    return ok;
}

static void leave(ehci *h)
{
    if (h->lock) h->lock(h);
    h->busy--;
    if (h->lock) h->unlock(h);
}

/* Records from the phone arrive damaged on the unit, and USB's own checks end at the controller. So the
   buffer is filled with marks before a read. A mark still there afterwards (every 16th byte position is looked at, and the
   bytes after the last whole word) is data the controller reported but has not written: wait for it. */
#define MARK 0xA5C35A3Cu
static size_t find_mark(const uint8_t *b, size_t n)
{
    size_t i;
    for (i = 0; i + 4 <= n; i += 16) if (*(volatile const uint32_t *)(b + i) == MARK) break;
    return i + 4 <= n ? i : n;
}

static void wait_data(ehci *h, const uint8_t *b, size_t n)
{
    size_t at = find_mark(b, n), now = at, i, left = 0;
    int t;
    if (at == n) return;
    for (i = at; i + 4 <= n; i += 16) left += *(volatile const uint32_t *)(b + i) == MARK;
    for (t = 0; t < 20 && now < n; t++) {
        h->delay_ms(1);
        now = find_mark(b, n);
    }
    if (trouble(h)) h->log("ehci: %u of %u bytes missing from %u on after the transfer ended, %s", (unsigned)left * 16,
                           (unsigned)n, (unsigned)at, now < n ? "never came" : "came late");
}

/* The bytes after the last whole word. One byte can look like a mark by chance, so only a late change is logged. */
static void wait_tail(ehci *h, const uint8_t *b, size_t n)
{
    static const uint32_t mark = MARK;
    size_t k = n & 3;
    int t;
    if (!k) return;
    for (t = 0; t < 3 && !memcmp(b + n - k, &mark, k); t++) h->delay_ms(1);
    if (t && memcmp(b + n - k, &mark, k) && trouble(h)) h->log("ehci: the last %u of %u bytes came late", (unsigned)k, (unsigned)n);
}

static int bulk(ehci *h, int in, uint8_t *buf, size_t len, unsigned timeout_ms)
{
    size_t i, capacity = len;
    unsigned mps = in ? h->mps_in : h->mps_out;
    uint8_t *b = h->mem + (in ? IN_BUF : OUT_BUF);
    stage st[2];
    int r, n, partial = 0, queue = in ? Q_IN : Q_OUT;
    if (!mps) return EHCI_NODEV;
    if (h->broken) return EHCI_ERR;
    if (len > EHCI_BULK_MAX) len = EHCI_BULK_MAX;
    if (!len) return 0;
    if (in) {
        if (h->read_pos < h->read_end) {
            size_t left = h->read_end - h->read_pos;
            if (len > left) len = left;
            memcpy(buf, b + h->read_pos, len);
            h->read_pos += len;
            return (int)len;
        }
        /* The device may send a whole packet even for a one-byte stream read. */
        len = (len + mps - 1) / mps * mps;
        for (i = 0; i < len; i += 4) *(volatile uint32_t *)(b + i) = MARK;
    } else memcpy(b, buf, len);
    st[0].pid = st[1].pid = in ? PID_IN : PID_OUT;
    st[0].toggle = st[1].toggle = 0;    /* ignored: the queue head has the toggle */
    st[0].buf = b; st[0].len = len;
    st[1].buf = NULL; st[1].len = 0;
    /* A write that ends on a packet boundary needs a zero-length packet, or the phone's read
       (16 KB requests) waits for more. */
    n = !in && len && len % mps == 0 ? 2 : 1;
    if ((int)(at(h, QH(queue))[6] >> 31) != h->toggle[queue]) {     /* the next packet would be thrown away */
        if (trouble(h)) h->log("ehci: queue %d had the wrong data toggle, corrected", queue);
        if (h->lock) h->lock(h);
        if (!async_on(h, 0)) {
            at(h, QH(queue))[6] ^= 0x80000000u;
            async_on(h, 1);
        }
        if (h->lock) h->unlock(h);
        if (h->stop) return EHCI_ERR;
    }
    r = run(h, queue, st, n, timeout_ms, &partial);
    if (r < 0) return r;
    r = (int)len - r;
    /* packets moved: a short one, empty or not, ends a transfer */
    h->toggle[queue] ^= (int)(((unsigned)r / mps + (!partial && (r % mps || (size_t)r < len || n == 2))) & 1);
    if (!in && memcmp(b, buf, (size_t)r) && trouble(h)) h->log("ehci: data changed while it was sent (%d bytes)", r);
    if (in) {
        wait_data(h, b, (size_t)r);
        wait_tail(h, b, (size_t)r);
        h->read_end = (size_t)r;
        if ((size_t)r > capacity) r = (int)capacity;
        h->read_pos = (size_t)r;
        memcpy(buf, b, (size_t)r);
        if (memcmp(buf, b, (size_t)r)) {
            if (trouble(h)) h->log("ehci: %d bytes changed after the transfer ended, read again", r);
            memcpy(buf, b, (size_t)r);
        }
    }
    return r;
}

size_t ehci_last_in(ehci *h, uint8_t *buf, size_t len)
{
    if (len > EHCI_BULK_MAX) len = EHCI_BULK_MAX;
    memcpy(buf, h->mem + IN_BUF, len);
    return len;
}

int ehci_bulk(ehci *h, int in, uint8_t *buf, size_t len, unsigned timeout_ms)
{
    int r;
    if (!enter(h)) return EHCI_GONE;
    r = bulk(h, in, buf, len, timeout_ms);
    leave(h);
    return r;
}

/* The controller is running for the stock driver. Pause it with its state kept, never reset it: a
   reset would hand the ports to the companion controller, which the stock driver also watches. */
int ehci_start(ehci *h)
{
    volatile uint32_t *r = h->regs;
    int i;
    if (h->taken) return EHCI_ERR;
    if (!h->log) h->log = nolog;
    if (!h->now_ms) {
        h->log("ehci: no tick count");
        return EHCI_ERR;
    }
    h->broken = 0;
    h->op = r + (r[0] & 0xFF) / 4;
    h->ports = (int)(r[1] & 0xF);
    h->port = -1;
    h->mps_in = h->mps_out = 0;
    h->troubles = 0;
    h->old_cmd = h->op[USBCMD] & ~(CMD_IAAD | CMD_RESET);
    h->old_intr = h->op[USBINTR];
    h->old_async = h->op[ASYNCLIST];
    h->log("ehci: taking over: cmd %08lx, status %08lx, intr %08lx, async list %08lx", (unsigned long)h->old_cmd,
           (unsigned long)h->op[USBSTS], (unsigned long)h->old_intr, (unsigned long)h->old_async);
    for (i = 0; i < h->ports; i++) h->log("ehci: port %d status %08lx", i, (unsigned long)ehci_portsc(h, i));
    if (!(h->old_cmd & CMD_RS) || !(h->op[CONFIGFLAG] & 1)) {
        h->log("ehci: the stock driver is not running the controller: left alone");
        return EHCI_ERR;
    }
    h->op[USBINTR] = 0;             /* first, so the stock driver hears nothing from here on */
    h->op[USBCMD] = h->old_cmd & ~(CMD_ASE | CMD_PSE);
    if (wait_reg(h, USBSTS, STS_ASS | STS_PSS, 0, 50)) goto undo;
    h->op[USBCMD] = h->old_cmd & ~(CMD_ASE | CMD_PSE | CMD_RS);
    if (wait_reg(h, USBSTS, STS_HALTED, STS_HALTED, 20)) goto undo;
    h->old_async = h->op[ASYNCLIST];    /* the controller moves it along the list while it runs */
    h->taken = 1;
    memset(h->mem, 0, EHCI_MEM_SIZE);
    for (i = 0; i < QUEUES; i++) {      /* ring: control -> in -> out -> control */
        h->tail[i] = 0;
        at(h, QH(i))[0] = phys(h, at(h, QH((i + 1) % QUEUES))) | 2u;
    }
    if (qh_set(h, Q_CTL, 0, 0, 64, 1) || qh_set(h, Q_IN, 0, 0, 512, 0) ||
        qh_set(h, Q_OUT, 0, 0, 512, 0)) {
        ehci_halt(h);
        return EHCI_ERR;
    }
    if (h->sync) h->sync();
    h->op[ASYNCLIST] = phys(h, at(h, QH(Q_CTL)));
    h->op[USBCMD] = 8u << 16 | CMD_RS;
    if (wait_reg(h, USBSTS, STS_HALTED, 0, 20) || async_on(h, 1)) {
        h->log("ehci: controller did not start (status %08lx)", (unsigned long)h->op[USBSTS]);
        ehci_halt(h);
        return EHCI_ERR;
    }
    return EHCI_OK;
undo:
    h->log("ehci: controller did not pause (status %08lx)", (unsigned long)h->op[USBSTS]);
    h->op[USBCMD] = h->old_cmd;
    h->op[USBINTR] = h->old_intr;
    return EHCI_ERR;
}

/* A plug or unplug that happened meanwhile is still latched in the status registers, so the stock
   driver sees it as soon as its interrupts are back on. */
int ehci_halt(ehci *h)
{
    int t;
    h->stop = 1;
    if (!h->taken) return EHCI_OK;
    for (t = 0; h->busy && t < 3000; t++) h->delay_ms(1);
    if (h->busy) return EHCI_ERR;
    if (h->op[USBINTR]) h->log("ehci: the stock driver touched the controller meanwhile (intr %08lx)", (unsigned long)h->op[USBINTR]);
    async_on(h, 0);
    h->op[USBCMD] &= ~CMD_RS;
    if (wait_reg(h, USBSTS, STS_HALTED, STS_HALTED, 20)) return EHCI_ERR;
    h->op[ASYNCLIST] = h->old_async;
    h->op[USBCMD] = h->old_cmd;
    if (wait_reg(h, USBSTS, STS_HALTED, 0, 20)) return EHCI_ERR;
    h->op[USBINTR] = h->old_intr;
    h->taken = 0;
    h->log("ehci: given back: cmd %08lx, status %08lx", (unsigned long)h->op[USBCMD], (unsigned long)h->op[USBSTS]);
    return EHCI_OK;
}

/* Resets the port the device is on. 0 when it came up as a high-speed device. */
static int port_reset(ehci *h)
{
    volatile uint32_t *ps = &h->op[PORTSC0 + h->port];
    uint32_t v = *ps;
    if (((v >> 10) & 3) == 1) {
        h->log("ehci: low-speed device, not supported");
        return EHCI_ERR;
    }
    *ps = ((v & ~PS_W1C) | PS_PR) & ~PS_PE;
    h->delay_ms(50);
    *ps = *ps & ~(PS_W1C | PS_PR);
    if (wait_reg(h, PORTSC0 + h->port, PS_PR, 0, 10)) return EHCI_ERR;
    h->delay_ms(2);
    v = *ps;
    *ps = v;                        /* clears the change bits */
    if (!(v & PS_PE)) {
        h->log("ehci: full-speed device on port %d, not supported (%08lx)", h->port, (unsigned long)v);
        return EHCI_ERR;
    }
    h->delay_ms(10);                /* reset recovery */
    return EHCI_OK;
}

/* Reads the configuration descriptor into c (CTL_MAX bytes); its length, or <0. */
static int get_config(ehci *h, uint8_t *c)
{
    int n = control(h, 0x80, 6, 0x0200, 0, c, 9);
    if (n < 9) return EHCI_ERR;
    n = c[2] | c[3] << 8;
    if (n > CTL_MAX) n = CTL_MAX;
    n = control(h, 0x80, 6, 0x0200, 0, c, n);
    return n < 9 ? EHCI_ERR : n;
}

/* Nothing but mass storage: a USB stick. */
static int only_storage(const uint8_t *c, int n)
{
    int i, storage = 0;
    for (i = 0; i + 2 <= n && c[i] >= 2 && i + c[i] <= n; i += c[i])
        if (c[i + 1] == 4 && c[i] >= 9) {
            if (c[i + 5] != 8) return 0;
            storage = 1;
        }
    return storage;
}

static int open_accessory(ehci *h, rtaa_aoa *a, uint64_t now, uint8_t *c)
{
    int n, i, total, r;
    n = get_config(h, c);
    if (n < 0) return n;
    r = rtaa_aoa_bind(a, h->vid, h->pid, c, (size_t)n, now);
    if (r != RTAA_OK) {
        h->log("ehci: accessory not usable (%d)", r);
        return r == RTAA_ETIMEOUT ? EHCI_TIMEOUT : EHCI_ERR;
    }
    /* aoa.c accepts every speed's packet size; we run high speed only. It has checked the lengths. */
    total = c[2] | c[3] << 8;
    for (i = 0; i < total; i += c[i])
        if (c[i + 1] == 5 && c[i] >= 7 && (c[i + 2] == a->endpoint_in || c[i + 2] == a->endpoint_out) &&
            (c[i + 4] | c[i + 5] << 8) != 512) {
            h->log("ehci: bulk packet size is not 512");
            return EHCI_ERR;
        }
    if (control(h, 0x00, 9, c[5], 0, NULL, 0) < 0) return EHCI_ERR;
    h->ep_in = a->endpoint_in;
    h->ep_out = a->endpoint_out;
    h->mps_in = h->mps_out = 512;
    if (qh_set(h, Q_IN, ADDR, h->ep_in & 0xF, h->mps_in, 0) ||
        qh_set(h, Q_OUT, ADDR, h->ep_out & 0xF, h->mps_out, 0)) return EHCI_ERR;
    h->log("ehci: accessory %04x:%04x open, in %02x/%u out %02x/%u", h->vid, h->pid,
           h->ep_in, h->mps_in, h->ep_out, h->mps_out);
    return EHCI_OK;
}

/* aoa.c's control transfers. Its results and ours share numbers, so ours is kept aside. */
typedef struct { ehci *h; int err; } usb_ctx;

static int aoa_control(void *ctx, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                       uint8_t *data, uint16_t len, uint32_t timeout_ms)
{
    usb_ctx *u = ctx;
    int r = control(u->h, type, req, value, index, data, len);
    (void)timeout_ms;               /* control() has the same 1000 ms */
    if (r < 0) u->err = r;
    return r;
}

/* Waits for a device on root port only (-1: any). timeout_ms 0 waits for ever. */
static int wait_connect(ehci *h, int only, unsigned timeout_ms)
{
    uint32_t start = h->now_ms();
    int i;
    for (;;) {
        for (i = 0; i < h->ports; i++)
            if ((only < 0 || i == only) && (ehci_portsc(h, i) & PS_CCS)) { h->port = i; return EHCI_OK; }
        if (h->stop) return EHCI_GONE;
        if (timeout_ms && (uint32_t)(h->now_ms() - start) >= timeout_ms) return EHCI_NODEV;
        h->delay_ms(10);
    }
}

static int connect_phone(ehci *h, unsigned timeout_ms)
{
    uint8_t d[64], c[CTL_MAX];
    rtaa_aoa a;
    uint32_t asked = 0;             /* tick count when accessory mode was asked for */
    int attempt, n, i, port = -1;
    memset(&a, 0, sizeof a);
    h->mps_in = h->mps_out = 0;
    h->read_pos = h->read_end = 0;
    h->broken = 0;
    for (attempt = 0; attempt < 3; attempt++) {
        h->port = -1;
        if (a.state == RTAA_AOA_REENUMERATING) {    /* the phone comes back where it was */
            uint32_t gone = h->now_ms() - asked;
            if (gone >= a.deadline) return EHCI_NODEV;
            n = wait_connect(h, port, (unsigned)(a.deadline - gone));
        } else n = wait_connect(h, -1, timeout_ms);
        if (n < 0) return n;
        port = h->port;
        h->delay_ms(100);           /* debounce */
        if (port_reset(h) < 0) return EHCI_ERR;
        if (qh_set(h, Q_CTL, 0, 0, 64, 1)) return EHCI_ERR;
        n = control(h, 0x80, 6, 0x0100, 0, d, 64);
        if (n < 8) { h->log("ehci: no device descriptor (%d)", n); return EHCI_ERR; }
        if (control(h, 0x00, 5, ADDR, 0, NULL, 0) < 0) { h->log("ehci: set address failed"); return EHCI_ERR; }
        h->delay_ms(10);
        if (d[7] != 64 || qh_set(h, Q_CTL, ADDR, 0, 64, 1)) return EHCI_ERR;
        n = control(h, 0x80, 6, 0x0100, 0, d, 18);
        if (n < 18) { h->log("ehci: short device descriptor (%d)", n); return EHCI_ERR; }
        h->vid = (uint16_t)(d[8] | d[9] << 8);
        h->pid = (uint16_t)(d[10] | d[11] << 8);
        h->log("ehci: device %04x:%04x on port %d", h->vid, h->pid, h->port);
        if (rtaa_aoa_accessory(h->vid, h->pid))     /* a.state is idle if it already was one */
            return open_accessory(h, &a, a.state == RTAA_AOA_IDLE ? 0 : h->now_ms() - asked, c);

        /* The stick is back while we still wait for the phone: it gets no requests it does not know. */
        n = get_config(h, c);
        if (n < 0) { h->log("ehci: no configuration descriptor"); return n; }
        if (only_storage(c, n)) {
            h->log("ehci: this is a USB stick, not a phone");
            return EHCI_NOAOA;
        }

        /* Android Open Accessory: protocol version, our strings, then start. */
        {
            usb_ctx u;
            rtaa_usb_control usb;
            u.h = h; u.err = 0;
            usb.ctx = &u; usb.control = aoa_control; usb.cancel = NULL;
            memset(&a, 0, sizeof a);
            asked = h->now_ms();
            n = rtaa_aoa_begin(&a, &usb, h->ident, 0);
            if (n != RTAA_OK) {
                if (n == RTAA_EBOUNDS || (a.protocol && a.protocol <= 2)) return EHCI_ERR;    /* our strings, not the device */
                if (u.err && u.err != EHCI_STALL) return u.err;
                h->log("ehci: device does not support accessory mode");
                return EHCI_NOAOA;
            }
        }
        h->log("ehci: asked for accessory mode (protocol %d)", a.protocol);
        /* The phone drops off the bus and comes back as 18D1:2D00/2D01. */
        for (i = 0; i < 300 && !h->stop && (ehci_portsc(h, h->port) & PS_CCS) && !(ehci_portsc(h, h->port) & PS_CSC); i++)
            h->delay_ms(10);
        h->op[PORTSC0 + h->port] = ehci_portsc(h, h->port);    /* clear the change bits */
        h->delay_ms(500);
    }
    return EHCI_ERR;
}

int ehci_connect(ehci *h, unsigned timeout_ms)
{
    int r;
    if (!enter(h)) return EHCI_GONE;
    r = connect_phone(h, timeout_ms);
    leave(h);
    return r;
}
