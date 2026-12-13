extern "C" {
#include "ble_send_buf.h"
#include "matrix_sleep.h"
#include "spi_master.h"
#include "gpio.h"
#include "wait.h"
#include "debug.h"
#include "timer.h"
#include "suspend.h"
#include "keyboard.h"
#include <avr/wdt.h>
#include <avr/sleep.h>
#include <avr/interrupt.h>
#include <avr/pgmspace.h>
#include "lufa.h"
#ifdef POINTING_DEVICE_ENABLE
#    include "pointing_device.h"
#endif
}
#include "ringbuffer.hpp"
#include <assert.h>

#define LSBFIRST false
#define SPI_MODE 0
// 2MHz SCK at F_CPU >= 4MHz: 8 at 16MHz, 4 at 8MHz, 2 at 4MHz. Below that, F_CPU/2
// (the SPI minimum), so a 2MHz CPU (MCU_CPU_DIV 4, common/mcu_clock.h) runs SCK at 1MHz.
#define SCK_DIVISOR (F_CPU >= 4000000UL ? F_CPU / 2000000UL : 2)

#define PostSelectWait 250      /* microseconds */
#define BackOff 100             /* microseconds */

// Back off for one drain iteration when the nRF's capture ring has fewer than
// this many slots free. Largely theoretical against its 63 usable slots, but it
// makes that depth self-documenting instead of a constant the two repos have to
// keep in sync by hand.
#define BLE_RING_MIN_FREE 4

// MISO has to idle high so the window before the nRF configures its SPIS reads a
// clean TRANSFER_STATUS_UNARMED instead of a floating line — "not ready" is only
// distinguishable from noise if the line is pulled somewhere. Neither PCB has a
// pull-up on BLE_MISO (both netlists put exactly two pads on that net, MCU and
// module), so use the AVR's internal one: with SPE|MSTR set the hardware forces
// MISO to input, but PORTxn still gates the pull-up.
// platforms/avr/drivers/spi_master.c keeps SPI_MISO_PIN private to itself, so
// mirror it here — B3 on every AVR this file builds for (16u2/32u2/32u4).
#ifndef BLE_SPI_MISO_PIN
#    define BLE_SPI_MISO_PIN B3
#endif

#define ENABLE_POWER_SAVINGS 1

#if ENABLE_POWER_SAVINGS
#    define POWER_SAVE_TIMEOUT_MS 1000 // 1 sec
#    define BLE_OFF_TIMEOUT_MS 600000  // 10 min

#    ifndef MCU_POWER_DOWN_WDTO
#        define MCU_POWER_DOWN_WDTO WDTO_15MS
#    endif

#    define POWER_SAVE_STATE_MCU 1
#    define POWER_SAVE_STATE_BLE 2

static uint32_t s_last_processed_blob_time = 0;
static uint8_t  s_power_save_state         = 0;
#    ifdef CONSOLE_ENABLE
static bool s_mcu_sleep_logged = false; // this sleep's first nap has printed
#    endif
#endif

// Depth pairs with the nRF's capture ring, which is 64 slots / 63 usable. If
// this ever grows past ~60, SPI_RING_SIZE in mini_mighty_spi_transfer.c has to
// grow with it — nothing enforces that across the two repos except this comment.
// One slot always stays empty, so it holds SEND_BUF_DEPTH - 1 blobs. The mouse
// overrides the depth to save RAM (mouse/config.h).
#ifndef SEND_BUF_DEPTH
#    define SEND_BUF_DEPTH 20
#endif
static RingBuffer<transfer_blob_t, SEND_BUF_DEPTH> s_send_buf;

// State carried between SPI transactions from the status the nRF shifts back on
// MISO (transfer_status_t). See blob_landed() for what each one is for.
static uint8_t s_last_accepted  = 0;     // `accepted` read on the last armed transaction
static bool    s_accepted_valid = false; // is s_last_accepted a usable baseline?
static bool    s_ring_backoff   = false; // nRF ring nearly full: skip one drain

#define BLE_RESET_HOLD_MS 10
#define BLE_RESET_WAIT_MS 100

// BLE reboot is driven as a non-blocking state machine so the keyboard task
// keeps scanning the matrix (and s_send_buf keeps buffering keystrokes) across
// the nRF's reset/init window — BLE_RESET_HOLD_MS + BLE_RESET_WAIT_MS above,
// 110 ms as currently tuned.
//
// Do not make this blocking again. It used to busy-wait, and a key pressed
// during a wake-from-suspend reboot was lost outright: with the main loop
// stopped the matrix is never scanned, so press and release both land inside the
// window, raw comes back matching cooked, and sym_defer_g folds the keystroke
// away without ever reporting it.
#define BLE_STATE_UNKNOWN 0
#define BLE_STATE_OFF 1
#define BLE_STATE_RESETTING 2    // reset asserted low, waiting out the hold pulse
#define BLE_STATE_INITIALIZING 3 // reset released, waiting for the nRF to boot
#define BLE_STATE_ON 4
#define BLE_STATE_DISABLED 5     // nRF held in reset (kill switch OFF, or BLE_FORCE_DISABLED)

// Debug knob: park BLE in BLE_STATE_DISABLED from boot and never leave it, so
// the radio can be taken out of a power measurement without unsoldering
// anything. Nothing is enqueued, no SPI transaction is ever run, and (by
// default) the nRF is held in reset for the whole session. Set it in the
// board's config.h -- keyboards/mini_mighty/mouse/config.h.
//
// This is not the kill switch: it needs no hardware, it overrides the switch on
// boards that have one, and there is no way back short of a reflash.
#ifndef BLE_FORCE_DISABLED
#    define BLE_FORCE_DISABLED 0
#endif

