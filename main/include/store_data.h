#ifndef STORE_DATA_H_
#define STORE_DATA_H_

#include <string>

// Settings stored in NVS. nvs_flash_init() has to run once at boot first.
// Reads fall back to the default if nothing is stored. Coordinates are in degrees.

void nvs_write_wifi_ssid(const char* ssid);
void nvs_write_wifi_pass(const char* pass);
void nvs_write_apikey(const char* apikey);
void nvs_write_operation_mode(bool op_mode);
void nvs_write_desired_temp(int desired_temp);
void nvs_write_latitude(float lat);
void nvs_write_longitude(float lon);

std::string nvs_read_wifi_ssid();
std::string nvs_read_wifi_pass();
std::string nvs_read_apikey();
bool nvs_read_operation_mode();
int nvs_read_desired_temp();
float nvs_read_latitude();
float nvs_read_longitude();

#endif
