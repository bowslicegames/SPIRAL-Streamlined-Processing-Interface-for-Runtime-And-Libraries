/* Spiral - QEMU fw_cfg host inbox
 *
 * `-fw_cfg name=opt/spiral/apps,file=/host/apps.tar` publishes a tar archive
 * to the guest.  At boot we copy it into /home/user/import; `app import`
 * installs the executables it contains.  Firmware without fw_cfg simply
 * reports nothing and boot continues.
 */
#ifndef SPIRAL_FWCFG_H
#define SPIRAL_FWCFG_H

#include "kernel.h"

int fwcfg_import(void);   /* files unpacked into the inbox, or 0 */

#endif /* SPIRAL_FWCFG_H */
