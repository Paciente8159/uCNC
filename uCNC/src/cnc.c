/*
        Name: cnc.c
        Description: µCNC main unit.

        Copyright: Copyright (c) João Martins
        Author: João Martins
        Date: 17/09/2019

        µCNC is free software: you can redistribute it and/or modify
        it under the terms of the GNU General Public License as published by
        the Free Software Foundation, either version 3 of the License, or
        (at your option) any later version. Please see
   <http://www.gnu.org/licenses/>

        µCNC is distributed WITHOUT ANY WARRANTY;
        Also without the implied warranty of MERCHANTABILITY or FITNESS FOR A
   PARTICULAR PURPOSE. See the	GNU General Public License for more details.
*/

#include "cnc.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef ENABLE_CNC_DEBUG
#define DBGLOG DBGMSG
#else
#define DBGLOG(fmt, ...) ((void)0)
#endif

#define LOOP_STARTUP_RESET 0
#define LOOP_UNLOCK 1
#define LOOP_RUNNING 2
#define LOOP_FAULT 3
#define LOOP_REQUIRE_RESET 4
#define LOOP_DO_RESET 5

#define CNC_STOP_PENDING 1
#define CNC_STOP_TOOLS_PENDING 2

#define RTCMD_NORMAL_MASK                                              \
  (RT_CMD_FEED_100 | RT_CMD_FEED_INC_COARSE | RT_CMD_FEED_DEC_COARSE | \
   RT_CMD_FEED_INC_FINE | RT_CMD_FEED_DEC_FINE)
#define RTCMD_RAPID_MASK \
  (RT_CMD_RAPIDFEED_100 | RT_CMD_RAPIDFEED_OVR1 | RT_CMD_RAPIDFEED_OVR2)
#define RTCMD_SPINDLE_MASK                               \
  (RT_CMD_SPINDLE_100 | RT_CMD_SPINDLE_INC_COARSE |      \
   RT_CMD_SPINDLE_DEC_COARSE | RT_CMD_SPINDLE_INC_FINE | \
   RT_CMD_SPINDLE_DEC_FINE | RT_CMD_SPINDLE_TOGGLE)
#define RTCMD_COOLANT_MASK (RT_CMD_COOL_FLD_TOGGLE | RT_CMD_COOL_MST_TOGGLE)
/**
 * The state, split by which side owns it. A build that holds both sides has two
 * cores sharing one address space, so each side's code names the struct it owns
 * rather than sharing one: the RT side owns the exec state, and the NonRT side
 * owns the loop state, the realtime command queue and the alarm.
 *
 * Both are always present. The NonRT half is compiled on every build - the
 * parser, the planner and the control callbacks are not stripped from an
 * RT-only build - so the NonRT struct has to be there for them to link. The
 * split is what makes the ownership visible, and it is what lets an RT-only
 * build drop the struct once its NonRT half is compiled out too.
 * */
typedef struct
{
  volatile uint16_t exec_state;
} cnc_state_rt_t;

typedef struct
{
  // uint8_t system_state; // signals if CNC can run gcode
  uint8_t loop_state;
  volatile uint8_t rt_cmd;
  volatile uint8_t feed_ovr_cmd;
  volatile uint8_t tool_ovr_cmd;
  volatile int8_t alarm;
#if ASSERT_IPC_NONRT()
  /**
   * State changes a control ISR asks for. They are applied from the non-ISR
   * loop, because the IPC transport can block and must not run in an interrupt.
   * */
  volatile uint16_t rt_state_set_pending;
  volatile uint16_t rt_state_clear_pending;
  volatile uint8_t stop_pending;
#endif
} cnc_state_nonrt_t;

static cnc_state_rt_t cnc_state_rt;
static cnc_state_nonrt_t cnc_state_nonrt;
#if ASSERT_IPC_NONRT()
/**
 * The RT side owns cnc_state_rt.exec_state, so on this side every read of it is
 * a request over the transport. A pass of the loop reads it many times and the
 * value only changes between passes, so a pass takes one snapshot of the whole
 * word and cnc_get_exec_state() answers from that instead of asking again.
 *
 * The writes this side makes are applied to the snapshot as well as sent, so a
 * read that follows a write within the same pass sees what was just asked of
 * the RT side and not the value from before it. The one thing the snapshot
 * cannot see is a change the RT side makes on its own, and that is what
 * cnc_refresh_exec_state() picks up: the snapshot is at most one pass behind.
 * */
static uint16_t cnc_state_rt_snapshot;
/**
 * The snapshot means nothing until the RT side has answered for it once, and
 * startup reads the state before the loop is entered (cnc_reset() does). So the
 * reads that happen before the first refresh take one themselves.
 * */
static bool cnc_state_rt_snapshot_valid;
// unrecoverable fault code (0 = none). Only a reboot clears it, so it is kept
// out of cnc_state_nonrt: cnc_reset() writes the alarm and cnc_run() writes the
// loop state, so the latch needs storage that neither of them can reach.
static int8_t cnc_fatal_fault;
#endif

static void cnc_check_fault_systems(void);
static void cnc_exec_rt_commands(void);
static void cnc_io_dotasks(void);
static void cnc_run_startup_blocks(void);
#if ASSERT_IPC_HAS_NONRT()
static void cnc_reset(void);
#endif
#if ASSERT_IPC_NONRT()
static void cnc_raise_fatal_fault(int8_t code);
static void cnc_refresh_exec_state(void);
static void cnc_flush_pending_rt_commands(void);
#endif

#ifdef ENABLE_MAIN_LOOP_MODULES
// event_cnc_reset_handler
WEAK_EVENT_HANDLER(cnc_reset) { DEFAULT_EVENT_HANDLER(cnc_reset); }

// event_cnc_dotasks_handler
WEAK_EVENT_HANDLER(cnc_dotasks) { DEFAULT_EVENT_HANDLER(cnc_dotasks); }

// event_cnc_dotasks_handler
WEAK_EVENT_HANDLER(cnc_io_dotasks) { DEFAULT_EVENT_HANDLER(cnc_io_dotasks); }

// event_cnc_stop_handler
WEAK_EVENT_HANDLER(cnc_stop) { DEFAULT_EVENT_HANDLER(cnc_stop); }

// event_cnc_parse_cmd_error_handler
WEAK_EVENT_HANDLER(cnc_parse_cmd_error)
{
  DEFAULT_EVENT_HANDLER(cnc_parse_cmd_error);
}

// event_cnc_alarm
WEAK_EVENT_HANDLER(cnc_alarm) { DEFAULT_EVENT_HANDLER(cnc_alarm); }
#endif

/**
 * Initializes the state both sides keep a private copy of, plus the MCU itself.
 * Runs first, on every side, on every deployment model.
 *
 * The MCU is hardware, and there is one of it, so it is initialized once. On a
 * build that holds both sides of one chip that is the side that boots first: the
 * NonRT core, which composes this call before it launches the RT core. The other
 * core skips it rather than configuring pins and interrupts a second time. A
 * build that holds one side, or two sides that do not share hardware - the
 * ESP8266/AVR pair, two emulator processes - always owns its own and initializes
 * it here.
 * */
void cnc_init_common(void)
{
#ifdef FORCE_GLOBALS_TO_0
  memset(&cnc_state_rt, 0, sizeof(cnc_state_rt_t));
  memset(&cnc_state_nonrt, 0, sizeof(cnc_state_nonrt_t));
#endif
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    // initializes all systems
    mcu_init();     // mcu
    mcu_io_reset(); // add custom logic to set pins initial state
  }
}

#if ASSERT_IPC_HAS_NONRT()
/**
 * The NonRT side owns the main loop state, the streams, the persistent settings
 * and the network stack. The RT side owned state touched from here is only
 * reached through the ipc seam.
 *
 * This has to run before the modules below, that read the settings loaded here.
 * */
