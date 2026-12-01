/* dmx_handler.c on the host: RDM discovery, the raw RDM relay, saving and
 * driver installs, against fake fixtures. esp_dmx is faked here (its own
 * tests are test_dmx_rdm.c and test_dmx_rx.c). Includes the .c to run its
 * tasks by hand. */
#include "dmx_handler.c"

static void reset(void);
#define TEST_SETUP() reset()
#include "test.h"

#define P1 (&s_dmx.ports[0])
#define FX_MAX (DMX_MAX_DEVICES + 12)

int host_log_enabled;

/* ---- FreeRTOS: one task, and the others run as they are created -------- */

static int64_t T;
static int s_core, s_deadlocks, s_blocked_holding_bus, s_create_fail;
static void (*s_on_delay)(void);
static void (*s_on_timeout)(void);     /* a timed wait on a semaphore ran out */

int64_t esp_timer_get_time(void) { return T; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(T / 1000); }
void vTaskDelete(TaskHandle_t t) { (void)t; }

static SemaphoreHandle_t sem(int count)
{
    int *s = malloc(sizeof(int));
    *s = count;
    return s;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return sem(1); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return sem(0); }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait)
{
    int *c = s;
    if (*c > 0) {
        --*c;
        return pdTRUE;
    }
    if (wait == portMAX_DELAY) s_deadlocks++;
    else T += (int64_t)wait * 1000;
    if (wait != portMAX_DELAY && s_on_timeout) s_on_timeout();
    return pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    *(int *)s = 1;
    return pdTRUE;
}

EventGroupHandle_t xEventGroupCreate(void) { return calloc(1, sizeof(EventBits_t)); }
void vEventGroupDelete(EventGroupHandle_t e) { free(e); }
EventBits_t xEventGroupSetBits(EventGroupHandle_t e, EventBits_t b) { return *(EventBits_t *)e |= b; }
EventBits_t xEventGroupClearBits(EventGroupHandle_t e, EventBits_t b) { return *(EventBits_t *)e &= ~b; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t e, EventBits_t b, BaseType_t c, BaseType_t a,
                                TickType_t w)
{
    (void)b; (void)c; (void)a; (void)w;
    return *(EventBits_t *)e;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                   int priority, TaskHandle_t *out, int core)
{
    (void)stack; (void)priority;
    if (s_create_fail && !strncmp(name, "dmx_install", 11)) return pdFALSE;
    if (out) *out = arg;
    if (fn == output_task || fn == input_task) return pdPASS;   /* the test runs those */
    int was = s_core;
    s_core = core;
    fn(arg);
    s_core = was;
    return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
    if (s_dmx.initialized && P1->is_active && *(int *)P1->bus == 0) s_blocked_holding_bus++;
    T += (int64_t)ticks * 1000;
    if (s_on_delay) s_on_delay();
}

int gpio_reset_pin(int p) { (void)p; return 0; }
int gpio_set_direction(int p, int m) { (void)p; (void)m; return 0; }
int gpio_set_level(int p, uint32_t v) { (void)p; (void)v; return 0; }
esp_err_t board_gpio_isr_service(void) { return ESP_OK; }

/* ---- esp_dmx ----------------------------------------------------------- */

static struct {
    bool installed[4];
    int install_core, installs, install_fail, delete_refuse;
    int staged, commits, commit_after_delete, rx_left;
} drv;

bool dmx_driver_install(dmx_port_t n, const dmx_config_t *c, const dmx_personality_t *p, int count)
{
    (void)c; (void)p; (void)count;
    if (drv.install_fail || drv.installed[n]) return false;
    drv.installed[n] = true;
    drv.install_core = s_core;
    drv.installs++;
    return true;
}
bool dmx_driver_delete(dmx_port_t n)
{
    if (!drv.installed[n]) return false;
    if (drv.delete_refuse) {
        drv.delete_refuse--;
        return false;
    }
    drv.installed[n] = false;
    return true;
}
bool dmx_driver_is_installed(dmx_port_t n) { return drv.installed[n]; }
bool dmx_set_pin(dmx_port_t n, int tx, int rx, int en) { (void)n; (void)tx; (void)rx; (void)en; return true; }
uint32_t dmx_set_break_len(dmx_port_t n, uint32_t v) { (void)n; return v; }
uint32_t dmx_set_mab_len(dmx_port_t n, uint32_t v) { (void)n; return v; }
bool dmx_sniffer_enable(dmx_port_t n, int pin) { (void)n; (void)pin; return true; }
bool dmx_sniffer_disable(dmx_port_t n) { (void)n; return true; }
bool dmx_sniffer_get_data(dmx_port_t n, dmx_metadata_t *m) { (void)n; (void)m; return false; }
rdm_pid_t dmx_parameter_commit(dmx_port_t n)
{
    if (!drv.installed[n]) drv.commit_after_delete++;
    if (!drv.staged) return 0;
    drv.staged--;
    drv.commits++;
    return 0xF0;
}
const rdm_uid_t *rdm_uid_get(dmx_port_t n)
{
    static const rdm_uid_t me = {0x05E0, 0x00000001};
    (void)n;
    return &me;
}
bool rdm_send_response(dmx_port_t n) { (void)n; return true; }

/* the packet log (esp_dmx tap.c) */
static struct { void *ring; size_t size; bool levels; int starts, stops; uint32_t from; } tap;
bool dmx_tap_start(dmx_port_t n, void *ring, size_t size)
{
    (void)n;
    if (!drv.installed[n]) return false;
    tap.ring = ring;
    tap.size = size;
    tap.starts++;
    return true;
}
void dmx_tap_stop(dmx_port_t n)
{
    (void)n;
    if (!drv.installed[n]) drv.commit_after_delete++;   /* would touch a freed driver */
    tap.ring = NULL;
    tap.stops++;
}
void dmx_tap_levels(dmx_port_t n, bool levels) { (void)n; tap.levels = levels; }
size_t dmx_tap_read(dmx_port_t n, uint32_t from, void *d, size_t size, dmx_tap_info_t *info)
{
    (void)n; (void)size;
    tap.from = from;
    if (info) *info = (dmx_tap_info_t){.first_seq = 1, .next_seq = 3, .last_seq = 2};
    memset(d, 0xAB, 4);
    return 4;
}
size_t rdm_get_identify_device(dmx_port_t n, bool *i) { (void)n; *i = false; return 1; }

