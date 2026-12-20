/* Fetches the weather from OpenWeatherMap over HTTPS (mbedTLS).
 * Based on the ESP-IDF https_mbedtls example:
 * https://github.com/espressif/esp-idf/blob/master/examples/protocols/https_mbedtls/main/https_mbedtls_example_main.c
 * License: Apache-2.0, 2015-2021 Espressif Systems (Shanghai) CO LTD
 */


#include <cstdlib>
#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "mbedtls/platform.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/error.h"
#include "esp_crt_bundle.h"
#include "JSON_parser.h"
#include "store_data.h"
#include "weather_data.h"
#include "WiFi_STA.h"

using namespace std;

#define WEB_SERVER "api.openweathermap.org"
#define WEB_PORT "443"

#define WEATHER_UPDATE_INTERVAL_S (15 * 60)   // 96 requests a day
#define WEATHER_RETRY_INTERVAL_S  60          // after a failed request

extern Weather_data Weather;
static auto TAG = "HTTPS_REQUEST";

string GET_REQUEST(const float latitude, const float longitude, const string &openweathermap_app_id){
    // GET .../data/2.5/onecall?lat=..&lon=..&units=metric&exclude=minutely,hourly,daily&appid=..
    const string WEB_URL = "/data/3.0/onecall?lat=" +
                     to_string(latitude) +
                     "&lon=" +
                     to_string(longitude) +
                     "&units=metric&exclude=minutely,hourly,daily&appid=" +
                     openweathermap_app_id;

    string REQUEST = "GET " + WEB_URL + " HTTP/1.0\r\n" +
    "Host: " + WEB_SERVER + "\r\n"
    "User-Agent: esp-idf/1.0 esp32\r\n" +
    "Accept: application/json\r\n" +
    "Content-Type: application/json\r\n" +
    "\r\n";;
    return REQUEST;
}

