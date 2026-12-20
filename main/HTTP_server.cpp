/* Config page: Wi-Fi, API key, location, mode and the window buttons.
 * HTTPS on 443 with a self-signed certificate (main/certs), so the browser warns once.
 * Everything needs the login from credentials.h (Basic Auth). Port 80 just redirects.
 */

#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <sys/param.h>
#include "esp_netif.h"
#include <esp_https_server.h>
#include <sys/stat.h>
#include "esp_spiffs.h"
#include "room_data.h"
#include "weather_data.h"
#include "WiFi_STA.h"
#include <string>
#include "HTTP_request_handler.h"
#include "store_data.h"
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cmath>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "credentials.h"
#include "motor_control.h"
#include "window_auto.h"
#include "cJSON.h"
#include <algorithm>
#include <vector>
#include "HTTP_server.h"   // `server` lives there

static auto TAG = "HTTPS_SERVER";
#define CONFIG_PAGE_HTML_PATH "/spiffs/config_page.html"
char config_html[20480];     // the page is about 16 KB
char response_data[20480];
extern Room_data Internal_room_data;
extern Weather_data Weather;

// Certificate and key, embedded via EMBED_TXTFILES
extern const uint8_t servercert_start[] asm("_binary_servercert_pem_start");
extern const uint8_t servercert_end[]   asm("_binary_servercert_pem_end");
extern const uint8_t prvtkey_start[]    asm("_binary_prvtkey_pem_start");
extern const uint8_t prvtkey_end[]      asm("_binary_prvtkey_pem_end");

/* =========================
   LOGIN (HTTP Basic Auth)
   ========================= */

// Don't build with the placeholder login
static constexpr bool str_equal(const char *a, const char *b)
{
    return *a == *b && (*a == '\0' || str_equal(a + 1, b + 1));
}
static constexpr size_t str_length(const char *s)
{
    return *s == '\0' ? 0 : 1 + str_length(s + 1);
}

static_assert(str_length(CONFIG_PAGE_PASS) >= 8, "CONFIG_PAGE_PASS must be at least 8 characters");

// Expected "Authorization: Basic ..." value, computed once
static const string &expected_auth_header()
{
    static string expected;
    if (expected.empty())
    {
        const string credentials = string(CONFIG_PAGE_USER) + ":" + CONFIG_PAGE_PASS;
        unsigned char encoded[256];
        size_t encoded_len = 0;
        mbedtls_base64_encode(encoded, sizeof(encoded), &encoded_len,
                              reinterpret_cast<const unsigned char *>(credentials.data()), credentials.size());
        expected = "Basic " + string(reinterpret_cast<const char *>(encoded), encoded_len);
    }
    return expected;
}

// Constant time, so timing doesn't give away the password
static bool constant_time_equal(const string &a, const string &b)
{
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); i++)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

// False: 401 was sent (the browser shows its login box) and the handler should just return.
static bool check_auth(httpd_req_t *req)
{
    const size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (len > 0 && len < 512)
    {
        string header(len, '\0');
        if (httpd_req_get_hdr_value_str(req, "Authorization", header.data(), len + 1) == ESP_OK &&
            constant_time_equal(header, expected_auth_header()))
        {
            return true;
        }
        // Wrong password, slow down guessing
        ESP_LOGW(TAG, "Wrong login for %s", req->uri);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"HomeAutomaton\", charset=\"UTF-8\"");
    httpd_resp_send(req, "Login required", HTTPD_RESP_USE_STRLEN);
    return false;
}

// Form numbers. stoi/stof would abort without exceptions, these just return false.
static bool parse_float(const string &text, float min, float max, float &out)
{
    if (text.empty()) return false;
    char *end = nullptr;
    errno = 0;
    float value = strtof(text.c_str(), &end);
    if (errno != 0 || end == text.c_str() || *end != '\0' || !std::isfinite(value) || value < min || value > max)
        return false;
    out = value;
    return true;
}