/* The line check's view of the line: another controller sending 44 frames a
 * second while T is in [on_from, on_until), heard only while the port has let
 * go of the line (dmx_release_line() until the next dmx_write()). noise: bytes
 * arrive but never a whole frame. */
static struct {
    int64_t on_from, on_until, last_t, heard_us;
    bool released, noise;
    int releases;
} line;

static void line_advance(void)
{
    int64_t a = line.last_t > line.on_from ? line.last_t : line.on_from;
    int64_t b = T < line.on_until ? T : line.on_until;
    if (line.released && b > a) line.heard_us += b - a;
    line.last_t = T;
}
bool dmx_release_line(dmx_port_t n, TickType_t w)
{
    (void)n; (void)w;
    line_advance();
    if (!line.released) line.releases++;
    line.released = true;
    return true;
}
void dmx_line_heard(dmx_port_t n, uint32_t *frames, int64_t *last_rx)
{
    (void)n;
    line_advance();
    if (frames) *frames = (uint32_t)(line.heard_us / 23000);
    if (last_rx) *last_rx = line.noise && line.released ? T : (line.heard_us ? line.last_t : 0);
}

/* the raw relay's line */
static struct { uint8_t sent[DMX_FRAME_SIZE], reply[300]; size_t sent_len, reply_len; TickType_t wait; int sends; } raw;

bool dmx_wait_sent(dmx_port_t n, TickType_t w) { (void)n; (void)w; return true; }
size_t dmx_write(dmx_port_t n, const void *s, size_t len)
{
    (void)n;
    line_advance();
    line.released = false;              /* the port drives the line again */
    if (len > sizeof(raw.sent)) return 0;
    memcpy(raw.sent, s, len);
    raw.sent_len = len;
    return len;
}
size_t dmx_send_num(dmx_port_t n, size_t len) { (void)n; raw.sends++; return len; }
size_t dmx_receive(dmx_port_t n, dmx_packet_t *pkt, TickType_t w)
{
    (void)n;
    raw.wait = w;
    if (drv.rx_left) {                  /* DMX that never stops arriving */
        if (--drv.rx_left == 0) P1->run = false;
        T += 23000;
        *pkt = (dmx_packet_t){.err = DMX_OK, .sc = 0, .size = DMX_FRAME_SIZE};
        return DMX_FRAME_SIZE;
    }
    if (pkt) *pkt = (dmx_packet_t){.err = raw.reply_len ? DMX_OK : DMX_ERR_TIMEOUT, .size = raw.reply_len};
    return raw.reply_len;
}
size_t dmx_read(dmx_port_t n, void *d, size_t len)
{
    (void)n;
    memcpy(d, raw.reply, len);
    return len;
}
size_t dmx_read_received(dmx_port_t n, void *d, size_t len, uint32_t *seq)
{
    (void)n;
    memset(d, 0, len);
    *seq = (uint32_t)(T / 23000) + 1;
    return len;
}

/* fake fixtures */
static struct {
    rdm_uid_t u;
    bool muted, cut;
    int drop;           /* mute replies still to lose */
    int busy;           /* ACK_TIMERs still to send */
    int timer_ms;
    int lose;           /* replies to GETs still to lose */
    int addr;           /* the DMX start address it has */
    bool keeps_addr;    /* ignores a new one */
} fx[FX_MAX];
static int s_nf, s_lookups;
static const char LABEL32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";

static uint64_t U(rdm_uid_t u) { return (uint64_t)u.man_id << 32 | u.dev_id; }
static int fixture(const rdm_uid_t *u)
{
    for (int i = 0; i < s_nf; i++) {
        if (U(fx[i].u) == U(*u) && !fx[i].cut) return i;
    }
    return -1;
}

bool rdm_send_disc_mute(dmx_port_t n, const rdm_uid_t *u, rdm_disc_mute_t *m, rdm_ack_t *ack)
{
    (void)n; (void)m;
    int i = fixture(u);
    if (i < 0) return false;
    fx[i].muted = true;
    if (fx[i].drop) {
        fx[i].drop--;
        return false;
    }
    ack->type = RDM_RESPONSE_TYPE_ACK;
    ack->src_uid = *u;
    return true;
}
bool rdm_send_disc_un_mute(dmx_port_t n, const rdm_uid_t *u, rdm_disc_mute_t *m, rdm_ack_t *ack)
{
    (void)n; (void)u; (void)m; (void)ack;
    for (int i = 0; i < s_nf; i++) {
        if (!fx[i].cut) fx[i].muted = false;
    }
    return true;
}
bool rdm_send_disc_unique_branch(dmx_port_t n, const rdm_disc_unique_branch_t *b, rdm_ack_t *ack)
{
    (void)n;
    int c = 0;
    for (int i = 0; i < s_nf; i++) {
        if (fx[i].cut || fx[i].muted || U(fx[i].u) < U(b->lower_bound) || U(fx[i].u) > U(b->upper_bound))
            continue;
        c++;
        ack->src_uid = fx[i].u;
    }
    ack->type = c == 0 ? RDM_RESPONSE_TYPE_NONE : c == 1 ? RDM_RESPONSE_TYPE_ACK : RDM_RESPONSE_TYPE_INVALID;
    return c == 1;
}

