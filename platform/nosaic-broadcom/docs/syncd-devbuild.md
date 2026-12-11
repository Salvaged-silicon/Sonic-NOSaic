# `syncd` starts clean against `libsai-nosaic.so`

**Confirmed 2026-12-10, on the dev machine (x86, not yet the Nexus 3172TQ
itself).** This is Phase 4's first real milestone: `syncd` -- the actual
sonic-sairedis binary, built from this repo's own `src/sonic-sairedis`,
unmodified -- initializes against our SAI library, completes a cold hard
reinit, and sits in its normal steady-state main loop. No crash, no vendor
code changes.

```
:- apiInitialize: sai_api_query failed for 67 apis
:- apiInitialize: SAI API vendor version: 11902
:- apiInitialize: SAI API min version: 10900
:- apiInitialize: SAI API headers version: 11902
:- Syncd: libsai api version: 11902
:- Syncd: syncd started
:- onSyncdStart: performing hard reinit since COLD start was performed
:- readAsicState: loaded 0 switches
:- onSyncdStart: hard reinit succeeded
:- run: syncd listening for events
:- run: starting main loop
```

The "67 apis" NOT_IMPLEMENTED is exactly the LAG/ACL/policer/buffer/QoS/etc.
gap documented in `CHECKLIST.md` -- confirmed harmless here the same way it
was confirmed by reading `VendorSai.cpp` directly: it's a notice, not a
startup failure.

**What this proves:** the whole software stack boundary -- `sai_api_query`'s
category dispatch, `sai_query_api_version`'s version number, `sai_log_set`,
the object-ID encoding `sai_object_type_query`/`sai_switch_id_query` rely on
-- is wired correctly against real, unmodified `sonic-sairedis` code, not
just our own `test/main.c` harness's assumptions about what SAI expects.

**What this does NOT prove:** nothing here ran on the Nexus 3172TQ, and no
switch/port/etc. was actually created through `syncd` -- `readAsicState:
loaded 0 switches` is an empty cold start with nothing in `ASIC_DB` yet,
because `orchagent`/`swss` (which populate it from `CONFIG_DB`) wasn't
running. Proving the chip-driving path still means getting an `ASIC_DB`
entry in front of `syncd` and watching it call through to OpenBCM, the same
way `test/main.c` already does directly -- just through the real pipeline
this time.

## How to reproduce this locally (dev machine, not the netboot environment)

