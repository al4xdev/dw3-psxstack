/* LIBCD's sector source over the user's BIN/CUE (port_harness.h; docs/PORT.md "Disc, memory cards and movies").
 *
 * port_disc_open takes the .cue (its first FILE line names the BIN, relative to the cue's directory; the disc is one
 * track, MODE2/2352, INDEX 01 00:00:00) or the .bin itself. Sector `lba` is the 2352 bytes at lba * 2352 in the BIN:
 * LBA 0 is the BIN's first sector, as CdIntToPos counts (it adds the 150-sector lead-in). The reader (a positional
 * read on a file descriptor kept open for the run; runtime/platform.c) is handed to the shim with
 * psyq_cd_set_reader; a sector past the BIN's end reads as missing (0).
 *
 * The SHA-1 check is the game's (PSXSTACK_GAME_DISCS, from the game's game.json: the matching build's disc,
 * scripts/setup.sh DISC_SHA1): the whole BIN must hash to one of the accepted discs', else the run stops with status 1,
 * naming the digest and the discs. --no-disc-check (check_sha1 0) skips it and says so. Hashing the 692 MB costs
 * ~4.5 s of CPU (~25 s from a cold page cache), so a successful check leaves a stamp: one line
 * "<sha1> <size> <mtime s>.<ns> <inode> <device> <canonical path>" per verified BIN in
 * $XDG_CACHE_HOME/<id>-port/disc-stamps (~/.cache/<id>-port/ without XDG_CACHE_HOME; Windows:
 * %LOCALAPPDATA%\<id>-port\; port_cache_dir), outside the repository.
 * A run whose BIN has the same canonical path, size, mtime (with nanoseconds), inode and device skips the hash;
 * anything else hashes again (and a failed check never writes a stamp). The log line is the same either way, so a
 * run's output does not depend on the cache. An unwritable cache directory only costs the next run its shortcut.
 *
 * port_disc_set_speed selects LIBCD's timing model (psyq_cd_set_timing; psyq/libcd.c): "realistic" (the
 * default) or "instant". port_disc_fast_loading (the fast_loading mod, runtime/mods.c) speeds the data reads up on
 * top of it, and back. Movies and XA reads keep the realistic drive. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "disc_chd.h"
#include "platform.h"
#include "port_harness.h"
#include "port_runtime.h"
#include "psyq.h"
#include "sha1.h"

#define DISC_PATH_MAX 4096

#define DISC_RAW_SECTOR 2352
#define DISC_ISO_SECTOR 2048

enum { DISC_FMT_RAW = 0, DISC_FMT_CHD = 1, DISC_FMT_ECM = 2, DISC_FMT_ARCHIVE = 3, DISC_FMT_PBP = 4 };

static const PsxstackGameDisc disc_accepted[] = PSXSTACK_GAME_DISCS;
static const PsxstackGameDisc *disc_matched; /* the accepted disc the BIN hashed to; the first one when unchecked */
static int disc_fd = -1;
static PortDiscChd *disc_chd;
static unsigned disc_sectors;

/* The accepted disc with this digest (40 hex digits), or NULL. */
static const PsxstackGameDisc *disc_find(const char *hex) {
    int i;
    for (i = 0; i < PSXSTACK_GAME_DISC_COUNT; i++) {
        if (strncmp(disc_accepted[i].sha1, hex, 40) == 0) {
            return &disc_accepted[i];
        }
    }
    return NULL;
}

static int disc_read(unsigned lba, u8 *sector) {
    long long n;

    if (disc_chd != NULL) {
        return disc_chd_read(disc_chd, lba, sector);
    }
    if (lba >= disc_sectors) {
        return 0;
    }
    n = port_file_pread(disc_fd, sector, DISC_RAW_SECTOR, (long long)lba * DISC_RAW_SECTOR);
    return n == DISC_RAW_SECTOR;
}

