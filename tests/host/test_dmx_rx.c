/* The vendored esp_dmx receive path: the real interrupt handler
 * (dmx/hal/uart.c) and the real dmx_receive() / dmx_read_received()
 * (dmx/io.c), fed by a simulated UART (stubs_dmx/).
 *
 * What the hardware does at a break isn't documented to the microsecond, so
 * every test runs four ways: framing error and break flagged together or
 * the error first, and a receiving task that wakes at once or only after
 * the break that follows. This proves the logic, not the timing on a chip.
 *
 * The packet log (dmx/tap.c, the tester's sniffer) runs on the same wire:
 * the clock moves on one byte time (44 us) per byte, and gap() leaves the
 * line quiet for a while. */
#include "dmx/hal/uart.c"
#include "dmx/include/driver.h"
#include "test.h"

#define FRAME_MAX DMX_PACKET_SIZE_MAX

uart_dev_t host_uart[SOC_UART_NUM];
const char *TAG = "dmx";
dmx_driver_t *dmx_driver[DMX_NUM_MAX];
static dmx_driver_t drv;

typedef enum { EV_GAP, EV_BYTE, EV_BAD_BYTE, EV_FRM, EV_BRK, EV_FRM_BRK } kind_t;
static struct { kind_t kind; uint8_t v; uint32_t us; } s_ev[200000];
static int64_t s_now;   /* the interrupt's clock, us */
static int s_n, s_at;

static bool s_err_first, s_late;
static bool s_pending;
static uint32_t s_value;
static int s_task;

#define GOT_MAX 128
static struct { uint8_t b[FRAME_MAX]; int len; } s_got[GOT_MAX];
static int s_got_n, s_short_errs, s_seq_gaps;

static void reset(void)
{
    memset(&drv, 0, sizeof(drv));
    memset(host_uart, 0, sizeof(host_uart));
    memset(s_got, 0, sizeof(s_got));
    drv.is_enabled = true;
    drv.dmx.size = DMX_PACKET_SIZE_MAX;
    drv.dmx.head = DMX_HEAD_WAITING_FOR_BREAK;
    dmx_driver[0] = &drv;
    host_uart[0].conf0.sw_rts = 1;
    s_n = s_at = s_got_n = s_short_errs = s_seq_gaps = 0;
    s_pending = false;
    s_now = 1000000;
}

/* ---- the wire ---------------------------------------------------------- */

static void ev(kind_t k, uint8_t v)
{
    s_ev[s_n].kind = k;
    s_ev[s_n].us = 44;
    s_ev[s_n++].v = v;
}

/* the line stays quiet (marking) for @p us */
static void gap(uint32_t us)
{
    s_ev[s_n].kind = EV_GAP;
    s_ev[s_n++].us = us;
}

static void brk(void)
{
    if (s_err_first) {
        ev(EV_FRM, 0);
        ev(EV_BRK, 0);
    } else {
        ev(EV_FRM_BRK, 0);
    }
}

static uint8_t slot(int seed, int i)
{
    return (uint8_t)(1 + (seed * 17 + i) % 250);
}

static void body(uint8_t sc, int slots, int seed)
{
    ev(EV_BYTE, sc);
    for (int i = 1; i <= slots; i++) ev(EV_BYTE, slot(seed, i));
}

static void packet(uint8_t sc, int slots, int seed)
{
    brk();
    body(sc, slots, seed);
}

static void step(void)
{
    uart_dev_t *u = &host_uart[0];
    kind_t k = s_ev[s_at].kind;
    uint8_t v = s_ev[s_at].v;
    s_now += s_ev[s_at++].us;
    if (k == EV_GAP) return;

    /* a break arrives as a null byte with a framing error */
    if (k != EV_BRK && u->fifo_len < (int)sizeof(u->fifo)) u->fifo[u->fifo_len++] = v;
    if (k != EV_BRK) u->intr |= UART_INTR_RXFIFO_FULL;
    if (k == EV_FRM || k == EV_FRM_BRK || k == EV_BAD_BYTE) u->intr |= UART_INTR_FRAM_ERR;
    if (k == EV_BRK || k == EV_FRM_BRK) u->intr |= UART_INTR_BRK_DET;
    dmx_uart_isr(&drv);
}

