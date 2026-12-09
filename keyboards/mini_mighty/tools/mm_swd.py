#!/usr/bin/env python3
# Copyright 2026 Dimitrix LLC
# SPDX-License-Identifier: GPL-2.0-or-later
"""Flash the nRF52805 of a mini_mighty dongle or mouse, and read its RTT log, over the board's own USB.

The board's AVR bridges SWD to the nRF over QMK raw HID (keyboards/mini_mighty/common/
swd_bridge.c, whose header comment is the protocol). Dongle PCB v1.0.0 and later (on
earlier dongles `info` says the wiring isn't there, and you need a J-Link on J1), and mouse
PCB v1.3.0 and later, over USB, with its wireless switch ON.

    mm_swd.py info                    what the board and its nRF report; no button needed
    mm_swd.py flash dongle.hex        page-erase what the image covers, program, verify
    mm_swd.py flash [s112.hex] mouse.hex
    mm_swd.py verify dongle.hex
    mm_swd.py rtt [--elf dongle.elf]  restart the nRF and print its RTT log until Ctrl-C
    mm_swd.py read ADDR [WORDS]       hex dump of nRF memory
    mm_swd.py reset                   pin-reset the nRF

With a dongle and a mouse both plugged in, pick one with --device dongle or --device mouse.

Everything but `info` asks for a press of a button wired to the nRF: the AVR won't open
the nRF's memory to the host without one. On the dongle that's its (pairing) button; on the
mouse, its erase-bonds button. The mouse's nRF only acts on that button at boot, and the
AVR keeps the nRF halted until it's released, so the press can't erase anything.

A locked nRF (a new module, a unit locked with --lock, or firmware that doesn't release
APPROTECT) can only be erased whole; `flash` offers to do that, and then programs it. The
AVR can't read the button through a locked nRF, so it allows that erase only within 10 s
of powering up: unless the board was just plugged in, the tool asks you to unplug it and
plug it back in, and carries on when it's back.

    mm_swd.py flash --lock dongle.hex   lock it (APPROTECT): SWD can then only erase it whole,
                                        which keeps the pairing keys from being read out
    mm_swd.py flash --unlock dongle.hex leave a locked nRF open after flashing it (RTT, verify)

`flash` keeps the state it finds: a locked nRF is locked again after it's flashed, an open
one stays open. So a new rev 2 module (BC805M-P, locked from the reel) ends up locked unless
--unlock is given; a new rev 1 module (BC805M) is open, so production should pass --lock.
Locking an open unit needs no erase, so its pairings stay. A locked unit can't be read or
verified, and every update erases its pairings.

The mouse's nRF runs Nordic's S112 SoftDevice (at 0x0) below the application (from
0x19000). Give `flash` and `verify` several HEX files and they are taken together: an app
update needs only the app's .hex, but a mouse that gets erased whole (locked, or
--wipe-pairings) needs s112_nrf52_7.2.0_softdevice.hex too.

`flash` never touches the pages the firmware keeps at run time: the pairing pages
[0x2E000, 0x30000), and on the mouse the BLE bonds below them [0x2C000, 0x2E000). So
pairings survive an update, unless you ask for --wipe-pairings. After any erase-all it
writes UICR itself:
PSELRESET = P0.21, so the AVR's reset line works, and, on nRF52805 rev 2 and later
(improved APPROTECT), APPROTECT = HwDisabled (0x5A), which the firmware needs in order to
release APPROTECT at boot. Rev 1 parts keep APPROTECT erased, which is what leaves them open.
To lock, it writes APPROTECT = Enabled (0x00) last, after verifying: that locks both
revisions from the next reset, and the firmware's release at boot then does nothing.

Needs a hidapi binding: `pip install hidapi`, or `pip install hid` plus the hidapi library
(`brew install hidapi` on macOS). On Linux the raw HID node needs a udev rule, as for
`qmk console`.
"""

import argparse
import contextlib
import struct
import sys
import time
import zlib

try:
    import hid
except ImportError as e:
    sys.exit(f'mm_swd: no usable hidapi binding ({e}).\n'
             'Install one: pip install hidapi, or pip install hid plus the hidapi library (brew install hidapi).')

# What a board that drops off USB mid-command raises: OSError from `hidapi`, HIDException from `hid`.
HID_ERRORS = (OSError,) + ((hid.HIDException,) if hasattr(hid, 'HIDException') else ())

VID = 0x04D8


class Board:
    """What differs between the boards with a bridge. Told apart by USB PID."""

    def __init__(self, name, pid, button, replug, wired, reserved, softdevice, crc_words, wipe_warning):
        self.name, self.pid, self.button, self.replug, self.wired = name, pid, button, replug, wired
        self.reserved = reserved  # flash the firmware owns at run time; images must leave it alone
        self.softdevice = softdevice  # the app runs on S112, which sits at 0x0
        self.crc_words = crc_words  # per MEM_CRC32: each one holds the AVR's main loop
        self.wipe_warning = wipe_warning


