#ifndef MOTOR_CONTROL_H_
#define MOTOR_CONTROL_H_

// Linear actuator driven by two relays. Only the motor task touches the relays,
// everything else sends it commands.

enum class MotorCommand
{
    Stop,       // stop now
    Open,       // full stroke plus margin, the actuator's end stop does the rest
    Close,      // full close
    JogOpen,    // hold-to-move, has to be repeated while the button is held
    JogClose,
    StopAuto,   // stop only if automatic mode started the movement
};

enum class WindowState
{
    Unknown,    // after boot, until the first full open or close
    Closed,
    Open,
    Partial,    // stopped somewhere in between
    Opening,
    Closing,
};

// Relays off, switch inputs set up. Call this first in app_main.
void motor_control_init();

// Never returns.
void motor_control_task(void *params);

// Non-blocking. Manual commands (from_auto = false) turn automatic mode off.
// Ignored while the physical switch isn't in the middle.
void motor_command(MotorCommand cmd, bool from_auto = false);

WindowState window_state();
const char *window_state_name(WindowState state);   // "unknown", "closed", "open", "partial", "opening", "closing"

#endif
