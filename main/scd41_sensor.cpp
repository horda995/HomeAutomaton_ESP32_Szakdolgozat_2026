/* SCD41: CO2 (ppm), temperature and humidity. Readings are filtered and stored in
 * Internal_room_data for MQTT and automatic mode. Needs i2cdev_init() first.
 */

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_system.h>
#include "esp_log.h"
#include <scd4x.h>
#include <cmath>
#include <algorithm>
#include "room_data.h"
#include "scd41_sensor.h"

#define I2C_PORT I2C_NUM_0
#define I2C_MASTER_SDA GPIO_NUM_38
#define I2C_MASTER_SCL GPIO_NUM_39

static const char *TAG = "SCD41";

/* Filtering, one reading every 5 s:
 *  1. Drop the reading if any value is out of range.
 *  2. Drop a value that jumped more than max_jump. If it keeps doing that for
 *     MAX_SPIKES_IN_ROW readings it's real, so start over from the new level.
 *  3. Median of the last 3.
 *  4. Average of the last 12 medians (1 minute). Lags about 30 s, which is fine here.
 */
#define MEASURE_PERIOD_MS   5000

/* The sensor's own temperature offset, it also corrects the humidity. Makes up for the heat
 * of the sensor and the board. Factory default is 4.0, bigger = lower reading.
 * Set at every boot, not saved to the sensor's EEPROM. */
#define TEMP_OFFSET_C       7.6f     // read 4.5 too high with 3.1, so 3.1 + 4.5
#define MEDIAN_WINDOW       3
#define AVG_WINDOW          12       // 1 minute
#define MAX_SPIKES_IN_ROW   3

// Plausible ranges, a bit tighter than the datasheet
#define CO2_MIN_PPM   300.0f
#define CO2_MAX_PPM   5000.0f
#define TEMP_MIN_C    -10.0f
#define TEMP_MAX_C    50.0f
#define HUM_MIN_PCT   0.0f
#define HUM_MAX_PCT   100.0f

// Biggest believable change in 5 s
#define CO2_MAX_JUMP_PPM   300.0f
#define TEMP_MAX_JUMP_C    2.0f
#define HUM_MAX_JUMP_PCT   10.0f

class Sample_filter
{
public:
    Sample_filter(const char *name, float max_jump) : name(name), max_jump(max_jump) {}

    // False if the reading was dropped as a spike
    bool add(float value, float &filtered)
    {
        if (has_last && std::fabs(value - last_accepted) > max_jump) {
            if (++spikes_in_row < MAX_SPIKES_IN_ROW) {
                ESP_LOGW(TAG, "%s spike dropped: %.2f (last %.2f)", name,
                         static_cast<double>(value), static_cast<double>(last_accepted));
                return false;
            }
            ESP_LOGW(TAG, "%s changed to %.2f and stayed there: restarting the filter", name,
                     static_cast<double>(value));
            median_count = avg_count = 0;   // start over at the new level
        }
        spikes_in_row = 0;
        has_last = true;
        last_accepted = value;

        // median
        median_buf[median_next] = value;
        median_next = (median_next + 1) % MEDIAN_WINDOW;
        if (median_count < MEDIAN_WINDOW) median_count++;
        float sorted[MEDIAN_WINDOW];
        std::copy(median_buf, median_buf + median_count, sorted);
        std::sort(sorted, sorted + median_count);
        const float median = (median_count % 2) ? sorted[median_count / 2]
                           : (sorted[median_count / 2 - 1] + sorted[median_count / 2]) / 2.0f;

        // moving average
        avg_buf[avg_next] = median;
        avg_next = (avg_next + 1) % AVG_WINDOW;
        if (avg_count < AVG_WINDOW) avg_count++;
        float sum = 0;
        for (int i = 0; i < avg_count; i++) sum += avg_buf[i];
        filtered = sum / avg_count;
        return true;
    }

private:
    const char *name;
    float max_jump;
    bool  has_last = false;
    float last_accepted = 0;
    int   spikes_in_row = 0;
    float median_buf[MEDIAN_WINDOW] = {};
    int   median_next = 0, median_count = 0;
    float avg_buf[AVG_WINDOW] = {};
    int   avg_next = 0, avg_count = 0;
};

extern Room_data Internal_room_data;