void cnc_init_nonrt(void)
{
  cnc_state_nonrt.loop_state = LOOP_STARTUP_RESET;
#if ASSERT_IPC_NONRT()
  /**
   * The NonRT side must confirm the RT side is online before anything is
   * forwarded to it. This runs before io_disable_probe() because that is already
   * the first command that has to go over IPC.
   */
  if (!ipc_init())
  {
    cnc_raise_fatal_fault(EXEC_ALARM_RT_SYNC_FAIL);
  }
#endif
  io_disable_probe(); // forces probe isr disabling
  grbl_stream_init(); // serial
  settings_init();    // settings initial load
  io_enable_steppers(
      ~g_settings.rt.step_enable_invert); // disables steppers at start
  /**
   * Network initialization happens after stream registration
   * This will allow wired streams to be able to start sending info out (needed
   * for debug streams) Also if network uses extended NVM settings these should
   * be initialized manually LwIP and/or TCP stack is initialized here before
   * net dependent modules register any listeners Telnet server is initialized
   * here
   */
  cnc_network_init(); // initialize network and wireless coms
}
#endif

/**
 * Modules, interpolator and tools exist on both sides: each module declares with
 * the ASSERT_IPC_* macros what it does on each side. So these run on every side,
 * and only once per side.
 *
 * A build that holds both sides shares the module list between the cores, so
 * there this runs once, on the core that boots first (see cnc_init_common).
 * */
void cnc_init_modules(void)
{
  /**
   * Remaining tcp socket based servers are initialized here
   */
  mod_init(); // initialize modules
  itp_init(); // interpolator
#if TOOL_COUNT > 0
  tool_init();
#endif
}

#if ASSERT_IPC_RT()
/**
 * Initializes the RT side. Everything the RT side owns is already initialized by
 * cnc_init_common() and cnc_init_modules(), so there is nothing to add yet. It
 * exists so that a multicore build has a way to initialize the RT core on its
 * own: today the multicore launch order runs cnc_init() on one core and
 * cnc_run() on the other.
 *
 * An MCU that launches its RT core itself calls this on that core, before
 * cnc_run_rt(), and composes its own order out of the cnc_init_* pieces instead
 * of calling cnc_init() (see ucnc_init in the RP2040/RP2350 headers).
 * */
void __attribute((weak)) cnc_init_rt(void)
{
}
#endif

void cnc_init(void)
{
  cnc_init_common();

#if ASSERT_IPC_RT()
  cnc_init_rt();
#endif

#if ASSERT_IPC_HAS_NONRT()
  cnc_init_nonrt();
#endif

  cnc_init_modules();

  // the homing reference is unknown until a homing cycle runs
  if (g_settings.homing_enabled)
  {
    cnc_set_exec_state(EXEC_POSITION_MAYBE_LOST);
  }
}

void __attribute__((weak)) cnc_network_init(void)
{
#ifdef ENABLE_SOCKETS
  mcu_network_init();
  telnet_sock = telnet_start(&telnet_proto, 23, mcu_telnet_onrecv);
#endif
#ifdef MCU_HAS_BLUETOOTH
  mcu_bt_init();
#endif
}

#if ASSERT_IPC_HAS_NONRT()
/**
 * Waits for the soft reset that clears a latched alarm. It reads the stream, so
 * it belongs to the NonRT side.
 * */
static void cnc_wait_for_reset()
{
  do
  {
    if (grbl_stream_available())
    {
      if (grbl_stream_getc() == EOL)
      {
#if EMULATE_GRBL_STARTUP <= 2
        proto_feedback(MSG_FEEDBACK_1);
        proto_error(STATUS_SYSTEM_GC_LOCK);
#endif
      }
    }
    cnc_dotasks();
    // a soft reset is pending
    if (cnc_state_nonrt.alarm == EXEC_ALARM_SOFTRESET)
    {
      cnc_clear_exec_state(EXEC_KILL);
      break;
    }
  } while ((cnc_state_nonrt.loop_state == LOOP_REQUIRE_RESET ||
            cnc_get_exec_state(EXEC_KILL)));
}
#endif

#if ASSERT_IPC_HAS_NONRT()
/**
 * The NonRT side main loop. It owns the parser, the planner and the streams, so
 * this is where the gcode is read and the motion is produced. It is also the
 * loop that acts on the alarms, because the RT side only latches the exec state.
 *
 * The RT side cannot run this loop: cnc_parse_cmd() waits on a stream this side
 * owns, and cnc_wait_for_reset() waits for a soft reset only this side can
 * produce.
 * */
void cnc_run_nonrt(void)
{
  cnc_reset();
  if (cnc_unlock(false) != UNLOCK_ERROR)
  {
    cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
  }

#if ASSERT_IPC_NONRT()
  if (cnc_fatal_fault)
  {
    /**
     * An unrecoverable fault. cnc_reset() and cnc_unlock() above cannot be
     * allowed to clear it, so it is restored here on every entry and the machine
     * stays in alarm until it is rebooted.
     */
    cnc_state_nonrt.alarm = cnc_fatal_fault;
    cnc_state_nonrt.loop_state = LOOP_FAULT;
  }
  else
#endif
  {
    cnc_state_nonrt.loop_state = LOOP_RUNNING;
  }
  for (;;)
  {
    cnc_parse_cmd();
    cnc_dotasks();

    int8_t alarm = cnc_state_nonrt.alarm;
    if (alarm > EXEC_ALARM_NOALARM)
    {
      DBGLOG("[CNC] alarm raised: %hd", alarm);
      cnc_alarm(alarm);
    }

    switch (cnc_state_nonrt.alarm)
    {
    case EXEC_ALARM_NOALARM:
      break;
    case -EXEC_ALARM_HARD_LIMIT:
    case -EXEC_ALARM_SOFT_LIMIT:
      io_enable_steppers(~g_settings.rt.step_enable_invert);
      proto_feedback(MSG_FEEDBACK_1);
      cnc_state_nonrt.loop_state = LOOP_REQUIRE_RESET;
      __FALL_THROUGH__
    case EXEC_ALARM_EMERGENCY_STOP:
      cnc_wait_for_reset();
      __FALL_THROUGH__
    case EXEC_ALARM_SOFTRESET:
      cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
      return;
    default:
      if (cnc_get_exec_state(EXEC_POSITION_MAYBE_LOST))
      {
        return;
      }
      break;
    }
  }
}
#endif

#if ASSERT_IPC_RT()
/**
 * The RT side main loop. The RT side has no parser, no streams and no alarms to
 * act on: it keeps the hardware it owns and the requests forwarded to it
 * running. cnc_dotasks() only reports whether a KILL is pending, and a KILL is
 * the NonRT side's to act on, so the loop just keeps pumping.
 *
 * The transport is serviced from here rather than from the millisecond tick: a
 * reply can block on the transport, which an interrupt handler must not do, and
 * on a build that holds both sides the tick belongs to the NonRT core (see
 * mcu_rtc_cb).
 *
 * The timing critical work is not here either: the step ISR generates the
 * pulses. This loop runs the rest of the RT hardware at its own pace.
 * */
void cnc_run_rt(void)
{
  for (;;)
  {
#if !defined(ENABLE_RT_PROBE_CHECKING)
    /**
     * The probe poll runs before the IPC pump, which can block on the
     * transport.
     *
     * mc_probe() does the same poll on a single core, where this loop is not the
     * one that runs, so this covers the builds where the probe pin belongs to a
     * separate RT side that mc_probe() does not run on. When the step ISR checks
     * the probe (ENABLE_RT_PROBE_CHECKING) neither is needed.
     * */
    mcu_probe_changed_cb();
#endif

    ipc_dotasks();
    cnc_dotasks();
  }
}
#endif

/**
 * The main loop for this build. A build that holds both sides has one loop per
 * core, so the core picks the one it runs; every other build has a single one.
 * */
void cnc_run(void)
{
#if ASSERT_IPC_HAS_NONRT() && ASSERT_IPC_RT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() != IPC_NON_RT_CORE)
  {
    cnc_run_rt();
  }
#endif
  cnc_run_nonrt();
#elif ASSERT_IPC_HAS_NONRT()
  cnc_run_nonrt();
#else
  cnc_run_rt();
#endif
}

#ifdef PIO_UNIT_TESTING
#if ASSERT_IPC_HAS_NONRT()
void cnc_unit_test_start(void)
{
  cnc_reset();
  if (cnc_unlock(false) != UNLOCK_ERROR)
  {
    cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
  }
  cnc_state_nonrt.loop_state = LOOP_RUNNING;
}
#endif

