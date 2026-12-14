/**
 *       Name: interpolator.c
 *       Description: Implementation of a linear acceleration interpolator for
 *  µCNC. The linear acceleration interpolator generates step profiles with
 *  constant acceleration.
 *
 *       Copyright: Copyright (c) João Martins
 *       Author: João Martins
 *       Date: 13/10/2019
 *
 *       µCNC is free software: you can redistribute it and/or modify
 *       it under the terms of the GNU General Public License as published by
 *       the Free Software Foundation, either version 3 of the License, or
 *       (at your option) any later version. Please see
 *  <http://www.gnu.org/licenses/>
 *
 *       µCNC is distributed WITHOUT ANY WARRANTY;
 *       Also without the implied warranty of MERCHANTABILITY or FITNESS FOR A
 *  PARTICULAR PURPOSE. See the	GNU General Public License for more details.
 */

#include "../cnc.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef ENABLE_ITP_DEBUG
#define DBGLOG DBGMSG
#else
#define DBGLOG(fmt, ...) ((void)0)
#endif

#ifndef INTERPOLATOR_BUFFER_SIZE
#define INTERPOLATOR_BUFFER_SIZE 5 // number of windows in the buffer
#endif

#define INTERPOLATOR_DELTA_T (1.0f / INTERPOLATOR_FREQ)
// determines the size of the maximum riemann sample that can be performed
// taking in acount the maximum allowable step rate
#define INTERPOLATOR_DELTA_CONST_T        \
  (MIN((1.0f / INTERPOLATOR_BUFFER_SIZE), \
       ((float)(0xFFFF >> DSS_MAX_OVERSAMPLING) / (float)F_STEP_MAX)))
#define INTERPOLATOR_FREQ_CONST (1.0f / INTERPOLATOR_DELTA_CONST_T)

// circular buffers
// creates new type PULSE_BLOCK_BUFFER
static itp_block_t itp_blk_data[INTERPOLATOR_BUFFER_SIZE];
static uint8_t itp_blk_data_write;

static itp_segment_t itp_sgm_data[INTERPOLATOR_BUFFER_SIZE];
static volatile uint8_t itp_sgm_data_write;
static volatile uint8_t itp_sgm_data_read;
// static buffer_t itp_sgm_buffer;

static planner_block_t *itp_cur_plan_block;

// keeps track of the machine realtime position
static int32_t itp_rt_step_pos[STEPPER_COUNT];
// flag to force the interpolator to recalc entry and exit limit position of acceleration/deacceleration curves
#define ITP_NO_UPDATE 0
#define ITP_UPDATE_SEGM 1
#define ITP_UPDATE_STEP_CLOCK 2
static volatile uint8_t itp_needs_update;
#if DSS_MAX_OVERSAMPLING > 0
// stores the previous dss setting used by the interpolator
static uint8_t prev_dss;
#endif
static int16_t prev_spindle;
// pointer to the segment being executed
static itp_segment_t *itp_rt_sgm;
#ifdef ENABLE_MULTI_STEP_HOMING
static volatile uint8_t itp_step_lock;
#endif

// this is global accessible lock that can put the whole itp ISR on hold
// (including next step generation)
static bool itp_isr_stop;
// multithread synchronization
#ifdef MCU_HAS_RTOS
static DECL_MUTEX(itp_mutex);
#else
static volatile uint8_t itp_mutex;
#endif
// set by itp_init(). itp_run() must never be reached before it is set
static bool itp_initialized;

/**
 * Whether the segment buffer is full, as the last answer said.
 *
 * Only the NonRT side writes the buffer and only the RT side reads it, so a
 * buffer the RT side reported as not full stays not full until this side adds
 * to it: the level can only fall on its own. That is what lets a push carry the
 * answer back and save the round trip a question of its own would cost (see
 * itp_push_sgm and itp_run).
 * */
static bool itp_sgm_full;

#ifdef ENABLE_RT_SYNC_MOTIONS
// deprecated with new hooks
// volatile int32_t itp_sync_step_counter;
static uint8_t itp_block_mode;
static volatile uint8_t itp_block_counter;
void itp_set_block_mode(uint8_t mode) { itp_block_mode = mode; }

void itp_inc_block_id(void) { itp_block_counter++; }

void itp_update_feed(float step_frequency)
{
  planner_block_t *p = planner_get_block();
  p->feed_sqr = step_frequency * step_frequency;
  // A feed change during a constant speed segment would otherwise keep the
  // old step ISR rate because the recalculated segment has no profile change
  // and therefore no ITP_UPDATE_ISR. Force the next generated segment to
  // reload the timer with the new feed.
  SETFLAG(itp_needs_update, ITP_UPDATE_SEGM | ITP_UPDATE_STEP_CLOCK);

  /**
   * DO NOT UPDATE STEPS ALREADY ON THE OUTPUT BUFFER
   */

  // for (uint8_t i = 0; i < INTERPOLATOR_BUFFER_SIZE; i++)
  // {
  // 	uint16_t ticks, presc;
  // 	float upfeed = step_frequency * (1 << (itp_sgm_data[i].dss_level));
  // 	itp_step_rate_convert(upfeed, &ticks, &presc);
  // 	itp_sgm_data[i].timer_counter = ticks;
  // 	itp_sgm_data[i].timer_prescaller = presc;
  // 	// mark for update
  // 	itp_sgm_data[i].flags |= ITP_UPDATE_ISR;
  // }
}

bool itp_sync_ready(void)
{
  ATOMIC_CODEBLOCK
  {
    if (itp_rt_sgm)
    {
      return ((itp_rt_sgm->flags & (ITP_SYNC | ITP_CONST)) ==
              (ITP_SYNC | ITP_CONST));
    }
  }

  return false;
}

// CREATE_HOOK(itp_rt_pre_stepbits);
CREATE_HOOK(itp_rt_stepbits);
#endif

static void itp_sgm_buffer_read(void);
static void itp_sgm_buffer_write(void);
FORCEINLINE static bool itp_sgm_is_full(void);
FORCEINLINE static bool itp_sgm_is_empty(void);
/*FORCEINLINE*/ static void itp_sgm_clear(void);
FORCEINLINE static void itp_blk_buffer_write(void);
static void itp_blk_clear(void);
// FORCEINLINE static void itp_nomotion(uint8_t type, uint16_t delay);

/*
        Interpolator segment buffer functions
*/
static void itp_sgm_buffer_read(void)
{
  uint8_t read;

  read = itp_sgm_data_read;
  if (read == itp_sgm_data_write)
  {
    return;
  }

  if (++read == INTERPOLATOR_BUFFER_SIZE)
  {
    read = 0;
  }

  itp_sgm_data_read = read;
}

static void itp_sgm_buffer_write(void)
{
  uint8_t write;

  write = itp_sgm_data_write;

  if (++write == INTERPOLATOR_BUFFER_SIZE)
  {
    write = 0;
  }

  if (itp_sgm_data_read != write)
  {
    itp_sgm_data_write = write;
  }
}