static bool parse_int(const string &text, int min, int max, int &out)
{
    if (text.empty()) return false;
    char *end = nullptr;
    errno = 0;
    long value = strtol(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0' || value < min || value > max)
        return false;
    out = static_cast<int>(value);
    return true;
}

// URL decoding
string data_decode(const string &data)
{
    string decoded_data;
    for (size_t i = 0; i < data.size(); i++) {
        if (data[i] == '%' && i + 2 < data.size() && isxdigit(data[i + 1]) && isxdigit(data[i + 2])) {
            // %XX
            int value;
            sscanf(data.substr(i + 1, 2).c_str(), "%x", &value);
            decoded_data += static_cast<char>(value);
            i += 2;
        } else if (data[i] == '+') {
            // '+' is a space
            decoded_data += ' ';
        } else {
            decoded_data += data[i];
        }
    }

    return decoded_data;
}

// Value of one field from a form body
string parse_url(const string &url_response, string data)
{
    data = data + "=";
    size_t position = url_response.find(data);
    if (position != string::npos)
    {
        const size_t start = position + data.length();
        if (const size_t end = url_response.find_first_of('&', start); end == string::npos)
        {
            data = url_response.substr(start);
        }
        else
        {
            data = url_response.substr(start, end-start);
        }
        return data;
    }
    else
    {
        return "";
    }
}

void config_web_page_buffer()
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 5,
        .format_if_mount_failed = true
    };

    // Fallback page, no % in it since it's used as a printf template
    static const char fallback_page[] =
        "<html><body><h3>HomeAutomaton: config page missing.</h3>"
        "<p>Flash the storage partition (idf.py flash) and restart.</p></body></html>";

    memset(config_html, 0, sizeof(config_html));
    strcpy(config_html, fallback_page);

    // Not fatal, only the page is missing then
    if (esp_err_t ret = esp_vfs_spiffs_register(&conf); ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Mounting SPIFFS failed (%s), config page unavailable", esp_err_to_name(ret));
        return;
    }

    struct stat st{};
    if (stat(CONFIG_PAGE_HTML_PATH, &st) != 0)
    {
        ESP_LOGE(TAG, "config_page.html not found in SPIFFS");
        return;
    }

    // Has to fit, with room for the '\0'
    if (st.st_size <= 0 || static_cast<size_t>(st.st_size) >= sizeof(config_html))
    {
        ESP_LOGE(TAG, "config_page.html is %ld bytes, the buffer holds at most %u",
                 static_cast<long>(st.st_size), static_cast<unsigned>(sizeof(config_html) - 1));
        return;
    }

    FILE *fp = fopen(CONFIG_PAGE_HTML_PATH, "r");
    if (!fp)
    {
        ESP_LOGE(TAG, "failed to open config_page.html");
        return;
    }

    const size_t bytes_read = fread(config_html, 1, st.st_size, fp);
    fclose(fp);
    config_html[bytes_read] = '\0';
    if (bytes_read != static_cast<size_t>(st.st_size))
        ESP_LOGW(TAG, "config_page.html: read %u of %ld bytes", static_cast<unsigned>(bytes_read), static_cast<long>(st.st_size));
    ESP_LOGI(TAG, "Config page loaded (%u of %u bytes used)",
             static_cast<unsigned>(bytes_read), static_cast<unsigned>(sizeof(config_html) - 1));
}

void fill_config_page()
{
    // Fill in the current state, so the page opens with the right values

    // Placeholders in order: window state %s, desired temp %d twice, auto mode %s
    const int len = snprintf(response_data, sizeof(response_data), config_html,
             window_state_name(window_state()),
             Internal_room_data.get_desired_temperature(),
             Internal_room_data.get_desired_temperature(),
             Internal_room_data.get_is_auto() ? "true" : "false");
    if (len >= static_cast<int>(sizeof(response_data)))
        ESP_LOGW(TAG, "Config page cut off: needs %d bytes, buffer is %u", len, static_cast<unsigned>(sizeof(response_data)));
}