// Whether BLE_FORCE_DISABLED holds ~RESET low (1) or leaves the line released
// (0).
//
//   1 - nRF held in reset, which is the state BLE_STATE_DISABLED names, and the
//       only one where the module is definitively doing nothing. Costs ~250 uA
//       at the rail: the AVR is sinking the nRF's own ~13 kOhm reset pull-up for
//       as long as the line is held. Budget for that offset rather than hunting
//       it -- the hardware kill switch pays the same current through its 1 kOhm.
//   0 - line released, so the nRF boots and idles on its own; only the AVR side
//       (SPI traffic, queueing, the reset/init window) is out of the picture.
//       No pull-up current, but the radio is still live and advertising.
#ifndef BLE_FORCE_DISABLED_HOLD_RESET
#    define BLE_FORCE_DISABLED_HOLD_RESET 1
#endif

// BLE_STATE_DISABLED is reachable either way, so the code that handles it has to
// compile in for both. The kill switch's own sampling does not.
#if BLE_KILL_SWITCH_ON_RESET_PIN || BLE_FORCE_DISABLED
#    define BLE_CAN_BE_DISABLED 1
#else
#    define BLE_CAN_BE_DISABLED 0
#endif

// The switch can only be sampled if it exists and nothing has pinned the state.
#if BLE_KILL_SWITCH_ON_RESET_PIN && !BLE_FORCE_DISABLED
#    define BLE_KILL_SWITCH_ACTIVE 1
#else
#    define BLE_KILL_SWITCH_ACTIVE 0
#endif

#if BLE_KILL_SWITCH_ACTIVE
// How often to sample the kill switch, how many agreeing samples a transition
// needs, and how long to let the line settle once released. See
// kill_switch_reads_off() for why the release is safe.
#    ifndef BLE_KILL_SWITCH_POLL_MS
#        define BLE_KILL_SWITCH_POLL_MS 250
#    endif
#    ifndef BLE_KILL_SWITCH_POLLS
#        define BLE_KILL_SWITCH_POLLS 2
#    endif
#    ifndef BLE_KILL_SWITCH_SETTLE_US
#        define BLE_KILL_SWITCH_SETTLE_US 50
#    endif

static uint16_t s_kill_switch_poll_time = 0;
static uint8_t  s_kill_switch_streak    = 0;
#endif

static uint8_t  s_resetPin       = 0;
static uint8_t  s_sleepPin       = 0;
static int      s_ble_state      = BLE_STATE_UNKNOWN;
static uint16_t s_ble_phase_time = 0; // start of the current reset/init phase

#ifdef MM_SWD_BRIDGE_ENABLE
// An SWD session has the nRF (send_buf_nrf_claim()): it may be halted, so no SPI, and it
// must stay awake, so no BLE-off.
static bool s_nrf_claimed = false;
#endif

// Kick off (or no-op if already in progress / on) a BLE reboot. Non-blocking:
// it only asserts reset and records the phase start; ble_is_ready() advances
// and completes the sequence on subsequent calls.
static void ble_start_turn_on() {
    if (s_ble_state == BLE_STATE_ON) {
        return;
    }

#if BLE_CAN_BE_DISABLED
    // The switch owns the reset line while it is OFF. Driving it here would fight
    // a 1 kOhm pull-down and bring up a radio the user asked to be off; only
    // kill_switch_task() may leave this state -- and under BLE_FORCE_DISABLED
    // nothing may.
    if (s_ble_state == BLE_STATE_DISABLED) {
        return;
    }
#endif

    gpio_write_pin_high(s_sleepPin);

    if (s_ble_state == BLE_STATE_RESETTING || s_ble_state == BLE_STATE_INITIALIZING) {
        return;
    }

    // The nRF comes back with its capture ring empty and its `accepted` counter
    // restarted at 0, so nothing learned before the reset carries across: the
    // first transaction after it establishes a new baseline rather than failing
    // one.
    s_accepted_valid = false;
    s_ring_backoff   = false;

    gpio_write_pin_high(s_resetPin);
    gpio_write_pin_low(s_resetPin); // assert reset; held until the phase deadline
    s_ble_phase_time = timer_read();
    s_ble_state      = BLE_STATE_RESETTING;
}

// Advance the non-blocking reboot and report whether the nRF is ready for SPI.
// Safe to call every tick; returns true immediately once BLE is on.
static bool ble_is_ready() {
    switch (s_ble_state) {
        case BLE_STATE_RESETTING:
            if (timer_elapsed(s_ble_phase_time) >= BLE_RESET_HOLD_MS) {
                gpio_write_pin_high(s_resetPin); // release reset to let the chip boot
                s_ble_phase_time = timer_read();
                s_ble_state      = BLE_STATE_INITIALIZING;
            }
            return false;

        case BLE_STATE_INITIALIZING:
            if (timer_elapsed(s_ble_phase_time) >= BLE_RESET_WAIT_MS) {
                s_ble_state = BLE_STATE_ON;
#ifdef CONSOLE_ENABLE
                uprintf("ble_turn_on\n");
#endif
                return true;
            }
            return false;

        case BLE_STATE_ON:
            return true;

        default:
            return false;
    }
}

static void ble_turn_off() {
    if (s_ble_state == BLE_STATE_OFF) {
        return;
    }

#if BLE_CAN_BE_DISABLED
    // Already off, and harder than this function can manage.
    if (s_ble_state == BLE_STATE_DISABLED) {
        return;
    }
#endif

    gpio_write_pin_low(s_sleepPin);

    s_ble_state = BLE_STATE_OFF;

#ifdef CONSOLE_ENABLE
    uprintf("ble_turn_off\n");
#endif
}

