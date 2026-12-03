/* Spiral - QEMU fw_cfg host inbox
 *
 * `-fw_cfg name=opt/spiral/apps,file=/host/apps.tar` publishes a tar archive
 * to the guest.  At boot we copy it into /home/user/import; `app import`
 * installs the executables it contains.  The code is compiled only for an
 * `APPS_TAR` build, so a normal image never probes the QEMU-specific ports.
 */
#ifndef SPIRAL_FWCFG_H
#define SPIRAL_FWCFG_H

#include "kernel.h"

int fwcfg_import(void);   /* files unpacked into the inbox, or 0 */

#endif /* SPIRAL_FWCFG_H */
