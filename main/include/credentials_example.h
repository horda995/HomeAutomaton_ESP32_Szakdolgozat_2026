#ifndef CREDENTIALS_H_
#define CREDENTIALS_H_

//Wi-Fi
#define WIFI_SSID_DEFAULT "szakdolgozat"
#define WIFI_PWD_DEFAULT "szakdolgozat"

//mqtt settings
#define MQTT_TOPIC_ADDRESS "/topic/phoneData"
#define MQTT_TOPIC "phoneData"
#define MQTT_USERNAME "szakdolgozat"
#define MQTT_PASSWORD "szakdolgozat"
#define MQTT_ADDRESS_URI "mqtts://192.168.1.100:8883"

//openweathermap
#define LAT 46.25
#define LON 20.15
#define OPENWEATHERMAP_APP_ID "szakdolgozat"

//homeautomaton credentials
#define HOME_AUTOMATON_SSID "szakdolgozat"
#define HOME_AUTOMATON_PASS "szakdolgozat"

// Login for the config web page (HTTPS, HTTP Basic Auth). The build fails until both are changed.
#define CONFIG_PAGE_USER "szakdolgozat"
#define CONFIG_PAGE_PASS "szakdolgozat"

#endif