// Room readings and settings
#include "room_data.h"

void Room_data::set_internal_temperature(float internal_temperature)
{
    this -> internal_temperature = internal_temperature;
}

void Room_data::set_internal_humidity(float internal_humidity)
{
    this -> internal_humidity = internal_humidity;
}

void Room_data::set_co2(uint16_t co2)
{
    this -> co2 = co2;
}

void Room_data::set_desired_temperature(int desired_temperature)
{
    this -> desired_temperature = desired_temperature;
}

void Room_data::set_is_auto(bool is_auto)
{
    this -> is_auto = is_auto;
}


float Room_data::get_internal_temperature()
{
    return internal_temperature;
}

float Room_data::get_internal_humidity()
{
    return internal_humidity;
}

uint16_t Room_data::get_co2()
{
    return co2;
}

int Room_data::get_desired_temperature()
{
    return desired_temperature;
}

bool Room_data::get_is_auto()
{
    return is_auto;
}