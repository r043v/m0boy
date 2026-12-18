// Native CHD discs: the CD-ROM CHD is decoded once (libchdr, vendored under libchdr/) into a per-track BIN + CUE set in a cache
// directory, which the CUE opener then maps like any other dump.  Later opens reuse the cache.
#include "saturn_chd.h"
#include <libchdr/chd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

#define FRAME_RAW 2352u

static void mkdirs(char *path)
{
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        MKDIR(path);
        *p = '/';
    }
    MKDIR(path);
}

int saturn_chd_to_cue(const char *chd_path, char *cue_path, size_t cue_size, char *error, size_t error_size)
{
    const char *base = strrchr(chd_path, '/');
    base = base ? base + 1 : chd_path;
    char stem[300];
    snprintf(stem, sizeof stem, "%s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;

    // Cache location: $M0BOY_CD_CACHE, else $XDG_CACHE_HOME/m0boy/cd, else ~/.cache/m0boy/cd, else next to the CHD.
    char dir[1024];
    const char *env = getenv("M0BOY_CD_CACHE"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    if (env && *env) snprintf(dir, sizeof dir, "%s/%s", env, stem);
    else if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/m0boy/cd/%s", xdg, stem);
    else if (home && *home) snprintf(dir, sizeof dir, "%s/.cache/m0boy/cd/%s", home, stem);
    else snprintf(dir, sizeof dir, "%.*s.cd", (int)(strlen(chd_path) - (dot ? strlen(dot) : 0)), chd_path);
    char marker[1100];
    snprintf(marker, sizeof marker, "%s/.complete", dir);
    snprintf(cue_path, cue_size, "%s/%s.cue", dir, stem);

    // The marker holds the CHD size and mtime: a replaced CHD invalidates the cache.
    struct stat st;
    char stamp[96] = "";
    if (!stat(chd_path, &st)) snprintf(stamp, sizeof stamp, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *m = fopen(marker, "r");
    if (m) {
        char have[96] = "";
        if (fgets(have, sizeof have, m) && !strcmp(have, stamp)) { fclose(m); return 1; }
        fclose(m);
    }

    chd_file *chd;
    if (chd_open(chd_path, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE) {
        snprintf(error, error_size, "%s: not a readable CHD", chd_path);
        return 0;
    }
    char work[1024];
    snprintf(work, sizeof work, "%s", dir);
    mkdirs(work);
    const chd_header *h = chd_get_header(chd);
    const unsigned unit = h->unitbytes, per_hunk = h->hunkbytes / unit;
    unsigned char *hunk = malloc(h->hunkbytes);
    char path[1300];
    snprintf(path, sizeof path, "%s", cue_path);
    FILE *cue = fopen(path, "w");
    if (!hunk || !cue || !unit || !per_hunk) {
        snprintf(error, error_size, "%s: cannot write the cache %s (%s)", chd_path, dir, strerror(errno));
        if (cue) fclose(cue);
        free(hunk);
        chd_close(chd);
        return 0;
    }
    unsigned frame_base = 0, cur = ~0u;   // CHD frames of a track are padded to a multiple of 4
    int tracks = 0, ok = 1;
    for (int idx = 0; idx < 99 && ok; idx++) {
        char meta[512];
        uint32_t len = 0;
        int tn = 0, frames = 0, pregap = 0, postgap = 0;
        char type[32] = "", sub[32] = "", pgtype[32] = "", pgsub[32] = "";
        if (chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, idx, meta, sizeof meta, &len, NULL, NULL) == CHDERR_NONE) {
            if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
                       &tn, type, sub, &frames, &pregap, pgtype, pgsub, &postgap) < 4) break;
        } else if (chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, idx, meta, sizeof meta, &len, NULL, NULL) == CHDERR_NONE) {
            if (sscanf(meta, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &tn, type, sub, &frames) < 4) break;
        } else break;
        const int audio = !strcmp(type, "AUDIO");
        char bin[400], full[1500];
        snprintf(bin, sizeof bin, "%s (Track %d).bin", stem, tn);
        snprintf(full, sizeof full, "%s/%s", dir, bin);
        FILE *out = fopen(full, "wb");
        if (!out) { ok = 0; break; }
        for (int f = 0; f < frames && ok; f++) {
            const unsigned fr = frame_base + (unsigned)f, hn = fr / per_hunk, off = (fr % per_hunk) * unit;
            if (hn != cur) {
                if (chd_read(chd, hn, hunk) != CHDERR_NONE) { ok = 0; break; }
                cur = hn;
            }
            if (audio) {   // CHD stores CD audio big-endian; a BIN wants little-endian
                unsigned char swap[FRAME_RAW];
                for (unsigned i = 0; i < FRAME_RAW; i += 2) { swap[i] = hunk[off + i + 1]; swap[i + 1] = hunk[off + i]; }
                ok = fwrite(swap, 1, FRAME_RAW, out) == FRAME_RAW;
            } else
                ok = fwrite(hunk + off, 1, FRAME_RAW, out) == FRAME_RAW;
        }
        ok = fclose(out) == 0 && ok;
        frame_base += ((unsigned)frames + 3u) & ~3u;
        const char *mode = audio ? "AUDIO" : (!strcmp(type, "MODE1_RAW") || !strcmp(type, "MODE1")) ? "MODE1/2352" : "MODE2/2352";
        fprintf(cue, "FILE \"%s\" BINARY\n  TRACK %02d %s\n", bin, tn, mode);
        if (pregap > 0 && pgtype[0] == 'V')   // pregap stored in the file: INDEX 00 at its start
            fprintf(cue, "    INDEX 00 00:00:00\n    INDEX 01 %02d:%02d:%02d\n", pregap / 4500, pregap / 75 % 60, pregap % 75);
        else {
            if (pregap > 0) fprintf(cue, "    PREGAP %02d:%02d:%02d\n", pregap / 4500, pregap / 75 % 60, pregap % 75);
            fprintf(cue, "    INDEX 01 00:00:00\n");
        }
        tracks++;
    }
    ok = fclose(cue) == 0 && ok && tracks > 0;
    free(hunk);
    chd_close(chd);
    if (!ok) {
        snprintf(error, error_size, "%s: CHD decoding failed (disk full or not a CD-ROM CHD)", chd_path);
        return 0;
    }
    m = fopen(marker, "w");
    if (m) { fputs(stamp, m); fclose(m); }
    return 1;
}