static bool answer(const rdm_uid_t *u, rdm_ack_t *ack)
{
    int i = fixture(u);
    s_lookups++;
    if (i < 0) return false;
    if (fx[i].lose) {
        fx[i].lose--;
        return false;
    }
    ack->src_uid = *u;
    if (fx[i].busy) {
        fx[i].busy--;
        ack->type = RDM_RESPONSE_TYPE_ACK_TIMER;
        ack->timer = (TickType_t)fx[i].timer_ms;
        return false;
    }
    ack->type = RDM_RESPONSE_TYPE_ACK;
    return true;
}
/* bounded as the driver's codec is: the null needs room too */
static void put_label(char *d, size_t size)
{
    size_t n = size - 1 < 32 ? size - 1 : 32;
    memcpy(d, LABEL32, n);
    d[n] = '\0';
}
size_t rdm_send_get_device_info(dmx_port_t n, const rdm_uid_t *u, rdm_sub_device_t s,
                                rdm_device_info_t *d, rdm_ack_t *ack)
{
    (void)n; (void)s;
    if (!answer(u, ack)) return 0;
    d->dmx_start_address = 101;
    d->footprint = 16;
    return 19;
}
size_t rdm_send_request(dmx_port_t n, const rdm_request_t *r, const char *f, void *pd, size_t size,
                        rdm_ack_t *ack)
{
    (void)n; (void)f;
    if (!answer(r->dest_uid, ack)) return 0;
    if (pd && size) put_label(pd, size);
    return 32;
}
size_t rdm_send_get_software_version_label(dmx_port_t n, const rdm_uid_t *u, rdm_sub_device_t s,
                                           char *d, size_t size, rdm_ack_t *ack)
{
    (void)n; (void)s;
    if (!answer(u, ack)) return 0;
    put_label(d, size);
    return 32;
}
bool rdm_send_set_dmx_start_address(dmx_port_t n, const rdm_uid_t *u, rdm_sub_device_t s,
                                    const uint16_t a, rdm_ack_t *ack)
{
    (void)n; (void)s;
    for (int i = 0; i < s_nf; i++) {
        if (!fx[i].cut && !fx[i].keeps_addr && rdm_uid_is_target(&fx[i].u, u)) fx[i].addr = a;
    }
    return answer(u, ack);      /* a broadcast finds no one to answer */
}
size_t rdm_send_get_dmx_start_address(dmx_port_t n, const rdm_uid_t *u, rdm_sub_device_t s,
                                      uint16_t *a, rdm_ack_t *ack)
{
    (void)n; (void)s;
    if (!answer(u, ack)) return 0;
    *a = (uint16_t)fx[fixture(u)].addr;
    return 2;
}

/* ---- helpers ----------------------------------------------------------- */

static void configure(dmx_mode_t mode)
{
    port_config_t c = {.mode = mode, .rdm_enabled = true, .out_rate_hz = CONFIG_DMX_RATE_DEFAULT,
                       .break_us = CONFIG_DMX_BREAK_DEFAULT, .mab_us = CONFIG_DMX_MAB_DEFAULT,
                       .out_slots = CONFIG_DMX_SLOTS_MAX};
    xSemaphoreGive(P1->out_done);       /* the task we don't run */
    xSemaphoreGive(P1->in_done);
    dmx_handler_configure_port(1, &c);
}

static void reset(void)
{
    if (s_dmx.initialized) {
        for (int i = 0; i < DMX_PORT_MAX; i++) {
            xSemaphoreGive(s_dmx.ports[i].out_done);
            xSemaphoreGive(s_dmx.ports[i].in_done);
        }
        drv.delete_refuse = 0;
        dmx_handler_deinit();
    }
    memset(&drv, 0, sizeof(drv));
    memset(&raw, 0, sizeof(raw));
    memset(&line, 0, sizeof(line));
    memset(fx, 0, sizeof(fx));
    s_nf = s_lookups = s_deadlocks = s_blocked_holding_bus = s_create_fail = 0;
    s_on_delay = NULL;
    s_on_timeout = NULL;
    s_core = BOARD_CORE_NET;
    T = 1000000;
    dmx_handler_init();
    configure(DMX_MODE_RDM_MASTER);
    dmx_handler_start_port(1);
}

static void fixtures(int n)
{
    s_nf = n;
    for (int i = 0; i < n; i++) fx[i].u = (rdm_uid_t){0x4C44, 0x1000u + (uint32_t)i * 7919u};
}
static void full(void) { dmx_handler_rdm_discover(1); }
static void background(int passes)
{
    while (passes--) dmx_handler_rdm_discover_mode(1, DMX_DISC_INCREMENTAL);
}
static int listed(void)
{
    rdm_uid_t u[FX_MAX];
    return (int)dmx_handler_get_rdm_uids(1, u, FX_MAX);
}
static bool is_listed(int i)
{
    rdm_uid_t u[FX_MAX];
    size_t n = dmx_handler_get_rdm_uids(1, u, FX_MAX);
    for (size_t k = 0; k < n; k++) {
        if (U(u[k]) == U(fx[i].u)) return true;
    }
    return false;
}

/* ---- discovery --------------------------------------------------------- */

static void test_discovery_full(void)
{
    fixtures(6);
    full();
    CHECK_EQ(listed(), 6);
    CHECK(dmx_handler_rdm_tod_valid(1));
    background(120);
    CHECK_EQ(listed(), 6);
    CHECK_EQ(s_deadlocks, 0);
}

static void test_discovery_lost_mute_replies(void)
{
    fixtures(6);
    full();
    fx[2].drop = 3;                 /* all three tries */
    background(1);
    CHECK_EQ(listed(), 6);          /* one miss is no loss */
    background(120);
    CHECK_EQ(listed(), 6);
}

static void test_discovery_cable_out_for_a_moment(void)
{
    fixtures(6);
    full();
    for (int i = 2; i < 6; i++) fx[i].cut = true;
    background(1);
    CHECK_EQ(listed(), 6);
    for (int i = 2; i < 6; i++) fx[i].cut = false;
    background(1);
    CHECK_EQ(listed(), 6);
}

static void test_discovery_gone_then_back(void)
{
    fixtures(6);
    full();
    fx[4].cut = true;
    background(1);
    CHECK(is_listed(4));
    background(1);
    CHECK(!is_listed(4));
    CHECK_EQ(listed(), 5);
    fx[4].cut = false;              /* still muted, as it was never powered off */
    background(1);
    CHECK(is_listed(4));
    CHECK_EQ(listed(), 6);
}

static void test_discovery_misses_in_a_row(void)
{
    fixtures(3);
    full();
    for (int i = 0; i < 5; i++) {   /* every other pass missed */
        fx[1].cut = true;
        background(1);
        fx[1].cut = false;
        background(1);
        CHECK_EQ(listed(), 3);
    }
}

static void test_discovery_all_gone(void)
{
    fixtures(4);
    full();
    for (int i = 0; i < 4; i++) fx[i].cut = true;
    background(2);
    CHECK_EQ(listed(), 0);
    CHECK(dmx_handler_rdm_tod_valid(1));
    rdm_device_t d[4];
    size_t n = 4;
    CHECK_EQ(dmx_handler_get_rdm_devices(1, d, &n), ESP_OK);
    CHECK_EQ(n, 0);
}

static void test_discovery_forty(void)
{
    fixtures(40);
    full();
    CHECK_EQ(listed(), 40);
    background(5);
    CHECK_EQ(listed(), 40);
}