static bool itp_sgm_is_full(void)
{
  uint8_t write, read;

  write = itp_sgm_data_write;
  read = itp_sgm_data_read;

  if (++write == INTERPOLATOR_BUFFER_SIZE)
  {
    write = 0;
  }
  return (write == read);
}

static bool itp_sgm_is_empty(void)
{
  return (itp_sgm_data_read == itp_sgm_data_write);
}

static void itp_sgm_clear(void)
{
  itp_sgm_data_write = 0;
  itp_sgm_data_read = 0;
  // an empty buffer is not a full one
  itp_sgm_full = false;
  // resets the sgm pointer and stored dss
  itp_rt_sgm = NULL;
#if DSS_MAX_OVERSAMPLING > 0
  prev_dss = 0;
#endif
  prev_spindle = 0;
  memset(itp_sgm_data, 0, sizeof(itp_sgm_data));
}

static void itp_blk_buffer_write(void)
{
  // curcular always. No need to control override
  if (++itp_blk_data_write == INTERPOLATOR_BUFFER_SIZE)
  {
    itp_blk_data_write = 0;
  }
}

static void itp_blk_clear(void)
{
  itp_cur_plan_block = NULL;
  itp_blk_data_write = 0;
  memset(itp_blk_data, 0, sizeof(itp_blk_data));
}

static itp_block_t *itp_get_blk()
{
  return &itp_blk_data[itp_blk_data_write];
}

void itp_push_blk(itp_block_t *blk)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_PUSH_BLK, blk, sizeof(itp_block_t), NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  itp_block_t *itp_blk = itp_get_blk();
  memcpy(itp_blk, blk, sizeof(itp_block_t));
#endif
}

void itp_push_sgm(bool advance_block, itp_segment_t *sgm)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    /**
     * The trailing block pointer is architecture dependent and is filled in by
     * the RT side, so it is left out of the transmitted payload.
     *
     * The reply reports whether the buffer is full once the segment is in it,
     * which is the answer the feed loop would otherwise have to ask for with a
     * request of its own (see itp_run). It defaults to full so that a reply
     * that does not carry it - an RT side built before this - costs an extra
     * pass rather than a buffer overrun.
     * */
    uint8_t payload[1 + offsetof(itp_segment_t, block)];
    uint8_t full = 1;
    payload[0] = (uint8_t)advance_block;
    memcpy(&payload[1], sgm, offsetof(itp_segment_t, block));
    ipc_exec(ITP_PUSH_SGM, payload, sizeof(payload), &full, sizeof(full));
    itp_sgm_full = (full != 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  itp_block_t *itp_blk = itp_get_blk();
#if ASSERT_IPC_HAS_NONRT()
  // The NonRT wrote this segment into the shared ring, but the trailing block
  // pointer is not part of the IPC payload (its size is architecture
  // dependent). Attach the RT-local block to the ring slot the ISR executes;
  // sgm itself points at the IPC payload, not at that slot.
  memcpy(&itp_sgm_data[itp_sgm_data_write].block, &itp_blk, sizeof(itp_blk));
#else
  sgm->block = itp_blk;
  memcpy(&itp_sgm_data[itp_sgm_data_write], sgm, sizeof(itp_segment_t));
#endif
  // pushes a new segment to the execution queue
  if (advance_block)
  {
    itp_blk_buffer_write();
  }
  itp_sgm_buffer_write();
  // the same answer the RT side sends over the transport (see above)
  itp_sgm_full = itp_sgm_is_full();
#endif
}

void itp_step_rate_convert(float frequency, uint16_t *ticks,
                           uint16_t *prescaller)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    uint16_t response[2];
    ipc_exec(ITP_STEP_RATE_CONVERT, &frequency, sizeof(frequency), response,
             sizeof(response));
    *ticks = response[0];
    *prescaller = response[1];
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  mcu_freq_to_clocks(frequency, ticks, prescaller);
#endif
}

/*
        Interpolator functions
*/
// declares functions called by the stepper ISR
void itp_init(void)
{
#ifdef FORCE_GLOBALS_TO_0
  // resets buffers
  memset(itp_rt_step_pos, 0, sizeof(itp_rt_step_pos));
  memset(itp_blk_data, 0, sizeof(itp_blk_data));
  memset(itp_sgm_data, 0, sizeof(itp_sgm_data));
  itp_rt_sgm = NULL;
#ifdef ENABLE_MULTI_STEP_HOMING
  itp_step_lock = 0;
#endif
  itp_needs_update = ITP_NO_UPDATE;
#if DSS_MAX_OVERSAMPLING > 0
  prev_dss = 0;
#endif
  itp_isr_stop = false;
#endif

  prev_spindle = 0;
#ifdef MCU_HAS_RTOS
  BIN_SEMPH_INIT(itp_mutex, BIN_SEMPH_UNLOCKED);
#endif
  /**
   * Clear the buffers directly instead of through itp_clear(). That one is the
   * ipc seam and would forward the request to the RT side, but each side is
   * clearing its own copy here.
   */
  itp_blk_clear();
  itp_sgm_clear();
  itp_initialized = true;
}