bool cnc_unit_test_run_once(void)
{
  cnc_parse_cmd();
  cnc_dotasks();

  int8_t alarm = cnc_state_nonrt.alarm;
  if (alarm > EXEC_ALARM_NOALARM)
  {
    DBGLOG("[CNC] alarm raised: %hd", alarm);
    cnc_alarm(alarm);
  }

  switch (cnc_state_nonrt.alarm)
  {
  case EXEC_ALARM_NOALARM:
    return true;
  case -EXEC_ALARM_HARD_LIMIT:
  case -EXEC_ALARM_SOFT_LIMIT:
    io_enable_steppers(~g_settings.rt.step_enable_invert);
    proto_feedback(MSG_FEEDBACK_1);
    cnc_state_nonrt.loop_state = LOOP_REQUIRE_RESET;
    return true;
  case EXEC_ALARM_EMERGENCY_STOP:
    cnc_state_nonrt.loop_state = LOOP_REQUIRE_RESET;
    return true;
  case EXEC_ALARM_SOFTRESET:
    cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
    return false;
  default:
    return !cnc_get_exec_state(EXEC_POSITION_MAYBE_LOST);
  }
}
#endif

uint8_t cnc_parse_cmd(void)
{
#ifdef ENABLE_PARSING_TIME_DEBUG
  uint32_t exec_time;
#endif
  uint8_t error = STATUS_OK;
  // process gcode commands
  if (grbl_stream_available())
  {
    // protocol_echo();
    uint8_t c = grbl_stream_peek();
    switch (c)
    {
    case OVF:
      grbl_stream_overflow_flush();
      error = STATUS_OVERFLOW;
      break;
    case EOL: // not necessary but faster to catch empty lines and windows
              // newline (CR+LF)
      grbl_stream_getc();
      break;
    default:
#ifdef ENABLE_PARSING_TIME_DEBUG
      if (!exec_time)
      {
        exec_time = mcu_millis();
      }
#endif
      error = parser_run_command();
#ifdef ENABLE_PARSING_TIME_DEBUG
      exec_time = mcu_millis() - exec_time;
      proto_info("Exec time: %lu", exec_time);
#endif
      break;
    }
    // runs any rt command in queue
    // this catches for example a ?\n situation sent by some GUI like UGS
    cnc_exec_rt_commands();
    proto_error(error);
    DBGLOG("[CNC] cmd parsed error=%hu", error);
    if (error)
    {
      itp_sync();
      mc_sync_position();
      parser_sync_position();
#ifdef ENABLE_MAIN_LOOP_MODULES
      EVENT_INVOKE(cnc_parse_cmd_error, &error);
#endif
    }
  }

  return error;
}

/**
 * The main loop pump. Both sides run it, so each part is filtered to the side
 * that owns the state it touches.
 *
 * The common parts are the IO pump and the module hook. cnc_io_dotasks()
 * filters its own hardware, and the cnc_dotasks event has no side of its own -
 * a module registers there when it does its work on the side that owns the
 * state it manipulates, exactly like the cnc_io_dotasks event.
 *
 * Everything else is the NonRT side's: the parser, planner and interpolator are
 * the producers, and the RT command queue, the interlocking check and the
 * alarms all act on NonRT state (loop_state, the stream and the protocol). The
 * RT side owns none of it, so it is compiled out on a build that has no NonRT
 * side, and skipped by the RT core of a build that holds both.
 *
 * So there is no RT-only part left here: the RT side gets the RT hardware from
 * cnc_io_dotasks() and the forwarded requests from its own tick (see
 * mcu_rtc_cb), and this function only adds the two common parts on that side.
 * */
bool cnc_dotasks(void)
{
#ifdef PIO_UNIT_TESTING
  /*
   * A deterministic test has no host timer thread. Advancing here also lets
   * parser/planner loops that yield through cnc_dotasks() make progress while
   * the Unity thread remains the sole owner of controller execution.
   */
  mcu_unit_test_advance_time(1000U);
#endif
  // run io basic tasks
  cnc_io_dotasks();

#if ASSERT_IPC_HAS_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
#if ASSERT_IPC_NONRT()
    cnc_flush_pending_rt_commands();
    if (ipc_has_fault())
    {
      cnc_raise_fatal_fault(EXEC_ALARM_RT_SYNC_FAIL);
      return false;
    }
    /**
     * The guards below read the RT side's exec state, and so does the segment
     * feed they let through - once per segment it produces. They are all asking
     * the same question, so the pass asks it once here and cnc_get_exec_state()
     * answers the rest of them from the snapshot.
     * */
    cnc_refresh_exec_state();
#endif
    cnc_exec_rt_commands(); // executes all pending realtime commands

    // let µCNC finnish startup/reset code
    if (cnc_state_nonrt.loop_state == LOOP_STARTUP_RESET)
    {
      return false;
    }

    // µCNC already in error loop. No point in sending the alarms
    if (cnc_has_alarm() || (cnc_state_nonrt.loop_state >= LOOP_FAULT))
    {
      return !cnc_get_exec_state(EXEC_KILL);
    }

    // check security interlocking for any problem
    if (!cnc_check_interlocking())
    {
      DBGLOG("[CNC] interlocking fail");
      return !cnc_get_exec_state(EXEC_INTERLOCKING_FAIL);
    }

#ifndef ENABLE_ITP_FEED_TASK
    itp_run();
#elif ASSERT_IPC_NONRT()
    /**
     * The segment feed, run where it is allowed to block.
     *
     * It runs on every pass, and not from the tick that raises the feed task.
     * The tick's period belongs to the platform - one millisecond on a board,
     * EMULATION_MS_TICK on the host emulator - while the feed has to run at the
     * interpolator's own rate: a segment is around INTERPOLATOR_DELTA_T of
     * motion, so the RT side consumes them at roughly INTERPOLATOR_FREQ per
     * second, and a single pass can only add the INTERPOLATOR_BUFFER_SIZE slots
     * the buffer has. A feed paced by a tick slower than that cannot keep up
     * and starves the RT side, which shows as the exec state flapping between
     * Run and Idle.
     *
     * The startup, alarm and interlocking guards above are the ones the tick
     * would have applied, so a request that arrives while one of them holds is
     * serviced once the loop gets past them instead of being dropped. A pass
     * with nothing to feed costs no transport traffic, so this does not spend
     * the link on an idle machine (see itp_run).
     * */
    itp_run();
#endif

#ifdef ENABLE_TOOL_PID_CONTROLLER
    // run the tool pid update
    tool_pid_update();
#endif
  }
#endif

#ifdef ENABLE_MAIN_LOOP_MODULES
  cnc_modules_dotasks();
#endif

  return !cnc_get_exec_state(EXEC_KILL);
}

void cnc_store_motion(void)
{
#ifdef ENABLE_MOTION_CONTROL_PLANNER_HIJACKING
  // set hold and wait for motion to stop
  uint16_t prevholdstate = cnc_get_exec_state(EXEC_HOLD);
  cnc_set_exec_state(EXEC_HOLD);
  while (!itp_is_empty() && cnc_get_exec_state(EXEC_RUN))
  {
    if (!cnc_dotasks())
    {
      return;
    }
  }
  // store planner and motion controll data away
  planner_store();
  mc_store();
  // reset planner and sync systems
  mc_clear(false);
  // clear the current hold state (if not set previosly)
  if (!prevholdstate)
  {
    cnc_clear_exec_state(EXEC_HOLD);
  }

#ifndef ENABLE_ITP_FEED_TASK
  cnc_lock_itp = 0;
#endif
#endif
}

void cnc_restore_motion(void)
{
#ifdef ENABLE_MOTION_CONTROL_PLANNER_HIJACKING
  // set hold and wait for motion to stop
  uint16_t prevholdstate = cnc_get_exec_state(EXEC_HOLD);
  cnc_set_exec_state(EXEC_HOLD);
  while (!itp_is_empty())
  {
    if (!cnc_dotasks())
    {
      return;
    }
  }

  // reset planner and sync systems
  mc_clear(false);

  // restore the motion controller, planner and parser
  mc_restore();
  planner_restore();
  parser_sync_position();

  // clear the current hold state
  if (!prevholdstate)
  {
    cnc_clear_exec_state(EXEC_HOLD);
  }
#ifndef ENABLE_ITP_FEED_TASK
  cnc_lock_itp = 0;
#endif
#endif
}

