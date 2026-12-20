#ifndef MQTT_H_
#define MQTT_H_


void Publisher_Task(void *params);
void mqtt_app_start();
void mqtt_app_stop();
// Publish right away instead of waiting for the next periodic message. Safe from any task.
void MQTT_publish_now();

#endif