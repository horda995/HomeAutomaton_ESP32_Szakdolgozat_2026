// Parses the OpenWeatherMap One Call response (JSON, via cJSON).

#include <cstring>
#include <string>
#include <vector>
#include "cJSON.h"
#include "esp_log.h"
#include "weather_data.h"

using namespace std;

extern Weather_data Weather;

static auto TAG = "JSON_PARSER";

void parse_weather_json(string response_string)
{
    cJSON *current_JSON = nullptr;
    cJSON *current_temp_JSON = nullptr, *current_pressure = nullptr, *current_humidity_JSON = nullptr, *current_wind_speed_JSON = nullptr, *current_wind_deg_JSON = nullptr;
    cJSON *current_weathers_JSON = nullptr, *current_weather = nullptr, *current_weather_id_JSON = nullptr;
    cJSON *alerts_JSON = nullptr, *alert_JSON = nullptr, *alert_event_JSON = nullptr, *alert_description_JSON = nullptr;

    // Body starts after the blank line. Parsed in place, the old 4 KB copy overflowed on long alerts.
    const size_t body_start = response_string.find("\r\n\r\n");
    if (body_start == string::npos)
    {
        ESP_LOGE(TAG, "Incomplete HTTP response (%u bytes), no body found.", (unsigned)response_string.size());
        return;
    }

    // e.g. 401 means a bad API key, there's no weather data then
    if (const string status_line = response_string.substr(0, response_string.find("\r\n"));
        status_line.find(" 200 ") == string::npos)
    {
        ESP_LOGW(TAG, "Openweathermap answered: %s", status_line.c_str());
    }

    cJSON *openweathermap_data = cJSON_Parse(response_string.c_str() + body_start + 4);
    if (openweathermap_data == nullptr)
    {
        ESP_LOGE(TAG, "%s",cJSON_GetErrorPtr() );
        ESP_LOGE(TAG, "Failed to get the JSON file from Openweathermap.");
        goto json_parse_end;
    }

    current_JSON = cJSON_GetObjectItem(openweathermap_data, "current");
    if (!cJSON_IsObject(current_JSON))
        ESP_LOGE(TAG, "Failed to get current weather data.");

    // Current weather
    current_temp_JSON = cJSON_GetObjectItem(current_JSON, "temp");
    if (cJSON_IsNumber(current_temp_JSON) )
    {
        //ESP_LOGI(TAG, "Current temperature: %f", current_temp_JSON -> valuedouble);
        Weather.set_temp(current_temp_JSON -> valuedouble); // NOLINT(*-narrowing-conversions)
    }
    else
        ESP_LOGE(TAG, "Failed to get current_JSON temperature.");

    current_pressure = cJSON_GetObjectItem(current_JSON, "pressure");
    if (cJSON_IsNumber(current_pressure) )
    {
        //ESP_LOGI(TAG, "Current pressure: %d", current_pressure -> valueint);
        Weather.set_pressure(current_pressure -> valueint);
    }
    else
        ESP_LOGE(TAG, "Failed to get current_JSON pressure.");

    current_humidity_JSON = cJSON_GetObjectItem(current_JSON, "humidity");
    if (cJSON_IsNumber(current_humidity_JSON) )
    {
        //ESP_LOGI(TAG, "Current humidity: %d", current_humidity_JSON -> valueint);
        Weather.set_humidity(current_humidity_JSON -> valueint);
    }
    else
        ESP_LOGE(TAG, "Failed to get current_JSON humidity.");

    current_wind_speed_JSON = cJSON_GetObjectItem(current_JSON, "wind_speed");
    if (cJSON_IsNumber(current_wind_speed_JSON) )
    {
        //ESP_LOGI(TAG, "Current wind speed: %f", current_wind_speed_JSON -> valuedouble);
        Weather.set_wind_speed(current_wind_speed_JSON -> valuedouble); // NOLINT(*-narrowing-conversions)
    }
    else
        ESP_LOGE(TAG, "Failed to get current_JSON wind speed.");

    current_wind_deg_JSON = cJSON_GetObjectItem(current_JSON, "wind_deg");
    if (cJSON_IsNumber(current_wind_deg_JSON) )
    {
        //ESP_LOGI(TAG, "Current wind direction: %d", current_wind_deg_JSON -> valueint);
        Weather.set_wind_deg(current_wind_deg_JSON -> valueint);
    }
    else
        ESP_LOGE(TAG, "Failed to get current_JSON wind direction.");

    // There can be more than one weather condition at a time, so the IDs go into a vector
    current_weathers_JSON = cJSON_GetObjectItem(current_JSON, "weather");
    if (!cJSON_IsArray(current_weathers_JSON) )
        ESP_LOGE(TAG, "Failed to get weather description.");
    else
    {
        vector<int> temp_id;
        //ESP_LOGI(TAG, "Weather count: %d", cJSON_GetArraySize(current_weathers_JSON) );
        cJSON_ArrayForEach(current_weather, current_weathers_JSON)
        {
            current_weather_id_JSON = cJSON_GetObjectItem(current_weather, "id");
            if (cJSON_IsNumber(current_weather_id_JSON) )
            {
                //ESP_LOGI(TAG, "Weather id: %d", current_weather_id_JSON -> valueint);
                temp_id.push_back(current_weather_id_JSON -> valueint);
            }
            else
                ESP_LOGE(TAG, "Failed to get weather id.");
        }
        Weather.set_weather_id(temp_id);
        // From here on automatic mode can use it
        if (cJSON_IsNumber(current_temp_JSON) && cJSON_IsNumber(current_wind_speed_JSON))
            Weather.mark_updated();
    }
    // Alerts
    alerts_JSON = cJSON_GetObjectItem(openweathermap_data, "alerts");
    if (alerts_JSON == nullptr)
    {
        // No alerts now: clear the old ones, otherwise they'd stay forever
        Weather.set_alert_event({});
        Weather.set_alert_description({});
    }
    else if (!cJSON_IsArray(alerts_JSON) )
        ESP_LOGE(TAG, "Failed to get weather alerts");
    else
    {
        vector<string> temp_event, temp_description;
        //ESP_LOGI(TAG, "Alert count: %d", cJSON_GetArraySize(alerts_JSON) );
        cJSON_ArrayForEach(alert_JSON, alerts_JSON)
        {
            alert_event_JSON = cJSON_GetObjectItem(alert_JSON, "event");
            if (cJSON_IsString(alert_event_JSON) )
            {
                //ESP_LOGI(TAG, "Alert event: %s", alert_event_JSON -> valuestring);
                temp_event.emplace_back(alert_event_JSON -> valuestring);
            }
            else
                ESP_LOGE(TAG, "Failed to get alert.");
            alert_description_JSON = cJSON_GetObjectItem(alert_JSON, "description");
            if (cJSON_IsString(alert_description_JSON) )
            {
                //ESP_LOGI(TAG, "Alert description: %s", alert_description_JSON -> valuestring);
                temp_description.emplace_back(alert_description_JSON -> valuestring);
            }
            else
                ESP_LOGE(TAG, "Failed to get alert description.");
        }
        Weather.set_alert_event(temp_event);
        Weather.set_alert_description(temp_description);
    }
    json_parse_end:
    cJSON_Delete(openweathermap_data);

}