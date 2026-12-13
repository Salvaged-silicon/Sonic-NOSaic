"""Board temperatures: two MAX6658s on the SCD's SMBus, each with its own
die (board, cpu-board) and one remote diode (front-panel, back-panel),
read by NOSaic's cooling loop (see nosaic.py). Names are NOSaic's.

No thresholds are reported: none have been measured for this board. The
cooling band NOSaic runs (25-40 °C to fan floor-100%) is a control curve,
not an alarm level.
"""
from sonic_platform_base.thermal_base import ThermalBase
from . import nosaic

SENSORS = ["board", "front-panel", "cpu-board", "back-panel"]


class Thermal(ThermalBase):
    def __init__(self, index):
        ThermalBase.__init__(self)
        self._idx = index
        self._name = SENSORS[index]
        self._min = None
        self._max = None

    def get_name(self):
        return self._name

    def get_presence(self):
        return True

    def get_model(self):
        return "MAX6658"

    def get_serial(self):
        return "N/A"

    def get_status(self):
        return self.get_temperature() is not None

    def get_position_in_parent(self):
        return self._idx + 1

    def is_replaceable(self):
        return False

    def get_temperature(self):
        t = nosaic.temperature(self._name)
        if t is not None:
            self._min = t if self._min is None else min(self._min, t)
            self._max = t if self._max is None else max(self._max, t)
        return t

    def get_high_threshold(self):
        return None

    def get_high_critical_threshold(self):
        return None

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
