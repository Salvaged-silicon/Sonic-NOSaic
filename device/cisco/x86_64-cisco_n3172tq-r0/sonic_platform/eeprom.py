"""System EEPROM: a Cisco IDPROM (24c512 @0x52, mux channel 0), not ONIE
TlvInfo. Two 4096-byte records, board then chassis, each starting 0xab 0xab.

Field offsets were measured by NOSaic on one unit (unit A;
nosaic-switch internal/platformhal/n3172tq/idprom.go -- Cisco doesn't publish
the layout) and match a second unit, the Sonic-NOSaic spare (unit B),
byte for byte (2026-12-11). As in NOSaic: a record without the magic is
refused, and a field that reads empty or unprintable is dropped rather than
reported -- a plausible wrong serial is worse than none.

SONiC's consumers (syseepromd -> STATE_DB EEPROM_INFO, `show platform
syseeprom`, get_system_eeprom_info) all speak ONIE TlvInfo, so read_eeprom()
returns a TlvInfo image *built from* the decoded chassis record, with a real
CRC-32, and the upstream TlvInfoDecoder does everything else unchanged.
"""
from sonic_platform_base.sonic_eeprom.eeprom_tlvinfo import TlvInfoDecoder
from . import i2c

RECORD = 4096
BOARD, CHASSIS = 0, 1
OFF = {"vendor": 14, "model": 34, "serial": 54, "part": 74, "rev": 90}
OFF_MAC, OFF_MAC_COUNT, FIELD_MAX = 184, 190, 20
PLATFORM = "x86_64-cisco_n3172tq-r0"


def _field(rec, off):
    b = rec[off:off + FIELD_MAX].split(b"\0", 1)[0]
    try:
        s = b.decode("ascii").strip()
    except UnicodeDecodeError:
        return None
    if not s or any(c < " " or c > "~" for c in s):
        return None
    return s


def parse_record(image, n):
    """Decode record n of a whole-PROM image; None if it isn't a record."""
    rec = image[n * RECORD:(n + 1) * RECORD]
    if len(rec) < RECORD or rec[0] != 0xab or rec[1] != 0xab:
        return None
    d = {k: _field(rec, o) for k, o in OFF.items()}
    mac = rec[OFF_MAC:OFF_MAC + 6]
    if any(mac):
        d["mac"] = ":".join("%02x" % c for c in mac)
        d["mac_count"] = (rec[OFF_MAC_COUNT] << 8) | rec[OFF_MAC_COUNT + 1]
    return d


class Eeprom(TlvInfoDecoder):
    def __init__(self):
        self._chassis = None
        TlvInfoDecoder.__init__(self, self._path() or "", 0, "", True)

    def _path(self):
        d = i2c.device_dir(0, 0x52)
        return None if d is None else d + "/eeprom"

    def read_chassis_record(self):
        if self._chassis is None:
            p = self._path()
            if p is None:
                return None
            try:
                with open(p, "rb") as f:
                    image = f.read(2 * RECORD)
            except OSError:
                return None
            self._chassis = parse_record(image, CHASSIS)
        return self._chassis

    def _tlvs(self):
        """(code, value-string) pairs from the chassis record."""
        r = self.read_chassis_record()
        if not r:
            return []
        out = []
        for code, key in ((self._TLV_CODE_PRODUCT_NAME, "model"),
                          (self._TLV_CODE_PART_NUMBER, "part"),
                          (self._TLV_CODE_SERIAL_NUMBER, "serial"),
                          (self._TLV_CODE_MAC_BASE, "mac"),
                          (self._TLV_CODE_LABEL_REVISION, "rev"),
                          (self._TLV_CODE_MAC_SIZE, "mac_count"),
                          (self._TLV_CODE_MANUF_NAME, "vendor"),
                          (self._TLV_CODE_VENDOR_NAME, "vendor")):
            if r.get(key) is not None:
                out.append((code, str(r[key])))
        out.append((self._TLV_CODE_PLATFORM_NAME, PLATFORM))
        return out

    def read_eeprom(self):
        """A TlvInfo image built from the IDPROM; None if it can't be read."""
        tlvs = self._tlvs()
        if not tlvs:
            return None
        body = bytearray()
        for code, value in tlvs:
            body += self.encoder((code,), value)
        n = len(body) + 6   # + the CRC TLV
        e = bytearray(self._TLV_INFO_ID_STRING) + bytearray(
            [self._TLV_INFO_VERSION, (n >> 8) & 0xff, n & 0xff]) + body
        e += bytearray([self._TLV_CODE_CRC_32, 4])
        e += self.encode_checksum(self.calculate_checksum(e))
        return e

    def get_tlv_dict(self):
        """{'0x21': 'N3K-C3172TQ-10GT', ...} as get_system_eeprom_info wants."""
        return {"0x%02X" % code: value for code, value in self._tlvs()}
