"""Emulate the persistent clock of a native display build in Unicorn (no keyboard access).

The stock V0113 I2C routines run unmodified against a bit-level model of the clock
chip on PC5 (SCL) / PC6 (SDA). Restarts clear RAM the way stock startup does (the
80B88..894B8 region) and reload an old saved parameter block. This proves the
firmware logic only: whether the real chip keeps running in deep sleep, or with the
cable unplugged, must be observed on the keyboard.
"""
from datetime import datetime, timedelta
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
import argparse, json, os, sys
ROOT = Path(__file__).resolve().parents[1]; sys.path.insert(0, str(ROOT)); sys.path.insert(0, str(ROOT / 'tools'))
from unicorn import Uc, UC_ARCH_RISCV, UC_MODE_RISCV32, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.riscv_const import (UC_RISCV_REG_A0, UC_RISCV_REG_A1, UC_RISCV_REG_A2, UC_RISCV_REG_A4, UC_RISCV_REG_A5, UC_RISCV_REG_GP,
                                 UC_RISCV_REG_PC, UC_RISCV_REG_RA, UC_RISCV_REG_S0, UC_RISCV_REG_S2, UC_RISCV_REG_SP)
from verify_multi_screen import ALLOWED, PARAM, TABLE, table_bytes

GPIO = 0x80140310  # PC: +0 input, +2 output disable, +3 output
SCL, SDA = 0x20, 0x40
HZ = 16000000
ACK = 0x2001b8a0


def bcd(n):
    return n // 10 * 16 + n % 10


class Chip:
    """PCF8563 registers behind an I2C slave state machine. Time is a function of `now()`."""

    def __init__(self, now, present=True):
        self.now, self.present = now, present
        self.frozen = False; self.lost_power = True   # factory state: never set
        self.base, self.since = datetime(2000, 1, 1), 0.0
        self.scl = self.sda = 1; self.drive = 1
        self.active = False; self.bits = []; self.phase = 'idle'; self.pointer = 0; self.writes = []

    def time(self):
        return self.base if self.frozen else self.base + timedelta(seconds=int(self.now()) - int(self.since))

    def read(self, reg):
        t = self.time()
        return {2: bcd(t.second) | (128 if self.lost_power else 0), 3: bcd(t.minute), 4: bcd(t.hour), 5: bcd(t.day),
                6: t.isoweekday() % 7, 7: bcd(t.month), 8: bcd(t.year % 100)}.get(reg, 0)

    def write(self, reg, value):
        self.writes.append((reg, value)); t = self.time()
        n = (value >> 4) * 10 + (value & 15)
        field = {2: 'second', 3: 'minute', 4: 'hour', 5: 'day', 7: 'month', 8: 'year'}.get(reg)
        assert reg in range(9) and (field or reg in (0, 6)), f'Unexpected chip register {reg}'
        assert reg != 0 or value == 0, 'Clock chip was stopped'
        if reg == 2:
            assert not value & 128; self.lost_power = False
        if field:
            self.base = t.replace(**{field: n + (2000 if field == 'year' else 0)}); self.since = self.now()

    def bus(self, scl, sda):
        """Called with every line change made by the keyboard."""
        if not self.present:
            return
        if scl and self.scl and sda != self.sda:          # START / STOP while SCL is high
            self.active = not sda; self.bits = []; self.phase = 'address' if self.active else 'idle'; self.drive = 1
        elif self.active and scl and not self.scl:         # rising edge: sample
            if self.phase in ('address', 'register', 'data') and len(self.bits) < 8:
                self.bits.append(1 if sda else 0)
            elif self.phase == 'send' and len(self.bits) == 8:
                if sda:
                    self.phase = 'idle'                    # master NACK ends the read
        elif self.active and not scl and self.scl:         # falling edge: change data
            if self.phase in ('address', 'register', 'data'):
                if len(self.bits) == 8 and self.drive:     # byte complete: acknowledge
                    self.byte = int(''.join(map(str, self.bits)), 2); self.drive = 0
                    if self.phase == 'address' and self.byte not in (0xa2, 0xa3):
                        self.drive = 1; self.phase = 'idle'
                elif len(self.bits) == 8:                  # acknowledge finished
                    self.drive = 1; self.bits = []
                    if self.phase == 'address':
                        self.phase = 'send' if self.byte & 1 else 'register'
                        if self.phase == 'send':
                            self.out = self.read(self.pointer); self.drive = self.out >> 7 & 1
                    elif self.phase == 'register':
                        self.pointer = self.byte; self.phase = 'data'
                    else:
                        self.write(self.pointer, self.byte); self.pointer += 1
            elif self.phase == 'send':
                self.bits.append(0)
                self.drive = self.out >> (7 - len(self.bits)) & 1 if len(self.bits) < 8 else 1
        self.scl, self.sda = scl, sda