int port_disc_read_user(unsigned lba, void *out) {
    u8 sector[DISC_RAW_SECTOR];

    if ((disc_fd < 0 && disc_chd == NULL) || !disc_read(lba, sector)) {
        return 0;
    }
    memcpy(out, sector + 24, 2048); /* MODE2/2352: sync (12), header (4), subheader (8), then the user data */
    return 1;
}

/* ---- the .cue ---- */

/* The BIN the cue's first FILE line names, resolved against the cue's directory, into `out`. */
static void disc_parse_cue(const char *cue, char *out, size_t out_size) {
    FILE *f = fopen(cue, "rb");
    char line[1024];
    int found = 0, track_ok = 0, tracks = 0;

    if (f == NULL) {
        port_fatal("disc: cannot open %s: %s", cue, strerror(errno));
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p = line, *name, *end;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "TRACK", 5) == 0) {
            tracks++;
            if (strstr(p, "MODE2/2352") != NULL) {
                track_ok = 1;
            }
            continue;
        }
        if (found || strncmp(p, "FILE", 4) != 0 || (p[4] != ' ' && p[4] != '\t')) {
            continue;
        }
        p += 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '"') {
            name = p + 1;
            end = strchr(name, '"');
        } else {
            name = p;
            end = strpbrk(name, " \t\r\n");
        }
        if (end == NULL || end == name) {
            port_fatal("disc: %s: cannot read the FILE line: %s", cue, line);
        }
        *end = '\0';
        if (port_path_is_absolute(name)) {
            snprintf(out, out_size, "%s", name);
        } else {
            const char *slash = port_path_last_sep(cue);
            int dir_len = slash != NULL ? (int)(slash - cue) + 1 : 0;

            snprintf(out, out_size, "%.*s%s", dir_len, cue, name);
        }
        found = 1;
    }
    fclose(f);
    if (!found) {
        port_fatal("disc: %s: no FILE line", cue);
    }
    if (tracks != 1 || !track_ok) {
        port_log("disc: warning: %s: expected one MODE2/2352 track, found %d track(s)%s", cue, tracks,
                 track_ok ? "" : " and no MODE2/2352");
    }
}

/* ---- the verification stamp ---- */

/* The stamp file's path into `out`; with `make_dir`, creates its directory (and the missing ones above it). */
static int disc_stamp_path(char *out, size_t out_size, int make_dir) {
    char dir[DISC_PATH_MAX];

    if (!port_cache_dir(dir, sizeof(dir))) {
        return 0;
    }
    if (make_dir && port_make_dirs(dir) != 0) {
        return 0;
    }
    return snprintf(out, out_size, "%s/disc-stamps", dir) < (int)out_size;
}

/* The stamp line for the open BIN: everything but the digest (the key). */
static void disc_stamp_key(const PortFileInfo *st, const char *canon, char *out, size_t out_size) {
    snprintf(out, out_size, "%lld %lld.%09ld %llu %llu %s", st->size, st->mtime_sec, st->mtime_nsec, st->inode,
             st->device, canon);
}

/* 1 if the stamp file holds `key` with an accepted digest (disc_matched: that disc). */
static int disc_stamp_hit(const char *key) {
    char path[DISC_PATH_MAX], line[DISC_PATH_MAX + 128];
    FILE *f;
    int hit = 0;

    if (!disc_stamp_path(path, sizeof(path), 0) || (f = fopen(path, "rb")) == NULL) {
        return 0;
    }
    while (!hit && fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\n")] = '\0';
        if (strlen(line) > 41 && line[40] == ' ' && strcmp(line + 41, key) == 0) {
            disc_matched = disc_find(line);
            hit = disc_matched != NULL;
        }
    }
    fclose(f);
    return hit;
}

/* The canonical path in a key or a stamp line: what follows its first `fields` space-separated fields. */
static const char *disc_stamp_canon(const char *s, int fields) {
    while (fields-- > 0 && s != NULL) {
        s = strchr(s, ' ');
        s = s != NULL ? s + 1 : NULL;
    }
    return s;
}

/* Adds `key` to the stamp file (keeping the other BINs' lines, dropping an older one for the same path), through
 * a temporary file and a rename. */