// GET /
static esp_err_t root_get_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    fill_config_page();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response_data, HTTPD_RESP_USE_STRLEN);

    return ESP_OK;
}

static const httpd_uri_t root_get =
{
    .uri = "/",
    .method  = HTTP_GET,
    .handler = root_get_handler,
    .user_ctx  = nullptr,
};

// POST Wi-Fi credentials
static esp_err_t submit_wifi_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;


    //ESP_LOGI(TAG, "/ content length %d", req->content_len);

    char*  buf = (char*)malloc(req->content_len + 1);
    size_t off = 0;
    int ret;
    string ssid, pass;

    if (!buf)
    {
        ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", req->content_len + 1);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    while (off < req->content_len)
    {
        // Read the body
        ret = httpd_req_recv(req, buf + off, req->content_len - off);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_408(req);
            }
            free (buf);
            return ESP_FAIL;
        }
        off += ret;
        //ESP_LOGI(TAG, "/ Recv length %d", ret);
    }
    buf[off] = '\0';

    if (req->content_len < 128) {
        //ESP_LOGI(TAG, "/ data: %s", buf);
    }

    char*  req_hdr = nullptr;
    if (size_t hdr_len = httpd_req_get_hdr_value_len(req, "Custom"))
    {
        req_hdr = static_cast<char*>(malloc(hdr_len + 1));
        if (!req_hdr)
        {
            ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", hdr_len + 1);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        httpd_req_get_hdr_value_str(req, "Custom", req_hdr, hdr_len + 1);

        httpd_resp_set_hdr(req, "Custom", req_hdr);
    }

    ssid = parse_url(buf, "ssid");
    ssid = data_decode(ssid);
    //ESP_LOGI(TAG, "The SSID has been updated: %s", ssid.c_str());

    pass = parse_url(buf, "password");
    pass = data_decode(pass);
    //ESP_LOGI(TAG, "The password has been updated: ***");

    nvs_write_wifi_ssid(ssid.c_str());
    nvs_write_wifi_pass(pass.c_str());

    fill_config_page();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response_data, HTTPD_RESP_USE_STRLEN);
    free (req_hdr);
    free (buf);

    ssid = nvs_read_wifi_ssid();
    pass = nvs_read_wifi_pass();
    wifi_restart(ssid.c_str(), pass.c_str());

    return ESP_OK;
}

static esp_err_t submit_api_key_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    //ESP_LOGI(TAG, "/ content length %d", req->content_len);

    char*  buf = (char*)malloc(req->content_len + 1);
    size_t off = 0;
    int ret;

    if (!buf)
    {
        ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", req->content_len + 1);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    while (off < req->content_len)
    {
        // Read the body
        ret = httpd_req_recv(req, buf + off, req->content_len - off);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_408(req);
            }
            free (buf);
            return ESP_FAIL;
        }
        off += ret;
        //ESP_LOGI(TAG, "/ Recv length %d", ret);
    }
    buf[off] = '\0';

    if (req->content_len < 128) {
        //ESP_LOGI(TAG, "/ data: %s", buf);
    }

    char*  req_hdr = nullptr;
    if (size_t hdr_len = httpd_req_get_hdr_value_len(req, "Custom"))
    {
        req_hdr = static_cast<char*>(malloc(hdr_len + 1));
        if (!req_hdr)
        {
            ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", hdr_len + 1);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        httpd_req_get_hdr_value_str(req, "Custom", req_hdr, hdr_len + 1);

        httpd_resp_set_hdr(req, "Custom", req_hdr);
    }

    // New API key, the weather task picks it up
    if (!parse_url(buf, "apikey").empty())
    {
        string openweathermap_app_id = parse_url(buf, "apikey");
        openweathermap_app_id = data_decode(openweathermap_app_id);
        nvs_write_apikey(openweathermap_app_id.c_str());
        weather_request_refresh();
        //ESP_LOGI(TAG, "The Openweathermap API-key has been updated!");
    }

    fill_config_page();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response_data, HTTPD_RESP_USE_STRLEN);
    free (req_hdr);
    free (buf);

    return ESP_OK;
}