#if S_CURVE_ACCELERATION_LEVEL != 0
// evals the point in a s-curve function
// receives a value between 0 and 1
// outputs a value along a curve according to the scale
static float s_curve_function(float pt)
{
#if S_CURVE_ACCELERATION_LEVEL == 5
  return 0.5 * (tanh(6 * pt - 3) + 1);
#elif S_CURVE_ACCELERATION_LEVEL == 4
  // from this
  // https://forum.duet3d.com/topic/4802/6th-order-jerk-controlled-motion-planning/95
  float pt_sqr = fast_flt_pow2(pt);
  float k = 3.0f * (pt_sqr - 2.5f * pt) + 5.0f;
  k = fast_flt_mul2(k) * pt_sqr * pt;
  return k;
#elif S_CURVE_ACCELERATION_LEVEL == 3
  // from this https://en.wikipedia.org/wiki/Sigmoid_function
  pt -= 0.5f;
  // optimized fast inverse aproximation
  float k = (0.15f + ABS(pt));
  int32_t *i = (int32_t *)&k;
  *i = 0x7EEF1AA0 - *i;
  k = (0.65f * pt * k + 0.5f);
  return CLAMP(0, k, 1);
#elif S_CURVE_ACCELERATION_LEVEL == 2
  // from this https://en.wikipedia.org/wiki/Sigmoid_function
  pt -= 0.5f;
  // optimized fast inverse aproximation
  float k = (0.25f + ABS(pt));
  int32_t *i = (int32_t *)&k;
  *i = 0x7EEF1AA0 - *i;
  k = (0.75f * pt * k + 0.5f);
  return CLAMP(0, k, 1);
#elif S_CURVE_ACCELERATION_LEVEL == 1
  // from this https://en.wikipedia.org/wiki/Sigmoid_function
  pt -= 0.5f;
  // optimized fast inverse aproximation
  float k = (0.5f + ABS(pt));
  int32_t *i = (int32_t *)&k;
  *i = 0x7EEF1AA0 - *i;
  k = (pt * k + 0.5f);
  return CLAMP(0, k, 1);
#elif S_CURVE_ACCELERATION_LEVEL == -1
  float k, pt_sqr;
  int32_t *i;
  switch (g_settings.s_curve_profile)
  {
  case 1:
    // from this https://en.wikipedia.org/wiki/Sigmoid_function
    pt -= 0.5f;
    // optimized fast inverse aproximation
    k = (0.5f + ABS(pt));
    i = (int32_t *)&k;
    *i = 0x7EEF1AA0 - *i;
    k = (pt * k + 0.5f);
    return CLAMP(0, k, 1);
  case 2:
    // from this https://en.wikipedia.org/wiki/Sigmoid_function
    pt -= 0.5f;
    // optimized fast inverse aproximation
    k = (0.25f + ABS(pt));
    i = (int32_t *)&k;
    *i = 0x7EEF1AA0 - *i;
    k = (0.75f * pt * k + 0.5f);
    return CLAMP(0, k, 1);
  case 3:
    // from this https://en.wikipedia.org/wiki/Sigmoid_function
    pt -= 0.5f;
    // optimized fast inverse aproximation
    k = (0.15f + ABS(pt));
    i = (int32_t *)&k;
    *i = 0x7EEF1AA0 - *i;
    k = (0.65f * pt * k + 0.5f);
    return CLAMP(0, k, 1);
  case 4:
    // from this
    // https://forum.duet3d.com/topic/4802/6th-order-jerk-controlled-motion-planning/95
    pt_sqr = fast_flt_pow2(pt);
    k = 3.0f * (pt_sqr - 2.5f * pt) + 5.0f;
    k = fast_flt_mul2(k) * pt_sqr * pt;
    return k;
  case 5:
    return 0.5 * (tanh(6 * pt - 3) + 1);
  default:
    // defaults to linear
    return pt;
  }
#endif
}
#endif

FORCEINLINE static uint8_t itp_get_linact_dirs(uint8_t mask)
{
  switch (mask)
  {
  case 1:
    return LINACT0_IO_MASK;
  case 2:
    return LINACT1_IO_MASK;
  case 4:
    return LINACT2_IO_MASK;
  case 8:
    return LINACT3_IO_MASK;
  case 16:
    return LINACT4_IO_MASK;
  case 32:
    return LINACT5_IO_MASK;
  }

  return 0;
}

void itp_unlock(bool *lock)
{
#ifdef MCU_HAS_RTOS
  BIN_SEMPH_UNLOCK(itp_mutex);
#else
  itp_mutex = 0;
#endif
}

