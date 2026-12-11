"""Locate the board's i2c devices and their hwmon directories.

The parts sit behind a PCA9548 mux (0x70) on the PCH's i801 SMBus, and are
created at boot by platform-init.sh. Adapter numbers depend on probe order,
so a mux channel is resolved through the mux's own channel-N symlink, never
hard-coded.
"""
import glob
import os

SYS = "/sys/bus/i2c/devices"


def _parent():
    for a in glob.glob(SYS + "/i2c-*"):
        try:
            with open(a + "/name") as f:
                # e.g. "SMBus I801 adapter at efa0" (the I/O base varies)
                if f.read().strip().startswith("SMBus I801 adapter"):
                    return a.rsplit("i2c-", 1)[1]
        except OSError:
            pass
    return None


def channel_bus(channel):
    """Kernel adapter number of mux channel `channel`, or None."""
    p = _parent()
    if p is None:
        return None
    link = os.path.realpath("%s/%s-0070/channel-%d" % (SYS, p, channel))
    base = os.path.basename(link)
    return base[4:] if base.startswith("i2c-") else None


def device_dir(channel, addr):
    """sysfs dir of the device at `addr` on mux channel `channel`, or None."""
    bus = channel_bus(channel)
    if bus is None:
        return None
    d = "%s/%s-%04x" % (SYS, bus, addr)
    return d if os.path.isdir(d) else None


def hwmon_dir(channel, addr):
    """hwmon dir bound to that device, or None (absent or no driver bound)."""
    d = device_dir(channel, addr)
    if d is None:
        return None
    hw = glob.glob(d + "/hwmon/hwmon*")
    return hw[0] if hw else None


def read_int(path):
    try:
        with open(path) as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def write_str(path, value):
    try:
        with open(path, "w") as f:
            f.write(str(value))
        return True
    except OSError:
        return False
