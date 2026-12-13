"""Chassis for the Arista DCS-7050TX-64.

Covered: 4 fan trays (duty only), 2 PSUs (presence only), 4 temperatures,
all through NOSaic's platform layer (nosaic.py).
Not covered: the system EEPROM (the board's prefdl has not been read under
NOSaic yet, so syseepromd is skipped), transceivers (xcvrd skipped),
chassis/port LEDs (NOSaic's loop drives the chassis lamps; the copper port
LEDs are libsai-nosaic's), watchdog, reboot cause.
"""
from sonic_platform_base.chassis_base import ChassisBase
from .fan_drawer import FanDrawer
from .psu import Psu
from .thermal import Thermal, SENSORS

NUM_FAN_TRAYS = 4
NUM_PSUS = 2


class Chassis(ChassisBase):
    def __init__(self):
        ChassisBase.__init__(self)
        for i in range(NUM_FAN_TRAYS):
            d = FanDrawer(i)
            self._fan_drawer_list.append(d)
            self._fan_list.extend(d.get_all_fans())
        for i in range(NUM_PSUS):
            self._psu_list.append(Psu(i))
        for i in range(len(SENSORS)):
            self._thermal_list.append(Thermal(i))

    def get_name(self):
        return "Arista-7050TX-64"

    def get_presence(self):
        return True

    def get_model(self):
        return "DCS-7050TX-64"

    def get_serial(self):
        return "N/A"

    def get_revision(self):
        return "N/A"

    def get_status(self):
        return True

    def get_position_in_parent(self):
        return -1

    def is_replaceable(self):
        return False

    def get_base_mac(self):
        return None

    def get_reboot_cause(self):
        return (self.REBOOT_CAUSE_NON_HARDWARE, "Unknown (no reboot-cause register read)")

    def get_watchdog(self):
        return None
