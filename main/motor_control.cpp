/* Linear actuator on two relays, driven through a ULN2003A.
 *   GPIO 12 (K1_GPIO, relay K2 on the PCB) = close, switch position A
 *   GPIO 13 (K2_GPIO, relay K1 on the PCB) = open,  switch position B
 * The K1/K2 names are swapped compared to the PCB, so the logs print GPIO numbers.
 * Never both relays on (that shorts the supply), and always DEAD_MS with both off
 * before changing direction. The actuator has its own end stops.
 *
 * The 3-position switch wins over everything: while it's not in the middle, commands are
 * ignored. Commands come from the phone, the config page and automatic mode. Manual ones
 * turn automatic mode off.
 *
 * No encoder, so we only know the ends: a move that ran the full stroke time reached it,
 * anything shorter is Partial. Unknown after boot.
 */

#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "motor_control.h"
#include "room_data.h"
#include "store_data.h"
#include "MQTT.h"

// GPIO 12 -> ULN input 2 -> relay K2, GPIO 13 -> input 1 -> relay K1
#define K1_GPIO   GPIO_NUM_12
#define K2_GPIO   GPIO_NUM_13

// Switch
#define SW_A_GPIO GPIO_NUM_1   // A: close
#define SW_B_GPIO GPIO_NUM_2   // B: open

// Measured full strokes, closing is faster
#define OPEN_STROKE_MS   15000
#define CLOSE_STROKE_MS  13500
#define END_MARGIN_MS    2000    // to be sure the end stop is reached
// Stroke + margin is also the cutoff for any single movement, switch included.
#define JOG_TIMEOUT_MS   1000                              // stop this long after the last jog

#define DEAD_MS          150     // both off before changing direction
#define POLL_MS          10
#define DEBOUNCE_SAMPLES 4       // 40 ms

static const char *TAG = "actuator";

extern Room_data Internal_room_data;

typedef enum { DIR_STOP, DIR_A, DIR_B, DIR_FAULT } direction_t;

// Tested: B opens, A closes
#define DIR_OPEN  DIR_B
#define DIR_CLOSE DIR_A

struct CommandMsg
{
    MotorCommand cmd;
    bool from_auto;
};

static QueueHandle_t command_queue = nullptr;

static uint32_t stroke_ms(direction_t dir)    { return dir == DIR_OPEN ? OPEN_STROKE_MS : CLOSE_STROKE_MS; }
static uint32_t full_move_ms(direction_t dir) { return stroke_ms(dir) + END_MARGIN_MS; }
static std::atomic<WindowState> current_state{WindowState::Unknown};


/* =========================
   RELAYS AND SWITCH
   ========================= */

static void set_relays(bool k1_on, bool k2_on)
{
    if (k1_on && k2_on) {
        k1_on = false;
        k2_on = false;
    }
    gpio_set_level(K1_GPIO, k1_on ? 1 : 0);
    gpio_set_level(K2_GPIO, k2_on ? 1 : 0);
}

static void stop_motor(void)
{
    set_relays(false, false);
}

// Raw switch position. DIR_FAULT means both contacts closed, i.e. a wiring problem.
static direction_t read_switch_raw(void)
{
    bool a = (gpio_get_level(SW_A_GPIO) == 0);
    bool b = (gpio_get_level(SW_B_GPIO) == 0);
    if (a && b)  return DIR_FAULT;
    if (a)       return DIR_A;
    if (b)       return DIR_B;
    return DIR_STOP;
}

static void log_switch(direction_t pos)
{
    switch (pos) {
    case DIR_A:
        ESP_LOGI(TAG, "SWITCH: GPIO%d closed to GND (position A) -> close requested", SW_A_GPIO);
        break;
    case DIR_B:
        ESP_LOGI(TAG, "SWITCH: GPIO%d closed to GND (position B) -> open requested", SW_B_GPIO);
        break;
    case DIR_FAULT:
        ESP_LOGW(TAG, "SWITCH: GPIO%d and GPIO%d both closed (wiring fault) -> motor stopped", SW_A_GPIO, SW_B_GPIO);
        break;
    default:
        ESP_LOGI(TAG, "SWITCH: centre (both open) -> switch released");
        break;
    }
}

static void apply_direction(direction_t d)
{
    switch (d) {
    case DIR_A: set_relays(true, false); break;
    case DIR_B: set_relays(false, true); break;
    default:    stop_motor();            break;
    }
}


