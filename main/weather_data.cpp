// Weather from OpenWeatherMap
#include <vector>
#include <string>
#include <mutex>
#include "weather_data.h"
#include "esp_log.h"
#include "credentials.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
using namespace std;

static const char* TAG = "VECTOR LISTING:";

void Weather_data::set_timezone_offset(int timezone_offset)
{
    lock_guard<mutex> guard(data_lock);
    this -> timezone_offset = timezone_offset;
}
void Weather_data::set_pressure(int pressure)
{
    lock_guard<mutex> guard(data_lock);
    this -> pressure = pressure;
}
void Weather_data::set_humidity(int humidity)
{
    lock_guard<mutex> guard(data_lock);
    this -> humidity = humidity;
}
void Weather_data::set_wind_deg(int wind_deg)
{
    lock_guard<mutex> guard(data_lock);
    this -> wind_deg = wind_deg;
}
void Weather_data::set_temp(float temp)
{
    lock_guard<mutex> guard(data_lock);
    this -> temp = temp;
}
void Weather_data::set_wind_speed(float wind_speed)
{
    lock_guard<mutex> guard(data_lock);
    this -> wind_speed = wind_speed;
}
void Weather_data::set_weather_id(vector<int> weather_ids)
{
    lock_guard<mutex> guard(data_lock);
    this -> weather_ids = weather_ids;
}
void Weather_data::set_alert_event(vector<string> alert_events)
{
    lock_guard<mutex> guard(data_lock);
    this -> alert_events = alert_events;
}
void Weather_data::set_alert_description(vector<string> alert_descriptions)
{
    lock_guard<mutex> guard(data_lock);
    this -> alert_descriptions = alert_descriptions;
}
void Weather_data::set_lat(float lat)
{
    lock_guard<mutex> guard(data_lock);
    this -> lat = lat;
}
void Weather_data::set_lon(float lon)
{
    lock_guard<mutex> guard(data_lock);
    this -> lon = lon;
}

int Weather_data::get_timezone_offset()
{
    lock_guard<mutex> guard(data_lock);
    return timezone_offset;
}
int Weather_data::get_pressure()
{
    lock_guard<mutex> guard(data_lock);
    return pressure;
}
int Weather_data::get_humidity()
{
    lock_guard<mutex> guard(data_lock);
    return humidity;
}
int Weather_data::get_wind_deg()
{
    lock_guard<mutex> guard(data_lock);
    return wind_deg;
}
float Weather_data::get_temp()
{
    lock_guard<mutex> guard(data_lock);
    return temp;
}
float Weather_data::get_wind_speed()
{
    lock_guard<mutex> guard(data_lock);
    return wind_speed;
}
vector<int> Weather_data::get_weather_id()
{
    lock_guard<mutex> guard(data_lock);
    return weather_ids;
}
vector<string> Weather_data::get_alert_event()
{
    lock_guard<mutex> guard(data_lock);
    return alert_events;
}
vector<string> Weather_data::get_alert_description()
{
    lock_guard<mutex> guard(data_lock);
    return alert_descriptions;
}
float Weather_data::get_lat()
{
    lock_guard<mutex> guard(data_lock);
    return lat;
}
float Weather_data::get_lon()
{
    lock_guard<mutex> guard(data_lock);
    return lon;
}

void Weather_data::mark_updated()
{
    lock_guard<mutex> guard(data_lock);
    has_data = true;
    updated_tick = xTaskGetTickCount();
}
long Weather_data::seconds_since_update()
{
    lock_guard<mutex> guard(data_lock);
    if (!has_data) return -1;
    // unsigned, so a tick counter wrap is fine
    return static_cast<long>((xTaskGetTickCount() - updated_tick) / configTICK_RATE_HZ);
}

Weather_data::Weather_data()
{
    pressure = humidity = wind_deg = timezone_offset = 0;
    temp = wind_speed = 0;
    lat = LAT;
    lon = LON;
}

void list_vector(vector<int> vec)
{
    for(int i = 0; i < vec.size(); i++)
    {
        ESP_LOGI(TAG, "%d", vec[i] );
    }
}