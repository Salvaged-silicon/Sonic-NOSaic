"""Where this board's readings come from: NOSaic's own platform layer.

The 7050TX-64's sensors and fan controller sit on the Arista SCD's SMBus
accelerators, which no kernel driver here owns. NOSaic drives them from
userspace, and on this platform its cooling loop runs as a daemon
(`nosaic platform thermal`, started by platform-init-7050tx64.sh) exactly as
it does under NOSaic itself.

NOTHING HERE TOUCHES THE SMBUS. NOSaic does not lock the accelerators
between processes, so a second reader running beside the cooling loop could
interleave with its transactions -- and one of those writes the fan PWM.
Instead:

- temperatures and the fan duty are read from the cooling loop's own log
  line, "thermal: hottest 31°C map[back-panel:30125 board:31000 ...] -> 60%",
  which it writes every interval;
- PSU presence is one 32-bit read of the SCD's general-purpose input block
  (BAR0 + 0x5000), plain MMIO with no bus transaction behind it.

A reading that is older than STALE_S seconds is reported as unavailable,
not as the last value seen.
"""
import mmap
import os
import re
import struct
import time

THERMAL_LOG = "/var/log/nosaic-thermal.log"
SCD_RESOURCE0 = "/sys/bus/pci/devices/0000:02:00.0/resource0"
PSU_REG = 0x5000
# Bits per NOSaic internal/platformhal/scd/psu.go, which takes them from
# Arista's published GPIO map. Which bit is which supply is NOT established
# (NOSaic labels them "psu1?" / "psu2?"); both read set on this board.
PSU_BITS = {1: 1, 2: 0}
STALE_S = 60

_LINE = re.compile(r"thermal: hottest -?\d+°C map\[([^\]]*)\] -> (\d+)%")


def _last_reading():
    """(temps {name: °C}, duty %) from the newest cooling-loop line, or None."""
    try:
        st = os.stat(THERMAL_LOG)
        if time.time() - st.st_mtime > STALE_S:
            return None
        with open(THERMAL_LOG, "rb") as f:
            f.seek(max(0, st.st_size - 4096))
            tail = f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return None
    for line in reversed(tail):
        m = _LINE.search(line)
        if not m:
            continue
        temps = {}
        for kv in m.group(1).split():
            k, _, v = kv.rpartition(":")
            try:
                temps[k] = int(v) / 1000.0
            except ValueError:
                pass
        return temps, int(m.group(2))
    return None


def temperature(name):
    r = _last_reading()
    return None if r is None else r[0].get(name)


def fan_duty():
    r = _last_reading()
    return None if r is None else r[1]


def psu_present(n):
    """True/False from the SCD presence bit, None if the SCD can't be read."""
    try:
        with open(SCD_RESOURCE0, "rb") as f:
            m = mmap.mmap(f.fileno(), PSU_REG + 4, mmap.MAP_SHARED, mmap.PROT_READ)
            try:
                v = struct.unpack_from("<I", m, PSU_REG)[0]
            finally:
                m.close()
    except (OSError, ValueError):
        return None
    return bool(v & (1 << PSU_BITS[n]))
