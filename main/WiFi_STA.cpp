/* Wi-Fi: normally just a station on the home network.
 * After MAX_RETRY failed attempts a setup AP comes up, so the config page is still
 * reachable at https://192.168.4.1. While the AP runs, the home Wi-Fi is retried every
 * AP_RECONNECT_INTERVAL_MS (not while someone is connected to the AP, since the scan
 * disturbs them). Once home Wi-Fi is back the AP goes off.
 */
#include <cstring>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "HTTP_request_handler.h"

#include "MQTT.h"
#include "HTTP_server.h"
#include "WiFi_STA.h"
#include "credentials.h"

#define MAX_RETRY                 10
#define AP_RECONNECT_INTERVAL_MS  60000   // retry home Wi-Fi this often while the AP is up

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

// Setup AP name and password: HOME_AUTOMATON_SSID / HOME_AUTOMATON_PASS in credentials.h
#define SETUP_AP_SSID HOME_AUTOMATON_SSID
#define SETUP_AP_PASS HOME_AUTOMATON_PASS
// WPA2 wants 8..63 characters
static_assert(sizeof(SETUP_AP_PASS) - 1 >= 8 && sizeof(SETUP_AP_PASS) - 1 <= 63,
              "HOME_AUTOMATON_PASS in credentials.h must be 8..63 characters (WPA2)");
static_assert(sizeof(SETUP_AP_SSID) - 1 >= 1 && sizeof(SETUP_AP_SSID) - 1 <= 32,
              "HOME_AUTOMATON_SSID in credentials.h must be 1..32 characters");

extern TaskHandle_t http_request_task_handle;

static EventGroupHandle_t wifi_event_group;
static TimerHandle_t reconnect_timer;
static const char *TAG = "WIFI";

static int retry_count = 0;

static bool ap_mode = false;


/* =========================
   HELPERS
   ========================= */

// Bounded copies: ssid is 32 bytes, password 64.
static void make_sta_config(wifi_config_t *cfg, const char *ssid, const char *pass)
{
    memset(cfg, 0, sizeof(*cfg));
    strncpy((char*)cfg->sta.ssid, ssid, sizeof(cfg->sta.ssid));
    strncpy((char*)cfg->sta.password, pass, sizeof(cfg->sta.password));

    cfg->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg->sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg->sta.threshold.rssi = -100;

    cfg->sta.pmf_cfg.capable = true;
    cfg->sta.pmf_cfg.required = false;
}

// Timer callback while the setup AP is up
static void reconnect_timer_cb(TimerHandle_t timer)
{
    if (!ap_mode) return;

    // Someone is on the setup AP, leave them alone
    wifi_sta_list_t clients = {};
    if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0)
    {
        ESP_LOGI(TAG, "Setup AP in use (%d client(s)), skipping home Wi-Fi retry", clients.num);
        return;
    }

    ESP_LOGI(TAG, "Setup AP active, retrying home Wi-Fi...");
    esp_wifi_connect();
}


/* =========================
   START AP MODE
   ========================= */
static void start_ap_mode()
{
    if (ap_mode) return;

    ESP_LOGW(TAG, "Switching to AP mode...");

    wifi_config_t ap_cfg = {};
    strncpy((char*)ap_cfg.ap.ssid, SETUP_AP_SSID, sizeof(ap_cfg.ap.ssid));
    strncpy((char*)ap_cfg.ap.password, SETUP_AP_PASS, sizeof(ap_cfg.ap.password));
    ap_cfg.ap.ssid_len = strlen(SETUP_AP_SSID);

    ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.channel = 1;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    ap_mode = true;
    xTimerStart(reconnect_timer, 0);

    ESP_LOGI(TAG, "AP active: connect to \"%s\", then open https://192.168.4.1", SETUP_AP_SSID);
}


/* =========================
   STOP AP MODE
   ========================= */
static void stop_ap_mode()
{
    if (!ap_mode) return;

    ESP_LOGW(TAG, "Stopping AP mode (STA recovered)");

    xTimerStop(reconnect_timer, 0);
    // STA-only mode turns the AP off, the connection and web server stay
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ap_mode = false;
}


/* =========================
   WIFI EVENT HANDLER
   ========================= */
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }

    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        auto *event = static_cast<wifi_event_sta_disconnected_t *>(event_data);

        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);

        // Don't delete the weather task here, it waits for Wi-Fi itself.
        // Killing it mid-TLS used to leak memory.

        if (ap_mode)
        {
            // Retry from the AP failed, the timer tries again later
            ESP_LOGI(TAG, "Home Wi-Fi still unavailable (reason %d)", event->reason);
        }
        else if (retry_count < MAX_RETRY)
        {
            retry_count++;
            ESP_LOGW(TAG, "WiFi disconnected (reason %d). Retry %d/%d", event->reason, retry_count, MAX_RETRY);
            esp_wifi_connect();
        }
        else
        {
            ESP_LOGE(TAG, "STA failed after %d tries -> AP fallback", MAX_RETRY);
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
            retry_count = 0;

            start_ap_mode();
        }
    }

    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        auto *event = static_cast<ip_event_got_ip_t *>(event_data);

        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Netmask: " IPSTR, IP2STR(&event->ip_info.netmask));
        ESP_LOGI(TAG, "Gateway: " IPSTR, IP2STR(&event->ip_info.gw));

        retry_count = 0;

        xEventGroupClearBits(wifi_event_group, WIFI_FAIL_BIT);
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);

        ESP_LOGI(TAG, "STA connected -> IP received");

        // Home Wi-Fi is back, AP off
        stop_ap_mode();
        // Weather task, created once
        if (http_request_task_handle == NULL)
            xTaskCreate(&https_request_task, "https_request_task", 8192, nullptr, 5, &http_request_task_handle);
        mqtt_app_start();
    }
}


/* =========================
   WAIT FOR CONNECTION
   ========================= */
bool wifi_wait_connected(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, timeout);
    return (bits & WIFI_CONNECTED_BIT) != 0;
}


/* =========================
   WIFI INIT
   ========================= */
void wifi_init(const char* ssid, const char* pass)
{
    wifi_event_group = xEventGroupCreate();
    reconnect_timer = xTimerCreate("wifi_reconnect", pdMS_TO_TICKS(AP_RECONNECT_INTERVAL_MS),
                                   pdTRUE, nullptr, reconnect_timer_cb);

    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    // Credentials live in our own NVS keys, so the driver keeps its config in RAM only.
    // Otherwise an old config saved by the driver could come back after a reboot.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));

    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t sta_cfg;
    make_sta_config(&sta_cfg, ssid, pass);

    // Station only, the AP starts when home Wi-Fi can't be reached
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (server == NULL)
    {
        server = start_webserver();
        ESP_LOGI(TAG, "Webserver started");
    }

    ESP_LOGI(TAG, "WiFi init done (STA, AP fallback ready)");
}


/* =========================
   WIFI RESTART
   ========================= */
// New credentials from the config page
void wifi_restart(const char* ssid, const char* pass)
{
    ESP_LOGW(TAG, "Restarting WiFi");

    mqtt_app_stop();

    // Leave AP mode, so the fallback works again if the new credentials are wrong
    xTimerStop(reconnect_timer, 0);
    ap_mode = false;

    esp_wifi_stop();

    wifi_config_t sta_cfg;
    make_sta_config(&sta_cfg, ssid, pass);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    retry_count = 0;
    ESP_ERROR_CHECK(esp_wifi_start());   // connects on STA_START
}