void itp_run(void)
{
  /**
   * itp_run() must never be reached before itp_init().
   *
   * On RTOS targets the mutex taken below would still be NULL and taking it
   * faults, so the mistake is already loud there. On the other targets
   * itp_mutex is a plain uint8_t that starts at 0 - unlocked - and every other
   * interpolator static starts at 0 too, so a missing itp_init() is completely
   * silent: the buffers never drain and motion just never completes. Trap so
   * that every target fails the way the RTOS ones already do, instead of
   * stalling.
   */
  if (!itp_initialized)
  {
    DBGLOG("[ITP] itp_run called before itp_init");
    return;
  }

  // conversion vars
  static uint32_t accel_until = 0;
  static uint32_t deaccel_from = 0;
  static float junction_speed = 0;
  static float feed_convert = 0;
  static float partial_distance = 0;
  static float t_acc_integrator = 0;
  static float t_deac_integrator = 0;
#ifdef ENABLE_RT_SYNC_MOTIONS
  static bool flushing_block;
  static uint8_t block_counter;
#endif
#if S_CURVE_ACCELERATION_LEVEL != 0
  static float acc_step = 0;
  static float acc_step_acum = 0;
  static float acc_scale = 0;
  static float acc_init_speed = 0;

  static float deac_step = 0;
  static float deac_step_acum = 0;
  static float deac_scale = 0;

#endif

#ifdef MCU_HAS_RTOS
  // access exclusive mutex
  if (!BIN_SEMPH_TRYLOCK(itp_mutex))
  {
    return;
  }
#else
  if (itp_mutex)
  {
    return;
  }
  itp_mutex = 1;
#endif

  bool release_mutex __attribute__((__cleanup__(itp_unlock), unused));
  planner_block_t *block = itp_cur_plan_block;
  itp_segment_t *sgm = NULL;

  /**
   * Nothing to feed: no block being sliced and none waiting in the planner.
   *
   * The buffer can still hold segments the RT side has not been told to run - a
   * stop leaves them there - and only the RT side can start them, so the start
   * is still asked for while the RT side is not running. That question is
   * answered from the exec state snapshot, so a pass with nothing to feed costs
   * no transport traffic while the machine is moving, which is what lets the
   * feed run on every pass of the loop.
   * */
  if ((itp_cur_plan_block == NULL) && planner_buffer_is_empty())
  {
    if (!cnc_get_exec_state(EXEC_RUN))
    {
      itp_start(false);
    }
    return;
  }

  itp_sgm_full = itp_is_full();

  // creates segments and fills the buffer
  while (!itp_sgm_full)
  {
    if (cnc_get_exec_state(EXEC_ALARM))
    {
      // on any active alarm exits
      return;
    }

    // no planner blocks has beed processed or last planner block was fully
    // processed
    if (itp_cur_plan_block == NULL)
    {
      // planner is empty or interpolator block buffer full. Nothing to be done
      // itp block will never be full if itp segment is not full
      if (planner_buffer_is_empty() /* || itp_blk_is_full()*/)
      {
        break;
      }

      // get the first block in the planner
      block = planner_get_block();
      itp_cur_plan_block = block;
      DBGLOG("[ITP] new block main=%hu steps=%lu", block->main_stepper,
             (unsigned long)block->steps[block->main_stepper]);
      // clear the data block
      itp_block_t new_itp_block = {0};
      // memset(itp_blk, 0, sizeof(itp_block_t));
#ifdef GCODE_PROCESS_LINE_NUMBERS
      new_itp_block.line = block->line;
#endif

      // reset dirbits
      new_itp_block.dirbits = 0;
      step_t total_steps = block->steps[block->main_stepper];
      new_itp_block.total_steps = total_steps << 1;

      feed_convert = block->feed_conversion;
      for (uint8_t i = 0; i < STEPPER_COUNT; i++)
      {
        uint8_t mask = (1 << i);
        // convert from motion block direction bits to LINACT bit mask
        new_itp_block.dirbits |= itp_get_linact_dirs(block->dirbits & mask);
        new_itp_block.errors[i] = total_steps;
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
        if (!block->steps[i])
        {
          new_itp_block.idle_steppers |= (1 << i);
        }
        else
#endif
        {
          new_itp_block.steps[i] = block->steps[i] << 1;
        }
      }

      itp_push_blk(&new_itp_block);

      // flags block for recalculation of speeds
      SETFLAG(itp_needs_update, ITP_UPDATE_SEGM);

#ifdef ENABLE_RT_SYNC_MOTIONS
      flushing_block = false;
#endif

#ifdef ENABLE_ITP_FEED_TASK
      // force break to allow ISR to exit and release CPU to main loop
      break;
#endif
    }

#ifdef ENABLE_PLANNER_MODULES
    planner_itp_pre_output();
#endif

#ifdef ENABLE_RT_SYNC_MOTIONS
    uint8_t bmode = itp_block_mode;
    if ((tool_get_mode() & EMBROIDERY_MODE) && bmode)
    {
      if (!flushing_block && block_counter == itp_block_counter)
      {

        // previous block not finnished and not signaled to continue
        break;
      }
    }
    switch (bmode)
    {
    case ITP_BLOCK_SINGLE:
      block_counter = itp_block_counter;
      break;
    case ITP_BLOCK_BURST:
      block_counter++;
      break;
    }
    flushing_block = true;
#endif

    uint32_t remaining_steps = block->steps[block->main_stepper];

    sgm = &itp_sgm_data[itp_sgm_data_write];

    // clear the data segment
    memset(sgm, 0, sizeof(itp_segment_t));

    float current_speed = fast_flt_sqrt(block->entry_feed_sqr);

    // if an hold is active forces to deaccelerate
    if (cnc_get_exec_state(EXEC_STOPPING))
    {
      // forces deacceleration by overriding the profile juntion points
      accel_until = remaining_steps;
      deaccel_from = remaining_steps;
      t_deac_integrator = INTERPOLATOR_DELTA_T;
      SETFLAG(itp_needs_update, ITP_UPDATE_SEGM);
    }
    else if (CHECKFLAG(itp_needs_update, ITP_UPDATE_SEGM)) // forces recalculation of acceleration and deacceleration profiles
    {
      CLEARFLAG(itp_needs_update, ITP_UPDATE_SEGM);
      float exit_speed_sqr = planner_get_block_exit_speed_sqr();
      float junction_speed_sqr = planner_get_block_top_speed(exit_speed_sqr);

      junction_speed = fast_flt_sqrt(junction_speed_sqr);
      float accel_inv = fast_flt_inv(block->acceleration);

      accel_until = remaining_steps;
      deaccel_from = 0;
      if (junction_speed_sqr != block->entry_feed_sqr)
      {
        float accel_dist =
            ABS(junction_speed_sqr - block->entry_feed_sqr) * accel_inv;
        accel_dist = fast_flt_div2(accel_dist);
        accel_until -= floorf(accel_dist);
        float t = ABS(junction_speed - current_speed);
#if S_CURVE_ACCELERATION_LEVEL != 0
        acc_scale = t;
        acc_step_acum = 0;
        acc_init_speed = current_speed;
#endif
        t *= accel_inv;

        if (t > INTERPOLATOR_DELTA_T)
        {
          // slice up time in an integral number of periods (half with positive
          // jerk and half with negative)
          float slices_inv = fast_flt_inv(floorf(INTERPOLATOR_FREQ * t));
          t_acc_integrator = t * slices_inv;
#if S_CURVE_ACCELERATION_LEVEL != 0
          acc_step = slices_inv;
#endif
          if ((junction_speed_sqr < block->entry_feed_sqr))
          {
            t_acc_integrator = -t_acc_integrator;
          }
        }
        else
        {
          accel_until = remaining_steps;
        }
      }

      // if entry speed already a junction speed updates it.
      if (accel_until == remaining_steps)
      {
        block->entry_feed_sqr = junction_speed_sqr;
        current_speed = junction_speed;
      }

      if (junction_speed_sqr > exit_speed_sqr)
      {
        float deaccel_dist = (junction_speed_sqr - exit_speed_sqr) * accel_inv;
        deaccel_dist = fast_flt_div2(deaccel_dist);
        deaccel_from = floorf(deaccel_dist);
        // same as before t can be calculated using the normal ramp equation
        float t = ABS(junction_speed - fast_flt_sqrt(exit_speed_sqr));
#if S_CURVE_ACCELERATION_LEVEL != 0
        deac_scale = t;
        deac_step_acum = 0;
#endif
        t *= accel_inv;

        if (t > INTERPOLATOR_DELTA_T)
        {
          // slice up time in an integral number of periods (half with positive
          // jerk and half with negative)
          float slices_inv = fast_flt_inv(floorf(INTERPOLATOR_FREQ * t));
          t_deac_integrator = t * slices_inv;
          if (t_deac_integrator < 0.00001f)
          {
            t_deac_integrator = 0.0001f;
          }

#if S_CURVE_ACCELERATION_LEVEL != 0
          deac_step = slices_inv;
#endif
        }
        else
        {
          deaccel_from = 0;
        }
      }

#ifdef ENABLE_ITP_FEED_TASK
      // force break to allow ISR to exit and release CPU to main loop
      break;
#endif
    }

    float speed_change;
    float profile_steps_limit;
    float integrator;
    // acceleration profile
    if (remaining_steps > accel_until)
    {
      /*
              computes the traveled distance within a fixed amount of time
              this time is the reverse integrator frequency
         (INTERPOLATOR_DELTA_T) for constant acceleration or deceleration the
         traveled distance will be equal to the same distance traveled at a
         constant speed given that constant_speed = 0.5 * (final_speed -
         initial_speed) + initial_speed where (final_speed - initial_speed) =
         acceleration * INTERPOLATOR_DELTA_T;
      */
      integrator = t_acc_integrator;
#if S_CURVE_ACCELERATION_LEVEL != 0
      float acum = acc_step_acum;
      acum += acc_step;
      acc_step_acum = MIN(acum, 0.999f);
      float new_speed = acc_scale * s_curve_function(acum) + acc_init_speed;
      new_speed = (integrator >= 0) ? (new_speed + acc_init_speed)
                                    : (acc_init_speed - new_speed);
      speed_change = new_speed - current_speed;
#else
      speed_change = integrator * block->acceleration;
#endif

      profile_steps_limit = accel_until;
      sgm->flags =
          (ITP_UPDATE_ISR | ((integrator >= 0) ? ITP_ACCEL : ITP_DEACCEL));
      integrator =
          ABS(integrator); // ensure the integrator is a positive time slice
    }
    else if (remaining_steps > deaccel_from)
    {
      // constant speed segment
      speed_change = 0;
      profile_steps_limit = deaccel_from;
      integrator = INTERPOLATOR_DELTA_T;
      sgm->flags = (remaining_steps == accel_until)
                       ? (ITP_UPDATE_ISR | ITP_CONST)
                       : ITP_CONST;
    }
    else
    {
      integrator = t_deac_integrator;
#if S_CURVE_ACCELERATION_LEVEL != 0
      float acum = deac_step_acum;
      acum += deac_step;
      deac_step_acum = MIN(acum, 0.999f);
      float new_speed = junction_speed - deac_scale * s_curve_function(acum);
      speed_change = new_speed - current_speed;
#else
      speed_change = -(integrator * block->acceleration);
#endif
      profile_steps_limit = 0;
      sgm->flags = ITP_UPDATE_ISR | ITP_DEACCEL;
    }

    // update speed at the end of segment
    if (speed_change)
    {
      block->entry_feed_sqr =
          MAX(0, fast_flt_pow2((current_speed + speed_change)));
    }

    /*
            common calculations for all three profiles (accel, constant and
       deaccel)
    */
    uint16_t segm_steps;
    speed_change = fast_flt_div2(speed_change);
    current_speed += speed_change;

    if (current_speed > 0)
    {
      partial_distance += current_speed * integrator;
      // computes how many steps it will perform at this speed and frame window
      segm_steps = (uint16_t)MAX(0, roundf(partial_distance));
    }
    else
    {
      // speed can't be negative
      block->entry_feed_sqr = 0;

      if (cnc_get_exec_state(EXEC_STOPPING))
      {
        break;
      }

      // flush remaining steps
      segm_steps = (uint16_t)remaining_steps;
      current_speed = -speed_change;
    }

    // computes how many steps it will perform at this speed and frame window
    partial_distance -= segm_steps;

    DBGLOG("[ITP] sgm flags=%hu steps=%u remaining=%lu speed=%.3f", sgm->flags,
           segm_steps, (unsigned long)remaining_steps, current_speed);

    // if computed steps exceed the remaining steps for the motion shortens the
    // distance
    if (segm_steps > (remaining_steps - profile_steps_limit))
    {
      segm_steps = (uint16_t)(remaining_steps - profile_steps_limit);
    }

    // The DSS (Dynamic Step Spread) algorithm reduces stepper vibration by
    // spreading step distribution at lower speads. This is done by oversampling
    // the Bresenham line algorithm by multiple factors of 2. This way stepping
    // actions fire in different moments in order to reduce vibration caused by
    // the stepper internal mechanics. This works in a similar way to Grbl's
    // AMASS but has a modified implementation to minimize the processing
    // penalty on the ISR and also take less static memory. DSS never loads the
    // step generating ISR with a frequency above half of the absolute maximum
    // frequency
    float max_step_rate = 1000000.f / g_settings.max_step_rate;
#if (DSS_MAX_OVERSAMPLING != 0)
    float dss_speed = MAX(INTERPOLATOR_FREQ, current_speed);
    uint8_t dss = 0;
#ifdef ENABLE_PLASMA_THC
    // plasma THC forces DSS to always be enabled at level 1 at least
    if (tool_get_mode() == PLASMA_THC_MODE)
    {
      dss_speed = fast_flt_mul2(dss_speed);
      // clamp top speed
      current_speed = fast_flt_mul2(current_speed);
      current_speed = MIN(current_speed, max_step_rate);
      dss = 1;
    }
#endif
    while (dss_speed < DSS_CUTOFF_FREQ && dss < DSS_MAX_OVERSAMPLING &&
           segm_steps)
    {
      dss_speed = fast_flt_mul2(dss_speed);
      dss++;
    }

    if (dss != prev_dss)
    {
      sgm->flags = ITP_UPDATE_ISR;
    }
    sgm->next_dss = dss - prev_dss;
    prev_dss = dss;
#ifdef ENABLE_RT_SYNC_MOTIONS
    sgm->dss_level = dss;
#endif

    // completes the segment information (step speed, steps) and updates the
    // block
    sgm->remaining_steps = segm_steps << dss;
    dss_speed = MIN(dss_speed, max_step_rate);
    {
      // sgm is packed: timer_counter sits at an odd offset, so it may not be
      // handed to a function as a uint16_t*. Convert into aligned locals and
      // store back through the packed struct.
      uint16_t ticks;
      uint16_t prescaller;
      itp_step_rate_convert(dss_speed, &ticks, &prescaller);
      sgm->timer_counter = ticks;
      sgm->timer_prescaller = prescaller;
    }
#else
    sgm->remaining_steps = segm_steps;
    current_speed = MIN(current_speed, max_step_rate);
    {
      uint16_t ticks;
      uint16_t prescaller;
      itp_step_rate_convert(MAX(INTERPOLATOR_FREQ, current_speed), &ticks,
                            &prescaller);
      sgm->timer_counter = ticks;
      sgm->timer_prescaller = prescaller;
    }
#endif
#ifdef ENABLE_RT_SYNC_MOTIONS
    // Make sure a feed change that lands on a constant speed segment still
    // reloads the step ISR with the new timer value.
    if (CHECKFLAG(itp_needs_update, ITP_UPDATE_STEP_CLOCK))
    {
      sgm->flags |= ITP_UPDATE_ISR;
      CLEARFLAG(itp_needs_update, ITP_UPDATE_STEP_CLOCK);
    }
#endif
    sgm->feed = current_speed * feed_convert;
#if TOOL_COUNT > 0
#ifdef ENABLE_LATHE
    if (tool_get_mode() == SPINDLE_MODE)
    {
      int16_t spindle_speed = planner_get_spindle_speed(1);
      if ((prev_spindle != spindle_speed))
      {
        prev_spindle = spindle_speed;
        sgm->flags |= ITP_UPDATE_TOOL;
      }

      sgm->spindle = spindle_speed;
    }
#endif
#if defined(ENABLE_LASER_PWM) || defined(ENABLE_EMBROIDERY)
    // calculates dynamic laser power
    if (tool_get_mode() & PWM_VARPOWER_MODE)
    {
      float top_speed_inv = fast_flt_invsqrt(block->feed_sqr);
      int16_t newspindle =
          planner_get_spindle_speed(MIN(1, current_speed * top_speed_inv));

      if ((prev_spindle != newspindle))
      {
        prev_spindle = newspindle;
        sgm->flags |= ITP_UPDATE_TOOL;
      }

      sgm->spindle = newspindle;
    }
#endif
#ifdef ENABLE_LASER_PPI
    if (tool_get_mode() & (PPI_VARPOWER_MODE | PPI_MODE))
    {
      int16_t newspindle;
      if (tool_get_mode() & PPI_VARPOWER_MODE)
      {
        float new_s = (float)ABS(planner_get_spindle_speed(1));
        new_s /= (float)g_settings.rt.spindle_max_rpm;
        if (tool_get_mode() & PPI_MODE)
        {
          float blend = g_settings.laser_ppi_mixmode_uswidth;
          new_s = (new_s * blend) + (1.0f - blend);
        }

        newspindle = (int16_t)((float)g_settings.laser_ppi_uswidth * new_s);
        sgm->spindle = newspindle;
      }
      else
      {
        newspindle = g_settings.laser_ppi_uswidth;
        sgm->spindle = newspindle;
      }

      if ((prev_spindle != (int16_t)newspindle) && newspindle)
      {
        prev_spindle = (int16_t)newspindle;
        sgm->flags |= ITP_UPDATE_TOOL;
      }
    }
#endif
#endif
    remaining_steps -= segm_steps;

    if (remaining_steps == accel_until &&
        !cnc_get_exec_state(EXEC_STOPPING)) // resets float additions error
    {
      block->entry_feed_sqr = fast_flt_pow2(junction_speed);
    }

    block->steps[block->main_stepper] = remaining_steps;

#ifdef ENABLE_RT_SYNC_MOTIONS
    // checks for synched motion
    if (block->planner_flags.bit.synched)
    {
      sgm->flags |= ITP_SYNC;
    }
#endif

    // overwrites previous values
#ifdef ENABLE_BACKLASH_COMPENSATION
    if (block->planner_flags.bit.backlash_comp)
    {
      sgm->flags |= ITP_BACKLASH;
    }
#endif

#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
    sgm->main_stepper = 255;
#if (DSS_MAX_OVERSAMPLING != 0)
    if (prev_dss == 0)
#endif
      sgm->main_stepper = block->main_stepper;
#endif

    if (!remaining_steps)
    {
      itp_cur_plan_block = NULL;
      planner_discard_block(); // discards planner block
#if (DSS_MAX_OVERSAMPLING != 0)
      prev_dss = 0; // resets the DSS
#endif
    }

    // finally write the segment
    itp_push_sgm(!remaining_steps, sgm);
  }
#if TOOL_COUNT > 0
  // updated the coolant pins
  tool_set_coolant(planner_get_coolant());
#endif

#ifdef ENABLE_ITP_DEBUG
  static uint8_t prev_sgm_write, prev_sgm_read;
  if ((prev_sgm_write != itp_sgm_data_write) ||
      (prev_sgm_read != itp_sgm_data_read))
    DBGLOG("[ITP] buffer sgm=%u/%u", itp_sgm_data_write, itp_sgm_data_read);
#endif

// starts the step isr if is stopped and there are segments to execute
#if ASSERT_IPC_NONRT()
  /**
   * Only the RT side can start its ISR, and it does nothing when it is already
   * running, so the request is only sent while the exec state snapshot says it
   * is not. That is what keeps a running machine from paying a request per pass
   * of the feed loop for a start it does not need.
   * */
  if (!cnc_get_exec_state(EXEC_RUN))
#endif
  {
#ifdef ENABLE_RT_SYNC_MOTIONS
    bool start_is_synched =
        (!itp_sgm_is_empty())
            ? ((itp_sgm_data[itp_sgm_data_read].flags & ITP_SYNC) != 0)
            : false;
    // starts the step isr if is stopped and there are segments to execute
    itp_start(start_is_synched);
#else
    itp_start(false);
#endif
  }
}