// this function is executed every millisecond
#ifndef DISABLE_RTC_CODE
MCU_CALLBACK void mcu_rtc_cb(uint32_t millis)
{
  mcu_isr_context_enter();

  // NEEDS REVIEW ON AVR

  // #ifndef ENABLE_RT_PROBE_CHECKING
  // 	mcu_probe_changed_cb();
  // #endif
  // #ifdef ENABLE_RT_LIMITS_CHECKING
  // 	if (!cnc_get_exec_state(EXEC_HOMING))
  // #endif
  // 		mcu_limits_changed_cb();

  // 	mcu_controls_changed_cb();
  // #if (DIN_ONCHANGE_MASK != 0 && ENCODERS < 1)
  // 	// extra call in case generic inputs are running with ISR disabled.
  // Encoders need propper ISR to work. 	mcu_inputs_changed_cb(); #endif

  /**
   * The interpolator feed task is NonRT work: it produces the segments the RT
   * side consumes.
   *
   * A build with no transport to the RT side runs it from here, at the tick's
   * rate, because that is the rate its guards want. A split build runs it from
   * the loop instead, because the tick's period belongs to the platform and the
   * feed has to run at the interpolator's own rate: the tick would starve the
   * RT side whenever its period is slower than the buffer it fills (see
   * cnc_dotasks). The task itself must not run from here on such a build
   * anyway: it blocks on that transport, and this is interrupt context on the
   * core that also runs the NonRT loop, so running it here would let it
   * interleave a request with the one that loop is already waiting on.
   * */
#if ASSERT_IPC_HAS_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
#ifdef ENABLE_ITP_FEED_TASK
#if !ASSERT_IPC_NONRT()
    if ((cnc_state_nonrt.loop_state == LOOP_RUNNING) &&
        (cnc_state_nonrt.alarm == EXEC_ALARM_NOALARM) &&
        !cnc_get_exec_state(EXEC_INTERLOCKING_FAIL))
    {
      itp_run();
    }
#endif
#endif
  }
#endif

#if ASSERT_PIN(ACTIVITY_LED)
  // this blinks aprox. once every 1024ms
  static uint32_t next_blink = 0;
  if ((next_blink - millis) > 1000)
  {
    io_toggle_output(ACTIVITY_LED);
    next_blink = millis + 1000;
  }
#endif
}
#endif

uint8_t cnc_home(void)
{
  cnc_set_exec_state(EXEC_HOMING);
  uint8_t error = kinematics_home();
// unlock expected limits
#ifdef ENABLE_MULTI_STEP_HOMING
  io_lock_limits(0);
#endif
  // sync's the motion control with the real time position
  // this flushes the homing motion before returning from error or home success
  mc_clear(false);

  // disables homing and reenables limits alarm messages
  cnc_clear_exec_state(EXEC_HOMING);

  if (error == STATUS_OK)
  {
    cnc_run_startup_blocks();
  }

#if EMULATE_GRBL_STARTUP > 2
  return STATUS_OK;
#else
  return error;
#endif
}

void cnc_alarm(int8_t code)
{
  DBGLOG("[CNC] alarm: %hd", code);
  cnc_set_exec_state(EXEC_KILL);
  cnc_stop(true);
  if (!cnc_state_nonrt.alarm || code < EXEC_ALARM_NOALARM)
  {
    cnc_state_nonrt.alarm = code;
    if (code > EXEC_ALARM_NOALARM)
    {
      if (code >= EXEC_ALARM_HOMING_FAIL_RESET &&
          code <= EXEC_ALARM_HOMING_FAIL_LIMIT_ACTIVE)
      {
        // position or homing might have been lost
        cnc_set_exec_state(EXEC_POSITION_MAYBE_LOST);
      }

      if (!mcu_in_isr_context())
      {
        proto_alarm(code);
        cnc_state_nonrt.alarm = -code;
      }
#ifdef ENABLE_MAIN_LOOP_MODULES
      if (code > 0)
      {
        EVENT_INVOKE(cnc_alarm, NULL);
      }
#endif
    }
#ifdef ENABLE_IO_ALARM_DEBUG
    proto_info("LIMITS:%hd|CONTROLS:%hd", io_alarm_limits, io_alarm_controls);
#endif
  }
}

bool cnc_has_alarm()
{
  return (cnc_get_exec_state(EXEC_KILL) ||
          (cnc_state_nonrt.alarm != EXEC_ALARM_NOALARM));
}
#if ASSERT_IPC_NONRT()
static void cnc_raise_fatal_fault(int8_t code)
{
  DBGLOG("[CNC] fatal fault: %hd", code);
  cnc_fatal_fault = code;
  cnc_state_nonrt.loop_state = LOOP_FAULT;
  cnc_alarm(code);
}
#endif

uint8_t cnc_get_alarm(void)
{
  // force interlocking check to set alarm code in case this as not yet been set
  cnc_check_interlocking();
  int8_t alarm = cnc_state_nonrt.alarm;
  return (uint8_t)((alarm > 0) ? alarm : -alarm);
}

void cnc_stop(bool toolstop)
{
#if ASSERT_IPC_NONRT()
  if (mcu_in_isr_context())
  {
    ATOMIC_FETCH_OR(&cnc_state_nonrt.stop_pending, CNC_STOP_PENDING, __ATOMIC_ACQ_REL);
    if (toolstop)
    {
      ATOMIC_FETCH_OR(&cnc_state_nonrt.stop_pending, CNC_STOP_TOOLS_PENDING, __ATOMIC_ACQ_REL);
    }
    return;
  }
#endif

  itp_stop();
  if (toolstop)
  {
    // stop tools
    itp_stop_tools();
  }

#ifdef ENABLE_MAIN_LOOP_MODULES
  EVENT_INVOKE(cnc_stop, NULL);
#endif
}

uint8_t cnc_unlock(bool force)
{
#if ASSERT_IPC_NONRT()
  // an unrecoverable fault is only cleared by a reboot
  if (cnc_fatal_fault)
  {
    DBGLOG("[CNC] unlock blocked (fatal fault)");
    return UNLOCK_ERROR;
  }
#endif

  // tries to clear alarms, door or any active hold state
  cnc_clear_exec_state(g_settings.homing_enabled
                           ? EXEC_RESET_LOCKED
                           : (EXEC_RESET_LOCKED & ~EXEC_POSITION_MAYBE_LOST));

#if EMULATE_GRBL_STARTUP <= 2
  // checks all interlocking again to check if ESTOP is still active
  cnc_check_interlocking();
#endif

  // forces to clear EXEC_POSITION_MAYBE_LOST error to allow motion after limit
  // switch trigger
  if (force)
  {
#ifndef DISABLE_SAFE_SETTINGS
    // on settins error prevent unlock until settings error is cleared
    if (!(g_settings_error & SETTINGS_READ_ERROR))
    {
#endif
      cnc_clear_exec_state_rt(EXEC_POSITION_MAYBE_LOST);
      cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
#ifndef DISABLE_SAFE_SETTINGS
    }
#endif
    io_invert_limits(((!cnc_get_exec_state(EXEC_HOMING))
                          ? 0
                          : io_get_raw_limits()));
  }
  else
  {
    cnc_check_fault_systems();
  }

  // if any alarm state is still active checks system faults
  if (cnc_get_exec_state(EXEC_ALARM) || cnc_has_alarm())
  {
    if (!cnc_get_exec_state(EXEC_KILL))
    {
#ifndef DISABLE_SAFE_SETTINGS
      // on settins error prevent unlock until settings error is cleared
      if ((g_settings_error & SETTINGS_READ_ERROR))
      {
        proto_feedback(MSG_FEEDBACK_16);
      }
#endif
      proto_feedback(MSG_FEEDBACK_2);
      DBGLOG("[CNC] unlock locked");
      return UNLOCK_LOCKED;
    }
    else
    {
      DBGLOG("[CNC] unlock error");
      return UNLOCK_ERROR;
    }
  }
  else
  {
    // on unlock any alarm caused by not having homing reference or hitting a
    // limit switch is reset at user request this must be done directly because
    // cnc_clear_exec_state will check the limit switch state all other alarm
    // flags remain active if any input is still active
    cnc_clear_exec_state_rt(EXEC_POSITION_MAYBE_LOST);
    // clears all other locking flags
    cnc_clear_exec_state(EXEC_GCODE_LOCKED | EXEC_STOPPING);
    // signals stepper enable pins

    io_set_steps(g_settings.rt.step_invert_mask);
    io_enable_steppers(g_settings.rt.step_enable_invert);
    parser_reset(false); // reset parser

    // hard reset
    // if homing not enabled run startup blocks
    if (cnc_state_nonrt.loop_state < LOOP_RUNNING && !g_settings.homing_enabled)
    {
      cnc_run_startup_blocks();
    }
  }

  DBGLOG("[CNC] unlock OK");
  return UNLOCK_OK;
}