/* ---- FreeRTOS and the rest of esp_dmx ---------------------------------- */

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &s_task; }

BaseType_t xTaskNotifyFromISR(TaskHandle_t task, uint32_t value, eNotifyAction a, int *woken)
{
    (void)task; (void)woken;
    s_pending = true;
    if (a == eSetValueWithOverwrite) s_value = value;
    return pdTRUE;
}

BaseType_t xTaskNotifyStateClear(TaskHandle_t task)
{
    (void)task;
    s_pending = false;
    return pdTRUE;
}

/* The task sleeps while the wire runs, until the interrupt wakes it */
BaseType_t xTaskNotifyWait(uint32_t clr_in, uint32_t clr_out, uint32_t *value, TickType_t ticks)
{
    (void)clr_in; (void)clr_out; (void)ticks;
    while (!s_pending && s_at < s_n) step();
    if (!s_pending) return pdFALSE;
    /* late: whatever break follows directly has already been handled */
    while (s_late && s_at < s_n && s_ev[s_at].kind >= EV_FRM) step();
    s_pending = false;
    if (value) *value = s_value;
    return pdTRUE;
}

int64_t esp_timer_get_time(void) { return 0; }
int64_t dmx_timer_get_micros_since_boot(void) { return s_now; }
void dmx_timer_stop(dmx_port_t n) { (void)n; }
void dmx_timer_start(dmx_port_t n) { (void)n; }
void dmx_timer_set_counter(dmx_port_t n, uint64_t c) { (void)n; (void)c; }
void dmx_timer_set_alarm(dmx_port_t n, uint64_t a, bool r) { (void)n; (void)a; (void)r; }
bool dmx_driver_is_installed(dmx_port_t n) { return dmx_driver[n] != NULL; }
bool dmx_driver_is_enabled(dmx_port_t n) { return dmx_driver[n]->is_enabled; }
rdm_pid_t dmx_parameter_commit(dmx_port_t n) { (void)n; return 0; }
bool rdm_read_header(dmx_port_t n, rdm_header_t *h) { (void)n; (void)h; return true; }

/* ---- the receiving task, reading as dmx_handler.c's input task does ---- */

static void run(void)
{
    uint32_t last = 0;
    for (;;) {
        dmx_packet_t pkt = { .err = DMX_ERR_TIMEOUT };
        uint8_t b[FRAME_MAX];
        uint32_t seq = 0;
        bool end = s_at >= s_n;
        dmx_receive(0, &pkt, 200);
        size_t n = dmx_read_received(0, b, sizeof(b), &seq);
        if (seq && seq != last) {
            if (seq - last > 1) s_seq_gaps += (int)(seq - last - 1);
            if (pkt.err == DMX_ERR_NOT_ENOUGH_SLOTS) s_short_errs++;
            if (s_got_n < GOT_MAX) {
                memcpy(s_got[s_got_n].b, b, n);
                s_got[s_got_n++].len = (int)n;
            }
            last = seq;
        }
        if (end) return;
    }
}

static int times_got(int slots, int seed)
{
    uint8_t want[FRAME_MAX] = { 0 };
    int found = 0;
    for (int i = 1; i <= slots; i++) want[i] = slot(seed, i);
    for (int g = 0; g < s_got_n; g++) {
        if (s_got[g].len == slots + 1 && !memcmp(s_got[g].b, want, (size_t)slots + 1)) found++;
    }
    return found;
}

/* ---- tests ------------------------------------------------------------- */

static void test_full_frames(void)
{
    for (int i = 0; i < 20; i++) packet(0, 512, i);
    brk();
    run();
    for (int i = 0; i < 20; i++) CHECK_EQ(times_got(512, i), 1);
    CHECK_EQ(s_got_n, 20);
    CHECK_EQ(s_seq_gaps, 0);
    CHECK_EQ(s_short_errs, 0);
}

static void test_constant_short_frames(void)
{
    for (int i = 0; i < 20; i++) packet(0, 24, i);
    brk();
    run();
    for (int i = 0; i < 20; i++) CHECK_EQ(times_got(24, i), 1);
    CHECK_EQ(s_got_n, 20);
    CHECK_EQ(drv.dmx.size, 25);
    CHECK(s_short_errs <= 2);
}

