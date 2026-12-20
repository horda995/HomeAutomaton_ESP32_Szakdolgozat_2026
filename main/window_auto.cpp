/* Automatic mode. Checked every minute, and right away when it's switched on or the
 * desired temperature changes.
 *
 *  1. Bad weather (thunderstorm, drizzle, rain, snow, or wind over WIND_MAX_MS): close.
 *  2. Same logic as the old servo firmware:
 *       room too warm: open if it's cooler outside, otherwise close
 *       room too cold: open if it's warmer outside, otherwise close
 *       room at the desired temperature: close
 *     It starts TEMP_HYST_C away from desired and keeps going until desired is reached,
 *     so the window doesn't flap around the target.
 *  3. No sensor reading or no fresh weather: leave the window alone.
 *
 * Only full open/close (no position feedback), only when the window isn't there already,
 * and at most once per MIN_MOVE_INTERVAL_S unless it's bad weather or the user changed
 * something. CO2 isn't used here.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "motor_control.h"
#include "room_data.h"
#include "weather_data.h"
#include "store_data.h"
#include "window_auto.h"
#include <atomic>

// Limits
#define CHECK_PERIOD_S        60
#define MIN_MOVE_INTERVAL_S   600     // 10 minutes between automatic moves
#define WEATHER_MAX_AGE_S     (45 * 60)   // fetched every 15 min, so this is 2 missed fetches
#define WIND_MAX_MS           10.0f   // 36 km/h
#define TEMP_HYST_C           1.0f

static const char *TAG = "auto";

extern Room_data Internal_room_data;
extern Weather_data Weather;

static TaskHandle_t auto_task_handle = nullptr;
// User changed the desired temperature: skip the 10-minute wait once
static std::atomic<bool> user_changed{false};

enum class Reason { None, BadWeather, Cooling, Warming };

static const char *reason_name(Reason r)
{
    switch (r) {
    case Reason::BadWeather: return "bad weather";
    case Reason::Cooling:    return "cooling";
    case Reason::Warming:    return "warming";
    default:                 return "room at desired temperature";
    }
}

static bool is_bad_weather(const std::vector<int> &ids, float wind_ms)
{
    for (int id : ids) {
        const int group = id / 100;
        if (group == 2 || group == 3 || group == 5 || group == 6) return true;
    }
    return wind_ms > WIND_MAX_MS;
}

void window_auto_set_mode(bool is_auto)
{
    if (Internal_room_data.get_is_auto() != is_auto) {
        Internal_room_data.set_is_auto(is_auto);
        nvs_write_operation_mode(is_auto);
        ESP_LOGI(TAG, "Operation mode set to %s", is_auto ? "automatic" : "manual");
        // Stop whatever automatic mode started
        if (!is_auto) motor_command(MotorCommand::StopAuto, true);
    }
    window_auto_refresh();
}

void window_auto_set_desired_temperature(int celsius)
{
    if (Internal_room_data.get_desired_temperature() != celsius) {
        Internal_room_data.set_desired_temperature(celsius);
        nvs_write_desired_temp(celsius);
        ESP_LOGI(TAG, "Desired temperature set to %d °C", celsius);
        user_changed = true;
        window_auto_refresh();
    }
}

void window_auto_refresh()
{
    if (auto_task_handle != nullptr) xTaskNotifyGive(auto_task_handle);
}

static bool window_is(WindowState state, WindowState a, WindowState b)
{
    return state == a || state == b;
}

void window_auto_task(void *params)
{
    auto_task_handle = xTaskGetCurrentTaskHandle();

    bool       was_auto    = false;
    Reason     open_reason = Reason::None;   // why we opened it, for the hysteresis
    bool       moved       = false;          // moved since auto was switched on
    TickType_t last_move   = 0;
    bool       woken       = true;           // check triggered by a user change
    bool       waiting_logged = false;

    while (true) {
        const bool is_auto = Internal_room_data.get_is_auto();
        if (!is_auto) {
            if (was_auto) ESP_LOGI(TAG, "Automatic mode off");
            was_auto = false;
            woken = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CHECK_PERIOD_S * 1000)) > 0;
            continue;
        }
        if (!was_auto) {
            // Just switched on
            ESP_LOGI(TAG, "Automatic mode on (window %s)", window_state_name(window_state()));
            was_auto    = true;
            moved       = false;
            open_reason = Reason::None;
        }

        // Inputs
        const bool     user_change = user_changed.exchange(false);
        const float    room_t   = Internal_room_data.get_internal_temperature();
        const float    desired  = static_cast<float>(Internal_room_data.get_desired_temperature());
        const bool     room_ok  = (Internal_room_data.get_co2() != 0);   // sensor has delivered a reading

        const long     age      = Weather.seconds_since_update();
        const bool     weather_ok = (age >= 0 && age <= WEATHER_MAX_AGE_S);
        const float    out_t    = Weather.get_temp();
        const bool     bad_weather = weather_ok && is_bad_weather(Weather.get_weather_id(), Weather.get_wind_speed());

        // Rules
        enum class Want { Nothing, Open, Close } want = Want::Nothing;
        Reason reason = Reason::None;
        if (bad_weather) {
            want = Want::Close;
            reason = Reason::BadWeather;
        } else if (weather_ok && room_ok) {
            const bool cooling = room_t > desired + TEMP_HYST_C || (open_reason == Reason::Cooling && room_t > desired);
            const bool warming = room_t < desired - TEMP_HYST_C || (open_reason == Reason::Warming && room_t < desired);
            if (cooling) {
                reason = Reason::Cooling;
                want = (out_t < room_t) ? Want::Open : Want::Close;
            } else if (warming) {
                reason = Reason::Warming;
                want = (out_t > room_t) ? Want::Open : Want::Close;
            } else {
                want = Want::Close;                                   // at desired
            }
        }
        if (!weather_ok)
            ESP_LOGD(TAG, "No fresh weather data: the window is not opened automatically");

        // Move only if needed, and not too often
        const WindowState state = window_state();
        const bool needed = (want == Want::Open  && !window_is(state, WindowState::Open,   WindowState::Opening)) ||
                            (want == Want::Close && !window_is(state, WindowState::Closed, WindowState::Closing));
        const TickType_t now = xTaskGetTickCount();
        const bool rate_ok = !moved || (now - last_move) >= pdMS_TO_TICKS(MIN_MOVE_INTERVAL_S * 1000)
                             || reason == Reason::BadWeather || user_change;
        const bool act = needed && rate_ok;
        if (act) {
            const bool open = (want == Want::Open);
            ESP_LOGI(TAG, "%s window (%s): room %.1f °C, desired %.0f °C, outside %.1f °C",
                     open ? "Opening" : "Closing", reason_name(reason),
                     static_cast<double>(room_t), static_cast<double>(desired), static_cast<double>(out_t));
            motor_command(open ? MotorCommand::Open : MotorCommand::Close, true);
            moved     = true;
            last_move = now;
        } else if (woken || (needed && !waiting_logged)) {
            // The user changed something and nothing moves, so log why
            if (!room_ok)
                ESP_LOGI(TAG, "Check: no move, no room reading from the SCD41 yet");
            else if (want == Want::Nothing && !weather_ok)
                ESP_LOGI(TAG, "Check: no move, no fresh weather data (room %.1f °C, desired %.0f °C)",
                         static_cast<double>(room_t), static_cast<double>(desired));
            else if (want == Want::Nothing)
                ESP_LOGI(TAG, "Check: no move, no reason (room %.1f °C, desired %.0f °C, outside %.1f °C)",
                         static_cast<double>(room_t), static_cast<double>(desired), static_cast<double>(out_t));
            else if (!needed)
                ESP_LOGI(TAG, "Check: no move, window already %s", window_state_name(state));
            else
                ESP_LOGI(TAG, "Check: %s wanted, waiting %lu s (at most one automatic move every %d min)",
                         want == Want::Open ? "open" : "close",
                         static_cast<unsigned long>((pdMS_TO_TICKS(MIN_MOVE_INTERVAL_S * 1000) - (now - last_move)) / configTICK_RATE_HZ),
                         MIN_MOVE_INTERVAL_S / 60);
        }

        waiting_logged = needed && !act;

        // Remember why it's open, for the hysteresis
        open_reason = (want == Want::Open) ? reason : Reason::None;

        // Wait for the next check or a refresh
        woken = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CHECK_PERIOD_S * 1000)) > 0;
    }
}