static void test_discovery_full_list(void)
{
    fixtures(DMX_MAX_DEVICES + 10);
    full();
    CHECK_EQ(listed(), DMX_MAX_DEVICES);
    dmx_port_status_t st;
    CHECK_EQ(dmx_handler_get_port_status(1, &st), ESP_OK);
    CHECK(st.rdm_list_full);
    background(3);
    CHECK_EQ(listed(), DMX_MAX_DEVICES);
    for (int i = 0; i < 20; i++) fx[i].cut = true;      /* room comes free */
    background(3);
    CHECK_EQ(listed(), DMX_MAX_DEVICES - 10);
    dmx_handler_get_port_status(1, &st);
    CHECK(!st.rdm_list_full);
}

static void test_discovery_flush(void)
{
    fixtures(5);
    full();
    s_nf = 2;
    dmx_handler_rdm_discover_mode(1, DMX_DISC_FLUSH);
    CHECK_EQ(listed(), 2);
}

static void test_discovery_random_faults(void)
{
    srand(7);
    fixtures(24);
    full();
    for (int round = 0; round < 2000; round++) {
        for (int i = 0; i < s_nf; i++) {
            fx[i].cut = rand() % 7 == 0;
            fx[i].drop = rand() % 11 == 0 ? rand() % 5 : 0;
        }
        background(1 + rand() % 3);
        for (int i = 0; i < s_nf; i++) {
            fx[i].cut = false;
            fx[i].drop = 0;
        }
        background(1);              /* one clean pass and everything is there */
        CHECK_EQ(listed(), s_nf);
        for (int i = 0; i < s_nf; i++) CHECK(is_listed(i));
    }
    CHECK_EQ(s_deadlocks, 0);
}

static void test_discovery_labels_whole(void)
{
    fixtures(1);
    full();
    rdm_device_t d;
    size_t n = 1;
    CHECK_EQ(dmx_handler_get_rdm_devices(1, &d, &n), ESP_OK);
    CHECK_STR(d.manufacturer_label, LABEL32);
    CHECK_STR(d.device_label, LABEL32);
    CHECK_STR(d.software_label, LABEL32);
}

static void test_discovery_ack_timer(void)
{
    fixtures(1);
    fx[0].busy = 1;
    fx[0].timer_ms = 200;
    int64_t t0 = T;
    full();
    rdm_device_t d;
    size_t n = 1;
    dmx_handler_get_rdm_devices(1, &d, &n);
    CHECK_EQ(d.dmx_start_address, 101);
    CHECK(T - t0 >= 200000);
    CHECK_EQ(s_blocked_holding_bus, 0);
}

static void test_discovery_ack_timer_bounded(void)
{
    fixtures(1);
    fx[0].busy = 1000000;
    fx[0].timer_ms = 0;             /* "now", for ever */
    int64_t t0 = T;
    full();
    CHECK(T - t0 <= 1100000);
    CHECK(s_lookups < 80);
    CHECK_EQ(listed(), 1);
    fx[0].timer_ms = 6553500;
    t0 = T;
    full();
    CHECK(T - t0 <= 1100000);
}

