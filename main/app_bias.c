/*
 * RS-485 line bias switches (BOARD_DMX_BIAS_GPIO, Ghostlight rev1: GPIO1 and
 * GPIO2 drive the gate of a 2N7002, active high, with a 100k pull-down).
 *
 * Each pin follows its port's bias setting (port_config_t.bias): off, on, or
 * auto. Auto follows what the port is actually doing, as the DMX handler
 * reports it (dmx_handler_register_state_callback): biased while the port
 * runs as DMX output or RDM controller, from the moment it is running until
 * just before it stops. So a port that failed to start, the cable loopback
 * test (which runs the ports its own way) and safe mode all get it right.
 * An output whose line check found another controller on the line
 * (dmx_handler_register_line_callback) only listens, so it counts as an
 * input: that controller biases the line.
 *
 * The pins are driven low first thing at start-up and again before a
 * software restart. Through a reset, a crash or the bootloader the pin is an
 * input and the board's pull-down holds the switch open.
 *
 * Never gpio_reset_pin() these pins: it turns on the internal pull-up
 * (about 45k), which against the 100k pull-down puts some 2.3 V on the gate,
 * enough to close the switch.
 *
 * Switching needs no care for the DMX timing: while the transceiver drives
 * the line its levels win over the bias, so changing it mid-frame changes
 * nothing on the wire. It only shows while nobody drives the line (between
 * an RDM request and its answer, or on an idle line).
 */
#include "app.h"
#include "board.h"
#include "dmx_handler.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "bias";

static const int8_t k_bias_pin[BOARD_DMX_PORTS] = BOARD_DMX_BIAS_GPIO;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint8_t setting;      /* port_bias_t, from the settings */
    bool running;         /* the DMX handler runs the port ... */
    dmx_mode_t mode;      /* ... in this mode */
    bool busy;            /* an output that found its line busy: it only listens */
    int8_t level;         /* what the pin drives: 0 / 1 */
} s_port[BOARD_DMX_PORTS];
static bool s_safe;       /* safe mode: never biased */

static void bias_all_off(void)
{
    for (int i = 0; i < BOARD_DMX_PORTS; i++) {
        if (k_bias_pin[i] < 0) continue;
        gpio_set_level(k_bias_pin[i], 0);
        s_port[i].level = 0;
    }
}

/* Sets port @p i's pin from its state. Caller holds s_lock. Returns the new
 * level when it changed, else -1 (the caller logs, outside the lock). */
static int update_locked(int i)
{
    if (k_bias_pin[i] < 0) return -1;
    dmx_mode_t mode = !s_port[i].running ? DMX_MODE_DISABLED
                    : s_port[i].busy ? DMX_MODE_INPUT : s_port[i].mode;
    int8_t level = !s_safe && config_bias_wanted(s_port[i].setting, mode) ? 1 : 0;
    if (level == s_port[i].level) return -1;
    gpio_set_level(k_bias_pin[i], level);
    s_port[i].level = level;
    return level;
}

static void log_change(int port, int level)
{
    if (level >= 0) ESP_LOGI(TAG, "Port %d: line bias %s", port, level ? "on" : "off");
}

/* DMX handler: a port started or is about to stop (state lock held there) */
static void on_port_state(uint8_t port, bool running, dmx_mode_t mode, void *user_data)
{
    (void)user_data;
    if (port < 1 || port > BOARD_DMX_PORTS) return;
    taskENTER_CRITICAL(&s_lock);
    s_port[port - 1].running = running;
    s_port[port - 1].mode = mode;
    int level = update_locked(port - 1);
    taskEXIT_CRITICAL(&s_lock);
    log_change(port, level);
}

/* DMX handler: an output found its line busy, or no longer (output task) */
static void on_line(uint8_t port, bool busy, void *user_data)
{
    (void)user_data;
    if (port < 1 || port > BOARD_DMX_PORTS) return;
    taskENTER_CRITICAL(&s_lock);
    s_port[port - 1].busy = busy;
    int level = update_locked(port - 1);
    taskEXIT_CRITICAL(&s_lock);
    log_change(port, level);
}

void app_bias_init(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < BOARD_DMX_PORTS; i++) {
        s_port[i].setting = PORT_BIAS_OFF;   /* until the settings are applied */
        if (k_bias_pin[i] < 0) continue;
        gpio_set_level(k_bias_pin[i], 0);    /* the output latch first: no high glitch */
        mask |= 1ULL << k_bias_pin[i];
    }
    if (!mask) return;
    const gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,   /* low even if the output is ever turned off */
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bias pins: %s", esp_err_to_name(err));
    }
    bias_all_off();
    /* Restarts (web, firmware update, factory reset) open the switches
     * before the reset does */
    esp_register_shutdown_handler(bias_all_off);
}

void app_bias_follow_ports(void)
{
    dmx_handler_register_state_callback(on_port_state, NULL);
    dmx_handler_register_line_callback(on_line, NULL);
}

void app_bias_setting(int port, uint8_t setting, bool safe_mode)
{
    if (port < 1 || port > BOARD_DMX_PORTS) return;
    taskENTER_CRITICAL(&s_lock);
    s_safe = safe_mode;
    s_port[port - 1].setting = setting;
    int level = update_locked(port - 1);
    taskEXIT_CRITICAL(&s_lock);
    log_change(port, level);
}

int app_bias_state(int port)
{
    if (port < 1 || port > BOARD_DMX_PORTS || k_bias_pin[port - 1] < 0) return -1;
    return s_port[port - 1].level;
}
