// Copyright 2025 Dimitrix LLC
// SPDX-License-Identifier: GPL-2.0-or-later
#include "console_buffer.h"

#ifdef CONSOLE_ENABLE
#    include <util/atomic.h>
#    include "print.h"
#    include "sendchar.h"
#    include "timer.h"
#    include "usb_device_state.h"

// Ring buffer size in bytes — must be a power of two. Sized to hold the debug
// output produced while a listener is detached (a few dozen lines).
#    ifndef CONSOLE_BUFFER_SIZE
#        define CONSOLE_BUFFER_SIZE 512
#    endif
#    if (CONSOLE_BUFFER_SIZE & (CONSOLE_BUFFER_SIZE - 1)) != 0
#        error "CONSOLE_BUFFER_SIZE must be a power of two"
#    endif
#    define CONSOLE_BUFFER_MASK (CONSOLE_BUFFER_SIZE - 1)

// Max bytes drained per flush call. Bounds the work (and the worst-case
// sendchar() endpoint-wait) done in a single housekeeping tick; the rest drains
// over subsequent ticks.
#    ifndef CONSOLE_FLUSH_CHUNK
#        define CONSOLE_FLUSH_CHUNK 64
#    endif

// How long to keep holding the queue after USB is configured. macOS reads the
// console's IN endpoint from the moment the keyboard is configured, whether or not
// anything has the device open, and throws away what nobody is listening for.
// sendchar() can't tell, so draining straight away lost everything queued before
// qmk console, which looks for new devices every 0.1 s, had opened it. Seen
// 2026-12-12: across nine replugs, nothing printed while unplugged ever showed, and
// the replug's own "[C][S]mcu_power_down" only twice, as the last report.
#    ifndef CONSOLE_BUFFER_HOLD_MS
#        define CONSOLE_BUFFER_HOLD_MS 3000
#    endif

static uint8_t  s_buf[CONSOLE_BUFFER_SIZE];
static uint16_t s_head; // next write index
static uint16_t s_tail; // next read index

// Called from the main loop (uprintf -> putchar_ -> here) and also from the USB
// interrupt: QMK's LUFA event handlers print [C] [D] [R] [S] [W] there, so a print
// can land in the middle of a main-loop print or of a drain step. Hence the atomic
// blocks here and in the flush task.
static int8_t console_buffer_sendchar(uint8_t c) {
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        uint16_t next = (s_head + 1) & CONSOLE_BUFFER_MASK;
        if (next == s_tail) {
            // Full: drop the oldest byte so the most recent output (the event we're
            // chasing) is always kept.
            s_tail = (s_tail + 1) & CONSOLE_BUFFER_MASK;
        }
        s_buf[s_head] = c;
        s_head        = next;
    }
    return 0; // queued — never dropped to the void
}

void console_buffer_init(void) {
    print_set_sendchar(console_buffer_sendchar);
}

void console_buffer_flush_task(void) {
    // Restarted on every pass that USB isn't configured, so it ends up as the time
    // configuration (re)started.
    static uint16_t s_hold_start;
    static bool     s_holding = true;
    if (usb_device_state_get_configure_state() != USB_DEVICE_STATE_CONFIGURED) {
        s_hold_start = timer_read();
        s_holding    = true;
        return;
    }
    if (s_holding) {
        if (timer_elapsed(s_hold_start) < CONSOLE_BUFFER_HOLD_MS) {
            return;
        }
        s_holding = false;
    }

    for (uint8_t n = 0; n < CONSOLE_FLUSH_CHUNK; n++) {
        uint16_t tail;
        uint8_t  c;
        bool     empty;
        ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
            tail  = s_tail;
            empty = tail == s_head;
            c     = s_buf[tail];
        }
        // sendchar() returns < 0 when USB isn't configured or the host stopped
        // reading; leave the rest queued and retry next tick.
        if (empty || sendchar(c) < 0) {
            return;
        }
        ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
            // A print from the interrupt that found the ring full has already moved
            // the tail past this byte.
            if (s_tail == tail) {
                s_tail = (tail + 1) & CONSOLE_BUFFER_MASK;
            }
        }
    }
}

#else // !CONSOLE_ENABLE

void console_buffer_init(void) {}
void console_buffer_flush_task(void) {}

#endif
