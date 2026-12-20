#ifndef ROOM_DATA_H_
#define ROOM_DATA_H_

#include <cstdint>

class Room_data
{
    private:

    float internal_temperature;
    float internal_humidity;
    uint16_t co2{};   // ppm
    int desired_temperature;
    bool is_auto;

    public:

    Room_data()
    {
        internal_temperature = 0;
        internal_humidity = 0;
        desired_temperature = 20;
        is_auto = true;
    }

    void set_internal_temperature(float internal_temperature);
    void set_internal_humidity(float internal_humidity);
    void set_co2(uint16_t co2);
    void set_desired_temperature(int desired_temperature);
    void set_is_auto(bool is_auto);

    float get_internal_temperature();
    float get_internal_humidity();
    uint16_t get_co2();
    int get_desired_temperature();
    bool get_is_auto();
};


#endif