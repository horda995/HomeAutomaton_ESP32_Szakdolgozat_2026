#include <cstdio>
#include <cstdint>
#include "cJSON.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include <string>
#include <vector>
#include <cmath>
#include "room_data.h"
#include "weather_data.h"
#include "credentials.h"
#include "store_data.h"
#include "esp_crt_bundle.h"
#include "motor_control.h"
#include "window_auto.h"


static const char *TAG = "MQTT_HANDLER";
static const char *topic_address = MQTT_TOPIC_ADDRESS;
static const char *topic = MQTT_TOPIC;
static const char *address_uri = MQTT_ADDRESS_URI;
extern const uint8_t ca_crt_start[]
    asm("_binary_ca_crt_start");

uint32_t MQTT_CONNECTED = 0;

std::string JSON_data = " ";
extern Room_data Internal_room_data;
extern Weather_data Weather;

esp_mqtt_client_handle_t client = NULL;
static TaskHandle_t publisher_task_handle = NULL;

/* =========================
   JSON PARSER
   ========================= */

// MQTT over TLS (certs/ca.crt) with username and password, see mqtt_app_start().

// Payloads aren't null-terminated, hence the length.
void mqtt_json_parser(const char* json_data, int json_len)
{
    cJSON *data = cJSON_ParseWithLength(json_data, json_len);
    if (data == NULL)
    {
        ESP_LOGW(TAG, "Received MQTT data is not valid JSON");
        return;
    }

    cJSON *phone_data = cJSON_GetObjectItemCaseSensitive(data, topic);
    if (phone_data == NULL)
    {
        cJSON_Delete(data);
        return;
    }

    /* {"phoneData": {...}}, every field optional:
     *   "command": "open" | "close"          full stroke
     *              "jog_open" | "jog_close"  hold-to-move, repeated by the app while held
     *              "stop"
     *              All of these switch automatic mode off.
     *              "status"                  no action, the app just wants fresh data
     *   "isAuto": 0 | 1
     *   "desiredTemperature" (or "desiredTemp"): 10..30
     *   "windowDeg": ignored, left over from the servo version
     */
    cJSON *command = cJSON_GetObjectItemCaseSensitive(phone_data, "command");
    if (cJSON_IsString(command) && command->valuestring != nullptr)
    {
        const std::string cmd = command->valuestring;
        if      (cmd == "open")      motor_command(MotorCommand::Open);
        else if (cmd == "close")     motor_command(MotorCommand::Close);
        else if (cmd == "stop")      motor_command(MotorCommand::Stop);
        else if (cmd == "jog_open")  motor_command(MotorCommand::JogOpen);
        else if (cmd == "jog_close") motor_command(MotorCommand::JogClose);
        else if (cmd == "status")    ESP_LOGI(TAG, "Status requested by the app");
        else ESP_LOGW(TAG, "Unknown command: %s", cmd.c_str());
    }

    // Accept both names, older app versions sent "desiredTemp"
    cJSON *desired_temperature = cJSON_GetObjectItemCaseSensitive(phone_data, "desiredTemp");
    if (desired_temperature == nullptr)
        desired_temperature = cJSON_GetObjectItemCaseSensitive(phone_data, "desiredTemperature");
    if (cJSON_IsNumber(desired_temperature) && desired_temperature->valueint >= 10 && desired_temperature->valueint <= 30)
        window_auto_set_desired_temperature(desired_temperature->valueint);

    cJSON *is_auto = cJSON_GetObjectItemCaseSensitive(phone_data, "isAuto");
    if (cJSON_IsNumber(is_auto))
        window_auto_set_mode(is_auto->valueint == 1);

    cJSON_Delete(data);
}

/* =========================
   MQTT PUBLISH
   ========================= */
// Otherwise 21.3f goes out as 21.299999237060547
static double round2(double value)
{
    return std::round(value * 100.0) / 100.0;
}

static void add_string_array(cJSON *parent, const char *name, const std::vector<std::string> &items)
{
    cJSON *array = cJSON_AddArrayToObject(parent, name);
    for (const std::string &item : items)
        cJSON_AddItemToArray(array, cJSON_CreateString(item.c_str()));   // cJSON does the escaping
}

/* Room + weather message for the phone. Built with cJSON so quotes and newlines in alert
 * texts can't break the JSON.
 *   {"internal_data":{"internal_temperature","internal_humidity","co2",
 *                     "is_auto" (0/1),"desired_temperature","window_state"},
 *    "weather_data":{"weather_temperature","weather_humidity","weather_wind_speed","weather_wind_deg",
 *                    "weather_id":[...],"weather_alert_event":[...],"weather_alert_description":[...]}}
 */