static esp_err_t submit_mode_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    //ESP_LOGI(TAG, "/ content length %d", req->content_len);

    char*  buf = (char*)malloc(req->content_len + 1);
    size_t off = 0;
    int ret;

    if (!buf)
    {
        ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", req->content_len + 1);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    while (off < req->content_len)
    {
        // Read the body
        ret = httpd_req_recv(req, buf + off, req->content_len - off);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_408(req);
            }
            free (buf);
            return ESP_FAIL;
        }
        off += ret;
        //ESP_LOGI(TAG, "/ Recv length %d", ret);
    }
    buf[off] = '\0';

    if (req->content_len < 128) {
        //ESP_LOGI(TAG, "/ data: %s", buf);
    }

    char*  req_hdr = nullptr;
    size_t hdr_len = httpd_req_get_hdr_value_len(req, "Custom");
    if (hdr_len)
    {
        req_hdr = (char*)malloc(hdr_len + 1);
        if (!req_hdr)
        {
            ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", hdr_len + 1);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        httpd_req_get_hdr_value_str(req, "Custom", req_hdr, hdr_len + 1);

        httpd_resp_set_hdr(req, "Custom", req_hdr);
    }

    // Temperature first, so automatic mode starts with the new value
    if (const string temp_text = data_decode(parse_url(buf, "temp")); !temp_text.empty())
    {
        int temp;
        if (parse_int(temp_text, 10, 30, temp))
            window_auto_set_desired_temperature(temp);
        else
            ESP_LOGW(TAG, "Rejected desired temperature: \"%s\"", temp_text.c_str());
    }
    // Mode
    if (const string mode = parse_url(buf, "choosemode"); mode == "auto")
        window_auto_set_mode(true);
    else if (mode == "manual")
        window_auto_set_mode(false);

    fill_config_page();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response_data, HTTPD_RESP_USE_STRLEN);
    free (req_hdr);
    free (buf);
    return ESP_OK;
}

// POST /Window, "cmd=open|close|stop|jog_open|jog_close", same as the MQTT commands.
// Replies with the window state.
static esp_err_t window_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    char buf[48] = {};
    if (req->content_len >= sizeof(buf))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request too long");
        return ESP_OK;
    }
    size_t off = 0;
    while (off < req->content_len)
    {
        const int ret = httpd_req_recv(req, buf + off, req->content_len - off);
        if (ret <= 0)
        {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) httpd_resp_send_408(req);
            return ESP_FAIL;
        }
        off += ret;
    }
    buf[off] = '\0';

    const string cmd = parse_url(buf, "cmd");
    if      (cmd == "open")      motor_command(MotorCommand::Open);
    else if (cmd == "close")     motor_command(MotorCommand::Close);
    else if (cmd == "stop")      motor_command(MotorCommand::Stop);
    else if (cmd == "jog_open")  motor_command(MotorCommand::JogOpen);
    else if (cmd == "jog_close") motor_command(MotorCommand::JogClose);
    else
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown command");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, window_state_name(window_state()), HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t submit_coordinates_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    //ESP_LOGI(TAG, "/ content length %d", req->content_len);

    char*  buf = (char*)malloc(req->content_len + 1);
    size_t off = 0;
    int ret;

    if (!buf)
    {
        ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", req->content_len + 1);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    while (off < req->content_len)
    {
        // Read the body
        ret = httpd_req_recv(req, buf + off, req->content_len - off);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                httpd_resp_send_408(req);
            }
            free (buf);
            return ESP_FAIL;
        }
        off += ret;
        //ESP_LOGI(TAG, "/ Recv length %d", ret);
    }
    buf[off] = '\0';

    if (req->content_len < 128) {
        //ESP_LOGI(TAG, "/ data: %s", buf);
    }

    char*  req_hdr = nullptr;
    if (size_t hdr_len = httpd_req_get_hdr_value_len(req, "Custom"))
    {
        req_hdr = (char*)malloc(hdr_len + 1);
        if (!req_hdr)
        {
            ESP_LOGE(TAG, "Failed to allocate memory of %d bytes!", hdr_len + 1);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        httpd_req_get_hdr_value_str(req, "Custom", req_hdr, hdr_len + 1);

        httpd_resp_set_hdr(req, "Custom", req_hdr);
    }

    // Coordinates
    const string lat_text = data_decode(parse_url(buf, "lat"));
    const string lon_text = data_decode(parse_url(buf, "lon"));
    float lat, lon;
    // Save both or neither
    if (!parse_float(lat_text, -90, 90, lat) || !parse_float(lon_text, -180, 180, lon))
    {
        ESP_LOGW(TAG, "Rejected coordinates: lat=\"%s\" lon=\"%s\"", lat_text.c_str(), lon_text.c_str());
    }
    else
    {
        Weather.set_lat(lat);
        nvs_write_latitude(lat);

        Weather.set_lon(lon);
        nvs_write_longitude(lon);
        weather_request_refresh();
    }


    fill_config_page();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, response_data, HTTPD_RESP_USE_STRLEN);
    free (req_hdr);
    free (buf);
    return ESP_OK;
}