#if ASSERT_IPC_NONRT()
/**
 * Takes the one snapshot of the RT side's exec state a pass of the loop uses.
 * The whole word is asked for, so that any mask cnc_get_exec_state() is later
 * called with is already in the snapshot.
 * */
static void cnc_refresh_exec_state(void)
{
  uint16_t statemask = EXEC_ALLACTIVE;
  ipc_exec(CNC_GET_EXEC_STATE, &statemask, sizeof(statemask),
           &cnc_state_rt_snapshot, sizeof(cnc_state_rt_snapshot));
  cnc_state_rt_snapshot_valid = true;
}

/**
 * Applies the state changes an ISR recorded. Called from the non-ISR loop,
 * before the pass takes its exec-state snapshot.
 * */
static void cnc_flush_pending_rt_commands(void)
{
  uint8_t stop = 0;
  uint16_t setmask = 0;
  uint16_t clearmask = 0;

  ATOMIC_CODEBLOCK
  {
    stop = cnc_state_nonrt.stop_pending;
    cnc_state_nonrt.stop_pending = 0;
  }

  if (stop)
  {
    cnc_stop((stop & CNC_STOP_TOOLS_PENDING) != 0);
  }

  ATOMIC_CODEBLOCK
  {
    setmask = cnc_state_nonrt.rt_state_set_pending;
    clearmask = cnc_state_nonrt.rt_state_clear_pending;
    cnc_state_nonrt.rt_state_set_pending = 0;
    cnc_state_nonrt.rt_state_clear_pending = 0;
  }

  if (setmask)
  {
    cnc_set_exec_state_rt(setmask);
  }

  if (clearmask)
  {
    cnc_clear_exec_state_rt(clearmask);
  }
}
#endif

uint16_t cnc_get_exec_state(uint16_t statemask)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    if (!cnc_state_rt_snapshot_valid && !mcu_in_isr_context())
    {
      cnc_refresh_exec_state();
    }
    return (cnc_state_rt_snapshot & statemask);
  }
#endif

#if ASSERT_IPC_RT()
  uint16_t state = ATOMIC_LOAD_N(&cnc_state_rt.exec_state, __ATOMIC_ACQUIRE);
  return (state & statemask);
#endif
}

void cnc_set_exec_state_rt(uint16_t statemask)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    /**
     * The transport can block, so an interrupt only records the change. The
     * non-ISR loop applies it before it takes the next state snapshot.
     * */
    if (mcu_in_isr_context())
    {
      ATOMIC_FETCH_OR(&cnc_state_nonrt.rt_state_set_pending, statemask, __ATOMIC_ACQ_REL);
      return;
    }

    // the snapshot has to answer for what was just asked of the RT side
    ipc_exec(CNC_SET_EXEC_STATE_RT, &statemask, sizeof(statemask), &cnc_state_rt_snapshot, sizeof(cnc_state_rt_snapshot));
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
#ifdef ENABLE_CNC_DEBUG
  uint16_t prev_exec_state = cnc_state_rt.exec_state;
#endif
  ATOMIC_FETCH_OR(&cnc_state_rt.exec_state, statemask, __ATOMIC_ACQ_REL);
#ifdef ENABLE_CNC_DEBUG
  if (cnc_state_rt.exec_state != prev_exec_state)
  {
    DBGLOG("[CNC] set mask %u exec_state: %u", statemask, cnc_state_rt.exec_state);
  }
#endif
#endif
}

void cnc_set_exec_state(uint16_t statemask)
{
  if (CHECKFLAG(statemask, EXEC_HOLD))
  {
    // ignore hold while performing homing (clears for replacement if jogging)
    if (cnc_get_exec_state(EXEC_HOMING | EXEC_JOG))
    {
      CLEARFLAG(statemask, EXEC_HOLD);
    }

    // if jog is being executed cancel it
    if (cnc_get_exec_state(EXEC_JOG))
    {
      SETFLAG(statemask, EXEC_CANCELING);
    }
  }

  // enforce hold on door
  if (CHECKFLAG(statemask, EXEC_DOOR))
  {
    SETFLAG(statemask, EXEC_HOLD);
  }

  if (CHECKFLAG(statemask, EXEC_RUN))
  {
    cnc_clear_exec_state(EXEC_RESUMING); // auto clears resuming
  }

  cnc_set_exec_state_rt(statemask);
}

void cnc_clear_exec_state_rt(uint16_t statemask)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    if (mcu_in_isr_context())
    {
      ATOMIC_FETCH_OR(&cnc_state_nonrt.rt_state_clear_pending, statemask, __ATOMIC_ACQ_REL);
      return;
    }

    // the snapshot has to answer for what was just asked of the RT side
    ipc_exec(CNC_CLEAR_EXEC_STATE_RT, &statemask, sizeof(statemask), &cnc_state_rt_snapshot, sizeof(cnc_state_rt_snapshot));
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
#ifdef ENABLE_CNC_DEBUG
  uint16_t prev_exec_state = cnc_state_rt.exec_state;
#endif
  ATOMIC_FETCH_AND(&cnc_state_rt.exec_state, ~statemask, __ATOMIC_ACQ_REL);
#ifdef ENABLE_CNC_DEBUG
  if (cnc_state_rt.exec_state != prev_exec_state)
  {
    DBGLOG("[CNC] clear mask %u exec_state: %u", statemask,
           cnc_state_rt.exec_state);
  }
#endif
#endif
}

void cnc_clear_exec_state(uint16_t statemask)
{
#ifndef DISABLE_ALL_CONTROLS
  uint8_t controls = io_get_controls();
  (void)controls;

#if ASSERT_PIN(ESTOP) & (EMULATE_GRBL_STARTUP <= 2)
  if (CHECKFLAG(controls,
                ESTOP_MASK)) // can't clear the alarm flag if ESTOP is active
  {
    CLEARFLAG(statemask, EXEC_KILL);
    // no point in continuing
    return;
  }
#endif
#if ASSERT_PIN(SAFETY_DOOR)
  if (CHECKFLAG(controls, SAFETY_DOOR_MASK)) // can't clear the door flag if
                                             // SAFETY_DOOR is active
  {
    CLEARFLAG(statemask, EXEC_DOOR | EXEC_HOLD);
  }
#endif
#if ASSERT_PIN(FHOLD)
  if (CHECKFLAG(controls,
                FHOLD_MASK)) // can't clear the hold flag if FHOLD is active
  {
    CLEARFLAG(statemask, EXEC_HOLD);
  }
#endif
#endif

  // has a pending (not cleared by user) alarm
  if (cnc_state_nonrt.alarm || g_settings.homing_enabled)
  {
    CLEARFLAG(statemask, EXEC_POSITION_MAYBE_LOST);
  }

#ifndef DISABLE_SAFE_SETTINGS
  // on settins error prevent unlock
  if (g_settings_error & SETTINGS_READ_ERROR)
  {
    CLEARFLAG(statemask, EXEC_POSITION_MAYBE_LOST);
  }
#endif

  uint8_t limits = 0;
#if (LIMITS_MASK != 0)
  limits = io_get_limits(); // can't clear the EXEC_POSITION_MAYBE_LOST is any
                            // limit is triggered
#endif
  if (g_settings.rt.hard_limits_enabled &&
      limits) // if hardlimits are enabled and limits are triggered
  {
    CLEARFLAG(statemask, EXEC_POSITION_MAYBE_LOST);
  }

  // if releasing from a HOLD state with and active delay in exec
  if (CHECKFLAG(statemask, EXEC_HOLD) && cnc_get_exec_state(EXEC_HOLD) &&
      !planner_buffer_is_empty())
  {
    cnc_set_exec_state(EXEC_RESUMING);
#if TOOL_COUNT > 0
    planner_spindle_ovr_reset();
    // updated the coolant pins
    tool_set_coolant(planner_get_coolant());
    if (!planner_buffer_is_empty())
    {
#if (DELAY_ON_RESUME_COOLANT > 0)
      if (tool_get_mode() == SPINDLE_MODE)
      {
        cnc_dwell_ms(DELAY_ON_RESUME_COOLANT * 1000);
      }
#endif
    }
    // tries to sync the tool
    // if something goes wrong the tool can reinstate the HOLD state
    itp_sync_spindle();
#if (DELAY_ON_RESUME_SPINDLE > 0)
    if ((tool_get_mode() == SPINDLE_MODE) &&
        cnc_state_nonrt.loop_state == LOOP_RUNNING)
    {
      if (!planner_buffer_is_empty())
      {
        cnc_dwell_ms(DELAY_ON_RESUME_SPINDLE * 1000);
      }
    }
#endif
#endif
  }

  cnc_clear_exec_state_rt(statemask);
}