static void disc_stamp_write(const char *key) {
    char path[DISC_PATH_MAX], tmp[DISC_PATH_MAX + 16], line[DISC_PATH_MAX + 128];
    const char *canon = disc_stamp_canon(key, 4);
    FILE *in, *out;

    if (!disc_stamp_path(path, sizeof(path), 1)) {
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s.%ld", path, port_process_id());
    if ((out = fopen(tmp, "wb")) == NULL) {
        return;
    }
    if ((in = fopen(path, "rb")) != NULL) {
        while (fgets(line, sizeof(line), in) != NULL) {
            const char *other;

            line[strcspn(line, "\n")] = '\0';
            other = disc_stamp_canon(line, 5);
            if (other != NULL && canon != NULL && strcmp(other, canon) == 0) {
                continue;
            }
            fprintf(out, "%s\n", line);
        }
        fclose(in);
    }
    fprintf(out, "%s %s\n", disc_matched->sha1, key);
    if (fclose(out) != 0 || port_file_replace(tmp, path) != 0) {
        remove(tmp);
    }
}

/* ---- the check ---- */

static void disc_check_sha1(const char *bin, const PortFileInfo *st) {
    static u8 buf[DISC_RAW_SECTOR * 256];
    char canon[DISC_PATH_MAX], key[DISC_PATH_MAX + 96], hex[41];
    uint8_t digest[20];
    PortSha1 c;
    long long pos = 0;

    if (!port_path_canonical(bin, canon, sizeof(canon))) {
        snprintf(canon, sizeof(canon), "%s", bin);
    }
    disc_stamp_key(st, canon, key, sizeof(key));
    if (disc_stamp_hit(key)) {
        return;
    }
    port_sha1_init(&c);
    for (;;) {
        long long n = port_file_pread(disc_fd, buf, sizeof(buf), pos);

        if (n < 0) {
            port_fatal("disc: reading %s: %s", bin, strerror(errno));
        }
        if (n == 0) {
            break;
        }
        port_sha1_update(&c, buf, (size_t)n);
        pos += n;
    }
    port_sha1_final(&c, digest);
    port_sha1_hex(digest, hex);
    disc_matched = disc_find(hex);
    if (disc_matched == NULL) {
        char expected[PSXSTACK_GAME_DISC_COUNT * 96];
        int i, n = 0;
        for (i = 0; i < PSXSTACK_GAME_DISC_COUNT; i++) {
            n += snprintf(expected + n, sizeof(expected) - (size_t)n, "%s%s (%s)", i ? ", " : "",
                          disc_accepted[i].sha1, disc_accepted[i].label);
        }
        port_fatal("disc: %s is not an accepted " PSXSTACK_GAME_TITLE " disc: SHA-1 %s, expected %s "
                   "(--no-disc-check runs it anyway)",
                   bin, hex, expected);
    }
    disc_stamp_write(key);
}

/* `s` ends with `suffix`, letters compared without case (".cue", ".CUE"). */
static int disc_ends_with_nocase(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix), i;
    if (n < m) {
        return 0;
    }
    for (i = 0; i < m; i++) {
        char a = s[n - m + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static int disc_detect_format(const char *path, int fd) {
    u8 magic[8];
    long long n;

    memset(magic, 0, sizeof(magic));
    n = port_file_pread(fd, magic, sizeof(magic), 0);
    if (n >= 8 && memcmp(magic, "MComprHD", 8) == 0) {
        return DISC_FMT_CHD;
    }
    if (n >= 4 && memcmp(magic, "ECM\0", 4) == 0) {
        return DISC_FMT_ECM;
    }
    if (n >= 4 && memcmp(magic, "\0PBP", 4) == 0) {
        return DISC_FMT_PBP;
    }
    if ((n >= 4 && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4) ||
        (n >= 6 && magic[0] == '7' && magic[1] == 'z' && magic[2] == 0xBC && magic[3] == 0xAF &&
         magic[4] == 0x27 && magic[5] == 0x1C) ||
        (n >= 4 && memcmp(magic, "Rar!", 4) == 0)) {
        return DISC_FMT_ARCHIVE;
    }
    if (disc_ends_with_nocase(path, ".chd")) {
        return DISC_FMT_CHD;
    }
    if (disc_ends_with_nocase(path, ".ecm")) {
        return DISC_FMT_ECM;
    }
    if (disc_ends_with_nocase(path, ".pbp")) {
        return DISC_FMT_PBP;
    }
    if (disc_ends_with_nocase(path, ".zip") || disc_ends_with_nocase(path, ".7z") ||
        disc_ends_with_nocase(path, ".rar")) {
        return DISC_FMT_ARCHIVE;
    }
    return DISC_FMT_RAW;
}

static void disc_format_expected(char *out, size_t out_size) {
    int i, n = 0;
    for (i = 0; i < PSXSTACK_GAME_DISC_COUNT; i++) {
        n += snprintf(out + n, out_size - (size_t)n, "%s%s (%s)", i ? ", " : "",
                      disc_accepted[i].sha1, disc_accepted[i].label);
    }
}

static void disc_check_sha1_chd(const char *path, const PortFileInfo *st) {
    char canon[DISC_PATH_MAX], key[DISC_PATH_MAX + 96], hex[41], err[256];

    if (!port_path_canonical(path, canon, sizeof(canon))) {
        snprintf(canon, sizeof(canon), "%s", path);
    }
    disc_stamp_key(st, canon, key, sizeof(key));
    if (disc_stamp_hit(key)) {
        return;
    }
    if (!disc_chd_hash_sha1(disc_chd, hex, err, sizeof(err))) {
        port_fatal("disc: reading %s: %s", path, err);
    }
    disc_matched = disc_find(hex);
    if (disc_matched == NULL) {
        char expected[PSXSTACK_GAME_DISC_COUNT * 96];
        disc_format_expected(expected, sizeof(expected));
        port_fatal("disc: %s is not an accepted " PSXSTACK_GAME_TITLE " disc: SHA-1 %s, expected %s "
                   "(--no-disc-check runs it anyway)",
                   path, hex, expected);
    }
    disc_stamp_write(key);
}

static int disc_parse_cue_try(const char *cue, char *out, size_t out_size, char *err, size_t err_size) {
    FILE *f = fopen(cue, "rb");
    char line[1024];
    int found = 0;

    if (f == NULL) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "cannot open %s: %s", cue, strerror(errno));
        }
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p = line, *name, *end;

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (found || strncmp(p, "FILE", 4) != 0 || (p[4] != ' ' && p[4] != '\t')) {
            continue;
        }
        p += 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '"') {
            name = p + 1;
            end = strchr(name, '"');
        } else {
            name = p;
            end = strpbrk(name, " \t\r\n");
        }
        if (end == NULL || end == name) {
            fclose(f);
            if (err != NULL && err_size > 0) {
                snprintf(err, err_size, "cannot read the FILE line in %s", cue);
            }
            return 0;
        }
        *end = '\0';
        if (port_path_is_absolute(name)) {
            snprintf(out, out_size, "%s", name);
        } else {
            const char *slash = port_path_last_sep(cue);
            int dir_len = slash != NULL ? (int)(slash - cue) + 1 : 0;

            snprintf(out, out_size, "%.*s%s", dir_len, cue, name);
        }
        found = 1;
    }
    fclose(f);
    if (!found) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "no FILE line in %s", cue);
        }
        return 0;
    }
    return 1;
}

