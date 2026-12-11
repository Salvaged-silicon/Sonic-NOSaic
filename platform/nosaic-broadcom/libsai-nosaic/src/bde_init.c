/* The global ibde_t *bde and the bde_create() wrapper around
 * linux_bde_create() that sysconf_attach() (src/appl/diag/sysconf.c)
 * expects some caller to provide.
 *
 * In the diag shell this comes from socdiag.c's main() -- excluded here
 * since it defines its own main() and command loop, neither of which
 * belongs in this library. This is the minimal slice of that file this
 * library actually needs (the LINUX_PLI_COMBO_BDE/simulator branch
 * socdiag.c also has is irrelevant on real hardware and dropped).
 */
#include <sal/core/boot.h>
#include <linux-bde.h>

ibde_t *bde;

int bde_create(void)
{
    linux_bde_bus_t bus;
    bus.be_pio = SYS_BE_PIO;
    bus.be_packet = SYS_BE_PACKET;
    bus.be_other = SYS_BE_OTHER;

    return linux_bde_create(&bus, &bde);
}