BOARDS = [
    Board('dongle', 0xFFF2,  # TEMP, as in dongle/keyboard.json
          button="the dongle's button",
          replug='Unplug the dongle and plug it back in.',
          wired='SWD is wired to the AVR (dongle PCB v1.0.0 or later).',
          reserved=range(0x2E000, 0x30000),  # mm_pair A/B
          softdevice=False,
          crc_words=256,  # ~70 ms at 16 MHz
          wipe_warning='Every keyboard and mouse will have to pair again.'),
    Board('mouse', 0xE400,  # as in mouse/info.json
          button="the mouse's erase-bonds button",
          # On its battery the AVR keeps running with USB unplugged, so that alone isn't a power-up.
          replug='Take the battery out of the mouse, then unplug it and plug it back in.',
          wired='SWD is wired to the AVR (mouse PCB v1.3.0 or later).',
          reserved=range(0x2C000, 0x30000),  # FDS (BLE bonds), then mm_pair A/B
          softdevice=True,
          # The AVR runs at 2 MHz: 256 words would hold its main loop (and the cursor, on
          # USB) for ~0.5 s per request. 64 is ~0.1 s, for a few % more requests.
          crc_words=64,
          wipe_warning='The mouse will have to pair again, with the dongle and with every BLE host.'),
]
BOARD_BY_NAME = {b.name: b for b in BOARDS}
RAW_USAGE_PAGE = 0xFF60
RAW_USAGE = 0x61
REPORT_LEN = 32
PROTOCOL_VERSION = 1

# Commands, statuses, gate states and INFO flags, as in swd_bridge.c.
CMD_INFO, CMD_CONNECT, CMD_UNLOCK, CMD_RELEASE, CMD_MEM_READ, CMD_MEM_WRITE, CMD_MEM_CRC32, \
    CMD_ERASEALL, CMD_RESET, CMD_AP_READ, CMD_AP_WRITE = range(0xB0, 0xBB)

ST_OK, ST_PENDING, ST_DENIED, ST_BUSY, ST_BAD_ARGS, ST_NO_WIRING, ST_NOT_CONNECTED, ST_TIMEOUT, ST_LOCKED, \
    ST_NRF_OFF, ST_REPLUG = range(11)
ST_SWD = 0x10
STATUS_TEXT = {
    ST_OK: 'ok',
    ST_PENDING: 'pending',
    ST_DENIED: 'not allowed until the bridge is unlocked',
    ST_BUSY: 'busy waiting for the button',
    ST_BAD_ARGS: 'bad arguments',
    ST_NO_WIRING: 'this dongle has no SWD wiring to its AVR (PCB v6 or earlier); use a J-Link on J1',
    ST_NOT_CONNECTED: 'not connected',
    ST_TIMEOUT: 'timed out (waiting for the button, or for an erase-all)',
    ST_LOCKED: "the nRF's debug port is locked",
    ST_NRF_OFF: "the mouse's wireless switch is OFF, which holds the nRF in reset; switch it ON",
    ST_REPLUG: 'the nRF is locked, and erasing it needs the board to have just been plugged in',
    ST_SWD + 1: 'SWD: the nRF kept answering WAIT',
    ST_SWD + 2: 'SWD: the nRF answered FAULT',
    ST_SWD + 3: 'SWD: no answer from the nRF',
    ST_SWD + 4: 'SWD: parity error',
}
# Where a status means something narrower for one command. INFO's last result doesn't say
# which command it came from, so `info` keeps the generic text above.
CMD_STATUS_TEXT = {
    (CMD_UNLOCK, ST_TIMEOUT): 'timed out: no button press within 30 s',
    (CMD_ERASEALL, ST_TIMEOUT): "timed out: the nRF's erase-all never finished",
}

GATE_CLOSED, GATE_WAIT_PRESS, GATE_WAIT_RELEASE, GATE_ERASE_ONLY, GATE_OPEN = range(5)
GATE_TEXT = ['closed', 'waiting for a press', 'waiting for the release', 'erase only (nRF locked)', 'open']

INFO_WIRED, INFO_CONNECTED, INFO_TOUCHED, INFO_NO_BUTTON, INFO_RESET_CAUSE = 0x01, 0x02, 0x04, 0x08, 0x10

# The AVR's MCUSR flags, as INFO reports them from boot. None at all means the AVR jumped to 0
# itself: a crash, or a software reset.
MCUSR_FLAGS = [(0x01, 'power-on'), (0x02, 'reset pin'), (0x04, 'brown-out'), (0x08, 'watchdog'), (0x20, 'USB bus reset')]

MEM_READ_MAX, MEM_WRITE_MAX, CRC_MAX_WORDS = 7, 6, 256