static void test_short_frames_of_varying_length(void)
{
    static const int len[] = { 24, 100, 50, 200, 24, 300, 128, 64, 500, 2 };
    for (int i = 0; i < 10; i++) packet(0, len[i], i);
    brk();
    run();
    for (int i = 0; i < 10; i++) CHECK_EQ(times_got(len[i], i), 1);
    CHECK_EQ(drv.dmx.size, 513);
}

static void test_one_cut_frame(void)
{
    packet(0, 512, 1);
    packet(0, 200, 2);      /* cable pulled, or a glitch before a break */
    for (int i = 3; i < 8; i++) packet(0, 512, i);
    brk();
    run();
    CHECK_EQ(times_got(512, 1), 1);
    CHECK_EQ(times_got(200, 2), 1);
    for (int i = 3; i < 8; i++) CHECK_EQ(times_got(512, i), 1);
    CHECK_EQ(drv.dmx.size, 513);
    CHECK_EQ(s_short_errs, 1);
}

static void test_grows_back(void)
{
    for (int i = 0; i < 4; i++) packet(0, 24, i);
    for (int i = 4; i < 8; i++) packet(0, 512, i);
    brk();
    run();
    for (int i = 0; i < 4; i++) CHECK_EQ(times_got(24, i), 1);
    for (int i = 4; i < 8; i++) CHECK_EQ(times_got(512, i), 1);
    CHECK_EQ(drv.dmx.size, 513);
}

/* two short, one long, over and over: the long one's top slots must arrive */
static void test_repeating_mixed_lengths(void)
{
    for (int i = 0; i < 12; i++) packet(0, i % 3 == 2 ? 512 : 24, i);
    brk();
    run();
    for (int i = 0; i < 12; i++) CHECK(times_got(i % 3 == 2 ? 512 : 24, i) >= 1);
}

static void test_stray_break_after_frame(void)
{
    for (int i = 0; i < 6; i++) {
        packet(0, 512, i);
        brk();
    }
    brk();
    run();
    for (int i = 0; i < 6; i++) CHECK_EQ(times_got(512, i), 1);
    CHECK_EQ(s_got_n, 6);
    CHECK_EQ(drv.dmx.size, 513);
}

/* SIP and text packets are short and must not set the DMX frame's size */
static void test_other_start_codes(void)
{
    packet(0, 512, 1);
    packet(0xCF, 25, 2);
    packet(0xCF, 25, 3);
    packet(0, 512, 4);
    packet(0x17, 40, 5);
    packet(0, 512, 6);
    brk();
    run();
    CHECK_EQ(s_got_n, 3);
    CHECK_EQ(times_got(512, 4), 1);
    CHECK_EQ(times_got(512, 6), 1);
    CHECK_EQ(drv.dmx.size, 513);
}

/* a start code and nothing else is no frame, and never a size */
static void test_start_code_only(void)
{
    packet(0, 512, 1);
    packet(0, 0, 2);
    packet(0, 0, 3);
    packet(0, 512, 4);
    brk();
    run();
    CHECK_EQ(s_got_n, 2);
    CHECK_EQ(times_got(512, 4), 1);
    CHECK_EQ(drv.dmx.size, 513);
    CHECK_EQ(s_seq_gaps, 0);
}

static void test_bad_slot_mid_frame(void)
{
    packet(0, 512, 1);
    brk();
    ev(EV_BYTE, 0);
    for (int i = 1; i <= 512; i++) ev(i == 100 ? EV_BAD_BYTE : EV_BYTE, slot(2, i));
    packet(0, 512, 3);
    brk();
    run();
    CHECK_EQ(s_got_n, 2);   /* the damaged frame is not forwarded */
    CHECK_EQ(times_got(512, 3), 1);
    CHECK_EQ(drv.dmx.size, 513);
}