#if BLE_KILL_SWITCH_ACTIVE
// Wireless kill switch, read off the reset line itself.
//
// Mouse PCB v1.0.0 gives the battery slide switch a second pole: in the OFF
// position it grounds the nRF's ~RESET through 1 kOhm, so the radio is held in
// reset from the instant the rail comes up -- before this firmware runs, and
// regardless of what it does. That costs no MCU pin, because the line the AVR
// already owns carries both the enforcement and the sense.
//
// Reading it is the awkward half. While wireless is enabled the AVR drives that
// pin push-pull high, and a ~25 Ohm driver beats a 1 kOhm pull-down, so a switch
// flipped to OFF at runtime does *not* assert reset and stays invisible until we
// look. Looking means releasing the pin for a moment and letting the pull-ups
// answer:
//
//   switch ON  - the nRF's own ~13 kOhm reset pull-up (parallel with ours) holds
//                the line exactly where we were driving it. No edge, no glitch.
//   switch OFF - the 1 kOhm wins, which is the state we are trying to reach
//                anyway, so the "glitch" is the intended outcome.
//
// Undriven for BLE_KILL_SWITCH_SETTLE_US out of every BLE_KILL_SWITCH_POLL_MS is
// ~0.02% of the time, on a short DC trace carrying ~9 kOhm of pull-up.

// Sample the switch: true means it reads OFF (line pulled to GND).
static bool kill_switch_reads_off() {
    const bool driving = (s_ble_state != BLE_STATE_DISABLED);

    if (driving) {
        // PORTxn goes high here, so restoring the drive below re-asserts high the
        // instant DDRxn is set -- there is no low-going glitch in between.
        gpio_set_pin_input_high(s_resetPin);
        wait_us(BLE_KILL_SWITCH_SETTLE_US);
    }

    const bool off = !gpio_read_pin(s_resetPin);

    if (driving) {
        // Restore the drive even when the read says OFF. The state change needs
        // BLE_KILL_SWITCH_POLLS agreeing samples, and until they agree a one-off
        // noise dip must not leave the nRF parked in reset. In the genuine-OFF
        // case this sources ~3.3 mA into the 1 kOhm for one more poll period --
        // exactly the fault current that resistor is sized for, and only ever on
        // USB power, since OFF means the cell is disconnected.
        gpio_set_pin_output(s_resetPin);
    }

    return off;
}

// Poll the switch and act on a confirmed change. Cheap enough to call every tick;
// it rate-limits itself.
static void kill_switch_task() {
    // Never touch the line mid-reboot: releasing it during the hold pulse would
    // end the pulse early and releasing it during init proves nothing.
    if (s_ble_state == BLE_STATE_RESETTING || s_ble_state == BLE_STATE_INITIALIZING) {
        return;
    }
    if (timer_elapsed(s_kill_switch_poll_time) < BLE_KILL_SWITCH_POLL_MS) {
        return;
    }
    s_kill_switch_poll_time = timer_read();

    const bool off      = kill_switch_reads_off();
    const bool disabled = (s_ble_state == BLE_STATE_DISABLED);

    if (off == disabled) {
        s_kill_switch_streak = 0; // agrees with where we already are
        return;
    }
    if (++s_kill_switch_streak < BLE_KILL_SWITCH_POLLS) {
        return;
    }
    s_kill_switch_streak = 0;

    if (off) {
        // Hand the line to the switch and stop talking to a radio that is now held
        // in reset. Drop what is queued: blobs are absolute HID state, so anything
        // waiting here is stale by the time the switch comes back, and replaying it
        // would put an old report after a fresh one.
        gpio_set_pin_input_high(s_resetPin);
        gpio_write_pin_low(s_sleepPin);

        transfer_blob_t discard;
        while (s_send_buf.get(discard)) {
        }

        s_accepted_valid = false;
        s_ring_backoff   = false;
        s_ble_state      = BLE_STATE_DISABLED;
#    ifdef CONSOLE_ENABLE
        uprintf("ble_kill_switch off\n");
#    endif
    } else {
        // PORTxn is still high from the pull-up, so this drives high immediately.
        gpio_set_pin_output(s_resetPin);
        s_ble_state = BLE_STATE_UNKNOWN;

#    if ENABLE_POWER_SAVINGS
        // Re-baseline the idle timers before booting the nRF. s_last_processed_blob_time
        // has been standing still for the whole disabled stretch, so leaving it
        // alone would have power_savings_on() decide BLE_OFF_TIMEOUT_MS had already
        // elapsed and put the radio straight back to sleep on the next quiet tick.
        s_last_processed_blob_time = timer_read32();
        s_power_save_state         = 0;
#    endif

        ble_start_turn_on();
#    ifdef CONSOLE_ENABLE
        uprintf("ble_kill_switch on\n");
#    endif
    }
}
#endif // BLE_KILL_SWITCH_ACTIVE

#if defined(WDT_vect)

// clang-format off
#define wdt_intr_enable(value) \
__asm__ __volatile__ ( \
    "in __tmp_reg__,__SREG__" "\n\t" \
    "cli" "\n\t" \
    "wdr" "\n\t" \
    "sts %0,%1" "\n\t" \
    "out __SREG__,__tmp_reg__" "\n\t" \
    "sts %0,%2" "\n\t" \
    : /* no outputs */ \
    : "M" (_SFR_MEM_ADDR(_WD_CONTROL_REG)), \
    "r" (_BV(_WD_CHANGE_BIT) | _BV(WDE)), \
    "r" ((uint8_t) ((value & 0x08 ? _WD_PS3_MASK : 0x00) | _BV(WDIE) | (value & 0x07))) \
    : "r0" \
)
// clang-format on