static void test_discovery_reads_lost_replies_again(void)
{
    fixtures(1);
    fx[0].lose = 2;                 /* DEVICE_INFO's first two replies */
    full();
    rdm_device_t d;
    size_t n = 1;
    dmx_handler_get_rdm_devices(1, &d, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(d.dmx_start_address, 101);
    CHECK(!strcmp(d.device_label, LABEL32));
    CHECK(!strcmp(d.software_label, LABEL32));
}

static void test_discovery_reads_give_up(void)
{
    fixtures(1);
    fx[0].lose = 1000000;           /* answers discovery, never a GET */
    full();
    CHECK_EQ(listed(), 1);
    CHECK(s_lookups <= 5 * RDM_GET_TRIES);
}

static void abort_now(void) { dmx_handler_rdm_abort_discovery(1); }

static void test_discovery_abort_keeps_list(void)
{
    fixtures(3);
    full();
    fixtures(4);
    fx[3].busy = 1;
    fx[3].timer_ms = 900;
    s_on_delay = abort_now;
    int64_t t0 = T;
    background(1);
    CHECK(T - t0 <= 100000);        /* didn't sit out the 900 ms */
    CHECK_EQ(listed(), 3);
    CHECK(!dmx_handler_rdm_is_discovering(1));
}

/* ---- raw relay --------------------------------------------------------- */

static const rdm_uid_t CONSOLE = {0x7A70, 0x01020304};
static const rdm_uid_t FIXTURE = {0x1234, 0x00000042};
static const rdm_uid_t OTHER = {0x1234, 0x00000099};

static void put_uid(uint8_t *d, rdm_uid_t u)
{
    d[0] = u.man_id >> 8; d[1] = (uint8_t)u.man_id;
    d[2] = u.dev_id >> 24; d[3] = u.dev_id >> 16; d[4] = u.dev_id >> 8; d[5] = (uint8_t)u.dev_id;
}
static size_t packet(uint8_t *b, rdm_uid_t to, rdm_uid_t from, uint8_t cc, uint16_t pid, int pdl)
{
    memset(b, 0, 300);
    b[0] = 0xCC; b[1] = 0x01; b[2] = (uint8_t)(24 + pdl);
    put_uid(b + 3, to);
    put_uid(b + 9, from);
    b[15] = 9; b[20] = cc;
    b[21] = pid >> 8; b[22] = (uint8_t)pid; b[23] = (uint8_t)pdl;
    uint16_t sum = 0;
    for (int i = 0; i < 24 + pdl; i++) sum += b[i];
    b[24 + pdl] = sum >> 8; b[25 + pdl] = (uint8_t)sum;
    return 26 + (size_t)pdl;
}
static esp_err_t relay(uint8_t cc, uint16_t pid, rdm_uid_t to)
{
    uint8_t req[300], resp[257];
    size_t got;
    size_t n = packet(req, to, CONSOLE, cc, pid, 0);
    return dmx_handler_rdm_transaction(1, req, n, resp, sizeof(resp), &got);
}
static esp_err_t reply_with(rdm_uid_t to, rdm_uid_t from, uint8_t cc, uint16_t pid)
{
    raw.reply_len = packet(raw.reply, to, from, cc, pid, 4);
    return relay(0x20, 0x0060, FIXTURE);
}

static void test_relay_takes_the_answer(void)
{
    CHECK_EQ(reply_with(CONSOLE, FIXTURE, 0x21, 0x0060), ESP_OK);
    CHECK(raw.wait >= 27);          /* two full packets and 2.8 ms */
}

static void test_relay_refuses_others(void)
{
    CHECK_EQ(reply_with(CONSOLE, OTHER, 0x21, 0x0060), ESP_ERR_INVALID_RESPONSE);
    CHECK_EQ(reply_with(OTHER, FIXTURE, 0x21, 0x0060), ESP_ERR_INVALID_RESPONSE);
    CHECK_EQ(reply_with(CONSOLE, FIXTURE, 0x31, 0x0060), ESP_ERR_INVALID_RESPONSE);
    CHECK_EQ(reply_with(CONSOLE, FIXTURE, 0x21, 0x0082), ESP_ERR_INVALID_RESPONSE);
    raw.reply_len = packet(raw.reply, FIXTURE, CONSOLE, 0x20, 0x0060, 0);   /* our own echo */
    CHECK_EQ(relay(0x20, 0x0060, FIXTURE), ESP_ERR_INVALID_RESPONSE);

    raw.reply_len = packet(raw.reply, CONSOLE, FIXTURE, 0x21, 0x0060, 4);
    raw.reply[23] = 9;              /* lengths disagree, checksum right */
    uint16_t sum = 0;
    for (int i = 0; i < 28; i++) sum += raw.reply[i];
    raw.reply[28] = sum >> 8; raw.reply[29] = (uint8_t)sum;
    CHECK_EQ(relay(0x20, 0x0060, FIXTURE), ESP_ERR_INVALID_RESPONSE);
}

static void test_relay_queued_message(void)
{
    raw.reply_len = packet(raw.reply, CONSOLE, FIXTURE, 0x21, 0x0082, 33);
    CHECK_EQ(relay(0x20, 0x0020, FIXTURE), ESP_OK);
    raw.reply_len = packet(raw.reply, CONSOLE, FIXTURE, 0x31, 0x00F0, 0);
    CHECK_EQ(relay(0x20, 0x0020, FIXTURE), ESP_OK);
    raw.reply_len = packet(raw.reply, CONSOLE, OTHER, 0x21, 0x0082, 0);
    CHECK_EQ(relay(0x20, 0x0020, FIXTURE), ESP_ERR_INVALID_RESPONSE);
}

static void test_relay_only_requests(void)
{
    static const uint8_t cc[] = {0x00, 0x10, 0x11, 0x21, 0x31, 0x40, 0xFF};
    for (size_t i = 0; i < sizeof(cc); i++) CHECK_EQ(relay(cc[i], 0x0060, FIXTURE), ESP_ERR_NOT_SUPPORTED);
    CHECK_EQ(raw.sends, 0);
    CHECK_EQ(relay(0x30, 0x00F0, RDM_UID_BROADCAST_ALL), ESP_OK);
    CHECK_EQ(raw.sends, 1);
}

/* ---- stopping a port --------------------------------------------------- */

static int s_slow_task_waits, s_waits_with_driver;
static void slow_task(void)
{
    if (drv.installed[P1->dmx_num]) s_waits_with_driver++;
    if (++s_slow_task_waits == 3) xSemaphoreGive(P1->out_done);   /* stops at last */
}

/* ---- output task: stop output, delta output ---------------------------- */

static struct { bool send, changing; uint8_t level; int calls, change_at; int64_t end; } src;

static bool test_source(uint8_t port, uint8_t *data, void *ud)
{
    (void)ud;
    src.calls++;
    if (src.changing) src.level++;      /* new levels faster than the port rate */
    if (src.calls == src.change_at) src.level = 7;
    memset(data, src.level, 512);
    if (T >= src.end) P1->run = false;
    return src.send;
}

/* Run the output task for @p ms of fake time; the frames it sent (the pass
 * that ends the run sends one too) */
static int run_output(int ms)
{
    int before = raw.sends;
    src.end = T + (int64_t)ms * 1000;
    P1->run = true;
    output_task(P1);
    return raw.sends - before;
}

static int start_output(void)
{
    configure(DMX_MODE_OUTPUT);
    dmx_handler_start_port(1);
    dmx_handler_set_frame_source(1, test_source, NULL);
    memset(&src, 0, sizeof(src));
    src.send = true;
    dmx_output_timing_t tm = effective_timing(P1);
    return (int)period_ticks(&tm);    /* ms per frame */
}

static void test_output_stopped(void)
{
    int period = start_output();
    CHECK(P1->is_active);
    src.send = false;                   /* "stop output" while every source is lost */
    CHECK_EQ(run_output(1000), 0);
    CHECK_EQ(P1->stats.frames_sent, 0);
    CHECK(src.calls >= 1000 / period - 1);   /* still asked at the port's rate */
    src.send = true;                    /* a source is back */
    int n = run_output(1000);
    CHECK(n >= 1000 / period && n <= 1000 / period + 2);
}

static void test_output_delta(void)
{
    int period = start_output();
    CHECK_EQ(dmx_handler_set_output_delta(1, true), ESP_OK);
    src.change_at = 1100 / period;      /* a scene, a fade or a test pattern changes it */
    /* the first frame, the same again 800 ms later, the change, and the
     * changed frame again 800 ms after that: nothing in between */
    CHECK_EQ(run_output(2500), 4);
    CHECK_EQ(raw.sent[1], 7);
    CHECK(src.calls >= 2500 / period);  /* it still looked at the port's rate */

    src.change_at = 0;
    src.changing = true;                /* new levels faster than the port rate */
    int n = run_output(1000);
    CHECK(n >= 1000 / period && n <= 1000 / period + 2);   /* never faster */

    src.changing = false;
    CHECK_EQ(dmx_handler_set_output_delta(1, false), ESP_OK);
    n = run_output(1000);               /* continuous again */
    CHECK(n >= 1000 / period && n <= 1000 / period + 2);
    CHECK_EQ(dmx_handler_set_output_delta(9, true), ESP_ERR_INVALID_ARG);
}

/* ---- the line check (the tester's sending ports) ----------------------- */

static struct { int calls; bool busy; } s_lcb;
static void on_line(uint8_t port, bool busy, void *ud)
{
    (void)port; (void)ud;
    s_lcb.calls++;
    s_lcb.busy = busy;
}
static void stop_at_end(void)
{
    if (T >= src.end) P1->run = false;  /* also while the port only listens */
}
static dmx_line_state_t line_state(void)
{
    dmx_line_status_t st = {.state = (dmx_line_state_t)-1};
    dmx_handler_get_line_status(1, &st);
    return st.state;
}
static void start_checked(dmx_mode_t mode, bool watch)
{
    memset(&s_lcb, 0, sizeof(s_lcb));
    line.releases = 0;
    dmx_handler_register_line_callback(on_line, NULL);
    dmx_handler_set_line_check(1, true, watch);
    configure(mode);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    dmx_handler_set_frame_source(1, test_source, NULL);
    memset(&src, 0, sizeof(src));
    src.send = true;
    s_on_delay = stop_at_end;
}

static void test_line_free(void)
{
    int period = start_output();                    /* no check: node mode */
    CHECK_EQ(line_state(), DMX_LINE_UNCHECKED);
    CHECK(run_output(1000) >= 1000 / period);
    CHECK_EQ(line.releases, 0);                     /* never lets go */

    start_checked(DMX_MODE_OUTPUT, true);
    CHECK_EQ(line_state(), DMX_LINE_LISTENING);     /* from the start: RDM waits */
    CHECK(!dmx_handler_line_free(1));
    int n = run_output(5000);
    CHECK_EQ(line_state(), DMX_LINE_SENDING);
    CHECK(dmx_handler_line_free(1));
    /* 5 s less the 1.2 s listening first, less a 60 ms look at the line
     * 2 s after it started */
    CHECK(n >= (3800 - 60) / period - 2 && n <= 3800 / period + 2);
    CHECK_EQ(line.releases, 1 + 1);                 /* the listen, one look */
    n = run_output(4000);
    CHECK(n >= (4000 - 2 * 60) / period - 2 && n <= 4000 / period + 2);
    CHECK_EQ(line.releases, 1 + 3);
    CHECK_EQ(s_lcb.calls, 0);
    dmx_line_status_t st;
    dmx_handler_get_line_status(1, &st);
    CHECK(st.check && st.watch);
    CHECK_EQ(st.heard_frames, 0);
    CHECK_EQ(st.heard_ago_ms, UINT32_MAX);
    dmx_handler_register_line_callback(NULL, NULL);
}

static void test_line_busy_from_the_start(void)
{
    line.on_from = 0;
    line.on_until = INT64_MAX;                      /* a console on the line */
    start_checked(DMX_MODE_RDM_MASTER, true);
    CHECK_EQ(run_output(3000), 0);                  /* never drives it */
    CHECK_EQ(line_state(), DMX_LINE_BUSY);
    CHECK(s_lcb.busy);
    CHECK_EQ(s_lcb.calls, 1);
    CHECK_EQ(src.calls, 0);                         /* not even asked for levels */
    /* RDM would collide with it */
    CHECK_EQ(dmx_handler_rdm_discover(1), ESP_ERR_INVALID_STATE);
    rdm_uid_t uid = {0x4C44, 1};
    CHECK_EQ(dmx_handler_rdm_set_address(1, uid, 10), ESP_ERR_INVALID_STATE);
    dmx_line_status_t st;
    dmx_handler_get_line_status(1, &st);
    CHECK(st.heard_frames > 100);                   /* it keeps counting the console's */
    CHECK(st.heard_ago_ms < 200);
    CHECK(st.for_ms >= 1500);

    /* "check again" while the console still sends: busy again */
    CHECK_EQ(dmx_handler_line_recheck(1), ESP_OK);
    CHECK_EQ(run_output(2000), 0);
    CHECK_EQ(line_state(), DMX_LINE_BUSY);

    /* console unplugged, then "check again": sends */
    line.on_until = T;
    CHECK_EQ(run_output(1000), 0);                  /* not on its own */
    CHECK_EQ(line_state(), DMX_LINE_BUSY);
    CHECK_EQ(dmx_handler_line_recheck(1), ESP_OK);
    CHECK(run_output(2000) > 0);
    CHECK_EQ(line_state(), DMX_LINE_SENDING);
    CHECK(!s_lcb.busy);
    CHECK_EQ(s_lcb.calls, 4);                       /* busy, listening, busy, listening */
    dmx_handler_register_line_callback(NULL, NULL);
}

static void test_line_console_turns_up(void)
{
    start_checked(DMX_MODE_OUTPUT, true);
    CHECK(run_output(3000) > 0);
    CHECK_EQ(line_state(), DMX_LINE_SENDING);
    line.on_from = T + 1000000;                     /* plugged in a second from now */
    line.on_until = INT64_MAX;
    run_output(1000);
    int sent = (int)P1->stats.frames_sent;
    run_output(3000);
    CHECK_EQ(line_state(), DMX_LINE_BUSY);          /* noticed at the next look */
    dmx_line_status_t st;
    dmx_handler_get_line_status(1, &st);
    CHECK(st.for_ms >= 3000 - 2200);                /* within 2 s and a look */
    CHECK((int)P1->stats.frames_sent - sent <= 2200 / 22);
    CHECK(s_lcb.busy);

    /* watch off: a console that turns up later goes unnoticed */
    line.on_from = line.on_until = 0;
    start_checked(DMX_MODE_OUTPUT, false);
    run_output(3000);
    int listened = line.releases;                   /* the first listen */
    line.on_from = T;
    line.on_until = INT64_MAX;
    CHECK(run_output(3000) >= 3000 / 23);
    CHECK_EQ(line_state(), DMX_LINE_SENDING);
    CHECK_EQ(line.releases, listened);              /* never looked again */
    /* turning the check off frees a busy port at once */
    line.on_from = 0;
    start_checked(DMX_MODE_OUTPUT, true);
    run_output(2000);
    CHECK_EQ(line_state(), DMX_LINE_BUSY);
    dmx_handler_set_line_check(1, false, false);
    CHECK(run_output(1000) > 0);
    CHECK_EQ(line_state(), DMX_LINE_UNCHECKED);
    CHECK(!s_lcb.busy);
    dmx_handler_register_line_callback(NULL, NULL);
}

static void test_line_noise(void)
{
    /* bytes on the line but never a frame: it listens a little longer and
     * goes on sending */
    line.noise = true;
    start_checked(DMX_MODE_OUTPUT, true);
    int n = run_output(6000);
    CHECK_EQ(line_state(), DMX_LINE_SENDING);
    CHECK(n >= (6000 - 1200 - 2 * 160) / 23 - 2);
}

static void test_line_idle(void)
{
    /* a pass-through whose input stopped: it lets go of the line once, and
     * notices a console turning up without any looks */
    start_checked(DMX_MODE_OUTPUT, true);
    CHECK(run_output(2000) > 0);
    int before = line.releases;
    src.send = false;
    CHECK_EQ(run_output(1000), 0);
    CHECK_EQ(line.releases, before + 1);
    line.on_from = T + 300000;
    line.on_until = INT64_MAX;
    run_output(1000);
    CHECK_EQ(line_state(), DMX_LINE_BUSY);
    dmx_line_status_t st;
    dmx_handler_get_line_status(1, &st);
    CHECK(st.for_ms >= 600);                        /* within a frame or so */
    CHECK_EQ(dmx_handler_line_recheck(2), ESP_ERR_INVALID_STATE);  /* port 2 isn't running */
}

static void test_stop_waits_for_a_slow_task(void)
{
    int64_t t0 = T;
    s_on_timeout = slow_task;
    CHECK_EQ(dmx_handler_stop_port(1), ESP_OK);
    CHECK_EQ(s_slow_task_waits, 3);
    CHECK_EQ(s_waits_with_driver, 3);           /* the driver stayed until then */
    CHECK(!drv.installed[P1->dmx_num]);
    CHECK(T - t0 >= 3 * 1500000);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
}

/* ---- SETs from the web UI ---------------------------------------------- */

static uint16_t listed_address(int i)
{
    rdm_device_t d[FX_MAX];
    size_t n = FX_MAX;
    dmx_handler_get_rdm_devices(1, d, &n);
    for (size_t k = 0; k < n; k++) {
        if (U(d[k].uid) == U(fx[i].u)) return d[k].dmx_start_address;
    }
    return 0;
}

static void test_set_address(void)
{
    fixtures(1);
    full();
    CHECK_EQ(dmx_handler_rdm_set_address(1, fx[0].u, 33), ESP_OK);
    CHECK_EQ(fx[0].addr, 33);
    CHECK_EQ(listed_address(0), 33);
}

static void test_set_address_ack_timer(void)
{
    fixtures(1);
    full();
    fx[0].busy = 1;
    fx[0].timer_ms = 200;
    int64_t t0 = T;
    CHECK_EQ(dmx_handler_rdm_set_address(1, fx[0].u, 40), ESP_OK);
    CHECK(T - t0 >= 200000);                   /* waited before reading it back */
    CHECK_EQ(listed_address(0), 40);
    CHECK_EQ(s_blocked_holding_bus, 0);
}

static void test_set_address_ack_timer_not_taken(void)
{
    fixtures(1);
    full();
    fx[0].busy = 1;
    fx[0].timer_ms = 100;
    fx[0].keeps_addr = true;
    CHECK_EQ(dmx_handler_rdm_set_address(1, fx[0].u, 40), ESP_ERR_TIMEOUT);
    CHECK_EQ(listed_address(0), 101);          /* from DEVICE_INFO, unchanged */
}

static void test_set_address_ack_timer_bounded(void)
{
    fixtures(1);
    full();
    fx[0].busy = 1000000;
    fx[0].timer_ms = 0;
    int64_t t0 = T;
    CHECK_EQ(dmx_handler_rdm_set_address(1, fx[0].u, 40), ESP_ERR_TIMEOUT);
    CHECK(T - t0 <= 1100000);
}

static void test_set_address_broadcast(void)
{
    fixtures(3);
    full();
    CHECK_EQ(dmx_handler_rdm_set_address(1, RDM_UID_BROADCAST_ALL, 7), ESP_OK);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(fx[i].addr, 7);
        CHECK_EQ(listed_address(i), 7);
    }
    rdm_uid_t maker = {0x4C44, 0xFFFFFFFF};    /* every fixture of one maker */
    CHECK_EQ(dmx_handler_rdm_set_address(1, maker, 9), ESP_OK);
    CHECK_EQ(listed_address(2), 9);
}

