/*
 * mra_file.h
 * Minimal MRA (MiSTer ROM Archive) parser/handler for mist-firmware
 */

#ifndef MRA_FILE_H
#define MRA_FILE_H

#include <stdint.h>

int mra_open(const char *fname);
void mra_reset(void);
char *mra_get_rbfname(void);
char *mra_get_name(void);
char *mra_get_setname(void);
char *mra_get_buttons(void);
uint64_t mra_get_default(void);
char *mra_get_conf(void);
int mra_get_rom_index(void);
int mra_has_nvram(void);
int mra_get_nvram_index(void);
int mra_get_nvram_size(void);
/* Build and send ROMs described by MRA. Returns 0 on success. */
int mra_send_roms(void);
int mra_is_loaded(void);

#endif /* MRA_FILE_H */
