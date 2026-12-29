<p align="center">
<img src="https://github.com/Paciente8159/uCNC/blob/master/docs/logo.png?raw=true">
</p>


# µCNC
µCNC - Universal CNC firmware for microcontrollers

## module.c and module.h
These files contain initialization code for all modules that extend µCNC functionalities, like custom modules.

_**Jump to section**_
* [Adding custom modules to µCNC](#adding-custom-modules-to-µcnc)
   * [µCNC existing events/delegates](#µcnc-existing-eventsdelegates)
   * [µCNC existing hooks](#µcnc-existing-hooks)
   * [module.h and events](#moduleh-and-events)
   * [Creating a new custom event listener](#creating-a-new-custom-event-listener)
   * [Creating a new custom event](#creating-a-new-custom-event)

# Adding custom modules to µCNC

__IMPORTANT NOTE__: _Version 1.7 implemented breaking changes to modules declarations. Please check the modules releases to get the right modules for your version [repository](https://github.com/Paciente8159/uCNC-modules)_

__NOTE__: _Version 1.4.6 implemented changes to module initialization. Also additional modules were moved to a new [repository](https://github.com/Paciente8159/uCNC-modules)_

µCNC has implemented a module system that allows the user to perform custom actions that get executed in an event/delegate fashion style similar to what is done with C#. Multiple callbacks functions can be attached to the same event.
These modules can be quite useful and perform several things like adding custom custom gcodes to perform actions, or modifying IO states if a given condition is verified.
µCNC already has a few useful modules like PID controller, Encoder module, TMC drivers support and custom G/M code support.
Version 1.8 also introduces the concept of simple hooks. These hooks are simple function pointers that execute the assigned callback at that time. They are usually used inside interrupt service routines and provide a way to extend ISR's with small extra code blocks to perform certain tasks. Unlike events, simple hooks can only run a single callback. The active callback is the last one to attach to any give hook.

## µCNC existing events/delegates

Without having to modify core code inside µCNC it is possible to listen to several already existing events. Here is a list of current events (current module API version is 11700):

__NOTE__: Not all event hooks might be listed here. To find all available event hooks declarations, do a search on all files (on VSCode in Windows it's Ctrl+Shift+F) of the project of `DECL_EVENT_HANDLER`. You can also search for the `EVENT_INVOKE` to see what argument is being passed to the event handler.

| Event name | Argument | Enable option | Description |
| --- | --- | --- | --- |
| gcode_parse | gcode_parse_args_t* | ENABLE_PARSER_MODULES | Fires when the core parser encounters an unsupported G/M code or an unused word. Set `*error` to `STATUS_OK` to claim the command. Arg is a pointer to a gcode_parse_args_t struct |
| gcode_exec | gcode_exec_args_t* | ENABLE_PARSER_MODULES | Fires when an extended command claimed through gcode_parse reaches execution. This includes standalone extended commands and extended motion commands. Arg is a pointer to a gcode_exec_args_t struct |
| gcode_exec_modifier | gcode_exec_args_t* | ENABLE_PARSER_MODULES | Fires before the command execution phase. Can inspect or modify the parsed command, execute custom actions or issue motions before gcode execution. Arg is a pointer to a gcode_exec_args_t struct |
| gcode_before_motion | gcode_exec_args_t* | ENABLE_PARSER_MODULES | Fires before a motion group command is executed (G0, G1, G2, etc...), after target coordinates and motion block data are prepared. Arg is a pointer to a gcode_exec_args_t struct |
| gcode_after_motion | gcode_exec_args_t* | ENABLE_PARSER_MODULES | Fires after a motion group command is executed (G0, G1, G2, etc...). Arg is a pointer to a gcode_exec_args_t struct |
| grbl_cmd | grbl_cmd_args_t* | ENABLE_PARSER_MODULES or BOARD_HAS_CUSTOM_SYSTEM_COMMANDS | Fires after a `$` system command is parsed. Used to handle custom or unknown system commands. Set `*error` to `STATUS_OK` to accept the command. Arg is a pointer to a grbl_cmd_args_t struct |
| parse_token | uint8_t * | ENABLE_PARSER_MODULES | Fires when an unrecognized character is received during tokenization. Arg points to the current word variable (a `uint8_t *`); store the accepted character in `*(uint8_t *)args` and return EVENT_HANDLED to accept it |
| parser_get_modes | uint8_t * | ENABLE_PARSER_MODULES | Fires while the `$G` modal state report is being assembled. Arg is a pointer to the modal groups array; modify it to report extended modal states |
| parser_reset | parser_state_t * | ENABLE_PARSER_MODULES | Fires on parser reset. Arg is a pointer to the parser state being reset |
| cnc_reset | NULL | ENABLE_MAIN_LOOP_MODULES | Fires when µCNC resets |
| cnc_dotasks | NULL | ENABLE_MAIN_LOOP_MODULES | Fires on each main loop iteration. Any repeating task should be hooked here |
| cnc_io_dotasks | NULL | ENABLE_MAIN_LOOP_MODULES | Fires on each main IO loop iteration. This is similar to cnc_dotasks, but also runs during delays |
| cnc_stop | NULL | ENABLE_MAIN_LOOP_MODULES | Fires when a halt/stop condition is triggered |
| cnc_parse_cmd_error | uint8_t * | ENABLE_MAIN_LOOP_MODULES | Fires when an invalid command is received. Arg is a pointer to the error code |
| cnc_alarm | NULL | ENABLE_MAIN_LOOP_MODULES | Fires when an alarm is triggered. No argument is passed |
| settings_extended_change | setting_args_t* | ENABLE_SETTINGS_MODULES | Fires when an extended `$` setting is changed. Arg is a pointer to a setting_args_t struct identifying the changed setting id and value |
| settings_extended_load | bool * | ENABLE_SETTINGS_MODULES | Fires when the base machine settings are loaded from memory. Arg is a pointer to a bool (is_machine_settings); the event only propagates when this is true |
| settings_extended_save | bool * | ENABLE_SETTINGS_MODULES | Fires when the base machine settings are saved into memory. Arg is a pointer to a bool (is_machine_settings); the event only propagates when this is true |
| settings_extended_erase | bool * | ENABLE_SETTINGS_MODULES or BOARD_HAS_CUSTOM_SYSTEM_COMMANDS | Fires when the base settings are erased/reset. This is only triggered when the base address of the settings is targeted. Arg is a pointer to a bool (is_machine_settings) |
| proto_status | NULL | - | Fires when printing the status message |
| proto_cnc_settings | NULL | ENABLE_SETTINGS_MODULES | Fires when printing settings values |
| proto_cnc_info | NULL | ENABLE_SYSTEM_INFO | Fires when printing the response to the `$I` command |
| proto_pins_states | NULL | ENABLE_IO_MODULES | Fires when the `$P` command prints the pin states |
| proto_gcode_modes | NULL | ENABLE_PARSER_MODULES | Fires when the `$G` command prints the modal states message |
| input_change | uint8_t* | ENABLE_IO_MODULES | Fires when a generic input (DIN0-7) pin changes state. Arg is a 2-byte array: `array[0]` is the current inputs mask and `array[1]` is the mask of inputs that changed since the last time |
| probe_enable | NULL | ENABLE_IO_MODULES | Fires when the probe is enabled |
| probe_disable | NULL | ENABLE_IO_MODULES | Fires when the probe is disabled |
| mc_home_axis_start | homing_status_t* | ENABLE_MOTION_CONTROL_MODULES | Fires once per axis when homing motion is starting. Arg is a pointer to a homing_status_t struct with homing information |
| mc_home_axis_finish | homing_status_t* | ENABLE_MOTION_CONTROL_MODULES | Fires once per axis when homing motion is finished. Arg is a pointer to a homing_status_t struct with the final homing status |
| mc_line_segment | motion_data_t* | ENABLE_MOTION_CONTROL_MODULES | Fires when a line segment is about to be sent from the motion control to the planner. Arg is a pointer to a motion_data_t struct with the current motion block data |
| mc_line_calc_segments | mc_line_calc_segments_args_t* | ENABLE_MOTION_CONTROL_MODULES & MOTION_SEGMENTED | Allows modifying the number of segments used for a `mc_line` command. Arg is a pointer to a mc_line_calc_segments_args_t struct |
| mc_line_segment_pre | mc_line_segment_pre_args_t* | ENABLE_MOTION_CONTROL_MODULES | Fires before each `mc_line_segment` call with the data to be sent to the planner. Arg is a pointer to a mc_line_segment_pre_args_t struct with the current target coordinates, target step position and motion block data |
| planner_pre_output | planner_block_t* | ENABLE_PLANNER_MODULES | **WARNING: This event must not run any code that requires to know the code context (like printing) to prevent deadlocks**Fires right before a section of the current planner block is sent to the step generation (interpolator) ISR. It's possible to perform changes and modifications to the steps being generated with a very small delay. The delay is defined by the size of the interpolator buffer `INTERPOLATOR_BUFFER_SIZE` and the stepping sample frequency `INTERPOLATOR_FREQ`  |

The `websocket_client_connected`, `websocket_client_disconnected`, `websocket_client_error` and `websocket_client_receive` events declared in `src/modules/websocket.h` are reserved for socket/HAL integrations. The current `src/modules/net/websocket.c` implementation reports these conditions through the `websocket_protocol_t` callbacks instead.

Each of these events exposes a delegate and and event that have the following naming convention:

`<event_name>_delegate` -> type of a function pointer that defines the function prototype to be called by the event handler 
`<event_name>_event` -> pointer to the event that contains all the subscribers that are going to be called by the event handler
`event_<event_name>_handler` -> the event handler that is called inside the core code and calls and executes every subscriber callback

For example `cnc_dotasks` exposes `cnc_dotasks_delegate` and `cnc_dotasks_event` that will enable to create an attach a listener that gets called when the event executed inside the core code. This is done by the call to `event_<event_name>_handler` inside `cnc_dotasks` main loop function.

All delegates are of type `bool (*delegate_function_pointer) (void* args)`. All functions should reply with a `EVENT_CONTINUE`(false) or `EVENT_HANDLED`(true) to the handler. By default the event handler propagates the event to all the registered listeners until one of them replies with `EVENT_HANDLED`, at which point the handler prevents further propagation and resumes execution.

In most events the input argument is `NULL`. The exceptions are:

#### gcode_parse

**Input args:**

gcode_parse_args_t* - Pointer to a struct of type gcode_parse_args_t. The gcode_parse_args_t struct is defined like this:

```
typedef struct gcode_parse_args_
{
	uint8_t word; // This is the GCode word being parsed (usually 'G' or 'M')
	uint8_t code; // This is the GCode word argument converted to uint8_t format (example 98)
	uint8_t *error; // Pointer to the parser current error code (STATUS_GCODE_UNSUPPORTED_COMMAND or STATUS_GCODE_UNUSED_WORDS)
	float value; // This is the actual GCode word argument parsed as float. Useful if code has mantissa or is bigger then 254 (example 98.1)
	parser_state_t *new_state; // The current parser state (struct)
	parser_words_t *words; // The current parser words argument values (struct)
	parser_cmd_explicit_t *cmd; // The current parser GCode command active words/groups
} gcode_parse_args_t;
```

#### gcode_exec, gcode_exec_modifier, gcode_before_motion and gcode_after_motion

**Input args:**

gcode_exec_args_t* - Pointer to a struct of type gcode_exec_args_t. The gcode_exec_args_t struct is defined like this:

```
typedef struct gcode_exec_args_
{
	uint8_t *error; // Pointer to the parser error code. Set *error to STATUS_OK to indicate successful execution
	parser_state_t *new_state; // The current parser state (struct)
	parser_words_t *words; // The current parser words argument values (struct)
	parser_cmd_explicit_t *cmd; // The current parser GCode command active words/groups
	float *target; // The requested target position (motion group commands)
	motion_data_t *block_data; // The motion block data (motion group commands)
} gcode_exec_args_t;
```

#### grbl_cmd

**Input args:**

grbl_cmd_args_t* - Pointer to a struct of type grbl_cmd_args_t. The grbl_cmd_args_t struct is defined like this:

```
typedef struct grbl_cmd_args_
{
	uint8_t *error; // current parser error state
	uint8_t *cmd; // pointer to the command string
	uint8_t len; // command string length
	uint8_t next_char; // next uint8_t to be read
} grbl_cmd_args_t;
```

#### settings_extended_change

**Input args:**

setting_args_t* - Pointer to a struct of type setting_args_t. The setting_args_t struct is defined like this:

```
typedef struct setting_args_
{
	uint16_t id; // the changed setting id
	float value; // the new setting value
} setting_args_t;
```

#### parser_get_modes

**Input args:**

uint8_t* - An array with the parser current active modal states

#### input_change

**Input args:**

uint8_t* - An array with the DIN0-7 states. `array[0]` contains the mask value of pins DIN7(MSB) to DIN0(LSB). `array[1]` contains the mask value of all pins DIN7(MSB) to DIN0(LSB) that changed state since the last time.

#### mc_home_axis_start and mc_home_axis_finish

**Input args:**

homing_status_t* - Pointer to a struct of type homing_status_t. The homing_status_t struct is defined like this:

```
typedef struct homing_status_ {
	uint8_t axis; // current axis homing (mask)
	uint8_t axis_limit; // current axis homing limit switch enabled (mask)
	uint8_t status; // status of the motion (defaults to STATUS_OK)
} homing_status_t;
```

#### mc_line_segment

**Input args:**

motion_data_t* - Pointer to a struct of type motion_data_t. The motion_data_t struct is defined like this:

```
typedef struct
{
#ifdef GCODE_PROCESS_LINE_NUMBERS
	uint32_t line; // gcode line number
#endif
	step_t steps[STEPPER_COUNT]; // step count for each linear actuator
	uint8_t dirbits; // step dir mask
#ifdef ENABLE_LINACT_PLANNER
	uint32_t full_steps; // number of steps of all linear actuators
#endif
	float feed; // programmed feedrate in steps per second
	float max_feed; // rapid motion feedrate in steps per second
	float max_accel; // maximum acceleration in steps per second^2
	float feed_conversion; // step to units convertion constant
	float cos_theta; // angle between current and previous motion
	uint8_t main_stepper; // dominant step linear actuator for this motion
	uint16_t spindle; // spindle speed and direction
	uint16_t dwell; // dwell in milliseconds
	uint8_t motion_mode; // motion mode mask
	motion_flags_t motion_flags; // motion type flags
} motion_data_t;
```

#### mc_line_calc_segments

**Input args:**

mc_line_calc_segments_args_t* - Pointer to a struct of type mc_line_calc_segments_args_t. The struct is defined like this:

```
typedef struct mc_line_calc_segments_args_
{
	uint32_t *line_segments; // pointer to the calculated segment count
	float line_dist; // total distance of the line
	float *dir_vect; // direction vector
	uint32_t max_steps; // maximum number of steps in the line
} mc_line_calc_segments_args_t;
```

#### mc_line_segment_pre

**Input args:**

mc_line_segment_pre_args_t* - Pointer to a struct of type mc_line_segment_pre_args_t. The struct is defined like this:

```
typedef struct mc_line_segment_pre_args_
{
	float *target; // target coordinates
	int32_t *target_steps; // target step position
	motion_data_t *block_data; // motion block data
} mc_line_segment_pre_args_t;
```

## µCNC existing hooks

These are the hooks currently exposed by the core and modules.

__NOTE__: Not all simple hooks may be listed here. To find all available simple hooks declarations, do a search on all files (on VSCode in Windows it's Ctrl+Shift+F) of the project of `DECL_HOOK`. You can also search for the `HOOK_INVOKE` to see what argument is being passed to the simple hook handler.

| Hook name | Argument | Enable option | Description |
| --- | --- | --- | --- |
| itp_rt_pre_stepbits | uint8_t*, uint8_t* | ENABLE_RT_SYNC_MOTIONS | **REMOVED** The declaration is commented out in `interpolator.h`. Use `itp_rt_stepbits` instead |
| itp_rt_stepbits | uint8_t, uint8_t | ENABLE_RT_SYNC_MOTIONS | Fires after the step bits have been output to the IO. Args are the step bit mask value and the real-time segment flags |
| tool_atc_unmount | uint8_t, uint8_t * | ENABLE_ATC_HOOKS (TOOL_COUNT > 1) | Fires before the current tool is unmounted during a tool change. Args are the previous tool index and a pointer to the status/error code |
| tool_atc_mount | uint8_t, uint8_t * | ENABLE_ATC_HOOKS (TOOL_COUNT > 1) | Fires after the new tool is mounted during a tool change. Args are the new tool index and a pointer to the status/error code |
| enc0_index ... enc7_index | void | ENCODERS > 0 (with ENCx_INDEX or ENCx_VIRTUAL_INDEX) | Fires when the index input or virtual index of the corresponding encoder is triggered. Has no args |

## module.h and events

`src/module.h` exposes a few handy macros that make event listeners or custom event creation easy.

### event creation

To create custom event handlers these macros are available:

`DECL_EVENT_HANDLER(name)`

`WEAK_EVENT_HANDLER(name)`

`DEFAULT_EVENT_HANDLER(name)`

To create custom event listeners these macros are available:

`CREATE_EVENT_LISTENER(name, handler)`

`ADD_EVENT_LISTENER(name, handler)`

There are also a few other usefull macros that make module initialization and declaration easier. These are:

`DECL_MODULE(name)`

`LOAD_MODULE(name)`

As mentioned all events run a default calback handler that runs through all the listeners or shortens the execution if one of the listeners responds with a `EVENT_HANDLED`.

This behaviour can be modified with a custom callback function that can be declared using:

```
OVERRIDE_EVENT_HANDLER(name){
	// your custom code here
}
```
This is usefull if you want to to make a listener the only one that is able to listen to an event or bypass the event handler processing with some custom code.

## Creating a new custom event listener

Creating a new event listener is easy. All current modules are placed inside the `src/modules` directory but it's not mandatory. It's just a matter of having them organized.
If you place them in other places the only difference is the `#includes` directives should be updated since they use relative paths.

Also new modules should be initialized inside the `load_modules` function in module.c. This is not mandatory. It's a matter of keeping code organized and insure that the function calls are done in the correct order. Due to Arduino IDE limitations (not supporting folders) in the way you can access and modify source that is not in the same directory as the .ino file, different ways of including custom code can be adopted to make it work.

Let's look at an example in the Arduino IDE environment by creating and attaching and event listener to `cnc_dotasks`.

Add a new file .c to uCNC directory (same has uCNC.ino) and paste this code

```
// include cnc.h relative path
#include "src/cnc.h"

// preprocessor check if module is enabled
#ifdef ENABLE_MAIN_LOOP_MODULES

// custom code listener callback implementation
// all callbacks must be of type bool (*function_pointer) (void*)
bool my_custom_code(void* args)
{
    // do something

	// in this case we will return EVENT_CONTINUE to allow event to propagate to other listeners
	return EVENT_CONTINUE;
}

// create a listener of type cnc_dotasks
CREATE_EVENT_LISTENER(cnc_dotasks, my_custom_code);
#endif

// you only need to add the event listener to the event handler
// you can either call the ADD_EVENT_LISTENER inside the main µCNC initialization code 
// or you can create a module initialization function and call it inside the main µCNC initialization code. The advantage of the latest is that you can have multiple event listeners you want to attach to multiple events and perform other loading actions and that way, you perform this in one call.
// Here is an example

DECL_MODULE(my_custom_module){
#ifdef ENABLE_MAIN_LOOP_MODULES
	// attach the listener
	ADD_EVENT_LISTENER(cnc_dotasks, my_custom_code);
#endif
}
```

This created the event listener that is of type `cnc_dotasks`. The only thing left to do is to attach it so that it gets called when `cnc_dotasks` is fired.

In the uCNC.ino it's just a matter of adding the listener to the event like this:

Open uCNC.ino

```
#include "src/cnc.h"

int main(void)
{
    //initializes all systems
    cnc_init();

    // add the listener to cnc_dotasks
    // ADD_EVENT_LISTENER(cnc_dotasks, my_custom_code);

	// or instead of calling the listener you can call the module initializer that does that task like this
	LOAD_MODULE(my_custom_module);

    for (;;)
    {
        cnc_run();
    }
}
```

That's it. Your custom function will run inside the main loop.

## Creating a new custom event

Creating custom events inside the core code is also easy.

First you need to declare the event inside one of the .h core code files

For example lets create an event to be fired when µCNC enters alarm any alarm state, that will be called inside function `void cnc_alarm(int8_t code)` in `cnc.c`

We start by declaring a new event called *cnc_alarm* (in our example inside `cnc.h`) like this

```
DECL_EVENT_HANDLER(cnc_alarm);
```

Now (in our example inside `cnc.c`) we need to add the event callback that will check if it as event listeners and call them one by one. To create a default event listener we just need to add this code:

```
WEAK_EVENT_HANDLER(cnc_alarm)
{
	DEFAULT_EVENT_HANDLER(cnc_alarm);
}

```

*Again remember. You can make a module take hover this event callback (disabling all existing listeners of this event by creating and override callback with `OVERRIDE_EVENT_HANDLER` like showned above).*

The only step left is to actually add the callback inside the core code to be executed. In this case let's call it inside our `void cnc_alarm(int8_t code)` function like this:

```
void cnc_alarm(int8_t code)
{
	cnc_set_exec_state(EXEC_KILL);
	cnc_stop(true);
	cnc_state.alarm = code;
#ifdef ENABLE_IO_ALARM_DEBUG
	proto_print(MSG_FEEDBACK_START);
	proto_print(__romstr__("LIMITS:"));
	proto_print_int(io_alarm_limits);
	proto_print(__romstr__("|CONTROLS:"));
	proto_print_int(io_alarm_controls);
	proto_print(MSG_FEEDBACK_END);
#endif

	// we add our callback here
	// in this callback we will pass to the listeners our error code
	// since all event callback argument is of type void* (void pointer) we send the pointer to the error code like this

	EVENT_INVOKE(cnc_alarm, &code);
}

```

That's it. Every time there is an alarm, the event handler will run and execute the listener callbacks.