/* =========================
   STATE HELPERS
   ========================= */

const char *window_state_name(WindowState state)
{
    switch (state) {
    case WindowState::Closed:  return "closed";
    case WindowState::Open:    return "open";
    case WindowState::Partial: return "partial";
    case WindowState::Opening: return "opening";
    case WindowState::Closing: return "closing";
    default:                   return "unknown";
    }
}

WindowState window_state()
{
    return current_state.load();
}

// Full stroke time reached = at the end stop
static void on_motion_end(direction_t dir, TickType_t elapsed)
{
    WindowState state = WindowState::Partial;
    if (elapsed >= pdMS_TO_TICKS(stroke_ms(dir)))
        state = (dir == DIR_OPEN) ? WindowState::Open : WindowState::Closed;
    current_state = state;
    ESP_LOGI(TAG, "Window %s (moved %lu ms)", window_state_name(state),
             static_cast<unsigned long>(pdTICKS_TO_MS(elapsed)));
}

// Manual action: automatic mode off, so it never fights the user
static void switch_to_manual(const char *reason)
{
    if (!Internal_room_data.get_is_auto()) return;
    Internal_room_data.set_is_auto(false);
    nvs_write_operation_mode(false);
    ESP_LOGW(TAG, "Automatic mode OFF (%s)", reason);
    MQTT_publish_now();
}


/* =========================
   PUBLIC API
   ========================= */

// First thing in app_main, so the relays are off right after boot
void motor_control_init()
{
    command_queue = xQueueCreate(8, sizeof(CommandMsg));

    // Set the level before switching to output, so they never glitch high
    gpio_set_level(K1_GPIO, 0);
    gpio_set_level(K2_GPIO, 0);
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << K1_GPIO) | (1ULL << K2_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    stop_motor();

    // Pull-ups, a closed contact reads 0
    gpio_config_t sw_conf = {
        .pin_bit_mask = (1ULL << SW_A_GPIO) | (1ULL << SW_B_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&sw_conf));

    ESP_LOGI(TAG, "Relays off (GPIO%d, GPIO%d), switch inputs ready (A = GPIO%d, B = GPIO%d)",
             K1_GPIO, K2_GPIO, SW_A_GPIO, SW_B_GPIO);
    ESP_LOGI(TAG, "Full move: open %d ms, close %d ms (stroke + %d ms margin)",
             OPEN_STROKE_MS + END_MARGIN_MS, CLOSE_STROKE_MS + END_MARGIN_MS, END_MARGIN_MS);
}

void motor_command(MotorCommand cmd, bool from_auto)
{
    if (command_queue == nullptr) return;
    const CommandMsg msg = { cmd, from_auto };
    if (xQueueSend(command_queue, &msg, 0) != pdTRUE)
        ESP_LOGW(TAG, "Command queue full, command dropped");
}


/* =========================
   MOTOR TASK
   ========================= */

