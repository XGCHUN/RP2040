/*
  xy2_100.c - XY2-100 galvo protocol driver for grblHAL

  Architecture:
  - Single PIO SM outputs both DATA channels simultaneously (bit-level sync)
  - CLK and SYNC driven by side-set (perfect timing, no glitch)
  - Stepper ISR calls xy2_100_update() which builds interleaved frame
    and writes 2 words directly to PIO TX FIFO (non-blocking)
  - PIO FIFO depth (8 words joined = 4 frames) absorbs timing jitter

  Pin requirements:
    DATA_0_PIN and DATA_1_PIN must be consecutive GPIOs
    CLK_PIN and SYNC_PIN must be consecutive GPIOs (SYNC = CLK + 1)

  Part of grblHAL
*/

#include "driver.h"

#if XY2_100_ENABLE

#include "hardware/pio.h"
#include "hardware/clocks.h"
#include "hardware/timer.h"
#include "hardware/dma.h"
#include "xy2_100.pio.h"
#include "xy2_100.h"
#include "grbl/settings.h"

// Provide defaults from legacy pin names
#ifndef XY2_DATA_0_PIN
  #if defined(XY2_DATA_U_PIN)
    #define XY2_DATA_0_PIN  XY2_DATA_U_PIN
    #define XY2_DATA_1_PIN  XY2_DATA_V_PIN
  #elif defined(XY2_DATA_X_PIN)
    #define XY2_DATA_0_PIN  XY2_DATA_X_PIN
    #define XY2_DATA_1_PIN  XY2_DATA_Y_PIN
  #endif
#endif

#ifndef XY2_AXIS_0
  #if defined(XY2_DATA_U_PIN)
    #define XY2_AXIS_0  U_AXIS
    #define XY2_AXIS_1  V_AXIS
  #else
    #define XY2_AXIS_0  X_AXIS
    #define XY2_AXIS_1  Y_AXIS
  #endif
#endif

// Verify pin layout
_Static_assert(XY2_DATA_1_PIN == XY2_DATA_0_PIN + 1,
               "XY2_DATA_0_PIN and XY2_DATA_1_PIN must be consecutive GPIOs");
_Static_assert(XY2_SYNC_PIN == XY2_CLK_PIN + 1,
               "XY2_SYNC_PIN must be XY2_CLK_PIN + 1");

#define XY2_POS_MAX     65535
#define XY2_POS_CENTER  32768

// Parity mode: false = even (XY2-100 standard), true = odd
// Can be overridden in board map: #define XY2_PARITY_ODD 1
#ifndef XY2_PARITY_ODD
#define XY2_PARITY_ODD  0
#endif

// XY2-100 shares the PIO instance used by step_pulse / stepper_timer so that
// all grblHAL PIO users stay on one PIO, leaving the other PIO blocks free for
// other consumers (PIO USB, PIO SDIO). Change this macro to relocate it.
#ifndef XY2_PIO
#define XY2_PIO         pio0
#endif

// PIO resources
static PIO xy2_pio;
static uint xy2_sm;
static uint xy2_offset;

#ifdef XY2_INV_PINS_BASE
// Inverter reads DATA0, DATA1, CLK, SYNC as one consecutive group.
_Static_assert(XY2_CLK_PIN == XY2_DATA_0_PIN + 2,
               "XY2 inverted outputs require DATA0, DATA1, CLK, SYNC consecutive");
#endif

// Scale factors, in XY2 counts per grblHAL step
static float xy2_scale_0 = 1.0f;
static float xy2_scale_1 = 1.0f;

// The state machine repeats its last frame whenever the TX FIFO is empty, so
// the frame clock never depends on the DMA. The DMA only runs while a move is
// in progress: it plays the frames of that move once and then stops. After it
// stops the FIFO drains and the machine repeats the final position, which
// holds the mirrors still without the periodic gap a looping DMA transfer
// leaves when it wraps around.
#define XY2_FRAME_HZ    100000u
#define XY2_RING_FRAMES 256u
#define XY2_RING_WORDS  (XY2_RING_FRAMES * 2u)

static uint32_t xy2_ring[XY2_RING_WORDS];
static int dma_ch;
static int32_t xy2_prev_c0, xy2_prev_c1;   // counts at the previous step
static int32_t xy2_next_c0, xy2_next_c1;   // counts at the latest step
static uint32_t xy2_last_us;               // timestamp of the previous step
static bool xy2_dma_busy;

static void xy2_write_frame(uint32_t slot, uint16_t pos0, uint16_t pos1)
{
    uint32_t w0, w1;
    xy2_100_build_pair(pos0, pos1, XY2_PARITY_ODD, &w0, &w1);
    xy2_ring[slot * 2u] = w0;
    xy2_ring[slot * 2u + 1u] = w1;
}

static uint16_t xy2_clamp(int32_t counts)
{
    if (counts < 0)
        return 0;
    if (counts > XY2_POS_MAX)
        return XY2_POS_MAX;
    return (uint16_t)counts;
}

