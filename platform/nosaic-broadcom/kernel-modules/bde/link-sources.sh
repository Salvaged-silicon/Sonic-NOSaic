#!/bin/sh
# Symlinks the OpenBCM BDE source files this module needs into this
# directory, so kbuild (which expects obj-m sources alongside its Makefile)
# can find them without us copying OpenBCM content into our own tree.
# Re-run safely any time; it only ever (re)creates these exact symlinks.
set -e
cd "$(dirname "$0")"

OPENBCM=../../OpenBCM/sdk-6.5.27

ln -sf "$OPENBCM/systems/bde/linux/kernel/linux-kernel-bde.c" linux-kernel-bde.c
ln -sf "$OPENBCM/systems/bde/linux/kernel/linux_dma.c"        linux_dma.c
ln -sf "$OPENBCM/systems/bde/linux/kernel/linux_shbde.c"      linux_shbde.c
ln -sf "$OPENBCM/systems/bde/linux/shared/mpool.c"            mpool.c
ln -sf "$OPENBCM/systems/bde/shared/shbde_iproc.c"            shbde_iproc.c
ln -sf "$OPENBCM/systems/bde/shared/shbde_mdio.c"             shbde_mdio.c
ln -sf "$OPENBCM/systems/bde/shared/shbde_pci.c"              shbde_pci.c
ln -sf "$OPENBCM/systems/linux/kernel/modules/shared/gmodule.c" gmodule.c

# linux-user-bde.c (kernel side, under .../user/kernel/) is a SEPARATE module
# (major 126, "linux-user-bde") from linux-kernel-bde.c above (major 127,
# "linux-kernel-bde") - it implements the actual LUBDE_* ioctl dispatch
# (version, DMA pool, PCI config read/write) that the userspace BDE library
# calls into; linux-kernel-bde.c alone only does PCI enable/iProc access and
# has no .ioctl hook at all. The two are a real pair in production OpenBCM
# deployments (userspace _probe() insmods both by name) - renamed on our side
# to avoid colliding with the unrelated, identically-named userspace source
# systems/bde/linux/user/linux-user-bde.c (already linked into
# ../../OpenBCM/build-diagshell.sh, not this directory).
ln -sf "$OPENBCM/systems/bde/linux/user/kernel/linux-user-bde.c" linux-user-bde-kmod.c
ln -sf "$OPENBCM/systems/bde/linux/user/kernel/linux-user-bde.h" linux-user-bde.h

ln -sf "$OPENBCM/systems/linux/kernel/modules/bcm-knet/bcm-knet.c" bcm-knet.c

echo "Symlinked $(ls -1 *.c | wc -l) OpenBCM BDE source files into $(pwd)"