// executes delay
void cnc_delay_ms(uint32_t milliseconds)
{
  milliseconds += mcu_millis();
  do
  {
    TASK_YIELD();
  } while (mcu_millis() < milliseconds);
}

// executes delay (resumes earlier on error)
void cnc_dwell_ms(uint32_t milliseconds)
{
  milliseconds += mcu_millis();
  do
  {
  } while ((mcu_millis() < milliseconds) && cnc_dotasks());
}

#if ASSERT_IPC_HAS_NONRT()
void cnc_reset(void)
{
  DBGLOG("[CNC] reset");
  mcu_controls_changed_cb();
  // resets all realtime command flags
  cnc_state_nonrt.rt_cmd = RT_CMD_CLEAR;
  cnc_state_nonrt.feed_ovr_cmd = RT_CMD_CLEAR;
  cnc_state_nonrt.tool_ovr_cmd = RT_CMD_CLEAR;

  cnc_set_exec_state(EXEC_RESET_LOCKED & ~EXEC_POSITION_MAYBE_LOST); // Activates all alarms, door and hold
#if EMULATE_GRBL_STARTUP <= 2
  cnc_state_nonrt.alarm = EXEC_ALARM_NOALARM;
#endif

  // clear all systems
  grbl_stream_clear();
  mc_clear(false);
  kinematics_init();
  parser_init();
  planner_init();
  mc_init();
#if ENCODERS > 0
  encoders_reset_position();
#endif
#ifdef ENABLE_MAIN_LOOP_MODULES
  EVENT_INVOKE(cnc_reset, NULL);
#endif
  grbl_stream_start_broadcast();
  proto_print(MSG_STARTUP);
}
#endif

void cnc_call_rt_command(uint8_t command)
{
  uint8_t tools_cmd;
  // executes the realtime commands
  // only reset command is executed right away
  // control commands affect the exec_state directly (Abort, hold, safety door,
  // cycle_start) the effects are then propagate in the cnc_dotasks uses macro
  // to be faster
  switch (command)
  {
  case CMD_CODE_RESET:
    SETFLAG(cnc_state_nonrt.rt_cmd, RT_CMD_RESET);
    break;
  case CMD_CODE_JOG_CANCEL:
    if (cnc_get_exec_state(EXEC_JOG))
    {
      SETFLAG(cnc_state_nonrt.rt_cmd, RT_CMD_JOG_CANCEL);
      cnc_set_exec_state(EXEC_CANCELING);
    }
    break;
  case CMD_CODE_FEED_HOLD:
    cnc_set_exec_state(EXEC_HOLD);
    break;
  case CMD_CODE_REPORT:
    SETFLAG(cnc_state_nonrt.rt_cmd, RT_CMD_REPORT);
    break;
  case CMD_CODE_CYCLE_START:
    if (!cnc_get_exec_state(EXEC_RUN))
    {
      SETFLAG(cnc_state_nonrt.rt_cmd,
              RT_CMD_CYCLE_START); // tries to clear hold if possible
    }
    break;
#if ASSERT_PIN(SAFETY_DOOR)
  case CMD_CODE_SAFETY_DOOR:
    cnc_set_exec_state((EXEC_HOLD | EXEC_DOOR));
    SETFLAG(cnc_state_nonrt.rt_cmd, RT_CMD_DOOR_CHANGED);
    break;
#endif
  default:
    if (command >= CMD_CODE_FEED_100 && command <= CMD_CODE_RAPIDFEED_OVR2)
    {
      cnc_state_nonrt.feed_ovr_cmd = (1 << (command - CMD_CODE_FEED_100));
      break;
    }

    tools_cmd = cnc_state_nonrt.tool_ovr_cmd;

    if (command >= CMD_CODE_SPINDLE_100 && command <= CMD_CODE_SPINDLE_TOGGLE)
    {
      tools_cmd &= RTCMD_COOLANT_MASK;
      tools_cmd |= (1 << (command - CMD_CODE_SPINDLE_100));
    }

#ifdef ENABLE_COOLANT
    if (command >= CMD_CODE_COOL_FLD_TOGGLE &&
        command <= CMD_CODE_COOL_MST_TOGGLE)
    {
      tools_cmd &= RTCMD_SPINDLE_MASK;
      tools_cmd |=
          (RT_CMD_COOL_FLD_TOGGLE << (command - CMD_CODE_COOL_FLD_TOGGLE));
    }
#endif
    cnc_state_nonrt.tool_ovr_cmd = tools_cmd;
  }
}