/** \brief Power down MCU with watchdog timer
 *
 * wdto: watchdog timer timeout defined in <avr/wdt.h>
 *          WDTO_15MS
 *          WDTO_30MS
 *          WDTO_60MS
 *          WDTO_120MS
 *          WDTO_250MS
 *          WDTO_500MS
 *          WDTO_1S
 *          WDTO_2S
 *          WDTO_4S
 *          WDTO_8S
 */
static uint8_t wdt_timeout = 0;

#    if defined(WDTCKD)
/** \brief Make WDT_vect fire on the *first* time-out (U2 family only)
 *
 * The atmega8u2/16u2/32u2 have an "Enhanced Watchdog Timer" that the atmega32u4 does
 * not: the programmed WDP time-out only raises an **early warning**, and WDIE/WDT_vect
 * does not fire until the counter reaches **twice** that value (doc7799 §10.4.2 and
 * Table 10-3 — WDP=0110 → early warning 1.0 s / interrupt 2.0 s; WDP=1001 → 8.0 s /
 * 16.0 s). avr-libc's WDTO_* labels and timer_count_from_wdt_timeout() below both
 * assume the classic AVR watchdog, where the interrupt lands on the first time-out.
 *
 * Left alone, that made every nap on the mouse twice as long as it was credited, so
 * the QMK clock silently lost half of each one: measured 2.07x at WDTO_1S and 2.09x at
 * WDTO_8S (the residual ~5% is the oscillator at 3.3 V vs the table's VCC = 5.0 V), and
 * a 60 s BLE_OFF_TIMEOUT_MS took 126-138 s of wall clock. Every idle timeout on the
 * board stretched the same way — including the 5-minute production value, which really
 * fired at ~10 minutes.
 *
 * Enabling WDEWIE routes the early warning to the same WDT_vect, so the wake lands on
 * the nominal period and the credit table below is correct on both MCU families.
 * WDEWIF is cleared by hardware on vector entry (WDEWIFCM stays 0). WCLKD[2:0] must
 * stay 0 (ClkWDT = Clk128k / 1) — the datasheet's timed sequence exists to protect
 * those bits, so the write is done inside it: set WDCE+WDE, store WDTCKD within four
 * clock cycles, then let WDCE clear before wdt_intr_enable() opens its own window.
 */
static void wdt_early_warning_enable(void) {
    // Load the value first so the two stores are back to back inside the 4-cycle window.
    const uint8_t ckd = _BV(WDEWIE) | _BV(WDEWIF); // enable early warning, clear stale flag
    WDTCSR            = _BV(WDCE) | _BV(WDE);
    WDTCKD            = ckd;
    __asm__ __volatile__("nop"
                         "\n\t"
                         "nop"
                         "\n\t"); // wait out WDCE
}
#    endif

/** \brief Power down
 *
 * FIXME: needs doc
 */
static void power_down(uint8_t wdto) {
    wdt_timeout = wdto;

    cli();

#    if defined(WDTCKD)
    // Must precede wdt_intr_enable(): it leaves WDE set, and the prescaler write that
    // clears WDE has to be the last step of the sequence (doc7799 §10.4.3).
    wdt_early_warning_enable();
#    endif

    // Watchdog Interrupt Mode
    wdt_intr_enable(wdto);

    // Drive cols low / pull rows up and arm async-wake IRQs so any keypress
    // wakes the MCU regardless of WDT period.
    matrix_sleep_arm();

    // TODO: more power saving
    // See PicoPower application note
    // - I/O port input with pullup
    // - prescale clock
    // - BOD disable
    // - Power Reduction Register PRR
    set_sleep_mode(SLEEP_MODE_PWR_DOWN);

    // matrix_sleep_arm() raises matrix_wake_flag when a key is already down. Edge
    // triggered wake sources (PCINT) cannot fire for a line that was low before we
    // armed, so sleeping here would swallow that press for the whole WDT period.
    // Skip the sleep instead and let the main loop scan; the flag also tells
    // mcu_power_down() to reset the inactivity timer so we stay awake long enough
    // for the debouncer to commit.
    if (!matrix_wake_flag) {
        //    cli();
        sleep_enable();
        //    sleep_bod_disable();
        // turn off brown-out enable in software
        //    MCUCR = bit (BODS) | bit (BODSE);
        //    MCUCR = bit (BODS);
        sei();
        sleep_cpu();
        sleep_disable();
    } else {
        sei();
    }

    matrix_sleep_disarm();

    // Disable watchdog after sleep
    wdt_disable();
}

// How many milliseconds to credit the QMK clock for one completed nap. Assumes
// WDT_vect fires on the *nominal* WDTO_* period, which holds on the atmega32u4 and —
// thanks to wdt_early_warning_enable() above — on the U2 family too. Every WDTO_*
// value avr-libc defines is covered, so the default case is unreachable; it must stay
// that way, because falling through to tc = 0 freezes the clock for the whole idle
// period and every timeout built on it stops advancing.
//
// A flash table, not a switch: GCC turned the switch into the same table in .data,
// 20 of the mouse's 512 bytes of RAM (see SEND_BUF_DEPTH in mouse/config.h).
static const uint16_t wdt_timeout_ms[] PROGMEM = {
    15 + 2, // WDTO_15MS + 2 (from observation)
    30 + 2,   60 + 2,   120 + 2,  250 + 2,  500 + 2,
    1000 + 2, 2000 + 2, 4000 + 2, 8000 + 2, // ... WDTO_8S
};
static_assert(WDTO_15MS == 0 && sizeof(wdt_timeout_ms) / sizeof(wdt_timeout_ms[0]) == WDTO_8S + 1, "one entry per WDTO_*, in order");

