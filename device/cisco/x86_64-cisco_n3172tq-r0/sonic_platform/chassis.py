"""Chassis for the Cisco Nexus 3172TQ.

Covered: 4 fans (one per tray), 2 PSUs, 4 board temperatures, system EEPROM.
Not covered, because how the board does them isn't known yet (NOSaic
hardware.md / todo.md): QSFP presence/reset/LPMode/EEPROM (so no Sfp objects;
xcvrd is skipped in pmon_daemon_control.json), chassis and port LEDs,
watchdog, reboot cause, fan airflow direction.
"""
from sonic_platform_base.chassis_base import ChassisBase
from .eeprom import Eeprom
from .fan_drawer import FanDrawer
from .psu import Psu
from .thermal import Thermal, SENSORS

NUM_FAN_TRAYS = 4
NUM_PSUS = 2


class Chassis(ChassisBase):
    def __init__(self):
        ChassisBase.__init__(self)
        self._eeprom = Eeprom()
        for i in range(NUM_FAN_TRAYS):
            d = FanDrawer(i)
            self._fan_drawer_list.append(d)
            self._fan_list.extend(d.get_all_fans())
        for i in range(NUM_PSUS):
            self._psu_list.append(Psu(i))
        for i in range(len(SENSORS)):
            self._thermal_list.append(Thermal(i))

    def get_name(self):
        return "Nexus-3172TQ"

    def get_presence(self):
        return True

    def get_model(self):
        r = self._eeprom.read_chassis_record() or {}
        return r.get("model") or "N3K-C3172TQ-10GT"

    def get_serial(self):
        r = self._eeprom.read_chassis_record() or {}
        return r.get("serial") or "N/A"

    def get_revision(self):
        r = self._eeprom.read_chassis_record() or {}
        return r.get("rev") or "N/A"

    def get_status(self):
        return True

    def get_position_in_parent(self):
        return -1

    def is_replaceable(self):
        return False

    def get_base_mac(self):
        r = self._eeprom.read_chassis_record() or {}
        return r.get("mac")

    def get_system_eeprom_info(self):
        return self._eeprom.get_tlv_dict()

    def get_eeprom(self):
        return self._eeprom

    def get_reboot_cause(self):
        return (self.REBOOT_CAUSE_NON_HARDWARE, "Unknown (no reboot-cause register known)")

    def get_watchdog(self):
        return None