void itp_update(void)
{
  // flags executing block for update
  SETFLAG(itp_needs_update, ITP_UPDATE_SEGM);
}

MCU_CALLBACK void itp_stop(void)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_STOP, NULL, 0, NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  // safer to make the stoping condition block
  ATOMIC_CODEBLOCK
  {
    uint16_t state = cnc_get_exec_state(EXEC_ALLACTIVE);

    // any stop command while running triggers an HALT alarm
    if (state & EXEC_RUN)
    {
      cnc_set_exec_state(EXEC_POSITION_MAYBE_LOST);
    }

    itp_isr_stop = true;
  }

#if TOOL_COUNT > 0
  // stop tool (if not spindle - spindle should continue)
  if (tool_get_mode() != SPINDLE_MODE)
  {
    tool_set_speed(0);
  }
#endif
#endif
}

void itp_stop_tools(void) { tool_stop(); }

void itp_clear(void)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_CLEAR, NULL, 0, NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
#ifdef MCU_HAS_RTOS
  // access exclusive mutex
  BIN_SEMPH_LOCK(itp_mutex);
#else
  while (itp_mutex)
    ;
  itp_mutex = 1;
#endif
  itp_blk_clear();
  itp_sgm_clear();
#ifdef MCU_HAS_RTOS
  BIN_SEMPH_UNLOCK(itp_mutex);