uint16_t timer_count_from_wdt_timeout(uint8_t wdto) {
    return wdto <= WDTO_8S ? pgm_read_word(&wdt_timeout_ms[wdto]) : 0;
}

/* watchdog timeout */
ISR(WDT_vect) {
    // compensate timer for sleep
    timer_count += timer_count_from_wdt_timeout(wdt_timeout);
}
#endif // #if defined(WDT_vect)

#if ENABLE_POWER_SAVINGS
static void mcu_power_down() {
    // Stay awake whenever a host is on the bus, not only once it has configured us.
    // Power-down stops the USB clock, so a host still enumerating would get no answer.
    // Gating on Configured alone allowed that on a plug-in while idle, since a wake-up
    // only lands in Powered, and on a boot whose enumeration ran past
    // POWER_SAVE_TIMEOUT_MS. Found from code while chasing the mouse's 2026-10-19
    // plug-in failures, which turned out to be the stack (SEND_BUF_DEPTH, mouse/config.h).
    // With no host, LUFA sees the bus idle for 3 ms and drops to Unattached (U2, no
    // VBUS pin) or Suspended, so a device on battery still sleeps.
    if (USB_DeviceState != DEVICE_STATE_Unattached && USB_DeviceState != DEVICE_STATE_Suspended) {
        s_power_save_state &= ~POWER_SAVE_STATE_MCU;
        return;
    }

#ifdef CONSOLE_ENABLE
    // Once per sleep, not every nap. At MCU_POWER_DOWN_WDTO (8 s on kbd_wireless) a
    // line per nap filled kbd_wireless's 512 B console buffer in ~4–5 min unplugged,
    // pushing out what was printed as the sleep began (its usb_detach line).
    if (!s_mcu_sleep_logged) {
        s_mcu_sleep_logged = true;
        uprintf("mcu_power_down\n");
    }
#endif

    suspend_power_down_quantum();

#if defined(POINTING_DEVICE_ENABLE)
    // run to ensure scanning occurs while suspended
    pointing_device_task();
#endif

    // Enter sleep state if possible (ie, the MCU has a watchdog timeout interrupt)
#if defined(WDT_vect)
    power_down(MCU_POWER_DOWN_WDTO);
#    endif

    if (matrix_wake_flag) {
        //  prevent the MCU from sleeping right away
        s_power_save_state &= ~POWER_SAVE_STATE_MCU;
        s_last_processed_blob_time = timer_read32();
    }
}
#endif

#if ENABLE_POWER_SAVINGS
static void mcu_wake_up() {
    // NOTE: deliberately NOT suspend_wakeup_init() — that calls clear_keyboard(),
    // which sends an all-released HID report. This power-nap is a transparent CPU
    // sleep (the BLE link is unaffected), so a key held across the nap must stay
    // held; clearing it produced a spurious release on the first press after idle.
    // We still run the _quantum half to restore LED/RGB that suspend_power_down_quantum()
    // turned off, keeping the down/up symmetric without touching keyboard state.
    suspend_wakeup_init_quantum();

    if (matrix_wake_flag) {
#    ifdef CONSOLE_ENABLE
        uprintf("mcu_wake_up matrix\n");
#    endif
    } else {
#    ifdef CONSOLE_ENABLE
        uprintf("mcu_wake_up watchdog\n");
#    endif
    }
}
#endif

// Turn the status the nRF just shifted back on MISO into "did this blob land?".
//
// Rule 1 — free_slots == TRANSFER_STATUS_UNARMED. The SPIS takes (or fails to
// take) its semaphore when CSN goes low, so a peripheral that was unarmed then
// clocks its DEF character for the whole frame and captures nothing: *this*
// blob evaporated and the caller has to resend it. Nothing was published for
// such a transaction, so it is not a baseline for `accepted` either.
//
// Rule 2 — `accepted`. The SPIS latches its TX buffer at CSN assert, so what we
// read during transaction N is what the nRF published at the end of N-1: it
// reports the fate of the *previous* blob, and between two armed transactions
// it must advance by exactly one. That makes it a cross-check rather than the
// gate — an armed SPIS that clocked all 8 bytes has taken the blob by
// construction, since the only frame it drops is one with rx_amount != 8. A
// stall here means a frame was truncated on the wire.
//
// A stall is reported, not repaired. The lost blob's successor was clocked out
// in the very transaction that revealed the loss, so resending the lost one now
// would put stale state after fresh — and it needs no resend: blobs are
// absolute HID state, so the newer report supersedes it (the same reasoning
// behind send_buf_force_enqueue()'s drop-oldest). What that leaves uncovered is
// a truncated frame carrying the *last* blob of a burst, which no later
// transaction would ever reveal; closing it would cost a confirming transaction
// at the end of every burst — double the BLE traffic — to chase a failure that
// takes a glitch on CSN or SCK to happen at all.
// `stalled` reports the rule 2 miss to the caller instead of logging it here:
// this runs between the last clocked byte and spi_stop(), so anything slow at
// this point holds CSN asserted — and the nRF's XFER_DONE, and therefore its
// re-arm, fire on CSN *deassert*. A uprintf here would stall the peripheral it
// is measuring for as long as the console endpoint takes to drain.
static bool blob_landed(const transfer_status_t &st, bool &stalled) {
    stalled = false;

    if (st.s.free_slots == TRANSFER_STATUS_UNARMED) {
        return false;
    }

    stalled          = (s_accepted_valid && st.s.accepted == s_last_accepted);
    s_last_accepted  = st.s.accepted;
    s_accepted_valid = true;
    s_ring_backoff   = (st.s.free_slots < BLE_RING_MIN_FREE);

    return true;
}