[[noreturn]] void https_request_task(void *pvParameters)
{
    char buf[512];
    u_int32_t flags;
    int ret,len;
    size_t written_bytes;
    string api_response;
    // Up here because "goto exit" can't jump over initializations
    bool got_response = false;
    bool settings_changed = true;   // rebuild the request on the first run and after a refresh
    string REQUEST;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt cacert;
    mbedtls_ssl_config conf;
    mbedtls_net_context server_fd;
    mbedtls_ssl_init(&ssl);
    mbedtls_x509_crt_init(&cacert);

    mbedtls_ssl_config_init(&conf);

    //ESP_LOGI(TAG, "Attaching the certificate bundle...");
    ret = esp_crt_bundle_attach(&conf);

    if (ret < 0)
    {
        ESP_LOGE(TAG, "esp_crt_bundle_attach returned -0x%x\n\n", -ret);
        abort();
    }

    //ESP_LOGI(TAG, "Setting hostname for TLS session...");

    if ((ret = mbedtls_ssl_set_hostname(&ssl, WEB_SERVER)) != 0)
    {
        ESP_LOGE(TAG, "mbedtls_ssl_set_hostname returned -0x%x", -ret);
        abort();
    }

    //ESP_LOGI(TAG, "Setting up the SSL/TLS structure...");

    if ((ret = mbedtls_ssl_config_defaults(&conf,
                                          MBEDTLS_SSL_IS_CLIENT,
                                          MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT)) != 0)
    {
        ESP_LOGE(TAG, "mbedtls_ssl_config_defaults returned %d", ret);
        goto exit;
    }

    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, &cacert, nullptr);

    if ((ret = mbedtls_ssl_setup(&ssl, &conf)) != 0)
    {
        ESP_LOGE(TAG, "mbedtls_ssl_setup returned -0x%x\n\n", -ret);
        goto exit;
    }

    while(true)
    {
        // Wait for Wi-Fi
        wifi_wait_connected(portMAX_DELAY);
        got_response = false;

        // Only rebuild when the location or API key changed
        if (settings_changed)
        {
            REQUEST = GET_REQUEST(Weather.get_lat(), Weather.get_lon(), nvs_read_apikey());
            settings_changed = false;
        }

        // Connect and do the TLS handshake
        mbedtls_net_init(&server_fd);
        ESP_LOGI(TAG, "Connecting to %s:%s...", WEB_SERVER, WEB_PORT);
        if ((ret = mbedtls_net_connect(&server_fd, WEB_SERVER, WEB_PORT, MBEDTLS_NET_PROTO_TCP)) != 0)
        {
            ESP_LOGE(TAG, "mbedtls_net_connect returned -%x", -ret);
            goto exit;
        }

        ESP_LOGI(TAG, "Connected.");
        mbedtls_ssl_set_bio(&ssl, &server_fd, mbedtls_net_send, mbedtls_net_recv, nullptr);
        ESP_LOGI(TAG, "Performing the SSL/TLS handshake...");
        while ((ret = mbedtls_ssl_handshake(&ssl)) != 0)
        {
            if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
            {
                ESP_LOGE(TAG, "mbedtls_ssl_handshake returned -0x%x", -ret);
                goto exit;
            }
        }

        ESP_LOGI(TAG, "Verifying peer X.509 certificate...");

        if ((flags = mbedtls_ssl_get_verify_result(&ssl)) != 0)
        {
            ESP_LOGW(TAG, "Failed to verify peer certificate!");
            bzero(buf, sizeof(buf));
            mbedtls_x509_crt_verify_info(buf, sizeof(buf), "  ! ", flags);
            ESP_LOGW(TAG, "verification info: %s", buf);
            goto exit;
        }

        ESP_LOGI(TAG, "Cipher suite is %s", mbedtls_ssl_get_ciphersuite(&ssl));

        ESP_LOGI(TAG, "Writing HTTP request...");

        written_bytes = 0;
        do {
            ret = mbedtls_ssl_write(&ssl,
                                    reinterpret_cast<const unsigned char*>(REQUEST.c_str()) + written_bytes,
                                    strlen(REQUEST.c_str()) - written_bytes);
            if (ret >= 0)
            {
                ESP_LOGI(TAG, "%d bytes written", ret);
                written_bytes += ret;
            }
            else if (ret != MBEDTLS_ERR_SSL_WANT_WRITE && ret != MBEDTLS_ERR_SSL_WANT_READ)
            {
                ESP_LOGE(TAG, "mbedtls_ssl_write returned -0x%x", -ret);
                goto exit;
            }
        } while(written_bytes < strlen(REQUEST.c_str()));

        ESP_LOGI(TAG, "Reading HTTP response...");

        do {
            len = sizeof(buf) - 1;
            bzero(buf, sizeof(buf));
            ret = mbedtls_ssl_read(&ssl, reinterpret_cast<unsigned char*>(buf), len);

            if(ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
                continue;

            if(ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                ret = 0;
                break;
            }

            if(ret < 0)
            {
                ESP_LOGE(TAG, "mbedtls_ssl_read returned -0x%x", -ret);
                break;
            }

            if(ret == 0)
            {
                ESP_LOGI(TAG, "connection closed");
                break;
            }

            len = ret;
            ESP_LOGD(TAG, "%d bytes read", len);
            for(int i = 0; i < len; i++) {
                if(!api_response.empty())
                    api_response += buf[i];
                else
                    api_response = buf[i];
            }

        } while(true);
        //ESP_LOGI(TAG, "%s\n", api_response.c_str());
        mbedtls_ssl_close_notify(&ssl);
        got_response = !api_response.empty();
        if (got_response)
            parse_weather_json(api_response);
        api_response = "";

    exit:
        mbedtls_ssl_session_reset(&ssl);
        mbedtls_net_free(&server_fd);

        if (ret != 0)
        {
            mbedtls_strerror(ret, buf, 100);
            ESP_LOGE(TAG, "Last error was: -0x%x - %s", -ret, buf);
        }

        // Short retry only if nothing came back, so we don't burn the API quota.
        // weather_request_refresh() cuts the wait short.
        settings_changed = ulTaskNotifyTake(pdTRUE,
            (got_response ? WEATHER_UPDATE_INTERVAL_S : WEATHER_RETRY_INTERVAL_S) * configTICK_RATE_HZ) > 0;
    }
}

extern TaskHandle_t http_request_task_handle;

void weather_request_refresh()
{
    // No task before the first Wi-Fi connection. It reads the settings when it starts anyway.
    if (http_request_task_handle != NULL)
        xTaskNotifyGive(http_request_task_handle);
}

