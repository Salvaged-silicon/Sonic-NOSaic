# Lab drivers for the spare N3172TQ (SONiC on libsai-nosaic)

Every hardware result in `../../CHECKLIST.md` since Phase 4 was produced
with these. They drive the switch's serial console through a terminal
server, which takes **one telnet session at a time** and needs a few
seconds to free up between sessions. Files reach the switch by TFTP (`sudo
cp` them into the TFTP root first).

Lab addresses live in `lab.env`, which is gitignored: copy
`lab.env.example` and fill in the console server and ports, the TFTP
server, and the switch's base MAC. The switch-side scripts get the TFTP
server from `hwsonic.sh`, and site-specific CONFIG_DB entries (MAC,
interface addresses) go in `../sonic-userspace/cfg_db.local.txt`.

| Script | Use |
|---|---|
| `hwsonic.sh <libsai.gz> <log> [tail]` | Full bring-up: `sonic-setup.sh` (stop all, TFTP libsai + swss daemons, load `cfg_db.txt`) → syncd (`-p /usr/share/sonic/hwsku/sai.profile`) → orchagent until APPLY VIEW → `sonic-daemons.sh` (swss daemons, FRR, bgpcfgd, pmon), then watches for crashes. Env: `WATCH` seconds to watch afterwards (180 catches trap installs); `SENV` env for syncd (e.g. `NOSAIC_CPUQ_STATS=1`); `MODE` (default `-z redis_sync`; async is untested); `DAEMONS` tarball name. |
| `runchk.sh <chk.sh> <log>` | Runs one check script on the switch: TFTPs it to `/tmp/c.sh` and runs it with `busybox sh`. The script must end with `echo CHK""_DONE` (split so the echoed command line doesn't match). Read the result with `sed -n '/sh \/tmp\/c.sh/,$p' <log>`. |
| `nos3172.exp "<cmd>"` | One command on the NOSaic 3172TQ (far end of Ethernet48), console port 2007, admin shell; use `doas busybox ip ...` there. |

Console pitfalls:
- Write the log to a real file, not `/dev/stdout`.
- Don't pipe syncd through `tee`. It buffers, hides "starting main loop", and
  hwsonic reports SYNCD_TIMEOUT.
- If a check script hangs, the console stays busy and every later
  `runchk.sh` times out silently. Ctrl-C didn't free it; Ctrl-\ (SIGQUIT,
  `\034`) did.
- Far-end rules (runtime-only `ip addr`/`ip route`, remove after each test;
  nothing on the NOSaic 3172TQ's lo, which is in OSPF/OSPFv3 area 0) are in
  the session notes and CHECKLIST.