int port_disc_verify(const char *path, char *err, size_t err_size) {
    const PsxstackGameDisc *saved_matched = disc_matched;
    char bin[DISC_PATH_MAX], canon[DISC_PATH_MAX], key[DISC_PATH_MAX + 96], hex[41];
    PortFileInfo st;
    int fd, fmt, res;

    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }
    if (disc_ends_with_nocase(path, ".cue")) {
        if (!disc_parse_cue_try(path, bin, sizeof(bin), err, err_size)) {
            return PORT_DISC_BAD_FILE;
        }
    } else {
        snprintf(bin, sizeof(bin), "%s", path);
    }
    fd = port_file_open_read(bin);
    if (fd < 0) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "cannot open %s: %s", bin, strerror(errno));
        }
        return PORT_DISC_BAD_FILE;
    }
    if (port_file_info(fd, &st) != 0 || !st.is_regular) {
        port_file_close(fd);
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "%s is not a regular file", bin);
        }
        return PORT_DISC_BAD_FILE;
    }
    fmt = disc_detect_format(bin, fd);
    if (fmt == DISC_FMT_ARCHIVE) {
        port_file_close(fd);
        return PORT_DISC_BAD_ARCHIVE;
    }
    if (fmt == DISC_FMT_PBP) {
        port_file_close(fd);
        return PORT_DISC_BAD_PBP;
    }
    if (fmt == DISC_FMT_ECM) {
        port_file_close(fd);
        return PORT_DISC_NEEDS_UNECM;
    }
    if (!port_path_canonical(bin, canon, sizeof(canon))) {
        snprintf(canon, sizeof(canon), "%s", bin);
    }
    disc_stamp_key(&st, canon, key, sizeof(key));
    res = PORT_DISC_BAD_IMAGE;
    if (fmt == DISC_FMT_CHD) {
        PortDiscChd *chd;
        char cerr[256];

        port_file_close(fd);
        if (disc_stamp_hit(key)) {
            res = PORT_DISC_OK;
        } else {
            chd = disc_chd_open(bin, cerr, sizeof(cerr));
            if (chd == NULL) {
                if (err != NULL && err_size > 0) {
                    snprintf(err, err_size, "%s", cerr);
                }
                res = PORT_DISC_BAD_IMAGE;
            } else if (!disc_chd_hash_sha1(chd, hex, cerr, sizeof(cerr))) {
                disc_chd_close(chd);
                if (err != NULL && err_size > 0) {
                    snprintf(err, err_size, "%s", cerr);
                }
                res = PORT_DISC_BAD_FILE;
            } else {
                disc_chd_close(chd);
                disc_matched = disc_find(hex);
                if (disc_matched != NULL) {
                    disc_stamp_write(key);
                    res = PORT_DISC_OK;
                }
            }
        }
        disc_matched = saved_matched;
        return res;
    }
    if (st.size >= 100LL * 1024 * 1024 && (st.size % DISC_RAW_SECTOR) != 0 && (st.size % DISC_ISO_SECTOR) == 0) {
        port_file_close(fd);
        return PORT_DISC_BAD_ISO2048;
    }
    if (st.size < 100LL * 1024 * 1024 || (st.size % DISC_RAW_SECTOR) != 0) {
        port_file_close(fd);
        return PORT_DISC_BAD_IMAGE;
    }
    if (disc_stamp_hit(key)) {
        port_file_close(fd);
        disc_matched = saved_matched;
        return PORT_DISC_OK;
    }
    {
        static u8 buf[DISC_RAW_SECTOR * 256];
        uint8_t digest[20];
        PortSha1 c;
        long long pos = 0;

        port_sha1_init(&c);
        for (;;) {
            long long n = port_file_pread(fd, buf, sizeof(buf), pos);
            if (n < 0) {
                port_file_close(fd);
                if (err != NULL && err_size > 0) {
                    snprintf(err, err_size, "cannot read %s: %s", bin, strerror(errno));
                }
                disc_matched = saved_matched;
                return PORT_DISC_BAD_FILE;
            }
            if (n == 0) {
                break;
            }
            port_sha1_update(&c, buf, (size_t)n);
            pos += n;
        }
        port_file_close(fd);
        port_sha1_final(&c, digest);
        port_sha1_hex(digest, hex);
        disc_matched = disc_find(hex);
        if (disc_matched != NULL) {
            disc_stamp_write(key);
            res = PORT_DISC_OK;
        }
        disc_matched = saved_matched;
        return res;
    }
}

