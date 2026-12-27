#ifndef INSTALL_BIOS_H
#define INSTALL_BIOS_H

/* Keep stage 2 inside the ESP reservation, beyond both BPB/FSInfo copies.
 * This makes ESP verification and repair cover it without touching the GPT
 * alignment gap used by installation recovery. */
enum { BIOS_START = 32, BIOS_RESERVED = 96 };
void install_bios_stage2(uint8_t *esp);

#endif
