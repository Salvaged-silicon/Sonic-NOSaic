#!/bin/bash
# Build SONiC's routing userspace for the netboot image, on an Ubuntu 24.04
# host, without installing anything system-wide:
#
#   - libnl 3.7.0 + SONiC's RTA_NH_ID patch (fpmsyncd needs
#     rtnl_route_get_nh_id)
#   - fpmsyncd, relinked against that libnl
#   - libyang 3.12.2 (SONiC's version; Ubuntu's 2.1.30 is too old for FRR 10)
#   - sonic-fib's libnexthopgroup (needed by dplane_fpm_sonic)
#   - FRR 10.7.1 + src/sonic-frr/patch/series + dplane_fpm_sonic, trimmed to
#     zebra/staticd/bgpd/ospfd/mgmtd/vtysh
#
# Missing -dev packages are `apt-get download`ed and extracted into a
# private sysroot; cmake comes from Kitware's release tarball. Output: a
# payload tree and tarball (frr10/, fpmsyncd, patched libnl) for the switch's
# /opt, see README.md.
#
# usage: build-routing.sh <workdir>
# Needs: an already configured+built src/sonic-swss tree (for fpmsyncd),
# gcc/g++, autotools, bison, flex, python3, curl, git.
set -euo pipefail

W=$(realpath -m "${1:?usage: $0 <workdir>}")
REPO=$(cd "$(dirname "$0")/../../../.." && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
J=$(nproc)
FRR_TAG=frr-10.7.1
LIBYANG_VER=3.12.2
LIBNL_VER=3.7.0
CMAKE_VER=3.31.6

mkdir -p "$W"/{debs,sysroot,inst,dl}
SR=$W/sysroot

# --- private sysroot of -dev packages ------------------------------------
(cd "$W/debs" && apt-get download \
    libjson-c-dev libjson-c5 libreadline-dev libreadline8t64 libncurses-dev \
    libtinfo6 libncursesw6 libncurses6 libcap-dev libcap2 libpcre2-dev \
    libpcre2-8-0 libpcre2-16-0 libpcre2-32-0 libpcre2-posix3 libc-ares-dev \
    libcares2 python3-jinja2 python3-markupsafe nlohmann-json3-dev)
for d in "$W"/debs/*.deb; do dpkg-deb -x "$d" "$SR"; done
# Point the extracted .pc files at the sysroot.
sed -i "s#^prefix=/usr#prefix=$SR/usr#; s#=/usr/include#=$SR/usr/include#; s#=/usr/lib#=$SR/usr/lib#" \
    "$SR"/usr/lib/x86_64-linux-gnu/pkgconfig/*.pc

# --- cmake ---------------------------------------------------------------
if [ ! -x "$W/cmake/bin/cmake" ]; then
    curl -sSL -o "$W/dl/cmake.tgz" \
        "https://github.com/Kitware/CMake/releases/download/v$CMAKE_VER/cmake-$CMAKE_VER-linux-x86_64.tar.gz"
    mkdir -p "$W/cmake" && tar xzf "$W/dl/cmake.tgz" -C "$W/cmake" --strip-components=1
fi

# --- libnl + RTA_NH_ID ---------------------------------------------------
curl -sSL -o "$W/dl/libnl.tgz" \
    "https://github.com/thom311/libnl/releases/download/libnl${LIBNL_VER//./_}/libnl-$LIBNL_VER.tar.gz"
rm -rf "$W/libnl-$LIBNL_VER" && tar xzf "$W/dl/libnl.tgz" -C "$W"
(cd "$W/libnl-$LIBNL_VER" &&
    patch -p1 < "$REPO/src/libnl3/patch/0003-Adding-support-for-RTA_NH_ID-attribute.patch" &&
    ./configure -q --prefix="$W/libnl" --disable-cli --disable-static &&
    make -j"$J" -s && make -s install)

# --- fpmsyncd against the patched libnl ----------------------------------
F="$REPO/src/sonic-swss/fpmsyncd"
CF=$(grep "^CFLAGS_COMMON =" "$F/Makefile" | sed "s/^CFLAGS_COMMON = //; s#-I/usr/include/libnl3#-I$W/libnl/include/libnl3#; s#-I/usr/include/swss#-I$W/libnl/include/libnl3 -I/usr/include/swss#")
LD0=$(grep "^LDFLAGS =" "$F/Makefile" | sed "s/^LDFLAGS = //")
rm -f "$F"/fpmsyncd-routesync.o "$F/fpmsyncd"
make -C "$F" CFLAGS_COMMON="$CF" LDFLAGS="-L$W/libnl/lib $LD0" fpmsyncd

# --- libyang -------------------------------------------------------------
curl -sSL -o "$W/dl/libyang.tgz" "https://github.com/CESNET/libyang/archive/refs/tags/v$LIBYANG_VER.tar.gz"
rm -rf "$W/libyang-$LIBYANG_VER" "$W/ly-build" && tar xzf "$W/dl/libyang.tgz" -C "$W"
mkdir "$W/ly-build"
(cd "$W/ly-build" && "$W/cmake/bin/cmake" "../libyang-$LIBYANG_VER" \
    -DCMAKE_INSTALL_PREFIX="$W/inst" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_BUILD_TYPE=Release -DENABLE_TESTS=OFF -DENABLE_VALGRIND_TESTS=OFF \
    -DPCRE2_INCLUDE_DIRS="$SR/usr/include" -DPCRE2_INCLUDE_DIR="$SR/usr/include" \
    -DPCRE2_LIBRARIES="$SR/usr/lib/x86_64-linux-gnu/libpcre2-8.so" \
    -DPCRE2_LIBRARY="$SR/usr/lib/x86_64-linux-gnu/libpcre2-8.so" &&
    make -j"$J" && make install)

# --- sonic-fib (libnexthopgroup) -----------------------------------------
rm -rf "$W/sonic-fib" && cp -r "$REPO/src/libraries/sonic-fib" "$W/sonic-fib"
(cd "$W/sonic-fib" && export PYTHONPATH="$SR/usr/lib/python3/dist-packages" &&
    ./autogen.sh && ./configure --prefix="$W/inst" PYTHON=python3 &&
    make -j"$J" && make install)

# --- FRR 10.7.1 + SONiC patches + dplane_fpm_sonic -----------------------
rm -rf "$W/frr"
git clone -q --depth 1 --branch "$FRR_TAG" https://github.com/FRRouting/frr.git "$W/frr"
(cd "$W/frr" &&
    grep -v '^\s*\(#\|$\)' "$REPO/src/sonic-frr/patch/series" | while read -r p; do
        patch -p1 -s --no-backup-if-mismatch < "$REPO/src/sonic-frr/patch/$p"
    done &&
    cp "$REPO"/src/sonic-frr/dplane_fpm_sonic/*.[ch] zebra/ &&
    ./bootstrap.sh &&
    PKG_CONFIG_PATH="$W/inst/lib/pkgconfig:$SR/usr/lib/x86_64-linux-gnu/pkgconfig" ./configure \
        --prefix=/usr --sysconfdir=/etc --localstatedir=/var/run/frr \
        --sbindir=/usr/lib/frr --with-moduledir=/usr/lib/frr/modules \
        --enable-fpm --disable-doc --disable-snmp --disable-protobuf \
        --disable-ripd --disable-ripngd --disable-ospf6d --disable-ldpd \
        --disable-nhrpd --disable-eigrpd --disable-babeld --disable-isisd \
        --disable-pimd --disable-pim6d --disable-pbrd --disable-fabricd \
        --disable-vrrpd --disable-pathd --disable-bfdd --disable-sharpd \
        --disable-scripting --enable-user=frr --enable-group=frr --enable-vty-group=frrvty \
        CPPFLAGS="-I$SR/usr/include -I$SR/usr/include/x86_64-linux-gnu -I$W/inst/include" \
        LDFLAGS="-L$SR/usr/lib/x86_64-linux-gnu -L$W/inst/lib -Wl,-rpath-link,$SR/usr/lib/x86_64-linux-gnu -Wl,-rpath-link,$W/inst/lib" &&
    make -j"$J" &&
    make install DESTDIR="$W/stage")

# --- payload for the switch's /opt ---------------------------------------
P=$W/payload
ST=$W/stage
rm -rf "$P" && mkdir -p "$P/frr10/lib" "$P/frr10/modules"
cp "$ST"/usr/lib/frr/{zebra,staticd,bgpd,ospfd,mgmtd} "$ST/usr/bin/vtysh" "$P/frr10/"
cp "$ST/usr/lib/frr/modules/dplane_fpm_sonic.so" "$P/frr10/modules/"
# Runtime libraries the netboot image lacks (it already has glibc,
# libstdc++, libnl-nf and the rest of syncd/orchagent's set).
cp -L "$ST"/usr/lib/libfrr.so.0 "$ST"/usr/lib/libmgmt_be_nb.so.0 \
      "$W"/inst/lib/libyang.so.3 "$W"/inst/lib/libnexthopgroup.so.0 \
      "$SR"/usr/lib/x86_64-linux-gnu/{libjson-c.so.5,libpcre2-8.so.0,libreadline.so.8,libtinfo.so.6} \
      /lib/x86_64-linux-gnu/libcrypt.so.1 "$P/frr10/lib/"
cp -L "$W"/libnl/lib/libnl-3.so.200 "$W"/libnl/lib/libnl-route-3.so.200 "$P/"
cp "$F/.libs/fpmsyncd" "$P/"
cp "$HERE"/frr-start.sh "$HERE"/frr.conf "$HERE"/vtysh.conf "$P/frr10/"
strip --strip-unneeded "$P"/frr10/{zebra,staticd,bgpd,ospfd,mgmtd,vtysh} \
    "$P"/frr10/modules/*.so "$P"/frr10/lib/*.so* "$P"/*.so.* "$P/fpmsyncd"
tar czf "$W/frr10-fpm.tar.gz" -C "$P" .
echo "built $W/frr10-fpm.tar.gz"
