
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "driver/gpio.h"
#include "esp_log.h"

#include "WiFi_STA.h"
#include "room_data.h"
#include "weather_data.h"
#include "HTTP_server.h"
#include "esp_https_server.h"
#include "credentials.h"
#include "store_data.h"
#include <i2cdev.h>
#include "scd41_sensor.h"
#include "motor_control.h"
#include "window_auto.h"

extern "C"
{
    void app_main(void);
    TaskHandle_t http_request_task_handle = NULL;
};

char def_ssid[33] = WIFI_SSID_DEFAULT;
char def_pass[64] = WIFI_PWD_DEFAULT;

Room_data Internal_room_data;
Weather_data Weather;

// NVS setup
void init_flash_settings()
{
    // Erase and retry if the partition is full or from a newer format
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    // Values are already in degrees, the x100 storage scaling is handled in store_data.cpp
    Internal_room_data.set_desired_temperature(nvs_read_desired_temp());
    Internal_room_data.set_is_auto(nvs_read_operation_mode());
    Weather.set_lat(nvs_read_latitude());
    Weather.set_lon(nvs_read_longitude());
}

// Wi-Fi
void init_wifi_settings()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    const std::string ssid = nvs_read_wifi_ssid();
    const std::string pass = nvs_read_wifi_pass();
    wifi_init(ssid.c_str(), pass.c_str());   // copied by wifi_init
}


void app_main(void)
{
    // Relays off before anything slow happens
    motor_control_init();
    // Physical switch and window commands
    xTaskCreate(motor_control_task, "motor_control_task", 4096, nullptr, 5, nullptr);

    // Settings
    init_flash_settings();
    vTaskDelay(100 / portTICK_PERIOD_MS);
    // Config page from SPIFFS
    config_web_page_buffer();
    vTaskDelay(100 / portTICK_PERIOD_MS);
    // Wi-Fi
    init_wifi_settings();
    vTaskDelay(100 / portTICK_PERIOD_MS);
    // SCD41
    ESP_ERROR_CHECK(i2cdev_init());
    xTaskCreatePinnedToCore(scd41_task, "scd41_task", 4096, nullptr, 5, nullptr, APP_CPU_NUM);

    // Automatic mode, started after NVS so it picks up the saved mode and temperature
    xTaskCreate(window_auto_task, "window_auto_task", 4096, nullptr, 4, nullptr);

}
