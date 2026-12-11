"""PSUs: two NXA-PAC-500W, PMBus at 0x5b with PEC, read through the kernel's
generic pmbus hwmon driver. PSU1 is mux channel 3, PSU2 channel 2 (measured;
NOSaic board.yml).

There is no known presence or power-good line. As in NOSaic:
- present  = the pmbus driver bound (the supply answered);
- powergood = input voltage > 0 (a fitted supply without AC still answers
  PMBus, with in1_input = 0).
Values are matched by hwmon label (vin/vout1/iin/iout1/pin/pout1), not by
index, since the pmbus driver numbers channels by what the device reports.
"""
import glob
from sonic_platform_base.psu_base import PsuBase
from . import i2c

CHANNEL = {1: 3, 2: 2}
ADDR = 0x5b

# The generic pmbus driver reports this supply's OUTPUT voltage and current
# 10x too high. Measured on the spare unit (2026-12-11, PSU2 live): vout1 =
# 120000 mV, iout1 = 174000 mA, pout1 = 208 W. 120 V x 174 A is 20.9 kW, but
# 12.0 V x 17.4 A = 208.8 W matches pout1. The input side is consistent as
# reported (119 V x 1.859 A = 221 W vs pin 223 W). So vout1/iout1 are divided
# by 10. Probably the supply's VOUT_MODE/linear exponent; not root-caused.
OUTPUT_SCALE_FIX = 10.0


class Psu(PsuBase):
    def __init__(self, index):
        PsuBase.__init__(self)
        self._n = index + 1

    def _hw(self):
        return i2c.hwmon_dir(CHANNEL[self._n], ADDR)

    def _by_label(self, kind, label, scale):
        hw = self._hw()
        if hw is None:
            return None
        for lf in glob.glob("%s/%s*_label" % (hw, kind)):
            try:
                with open(lf) as f:
                    if f.read().strip() != label:
                        continue
            except OSError:
                continue
            v = i2c.read_int(lf[:-len("_label")] + "_input")
            return None if v is None else v / scale
        return None

    def get_name(self):
        return "PSU%d" % self._n

    def get_presence(self):
        return self._hw() is not None

    def get_model(self):
        return "NXA-PAC-500W"

    def get_serial(self):
        return "N/A"   # FRU EEPROM @0x53 not instantiated (size unknown)

    def get_revision(self):
        return "N/A"

    def get_status(self):
        return self.get_powergood_status()

    def get_position_in_parent(self):
        return self._n

    def is_replaceable(self):
        return True

    def get_input_voltage(self):
        return self._by_label("in", "vin", 1000.0)

    def get_voltage(self):
        return self._by_label("in", "vout1", 1000.0 * OUTPUT_SCALE_FIX)

    def get_input_current(self):
        return self._by_label("curr", "iin", 1000.0)

    def get_current(self):
        return self._by_label("curr", "iout1", 1000.0 * OUTPUT_SCALE_FIX)

    def get_power(self):
        return self._by_label("power", "pout1", 1000000.0)

    def get_temperature(self):
        hw = self._hw()
        v = i2c.read_int(hw + "/temp1_input") if hw else None
        return None if v is None else v / 1000.0

    def get_powergood_status(self):
        vin = self.get_input_voltage()
        return vin is not None and vin > 0

    def get_maximum_supplied_power(self):
        return 500.0

    def set_status_led(self, color):
        return False

    def get_status_led(self):
        return "N/A"