static void test_rdm_between_short_frames(void)
{
    for (int i = 0; i < 8; i++) {
        packet(0, 24, i);
        if (i >= 3) {
            brk();
            uint8_t rdm[40] = { 0xCC, 0x01, 38 };
            rdm[20] = 0x20;     /* GET */
            for (int b = 0; b < 40; b++) ev(EV_BYTE, rdm[b]);
        }
    }
    brk();
    run();
    for (int i = 0; i < 8; i++) CHECK_EQ(times_got(24, i), 1);
    CHECK_EQ(s_got_n, 8);
    CHECK_EQ(drv.dmx.size, 25);
}


/* ---- the packet log (dmx/tap.c) ----------------------------------------- */

static uint8_t s_ring[8192];
static uint8_t s_log[8192];

/* An RDM packet: GET / SET / DISC request or response, @p pdl data bytes */
static int rdm(uint8_t *b, uint8_t cc, uint16_t pid, bool broadcast, int pdl)
{
    const int ml = 24 + pdl;
    memset(b, 0, (size_t)ml + 2);
    b[0] = 0xCC;
    b[1] = 0x01;
    b[2] = (uint8_t)ml;
    if (broadcast) {
        memset(&b[3], 0xFF, 6);
    } else {
        b[3] = 0x45; b[4] = 0x4E; b[8] = 0x07;   /* 454E:00000007 */
    }
    b[9] = 0x7F; b[10] = 0xF0; b[14] = 0x01;     /* 7FF0:00000001 */
    b[15] = 0x2A;                                /* transaction number */
    b[20] = cc;
    b[21] = (uint8_t)(pid >> 8);
    b[22] = (uint8_t)pid;
    b[23] = (uint8_t)pdl;
    for (int i = 0; i < pdl; i++) b[24 + i] = (uint8_t)(i * 3);
    uint16_t sum = 0;
    for (int i = 0; i < ml; i++) sum += b[i];
    b[ml] = (uint8_t)(sum >> 8);
    b[ml + 1] = (uint8_t)sum;
    return ml + 2;
}

static void wire(const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) ev(EV_BYTE, b[i]);
}

static void tap_on(size_t size)
{
    CHECK(dmx_tap_start(0, s_ring, size));
}

/* The log from record 1 on: up to @p max records into recs / bytes */
static int read_log(const dmx_tap_record_t **recs, const uint8_t **bytes, int max,
                    dmx_tap_info_t *info)
{
    size_t n = dmx_tap_read(0, 1, s_log, sizeof(s_log), info);
    int k = 0;
    for (size_t at = 0; at < n && k < max; k++) {
        recs[k] = (const dmx_tap_record_t *)&s_log[at];
        bytes[k] = &s_log[at + sizeof(dmx_tap_record_t)];
        at += recs[k]->size;
    }
    return k;
}

static void test_tap_rdm_exchange(void)
{
    tap_on(4096);
    uint8_t req[64], resp[64];
    int nq = rdm(req, 0x20, 0x00F0, false, 0);       /* GET DMX_START_ADDRESS */
    int nr = rdm(resp, 0x21, 0x00F0, false, 2);      /* its response */
    packet(0, 512, 1);
    brk();
    wire(req, nq);
    gap(500);                                         /* responder turnaround */
    brk();
    wire(resp, nr);
    packet(0, 512, 2);
    brk();
    run();

    const dmx_tap_record_t *r[8];
    const uint8_t *b[8];
    dmx_tap_info_t info;
    CHECK_EQ(read_log(r, b, 8, &info), 2);           /* the level frames are only counted */
    CHECK_EQ(info.levels_seen, 2);
    CHECK_EQ(info.first_seq, 1);
    CHECK_EQ(info.next_seq, 3);
    CHECK_EQ(r[0]->seq, 1);
    CHECK_EQ(r[0]->skipped, 1);                       /* the frame before it */
    CHECK_EQ(r[1]->skipped, 0);
    CHECK_EQ(r[0]->len, nq);
    CHECK_EQ(r[0]->done_len, nq);
    CHECK_EQ(r[0]->kept, nq);
    CHECK_MEM(b[0], req, (size_t)nq);
    CHECK_EQ(r[0]->flags, 0);
    CHECK_EQ(r[1]->len, nr);
    CHECK_EQ(r[1]->done_len, nr);
    CHECK_MEM(b[1], resp, (size_t)nr);
    /* the response's break 500 us after the request's last byte (one byte
     * time later in the interrupt, or two when the error comes first) */
    uint32_t turn = r[1]->t_break - r[0]->t_done;
    CHECK(turn >= 544 && turn <= 588);
    CHECK_EQ(r[0]->t_done - r[0]->t_break, (uint32_t)nq * 44);
}

