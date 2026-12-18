// Copyright 2025 Dimitrix LLC
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bluetooth.h"
#include "ble_send_buf.h"
#include "reset_reason.h"
#include "gpio.h"
#include "debug.h"
#include "suspend.h"
#include "lufa.h"
#ifdef OS_DETECTION_ENABLE
#    include "os_detection.h"
#endif
#include <string.h>
#include <assert.h>
#include <util/atomic.h>

#define Timeout 150             /* milliseconds */
#define ShortTimeout 10         /* milliseconds */

// Cap on backpressure-drain iterations in the send path. Bounds how long a
// stalled/rebooting nRF can stall the QMK main loop before we give up draining
// and force the blob in (drop-oldest). Worst case ≈ SEND_BUF_MAX_DRAIN * one
// failed send_buf_send_one(Timeout); normal traffic enqueues on the first try
// and never enters the loop body.
#define SEND_BUF_MAX_DRAIN 3

// Bounded backpressure drain. This used to spin until the blob enqueued —
// if the nRF stops draining over SPI (its reset/init window, or it stops
// ACKing) the 20-deep ring stays full and this spins forever, stalling the
// main loop (matrix scan, USB, housekeeping). That stall is itself a reset
// trigger. Cap the attempts; if still full, force the newest blob in so the
// loop always makes forward progress and the current key state is preserved.
static void enqueue_blob(const transfer_blob_t *blob) {
    uint8_t attempts = 0;
    while (!send_buf_enqueue(blob)) {
        if (attempts++ >= SEND_BUF_MAX_DRAIN) {
            send_buf_force_enqueue(blob);
            return;
        }
        send_buf_send_one(Timeout);
    }
}

void bluetooth_init(void) {
    send_buf_init(RST_PIN, SLEEP_PIN);
}

// USB unplug, on a keyboard that keeps running through it.
//
// QMK's AUTO routing sends to USB while usb_connected_state() is true, and on LUFA that
// is the controller's address-enable bit (UDADDR.ADDEN). Only a power-on reset, a USB
// bus reset or clearing USBE clears it (doc7766 §22.7). Losing VBUS doesn't, and QMK's
// EVENT_USB_Device_Disconnect() leaves the controller enabled. A bus-powered keyboard
// never notices, because pulling the cable resets its MCU. This one runs on from the
// cells, so after an unplug the bit could stay set: every report went to the LUFA
// driver, which dropped it, and nothing reached the nRF. An nRF that BLE_OFF_TIMEOUT_MS
// had put to sleep during the USB session stayed asleep, since only a queued blob wakes
// it (PCB v4.0.0, 2026-12-12).
//
// The data lines can't tell an unplug from a suspended host: either way the bus goes
// idle and the controller reports a suspend, and a suspended device has to keep its
// address. VBUS can, which is how USB 2.0 has a self-powered device detect a detach.
// Once VBUS is gone, put the controller back in the state setup_usb() leaves on a boot
// with no cable. That clears the address, so AUTO picks Bluetooth. The next plug-in
// then enumerates as it does after a battery boot: QMK's EVENT_USB_Device_Connect()
// finds the controller initialised and leaves it alone.
//
// The nRF is woken here instead of at the first key, so it is already reconnecting
// while the user starts typing.
static bool s_usb_detached = false; // controller just reset, nRF not woken yet

// Safe from the main loop and from QMK's suspend loop. With the cable in it is one
// register read.
static void usb_detach_check(void) {
    if (USB_VBUS_GetStatus()) {
        return;
    }
    if (USB_DeviceState == DEVICE_STATE_Unattached && !USB_Device_IsAddressSet()) {
        return; // already in the power-on state: a battery boot, or reset here before
    }

#ifdef CONSOLE_ENABLE
    // Nobody is listening now; console_buffer keeps it for the next plug-in. The state
    // tells which way LUFA ended up after the unplug: 0 Unattached (VBUSTI), 4
    // Configured (a WAKEUPI after VBUSTI), 5 Suspended (QMK's suspend loop).
    if (debug_enable) {
        uprintf("usb_detach: state %u addr %u\n", USB_DeviceState, USB_Device_IsAddressSet() ? 1 : 0);
    }
#endif

    // As at boot, where setup_usb() runs before sei(): nothing USB fires halfway through.
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        USB_Disable();
        USB_Init();
        USB_Device_EnableSOFEvents(); // as setup_usb(), for the console flush
#ifdef OS_DETECTION_ENABLE
        // Start the next host's detection from nothing, as a boot would. The counts
        // otherwise pile up across hosts: Windows' setups, plus a Mac's after it, still
        // pass the Windows test, which os_detection.c checks first. Inside the block
        // because the USB interrupt writes the same state.
        erase_wlength_data();
#endif
    }
    s_usb_detached = true;
}