# nRF52805
FLASH_SIZE = 0x30000
PAGE_SIZE = 0x1000
SOFTDEVICE_END = 0x19000  # S112 7.2.0 with the MBR, below the mouse's app
SD_MAGIC_ADDR, SD_MAGIC = 0x3004, 0x51B1E5DB  # SoftDevice info struct (MBR 0x1000 + 0x2000), nrf_sdm.h
RAM_START, RAM_END = 0x20000000, 0x20006000
UICR_START, UICR_END = 0x10001000, 0x10002000
UICR_PSELRESET0, UICR_PSELRESET1, UICR_APPROTECT = 0x10001200, 0x10001204, 0x10001208
RESET_PIN = 21  # P0.21, wired to the AVR's PD4 on both boards
APPROTECT_HWDISABLED, APPROTECT_ENABLED = 0x5A, 0x00
REPLUG_WAIT_S = 60  # for each half of a replug
FICR_INFO_PART = 0x10000100
FICR_PART_CODE = 0x10000130  # then the revision index, as the nRF MDK's errata checks read them
NVMC_READY, NVMC_CONFIG, NVMC_ERASEPAGE = 0x4001E400, 0x4001E504, 0x4001E508
NVMC_REN, NVMC_WEN, NVMC_EEN = 0, 1, 2
DHCSR = 0xE000EDF0
DHCSR_DBGKEY = 0xA05F0000
DHCSR_HALT = DHCSR_DBGKEY | 0x3  # C_HALT | C_DEBUGEN
DHCSR_S_HALT = 1 << 17
DEMCR = 0xE000EDFC
AIRCR = 0xE000ED0C
AIRCR_SYSRESETREQ = 0x05FA0004  # VECTKEY | SYSRESETREQ
CTRL_AP, CTRL_AP_RESET = 1, 0x000


class BridgeError(Exception):
    def __init__(self, cmd, status):
        super().__init__(CMD_STATUS_TEXT.get((cmd, status)) or STATUS_TEXT.get(status, f'status 0x{status:02X}'))
        self.cmd, self.status = cmd, status