/* =========================
   LIVE DATA AND WI-FI SCAN (JSON, polled by the config page)
   ========================= */

static float round1(float v) { return std::round(v * 10.0f) / 10.0f; }

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    cJSON_free(text);
    return ESP_OK;
}

/* GET /Status, live data for the page:
 * {"room":{"temp","hum","co2"},
 *  "weather":{"age","temp","hum","pressure","wind","ids":[],"alerts":[{"event","desc"}]},
 *  "window","auto","desired"}
 * age -1 = no weather yet, co2 0 = no reading yet */
static esp_err_t status_get_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    cJSON *root = cJSON_CreateObject();

    cJSON *room = cJSON_AddObjectToObject(root, "room");
    cJSON_AddNumberToObject(room, "temp", round1(Internal_room_data.get_internal_temperature()));
    cJSON_AddNumberToObject(room, "hum",  round1(Internal_room_data.get_internal_humidity()));
    cJSON_AddNumberToObject(room, "co2",  Internal_room_data.get_co2());

    cJSON *weather = cJSON_AddObjectToObject(root, "weather");
    cJSON_AddNumberToObject(weather, "age",      Weather.seconds_since_update());
    cJSON_AddNumberToObject(weather, "temp",     round1(Weather.get_temp()));
    cJSON_AddNumberToObject(weather, "hum",      Weather.get_humidity());
    cJSON_AddNumberToObject(weather, "pressure", Weather.get_pressure());
    cJSON_AddNumberToObject(weather, "wind",     round1(Weather.get_wind_speed()));   // m/s
    cJSON *ids = cJSON_AddArrayToObject(weather, "ids");
    for (int id : Weather.get_weather_id())
        cJSON_AddItemToArray(ids, cJSON_CreateNumber(id));
    const vector<string> events = Weather.get_alert_event();
    const vector<string> descs  = Weather.get_alert_description();
    cJSON *alerts = cJSON_AddArrayToObject(weather, "alerts");
    for (size_t i = 0; i < events.size(); i++)
    {
        cJSON *alert = cJSON_CreateObject();
        cJSON_AddStringToObject(alert, "event", events[i].c_str());
        cJSON_AddStringToObject(alert, "desc", i < descs.size() ? descs[i].c_str() : "");
        cJSON_AddItemToArray(alerts, alert);
    }

    cJSON_AddStringToObject(root, "window", window_state_name(window_state()));
    cJSON_AddBoolToObject(root, "auto", Internal_room_data.get_is_auto());
    cJSON_AddNumberToObject(root, "desired", Internal_room_data.get_desired_temperature());

    return send_json(req, root);
}

static constexpr httpd_uri_t status_get =
{
    .uri = "/Status",
    .method = HTTP_GET,
    .handler = status_get_handler,
    .user_ctx = nullptr,
};