None of this is SONiC's normal Docker/dpkg build -- it's `sonic-sairedis`
and `sonic-swss-common` built directly with autotools, linked straight
against `libsai-nosaic.so`, bypassing the full platform-packaging pipeline
documented for the real build (which doesn't exist for this platform yet --
see `CHECKLIST.md`'s Phase 4 item). Useful for proving the SAI/syncd
boundary fast; not a substitute for the real packaged build eventually
needed for Phase 5.

### Dependencies (apt, Ubuntu/Debian)

```sh
sudo apt-get install -y \
  autoconf automake libtool pkg-config build-essential \
  libhiredis-dev libnl-3-dev libnl-genl-3-dev libnl-route-3-dev libnl-nf-3-dev \
  libzmq3-dev nlohmann-json3-dev uuid-dev libboost-all-dev \
  libgmock-dev libgtest-dev doxygen graphviz aspell autoconf-archive \
  python3-dev redis-server
```

### Build `sonic-swss-common`

```sh
cd src/sonic-swss-common
autoreconf -fi
./configure --disable-python2 --disable-yangmodules
make -j$(nproc)
# Debian packaging renames common/*.h -> usr/include/swss/*.h at install
# time (see debian/libswsscommon-dev.install); skip the full install and
# just mirror that locally so #include "swss/..." resolves:
ln -sfn common swss
```

### Build `sonic-sairedis` (`meta`, `lib`, `syncd`) against `libsai-nosaic.so`

```sh
cd src/sonic-sairedis
./autogen.sh
SWSS_SRC=$(pwd)/../sonic-swss-common
SAI_DIR=$(pwd)/../../platform/nosaic-broadcom/libsai-nosaic   # has libsai.so
./configure \
  --disable-python2 \
  --with-swss-common-inc=$SWSS_SRC \
  --with-swss-common-lib=$SWSS_SRC/common/.libs \
  LDFLAGS="-L$SAI_DIR -Wl,-rpath,$SAI_DIR -Wl,-rpath,$SWSS_SRC/common/.libs"
make -j$(nproc)
```

The plain `syncd` target only needs `-lhiredis -lswsscommon -lsai -lpthread
-lzmq -lz` (`syncd/Makefile.am:77-78`) -- no protobuf/grpc/PI. Those are
linked only into `syncd_dash`, gated behind `SAIVS`+`DASHSAI`, both unset
here. `unittest/` may fail to build on a newer GCC (`-Werror=shadow` on a
`SWSS_LOG_ENTER()` macro-generated name) -- irrelevant; `syncd/syncd` itself
builds and links fine regardless.

### Runtime environment `syncd` expects unconditionally

Even `syncd --help` tries to connect to redis and read a few fixed paths
before parsing argv, so all of this has to exist first:

```sh
sudo mkdir -p /var/run/redis/sonic-db
sudo cp src/sonic-swss-common/common/database_config.json /var/run/redis/sonic-db/
sudo chmod 777 /var/run/redis
sudo redis-server --unixsocket /var/run/redis/redis.sock --unixsocketperm 777 \
  --port 6379 --daemonize yes --dir /tmp

sudo mkdir -p /usr/share/swss
sudo cp src/sonic-swss-common/common/*.lua /usr/share/swss/
```

(If `redis-server` is managed by systemd, stopping it deletes
`/var/run/redis` via `RuntimeDirectory=` -- that bit it the first time here.
Running it directly, as above, avoids that.)

```sh
cd src/sonic-sairedis/syncd
export LD_LIBRARY_PATH=$(pwd)/../meta/.libs   # libsaimetadata.so, libsaimeta.so
./syncd -u
```

## The chip-driving path, proven too (same day)

Used `saiplayer` -- sonic-sairedis's own ASIC_DB replay tool, which talks
the exact wire protocol `orchagent` would -- against a running `syncd`,
with a minimal hand-written recording, kept at
[`tools/saiplayer-tests/create_switch.rec`](../tools/saiplayer-tests/create_switch.rec)
(this is the exact file to rerun on the Nexus itself -- see "Next up"):

```
2026-12-10.12:40:00.000000|#|recording to: sairedis.2026-12-10.12:40:00.000000.rec
2026-12-10.12:40:00.000001|a|INIT_VIEW
2026-12-10.12:40:00.000002|A|SAI_STATUS_SUCCESS
2026-12-10.12:40:00.000003|c|SAI_OBJECT_TYPE_SWITCH:oid:0x21000000000000|SAI_SWITCH_ATTR_INIT_SWITCH=true
2026-12-10.12:40:00.000004|a|APPLY_VIEW
2026-12-10.12:40:00.000005|A|SAI_STATUS_SUCCESS
```

```sh
cd src/sonic-sairedis/saiplayer
LD_LIBRARY_PATH=../meta/.libs ./saiplayer -u \
  ../../../platform/nosaic-broadcom/tools/saiplayer-tests/create_switch.rec
```

Two format gotchas that cost a retry each: every `a` (special action, e.g.
`INIT_VIEW`/`APPLY_VIEW`) line must be immediately followed by its `A`
response line -- `saiplayer` reads them as a pair and throws
`invalid syncd notify request/response` otherwise. `c` (create) lines need
no such pair.

`syncd`'s own log confirmed the full real pipeline, not just a direct call
from our own `test/main.c`:

```
:- processNotifySyncd: very first run is TRUE, op = INIT_VIEW
:- processOidCreate: creating switch number 1
:- processQuadEvent: attr: SAI_SWITCH_ATTR_INIT_SWITCH: true
:- processQuadEvent: failed to execute api: create, key: SAI_OBJECT_TYPE_SWITCH:oid:0x21000000000000, status: SAI_STATUS_FAILURE
```

The request travelled `saiplayer` -> redis `ASIC_DB` -> `syncd` ->
`libsai-nosaic`'s real `create_switch`, exactly the path `orchagent` would
use. The `FAILURE` is the *correct* result here, not a wiring bug --
`libsai-nosaic`'s own stderr (captured in syncd's log, since it logs via
plain `printf`, not `SWSS_LOG`) shows exactly why:

```
sal_config_refresh: cannot read file: config.bcm, variables not loaded
NOSAIC-DIAG: cwd=.../syncd sal_config_init=-1 config.bcm access=-1
```

This is OpenBCM failing to find `config.bcm` and attach to a real TD2 chip
-- because there isn't one on this x86 dev machine, and no BDE kernel
module is loaded here either. Exactly the same failure `test/main.c` would
hit run from this same directory. The pipeline is proven; what's left is
running it where the chip actually is.

## Next up

**Run this exact same `saiplayer` test on the Nexus 3172TQ itself.** That
needs the dependency chain packaged into the netboot initrd:
`libswsscommon.so`, `redis-server`, the `.lua` scripts, `syncd`,
`saiplayer` (or a hand-rolled equivalent), plus `config.bcm` and the BDE
modules already proven working there by `test/main.c`. A real step up in
size from the test-harness image used so far -- the `nbi-build` tool
(`docs/nbi-build.md`) doesn't care how big the initrd is, so this is a
packaging problem, not a new unknown. Once that boots, the same recording
should drive our *actual* chip through the real pipeline, with
`SAI_STATUS_SUCCESS` as the bar to clear.
