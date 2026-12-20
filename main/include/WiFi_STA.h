#ifndef WIFI_STA_H_
#define WIFI_STA_H_

#include "freertos/FreeRTOS.h"

void wifi_init(const char* ssid, const char* pass);
void wifi_restart(const char *ssid, const char *pass);

// Waits until we have an IP address. Returns false on timeout.
bool wifi_wait_connected(TickType_t timeout);

#endif