void bluetooth_task(void) {
    usb_detach_check();
    if (s_usb_detached) {
        s_usb_detached = false;
        send_buf_wake();
    }
    send_buf_send_one(ShortTimeout);
}

// QMK's suspend loop (protocol_pre_task() in lufa.c) spins while USB_DeviceState is
// Suspended and never reaches bluetooth_task(). LUFA's VBUSTI handler normally moves
// it to Unattached on an unplug, which ends the loop, but if that state is ever
// overwritten, this check still gets the keyboard out. mcu_power_down() also gets
// here, in the same pass as bluetooth_task()'s check, so it can only catch a VBUS
// that fell in between. The routing is fixed at once, and the nRF wake waits for the
// nap to end: the first key, or MCU_POWER_DOWN_WDTO at most.
void suspend_power_down_kb(void) {
    usb_detach_check();
    suspend_power_down_user();
}

void bluetooth_send_keyboard(report_keyboard_t *report) {
    static_assert(KEYBOARD_REPORT_KEYS == 6, "Expected 6 keys in keyboard report");
#ifdef CONSOLE_ENABLE
    // Our logs are uprintf behind debug_enable rather than dprintf: the same
    // output, but NO_DEBUG (which drops QMK's own debug lines) leaves them in.
    if (debug_enable && debug_keyboard) {
        uprintf("bluetooth_send_keyboard: mods %d, keys [%d,%d,%d,%d,%d,%d]\n", report->mods, report->keys[0], report->keys[1], report->keys[2], report->keys[3], report->keys[4], report->keys[5]);
    }
#endif

    transfer_blob_t blob;
    memset( blob.raw, 0, sizeof(blob.raw) );
    blob.type = 'K';
    blob.k.mods = report->mods;
    for (uint8_t i = 0; i < KEYBOARD_REPORT_KEYS; i++ ) {
        blob.k.keys[i] = report->keys[i];
    }

    enqueue_blob(&blob);
}

// Consumer ('C') and system ('S') usages. QMK hands these to the host driver
// through send_extra rather than send_keyboard, which is why they need their
// own hooks: without them the link resolves bluetooth_send_consumer and
// bluetooth_send_system to the weak no-ops in drivers/bluetooth/bluetooth.c
// and every extra key is silently swallowed before it reaches the send buffer.
//
// Zero is a real value here, not a sentinel to skip: host_consumer_send() and
// host_system_send() emit usage 0 as the release event for whatever was held,
// and dedupe against the previous usage themselves, so each call is already a
// state change worth a blob.
static void send_extra_usage(uint8_t type, uint16_t usage) {
    transfer_blob_t blob;
    memset( blob.raw, 0, sizeof(blob.raw) );
    blob.type = type;
    blob.e.usage_lo = (uint8_t)(usage & 0xFF);
    blob.e.usage_hi = (uint8_t)(usage >> 8);

    enqueue_blob(&blob);
}

void bluetooth_send_consumer(uint16_t usage) {
#ifdef CONSOLE_ENABLE
    if (debug_enable && debug_keyboard) {
        uprintf("bluetooth_send_consumer: usage %04X\n", usage);
    }
#endif
    send_extra_usage('C', usage);
}

void bluetooth_send_system(uint16_t usage) {
#ifdef CONSOLE_ENABLE
    if (debug_enable && debug_keyboard) {
        uprintf("bluetooth_send_system: usage %04X\n", usage);
    }
#endif
    send_extra_usage('S', usage);
}

void bluetooth_send_mouse(report_mouse_t *report) {
#ifdef CONSOLE_ENABLE
    if (debug_enable && debug_mouse) {
        uprintf("bluetooth_send_mouse: buttons %02X, x %d, y %d, v %d, h %d\n", report->buttons, report->x, report->y, report->v, report->h);
    }
#endif
}