/* A discovery reply has no break: it is the request's tail */
static void test_tap_discovery_reply(void)
{
    tap_on(4096);
    uint8_t dub[64];
    int nd = rdm(dub, 0x10, 0x0001, true, 12);        /* DISC_UNIQUE_BRANCH */
    static const uint8_t reply[24] = {
        0xFE, 0xFE, 0xFE, 0xFE, 0xFE, 0xFE, 0xFE, 0xAA,
        0xEF, 0x55, 0xFE, 0x5F, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAB, 0x57,
        0xAA, 0x55, 0xBA, 0x5D };
    packet(0, 512, 1);
    brk();
    wire(dub, nd);
    gap(300);
    wire(reply, 24);
    gap(3000);
    packet(0, 512, 2);
    brk();
    run();

    const dmx_tap_record_t *r[8];
    const uint8_t *b[8];
    dmx_tap_info_t info;
    CHECK_EQ(read_log(r, b, 8, &info), 1);
    CHECK_EQ(r[0]->done_len, nd);
    CHECK_EQ(r[0]->len, nd + 24);
    CHECK_EQ(r[0]->kept, nd + 24);
    CHECK_MEM(b[0], dub, (size_t)nd);
    CHECK_MEM(b[0] + nd, reply, 24);
    CHECK_EQ(r[0]->t_tail - r[0]->t_done, 300 + 44);
    CHECK_EQ(r[0]->t_last - r[0]->t_tail, 23 * 44);
    CHECK_EQ(r[0]->flags, 0);
}

/* Frames cut short and frames with a bad slot are logged, whole ones not */
static void test_tap_short_and_damaged_frames(void)
{
    tap_on(4096);
    packet(0, 512, 1);
    packet(0, 200, 2);                                /* cut short by the next break */
    packet(0, 512, 3);
    brk();
    ev(EV_BYTE, 0);
    for (int i = 1; i <= 512; i++) ev(i == 100 ? EV_BAD_BYTE : EV_BYTE, slot(4, i));
    packet(0, 512, 5);
    brk();
    run();

    const dmx_tap_record_t *r[8];
    const uint8_t *b[8];
    dmx_tap_info_t info;
    CHECK_EQ(read_log(r, b, 8, &info), 2);
    CHECK_EQ(info.levels_seen, 3);
    CHECK_EQ(r[0]->len, 201);
    CHECK_EQ(r[0]->done_len, 0);
    CHECK_EQ(r[0]->kept, DMX_TAP_KEEP_LEVELS);
    CHECK_EQ(r[0]->flags, 0);                         /* the break's null is no error */
    CHECK_EQ(b[0][0], 0);
    CHECK_EQ(b[0][1], slot(2, 1));
    CHECK_EQ(r[1]->len, 513);
    CHECK_EQ(r[1]->flags, DMX_TAP_F_FRAMING);
    CHECK_EQ(r[1]->err_at - 1, 100);                  /* slot 100 */
}

static void test_tap_levels_on(void)
{
    tap_on(4096);
    dmx_tap_levels(0, true);
    for (int i = 0; i < 3; i++) packet(0, 512, i);
    brk();
    run();
    const dmx_tap_record_t *r[8];
    const uint8_t *b[8];
    dmx_tap_info_t info;
    CHECK_EQ(read_log(r, b, 8, &info), 3);
    CHECK_EQ(info.levels_seen, 0);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(r[i]->len, 513);
        CHECK_EQ(r[i]->done_len, 513);
        CHECK_EQ(r[i]->kept, DMX_TAP_KEEP_LEVELS);
        CHECK_EQ(b[i][32], slot(i, 32));
    }
}