#else
  itp_mutex = 0;
#endif
#endif
}

void itp_get_rt_position(int32_t *position)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_GET_RT_POSITION, NULL, 0, position, sizeof(itp_rt_step_pos));
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  ATOMIC_CODEBLOCK
  {
    memcpy(position, itp_rt_step_pos, sizeof(itp_rt_step_pos));
  }
#endif
}

void itp_sync_rt_position(int32_t *position)
{
#if ASSERT_IPC_NONRT()

#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_SYNC_RT_POSITION, position, sizeof(itp_rt_step_pos), NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  ATOMIC_CODEBLOCK
  {
    memcpy(itp_rt_step_pos, position, sizeof(itp_rt_step_pos));
  }
#endif
}

int32_t itp_get_rt_position_index(int8_t index)
{
  ATOMIC_CODEBLOCK { return itp_rt_step_pos[index]; }

  return 0;
}

void itp_reset_rt_position(float *origin)
{
  int32_t steps[STEPPER_COUNT];

  if (!g_settings.homing_enabled)
  {
    memset(origin, 0, (sizeof(float) * AXIS_COUNT));
  }
  // the coordinates to steps conversion is done here, on the NonRT side, so that
  // the RT side does not need step_per_mm (nor the kinematics) to reset its
  // position
  kinematics_coordinates_to_steps(origin, steps);

#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    itp_reset_rt_position_t packet;
    memcpy(packet.steps, steps, sizeof(steps));
#if STEPPERS_ENCODERS_MASK != 0
    memcpy(packet.origin, origin, sizeof(packet.origin));
#endif
    ipc_exec(ITP_RESET_RT_POSITION, &packet, sizeof(packet), NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if !ASSERT_IPC_NONRT()
  itp_set_rt_position(steps, origin);
#endif
}

void itp_set_rt_position(int32_t *steps, float *origin)
{
  ATOMIC_CODEBLOCK
  {
    memcpy(itp_rt_step_pos, steps, sizeof(itp_rt_step_pos));
  }

#if STEPPERS_ENCODERS_MASK != 0
  encoders_itp_reset_rt_position(origin);
#endif
}

float itp_get_rt_feed(void)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    float feed = 0;
    ipc_exec(ITP_GET_RT_FEED, NULL, 0, &feed, sizeof(feed));
    return feed;
  }
#endif

