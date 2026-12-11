#!/bin/bash
# Build bgpcfgd-py.tar.gz: a self-contained Python runtime plus SONiC's
# bgpcfgd and sonic-cfggen, for the netboot image (which has no Python).
#
# usage: build-bgpcfgd.sh <workdir>
#
# Unpacks on the switch under /opt (see bgp-start.sh):
#   py/bin/python3.12          the build host's interpreter (Ubuntu 24.04)
#   py/bin/python3             wrapper: PYTHONHOME + LD_LIBRARY_PATH
#   py/bin/sonic-cfggen, py/bin/bgpcfgd
#   py/lib/python3.12/         stdlib, trimmed (no tests/tk/idle/ensurepip)
#   py/lib/python3.12/site-packages/
#        jinja2 markupsafe yaml netaddr lxml natsort   Ubuntu debs, extracted
#        swsscommon                                    this tree's pyext build
#                                                      (/usr/local, installed by
#                                                      the swss-common build)
#        sonic_py_common bgpcfgd, sonic-config-engine modules   from src/
#        sonic_yang.py                                 stub, see below
#   py/lib/so/                 every non-glibc shared library those need
#   py/templates/              dockers/docker-fpm-frr/frr (the FRR templates)
#   py/modules/                adt7462/pmbus_core/pmbus .ko for platform-init.sh
#   py/constants.yml           src/sonic-config-engine/tests/data/constants.yml
#                              (the image's own files/image_config copy isn't in
#                              this tree)
#
# sonic_yang stub: sonic-cfggen imports sonic_yang unconditionally but only
# uses it for -Y (YANG input); the real module needs the libyang Python
# stack. The stub raises if anything actually constructs it.
set -euo pipefail
WORK=$(mkdir -p "$1" && cd "$1" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SRC=$TOP/src
PYV=3.12
P=$WORK/payload/py
SITE=$P/lib/python$PYV/site-packages

rm -rf "$WORK/debs" "$WORK/x" "$WORK/payload"
mkdir -p "$WORK/debs" "$WORK/x" "$P/bin" "$P/lib/so" "$SITE"

# 1. Python packages from Ubuntu, extracted (nothing installed on the host).
(cd "$WORK/debs" && apt-get download python3-jinja2 python3-markupsafe python3-yaml \
    python3-netaddr python3-lxml libxslt1.1 python3-natsort >/dev/null)
for d in "$WORK"/debs/*.deb; do dpkg-deb -x "$d" "$WORK/x"; done
cp -a "$WORK"/x/usr/lib/python3/dist-packages/{jinja2,markupsafe,yaml,_yaml,netaddr,lxml,natsort} "$SITE/"
cp -a "$WORK"/x/usr/lib/x86_64-linux-gnu/libxslt.so.* "$WORK"/x/usr/lib/x86_64-linux-gnu/libexslt.so.* "$P/lib/so/"

# 2. Interpreter and stdlib.
cp /usr/bin/python$PYV "$P/bin/"
tar -C /usr/lib -cf - --exclude="python$PYV/test" --exclude="python$PYV/idlelib" \
    --exclude="python$PYV/tkinter" --exclude="python$PYV/turtledemo" \
    --exclude="python$PYV/ensurepip" --exclude="python$PYV/lib2to3" \
    --exclude="python$PYV/dist-packages" --exclude="python$PYV/site-packages" \
    --exclude='__pycache__' --exclude='_tkinter*' "python$PYV" | tar -C "$P/lib" -xf -

# 3. SONiC Python: swsscommon binding, sonic_py_common, bgpcfgd, sonic-cfggen.
# Taken from the in-tree swss-common build, not /usr/local: an installed
# copy can predate schema.h changes (it once lacked every CFG_*_TABLE_NAME
# that bgpcfgd needs).
SWSS=$SRC/sonic-swss-common
test -f "$SWSS/pyext/py3/.libs/_swsscommon.so.0.0.0" ||
    { echo "build swss-common first (make pyext/py3/_swsscommon.la in $SWSS)"; exit 1; }
mkdir -p "$SITE/swsscommon"
cp "$SWSS"/pyext/py3/{__init__,swsscommon,redis}.py "$SITE/swsscommon/"
cp "$SWSS/pyext/py3/.libs/_swsscommon.so.0.0.0" "$SITE/swsscommon/_swsscommon.so"
cp -L "$SWSS/common/.libs/libswsscommon.so.0" "$P/lib/so/"
cp -a "$SRC/sonic-py-common/sonic_py_common" "$SITE/"
cp -a "$SRC/sonic-bgpcfgd/bgpcfgd" "$SITE/"
for m in minigraph minigraph_ext portconfig config_samples asic_sensors_config \
         gearbox_sensors_config smartswitch_config openconfig_acl redis_bcc \
         sonic_yang_cfg_generator; do
    test -f "$SRC/sonic-config-engine/$m.py" && cp "$SRC/sonic-config-engine/$m.py" "$SITE/"
done
cat > "$SITE/sonic_yang.py" <<'EOF'
"""Stub: this image has no libyang Python stack. sonic-cfggen imports this
module unconditionally but only uses it for -Y (YANG input)."""
class SonicYang(object):
    def __init__(self, *a, **k):
        raise RuntimeError("sonic_yang is not available in this image")
EOF
cp "$SRC/sonic-config-engine/sonic-cfggen" "$P/bin/sonic-cfggen.py"

# Platform layer: the base classes the board's sonic_platform package
# (device/cisco/x86_64-cisco_n3172tq-r0/sonic_platform, found through
# /usr/share/sonic/platform on PYTHONPATH) builds on, and the pmon daemons
# that publish it to STATE_DB.
cp -a "$SRC/sonic-platform-common/sonic_platform_base" "$SITE/"
for d in thermalctld psud syseepromd; do
    cp "$SRC/sonic-platform-daemons/sonic-$d/scripts/$d" "$P/bin/$d.py"
done

# Kernel modules platform-init.sh loads (the netboot kernel builds them as
# modules and the image has no /lib/modules): from NOSaic's kernel tree, the
# kernel the switch boots. No MODVERSIONS in that config, so vermagic is the
# whole compatibility check; refuse anything that doesn't match.
KDIR=${KDIR:-$HOME/projects/nosaic-switch/.cache/pkg/linux/x86_64/src/linux-6.12.105}
WANT_VERMAGIC="6.12.105 SMP preempt mod_unload "
mkdir -p "$P/modules"
for m in hwmon/adt7462 hwmon/pmbus/pmbus_core hwmon/pmbus/pmbus; do
    ko=$KDIR/drivers/$m.ko
    test -f "$ko" || { echo "missing $ko (build the NOSaic kernel, or set KDIR)"; exit 1; }
    vm=$(modinfo -F vermagic "$ko")
    [ "$vm" = "$WANT_VERMAGIC" ] || { echo "$ko: vermagic '$vm' != '$WANT_VERMAGIC'"; exit 1; }
    cp "$ko" "$P/modules/"
done

# 4. Shared libraries: everything the interpreter and the extension modules
#    link against, except glibc itself.
{ ldd "$P/bin/python$PYV"; find "$P" -name '*.so' -o -name '*.so.*' | xargs -r ldd 2>/dev/null || true; } |
    awk '$2 == "=>" && $3 ~ /^\// {print $3}' | sort -u |
    grep -vE '/(libc|libm|libpthread|libdl|librt|ld-linux-x86-64)\.so' |
    while read -r lib; do
        case "$lib" in "$P"/*) continue ;; esac
        test -e "$P/lib/so/$(basename "$lib")" || cp -L "$lib" "$P/lib/so/"
    done

# 5. Templates, constants, wrappers.
cp -a "$TOP/dockers/docker-fpm-frr/frr" "$P/templates"
cp "$SRC/sonic-config-engine/tests/data/constants.yml" "$P/constants.yml"
cat > "$P/bin/python3" <<'EOF'
#!/bin/sh
export PYTHONHOME=/opt/py PYTHONDONTWRITEBYTECODE=1
# Ubuntu's python only looks in dist-packages; the platform dir holds the
# board's sonic_platform package.
export PYTHONPATH=/opt/py/lib/python3.12/site-packages:/usr/share/sonic/platform
export LD_LIBRARY_PATH=/opt/py/lib/so${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
exec /opt/py/bin/python3.12 "$@"
EOF
cat > "$P/bin/sonic-cfggen" <<'EOF'
#!/bin/sh
exec /opt/py/bin/python3 /opt/py/bin/sonic-cfggen.py "$@"
EOF
# SONiC's Python daemons log only through syslog.syslog(), which doesn't
# work on the netboot image. py-daemon sends those calls to stderr, then
# runs the daemon: py-daemon <script.py | -m module> [args...].
cat > "$P/bin/py-daemon" <<'PYD'
#!/bin/sh
exec /opt/py/bin/python3 -c "
import runpy, sys, syslog
L = {0:'EMERG',1:'ALERT',2:'CRIT',3:'ERR',4:'WARN',5:'NOTICE',6:'INFO',7:'DEBUG'}
syslog.syslog = lambda *a: print(L.get(a[0] & 7, '?') if len(a) > 1 else 'INFO', a[-1], file=sys.stderr, flush=True)
syslog.openlog = lambda *a, **k: None
sys.argv = sys.argv[1:]
if sys.argv[0] == '-m':
    sys.argv = sys.argv[1:]
    runpy.run_module(sys.argv[0], run_name='__main__', alter_sys=True)
else:
    runpy.run_path(sys.argv[0], run_name='__main__')" "$@"
PYD
# bgpcfgd/main.py has no __main__ guard, so it runs through a stub script.
printf 'from bgpcfgd.main import main\nmain()\n' > "$P/bin/bgpcfgd.py"
printf '#!/bin/sh\nexec /opt/py/bin/py-daemon /opt/py/bin/bgpcfgd.py "$@"\n' > "$P/bin/bgpcfgd"
for d in thermalctld psud syseepromd; do
    printf '#!/bin/sh\nexec /opt/py/bin/py-daemon /opt/py/bin/%s.py "$@"\n' $d > "$P/bin/$d"
done
chmod +x "$P/bin/python3" "$P/bin/sonic-cfggen" "$P/bin/py-daemon" "$P/bin/bgpcfgd" \
    "$P/bin/thermalctld" "$P/bin/psud" "$P/bin/syseepromd"
cp "$HERE/bgp-start.sh" "$HERE/pmon-start.sh" "$HERE/platform-init.sh" "$P/"
strip --strip-unneeded "$P"/lib/so/*.so* 2>/dev/null || true

(cd "$WORK/payload" && tar czf "$WORK/bgpcfgd-py.tar.gz" py)
ls -la "$WORK/bgpcfgd-py.tar.gz"
du -sh "$P"
