"""Board temperatures: the ADT7462 (0x58, mux channel 0) is the only
temperature sensor on the board. Thresholds are the vendor SPROM's minor /
major values (NOSaic board.yml). temp1 is the ADT7462's own die and has no
vendor threshold.

The ASIC die temperature isn't here: it's read through the SDK, which syncd
owns (SAI_SWITCH_ATTR_TEMP_LIST, not implemented in libsai-nosaic yet).
"""
from sonic_platform_base.thermal_base import ThermalBase
from . import i2c

ADT7462 = (0, 0x58)
# (sysfs index, name, high (minor), high critical (major))
SENSORS = [
    (1, "Fan-Ctrl", None, None),
    (2, "Front-Left", 60.0, 70.0),
    (3, "Front-Right", 56.0, 70.0),
    (4, "Back", 46.0, 70.0),
]


class Thermal(ThermalBase):
    def __init__(self, index):
        ThermalBase.__init__(self)
        self._idx, self._name, self._high, self._crit = SENSORS[index]
        self._min = None
        self._max = None

    def _hw(self):
        return i2c.hwmon_dir(*ADT7462)

    def get_name(self):
        return self._name

    def get_presence(self):
        return self._hw() is not None

    def get_model(self):
        return "ADT7462"

    def get_serial(self):
        return "N/A"

    def get_status(self):
        return self.get_temperature() is not None

    def get_position_in_parent(self):
        return self._idx

    def is_replaceable(self):
        return False

    def get_temperature(self):
        hw = self._hw()
        v = i2c.read_int("%s/temp%d_input" % (hw, self._idx)) if hw else None
        if v is None:
            return None
        t = v / 1000.0
        self._min = t if self._min is None else min(self._min, t)
        self._max = t if self._max is None else max(self._max, t)
        return t

    def get_high_threshold(self):
        return self._high

    def get_high_critical_threshold(self):
        return self._crit

    def get_low_threshold(self):
        return None

    def get_low_critical_threshold(self):
        return None

    def set_high_threshold(self, temperature):
        return False

    def set_low_threshold(self, temperature):
        return False

    def get_minimum_recorded(self):
        return self._min

    def get_maximum_recorded(self):
        return self._max
