#ifndef HTTP_REQUEST_HANDLER_H_
#define HTTP_REQUEST_HANDLER_H_

void https_request_task(void *pvparameters);

// Wake the weather task: reload API key and location, then fetch now.
void weather_request_refresh();

#endif