void port_disc_open(const char *path, int check_sha1) {
    char bin[DISC_PATH_MAX];
    PortFileInfo st;
    int fmt;

    if (disc_chd != NULL) {
        disc_chd_close(disc_chd);
        disc_chd = NULL;
    }
    if (disc_fd >= 0) {
        port_file_close(disc_fd);
        disc_fd = -1;
    }
    disc_sectors = 0;

    if (disc_ends_with_nocase(path, ".cue")) {
        disc_parse_cue(path, bin, sizeof(bin));
    } else {
        snprintf(bin, sizeof(bin), "%s", path);
    }
    disc_fd = port_file_open_read(bin);
    if (disc_fd < 0) {
        port_fatal("disc: cannot open %s: %s", bin, strerror(errno));
    }
    if (port_file_info(disc_fd, &st) != 0 || !st.is_regular) {
        port_fatal("disc: %s is not a regular file", bin);
    }
    fmt = disc_detect_format(bin, disc_fd);
    if (fmt == DISC_FMT_ARCHIVE) {
        port_fatal("disc: archive: %s is a compressed archive (.zip/.7z/.rar); extract the disc image first", bin);
    }
    if (fmt == DISC_FMT_PBP) {
        port_fatal("disc: pbp: %s is a PSP EBOOT (.pbp), which is not supported; use .bin/.cue or .chd", bin);
    }
    if (fmt == DISC_FMT_ECM) {
        port_fatal("disc: ecm: %s is ECM-compressed; decompress it to .bin first", bin);
    }
    if (fmt == DISC_FMT_CHD) {
        char err[256];

        port_file_close(disc_fd);
        disc_fd = -1;
        disc_chd = disc_chd_open(bin, err, sizeof(err));
        if (disc_chd == NULL) {
            port_fatal("disc: %s is not an accepted " PSXSTACK_GAME_TITLE " disc: %s", bin, err);
        }
        disc_sectors = disc_chd_sectors(disc_chd);
        if (check_sha1) {
            disc_check_sha1_chd(bin, &st);
            port_log("disc: %s (CHD): %u sectors, SHA-1 %s (%s)", bin, disc_sectors, disc_matched->sha1,
                     disc_matched->label);
        } else {
            port_log("disc: %s (CHD): %u sectors, SHA-1 not checked (--no-disc-check)", bin, disc_sectors);
        }
        psyq_cd_set_reader(disc_read);
        return;
    }
    if (st.size >= 100LL * 1024 * 1024 && (st.size % DISC_RAW_SECTOR) != 0 && (st.size % DISC_ISO_SECTOR) == 0) {
        port_fatal("disc: iso2048: %s is a 2048-byte/sector ISO (missing XA audio/FMV headers); use .bin/.cue or .chd",
                   bin);
    }
    if (st.size % DISC_RAW_SECTOR != 0) {
        port_log("disc: warning: %s: %lld bytes is not a whole number of 2352-byte sectors", bin, st.size);
    }
    disc_sectors = (unsigned)(st.size / DISC_RAW_SECTOR);
    if (check_sha1) {
        disc_check_sha1(bin, &st);
        port_log("disc: %s: %u sectors, SHA-1 %s (%s)", bin, disc_sectors, disc_matched->sha1, disc_matched->label);
    } else {
        port_log("disc: %s: %u sectors, SHA-1 not checked (--no-disc-check)", bin, disc_sectors);
    }
    psyq_cd_set_reader(disc_read);
}

static int disc_timing = PSYQ_CD_REALISTIC; /* port_disc_set_speed's; fast_loading restores it when it is not instant */

int port_disc_set_speed(const char *speed) {
    if (strcmp(speed, "realistic") == 0) {
        disc_timing = PSYQ_CD_REALISTIC;
    } else if (strcmp(speed, "instant") == 0) {
        disc_timing = PSYQ_CD_INSTANT;
    } else {
        return 0;
    }
    psyq_cd_set_timing(disc_timing);
    return 1;
}

void port_disc_fast_loading(int multiple) {
    psyq_cd_set_timing(multiple == 0 ? PSYQ_CD_INSTANT : disc_timing);
    psyq_cd_set_data_speed(multiple == 0 ? 1 : multiple);
}
