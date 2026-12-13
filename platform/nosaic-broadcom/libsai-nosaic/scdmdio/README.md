# scdmdio: the Arista SCD's MDIO accelerator

Copied unchanged from NOSaic (`nosaic-switch/datapath/scdmdio`), where it
drives the Arista 7050TX-64's 48 BCM84848 copper PHYs. Those PHYs are on the
board controller's MDIO bus, not the switch chip's, so the SDK can reach
them only through the bus `../src/phybus.c` installs. This is that bus's
transfer protocol.

**GPL-2.0, unlike the rest of libsai-nosaic.** The register offsets and the
transaction sequence were ported from Arista's GPL-2.0 `scd-mdio` driver
(<https://github.com/aristanetworks/sonic>, `src/scd-mdio.c`), which makes
these two files a derivative work. They live in their own directory so the
licence boundary is a directory, as in NOSaic.

**A libsai.so built with them is distributed under GPL-2.0 for these files**,
next to Apache-2.0 for ours and Broadcom's terms for the SDK it links (see
`../../NOTICE`). If that combination is not acceptable for a given
distribution, the replacement is Arista's in-kernel driver: since 2026-07 it
exposes each MDIO device as a character device (`pread`/`pwrite` of one
clause-45 register), and `phybus.c` could use that instead without linking
any GPL code. That path has not been tried on hardware; this one has.

The files take the mapped BAR from the caller and know nothing about
libsai, so they are kept byte-for-byte identical to NOSaic's to make
updates a plain copy.