// Executes pending realtime commands
// Realtime commands are split in to 3 groups
//   -operation commands
//   -feed override commands
//   -tools override commands
// All active flags will be executed by MSB order (higher first)
// If two flags have different effects on the same attribute the one with the
// LSB will run last and overwrite the other
void cnc_exec_rt_commands(void)
{
  bool update_tools = false;

  // executes feeds override rt commands
  uint8_t command = RT_CMD_CLEAR; // copies realtime flags states
  ATOMIC_CODEBLOCK
  {
    command = cnc_state_nonrt.rt_cmd;
    cnc_state_nonrt.rt_cmd = RT_CMD_CLEAR;
  }

#if STATUS_AUTOMATIC_REPORT_INTERVAL >= 100
  static uint32_t next_auto_report = STATUS_AUTOMATIC_REPORT_INTERVAL;
  uint32_t current_time = mcu_millis();
  if (next_auto_report < current_time)
  {
    next_auto_report = current_time + STATUS_AUTOMATIC_REPORT_INTERVAL;
    command |= RT_CMD_REPORT;
  }
#endif

  if (command)
  {
    DBGLOG("[CNC] rt_cmd: %hu", command);

    if (CHECKFLAG(command, RT_CMD_RESET))
    {
      if (cnc_get_exec_state(EXEC_HOMING))
      {
        cnc_alarm(EXEC_ALARM_HOMING_FAIL_RESET);
        return;
      }

      if (cnc_get_exec_state(EXEC_RUN))
      {
        cnc_alarm(EXEC_ALARM_ABORT_CYCLE);
        return;
      }

      cnc_alarm(EXEC_ALARM_SOFTRESET);
      cnc_state_nonrt.loop_state = LOOP_STARTUP_RESET;
      return;
    }

#if ASSERT_PIN(SAFETY_DOOR)
    if (CHECKFLAG(command, RT_CMD_DOOR_CHANGED))
    {
      if (CHECKFLAG(io_get_controls(), SAFETY_DOOR_MASK))
        proto_feedback(MSG_FEEDBACK_6);
      itp_stop_tools();
#ifdef ENABLE_SAFETY_DOOR_PARKING
      cnc_park();
#endif
    }
#endif

    if (CHECKFLAG(command, RT_CMD_JOG_CANCEL))
    {
      while (grbl_stream_available())
      {
        char c = grbl_stream_getc();
        if (c == EOL)
        {
          proto_error(STATUS_JOG_CANCELED);
        }
      }
    }

    if (CHECKFLAG(command, RT_CMD_CYCLE_START))
    {
#ifdef ENABLE_SAFETY_DOOR_PARKING
      bool is_door = !!cnc_get_exec_state(EXEC_DOOR);
#endif
      cnc_clear_exec_state(EXEC_HOLD);
#ifdef ENABLE_SAFETY_DOOR_PARKING
      // if door was cleared succesfully
      if (cnc_get_exec_state(EXEC_DOOR))
      {
        cnc_unpark();
      }
#endif
      cnc_clear_exec_state(EXEC_DOOR);
    }

    if (CHECKFLAG(command, RT_CMD_REPORT))
    {
      proto_status();
    }
  }

  // let µCNC finnish startup/reset code
  if (cnc_state_nonrt.loop_state == LOOP_STARTUP_RESET)
  {
    return;
  }

  // executes feeds override rt commands
  command = cnc_state_nonrt.feed_ovr_cmd; // copies realtime flags states
  if (command)
  {
    DBGLOG("[CNC] feed_ovr: %hu", command);
    cnc_state_nonrt.feed_ovr_cmd = RT_CMD_CLEAR; // clears command flags
    uint8_t ovr = g_planner_state.feed_override;
    switch (command & RTCMD_NORMAL_MASK)
    {
    case RT_CMD_FEED_100:
      planner_feed_ovr(100);
      break;
    case RT_CMD_FEED_INC_COARSE:
      planner_feed_ovr(ovr + FEED_OVR_COARSE);
      break;
    case RT_CMD_FEED_DEC_COARSE:
      planner_feed_ovr(ovr - FEED_OVR_COARSE);
      break;
    case RT_CMD_FEED_INC_FINE:
      planner_feed_ovr(ovr + FEED_OVR_FINE);
      break;
    case RT_CMD_FEED_DEC_FINE:
      planner_feed_ovr(ovr - FEED_OVR_FINE);
      break;
    }

    switch (command & RTCMD_RAPID_MASK)
    {
    case RT_CMD_RAPIDFEED_100:
      planner_rapid_feed_ovr(100);
      break;
    case RT_CMD_RAPIDFEED_OVR1:
      planner_rapid_feed_ovr(RAPID_FEED_OVR1);
      break;
    case RT_CMD_RAPIDFEED_OVR2:
      planner_rapid_feed_ovr(RAPID_FEED_OVR2);
      break;
    }
  }

  // executes tools override rt commands
  command = cnc_state_nonrt.tool_ovr_cmd; // copies realtime flags states
  if (command)
  {
    DBGLOG("[CNC] tool_ovr: %hu", command);
    cnc_state_nonrt.tool_ovr_cmd = RT_CMD_CLEAR; // clears command flags
#if TOOL_COUNT > 0
    uint16_t ovr = g_planner_state.spindle_speed_override;
    update_tools = true;
    switch (command & RTCMD_SPINDLE_MASK)
    {
    case RT_CMD_SPINDLE_100:
      planner_spindle_ovr(100);
      break;
    case RT_CMD_SPINDLE_INC_COARSE:
      planner_spindle_ovr(ovr + SPINDLE_OVR_COARSE);
      break;
    case RT_CMD_SPINDLE_DEC_COARSE:
      planner_spindle_ovr(ovr - SPINDLE_OVR_COARSE);
      break;
    case RT_CMD_SPINDLE_INC_FINE:
      planner_spindle_ovr(ovr + SPINDLE_OVR_FINE);
      break;
    case RT_CMD_SPINDLE_DEC_FINE:
      planner_spindle_ovr(ovr - SPINDLE_OVR_FINE);
      break;
    case RT_CMD_SPINDLE_TOGGLE:
      planner_spindle_ovr_toggle();
      break;
    }
#endif

#ifdef ENABLE_COOLANT
    switch (command & RTCMD_COOLANT_MASK)
    {
#if TOOL_COUNT > 0
    case RT_CMD_COOL_FLD_TOGGLE:
#ifndef M7_SAME_AS_M8
    case RT_CMD_COOL_MST_TOGGLE:
#endif
      if (!cnc_get_exec_state(EXEC_ALARM)) // if no alarm is active
      {
        if (command == RT_CMD_COOL_FLD_TOGGLE)
        {
          planner_coolant_ovr_toggle(COOLANT_MASK);
        }
#ifndef M7_SAME_AS_M8
        if (command == RT_CMD_COOL_MST_TOGGLE)
        {
          planner_coolant_ovr_toggle(MIST_MASK);
        }
#endif
      }
      break;
#endif
    }
#endif

    if (update_tools)
    {
      itp_update();
      if ((tool_get_mode() == SPINDLE_MODE) ||
          (itp_is_empty() && planner_buffer_is_empty()))
      {
        itp_sync_spindle();
      }
    }
  }
}

void cnc_check_fault_systems(void)
{
  uint8_t inputs = 0;
  (void)inputs;
#ifdef CONTROLS_MASK
  inputs = io_get_controls();
#endif
#if ASSERT_PIN(ESTOP) & (EMULATE_GRBL_STARTUP <= 2)
  if (CHECKFLAG(inputs, ESTOP_MASK)) // fault on emergency stop
  {
    proto_feedback(MSG_FEEDBACK_12);
  }
#endif
#if ASSERT_PIN(SAFETY_DOOR)
  if (CHECKFLAG(inputs, SAFETY_DOOR_MASK)) // fault on safety door
  {
    proto_feedback(MSG_FEEDBACK_6);
  }
#endif
#if (LIMITS_MASK != 0)
  if (g_settings.rt.hard_limits_enabled) // fault on limits
  {
    inputs = io_get_limits();
    if (CHECKFLAG(inputs, LIMITS_MASK))
    {
      proto_feedback(MSG_FEEDBACK_7);
    }
  }
#endif
#if EMULATE_GRBL_STARTUP <= 2
  if (cnc_get_exec_state(EXEC_KILL))
  {
    switch (cnc_state_nonrt.alarm)
    {
    case EXEC_ALARM_SOFTRESET:
    case EXEC_ALARM_NOALARM:
      break;
    default:
      proto_feedback(MSG_FEEDBACK_1);
      break;
    }
  }
#endif
#ifndef DISABLE_SAFE_SETTINGS
  if ((g_settings_error & SETTINGS_READ_ERROR))
  {
    cnc_set_exec_state(EXEC_POSITION_MAYBE_LOST);
  }
#endif
}