#if ASSERT_IPC_RT()
  float feed = 0;
  if (!cnc_get_exec_state(EXEC_RUN))
  {
    return feed;
  }

  if (!itp_sgm_is_empty())
  {
    feed = itp_sgm_data[itp_sgm_data_read].feed;
  }

  return feed;
#endif
}

bool itp_is_empty(void) { return (itp_sgm_is_empty() && (itp_rt_sgm == NULL)); }

// flushes all motions from all systems (planner or interpolator)
// used to make a sync motion
uint8_t itp_sync(void)
{
  while (!itp_is_empty() || !planner_buffer_is_empty())
  {
    if (!cnc_dotasks())
    {
      // if (cnc_get_exec_state(EXEC_HOMING_HIT) == EXEC_HOMING_HIT)
      // {
      // 	break;
      // }
      DBGLOG("[ITP] sync failed");
      return STATUS_CRITICAL_FAIL;
    }
  }

  return STATUS_OK;
}

// sync spindle in a stopped motion
void itp_sync_spindle(void)
{
#if TOOL_COUNT > 0
  tool_set_speed(planner_get_spindle_speed(0));
#endif
}

#ifdef ENABLE_MULTI_STEP_HOMING
void itp_lock_stepper(uint8_t lockmask) { itp_step_lock = lockmask; }
#endif

#ifdef GCODE_PROCESS_LINE_NUMBERS
uint32_t itp_get_rt_line_number(void)
{
  return ((itp_sgm_data[itp_sgm_data_read].block != NULL)
              ? itp_sgm_data[itp_sgm_data_read].block->line
              : 0);
}
#endif

// always fires after pulse
MCU_CALLBACK void mcu_step_reset_cb(void)
{
  // always resets all stepper pins
  io_set_steps(g_settings.rt.step_invert_mask);

  if (itp_isr_stop)
  {
    mcu_stop_itp_isr();
    itp_isr_stop = false;
    cnc_clear_exec_state(EXEC_RUN);
    DBGLOG("[ITP] ISR stopped");
  }
}

#ifdef ENABLE_RT_SYNC_MOTIONS
#ifndef DISABLE_RT_STEP_PREVENT_CONDITION
itp_rt_step_prevent_t itp_rt_step_prevent_cb;
#endif
#endif

MCU_CALLBACK void mcu_step_cb(void)
{
  mcu_isr_context_enter();
  static uint8_t stepbits = 0;

#ifdef ENABLE_RT_SYNC_MOTIONS
#ifndef DISABLE_RT_STEP_PREVENT_CONDITION
  if (RT_STEP_PREVENT_CONDITION)
  {
    return;
  }
#endif
#endif

  uint8_t new_stepbits = stepbits;

  // outputs steps
  io_toggle_steps(new_stepbits);
  stepbits = 0;
  // starts the step reset timeout
  mcu_start_step_reset_timeout();

#ifdef ENABLE_RT_PROBE_CHECKING
  // check if probe was hit on probing motions
  mcu_probe_changed_cb();
#endif
#ifdef ENABLE_RT_LIMITS_CHECKING
  // check limits on homing motions
  // if not homing it will do regular checks elsewere
  if (cnc_get_exec_state(EXEC_HOMING))
  {
    mcu_limits_changed_cb();
    if (cnc_get_exec_state(EXEC_LIMITS))
    {
      return;
    }
  }
#endif

  if (itp_rt_sgm != NULL)
  {
#ifdef ENABLE_RT_SYNC_MOTIONS
    // triggers hook for RT sync motions (like laser PPI, Plasma THC and others)
    if (new_stepbits && itp_rt_sgm)
    {
      HOOK_INVOKE(itp_rt_stepbits, new_stepbits, itp_rt_sgm->flags);
    }
#endif

    // no step remaining discards current segment
    if (!itp_rt_sgm->remaining_steps)
    {
      itp_rt_sgm->block = NULL;
      itp_rt_sgm = NULL;
      itp_sgm_buffer_read();
    }
  }

  // if buffer empty loads one
  if (itp_rt_sgm == NULL)
  {
    // if buffer is not empty
    if (!itp_sgm_is_empty())
    {
      // loads a new segment
      itp_rt_sgm = &itp_sgm_data[itp_sgm_data_read];
      // cnc_set_exec_state(EXEC_RUN);
      if (itp_rt_sgm->block != NULL)
      {
#if (DSS_MAX_OVERSAMPLING != 0)
        if (itp_rt_sgm->next_dss != 0)
        {
          uint8_t dss;
          if (itp_rt_sgm->next_dss > 0)
          {
            dss = itp_rt_sgm->next_dss;
            itp_rt_sgm->block->total_steps <<= dss;
#if (STEPPER_COUNT > 0)
            itp_rt_sgm->block->errors[0] <<= dss;
#endif
#if (STEPPER_COUNT > 1)
            itp_rt_sgm->block->errors[1] <<= dss;
#endif
#if (STEPPER_COUNT > 2)
            itp_rt_sgm->block->errors[2] <<= dss;
#endif
#if (STEPPER_COUNT > 3)
            itp_rt_sgm->block->errors[3] <<= dss;
#endif
#if (STEPPER_COUNT > 4)
            itp_rt_sgm->block->errors[4] <<= dss;
#endif
#if (STEPPER_COUNT > 5)
            itp_rt_sgm->block->errors[5] <<= dss;
#endif
          }
          else
          {
            dss = -itp_rt_sgm->next_dss;
            itp_rt_sgm->block->total_steps >>= dss;
#if (STEPPER_COUNT > 0)
            itp_rt_sgm->block->errors[0] >>= dss;
#endif
#if (STEPPER_COUNT > 1)
            itp_rt_sgm->block->errors[1] >>= dss;
#endif
#if (STEPPER_COUNT > 2)
            itp_rt_sgm->block->errors[2] >>= dss;
#endif
#if (STEPPER_COUNT > 3)
            itp_rt_sgm->block->errors[3] >>= dss;
#endif
#if (STEPPER_COUNT > 4)
            itp_rt_sgm->block->errors[4] >>= dss;
#endif
#if (STEPPER_COUNT > 5)
            itp_rt_sgm->block->errors[5] >>= dss;
#endif
          }
        }
#endif
        // set dir pins for current
        io_set_dirs(itp_rt_sgm->block->dirbits);

        // updates the next segment speed and tool
        if (itp_rt_sgm->flags & ITP_UPDATE)
        {
          if (itp_rt_sgm->flags & ITP_UPDATE_ISR)
          {
            mcu_change_itp_isr(itp_rt_sgm->timer_counter,
                               itp_rt_sgm->timer_prescaller);
          }

#if TOOL_COUNT > 0
          if (itp_rt_sgm->flags & ITP_UPDATE_TOOL)
          {
            tool_set_speed(itp_rt_sgm->spindle);
          }
#endif
          itp_rt_sgm->flags &= ~(ITP_UPDATE);
        }
      }
    }
    else
    {
      cnc_clear_exec_state(EXEC_RUN); // this naturally clears the RUN flag. Any
                                      // other ISR stop does not clear the flag.
      itp_stop();                     // the buffer is empty. The ISR can stop
      return;
    }
  }

  new_stepbits = 0;

  // steps remaining starts calc next step bits
  if (itp_rt_sgm->remaining_steps)
  {
    if (itp_rt_sgm->block != NULL)
    {
      uint8_t dirs = itp_rt_sgm->block->dirbits;
#ifdef ENABLE_BACKLASH_COMPENSATION
      bool is_backlash = ((itp_rt_sgm->flags & ITP_BACKLASH) != 0);
#endif
// prepares the next step bits mask
#if (STEPPER_COUNT > 0)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 0)
      {
        new_stepbits |= LINACT0_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT0_IO_MASK) ? (--itp_rt_step_pos[0])
                                   : (++itp_rt_step_pos[0]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 0)))
#endif
      {
        itp_rt_sgm->block->errors[0] += itp_rt_sgm->block->steps[0];
        if (itp_rt_sgm->block->errors[0] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[0] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT0_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT0_IO_MASK) ? (--itp_rt_step_pos[0])
                                     : (++itp_rt_step_pos[0]);
        }
      }