/* GET /WifiScan, networks for the drop-down:
 * {"connected":"...","networks":[{"ssid","rssi","ok"}]}
 * Strongest first, no duplicates or hidden ones. ok = WPA2/WPA3 personal, which we can join.
 * Takes 2-3 s. Returns 503 while Wi-Fi is busy connecting. */
static esp_err_t wifi_scan_get_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    wifi_scan_config_t scan_cfg = {};
    const esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_send(req, "Wi-Fi busy, try again", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    uint16_t count = 20;   // keep at most 20
    vector<wifi_ap_record_t> records(count);
    if (esp_wifi_scan_get_ap_records(&count, records.data()) != ESP_OK) count = 0;
    records.resize(count);
    std::sort(records.begin(), records.end(),
              [](const wifi_ap_record_t &a, const wifi_ap_record_t &b) { return a.rssi > b.rssi; });

    cJSON *root = cJSON_CreateObject();
    wifi_ap_record_t current = {};
    const bool connected = esp_wifi_sta_get_ap_info(&current) == ESP_OK;
    cJSON_AddStringToObject(root, "connected", connected ? reinterpret_cast<const char *>(current.ssid) : "");

    cJSON *list = cJSON_AddArrayToObject(root, "networks");
    vector<string> seen;
    for (const wifi_ap_record_t &ap : records)
    {
        const string ssid(reinterpret_cast<const char *>(ap.ssid));
        if (ssid.empty() || std::find(seen.begin(), seen.end(), ssid) != seen.end()) continue;
        seen.push_back(ssid);
        const bool ok = ap.authmode == WIFI_AUTH_WPA2_PSK || ap.authmode == WIFI_AUTH_WPA_WPA2_PSK ||
                        ap.authmode == WIFI_AUTH_WPA3_PSK || ap.authmode == WIFI_AUTH_WPA2_WPA3_PSK;
        cJSON *net = cJSON_CreateObject();
        cJSON_AddStringToObject(net, "ssid", ssid.c_str());
        cJSON_AddNumberToObject(net, "rssi", ap.rssi);
        cJSON_AddBoolToObject(net, "ok", ok);
        cJSON_AddItemToArray(list, net);
    }
    ESP_LOGI(TAG, "Wi-Fi scan: %u networks", static_cast<unsigned>(seen.size()));
    return send_json(req, root);
}

static constexpr httpd_uri_t wifi_scan_get =
{
    .uri = "/WifiScan",
    .method = HTTP_GET,
    .handler = wifi_scan_get_handler,
    .user_ctx = nullptr,
};

/* GET /AdwaitaSans.woff2, the page font (Fedora's UI font, cut down to ~31 KB).
 * Sent from SPIFFS in 4 KB chunks, the browser caches it for a year. */
static esp_err_t font_get_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    FILE *fp = fopen("/spiffs/AdwaitaSans.woff2", "rb");
    if (!fp)
    {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Font not found");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "font/woff2");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=31536000, immutable");

    static char chunk[4096];   // static, one request at a time anyway
    size_t n;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && (n = fread(chunk, 1, sizeof(chunk), fp)) > 0)
        err = httpd_resp_send_chunk(req, chunk, n);
    fclose(fp);
    if (err != ESP_OK) return ESP_FAIL;          // client went away
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static constexpr httpd_uri_t font_get =
{
    .uri = "/AdwaitaSans.woff2",
    .method = HTTP_GET,
    .handler = font_get_handler,
    .user_ctx = nullptr,
};

static constexpr httpd_uri_t submit_wifi_post =
{
    .uri = "/SubmitWiFi",
    .method = HTTP_POST,
    .handler  = submit_wifi_post_handler,
    .user_ctx  = nullptr,
};

static constexpr httpd_uri_t submit_api_key_post =
{
    .uri = "/SubmitAPI",
    .method = HTTP_POST,
    .handler  = submit_api_key_post_handler,
    .user_ctx  = nullptr,
};

