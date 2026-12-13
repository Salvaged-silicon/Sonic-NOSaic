"""Fans: four trays on the Crow CPU card's fan CPLD, commanded together by
NOSaic's cooling loop (see nosaic.py), which owns them. SONiC does not set
fan speeds on this board (fancontrol is skipped and set_speed refuses):
two controllers on one fan is how a box overheats.

Reported: the duty the loop last commanded, which applies to all four.
Not reported: per-fan RPM and presence, which the CPLD has but which would
mean a second process on the SMBus beside the loop.
"""
from sonic_platform_base.fan_base import FanBase
from . import nosaic


class Fan(FanBase):
    def __init__(self, index):
        FanBase.__init__(self)
        self._n = index + 1

    def get_name(self):
        return "Fan%d" % self._n

    def get_presence(self):
        return nosaic.fan_duty() is not None

    def get_model(self):
        return "N/A"

    def get_serial(self):
        return "N/A"

    def get_status(self):
        return self.get_presence()

    def get_position_in_parent(self):
        return self._n

    def is_replaceable(self):
        return True

    def get_direction(self):
        # This unit is DCS-7050TX-64-R (rear-to-front air); the -F variant
        # exists, and nothing read here tells them apart.
        return self.FAN_DIRECTION_NOT_APPLICABLE

    def get_speed_rpm(self):
        return None

    def get_speed(self):
        return nosaic.fan_duty()

    def get_target_speed(self):
        return nosaic.fan_duty()

    def get_speed_tolerance(self):
        return 100

    def set_speed(self, speed):
        return False

    def set_status_led(self, color):
        return False

    def get_status_led(self):
        return "N/A"