// Needs motor_control_init() first
void motor_control_task(void *params)
{
    stop_motor();
    vTaskDelay(pdMS_TO_TICKS(DEAD_MS));

    // Switch
    direction_t candidate = DIR_STOP;
    direction_t stable    = DIR_STOP;   // debounced
    direction_t logged    = DIR_STOP;   // last one logged
    int         count     = 0;
    bool        locked_out = false;     // after a cutoff, until the switch is back in the middle

    // Relays
    direction_t active    = DIR_STOP;
    TickType_t  run_start = 0;

    // Commanded movement
    direction_t remote_dir      = DIR_STOP;
    TickType_t  remote_start    = 0;
    TickType_t  remote_duration = 0;
    bool        remote_jog      = false;
    bool        remote_by_auto  = false;
    WindowState published_state = window_state();

    ESP_LOGI(TAG, "Window control ready: switch A (GPIO%d) closes, B (GPIO%d) opens; remote commands accepted",
             SW_A_GPIO, SW_B_GPIO);

    while (1) {
        const TickType_t now = xTaskGetTickCount();

        // Debounce
        direction_t raw = read_switch_raw();
        if (raw == candidate) {
            if (count < DEBOUNCE_SAMPLES) count++;
        } else {
            candidate = raw;
            count = 1;
        }
        if (count >= DEBOUNCE_SAMPLES) {
            stable = candidate;
        }

        // Log switch changes
        if (stable != logged) {
            logged = stable;
            log_switch(stable);
            if (stable == DIR_A || stable == DIR_B)
                switch_to_manual("physical switch used");
        }

        // The switch wins over commands
        if (stable == DIR_STOP) {
            locked_out = false;
        } else if (remote_dir != DIR_STOP) {
            remote_dir = DIR_STOP;
            ESP_LOGI(TAG, "Commanded movement cancelled by the switch");
        }

        // Commands
        CommandMsg msg;
        while (xQueueReceive(command_queue, &msg, 0) == pdTRUE) {
            if (stable != DIR_STOP) {
                ESP_LOGW(TAG, "Command ignored: the physical switch is in use");
                continue;
            }
            if (!msg.from_auto)
                switch_to_manual("manual command");

            switch (msg.cmd) {
            case MotorCommand::Stop:
                remote_dir = DIR_STOP;
                break;
            case MotorCommand::StopAuto:
                // Only stop what automatic mode started
                if (remote_dir != DIR_STOP && remote_by_auto) {
                    remote_dir = DIR_STOP;
                    ESP_LOGI(TAG, "Automatic movement stopped (automatic mode switched off)");
                }
                break;
            case MotorCommand::Open:
            case MotorCommand::Close:
                remote_dir      = (msg.cmd == MotorCommand::Open) ? DIR_OPEN : DIR_CLOSE;
                remote_start    = now;
                remote_duration = pdMS_TO_TICKS(full_move_ms(remote_dir));
                remote_jog      = false;
                remote_by_auto  = msg.from_auto;
                ESP_LOGI(TAG, "%s: full %s", msg.from_auto ? "Auto" : "Command",
                         msg.cmd == MotorCommand::Open ? "open" : "close");
                break;
            case MotorCommand::JogOpen:
            case MotorCommand::JogClose: {
                const direction_t dir = (msg.cmd == MotorCommand::JogOpen) ? DIR_OPEN : DIR_CLOSE;
                if (!(remote_jog && remote_dir == dir))
                    ESP_LOGI(TAG, "Jog %s", dir == DIR_OPEN ? "open" : "close");
                // Every jog extends the run by JOG_TIMEOUT_MS
                remote_dir      = dir;
                remote_start    = now;
                remote_duration = pdMS_TO_TICKS(JOG_TIMEOUT_MS);
                remote_jog      = true;
                remote_by_auto  = false;
                break;
            }
            }
        }

        // Time's up (full move done, or the jogs stopped)
        if (remote_dir != DIR_STOP && (now - remote_start) >= remote_duration) {
            if (remote_jog) ESP_LOGI(TAG, "Jog released");
            remote_dir = DIR_STOP;
        }

        // What the relays should do
        direction_t wanted;
        if (stable == DIR_FAULT)
            wanted = DIR_STOP;
        else if (stable != DIR_STOP)
            wanted = locked_out ? DIR_STOP : stable;
        else
            wanted = remote_dir;

        // Changing state: both off first
        if (wanted != active) {
            if (active != DIR_STOP)
                on_motion_end(active, xTaskGetTickCount() - run_start);
            stop_motor();
            active = DIR_STOP;
            vTaskDelay(pdMS_TO_TICKS(DEAD_MS));
            if (wanted == DIR_STOP) {
                ESP_LOGI(TAG, "both OFF");
            } else {
                apply_direction(wanted);
                active = wanted;
                run_start = xTaskGetTickCount();
                current_state = (wanted == DIR_OPEN) ? WindowState::Opening : WindowState::Closing;
                ESP_LOGI(TAG, "GPIO%d relay ON (%s)", wanted == DIR_A ? K1_GPIO : K2_GPIO,
                         wanted == DIR_OPEN ? "opening" : "closing");
            }
        }

        // Cutoff for a single movement
        if (active != DIR_STOP &&
            (xTaskGetTickCount() - run_start) >= pdMS_TO_TICKS(full_move_ms(active))) {
            on_motion_end(active, xTaskGetTickCount() - run_start);
            stop_motor();
            active = DIR_STOP;
            remote_dir = DIR_STOP;
            if (stable != DIR_STOP) {
                locked_out = true;
                ESP_LOGW(TAG, "Max run time reached, motor stopped. Return the switch to centre to re-arm.");
            }
        }

        // Window state changed: tell the phone now
        const WindowState state_now = window_state();
        if (state_now != published_state) {
            published_state = state_now;
            MQTT_publish_now();
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}
