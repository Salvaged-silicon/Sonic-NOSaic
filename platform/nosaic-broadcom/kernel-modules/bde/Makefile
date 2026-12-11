# Kbuild makefile for the Broadcom Device Enumerator (BDE) kernel module,
# built from OpenBCM source for BCM56850/51/52/53/54/55 (Trident II) and
# BCM56860/61 (Trident II+) - see ../../README.md.
#
# Sources live in the OpenBCM submodule, not here. link-sources.sh symlinks
# them into this directory before kbuild runs, because kbuild's out-of-tree
# object support doesn't reach across a git submodule boundary cleanly, and
# a symlink is simpler than fighting kbuild internals for a handful of files.
# Nothing here is copied from OpenBCM - these are symlinks to it, refreshed
# by link-sources.sh, never committed as real files (.gitignore'd).
#
# Deliberately does NOT reuse OpenBCM's own per-reference-board Makefiles
# (systems/linux/user/<board>/Makefile.linux-<board>) - see the "Build-system
# finding" section of ../../README.md for why: they hardcode Broadcom's
# internal CI toolchain and carry board-specific chip exclusions (one such
# board explicitly excludes BCM56860, which we need). Building via the
# standard `make -C <kernel>/build M=$(PWD) modules` kbuild entry point
# instead means we inherit the *target* kernel's own arch/ABI flags
# (-mcmodel=kernel etc.) automatically and correctly, rather than specifying
# them ourselves against a mismatched host compiler - which is what actually
# broke in the earlier gts-5_10 attempt.

obj-m := nosaic_bde.o nosaic_user_bde.o nosaic_knet.o

nosaic_bde-objs := \
	linux-kernel-bde.o \
	linux_dma.o \
	linux_shbde.o \
	mpool.o \
	shbde_iproc.o \
	shbde_mdio.o \
	shbde_pci.o \
	gmodule.o

# See link-sources.sh for why this is a second, separate module rather than
# more objects folded into nosaic_bde-objs above: it's a real separate driver
# (major 126 vs. 127) that depends on nosaic_bde's own lkbde_* EXPORT_SYMBOLs,
# not just another source file of the same module. Building both obj-m
# targets in one kbuild pass means modpost resolves those symbols directly
# without needing a KBUILD_EXTRA_SYMBOLS/Module.symvers dance across separate
# builds.
nosaic_user_bde-objs := \
	linux-user-bde-kmod.o \
	gmodule.o

# OpenBCM's bcm-knet: the kernel network interface driver. Owns the CMIC
# RX/TX DMA for packets bound to/from Linux netdevs (and hands the rest to
# the userspace SDK over the /dev/linux-bcm-knet ioctl "kcom" channel). Same
# kbuild pass as nosaic_bde for the same reason as nosaic_user_bde: it calls
# nosaic_bde's lkbde_* exports.
nosaic_knet-objs := \
	bcm-knet.o \
	gmodule.o

OPENBCM := $(src)/../../OpenBCM/sdk-6.5.27

ccflags-y += \
	-I$(OPENBCM)/systems/bde/linux/include \
	-I$(OPENBCM)/systems/bde/linux/kernel \
	-I$(OPENBCM)/systems/bde/shared/include \
	-I$(OPENBCM)/systems/linux/kernel/modules/include \
	-I$(OPENBCM)/include \
	-DUSE_LINUX_BDE_MMAP=1 \
	-DLINUX \
	-DBCM_ALL_CHIPS \
	-DLONGS_ARE_64BITS -DPTRS_ARE_64BITS -DPHYS_ADDRS_ARE_64BITS \
	-DSAL_SPL_LOCK_ON_IRQ \
	-DSYS_BE_PIO=0 -DSYS_BE_PACKET=0 -DSYS_BE_OTHER=0 -DLE_HOST=1 \
	-DBCM_PLATFORM_STRING=\"nosaic-x86\" \
	-DSAL_BDE_DMA_MEM_DEFAULT=32 \
	-DNO_FILEIO -DNO_CTRL_C -DNO_MEMTUNE \
	-Wno-declaration-after-statement \
	-Wno-error=missing-prototypes \
	-Wno-error=unused-variable
