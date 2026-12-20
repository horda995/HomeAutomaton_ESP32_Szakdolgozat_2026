/* Settings in NVS, namespace "storage":
 *
 *   key           type   content                      default if not stored
 *   ------------  -----  ---------------------------  ------------------------
 *   ssid          str    Wi-Fi SSID                   WIFI_SSID_DEFAULT
 *   pass          str    Wi-Fi password               WIFI_PWD_DEFAULT
 *   apikey        str    OpenWeatherMap API key       OPENWEATHERMAP_APP_ID
 *   op_mode       i8     1 = automatic, 0 = manual    0 (manual)
 *   desired_temp  i64    °C                           20
 *   lat           i64    degrees × 100                LAT
 *   lon           i64    degrees × 100                LON
 *
 * Keys and types are the same as in the original version, so old values still load.
 * nvs_flash_init() runs once at boot (init_flash_settings() in main.cpp).
 */
#include "esp_log.h"
#include <cmath>
#include <string>
#include "nvs_flash.h"
#include "nvs.h"
#include "credentials.h"
#include "store_data.h"

using namespace std;

static const char *TAG = "NVS";
static const char *NVS_NAMESPACE = "storage";


/* =========================
   GENERIC HELPERS
   ========================= */

// Open, write one value, commit, close. Errors are logged with the key name.
template <typename SetFn>
static void write_value(const char *key, SetFn set)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Can't open NVS to write \"%s\": %s", key, esp_err_to_name(ret));
        return;
    }

    ret = set(handle);
    if (ret == ESP_OK)
        ret = nvs_commit(handle);
    if (ret != ESP_OK)
        ESP_LOGE(TAG, "Writing \"%s\" failed: %s", key, esp_err_to_name(ret));

    nvs_close(handle);
}

// Open read-only, read one value, close. False if it isn't stored yet (caller uses the default).
template <typename GetFn>
static bool read_value(const char *key, GetFn get)
{
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_OK)
    {
        ret = get(handle);
        nvs_close(handle);
    }

    if (ret == ESP_OK)
        return true;
    if (ret == ESP_ERR_NVS_NOT_FOUND)
        ESP_LOGW(TAG, "\"%s\" is not stored yet, using the default", key);
    else
        ESP_LOGE(TAG, "Reading \"%s\" failed (%s), using the default", key, esp_err_to_name(ret));
    return false;
}

static void write_str(const char *key, const char *value)
{
    if (value == nullptr)
    {
        ESP_LOGE(TAG, "Refusing to write a null string to \"%s\"", key);
        return;
    }
    write_value(key, [&](nvs_handle_t h) { return nvs_set_str(h, key, value); });
}

// Stored string, or `fallback`.
static string read_str(const char *key, const char *fallback)
{
    string value;
    const bool ok = read_value(key, [&](nvs_handle_t h) {
        size_t size = 0;                                   // includes the '\0'
        esp_err_t ret = nvs_get_str(h, key, nullptr, &size);
        if (ret != ESP_OK) return ret;
        value.resize(size);
        ret = nvs_get_str(h, key, value.data(), &size);
        value.resize(size > 0 ? size - 1 : 0);             // drop the '\0'
        return ret;
    });
    return ok ? value : string(fallback);
}

static void write_i64(const char *key, int64_t value)
{
    write_value(key, [&](nvs_handle_t h) { return nvs_set_i64(h, key, value); });
}

static int64_t read_i64(const char *key, int64_t fallback)
{
    int64_t value = 0;
    return read_value(key, [&](nvs_handle_t h) { return nvs_get_i64(h, key, &value); }) ? value : fallback;
}

// Coordinates are stored as int64 (value x 100). Rounded, because 0.1f * 100 truncates to 9.
static void write_scaled(const char *key, float value)
{
    write_i64(key, llroundf(value * 100.0f));
}

// In degrees, or `fallback`.
static float read_scaled(const char *key, float fallback)
{
    int64_t raw = 0;
    return read_value(key, [&](nvs_handle_t h) { return nvs_get_i64(h, key, &raw); }) ? raw / 100.0f : fallback;
}


/* =========================
   WRITE
   ========================= */

void nvs_write_wifi_ssid(const char* ssid)     { write_str("ssid", ssid); }
void nvs_write_wifi_pass(const char* pass)     { write_str("pass", pass); }
void nvs_write_apikey(const char* apikey)      { write_str("apikey", apikey); }

void nvs_write_operation_mode(bool op_mode)
{
    write_value("op_mode", [&](nvs_handle_t h) { return nvs_set_i8(h, "op_mode", op_mode ? 1 : 0); });
}

void nvs_write_desired_temp(int desired_temp)  { write_i64("desired_temp", desired_temp); }
void nvs_write_latitude(float lat)             { write_scaled("lat", lat); }
void nvs_write_longitude(float lon)            { write_scaled("lon", lon); }


/* =========================
   READ
   ========================= */

string nvs_read_wifi_ssid()
{
    string ssid = read_str("ssid", WIFI_SSID_DEFAULT);
    ESP_LOGI(TAG, "Wi-Fi SSID: \"%s\"", ssid.c_str());
    return ssid;
}

// Never log the password or the API key.
string nvs_read_wifi_pass()   { return read_str("pass", WIFI_PWD_DEFAULT); }
string nvs_read_apikey()      { return read_str("apikey", OPENWEATHERMAP_APP_ID); }

bool nvs_read_operation_mode()
{
    int8_t op_mode = 0;   // manual by default
    read_value("op_mode", [&](nvs_handle_t h) { return nvs_get_i8(h, "op_mode", &op_mode); });
    ESP_LOGI(TAG, "Operation mode: %s", op_mode ? "automatic" : "manual");
    return op_mode != 0;
}

int nvs_read_desired_temp()
{
    const int temp = static_cast<int>(read_i64("desired_temp", 20));
    ESP_LOGI(TAG, "Desired temperature: %d °C", temp);
    return temp;
}

float nvs_read_latitude()
{
    const float lat = read_scaled("lat", LAT);
    ESP_LOGI(TAG, "Latitude: %.2f", lat);
    return lat;
}

float nvs_read_longitude()
{
    const float lon = read_scaled("lon", LON);
    ESP_LOGI(TAG, "Longitude: %.2f", lon);
    return lon;
}