void scd41_task(void *pvParameters)
{
    i2c_dev_t dev{};

    esp_err_t err;

    // Same init as the UncleRus scd4x example, the driver does the datasheet delays.
    // If something fails only this task stops, the board keeps running.
#define SCD41_TRY(call, what)                                           \
    if ((err = (call)) != ESP_OK)                                       \
    {                                                                   \
        ESP_LOGE(TAG, what " failed: %s", esp_err_to_name(err));        \
        vTaskDelete(nullptr);                                           \
        return;                                                         \
    }

    SCD41_TRY(scd4x_init_desc(&dev, I2C_PORT, I2C_MASTER_SDA, I2C_MASTER_SCL), "scd4x_init_desc");

    ESP_LOGI(TAG, "Initializing sensor...");
    // The SCD41 doesn't ACK wake_up (datasheet), so an error here is normal
    if ((err = scd4x_wake_up(&dev)) != ESP_OK)
        ESP_LOGW(TAG, "Wake up not acknowledged (%s), this is normal", esp_err_to_name(err));
    SCD41_TRY(scd4x_stop_periodic_measurement(&dev), "Stop periodic measurement");
    SCD41_TRY(scd4x_reinit(&dev), "Reinit");
    ESP_LOGI(TAG, "Sensor initialized");

    // Only works while idle. If it fails the old offset stays.
    float old_offset = 0;
    if (scd4x_get_temperature_offset(&dev, &old_offset) == ESP_OK)
        ESP_LOGI(TAG, "Temperature offset in sensor: %.2f °C", static_cast<double>(old_offset));
    if ((err = scd4x_set_temperature_offset(&dev, TEMP_OFFSET_C)) == ESP_OK)
        ESP_LOGI(TAG, "Temperature offset set to %.2f °C", static_cast<double>(TEMP_OFFSET_C));
    else
        ESP_LOGW(TAG, "Setting temperature offset failed: %s", esp_err_to_name(err));

    uint16_t serial[3] = {};
    SCD41_TRY(scd4x_get_serial_number(&dev, &serial[0], &serial[1], &serial[2]), "Serial number read");
    ESP_LOGI(TAG, "Sensor serial number: 0x%04x%04x%04x", serial[0], serial[1], serial[2]);

    SCD41_TRY(scd4x_start_periodic_measurement(&dev), "Start periodic measurement");
    ESP_LOGI(TAG, "Periodic measurements started");
#undef SCD41_TRY

    uint16_t co2 = 0;
    float temperature = 0;
    float humidity = 0;

    Sample_filter co2_filter("CO2", CO2_MAX_JUMP_PPM);
    Sample_filter temp_filter("Temperature", TEMP_MAX_JUMP_C);
    Sample_filter hum_filter("Humidity", HUM_MAX_JUMP_PCT);

    while (true)
    {
        vTaskDelay(pdMS_TO_TICKS(MEASURE_PERIOD_MS));

        err = scd4x_read_measurement(
            &dev, &co2, &temperature, &humidity
        );

        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Error reading results: %s", esp_err_to_name(err));
            continue;
        }

        if (co2 == 0)
        {
            ESP_LOGW(TAG, "Invalid sample detected, skipping");
            continue;
        }

        // One bad value and the whole reading goes
        if (co2 < CO2_MIN_PPM || co2 > CO2_MAX_PPM ||
            temperature < TEMP_MIN_C || temperature > TEMP_MAX_C ||
            humidity < HUM_MIN_PCT || humidity > HUM_MAX_PCT)
        {
            ESP_LOGW(TAG, "Out-of-range reading dropped: CO2 %u ppm, %.2f °C, %.2f %%",
                     co2, static_cast<double>(temperature), static_cast<double>(humidity));
            continue;
        }

        // Spike check, median, average. A dropped spike keeps the last value.
        float co2_f = 0, temp_f = 0, hum_f = 0;
        if (co2_filter.add(co2, co2_f))
            Internal_room_data.set_co2(static_cast<uint16_t>(std::lround(co2_f)));
        if (temp_filter.add(temperature, temp_f))
            Internal_room_data.set_internal_temperature(temp_f);
        if (hum_filter.add(humidity, hum_f))
            Internal_room_data.set_internal_humidity(hum_f);

        ESP_LOGI(TAG, "Raw: %u ppm, %.2f °C, %.2f %%  ->  filtered: %u ppm, %.2f °C, %.2f %%",
                 co2, static_cast<double>(temperature), static_cast<double>(humidity),
                 Internal_room_data.get_co2(),
                 static_cast<double>(Internal_room_data.get_internal_temperature()),
                 static_cast<double>(Internal_room_data.get_internal_humidity()));
    }

}