class Bridge:
    """One board's SWD bridge, over whichever hidapi binding is installed."""

    def __init__(self, path, board, vid):
        self.board, self.vid = board, vid
        self._seq = 0
        self.avr_mcusr = None  # from INFO, when the firmware reports it
        self._open(path)

    def _open(self, path):
        if hasattr(hid, 'Device'):  # `hid` on PyPI (ctypes)
            dev = hid.Device(path=path)
            self._write, self._read = dev.write, lambda n, ms: dev.read(n, ms)
        else:  # `hidapi` on PyPI (cython)
            dev = hid.device()
            dev.open_path(path)
            self._write, self._read = dev.write, lambda n, ms: bytes(dev.read(n, ms))
        self._close = dev.close

    def close(self):
        if self._close:
            self._close()
            self._close = None

    def cmd(self, cmd, payload=b'', timeout=5.0):
        """Sends one command and returns (status, reply)."""
        self._seq = (self._seq + 1) & 0xFF
        self._write(b'\0' + bytes([cmd, self._seq]) + payload.ljust(REPORT_LEN - 2, b'\0'))
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            reply = self._read(REPORT_LEN, 100)
            if not reply:
                continue
            if reply[0] == 0xFF:
                sys.exit(f'mm_swd: the {self.board.name} answers raw HID but not the SWD bridge (older firmware, or a console build).')
            if reply[0] == cmd and reply[1] == self._seq:
                return reply[2], reply
        raise TimeoutError(f'no reply from the {self.board.name} to command 0x{cmd:02X}')

    def check(self, cmd, payload=b'', timeout=5.0):
        status, reply = self.cmd(cmd, payload, timeout)
        if status != ST_OK:
            raise BridgeError(cmd, status)
        return reply

    def info(self):
        r = self.check(CMD_INFO)
        self.avr_mcusr = r[7] if r[5] & INFO_RESET_CAUSE else None
        return r[3], r[4], r[5], r[6]  # version, gate, flags, last result

    def connect(self):
        """Returns (DPIDR, whether the AHB-AP answers)."""
        r = self.check(CMD_CONNECT)
        return struct.unpack_from('<I', r, 3)[0], bool(r[7])

    def read_words(self, addr, n):
        out = []
        while n:
            k = min(n, MEM_READ_MAX)
            r = self.check(CMD_MEM_READ, struct.pack('<IB', addr, k))
            out += struct.unpack_from(f'<{k}I', r, 4)
            addr, n = addr + 4 * k, n - k
        return out

    def read32(self, addr):
        return self.read_words(addr, 1)[0]

    def read_bytes(self, addr, n):
        start, end = addr & ~3, (addr + n + 3) & ~3
        data = struct.pack(f'<{(end - start) // 4}I', *self.read_words(start, (end - start) // 4))
        return data[addr - start:addr - start + n]

    def write_words(self, addr, words):
        for i in range(0, len(words), MEM_WRITE_MAX):
            chunk = words[i:i + MEM_WRITE_MAX]
            self.check(CMD_MEM_WRITE, struct.pack(f'<IB{len(chunk)}I', addr + 4 * i, len(chunk), *chunk))

    def write32(self, addr, value):
        self.write_words(addr, [value])

    def crc32(self, addr, nbytes):
        """zlib.crc32() of nbytes (a multiple of 4) of nRF memory, computed on the AVR."""
        crc, words = 0, nbytes // 4
        while words:
            k = min(words, self.board.crc_words)
            r = self.check(CMD_MEM_CRC32, struct.pack('<IHI', addr, k, crc))
            crc = struct.unpack_from('<I', r, 3)[0]
            addr, words = addr + 4 * k, words - k
        return crc

    def ap_write(self, ap, reg, value):
        self.check(CMD_AP_WRITE, struct.pack('<BBI', ap, reg, value))

    def unlock(self):
        """Opens the gate. Returns 'open'; 'locked' when the nRF can only be erased; or 'replug'
        when it's locked and the AVR won't erase it until it has just powered up."""
        status, _ = self.cmd(CMD_UNLOCK)
        if status == ST_OK:
            return 'open'
        if status == ST_LOCKED:
            return 'locked'
        if status == ST_REPLUG:
            return 'replug'
        if status != ST_PENDING:
            raise BridgeError(CMD_UNLOCK, status)
        print(f'Press and release {self.board.button} (within 30 s)...', flush=True)
        while True:
            time.sleep(0.1)
            _, gate, _, result = self.info()
            if gate == GATE_OPEN:
                print('Unlocked.')
                return 'open'
            if gate == GATE_CLOSED:
                raise BridgeError(CMD_UNLOCK, result)

    def replug(self):
        """Waits for the board to be unplugged and plugged back in, and opens it again. The AVR
        then lets a locked nRF be erased for 10 s: it can't read the button through a locked
        nRF, and host software can't cut a board's power, so the replug shows someone is there."""
        print(f'{self.board.replug} (Ctrl-C to stop)', flush=True)
        self.close()
        for present, what in ((False, 'unplugged'), (True, 'plugged back in')):
            deadline = time.monotonic() + REPLUG_WAIT_S
            while bool(board_devices(self.vid, [self.board])) != present:
                if time.monotonic() > deadline:
                    sys.exit(f'mm_swd: the {self.board.name} was not {what} within {REPLUG_WAIT_S} s.')
                time.sleep(0.1)
        time.sleep(0.5)  # the host may list it a moment before it can be opened
        self._open(board_devices(self.vid, [self.board])[0][0]['path'])
        if self.unlock() != 'locked':
            sys.exit(f"mm_swd: the {self.board.name} is back, but its AVR didn't power up, so it still won't "
                     'erase the nRF. ' + self.board.replug)

    def release(self):
        if not self._close:
            return  # closed, waiting for a replug
        try:
            self.cmd(CMD_RELEASE)
        except (BridgeError,) + HID_ERRORS:
            pass


def board_devices(vid, boards):
    """(hidapi device info, Board) for each raw HID interface of these boards plugged in."""
    return [(d, b) for b in boards for d in hid.enumerate(vid, b.pid)
            if (d.get('vendor_id'), d.get('product_id')) == (vid, b.pid)
            and d.get('usage_page') == RAW_USAGE_PAGE and d.get('usage') == RAW_USAGE]


def find_board(args):
    """The one board with a bridge that --device (or --pid) leaves, as a Bridge."""
    if args.pid is not None:
        # A board on another PID behaves as --device says (the dongle unless told).
        boards = [b for b in BOARDS if b.pid == args.pid] or [BOARD_BY_NAME[args.device or 'dongle']]
        boards = [Board(**{**vars(boards[0]), 'pid': args.pid})]
    else:
        boards = [BOARD_BY_NAME[args.device]] if args.device else BOARDS
    found = board_devices(args.vid, boards)
    if not found:
        which = ' or '.join(f'{b.name} (VID {args.vid:04X}, PID {b.pid:04X})' for b in boards)
        sys.exit(f'mm_swd: no {which} with raw HID found. A build with CONSOLE_ENABLE has no bridge, '
                 'nor has a mouse before PCB v1.3.0.')
    if len(found) > 1:
        names = ', '.join(b.name for _, b in found)
        hint = '; pick one with --device' if len({b.name for _, b in found}) > 1 else '; unplug all but one'
        sys.exit(f'mm_swd: more than one board is plugged in ({names}){hint}.')
    info, board = found[0]
    bridge = Bridge(info['path'], board, args.vid)
    version, _, flags, _ = bridge.info()
    if version != PROTOCOL_VERSION:
        sys.exit(f'mm_swd: the {board.name} speaks bridge protocol {version}, this tool {PROTOCOL_VERSION}.')
    if flags & INFO_NO_BUTTON:
        print('Note: bench firmware (MM_SWD_BRIDGE_NO_BUTTON); the button is not required.')
    return bridge


@contextlib.contextmanager
def session(bridge, allow_locked=False):
    """Unlocks, and always releases at the end, which pin-resets an nRF the session touched."""
    try:
        state = bridge.unlock()
        if state != 'open' and not allow_locked:
            sys.exit("mm_swd: the nRF is locked (a new module, a unit locked with --lock, or firmware that doesn't "
                     'release APPROTECT). Only `flash` can do anything with it, by erasing it whole.')
        yield state
    finally:
        bridge.release()


class Progress:
    """A status line, redrawn in place on a terminal. A carriage return doesn't redraw in a
    pipe, a log file or an IDE's output pane, so there only the closing line is printed."""

    def __init__(self):
        self._tty = sys.stdout.isatty()
        self._width = 0

    def update(self, text):
        if self._tty:
            print('\r' + text.ljust(self._width), end='', flush=True)
            self._width = len(text)

    def done(self, text):
        # Padded to the last update, so a shorter closing line leaves nothing behind it.
        print(('\r' + text.ljust(self._width)) if self._tty else text, flush=True)
        self._width = 0

    def clear(self):
        """Erases the status line, for a line that has no closing text."""
        if self._width:
            print('\r' + ' ' * self._width + '\r', end='', flush=True)
            self._width = 0


def confirm(question, assume_yes):
    if assume_yes:
        return True
    return input(f'{question} [y/N] ').strip().lower() in ('y', 'yes')


def load_hex(path):
    """Intel HEX -> {address: byte}."""
    mem, base = {}, 0
    with open(path) as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            if line[0] != ':':
                sys.exit(f'mm_swd: {path}:{lineno}: not an Intel HEX record')
            rec = bytes.fromhex(line[1:])
            if sum(rec) & 0xFF:
                sys.exit(f'mm_swd: {path}:{lineno}: bad checksum')
            n, addr, kind, data = rec[0], rec[1] << 8 | rec[2], rec[3], rec[4:4 + rec[0]]
            if kind == 0:
                for i, b in enumerate(data):
                    mem[base + addr + i] = b
            elif kind == 1:
                break
            elif kind == 2:
                base = (data[0] << 8 | data[1]) << 4
            elif kind == 4:
                base = (data[0] << 8 | data[1]) << 16
    return mem


def load_images(paths):
    """Several Intel HEX files (a SoftDevice and an app) as one {address: byte}."""
    mem = {}
    for path in paths:
        part = load_hex(path)
        clash = [a for a in part if a in mem and mem[a] != part[a]]
        if clash:
            sys.exit(f'mm_swd: {path} overlaps an earlier image with different data at 0x{min(clash):X}.')
        mem.update(part)
    return mem


def has_vectors(mem):
    return all(a in mem for a in range(8))


def check_image(board, mem):
    if not mem:
        sys.exit('mm_swd: the image is empty.')
    r = board.reserved
    if any(a in r for a in mem):
        sys.exit(f'mm_swd: the image writes [0x{r.start:05X}, 0x{r.stop:05X}), which the {board.name} firmware owns '
                 '(pairings' + (', BLE bonds' if board.softdevice else '') + '). Refusing.')
    if any(UICR_START <= a < UICR_END for a in mem):
        sys.exit('mm_swd: the image writes UICR. This tool manages UICR itself; build the image without it.')
    if any(a >= FLASH_SIZE for a in mem):
        sys.exit(f'mm_swd: the image has data past the end of flash (0x{max(mem):X}).')
    if not board.softdevice and not has_vectors(mem):
        sys.exit('mm_swd: the image has no vector table at 0x0. The dongle runs without a SoftDevice; '
                 'is this a keyboard or mouse image?')
    if board.softdevice and min(mem) < SOFTDEVICE_END and not has_softdevice(mem):
        sys.exit(f'mm_swd: the image writes below 0x{SOFTDEVICE_END:05X}, where the SoftDevice goes, but is not '
                 'one. Is this a dongle image?')


def has_softdevice(mem):
    """Whether the image brings the MBR and a SoftDevice: the vector table, and the magic word
    of the SoftDevice info struct."""
    word = bytes(mem.get(SD_MAGIC_ADDR + i, 0xFF) for i in range(4))
    return has_vectors(mem) and struct.unpack('<I', word)[0] == SD_MAGIC


def check_softdevice(bridge, mem, erased):
    """For the mouse: an app-only image needs S112 already in flash, or, after an erase-all,
    in the image."""
    if not bridge.board.softdevice or has_softdevice(mem):
        return
    if erased:
        sys.exit("mm_swd: the nRF gets erased whole, SoftDevice included, so give the SoftDevice's .hex too: "
                 'mm_swd.py flash s112_nrf52_7.2.0_softdevice.hex <app>.hex')
    if bridge.read32(SD_MAGIC_ADDR) != SD_MAGIC:
        sys.exit("mm_swd: the nRF has no SoftDevice, and the image doesn't bring one. "
                 'Give its .hex too: mm_swd.py flash s112_nrf52_7.2.0_softdevice.hex <app>.hex')


def pages_of(mem):
    return sorted({a & ~(PAGE_SIZE - 1) for a in mem})


def page_bytes(mem, page):
    return bytes(mem.get(page + i, 0xFF) for i in range(PAGE_SIZE))


def nvmc_wait(bridge, timeout=1.0):
    deadline = time.monotonic() + timeout
    while not bridge.read32(NVMC_READY) & 1:
        if time.monotonic() > deadline:
            sys.exit('mm_swd: the NVMC never came ready.')
        time.sleep(0.005)


def prepare(bridge):
    """Connects, makes sure the AHB-AP answers, and halts the core."""
    _, open_ = bridge.connect()
    if not open_:
        # After an erase-all some parts want a CTRL-AP reset before the AHB-AP opens (pyOCD
        # does this after every mass erase).
        bridge.ap_write(CTRL_AP, CTRL_AP_RESET, 1)
        bridge.ap_write(CTRL_AP, CTRL_AP_RESET, 0)
        _, open_ = bridge.connect()
        if not open_:
            sys.exit("mm_swd: the nRF's memory port is still locked.")
    bridge.write32(DHCSR, DHCSR_HALT)
    if not bridge.read32(DHCSR) & DHCSR_S_HALT:
        sys.exit("mm_swd: the nRF's core didn't halt.")


def erase_all(bridge):
    print('Erasing the whole nRF...', flush=True)
    bridge.check(CMD_ERASEALL, timeout=10)


def improved_approtect(bridge):
    """Whether this nRF52805 locks at every reset unless UICR.APPROTECT is HwDisabled (rev 2
    and later). Rev 1 reads 0x0F, 0x00 here (nrfjprog: NRF52805_xxAA_REV1). Its
    UICR.APPROTECT defines only Enabled (0x00) and Disabled (0xFF, erased)."""
    return bridge.read_words(FICR_PART_CODE, 2) != [0x0F, 0x00]


def write_uicr(bridge, lock):
    """What a blank UICR needs: the AVR's reset line, and on improved-APPROTECT parts, debug
    access released at boot. Rev 1 is left with APPROTECT erased: 0x5A isn't defined there.
    A part to be locked keeps APPROTECT erased for now: lock_nrf() writes it last."""
    want = {UICR_PSELRESET0: RESET_PIN, UICR_PSELRESET1: RESET_PIN}
    if not lock and improved_approtect(bridge):
        want[UICR_APPROTECT] = APPROTECT_HWDISABLED
    uicr_write(bridge, want)


def lock_nrf(bridge):
    """UICR.APPROTECT = Enabled, which locks either revision from the next reset. It only
    clears bits, so it needs no erase, whether the word reads 0x5A (rev 2) or erased (rev 1).
    Written after verifying, so a failed flash never leaves a locked part behind."""
    uicr_write(bridge, {UICR_APPROTECT: APPROTECT_ENABLED})


def uicr_write(bridge, want):
    nvmc_wait(bridge)
    bridge.write32(NVMC_CONFIG, NVMC_WEN)
    for addr, value in want.items():
        bridge.write32(addr, value)
        nvmc_wait(bridge)
    bridge.write32(NVMC_CONFIG, NVMC_REN)
    got = {a: bridge.read32(a) for a in want}
    if got != want:
        sys.exit('mm_swd: UICR reads back as ' + ', '.join(f'0x{w:08X} at 0x{a:08X}' for a, w in got.items()))


def program(bridge, mem):
    pages = pages_of(mem)
    progress = Progress()
    nvmc_wait(bridge)
    bridge.write32(NVMC_CONFIG, NVMC_EEN)
    for i, page in enumerate(pages):
        progress.update(f'Erasing page {i + 1}/{len(pages)} at 0x{page:05X}')
        bridge.write32(NVMC_ERASEPAGE, page)
        nvmc_wait(bridge)
    progress.done(f'Erased {len(pages)} pages.')

    # Erased flash reads 0xFFFFFFFF, so only the other words need writing, in runs of
    # consecutive addresses.
    words = {}
    for page in pages:
        data = page_bytes(mem, page)
        for off in range(0, PAGE_SIZE, 4):
            w = struct.unpack_from('<I', data, off)[0]
            if w != 0xFFFFFFFF:
                words[page + off] = w
    runs, run = [], []
    for addr in sorted(words):
        if run and addr != run[0][0] + 4 * len(run):
            runs.append(run)
            run = []
        run.append((addr, words[addr]))
    if run:
        runs.append(run)

    bridge.write32(NVMC_CONFIG, NVMC_WEN)
    done, start = 0, time.monotonic()
    for run in runs:
        for i in range(0, len(run), MEM_WRITE_MAX * 8):
            part = run[i:i + MEM_WRITE_MAX * 8]
            bridge.write_words(part[0][0], [w for _, w in part])
            done += len(part)
            progress.update(f'Writing {done * 4}/{len(words) * 4} bytes')
    nvmc_wait(bridge)
    bridge.write32(NVMC_CONFIG, NVMC_REN)
    progress.done(f'Wrote {len(words) * 4} bytes in {time.monotonic() - start:.1f} s.')


def verify(bridge, mem):
    bad = []
    pages = pages_of(mem)
    progress = Progress()
    for i, page in enumerate(pages):
        progress.update(f'Verifying page {i + 1}/{len(pages)}')
        if bridge.crc32(page, PAGE_SIZE) != zlib.crc32(page_bytes(mem, page)):
            bad.append(page)
    if bad:
        progress.done(f'{len(bad)} of {len(pages)} pages differ.')
        sys.exit('mm_swd: verify FAILED at ' + ', '.join(f'0x{p:05X}' for p in bad))
    progress.done('Verified.')


def start_image(bridge):
    """Lets the core go and soft-resets the nRF. Unlike the AVR's pin reset, this works
    straight after an erase-all: a new UICR.PSELRESET only takes effect at the next reset."""
    bridge.write32(DEMCR, 0)
    bridge.write32(DHCSR, DHCSR_DBGKEY)
    # The reset can cut the write's completion short, so its status means nothing.
    bridge.cmd(CMD_MEM_WRITE, struct.pack('<IBI', AIRCR, 1, AIRCR_SYSRESETREQ))


def check_locked(bridge):
    """After lock_nrf() and a restart: pin-resets the nRF, and makes sure the memory port no
    longer answers."""
    bridge.check(CMD_RESET)
    time.sleep(0.15)  # past where the firmware would release APPROTECT, were it allowed to
    _, open_ = bridge.connect()
    if open_:
        sys.exit("mm_swd: the nRF's memory port still answers after locking.")


def do_info(bridge, args):
    version, gate, flags, result = bridge.info()
    print(f'Bridge protocol {version}, gate {GATE_TEXT[gate]}, last result: {STATUS_TEXT.get(result, hex(result))}')
    if bridge.avr_mcusr is not None:
        causes = [name for bit, name in MCUSR_FLAGS if bridge.avr_mcusr & bit]
        print(f"The {bridge.board.name}'s AVR last reset by "
              + (' + '.join(causes) if causes else 'jumping to 0 itself (a crash, or a software reset)')
              + f' (MCUSR 0x{bridge.avr_mcusr:02X}).')
    if not flags & INFO_WIRED:
        print(STATUS_TEXT[ST_NO_WIRING])
        return
    print(bridge.board.wired)
    try:
        dpidr, open_ = bridge.connect()
        print(f'nRF debug port: DPIDR 0x{dpidr:08X}; memory port '
              + ('open' if open_ else 'locked (a new module, a unit locked with --lock, or firmware that keeps APPROTECT)'))
    finally:
        if gate == GATE_CLOSED:
            bridge.release()


def do_flash(bridge, args):
    mem = load_images(args.hex)
    check_image(bridge.board, mem)
    pages = pages_of(mem)
    print(f'{" + ".join(args.hex)}: {len(mem)} bytes in {len(pages)} pages, 0x{pages[0]:05X}..0x{pages[-1] + PAGE_SIZE:05X}')
    if bridge.board.softdevice and args.wipe_pairings:
        check_softdevice(bridge, mem, erased=True)  # before the button, not after it
    with session(bridge, allow_locked=True) as state:
        wipe, lock = args.wipe_pairings, args.lock
        if state != 'open':
            lock = not args.unlock  # keep it locked unless told otherwise
            print("The nRF is locked: a new module, a unit locked with --lock, or firmware that doesn't release APPROTECT.")
            check_softdevice(bridge, mem, erased=True)
            after = 'locked again (--unlock leaves it open)' if lock else 'left open'
            if not confirm(f'Programming it means erasing all of it, its pairings included, and it will be {after}. '
                           'Continue?', args.yes):
                return 1
            # Asked again: the answer may have outlasted the gate's 10 s idle timeout, or the
            # 10 s after power-up in which the AVR allows the erase.
            if bridge.unlock() == 'replug':
                bridge.replug()
            wipe = True
        elif wipe and not confirm(f'Erase the whole nRF, pairings included? {bridge.board.wipe_warning}', args.yes):
            return 1
        if wipe:
            erase_all(bridge)
        prepare(bridge)
        check_softdevice(bridge, mem, erased=wipe)
        if wipe:
            write_uicr(bridge, lock)
        program(bridge, mem)
        verify(bridge, mem)
        if lock:
            lock_nrf(bridge)
        start_image(bridge)
        if lock:
            check_locked(bridge)
    print('Done; the nRF is running the new image'
          + (', locked: SWD can now only erase it whole.' if lock else '.'))
    return 0


def do_verify(bridge, args):
    mem = load_images(args.hex)
    check_image(bridge.board, mem)
    with session(bridge):
        prepare(bridge)
        verify(bridge, mem)


def elf_symbol(path, name):
    """The address of a symbol in an ELF32 little-endian file, or None."""
    with open(path, 'rb') as f:
        data = f.read()
    if data[:4] != b'\x7fELF' or data[4] != 1 or data[5] != 1:
        sys.exit(f'mm_swd: {path} is not a 32-bit little-endian ELF')
    shoff, = struct.unpack_from('<I', data, 0x20)
    shentsize, shnum = struct.unpack_from('<HH', data, 0x2E)
    sections = [struct.unpack_from('<10I', data, shoff + i * shentsize) for i in range(shnum)]
    for sh in sections:
        if sh[1] != 2:  # SHT_SYMTAB
            continue
        strtab = sections[sh[6]][4]
        for off in range(sh[4], sh[4] + sh[5], 16):
            st_name, st_value = struct.unpack_from('<II', data, off)
            end = data.index(b'\0', strtab + st_name)
            if data[strtab + st_name:end] == name.encode():
                return st_value
    return None


def find_rtt(bridge, args):
    if args.elf:
        addr = elf_symbol(args.elf, '_SEGGER_RTT')
        if addr is None:
            sys.exit(f'mm_swd: no _SEGGER_RTT in {args.elf}')
        return addr
    print('Looking for the RTT control block in RAM (--elf skips this)...', flush=True)
    # All of RAM is 880 reads, which take a while on the mouse (its AVR runs at 2 MHz) and
    # looked hung with nothing on screen.
    progress = Progress()
    tail, chunk = b'', 4 * MEM_READ_MAX * 8
    try:
        for addr in range(RAM_START, RAM_END, chunk):
            progress.update(f'Scanned {(addr - RAM_START) // 1024}/{(RAM_END - RAM_START) // 1024} KB')
            data = tail + bridge.read_bytes(addr, chunk)
            i = data.find(b'SEGGER RTT\0')
            if i >= 0:
                return addr - len(tail) + i
            tail = data[-15:]
    finally:
        progress.clear()
    sys.exit('mm_swd: no RTT control block in RAM. Is RTT logging built into this nRF image?')


def do_rtt(bridge, args):
    with session(bridge):
        # Restart the nRF so the log starts at boot, then wait for it to release APPROTECT
        # and set RTT up.
        bridge.check(CMD_RESET)
        time.sleep(0.3)
        bridge.connect()
        cb = find_rtt(bridge, args)
        up = cb + 24  # past acID[16], MaxNumUpBuffers, MaxNumDownBuffers
        _, buf, size, _, rd, _ = bridge.read_words(up, 6)  # sName, pBuffer, SizeOfBuffer, WrOff, RdOff, Flags
        print(f'RTT at 0x{cb:08X}, up buffer 0: {size} bytes at 0x{buf:08X}. Ctrl-C to stop.\n', flush=True)
        out = sys.stdout.buffer
        try:
            while True:
                wr = bridge.read32(up + 12)
                if wr == rd:
                    time.sleep(0.05)
                    continue
                if wr > rd:
                    data = bridge.read_bytes(buf + rd, wr - rd)
                else:
                    data = bridge.read_bytes(buf + rd, size - rd) + bridge.read_bytes(buf, wr)
                bridge.write32(up + 16, wr)  # RdOff: RAM, so the session can end without a reset
                rd = wr
                out.write(data)
                out.flush()
        except KeyboardInterrupt:
            print()


def do_read(bridge, args):
    with session(bridge):
        bridge.connect()
        words = bridge.read_words(args.addr, args.words)
    for i in range(0, len(words), 4):
        print(f'{args.addr + 4 * i:08X}: ' + ' '.join(f'{w:08X}' for w in words[i:i + 4]))


def do_reset(bridge, args):
    with session(bridge):
        bridge.check(CMD_RESET)


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    p.add_argument('--device', choices=[b.name for b in BOARDS], help='which board, when more than one is plugged in')
    p.add_argument('--vid', type=lambda s: int(s, 0), default=VID)
    p.add_argument('--pid', type=lambda s: int(s, 0), help='a board on another PID (treated as --device says)')
    sub = p.add_subparsers(dest='command', required=True)
    sub.add_parser('info', help='what the board and its nRF report')
    f = sub.add_parser('flash', help='program Intel HEX images (the mouse: [SoftDevice] app)')
    f.add_argument('hex', nargs='+')
    f.add_argument('--wipe-pairings', action='store_true', help='erase the whole nRF first, pairings (and bonds) included')
    f.add_argument('-y', '--yes', action='store_true', help="don't ask before erasing everything")
    lk = f.add_mutually_exclusive_group()
    lk.add_argument('--lock', action='store_true',
                    help='lock the nRF (APPROTECT) after flashing: SWD can then only erase it whole, so its '
                         'pairing keys stay unreadable (default: keep the state it was found in)')
    lk.add_argument('--unlock', action='store_true', help='leave a locked nRF open after flashing it')
    v = sub.add_parser('verify', help='compare the nRF with Intel HEX images')
    v.add_argument('hex', nargs='+')
    r = sub.add_parser('rtt', help="restart the nRF and print its RTT log")
    r.add_argument('--elf', help='the image ELF, to find the RTT control block without scanning RAM')
    rd = sub.add_parser('read', help='hex dump of nRF memory')
    rd.add_argument('addr', type=lambda s: int(s, 0))
    rd.add_argument('words', type=lambda s: int(s, 0), nargs='?', default=1)
    sub.add_parser('reset', help='pin-reset the nRF')
    args = p.parse_args()

    bridge = find_board(args)
    try:
        handler = {'info': do_info, 'flash': do_flash, 'verify': do_verify, 'rtt': do_rtt, 'read': do_read, 'reset': do_reset}
        return handler[args.command](bridge, args) or 0
    except BridgeError as e:
        sys.exit(f'mm_swd: {e}')
    except HID_ERRORS as e:  # TimeoutError is an OSError too
        sys.exit(f'mm_swd: the {bridge.board.name} stopped answering ({e}). If it dropped off USB, its AVR '
                 'reset: `mm_swd.py info` says why. Run the command again; a flash starts over.')
    except KeyboardInterrupt:
        sys.exit(130)
    finally:
        bridge.close()


if __name__ == '__main__':
    sys.exit(main())