/* The oldest records go; readers see the numbers jump, and get whole records */
static void test_tap_ring_wraps(void)
{
    tap_on(1024);
    uint8_t req[64];
    int nq = rdm(req, 0x20, 0x0060, false, 0);        /* 26 bytes: 58 a record */
    for (int i = 0; i < 40; i++) {
        brk();
        req[15] = (uint8_t)i;                         /* the transaction number counts */
        wire(req, nq);
    }
    brk();
    run();

    dmx_tap_info_t info;
    size_t n = dmx_tap_read(0, 1, s_log, sizeof(s_log), &info);
    CHECK_EQ(info.last_seq, 40);
    CHECK_EQ(info.next_seq, 41);
    CHECK_EQ(info.first_seq, 40 - 1024 / 58 + 1);    /* 17 fit */
    CHECK_EQ(n, (size_t)(1024 / 58) * 58);
    uint32_t want = info.first_seq;
    for (size_t at = 0; at < n; want++) {
        const dmx_tap_record_t *r = (const dmx_tap_record_t *)&s_log[at];
        CHECK_EQ(r->seq, want);
        CHECK_EQ(s_log[at + sizeof(*r) + 15], (uint8_t)(want - 1));
        at += r->size;
    }
    /* a small buffer: whole records only, and where to go on from */
    n = dmx_tap_read(0, 30, s_log, 150, &info);
    CHECK_EQ(n, 116);
    CHECK_EQ(((const dmx_tap_record_t *)s_log)->seq, 30);
    CHECK_EQ(info.next_seq, 32);
    CHECK_EQ(dmx_tap_read(0, 41, s_log, sizeof(s_log), &info), 0);
    CHECK_EQ(info.next_seq, 41);
}

/* The last packet on a line that went quiet: closed by the reader */
static void test_tap_quiet_line(void)
{
    tap_on(4096);
    uint8_t req[64];
    int nq = rdm(req, 0x30, 0x1000, false, 1);        /* SET IDENTIFY_DEVICE */
    packet(0, 512, 1);
    brk();
    wire(req, nq);
    run();
    dmx_tap_info_t info;
    CHECK_EQ(dmx_tap_read(0, 1, s_log, sizeof(s_log), &info), 0);   /* not over yet */
    s_now += DMX_TAP_QUIET_US;
    const dmx_tap_record_t *r[8];
    const uint8_t *b[8];
    CHECK_EQ(read_log(r, b, 8, &info), 1);
    CHECK_EQ(r[0]->len, nq);
    CHECK_EQ(r[0]->flags, DMX_TAP_F_QUIET);
    CHECK_MEM(b[0], req, (size_t)nq);
}

/* Off: the interrupt leaves the ring alone */
static void test_tap_stopped(void)
{
    tap_on(4096);
    uint8_t req[64];
    int nq = rdm(req, 0x20, 0x0060, false, 0);
    brk();
    wire(req, nq);
    brk();
    dmx_tap_stop(0);
    memset(s_ring, 0x5A, sizeof(s_ring));
    brk();
    wire(req, nq);
    brk();
    run();
    for (size_t i = 0; i < sizeof(s_ring); i++) CHECK_EQ(s_ring[i], 0x5A);
    dmx_tap_info_t info;
    CHECK_EQ(dmx_tap_read(0, 1, s_log, sizeof(s_log), &info), 0);
}

#undef TEST_SETUP
#define TEST_SETUP() reset()

int main(void)
{
    for (int v = 0; v < 4; v++) {
        s_err_first = v & 1;
        s_late = v & 2;
        printf("-- %s, task %s\n", s_err_first ? "error before break" : "error with break",
               s_late ? "wakes after the next break" : "wakes at once");
        RUN(test_full_frames);
        RUN(test_constant_short_frames);
        RUN(test_short_frames_of_varying_length);
        RUN(test_one_cut_frame);
        RUN(test_grows_back);
        RUN(test_repeating_mixed_lengths);
        RUN(test_stray_break_after_frame);
        RUN(test_other_start_codes);
        RUN(test_start_code_only);
        RUN(test_bad_slot_mid_frame);
        RUN(test_rdm_between_short_frames);
        RUN(test_tap_rdm_exchange);
        RUN(test_tap_discovery_reply);
        RUN(test_tap_short_and_damaged_frames);
        RUN(test_tap_levels_on);
        RUN(test_tap_ring_wraps);
        RUN(test_tap_quiet_line);
        RUN(test_tap_stopped);
    }
    return test_summary();
}