// Called from the stepper ISR. The frames between the previous step and this
// one are spread over the time that step actually took and appended to the
// buffer. The DMA plays the buffer once per step and then stops.
void __not_in_flash_func(xy2_100_update)(int32_t axis0_steps, int32_t axis1_steps)
{
    int32_t c0 = (int32_t)(axis0_steps * xy2_scale_0) + XY2_POS_CENTER;
    int32_t c1 = (int32_t)(axis1_steps * xy2_scale_1) + XY2_POS_CENTER;

    uint32_t now = timer_hw->timerawl;
    uint32_t dt = now - xy2_last_us;
    xy2_last_us = now;

    if (c0 == xy2_next_c0 && c1 == xy2_next_c1)
        return;

    // Still playing the previous step. Let it finish rather than restarting
    // the channel, which would leave a gap in the frame clock.
    if (xy2_dma_busy && dma_channel_is_busy(dma_ch))
        return;
    xy2_dma_busy = false;

    uint32_t span = dt / (1000000u / XY2_FRAME_HZ);
    if (span < 1)
        span = 1;
    if (span > XY2_RING_FRAMES)
        span = XY2_RING_FRAMES;

    xy2_prev_c0 = xy2_next_c0;
    xy2_prev_c1 = xy2_next_c1;
    xy2_next_c0 = c0;
    xy2_next_c1 = c1;

    for (uint32_t i = 1; i <= span; i++) {
        uint16_t p0 = xy2_clamp(xy2_prev_c0 + (int32_t)((c0 - xy2_prev_c0) * (int32_t)i / (int32_t)span));
        uint16_t p1 = xy2_clamp(xy2_prev_c1 + (int32_t)((c1 - xy2_prev_c1) * (int32_t)i / (int32_t)span));
        xy2_write_frame(i - 1u, p0, p1);
    }

    dma_channel_set_read_addr(dma_ch, xy2_ring, false);
    dma_channel_set_trans_count(dma_ch, span * 2u, true);
    xy2_dma_busy = true;
}

static float compute_scale(uint_fast8_t axis_idx)
{
    float travel = settings.axis[axis_idx].max_travel;
    float steps_per_mm = settings.axis[axis_idx].steps_per_mm;

    if (travel <= 0.0f || steps_per_mm <= 0.0f)
        return 1.0f;

    return (float)XY2_POS_MAX / (travel * steps_per_mm);
}

void xy2_100_init(void)
{
    xy2_pio = XY2_PIO;
    xy2_sm = pio_claim_unused_sm(xy2_pio, true);
    uint xy2_offset = pio_add_program(xy2_pio, &xy2_100_program);
    xy2_100_program_init(xy2_pio, xy2_sm, xy2_offset, XY2_DATA_0_PIN, XY2_CLK_PIN);

#ifdef XY2_INV_PINS_BASE
    uint inv_sm = pio_claim_unused_sm(xy2_pio, true);
    uint inv_offset = pio_add_program(xy2_pio, &xy2_100_inv_program);
    xy2_100_inv_program_init(xy2_pio, inv_sm, inv_offset, XY2_DATA_0_PIN, XY2_INV_PINS_BASE);
#endif

    // Send initial center position straight into the FIFO so the state machine
    // has something to transmit while the DMA channel is set up.
    uint32_t w0, w1;
    xy2_100_build_pair(XY2_POS_CENTER, XY2_POS_CENTER, XY2_PARITY_ODD, &w0, &w1);
    pio_sm_put_blocking(xy2_pio, xy2_sm, w0);
    pio_sm_put_blocking(xy2_pio, xy2_sm, w1);

    for (uint32_t i = 0; i < XY2_RING_FRAMES; i++)
        xy2_write_frame(i, XY2_POS_CENTER, XY2_POS_CENTER);

    xy2_prev_c0 = xy2_next_c0 = XY2_POS_CENTER;
    xy2_prev_c1 = xy2_next_c1 = XY2_POS_CENTER;
    xy2_last_us = timer_hw->timerawl;

    dma_ch = dma_claim_unused_channel(true);
    dma_channel_config cfg = dma_channel_get_default_config(dma_ch);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
    channel_config_set_read_increment(&cfg, true);
    channel_config_set_write_increment(&cfg, false);
    channel_config_set_dreq(&cfg, pio_get_dreq(xy2_pio, xy2_sm, true));

    dma_channel_configure(dma_ch, &cfg, &xy2_pio->txf[xy2_sm], xy2_ring,
                          0, false);

    xy2_scale_0 = compute_scale(XY2_AXIS_0);
    xy2_scale_1 = compute_scale(XY2_AXIS_1);
}

void xy2_100_settings_changed(void)
{
    xy2_scale_0 = compute_scale(XY2_AXIS_0);
    xy2_scale_1 = compute_scale(XY2_AXIS_1);
}

#endif // XY2_100_ENABLE