static constexpr httpd_uri_t submit_mode_post =
{
    .uri = "/SubmitMode",
    .method = HTTP_POST,
    .handler  = submit_mode_post_handler,
    .user_ctx  = nullptr,
};

static constexpr httpd_uri_t window_post =
{
    .uri = "/Window",
    .method = HTTP_POST,
    .handler  = window_post_handler,
    .user_ctx  = nullptr,
};

static constexpr httpd_uri_t submit_coordinates_post =
{
    .uri = "/SubmitCoordinates",
    .method = HTTP_POST,
    .handler  = submit_coordinates_post_handler,
    .user_ctx  = nullptr,
};


/* =========================
   HTTP -> HTTPS REDIRECT (port 80)
   ========================= */
// http:// -> https://
static esp_err_t redirect_to_https_handler(httpd_req_t *req)
{
    char host[64] = "192.168.4.1";   // if there's no Host header
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    // drop ":80"
    if (char *colon = strchr(host, ':')) *colon = '\0';

    const string location = string("https://") + host + req->uri;
    httpd_resp_set_status(req, "301 Moved Permanently");
    httpd_resp_set_hdr(req, "Location", location.c_str());
    httpd_resp_send(req, nullptr, 0);
    return ESP_OK;
}

static httpd_handle_t redirect_server = nullptr;

static void start_redirect_server()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();   // the HTTPS server uses control port 32769
    config.max_open_sockets = 1;                      // only sends redirects
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;

    static const httpd_uri_t redirect_get = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = redirect_to_https_handler,
        .user_ctx = nullptr,
    };

    if (httpd_start(&redirect_server, &config) == ESP_OK)
        httpd_register_uri_handler(redirect_server, &redirect_get);
    else
        ESP_LOGE(TAG, "Failed to start the HTTP->HTTPS redirect server");
}


/* =========================
   HTTPS SERVER (port 443)
   ========================= */
httpd_handle_t start_webserver()
{
    httpd_handle_t https_server = nullptr;
    // HTTPD_SSL_CONFIG_DEFAULT() skips use_secure_element, which is an error in C++.
    // It gets zeroed (false) anyway, so just silence the warning here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    config.httpd.lru_purge_enable = true;
    config.httpd.max_uri_handlers = 12;   // 9 in use, the default is 8

    // Length includes the '\0', mbedTLS wants that for PEM
    config.servercert = servercert_start;
    config.servercert_len = servercert_end - servercert_start;
    config.prvtkey_pem = prvtkey_start;
    config.prvtkey_len = prvtkey_end - prvtkey_start;

    if (httpd_ssl_start(&https_server, &config) != ESP_OK)
    {
        ESP_LOGE(TAG, "Error starting the HTTPS server!");
        return nullptr;
    }

    httpd_register_uri_handler(https_server, &root_get);
    httpd_register_uri_handler(https_server, &submit_wifi_post);
    httpd_register_uri_handler(https_server, &submit_api_key_post);
    httpd_register_uri_handler(https_server, &submit_mode_post);
    httpd_register_uri_handler(https_server, &submit_coordinates_post);
    httpd_register_uri_handler(https_server, &window_post);
    httpd_register_uri_handler(https_server, &status_get);
    httpd_register_uri_handler(https_server, &wifi_scan_get);
    httpd_register_uri_handler(https_server, &font_get);

    if (redirect_server == nullptr)
        start_redirect_server();

    ESP_LOGI(TAG, "Config page: https://<device IP>/ (login required), http:// redirects to it");
    return https_server;
}

static esp_err_t stop_webserver(httpd_handle_t server)
{
    return httpd_ssl_stop(server);
}

void disconnect_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    auto* server = (httpd_handle_t*) arg;
    if (*server)
    {
        if (stop_webserver(*server) == ESP_OK)
        {
            *server = nullptr;
        }
        else
        {
            ESP_LOGE(TAG, "Failed to stop https server");
        }
    }
}

void connect_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    auto* server = (httpd_handle_t*) arg;
    if (*server == nullptr)
    {
        *server = start_webserver();
    }
}