void MQTT_publish()
{
    if (client == NULL || !MQTT_CONNECTED) return;

    // Copy the lists once, each getter locks and copies
    const std::vector<int> weather_ids = Weather.get_weather_id();
    const std::vector<std::string> alert_events = Weather.get_alert_event();
    const std::vector<std::string> alert_descriptions = Weather.get_alert_description();

    cJSON *root = cJSON_CreateObject();

    cJSON *internal_data = cJSON_AddObjectToObject(root, "internal_data");
    cJSON_AddNumberToObject(internal_data, "internal_temperature", round2(Internal_room_data.get_internal_temperature()));
    cJSON_AddNumberToObject(internal_data, "internal_humidity", round2(Internal_room_data.get_internal_humidity()));
    cJSON_AddNumberToObject(internal_data, "co2", Internal_room_data.get_co2());
    // Mode and window state
    cJSON_AddNumberToObject(internal_data, "is_auto", Internal_room_data.get_is_auto() ? 1 : 0);
    cJSON_AddNumberToObject(internal_data, "desired_temperature", Internal_room_data.get_desired_temperature());
    cJSON_AddStringToObject(internal_data, "window_state", window_state_name(window_state()));

    cJSON *weather_data = cJSON_AddObjectToObject(root, "weather_data");
    cJSON_AddNumberToObject(weather_data, "weather_temperature", round2(Weather.get_temp()));
    cJSON_AddNumberToObject(weather_data, "weather_humidity", Weather.get_humidity());
    cJSON_AddNumberToObject(weather_data, "weather_wind_speed", round2(Weather.get_wind_speed()));
    cJSON_AddNumberToObject(weather_data, "weather_wind_deg", Weather.get_wind_deg());

    cJSON *ids = cJSON_AddArrayToObject(weather_data, "weather_id");
    for (int id : weather_ids)
        cJSON_AddItemToArray(ids, cJSON_CreateNumber(id));
    add_string_array(weather_data, "weather_alert_event", alert_events);
    add_string_array(weather_data, "weather_alert_description", alert_descriptions);

    char *message = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (message == nullptr)
    {
        ESP_LOGE(TAG, "Out of memory while building the MQTT message");
        return;
    }

    esp_mqtt_client_publish(client, "/topic/MCU_data", message, 0, 0, 0);
    cJSON_free(message);
}

/* =========================
   PUBLISH TASK
   ========================= */
#define PUBLISH_PERIOD_MS 1000

// Periodic publish, MQTT_publish_now() wakes it early
void Publisher_Task(void *params)
{
    while (true)
    {
        MQTT_publish();
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PUBLISH_PERIOD_MS)) > 0)
            vTaskDelay(pdMS_TO_TICKS(50));   // let simultaneous changes land first
    }
}

void MQTT_publish_now()
{
    const TaskHandle_t task = publisher_task_handle;
    if (task != NULL) xTaskNotifyGive(task);
}

/* =========================
   MQTT EVENTS
   ========================= */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    auto event = static_cast<esp_mqtt_event_handle_t>(event_data);

    switch (static_cast<esp_mqtt_event_id_t>(event_id))
    {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
            MQTT_CONNECTED = 1;

            esp_mqtt_client_subscribe(client, topic_address, 0);

            if (publisher_task_handle == NULL)
            {
                xTaskCreate(Publisher_Task,
                            "Publisher_Task",
                            5120,
                            NULL,
                            5,
                            &publisher_task_handle);
            }
            break;

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "MQTT_EVENT_DISCONNECTED");
            MQTT_CONNECTED = 0;
            // Keep the publisher task, it just doesn't send while offline. Deleting it here
            // could kill it mid-publish while it holds the data lock.
            break;

        case MQTT_EVENT_DATA:
            ESP_LOGI(TAG, "MQTT_EVENT_DATA");

            printf("TOPIC=%.*s\r\n", event->topic_len, event->topic);
            printf("DATA=%.*s\r\n", event->data_len, event->data);

            // Phone commands are small, so ignore anything that arrives in chunks
            if (event->current_data_offset != 0 || event->data_len != event->total_data_len)
            {
                ESP_LOGW(TAG, "Ignoring fragmented MQTT message (%d bytes)", event->total_data_len);
                break;
            }
            mqtt_json_parser(event->data, event->data_len);
            MQTT_publish();   // answer right away
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT_EVENT_ERROR");

            if (event->error_handle != NULL) {
                ESP_LOGE(TAG, "Error type: %d",
                        event->error_handle->error_type);

                ESP_LOGE(TAG, "ESP-TLS error: 0x%x",
                        event->error_handle->esp_tls_last_esp_err);

                ESP_LOGE(TAG, "TLS stack error: 0x%x",
                        event->error_handle->esp_tls_stack_err);

                ESP_LOGE(TAG, "Socket errno: %d",
                        event->error_handle->esp_transport_sock_errno);
            }
            break;

        default:
            break;
    }
}

/* =========================
   START / STOP
   ========================= */
void mqtt_app_start()
{
    if (client != NULL)
    {
        ESP_LOGW(TAG, "MQTT already running");
        return;
    }

    ESP_LOGI(TAG, "Starting MQTT");

    esp_mqtt_client_config_t mqttConfig = {};
    mqttConfig.broker.address.uri = address_uri;
    mqttConfig.broker.verification.certificate = reinterpret_cast<const char*>(ca_crt_start);

    mqttConfig.credentials.username = MQTT_USERNAME;
    mqttConfig.credentials.authentication.password = MQTT_PASSWORD;

    mqttConfig.network.timeout_ms = 10000;
    mqttConfig.session.keepalive = 60;

    client = esp_mqtt_client_init(&mqttConfig);

    if (client == NULL)
    {
        ESP_LOGE(TAG, "Failed to initialize MQTT client");
        return;
    }

    esp_mqtt_client_register_event(client,
                                   static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),
                                   mqtt_event_handler,
                                   NULL);

    esp_mqtt_client_start(client);
}

void mqtt_app_stop()
{
    if (client != NULL)
    {
        ESP_LOGW(TAG, "Stopping MQTT");

        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        client = NULL;
    }
}
