#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libchdr/cdrom.h>
#include <libchdr/chd.h>

#include "disc_chd.h"
#include "sha1.h"

#define DISC_CHD_SECTOR 2352
#define DISC_CHD_CACHE_SLOTS 4

struct PortDiscChd {
    chd_file *chd;
    uint32_t hunk_bytes;
    uint32_t unit_bytes;
    uint32_t frames_per_hunk;
    uint32_t total_hunks;
    unsigned sectors;
    uint32_t cache_hunk[DISC_CHD_CACHE_SLOTS];
    uint8_t *cache_buf[DISC_CHD_CACHE_SLOTS];
    uint32_t cache_age[DISC_CHD_CACHE_SLOTS];
    uint32_t clock;
};

static int chd_parse_track1_frames(chd_file *chd, unsigned *frames_out, char *err, size_t err_size) {
    char meta[512];
    uint32_t reslen = 0, restag = 0;
    uint8_t resflags = 0;
    int track = 0;
    char type[64], subtype[64];
    unsigned frames = 0;
    chd_error e;

    memset(meta, 0, sizeof(meta));
    e = chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, 0, meta, sizeof(meta) - 1, &reslen, &restag, &resflags);
    if (e != CHDERR_NONE) {
        memset(meta, 0, sizeof(meta));
        e = chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, 0, meta, sizeof(meta) - 1, &reslen, &restag, &resflags);
    }
    if (e != CHDERR_NONE) {
        snprintf(err, err_size, "not a CD-ROM CHD (no track metadata)");
        return 0;
    }
    meta[reslen < sizeof(meta) ? reslen : sizeof(meta) - 1] = '\0';
    if (sscanf(meta, "TRACK:%d TYPE:%63s SUBTYPE:%63s FRAMES:%u", &track, type, subtype, &frames) != 4) {
        snprintf(err, err_size, "cannot parse CD track metadata: %.120s", meta);
        return 0;
    }
    if (strcmp(type, "MODE2_RAW") != 0 && strcmp(type, "MODE1_RAW") != 0) {
        snprintf(err, err_size, "unsupported CD track type %s (expected MODE2_RAW)", type);
        return 0;
    }
    if (frames == 0) {
        snprintf(err, err_size, "CD track 1 has 0 frames");
        return 0;
    }
    *frames_out = frames;
    return 1;
}

PortDiscChd *disc_chd_open(const char *path, char *err, size_t err_size) {
    chd_file *chd = NULL;
    const chd_header *hdr;
    chd_error e;
    unsigned frames = 0;
    PortDiscChd *c;
    int i;

    e = chd_open(path, CHD_OPEN_READ, NULL, &chd);
    if (e != CHDERR_NONE) {
        snprintf(err, err_size, "chd_open failed: %s", chd_error_string(e));
        return NULL;
    }
    hdr = chd_get_header(chd);
    if (hdr == NULL || hdr->unitbytes < DISC_CHD_SECTOR || hdr->hunkbytes < hdr->unitbytes ||
        (hdr->hunkbytes % hdr->unitbytes) != 0) {
        snprintf(err, err_size, "unexpected CHD geometry (unit=%u hunk=%u)",
                 hdr ? hdr->unitbytes : 0, hdr ? hdr->hunkbytes : 0);
        chd_close(chd);
        return NULL;
    }
    if (!chd_parse_track1_frames(chd, &frames, err, err_size)) {
        chd_close(chd);
        return NULL;
    }
    c = (PortDiscChd *)calloc(1, sizeof(*c));
    if (c == NULL) {
        snprintf(err, err_size, "out of memory");
        chd_close(chd);
        return NULL;
    }
    c->chd = chd;
    c->hunk_bytes = hdr->hunkbytes;
    c->unit_bytes = hdr->unitbytes;
    c->frames_per_hunk = hdr->hunkbytes / hdr->unitbytes;
    c->total_hunks = hdr->totalhunks;
    c->sectors = frames;
    for (i = 0; i < DISC_CHD_CACHE_SLOTS; i++) {
        c->cache_hunk[i] = UINT32_MAX;
        c->cache_buf[i] = (uint8_t *)malloc(c->hunk_bytes);
        if (c->cache_buf[i] == NULL) {
            snprintf(err, err_size, "out of memory");
            disc_chd_close(c);
            return NULL;
        }
    }
    return c;
}

void disc_chd_close(PortDiscChd *c) {
    int i;
    if (c == NULL) {
        return;
    }
    for (i = 0; i < DISC_CHD_CACHE_SLOTS; i++) {
        free(c->cache_buf[i]);
    }
    if (c->chd != NULL) {
        chd_close(c->chd);
    }
    free(c);
}

unsigned disc_chd_sectors(const PortDiscChd *c) {
    return c != NULL ? c->sectors : 0;
}

static const uint8_t *chd_get_hunk(PortDiscChd *c, uint32_t hunk) {
    int i, victim = 0;
    uint32_t oldest = UINT32_MAX;

    if (hunk >= c->total_hunks) {
        return NULL;
    }
    for (i = 0; i < DISC_CHD_CACHE_SLOTS; i++) {
        if (c->cache_hunk[i] == hunk) {
            c->cache_age[i] = ++c->clock;
            return c->cache_buf[i];
        }
        if (c->cache_hunk[i] == UINT32_MAX) {
            victim = i;
            oldest = 0;
        } else if (c->cache_age[i] < oldest) {
            oldest = c->cache_age[i];
            victim = i;
        }
    }
    if (chd_read(c->chd, hunk, c->cache_buf[victim]) != CHDERR_NONE) {
        c->cache_hunk[victim] = UINT32_MAX;
        return NULL;
    }
    c->cache_hunk[victim] = hunk;
    c->cache_age[victim] = ++c->clock;
    return c->cache_buf[victim];
}

int disc_chd_read(PortDiscChd *c, unsigned lba, uint8_t *sector2352) {
    uint32_t hunk, off;
    const uint8_t *buf;

    if (c == NULL || lba >= c->sectors) {
        return 0;
    }
    hunk = lba / c->frames_per_hunk;
    off = (lba % c->frames_per_hunk) * c->unit_bytes;
    buf = chd_get_hunk(c, hunk);
    if (buf == NULL) {
        return 0;
    }
    memcpy(sector2352, buf + off, DISC_CHD_SECTOR);
    return 1;
}

int disc_chd_hash_sha1(PortDiscChd *c, char hex_out[41], char *err, size_t err_size) {
    uint8_t *hunk_buf;
    uint8_t digest[20];
    PortSha1 sha;
    unsigned lba = 0;

    hunk_buf = (uint8_t *)malloc(c->hunk_bytes);
    if (hunk_buf == NULL) {
        snprintf(err, err_size, "out of memory");
        return 0;
    }
    port_sha1_init(&sha);
    while (lba < c->sectors) {
        uint32_t hunk = lba / c->frames_per_hunk;
        unsigned count = c->frames_per_hunk;
        unsigned j;
        chd_error e;

        if (lba + count > c->sectors) {
            count = c->sectors - lba;
        }
        e = chd_read(c->chd, hunk, hunk_buf);
        if (e != CHDERR_NONE) {
            snprintf(err, err_size, "chd_read hunk %u failed: %s", hunk, chd_error_string(e));
            free(hunk_buf);
            return 0;
        }
        for (j = 0; j < count; j++) {
            port_sha1_update(&sha, hunk_buf + (size_t)j * c->unit_bytes, DISC_CHD_SECTOR);
        }
        lba += count;
    }
    free(hunk_buf);
    port_sha1_final(&sha, digest);
    port_sha1_hex(digest, hex_out);
    return 1;
}