class Keyboard:
    def __init__(self, payload, present=True, start=datetime(2026, 12, 23, 14, 30, 5)):
        self.payload, self.clock, self.start = payload, 0.0, start
        self.chip = Chip(lambda: self.clock, present)
        self.flash = table_bytes(TABLE); self.flash[34] = 1
        self.flash[35:41] = self.fields(datetime(2026, 11, 10, 9, 15, 0))  # an old saved clock
        self.restart()

    @staticmethod
    def fields(t, twelve=False):
        return bytes([bcd(t.second), bcd(t.minute), bcd(t.hour) | (128 if twelve else 0), t.isoweekday(), bcd(t.day), bcd(t.month)])

    def now(self):
        return self.start + timedelta(seconds=int(self.clock))

    def restart(self, asleep=0):
        """Deep sleep / connection change: RAM is lost, parameters reload from flash, the timer restarts."""
        self.clock += asleep; self.boot = self.clock
        uc = self.uc = Uc(UC_ARCH_RISCV, UC_MODE_RISCV32)
        uc.mem_map(0, 0x100000); uc.mem_map(0x20000000, 0x40000); uc.mem_map(0x80140000, 0x1000)
        uc.mem_write(0x20000000, self.payload); uc.mem_write(0x1200, self.payload[0x12b0:0xa0b4])
        uc.mem_write(0x80b80, b'\xa5' * 8)                 # not covered by the startup clear
        uc.mem_write(0xbb4, (0x11000).to_bytes(4, 'little')); uc.mem_write(0x11000, bytes.fromhex('67800000'))
        uc.mem_write(PARAM, bytes(self.flash)); uc.mem_write(GPIO + 3, bytes([SCL | SDA]))
        uc.reg_write(UC_RISCV_REG_GP, 0x80800); uc.reg_write(UC_RISCV_REG_SP, 0x9ff00)
        self.chip.scl = self.chip.sda = self.chip.drive = 1; self.chip.active = False

        def back(value=None):
            def hook(m, address, size, user):
                if value is not None:
                    m.reg_write(UC_RISCV_REG_A0, value)
                m.reg_write(UC_RISCV_REG_PC, m.reg_read(UC_RISCV_REG_RA))
            return hook

        def transport(m, address, size, user):
            m.mem_write(0x80c9a, b'\0'); back()(m, address, size, user)

        def flash_read(m, address, size, user):
            m.mem_write(m.reg_read(UC_RISCV_REG_A2), b'\x01' * m.reg_read(UC_RISCV_REG_A1)); back()(m, address, size, user)
        # Delay, pin-function and pull-resistor helpers have no effect on the modelled bus.
        for address, hook in ((0x6eac, transport), (0x11000, flash_read), (0x1530, back()), (0x2000e9a0, back()), (0x2000ee60, back()), (0x20019010, back())):
            uc.hook_add(UC_HOOK_CODE, hook, begin=address, end=address)
        # Andes instructions of the stock I2C code, which Unicorn does not implement.
        reg = {'a4': UC_RISCV_REG_A4, 'a5': UC_RISCV_REG_A5, 's0': UC_RISCV_REG_S0, 's2': UC_RISCV_REG_S2}

        def shift(name):
            def hook(m, address, size, user):
                m.reg_write(reg[name], m.reg_read(reg[name]) << 1 & 255); m.reg_write(UC_RISCV_REG_PC, address + 4)
            return hook

        def sign(m, address, size, user):
            m.reg_write(UC_RISCV_REG_A5, 0xffffffff if m.reg_read(UC_RISCV_REG_S2) & 128 else 0); m.reg_write(UC_RISCV_REG_PC, address + 4)

        def branch(name, when, target):
            def hook(m, address, size, user):
                m.reg_write(UC_RISCV_REG_PC, target if bool(m.reg_read(reg[name]) & SDA) == when else address + 4)
            return hook
        for address, word, hook in ((0x2000eac2, '0479295b', shift('s2')), (0x2000eac8, '1c0937db', sign), (0x2000f5b8, '0474245b', shift('s0')),
                                    (0x2000f426, 'fe67795b', branch('a4', True, 0x2000f418)), (0x2000f5c0, '0067f45b', branch('a5', False, 0x2000f5c8))):
            offset = address - 0x20000000
            assert int.from_bytes(self.payload[offset:offset + 4], 'little') == int(word, 16), 'Stock I2C code differs'
            uc.hook_add(UC_HOOK_CODE, hook, begin=address, end=address)

        def write(m, access, address, size, value, user):
            if GPIO <= address < GPIO + 16:
                assert address in (GPIO + 2, GPIO + 3) and size == 1, f'Unexpected GPIO write {address:08X}'
                old = m.mem_read(address, 1)[0]
                assert not (old ^ value) & 255 & ~(SCL | SDA), 'Another pin changed'
                off = value if address == GPIO + 2 else m.mem_read(GPIO + 2, 1)[0]
                out = value if address == GPIO + 3 else m.mem_read(GPIO + 3, 1)[0]
                self.chip.bus(1 if out & SCL else 0, 1 if off & SDA or out & SDA else 0)
                return
            assert any(lo <= address and address + size <= hi for lo, hi in ALLOWED), f'Out-of-scope write {address:08X}'

        def pins(m, access, address, size, value, user):
            m.mem_write(GPIO, bytes([SDA if self.chip.drive or not self.chip.present else 0]))
        uc.hook_add(UC_HOOK_MEM_WRITE, write); uc.hook_add(UC_HOOK_MEM_READ, pins, begin=GPIO, end=GPIO)

    def render(self, mode=0):
        self.uc.mem_write(PARAM + 33, bytes([mode]))
        tick = int((self.clock - self.boot) * HZ) + 5
        self.uc.mem_write(0x80140200, (tick & 0xffffffff).to_bytes(4, 'little'))
        self.uc.reg_write(UC_RISCV_REG_RA, 0x10000); self.uc.emu_start(0x7110, 0x10000, count=20000000)
        assert self.uc.reg_read(UC_RISCV_REG_PC) == 0x10000 and self.uc.reg_read(UC_RISCV_REG_SP) == 0x9ff00, 'Renderer did not return cleanly'

    def run(self, seconds, mode=0, step=1.0):
        end = self.clock + seconds
        while self.clock < end:
            self.clock = min(self.clock + step, end); self.render(mode)

    def sync(self, twelve=False):
        """The app's command 18 through the real dispatcher bridge."""
        t = self.now(); packet = bytes([4, 0, 0, 24, 6, 0, 0, 0]) + self.fields(t, twelve) + bytes(50)
        bridge = int.from_bytes(self.payload[0x1e78c:0x1e790], 'little')
        # The dispatcher owns this buffer; it lies inside the already allowed stack range.
        self.uc.mem_write(0x9f800, packet); self.uc.reg_write(UC_RISCV_REG_S0, 0x9f800)
        ALLOWED.append((PARAM + 35, PARAM + 41))
        try:
            self.uc.emu_start(bridge, ACK, count=100000)
        finally:
            ALLOWED.pop()
        assert self.uc.mem_read(0x9f807, 1)[0] == 0, 'Sync was rejected'

    def shown(self):
        state = int.from_bytes(self.uc.mem_read(0x80b84, 3), 'little') | self.uc.mem_read(0x80d8f, 1)[0] << 24
        s = state & 0x1ffff
        return (state >> 22 & 15, state >> 17 & 31, s // 3600, s // 60 % 60, s % 60, bool(state & 1 << 26))

    def off(self):
        """Displayed minus real time in seconds, ignoring the year."""
        month, day, h, m, s, _ = self.shown(); t = self.now()
        return int((datetime(t.year, month, day, h, m, s) - t).total_seconds())


def scenario(payload, name):
    """One independent scenario; every one starts from a fresh keyboard."""
    results = []

    def case(label, keyboard, limit=2):
        off = keyboard.off()
        assert abs(off) <= limit, f'{label}: clock is off by {off} s'
        results.append({'case': label, 'passed': True, 'seconds_off': off})

    def synced(**kw):
        k = Keyboard(payload, **kw); k.render(); k.sync(); k.render(); k.run(20); return k

    if name == 'restarts':
        k = synced(); case('sync-then-run', k)
        assert [r for r, _ in k.chip.writes] == [2, 3, 4, 6, 5, 7, 8, 0], 'One sync must set the chip exactly once'
        for asleep in (0, 5, 3600, 9 * 3600, 3 * 86400):
            k.restart(asleep); k.render(); case(f'restart-after-{asleep}s', k); k.run(20); case(f'restart-after-{asleep}s-running', k)
        for _ in range(10):
            k.restart(1); k.render(2); k.run(3, 2); k.render()
        case('ten-connection-changes', k)
        assert len(k.chip.writes) == 8, 'A restart must never set the chip'
    elif name.startswith('gif-'):
        seconds = int(name[4:]); k = synced(); k.run(seconds, 2, 20); k.render(); case(f'gif-screen-{seconds}s', k)
    elif name == 'gap':
        k = synced(); k.clock += 1000; k.run(17); case('no-calls-for-1000s', k)
    elif name == 'new-year':
        k = Keyboard(payload, start=datetime(2026, 12, 31, 23, 59, 30)); k.sync(); k.render(); k.run(50)
        assert k.shown()[:2] == (1, 1), 'Date did not advance after midnight'
        case('new-year', k)
    elif name == 'twelve':
        k = Keyboard(payload); k.render(); k.sync(True); k.render(); k.run(3); assert k.shown()[5]
        k.restart(600); k.render(); case('restart-keeps-12-hour', k); assert k.shown()[5], '12-hour choice was lost'
        k.sync(False); k.render(); k.restart(1); k.render(); assert not k.shown()[5], '24-hour choice was lost'
        case('restart-keeps-24-hour', k)
    elif name == 'never-set':
        k = Keyboard(payload); k.render()
        assert k.shown()[:4] == (11, 10, 9, 15), 'A never-set chip must be ignored'
        results.append({'case': 'chip-never-set-uses-saved-clock', 'passed': True})
    elif name == 'no-chip':
        k = synced(present=False); case('no-chip-still-runs', k); k.run(1800, 2, 20); k.render(); case('no-chip-gif-screen-1800s', k)
    elif name == 'stopped':
        # The last read before the stop can be up to 16 s old: one bounded slip, never repeated.
        k = synced(); k.chip.base = k.chip.time(); k.chip.frozen = True; k.run(60); first = k.off(); k.run(300)
        assert abs(k.off() - first) <= 1, 'A stopped chip kept pulling the clock back'
        case('stopped-chip-slips-once-at-most-16s', k, 17)
    elif name == 'power-loss':
        k = synced(); k.chip.lost_power = True; k.run(60); case('chip-power-loss-ignored-while-running', k)
    return results


SCENARIOS = ['restarts', 'gif-120', 'gif-300', 'gif-1800', 'gif-7200', 'gap', 'new-year', 'twelve', 'never-set', 'no-chip', 'stopped', 'power-loss']


def verify(payload):
    with ProcessPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        groups = pool.map(scenario, [payload] * len(SCENARIOS), SCENARIOS)
        return {'device_test': False, 'chip_model': 'PCF8563, bit level', 'cases': [c for g in groups for c in g]}


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__); p.add_argument('--folder', type=Path, default=ROOT / 'reports/native-desktop'); a = p.parse_args()
    result = verify((a.folder / 'x68-v0113-pixel-desktop.bin').read_bytes())
    (a.folder / 'clock-emulation.json').write_text(json.dumps(result, indent=2), encoding='utf-8'); print(json.dumps(result))
