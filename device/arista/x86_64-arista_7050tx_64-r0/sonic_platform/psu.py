"""PSUs: presence from the SCD's presence bits (see nosaic.py). Which bit is
which supply is not established -- NOSaic labels them "psu1?"/"psu2?" -- so
PSU1/PSU2 here may be the wrong way round.

Power-good, voltages and currents are on PMBus behind the SCD's SMBus and
are not read (see nosaic.py for why). get_powergood_status() reports
presence, which on this unit is known to overstate it: one supply has no
AC feed.
"""
from sonic_platform_base.psu_base import PsuBase
from . import nosaic


class Psu(PsuBase):
    def __init__(self, index):
        PsuBase.__init__(self)
        self._n = index + 1

    def get_name(self):
        return "PSU%d" % self._n

    def get_presence(self):
        return bool(nosaic.psu_present(self._n))

    def get_model(self):
        return "N/A"

    def get_serial(self):
        return "N/A"

    def get_revision(self):
        return "N/A"

    def get_status(self):
        return self.get_presence()

    def get_position_in_parent(self):
        return self._n

    def is_replaceable(self):
        return True

    def get_voltage(self):
        return None

    def get_current(self):
        return None

    def get_power(self):
        return None

    def get_temperature(self):
        return None

    def get_powergood_status(self):
        return self.get_presence()

    def set_status_led(self, color):
        return False

    def get_status_led(self):
        return "N/A"