#endif
#if (STEPPER_COUNT > 1)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 1)
      {
        new_stepbits |= LINACT1_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT1_IO_MASK) ? (--itp_rt_step_pos[1])
                                   : (++itp_rt_step_pos[1]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 1)))
#endif
      {
        itp_rt_sgm->block->errors[1] += itp_rt_sgm->block->steps[1];
        if (itp_rt_sgm->block->errors[1] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[1] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT1_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT1_IO_MASK) ? (--itp_rt_step_pos[1])
                                     : (++itp_rt_step_pos[1]);
        }
      }
#endif
#if (STEPPER_COUNT > 2)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 2)
      {
        new_stepbits |= LINACT2_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT2_IO_MASK) ? (--itp_rt_step_pos[2])
                                   : (++itp_rt_step_pos[2]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 2)))
#endif
      {
        itp_rt_sgm->block->errors[2] += itp_rt_sgm->block->steps[2];
        if (itp_rt_sgm->block->errors[2] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[2] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT2_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT2_IO_MASK) ? (--itp_rt_step_pos[2])
                                     : (++itp_rt_step_pos[2]);
        }
      }
#endif
#if (STEPPER_COUNT > 3)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 3)
      {
        new_stepbits |= LINACT3_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT3_IO_MASK) ? (--itp_rt_step_pos[3])
                                   : (++itp_rt_step_pos[3]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 3)))
#endif
      {
        itp_rt_sgm->block->errors[3] += itp_rt_sgm->block->steps[3];
        if (itp_rt_sgm->block->errors[3] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[3] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT3_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT3_IO_MASK) ? (--itp_rt_step_pos[3])
                                     : (++itp_rt_step_pos[3]);
        }
      }
#endif
#if (STEPPER_COUNT > 4)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 4)
      {
        new_stepbits |= LINACT4_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT4_IO_MASK) ? (--itp_rt_step_pos[4])
                                   : (++itp_rt_step_pos[4]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 4)))
#endif
      {
        itp_rt_sgm->block->errors[4] += itp_rt_sgm->block->steps[4];
        if (itp_rt_sgm->block->errors[4] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[4] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT4_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT4_IO_MASK) ? (--itp_rt_step_pos[4])
                                     : (++itp_rt_step_pos[4]);
        }
      }
#endif
#if (STEPPER_COUNT > 5)
#ifndef DISABLE_ITP_STEP_GEN_OPTIMIZATIONS
      if (itp_rt_sgm->main_stepper == 5)
      {
        new_stepbits |= LINACT5_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
        // if backlash don't update the rt position
        if (!is_backlash)
#endif
          (dirs & LINACT5_IO_MASK) ? (--itp_rt_step_pos[5])
                                   : (++itp_rt_step_pos[5]);
      }
      else if (!(itp_rt_sgm->block->idle_steppers & (1 << 5)))
#endif
      {
        itp_rt_sgm->block->errors[5] += itp_rt_sgm->block->steps[5];
        if (itp_rt_sgm->block->errors[5] > itp_rt_sgm->block->total_steps)
        {
          itp_rt_sgm->block->errors[5] -= itp_rt_sgm->block->total_steps;
          new_stepbits |= LINACT5_IO_MASK;
#ifdef ENABLE_BACKLASH_COMPENSATION
          // if backlash don't update the rt position
          if (!is_backlash)
#endif
            (dirs & LINACT5_IO_MASK) ? (--itp_rt_step_pos[5])
                                     : (++itp_rt_step_pos[5]);
        }
      }
#endif
    }

    // no step remaining discards current segment
    --itp_rt_sgm->remaining_steps;
  }

#ifdef ENABLE_MULTI_STEP_HOMING
  stepbits = (new_stepbits & ~itp_step_lock);
#else
  stepbits = new_stepbits;
#endif
}

void itp_start(bool is_synched)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    ipc_exec(ITP_START, &is_synched, sizeof(is_synched), NULL, 0);
#if ASSERT_IPC_MULTICORE()
    return;
#endif
  }
#endif

#if ASSERT_IPC_RT()
  // starts the step isr if is stopped and there are segments to execute
  if (!cnc_get_exec_state(EXEC_RUN | EXEC_STOPPING | EXEC_ALARM) &&
      !itp_sgm_is_empty()) // exec state is not hold or alarm and not already
                           // running
  {
    // check if the start is controlled by synched motion before start
    if (!is_synched)
    {
      ATOMIC_CODEBLOCK
      {
        cnc_set_exec_state(EXEC_RUN); // flags that it started running
        DBGLOG("[ITP] start ISR");
#ifdef ENABLE_STEPPERS_DISABLE_TIMEOUT
        io_enable_steppers(
            g_settings.rt.step_enable_invert); // re-enable steppers for motion
#endif
        mcu_start_itp_isr(itp_sgm_data[itp_sgm_data_read].timer_counter,
                          itp_sgm_data[itp_sgm_data_read].timer_prescaller);
      }
    }
  }
#endif
}

itp_segment_t *itp_get_rt_segment()
{
  return (itp_sgm_is_empty()) ? NULL : &itp_sgm_data[itp_sgm_data_read];
}

uint8_t __attribute__((weak)) itp_set_step_mode(uint8_t mode) { return 0; }

bool itp_is_full(void)
{
#if ASSERT_IPC_NONRT()
#if ASSERT_IPC_MULTICORE()
  if (ipc_get_current_core() == IPC_NON_RT_CORE)
#endif
  {
    uint8_t is_full = 0;
    ipc_exec(ITP_IS_FULL, NULL, 0, &is_full, sizeof(is_full));
    return (is_full != 0);
  }
#endif

#if ASSERT_IPC_RT()
  return itp_sgm_is_full();
#endif
}