static bool process_blob(const transfer_blob_t &blob, uint16_t timeout) {
    bool spi_started = spi_start(SPI_SS_PIN, LSBFIRST, SPI_MODE, SCK_DIVISOR);
    if (!spi_started) {
#ifdef CONSOLE_ENABLE
        uprintf("SPI start fail\n");
#endif
        return false;
    }
    wait_us(PostSelectWait);

    uint16_t          timerStart = timer_read();
    bool              success    = false;
    bool              stalled    = false;
    transfer_status_t st;
    do {
        // spi_transmit() with the per-byte return kept instead of discarded: it
        // is already literally this loop (platforms/avr/drivers/spi_master.c),
        // and SPI being full duplex, the nRF's status arrives on MISO during the
        // same byte-times the blob costs on MOSI. Same clocks, one extra store
        // per byte.
        spi_status_t write_status = SPI_STATUS_SUCCESS;
        for (uint8_t i = 0; i < sizeof(blob.raw); i++) {
            write_status = spi_write(blob.raw[i]);
            if (write_status < 0) {
                break;
            }
            st.raw[i] = (uint8_t)write_status;
        }

        // Bailing out mid-frame leaves a short transaction, which the nRF drops
        // — so that retries exactly like an unarmed one does.
        if (write_status >= 0 && blob_landed(st, stalled)) {
            success = true;
            break;
        }

#ifdef CONSOLE_ENABLE
        uprintf("SPI tx retry\n");
#endif
        spi_stop();
        wait_us(BackOff);
        spi_start(SPI_SS_PIN, LSBFIRST, SPI_MODE, SCK_DIVISOR);
        wait_us(PostSelectWait);
    } while (timer_elapsed(timerStart) < timeout);

    spi_stop();

    // Diagnostics only once CSN is released and the nRF's ISR has been let go.
#ifdef CONSOLE_ENABLE
    if (stalled) {
        uprintf("SPI blob dropped (acc %u)\n", st.s.accepted);
    }
#    ifdef BLE_SPI_STATUS_DEBUG
    // Print on *change* rather than per transaction. free_slots parks at 63 in
    // steady state, so a per-transaction trace is ~50x the output for the same
    // information — and the QMK console drops lines when its endpoint buffer
    // fills, which is precisely what happens during the wake burst this is meant
    // to observe. On-change gives the fill trajectory, which is the question;
    // `accepted` advancing by one per transaction is already checked every time
    // by rule 2 above, which logs when it doesn't.
    static uint8_t last_free = 0xFE; // not a value free_slots can take
    if (success && st.s.free_slots != last_free) {
        last_free = st.s.free_slots;
        uprintf("SPI free %u acc %u\n", st.s.free_slots, st.s.accepted);
    }
#    endif
#endif

    return success;
}

void setup_power_savings() {
    // Disable analog comparator (not used, saves ~70 µA).
    ACSR &= ~_BV(ACIE);
    ACSR |= _BV(ACD);

    // Power Reduction Registers — clock-gate unused peripherals.
    // Timer0 (system tick), SPI (BLE) and USB must stay enabled. PRUSART1 is in
    // PRR1 on both the 16U2 and the 32U4. bootloader_jump()'s UCSR1B = 0 is
    // ignored while USART1 is gated, and harmless: USART1 is never enabled.
    uint8_t prr0 = _BV(PRTIM1);
    uint8_t prr1 = _BV(PRUSART1);
#if defined(PRTWI) && defined(PRADC) && defined(PRTIM3) && defined(PRTIM4)
    // The 32U4 has four more blocks the 16U2 lacks, all unused here: no
    // vector or register access to TWI, the ADC, Timer3 or Timer4 in any
    // kbd_wireless image. TWI's pins (D0/D1) are matrix lines. ADEN resets to
    // 0, so the ADC is already off, which PRADC requires. Gating saves
    // active-mode current only, since power-down stops these clocks anyway.
    prr0 |= _BV(PRTWI) | _BV(PRADC);
    prr1 |= _BV(PRTIM3) | _BV(PRTIM4);
#endif
    PRR0 |= prr0;
    PRR1 |= prr1;

#ifdef UNCONNECTED_PINS
    // Pull up unused pins to prevent floating inputs drawing current. static +
    // full unroll lets every pin fold to a constant cbi/sbi pair; a plain local
    // array costs ~130 B of flash plus SRAM for a runtime copy and generic
    // port-address math, which the near-full 16U2 can't spare.
    static const pin_t unconnected_pins[] = UNCONNECTED_PINS;
#    pragma GCC unroll 32
    for (uint8_t i = 0; i < (sizeof(unconnected_pins) / sizeof(pin_t)); i++) {
        gpio_set_pin_input_high(unconnected_pins[i]);
    }
#endif
}

