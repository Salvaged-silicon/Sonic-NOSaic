# SONiC control-plane userspace on the netboot image

How the full SONiC control plane was run on the spare N3172TQ's busybox netboot
image (2026-12-11):

```
CONFIG_DB -> portsyncd/portmgrd/intfmgrd/neighsyncd/coppmgrd -> APPL_DB
FRR 10.7.1 (zebra + dplane_fpm_sonic) -> fpmsyncd -------------> APPL_DB
APPL_DB -> orchagent -> syncd -> libsai-nosaic -> chip
```

None of this is the real image build yet. It is what Phase 5's image needs to
carry, and the order things must start in.

## Files

| File | Runs on | What it does |
|---|---|---|
| `build-routing.sh <workdir>` | build host | Builds patched libnl, fpmsyncd, libyang 3.12.2, sonic-fib, and FRR 10.7.1 with SONiC's patches and `dplane_fpm_sonic`. Produces `frr10-fpm.tar.gz` for the switch's `/opt`. Installs nothing system-wide. |
| `sonic-setup.sh <libsai.gz> <daemons.tgz>` | switch | Stops everything, TFTPs libsai and the swss daemons, adds the busybox links the daemons exec, flushes redis (except CONFIG_DB), sets `notify-keyspace-events AKE`, loads `cfg_db.txt` into CONFIG_DB (comment lines stripped), unpacks the platform device directory (`device-n3172tq.tar.gz`) under `/usr/share/sonic/device` with the stock `/usr/share/sonic/{platform,hwsku}` links and `/host/machine.conf`, loads KNET. |
| `sonic-daemons.sh` | switch | After orchagent reaches APPLY VIEW: starts the swss daemons (teammgrd and teamsyncd too, when the LAG payload is present), then `frr-start.sh`. |
| `frr-start.sh` | switch | Starts fpmsyncd, mgmtd, zebra (`-M dplane_fpm_sonic`) and staticd, then applies `/etc/frr/frr.conf`. |
| `build-bgpcfgd.sh <workdir>` | build host | Builds `bgpcfgd-py.tar.gz` (unpacks to `/opt/py`): the host's Python 3.12 with a trimmed stdlib, jinja2/markupsafe/yaml/netaddr/lxml/natsort from Ubuntu debs, the in-tree swsscommon binding, sonic_py_common, bgpcfgd, sonic-cfggen, the docker-fpm-frr templates, and every non-glibc shared library they need. Also the platform layer: sonic_platform_base, thermalctld/psud/syseepromd, and the adt7462/pmbus_core/pmbus kernel modules from NOSaic's kernel tree (vermagic-checked against the switch kernel, `KDIR` overrides the path). `py-daemon` runs any of the Python daemons with their syslog calls sent to stderr. About 49 MB compressed, 144 MB unpacked. |
| `bgp-start.sh` | switch | After `frr-start.sh`: renders `bgpd.main.conf.j2` from CONFIG_DB with sonic-cfggen, loads it with `vtysh -f`, then starts bgpcfgd (log: `/tmp/bgpcfgd.out`). BGP peers then come from CONFIG_DB `BGP_NEIGHBOR`. |
| `pmon-start.sh` | switch | After `bgp-start.sh`: `platform-init.sh`, then thermalctld, psud and syseepromd (logs `/tmp/<daemon>.out`, pidfiles `/tmp/<daemon>.pid`). They fill STATE_DB FAN_INFO, FAN_DRAWER_INFO, TEMPERATURE_INFO, PSU_INFO and EEPROM_INFO from `device/cisco/x86_64-cisco_n3172tq-r0/sonic_platform`. |
| `platform-init.sh` | switch | Creates the board's i2c devices (PCA9548 mux with idle disconnect, ADT7462, IDPROM, two PMBus PSUs) and loads their modules. See the device directory's README. |
| `build-device.sh <out.tar.gz>` | build host | Packs `device/cisco/x86_64-cisco_n3172tq-r0` as `device-n3172tq.tar.gz`. |
| `build-l2.sh <out.tar.gz>` | build host | Builds vlanmgrd from the in-tree sonic-swss and packs it with the host's iproute2 `ip`/`bridge` and their non-glibc libraries. The output is `l2-payload.tar.gz`, which unpacks to `/opt/vlanmgrd` and `/opt/iproute2/`. |
| `build-lag.sh <out.tar.gz>` | build host | Needs `KERNEL_SRC` (the switch kernel's build tree) and `CROSS_COMPILE` (the toolchain that kernel was built with). Builds teamd/teamdctl from libteam 1.31 plus `src/libteam/patch`, teammgrd and teamsyncd from sonic-swss, and `team.ko` and its mode modules from `kernel-modules/team` (the board kernel has `CONFIG_NET_TEAM` unset). Packs them as `lag-payload.tar.gz`; `sonic-setup.sh` unpacks it to `/opt/team`, writes `/usr/bin/teamd` and `/usr/bin/teamdctl` wrappers and loads the modules, and `sonic-daemons.sh` starts teammgrd and teamsyncd. |
| `bridge-shim` | switch | Becomes `/sbin/bridge`: runs `/opt/iproute2/bridge` (vlanmgrd's `bridge vlan ...`). |
| `gen-port-cfg.sh <py-payload-dir>` | build host | Regenerates `cfg_db.txt`'s PORT block from the device directory's `port_config.ini` with sonic-cfggen (as a stock image builds PORT at first boot). |
| `sonic-proof.sh` | switch | One-screen report for a screenshot: chip on PCI, SAI config, running SONiC daemons, ports up, objects in ASIC_DB, FRR, platform sensors. Prints no addresses or MACs. Run `busybox tftp -g -r sonic-proof.sh -l /tmp/p.sh $TFTP; busybox sh /tmp/p.sh`. |
| `ip-shim` | switch | Becomes `/sbin/ip`. If the L2 payload's `/opt/iproute2/ip` is present it runs that. Otherwise it runs busybox ip, translating the two Loopback forms intfmgrd uses that busybox rejects. |
| `frr.conf`, `vtysh.conf` | switch | Minimal integrated FRR config. |
| `bash-shim` | switch | Becomes `/bin/bash`; cfgmgr execs `/bin/bash -c`. |
| `cfg_db.txt` | switch | CONFIG_DB seed: PORT (54 ports, generated by `gen-port-cfg.sh`), DEVICE_METADATA (bgp_asn 65100, placeholder MAC), FEATURE, port flex counters, ASIC sensor poller, CONFIG_DB_INITIALIZED. Loaded by `sonic-setup.sh`. |
| `cfg_db.local.txt.example` | switch | Site-specific overlay, loaded after `cfg_db.txt` when `cfg_db.local.txt` (gitignored) is on the TFTP server: the switch MAC, Loopback0 and interface addresses. |

The swss daemons tarball holds `portsyncd`, `neighsyncd`, `intfmgrd`,
`portmgrd` and `coppmgrd` from the `src/sonic-swss` build's `.libs/`, plus
`copp_cfg.json` and `bash-shim`. They link the same libraries as orchagent.
`copp_cfg.json` is `files/image_config/copp/copp_cfg.j2` rendered for a
non-Mgmt device, with `port_scaled_burst_size` = 100.

## Things the image lacked (each one cost a run)

- `/sbin/ip`, `/bin/bash`, `/bin/echo`, `/bin/grep`, `sysctl` on PATH. cfgmgr
  execs these by absolute path. The image has no `/sbin` or `/usr/sbin`
  directory, so `ln -sf` into them fails silently until they're created.
  Busybox `ip` covers everything intfmgrd and portmgrd issue except the
  Loopback forms: `ip link add Loopback0 mtu 65536 type dummy` ("File
  exists"; busybox takes `mtu` as the start of another argument) and `ip
  link show type dummy` ("dummy" is garbage). Plain `ip link add X type
  dummy` works. `ip-shim` translates the two.
- Loopback down with no 127.0.0.1. fpmsyncd binds 127.0.0.1:2620 and aborts
  with "Cannot assign requested address".
- No `/etc/passwd` or `/etc/group`. FRR's privs_init needs `root`, `frr` and
  `frrvty`.
- No `CONFIG_DB_INITIALIZED` key. Python's `ConfigDBConnector.connect()`
  waits for it forever, so sonic-cfggen `-d` and bgpcfgd hang without it.
- No Python. And Python's `syslog.syslog()` messages don't reach
  `/var/log/messages`, even with the image's own syslogd freshly restarted;
  cause not found. So `py-daemon` redirects SONiC daemons' syslog calls to
  stderr.
  - Don't start a second busybox syslogd. Each one replaces `/dev/log`, and
    killing it leaves the image's syslogd without a socket. The "Logging
    error ... Bad file descriptor" tracebacks in pmon's logs came from that
    (an earlier bgp-start.sh did it). Restarting the image's syslogd fixed
    them.
- No bare `cat` on PATH, only `busybox cat`. A `$(cat pidfile)` silently
  yields nothing.
- busybox `pkill -f` and `pgrep` didn't match the Python daemon or syslogd
  here. The start scripts keep pidfiles instead (the wrappers `exec` all the
  way down, so `$!` is the Python process). bgpcfgd ignores SIGTERM, so it
  gets SIGKILL afterwards.
- redis starts with `notify-keyspace-events ""`. Set it to `AKE`, or no
  CONFIG_DB change made after startup reaches a daemon.

## FRR / fpmsyncd compatibility

- Stock FRR (Ubuntu's 8.4 with `dplane_fpm_nl`) does not work with current
  fpmsyncd:
  - It puts the kernel table id (254) in `rtm_table`. fpmsyncd reads that
    field as a VRF ifindex and drops the route.
  - It does not send connected routes at all.
- SONiC's `dplane_fpm_sonic` sends the VRF id (0 for the default VRF) and
  sends connected routes. orchagent turns those into glean routes. Use
  SONiC's FRR.
- In FRR 10, mgmtd takes no `-f`. Apply config with `vtysh -b` after the
  daemons start. `vtysh -b` does not apply the `fpm address` line, so
  `frr-start.sh` sets it explicitly. Until it's set, `show fpm status` says
  "Disabled".
- fpmsyncd needs libnl with `rtnl_route_get_nh_id` (SONiC's RTA_NH_ID
  patch). Ship the patched `libnl-3.so.200` and `libnl-route-3.so.200` in
  `/opt`. They're a superset of stock libnl, so orchagent and syncd run fine
  against them.
- vtysh is built without PAM.
- Daemons started with stdout redirected to a file are block-buffered, so
  their `/tmp/*.log` can lag well behind. Don't conclude "no error" from it.