static void test_set_ack_timer_is_taken(void)
{
    fixtures(1);
    full();
    fx[0].busy = 1;
    uint8_t on = 1;
    CHECK_EQ(dmx_handler_rdm_set(1, fx[0].u, 0x1000, &on, 1), ESP_OK);
    fixtures(1);
    fx[0].cut = true;
    CHECK_EQ(dmx_handler_rdm_set(1, fx[0].u, 0x1000, &on, 1), ESP_ERR_TIMEOUT);
}

/* ---- port state notices (the line bias follows them) -------------------- */

static struct { uint8_t port; bool running; dmx_mode_t mode; } s_st[8];
static int s_nst;

static void on_state(uint8_t port, bool running, dmx_mode_t mode, void *ctx)
{
    (void)ctx;
    if (s_nst < 8) {
        s_st[s_nst].port = port;
        s_st[s_nst].running = running;
        s_st[s_nst].mode = mode;
    }
    s_nst++;
}

static void test_state_notices(void)
{
    s_nst = 0;
    dmx_handler_register_state_callback(on_state, NULL);
    configure(DMX_MODE_INPUT);              /* stops the running RDM controller */
    CHECK_EQ(s_nst, 1);
    CHECK_EQ(s_st[0].port, 1);
    CHECK(!s_st[0].running);
    CHECK_EQ(s_st[0].mode, DMX_MODE_RDM_MASTER);   /* the mode it was driving in */
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(s_nst, 2);
    CHECK(s_st[1].running);
    CHECK_EQ(s_st[1].mode, DMX_MODE_INPUT);
    configure(DMX_MODE_OUTPUT);
    CHECK_EQ(s_nst, 3);
    CHECK(!s_st[2].running);
    /* a port that fails to start never reports running */
    drv.install_fail = 1;
    CHECK(dmx_handler_start_port(1) != ESP_OK);
    CHECK_EQ(s_nst, 3);
    drv.install_fail = 0;
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(s_nst, 4);
    CHECK(s_st[3].running);
    CHECK_EQ(s_st[3].mode, DMX_MODE_OUTPUT);
    /* stopping a stopped port says nothing */
    xSemaphoreGive(P1->out_done);           /* the task we don't run */
    xSemaphoreGive(P1->in_done);
    CHECK_EQ(dmx_handler_stop_port(1), ESP_OK);
    CHECK_EQ(s_nst, 5);
    CHECK(!s_st[4].running);
    dmx_handler_stop_port(1);
    CHECK_EQ(s_nst, 5);
    dmx_handler_register_state_callback(NULL, NULL);
}

