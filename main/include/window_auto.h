#ifndef WINDOW_AUTO_H_
#define WINDOW_AUTO_H_

// Automatic mode: opens/closes the window based on room, outside temperature and weather.
void window_auto_task(void *params);

// Called from the phone and the config page. Saved to NVS only if the value changed.
void window_auto_set_mode(bool is_auto);
void window_auto_set_desired_temperature(int celsius);   // caller checks the 10..30 range

// Run the automatic check now instead of waiting for the next one.
void window_auto_refresh();

#endif