bool cnc_check_interlocking(void)
{
  // check all flags, update states and perform actions

  // an existing KILL condition can be due to:
  // - ESTOP trigger
  // - soft reset command
  // - any cnc_alarm call
  if (cnc_get_exec_state(EXEC_KILL))
  {
#if ASSERT_PIN(ESTOP) & (EMULATE_GRBL_STARTUP <= 2)
    // the emergency stop is pressed.
    if (io_get_controls() & ESTOP_MASK)
    {
      cnc_alarm(EXEC_ALARM_EMERGENCY_STOP);
      return false;
    }
#endif
    // something caused the motion to stop abruptly
    if (cnc_get_exec_state(EXEC_POSITION_MAYBE_LOST))
    {
      cnc_alarm(EXEC_ALARM_ABORT_CYCLE);
    }

    cnc_stop(true);
    return false;
  }

  // an HALT condition or a limit switch was triggered
  // this can be due to any abrupt stop while in motion
  if (cnc_get_exec_state(EXEC_LIMITS))
  {
    if (!cnc_get_exec_state(
            EXEC_HOMING)) // if a motion is being performed allow trigger the
                          // limit switch alarm
    {
#if EMULATE_GRBL_STARTUP <= 2
      if (cnc_get_exec_state(EXEC_POSITION_MAYBE_LOST))
      {
        cnc_alarm(EXEC_ALARM_HARD_LIMIT);
      }
      else
      {
        cnc_alarm(EXEC_ALARM_HARD_LIMIT_NOMOTION);
      }
#else
      cnc_alarm(EXEC_ALARM_HARD_LIMIT);
#endif
    }

    return false;
  }

#if ASSERT_PIN(SAFETY_DOOR)
  // the safety door condition is active
  if (cnc_get_exec_state(EXEC_DOOR))
  {
    // door opened during a homing cycle exit with alarm
    if (cnc_get_exec_state(EXEC_HOMING))
    {
      cnc_alarm(EXEC_ALARM_HOMING_FAIL_DOOR);
      return false;
    }
  }
#endif

  // motion stopped
  if (!cnc_get_exec_state(EXEC_RUNNING) && itp_is_empty() &&
      cnc_get_exec_state(EXEC_SPECIAL_MOTIONS))
  {
    bool flush_motion = cnc_get_exec_state(EXEC_CANCELING);
    if (flush_motion || planner_buffer_is_empty())
    {
#if ASSERT_PIN(SAFETY_DOOR)
      if (cnc_get_exec_state(EXEC_DOOR))
        cnc_stop(true); // stop motion
      else
#endif
        cnc_stop(false); // stop motion

      if (flush_motion)
      {
        mc_clear(true);
        parser_sync_position();
        // flush all pending commands and motions
        mc_flush_pending_motion();
        // homing will be cleared inside homing cycle
        cnc_clear_exec_state((EXEC_JOG | EXEC_HOMING | EXEC_PROBING));
      }
      cnc_clear_exec_state(EXEC_JOG | EXEC_CANCELING);
    }
  }

  if (cnc_get_exec_state(EXEC_RUN))
  {
    cnc_clear_exec_state(EXEC_RESUMING);
  }

  return true;
}

/**
 * The IO task pump. Both sides run it, so each part is filtered to the side
 * that owns the hardware it touches.
 *
 * mcu_dotasks() pumps the HAL ports. On a build that holds both sides that is
 * the NonRT core's job, but a build that only holds the RT side still owns the
 * port its IPC transport runs on, and that port is fed by this pump. Without it
 * the HAL receive queue is never filled and the port is never serviced at all.
 *
 * The input callbacks are filtered by the pins they read, not by what they do
 * with the result. Limits, probe and the generic inputs (with the encoders) are
 * RT hardware. The control pins - emergency stop, safety door, feed hold and
 * cycle start - drive the gcode program flow, so they stay on the NonRT side,
 * which is why io_get_controls() has no ipc seam of its own.
 *
 * The module event is common: it has no side of its own, because a module
 * registers there when it does its IO work on the side that owns the pins it
 * manipulates.
 * */
static void cnc_io_dotasks(void)
{
#if !ASSERT_IPC_HAS_NONRT()
  // an RT only side has no NonRT core to pump the port it owns
  mcu_dotasks();
#else
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    // run internal mcu tasks (USB and communications)
    mcu_dotasks();
  }
#endif

#ifdef ENABLE_MAIN_LOOP_MODULES
  /**
   * Fired on every side that runs this pump, so a module built on generic pins
   * gets it wherever its pins are. The listener list is the build's, so a
   * listener that only works on one side has to filter itself.
   *
   * This sits outside the two blocks below on purpose: on a single core, and on
   * a build that holds both sides, both blocks run, so the event would fire
   * twice per call.
   * */
  EVENT_INVOKE(cnc_io_dotasks, NULL);
#endif

#if ASSERT_IPC_RT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() != IPC_NON_RT_CORE)
#endif
  {
#if IC74HC595_COUNT > 0 || IC74HC165_COUNT > 0
    io_extended_pins_update(); // update extended IO
#endif

    mcu_limits_changed_cb();

#if (DIN_ONCHANGE_MASK != 0 && ENCODERS < 1)
    // extra call in case generic inputs are running with ISR disabled. Encoders
    // need propper ISR to work.
    mcu_inputs_changed_cb();
#endif
  }
#endif

#if ASSERT_IPC_HAS_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    mcu_controls_changed_cb();

#ifdef ENABLE_STEPPERS_DISABLE_TIMEOUT
    static uint32_t stepper_timeout = 0;

    if (g_settings.step_disable_timeout)
    {
      // is idle check the timeout
      if (cnc_get_exec_state(EXEC_ALLACTIVE) == EXEC_IDLE)
      {
        if (stepper_timeout < mcu_millis())
        {
          io_enable_steppers(
              ~g_settings
                   .rt.step_enable_invert); // disables steppers after idle timeout
          stepper_timeout = UINT32_MAX;
        }
      }
      else
      {
        stepper_timeout = mcu_millis() + g_settings.step_disable_timeout;
      }
    }
#endif

#if defined(ENABLE_SOCKETS)
    sockets_dotasks();
#endif
  }
#endif
}

#ifdef ENABLE_MULTILINE_STARTUP_BLOCKS
bool g_is_multilineblock;
#endif
void cnc_run_startup_blocks(void)
{
  DBGLOG("[CNC] run startup blocks");
  for (uint8_t i = 0; i < STARTUP_BLOCKS_COUNT; i++)
  {
    itp_sync();
    uint16_t address = STARTUP_BLOCK_ADDRESS_OFFSET(i);
    if (settings_check_startup_gcode(address))
    {
#ifdef ENABLE_MULTILINE_STARTUP_BLOCKS
      uint8_t c = EOL;
      do
      {
#endif
        grbl_stream_eeprom(address, false);
        cnc_parse_cmd();
#ifdef ENABLE_MULTILINE_STARTUP_BLOCKS
        do
        {
          c = mcu_eeprom_getc(address++);
          if (c == '|')
          {
            grbl_stream_start_broadcast();
            proto_putc('>');
            break;
          }
        } while (c != EOL);
      } while (c != EOL);
#endif
    }
  }

  // reset streams
  grbl_stream_change(NULL);
}

uint8_t cnc_get_status(void)
{
  if (cnc_has_alarm())
  {
    return EXEC_STATUS_ALARM;
  }

  if (cnc_get_exec_state(EXEC_POSITION_MAYBE_LOST))
  {
    return ((!cnc_get_exec_state(EXEC_HOMING)) ? EXEC_STATUS_LOCKED
                                               : EXEC_STATUS_HOMING);
  }

  if (mc_get_checkmode())
  {
    return EXEC_STATUS_CHECK;
  }

  uint16_t state = cnc_get_exec_state(EXEC_ALLACTIVE);

  if (state & EXEC_LIMITS)
  {
    return ((!cnc_get_exec_state(EXEC_HOMING)) ? EXEC_STATUS_ALARM
                                               : EXEC_STATUS_HOMING);
  }

#if ASSERT_PIN(SAFETY_DOOR)
  if (state & EXEC_DOOR)
  {
    uint8_t controls = io_get_controls();
    if (state & EXEC_RUN)
    {
      return EXEC_STATUS_DOOR_OPENED_PAUSING;
    }
    else if (CHECKFLAG(controls, SAFETY_DOOR_MASK))
    {
      return EXEC_STATUS_DOOR_OPENED;
    }
    else
    {
      return ((state & EXEC_RUNNING) ? EXEC_STATUS_DOOR_CLOSED_RESUMING
                                     : EXEC_STATUS_DOOR_CLOSED);
    }
  }

#endif

  if (state & EXEC_HOMING)
  {
    return EXEC_STATUS_HOMING;
  }

  // always return probing (even while doing the controlled stop after probe
  // sucess)
  if (state & EXEC_PROBING)
  {
    return EXEC_STATUS_PROBING;
  }

  if (state & EXEC_HOLD)
  {
    if ((state & EXEC_RUN))
    {
      return EXEC_STATUS_HOLD_PENDING;
    }
#ifdef ENABLE_EXTRA_GRBL_STATES
    if (state & EXEC_RESUMING)
    {
      return EXEC_STATUS_HOLD_RESUMING;
    }
#endif
    return EXEC_STATUS_HOLD;
  }

  if (state & EXEC_JOG)
  {
    return EXEC_STATUS_JOGGING;
  }

  if (state & EXEC_RUNNING)
  {
    return EXEC_STATUS_RUNNING;
  }

  if (state & EXEC_DWELL)
  {
    return EXEC_STATUS_DWELL;
  }

  return EXEC_STATUS_IDLE;
}