/* ---- the packet log (the tester's sniffer) ----------------------------- */

static void test_packet_log(void)
{
    uint8_t buf[16];
    size_t len = 99;
    uint32_t epoch = 0;
    dmx_tap_info_t info;
    memset(&tap, 0, sizeof(tap));
    /* off: nothing to read */
    CHECK_EQ(dmx_handler_read_packet_log(1, 1, buf, sizeof(buf), &len, &info, &epoch),
             ESP_ERR_INVALID_STATE);
    CHECK_EQ(len, 0);
    /* wanted on an RDM controller: waits for an input */
    CHECK_EQ(dmx_handler_set_packet_log(1, true), ESP_OK);
    CHECK_EQ(tap.starts, 0);
    configure(DMX_MODE_INPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(tap.starts, 1);
    CHECK_EQ(tap.size, DMX_PACKET_LOG_SIZE);
    CHECK(!tap.levels);
    CHECK_EQ(dmx_handler_read_packet_log(1, 7, buf, sizeof(buf), &len, &info, &epoch), ESP_OK);
    CHECK_EQ(len, 4);
    CHECK_EQ(tap.from, 7);
    CHECK_EQ(info.next_seq, 3);
    uint32_t first = epoch;
    CHECK(first != 0);
    /* levels: live, without a restart of the log */
    CHECK_EQ(dmx_handler_set_packet_log_levels(1, true), ESP_OK);
    CHECK(tap.levels);
    CHECK(dmx_handler_packet_log_levels(1));
    CHECK_EQ(tap.starts, 1);
    /* a restart of the port is a new log */
    configure(DMX_MODE_INPUT);
    CHECK_EQ(tap.stops, 1);
    CHECK_EQ(drv.commit_after_delete, 0);    /* stopped before the driver went */
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(tap.starts, 2);
    CHECK(tap.levels);
    dmx_handler_read_packet_log(1, 1, buf, sizeof(buf), &len, &info, &epoch);
    CHECK(epoch != first);
    /* not on an output */
    configure(DMX_MODE_OUTPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(tap.starts, 2);
    CHECK_EQ(dmx_handler_read_packet_log(1, 1, buf, sizeof(buf), &len, &info, &epoch),
             ESP_ERR_INVALID_STATE);
    /* switched off while running */
    configure(DMX_MODE_INPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(tap.starts, 3);
    CHECK_EQ(dmx_handler_set_packet_log(1, false), ESP_OK);
    CHECK_EQ(tap.stops, 3);
    CHECK(tap.ring == NULL);
    CHECK_EQ(dmx_handler_read_packet_log(1, 1, buf, sizeof(buf), &len, &info, &epoch),
             ESP_ERR_INVALID_STATE);
    configure(DMX_MODE_INPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(tap.starts, 3);                  /* stays off */
}

/* ---- driver installs and saving ---------------------------------------- */

static void test_install_on_dmx_core(void)
{
    CHECK_EQ(drv.installs, 1);
    CHECK_EQ(drv.install_core, BOARD_CORE_DMX);
    CHECK_EQ(s_deadlocks, 0);
}

static void test_install_without_the_task(void)
{
    configure(DMX_MODE_OUTPUT);
    s_create_fail = 1;
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(drv.installs, 2);
}

static void test_install_fails(void)
{
    configure(DMX_MODE_OUTPUT);
    drv.install_fail = 1;
    CHECK(dmx_handler_start_port(1) != ESP_OK);
    CHECK(!dmx_handler_rdm_available(1));
    CHECK_EQ(*(int *)P1->bus, 1);
}

static void test_uninstall_busy_driver(void)
{
    drv.delete_refuse = 3;          /* busy for a moment */
    configure(DMX_MODE_OUTPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(drv.installs, 2);

    drv.delete_refuse = 1000;       /* stuck */
    configure(DMX_MODE_OUTPUT);
    CHECK(P1->driver_installed);
    CHECK(!rdm_bus_ok(P1));
    CHECK(dmx_handler_start_port(1) != ESP_OK);
    drv.delete_refuse = 0;          /* free again */
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    CHECK_EQ(drv.installs, 3);
}

static void test_saved_while_dmx_runs(void)
{
    configure(DMX_MODE_RDM_RESPONDER);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    drv.staged = 2;
    drv.rx_left = 100;              /* 2.3 s */
    input_task(P1);
    CHECK_EQ(drv.commits, 2);
    CHECK_EQ(drv.commit_after_delete, 0);
}

static void test_plain_input_saves_nothing(void)
{
    configure(DMX_MODE_INPUT);
    CHECK_EQ(dmx_handler_start_port(1), ESP_OK);
    drv.staged = 1;
    drv.rx_left = 100;
    input_task(P1);
    CHECK_EQ(drv.commits, 0);
}

int main(void)
{
    RUN(test_discovery_full);
    RUN(test_discovery_lost_mute_replies);
    RUN(test_discovery_cable_out_for_a_moment);
    RUN(test_discovery_gone_then_back);
    RUN(test_discovery_misses_in_a_row);
    RUN(test_discovery_all_gone);
    RUN(test_discovery_forty);
    RUN(test_discovery_full_list);
    RUN(test_discovery_flush);
    RUN(test_discovery_random_faults);
    RUN(test_discovery_labels_whole);
    RUN(test_discovery_ack_timer);
    RUN(test_discovery_ack_timer_bounded);
    RUN(test_discovery_reads_lost_replies_again);
    RUN(test_discovery_reads_give_up);
    RUN(test_stop_waits_for_a_slow_task);
    RUN(test_line_free);
    RUN(test_line_busy_from_the_start);
    RUN(test_line_console_turns_up);
    RUN(test_line_noise);
    RUN(test_line_idle);
    RUN(test_output_stopped);
    RUN(test_output_delta);
    RUN(test_set_address);
    RUN(test_set_address_ack_timer);
    RUN(test_set_address_ack_timer_not_taken);
    RUN(test_set_address_ack_timer_bounded);
    RUN(test_set_address_broadcast);
    RUN(test_set_ack_timer_is_taken);
    RUN(test_discovery_abort_keeps_list);
    RUN(test_relay_takes_the_answer);
    RUN(test_relay_refuses_others);
    RUN(test_relay_queued_message);
    RUN(test_relay_only_requests);
    RUN(test_state_notices);
    RUN(test_packet_log);
    RUN(test_install_on_dmx_core);
    RUN(test_install_without_the_task);
    RUN(test_install_fails);
    RUN(test_uninstall_busy_driver);
    RUN(test_saved_while_dmx_runs);
    RUN(test_plain_input_saves_nothing);
    return test_summary();
}
