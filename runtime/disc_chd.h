#ifndef PSXSTACK_DISC_CHD_H
#define PSXSTACK_DISC_CHD_H

#include <stddef.h>
#include <stdint.h>

typedef struct PortDiscChd PortDiscChd;

PortDiscChd *disc_chd_open(const char *path, char *err, size_t err_size);
void disc_chd_close(PortDiscChd *c);
unsigned disc_chd_sectors(const PortDiscChd *c);
int disc_chd_read(PortDiscChd *c, unsigned lba, uint8_t *sector2352);
int disc_chd_hash_sha1(PortDiscChd *c, char hex_out[41], char *err, size_t err_size);

#endif /* PSXSTACK_DISC_CHD_H */
