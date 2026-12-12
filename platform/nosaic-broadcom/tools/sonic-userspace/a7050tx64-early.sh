#!/bin/sh
# Arista 7050TX-64: the board's own hardware, before the switch chip is
# touched. Run by ../sonic-boot/init from flash:/sonic/ before the BDE
# modules load, with D set to that directory.
#
# It is NOSaic's boot sequence for this board, run with NOSaic's own CLI
# (nosaic-switch cmd/nosaic, staged as flash:/sonic/nosaic) and NOSaic's own
# board description (platform/arista-7050tx-64/board.yml, staged as
# nosaic-board.yml). Nothing here is re-derived:
#   1. release-asic   the SCD holds the Trident2 -- and the DS100KR800
#                     repeater in front of Et51/Et52 -- in reset from power-on;
#                     this releases both and waits for the chip on PCI.
#   2. retimer        program the repeater's amplitude/de-emphasis from
#                     nosaic-retimer.conf (generated per switch by NOSaic's
#                     tools/mkretimer.sh). Without it Et51/Et52 receive and
#                     never transmit.
#   3. tx all on      enable every QSFP cage's transmitters.
#   4. thermal        NOSaic's cooling loop, kept running for as long as the
#                     switch is up. It is the only process on the SCD's SMBus
#                     (sonic_platform reads its log, never the bus).
# Each step reports and carries on: a board that comes up with dark ports is
# one that can be reached and looked at.
B=busybox
D=${D:-/mnt/bf/sonic}
say() { echo "A7050TX64-EARLY: $*"; }

$B mkdir -p /usr/bin /etc/nosaic /var/log
$B cp "$D/nosaic" /usr/bin/nosaic && $B chmod 755 /usr/bin/nosaic ||
    { say "no flash:/sonic/nosaic; the switch chip stays in reset"; exit 0; }
$B cp "$D/nosaic-board.yml" /etc/nosaic/board.yml ||
    { say "no flash:/sonic/nosaic-board.yml; the switch chip stays in reset"; exit 0; }
[ -f "$D/nosaic-retimer.conf" ] && $B cp "$D/nosaic-retimer.conf" /etc/nosaic/retimer.conf

if nosaic platform release-asic; then
    say "switch chip released"
else
    say "RELEASE FAILED -- the switch chip is not on the bus; syncd will fail"
fi

if [ -f /etc/nosaic/retimer.conf ]; then
    nosaic platform retimer --program > /var/log/nosaic-retimer.log 2>&1 &&
        say "repeater programmed" ||
        say "repeater NOT programmed (/var/log/nosaic-retimer.log): Et51/Et52 will not transmit"
else
    say "no nosaic-retimer.conf: Et51/Et52 will not transmit"
fi

nosaic platform tx all on > /var/log/nosaic-tx.log 2>&1 ||
    say "some cage transmitters did not enable (/var/log/nosaic-tx.log)"

# The cooling loop. It starts the fans at 100% and comes down, and sets
# 100% again whenever it exits; restarted if it dies. Its log is what
# sonic_platform reads, so it is cut back rather than allowed to grow.
$B setsid sh -c '
    while true; do
        nosaic platform thermal >> /var/log/nosaic-thermal.log 2>&1
        echo "thermal: loop exited ($?), restarting in 5 s" >> /var/log/nosaic-thermal.log
        busybox sleep 5
    done' < /dev/null > /dev/null 2>&1 &
$B setsid sh -c '
    while true; do
        busybox sleep 600
        if [ "$(busybox stat -c %s /var/log/nosaic-thermal.log 2>/dev/null || echo 0)" -gt 1048576 ]; then
            # In place, not mv: the loop holds the file open for append, and
            # a renamed-over file would leave it writing to the old one.
            busybox tail -200 /var/log/nosaic-thermal.log > /tmp/nosaic-thermal.cut &&
                busybox cat /tmp/nosaic-thermal.cut > /var/log/nosaic-thermal.log
        fi
    done' < /dev/null > /dev/null 2>&1 &
say "cooling loop started (/var/log/nosaic-thermal.log)"