void send_buf_init(uint8_t resetPin, uint8_t sleepPin) {
    s_resetPin = resetPin;
    s_sleepPin = sleepPin;

    // Ahead of the early returns below: none of it depends on BLE, and a
    // BLE_FORCE_DISABLED build or a kill switch at OFF must not skip it.
    setup_power_savings();

#if BLE_FORCE_DISABLED
    // Debug build: never bring the nRF up. Park in BLE_STATE_DISABLED before the
    // kill switch gets a vote -- on a board that has one this deliberately
    // overrides an ON switch, so the measurement does not depend on where the
    // slider happens to sit.
    s_ble_state = BLE_STATE_DISABLED;

#    if BLE_FORCE_DISABLED_HOLD_RESET
    // PORTxn low before DDRxn, so the pin goes straight to driving low with no
    // pull-up glitch in between, and stays there for the rest of the session.
    gpio_write_pin_low(s_resetPin);
    gpio_set_pin_output(s_resetPin);
#    else
    // Hand the line to the nRF's own reset pull-up: it boots and idles, we just
    // never talk to it.
    gpio_set_pin_input(s_resetPin);
#    endif

    // SLEEP asserted, matching ble_turn_off(). Harmless while the module is held
    // in reset, and the point of the exercise when it is not.
    gpio_set_pin_output(s_sleepPin);
    gpio_write_pin_low(s_sleepPin);

    // Park the SPI pins the same way the kill-switch path does rather than
    // leaving them floating inputs, so the only difference this define makes to
    // the power measurement is the radio itself.
    spi_init();
    gpio_set_pin_output(SPI_SS_PIN); // see the enabled path below
    gpio_set_pin_input_high(BLE_SPI_MISO_PIN);
#    ifdef CONSOLE_ENABLE
    uprintf("ble_force_disabled\n");
#    endif
    return;
#endif

#if BLE_KILL_SWITCH_ACTIVE
    // Read the kill switch *before* this pin becomes an output. Out of MCU reset
    // it is hi-Z with no pull, and since the rail came up it has been held high by
    // the nRF's reset pull-up or low by the switch -- so the level here is the
    // switch position, and the nRF is already sitting in reset if it says OFF.
    gpio_set_pin_input_high(s_resetPin);
    wait_us(BLE_KILL_SWITCH_SETTLE_US);
    s_kill_switch_poll_time = timer_read();
    if (!gpio_read_pin(s_resetPin)) {
        // Wireless off. Leave the reset line to the switch and return without
        // booting the nRF -- no 150 ms init window, no SPI traffic. SPI itself is
        // still brought up (duplicated from the enabled path below, deliberately:
        // keeping this branch self-contained leaves the shared path byte-identical
        // for the boards that have no kill switch) so a later flip to ON is just a
        // reset pulse.
        s_ble_state = BLE_STATE_DISABLED;
        gpio_set_pin_output(s_sleepPin);
        gpio_write_pin_low(s_sleepPin);
        spi_init();
        gpio_set_pin_output(SPI_SS_PIN); // see the enabled path below
        gpio_set_pin_input_high(BLE_SPI_MISO_PIN);
#    ifdef CONSOLE_ENABLE
        uprintf("ble_kill_switch off at boot\n");
#    endif
        return;
    }
#endif

    gpio_set_pin_output(s_resetPin);
    gpio_set_pin_output(s_sleepPin);

    spi_init();

    // Drive CS from boot. spi_init() only sets PORTB0, so until the first
    // spi_start() made it an output the line was held high by the AVR's pull-up
    // alone. On the mouse (v1.0.0, BLE) that read 1.4-1.6 mA at the cell with the
    // AVR asleep, against 0.8-1.0 mA once CS was an output (2026-10-17). It is
    // not a DC load: the line read 3.29 V on the pull-up and 3.30 V driven. Why
    // a weakly held CS costs that much is still open. PORTB0 is already high, so
    // this switches straight to driving high, with no edge.
    gpio_set_pin_output(SPI_SS_PIN);

    // Must follow spi_init(), which leaves MISO a plain input with no pull-up.
    gpio_set_pin_input_high(BLE_SPI_MISO_PIN);

    // At init there is nothing else to do, so spin the non-blocking reboot
    // state machine to completion before returning.
    ble_start_turn_on();
    while (!ble_is_ready()) {
        // busy-wait; ble_is_ready() advances the phases off the system timer
    }
}

void power_savings_on() {
#if ENABLE_POWER_SAVINGS
    uint32_t time_diff = timer_elapsed32(s_last_processed_blob_time);
#    ifdef CONSOLE_ENABLE
    // Not napping, so the next nap starts a new sleep. Every way out of a sleep
    // clears POWER_SAVE_STATE_MCU: a key, a blob (power_savings_off()), a host on
    // the bus, the kill switch. Between the naps of one sleep it stays set.
    if (!(s_power_save_state & POWER_SAVE_STATE_MCU)) {
        s_mcu_sleep_logged = false;
    }
#    endif
    // Gate the MCU sleep on the *matrix* going quiet as well as the blob queue.
    // Not every key event produces a blob (layer keys, mod holds), so blob idle
    // time alone can decide to sleep while the user is mid-interaction.
    if (time_diff > POWER_SAVE_TIMEOUT_MS && last_matrix_activity_elapsed() > POWER_SAVE_TIMEOUT_MS) {
        s_power_save_state |= POWER_SAVE_STATE_MCU;
    }
    if (time_diff > BLE_OFF_TIMEOUT_MS) {
        s_power_save_state |= POWER_SAVE_STATE_BLE;
    }

    if (s_power_save_state & POWER_SAVE_STATE_BLE) {
        ble_turn_off();
    }
    if (s_power_save_state & POWER_SAVE_STATE_MCU) {
        mcu_power_down();
    }
#endif
}

void power_savings_off() {
#if ENABLE_POWER_SAVINGS
    if (s_power_save_state & POWER_SAVE_STATE_MCU) {
        mcu_wake_up();
    }
    if (s_power_save_state & POWER_SAVE_STATE_BLE) {
        // Non-blocking: kick off the reboot and let the keyboard task keep
        // scanning while the nRF comes up. send_buf_send_one() holds off SPI
        // sends (via ble_is_ready()) until the init window has elapsed.
        ble_start_turn_on();
    }
    s_power_save_state = 0;
#endif
}

