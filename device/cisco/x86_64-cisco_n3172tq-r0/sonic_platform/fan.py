"""Fans: four NXA-FAN-30CFM-F trays, all on the ADT7462 (0x58, channel 0):
fanN_input is the tach (RPM), pwmN the duty (0-255), pwmN_enable=1 manual.

What the board doesn't tell us (NOSaic hardware.md), so neither do we:
- No presence line: a fan is reported present when it's turning (RPM > 0).
- Airflow direction: NX-OS gets it from somewhere not yet found -> "N/A".
- No maximum-RPM spec, so speed percentages are the PWM duty, not RPM/max.
"""
from sonic_platform_base.fan_base import FanBase
from . import i2c

ADT7462 = (0, 0x58)
MIN_DUTY_PERCENT = 25   # NOSaic's floor; the vendor idles at ~16% (0x28)


class Fan(FanBase):
    def __init__(self, index):
        FanBase.__init__(self)
        self._n = index + 1

    def _hw(self):
        return i2c.hwmon_dir(*ADT7462)

    def _rpm(self):
        hw = self._hw()
        return i2c.read_int("%s/fan%d_input" % (hw, self._n)) if hw else None

    def _duty_percent(self):
        hw = self._hw()
        v = i2c.read_int("%s/pwm%d" % (hw, self._n)) if hw else None
        return None if v is None else int(round(v * 100 / 255.0))

    def get_name(self):
        return "Fan%d" % self._n

    def get_presence(self):
        rpm = self._rpm()
        return rpm is not None and rpm > 0

    def get_model(self):
        return "NXA-FAN-30CFM-F"

    def get_serial(self):
        return "N/A"

    def get_status(self):
        return self.get_presence()

    def get_position_in_parent(self):
        return self._n

    def is_replaceable(self):
        return True

    def get_direction(self):
        return self.FAN_DIRECTION_NOT_APPLICABLE

    def get_speed_rpm(self):
        return self._rpm()

    def get_speed(self):
        return self._duty_percent()

    def get_target_speed(self):
        return self._duty_percent()

    def get_speed_tolerance(self):
        return 100   # speed is the duty itself; there is no RPM target to miss

    def set_speed(self, speed):
        hw = self._hw()
        if hw is None or not 0 <= speed <= 100:
            return False
        speed = max(speed, MIN_DUTY_PERCENT)
        return (i2c.write_str("%s/pwm%d_enable" % (hw, self._n), 1) and
                i2c.write_str("%s/pwm%d" % (hw, self._n), int(round(speed * 255 / 100.0))))

    def set_status_led(self, color):
        return False

    def get_status_led(self):
        return "N/A"
