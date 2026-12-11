from sonic_platform_base.fan_drawer_base import FanDrawerBase
from .fan import Fan


class FanDrawer(FanDrawerBase):
    """One fan tray = one fan (the ADT7462 has one tach per tray)."""

    def __init__(self, index):
        FanDrawerBase.__init__(self)
        self._index = index
        self._fan_list.append(Fan(index))

    def get_name(self):
        return "FanTray%d" % (self._index + 1)

    def get_presence(self):
        return self._fan_list[0].get_presence()

    def get_model(self):
        return "NXA-FAN-30CFM-F"

    def get_serial(self):
        return "N/A"

    def get_status(self):
        return self._fan_list[0].get_status()

    def get_position_in_parent(self):
        return self._index + 1

    def is_replaceable(self):
        return True

    def set_status_led(self, color):
        return False

    def get_status_led(self):
        return "N/A"

    def get_maximum_consumed_power(self):
        return None