void send_buf_wake(void) {
#if ENABLE_POWER_SAVINGS
    // As after the kill switch and an SWD session: the idle clock has been running
    // against an empty queue (on USB nothing is queued at all), so without a fresh
    // baseline power_savings_on() would put the radio straight back to sleep.
    s_last_processed_blob_time = timer_read32();
#endif
    // The radio is only ever put to sleep by power_savings_on(), which leaves
    // POWER_SAVE_STATE_BLE set, so this reboots it exactly when it is asleep.
    power_savings_off();
}

bool send_buf_send_one(uint16_t timeout) {
#if BLE_KILL_SWITCH_ACTIVE
    kill_switch_task();
#endif
#if BLE_CAN_BE_DISABLED
    if (s_ble_state == BLE_STATE_DISABLED) {
        // No radio to drain to. Still run the idle path so the MCU sleep logic
        // keeps working -- ble_turn_off() is a no-op in this state.
        power_savings_on();
        return false;
    }
#endif
#ifdef MM_SWD_BRIDGE_ENABLE
    if (s_nrf_claimed) {
        // Keep a reboot moving: a kill switch flipped back ON mid-session starts one, and
        // only this releases its reset pulse. Anything queued waits for the release.
        ble_is_ready();
        return false;
    }
#endif

    transfer_blob_t blob;
    if (!s_send_buf.peek(blob)) {
        // Advance a reboot in flight even with nothing queued. Usually a blob is
        // what starts one (power_savings_off() below), and the ble_is_ready() after
        // it drives the phases. kill_switch_task() starts one with the queue
        // empty, though, and on USB nothing is ever queued, so without this the
        // reboot stayed in BLE_STATE_RESETTING with ~RESET held low until USB
        // was unplugged. A flip back to ON never brought the radio up.
        ble_is_ready();
        power_savings_on();
        return false;
    }

    power_savings_off();

    if (!ble_is_ready()) {
        // BLE is still rebooting. Leave the blob (and anything the matrix
        // enqueues meanwhile) in s_send_buf and return without blocking so the
        // main loop keeps scanning. We drain in order once the nRF is ready.
        return false;
    }

    if (s_ring_backoff) {
        // The nRF's capture ring was nearly full as of the last transaction —
        // give it a main-loop iteration to drain instead of hammering it. Clear
        // the flag as we consume it: free_slots only refreshes on a transaction,
        // so a check that stayed set until a better reading arrived would wait
        // for a reading it is itself preventing.
        s_ring_backoff = false;
        return false;
    }

    if (process_blob(blob, timeout)) {
        // Commit that peek. process_blob() only reports success once the status
        // on MISO says an armed nRF took the whole frame, so this now means "the
        // nRF has it" rather than the old "the AVR finished shifting bits out".
        s_send_buf.get(blob);
#if ENABLE_POWER_SAVINGS
        s_last_processed_blob_time = timer_read32();
#endif
        return true;
    } 

    wait_ms(timeout);
    return false;
}

bool send_buf_enqueue(const transfer_blob_t *blob) {
    assert(blob);
#if BLE_CAN_BE_DISABLED
    // Nothing is listening, so drop rather than queue. Reporting success is
    // deliberate: the caller's backpressure drain (bluetooth_custom.c) would
    // otherwise spin SEND_BUF_MAX_DRAIN times per report against a queue nothing
    // will ever empty.
    if (s_ble_state == BLE_STATE_DISABLED) {
        return true;
    }
#endif
    return s_send_buf.enqueue(*blob);
}

bool send_buf_force_enqueue(const transfer_blob_t *blob) {
    assert(blob);
#if BLE_CAN_BE_DISABLED
    if (s_ble_state == BLE_STATE_DISABLED) {
        return false; // dropped, but nothing was evicted to do it
    }
#endif
    if (s_send_buf.enqueue(*blob)) {
        return false;
    }
    // Ring full: drop the oldest entry, then enqueue (now guaranteed to fit).
    transfer_blob_t discard;
    s_send_buf.get(discard);
    s_send_buf.enqueue(*blob);
    return true;
}

#ifdef MM_SWD_BRIDGE_ENABLE
bool send_buf_nrf_claim(void) {
#    if BLE_CAN_BE_DISABLED
    if (s_ble_state == BLE_STATE_DISABLED) {
        return false;
    }
#    endif
    s_nrf_claimed = true;
    // After BLE_OFF_TIMEOUT_MS of USB the nRF is asleep (SLEEP low). Waking it is the same
    // SLEEP-high-and-reset a blob would get. SWD could wake it from System OFF by itself,
    // but the firmware would then go straight back on seeing SLEEP low.
    power_savings_off();
    ble_start_turn_on();
    while (!ble_is_ready()) {
        // as in send_buf_init(): the phases run off the system timer
    }
    return true;
}

void send_buf_nrf_release(void) {
    s_nrf_claimed = false;
#    if ENABLE_POWER_SAVINGS
    // As after the kill switch: the idle clock stood still for the session, so without
    // this the radio could go straight back to sleep, before a freshly flashed image has
    // been tried over BLE.
    s_last_processed_blob_time = timer_read32();
#    endif
}

void send_buf_nrf_pin_reset(void) {
#    if BLE_CAN_BE_DISABLED
    if (s_ble_state == BLE_STATE_DISABLED) {
        return; // the switch holds the line low already, through 1 kOhm
    }
#    endif
    gpio_write_pin_high(s_sleepPin);
    gpio_write_pin_low(s_resetPin);
    wait_ms(BLE_RESET_HOLD_MS);
    gpio_write_pin_high(s_resetPin);
    // As in ble_start_turn_on(): the nRF's ring and `accepted` counter start over.
    s_accepted_valid = false;
    s_ring_backoff   = false;
    s_ble_phase_time = timer_read();
    s_ble_state      = BLE_STATE_INITIALIZING;
}
#endif
