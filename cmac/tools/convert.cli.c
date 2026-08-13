/* convert.cli.c — minimal command-line tool: encode WAV / ADPCM-WAV
 * files into APE format, dropping the output next to each input with
 * the .ape extension.
 *
 * Usage:
 *     convert.cli [-level fast|normal|high|extra|insane] [file...]
 *     convert.cli                    # no args: show file picker dialog
 *     convert.cli -i                 # same as the no-args form
 *
 * Each input path can be a file or a directory (the latter is walked
 * for *.wav). Output is always written to a sibling `.ape` file
 * (in-place under the same directory).
 */

#define _CRT_SECURE_NO_WARNINGS 1
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cmac.h"
#include "tinyfiledialogs.h"

#ifdef _WIN32
#include <windows.h>
#endif

static mac_encode_levels_e parse_level(const char* s)
{
    if (!s) return MAC_ENCODE_LEVEL_NORMAL;
    char l = (char)tolower((unsigned char)s[0]);
    if (l == 'f') return MAC_ENCODE_LEVEL_FAST;
    if (l == 'n') return MAC_ENCODE_LEVEL_NORMAL;
    if (l == 'h') return MAC_ENCODE_LEVEL_HIGH;
    if (l == 'e') return MAC_ENCODE_LEVEL_EXTRA;
    if (l == 'i') return MAC_ENCODE_LEVEL_INSANE;
    fprintf(stderr, "unknown level '%s' (using NORMAL)\n", s);
    return MAC_ENCODE_LEVEL_NORMAL;
}

static int has_wav_ext(const char* path)
{
    const char* dot = strrchr(path, '.');
    if (!dot || !dot[1]) return 0;
    return (tolower((unsigned char)dot[1]) == 'w'
         && tolower((unsigned char)dot[2]) == 'a'
         && tolower((unsigned char)dot[3]) == 'v'
         && dot[4] == 0);
}

/* Replace ".wav" suffix with ".ape" in-place. Returns the input
 * buffer (or a static fallback ".ape" if there's no .wav suffix). */
static const char* derive_output_path(const char* in_path, char* scratch, size_t scratch_size)
{
    size_t n = strlen(in_path);
    if (n < 4 || !has_wav_ext(in_path)) {
        snprintf(scratch, scratch_size, "%s.ape", in_path);
        return scratch;
    }
    if (n + 4 >= scratch_size) {
        /* fall back to .ape appended without trimming */
        snprintf(scratch, scratch_size, "%s.ape", in_path);
        return scratch;
    }
    memcpy(scratch, in_path, n - 3);   /* drop ".wav" */
    memcpy(scratch + (n - 3), "ape", 4);   /* append "ape" + NUL */
    return scratch;
}

static int write_file(const char* path, const uint8_t* bytes, uint32_t n)
{
    FILE* f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "  cannot open '%s' for write: %s\n", path, strerror(errno));
        return 0;
    }
    size_t want = n;
    size_t got = fwrite(bytes, 1, want, f);
    fclose(f);
    if (got != want) {
        fprintf(stderr, "  short write to '%s' (%zu/%u)\n", path, got, n);
        return 0;
    }
    return 1;
}

static bool process_one(const char* in_path, mac_encode_levels_e level)
{
    fprintf(stdout, "%s -> ", in_path);
    fflush(stdout);

    // mac_cancellable_t* canc = mac_cancellable_new();

    return false;
}

/* Open the system file picker (tinyfiledialogs, same as player.c) and
 * encode every selected *.wav into a sibling .ape. Multi-select paths
 * come back joined by '|'; returns the number of files converted. */
static int process_dialog_selection(mac_encode_levels_e level)
{
    const char* filter[] = { "*.wav" };
    const char* sel = tinyfd_openFileDialog("Select WAV file(s) to convert",
                                            NULL, 1, filter, "WAV / ADPCM-WAV",
                                            1 /* allowMultiSelect */);
    if (!sel) return 0; /* user cancelled */

    int n_ok = 0, n_wav = 0;
    const char* s = sel;
    while (*s) {
        const char* end = strchr(s, '|');
        if (!end) end = s + strlen(s);
        size_t len = (size_t)(end - s);
        if (len > 0) {
            char* path = (char*)malloc(len + 1);
            if (path) {
                memcpy(path, s, len);
                path[len] = '\0';
                if (has_wav_ext(path)) {
                    if (process_one(path, level)) n_ok++;
                    n_wav++;
                }
                free(path);
            }
        }
        s = *end ? end + 1 : end;
    }
    fprintf(stderr, "%d/%d wav files ok\n", n_ok, n_wav);
    return n_ok;
}

static int is_dir(const char* path)
{
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode);
}

/* Walk a directory non-recursively, processing every *.wav. */
static int process_dir(const char* dir, mac_encode_levels_e level)
{
    int n_files = 0, n_ok = 0;
#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*.wav", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((const wchar_t*)pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.cFileName[0] == '.') continue;
        char full[2048];
        snprintf(full, sizeof(full), "%s\\%ls", dir, (const wchar_t*)fd.cFileName);
        if (process_one(full, level)) n_ok++;
        n_files++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    char pattern[2048];
    snprintf(pattern, sizeof(pattern), "%s/*.wav", dir);
    glob_t g = {0};
    if (glob(pattern, 0, NULL, &g) == 0) {
        for (size_t k = 0; k < g.gl_pathc; k++) {
            if (process_one(g.gl_pathv[k], level)) n_ok++;
            n_files++;
        }
        globfree(&g);
    }
#endif
    fprintf(stderr, "%s: %d/%d files ok\n", dir, n_ok, n_files);
    return n_ok;
}

static void usage(const char* prog)
{
    fprintf(stderr,
        "usage: %s [-level fast|normal|high|extra|insane] [file...]\n"
        "  with no args, opens the system file picker (tinyfiledialogs)\n"
        "  -level  L  compression level (default normal)\n"
        "  file    .wav input. Output is written next to each input\n"
        "          with the .wav suffix replaced by .ape.\n",
        prog);
}

int main(int argc, char** argv)
{
    mac_encode_levels_e level = MAC_ENCODE_LEVEL_NORMAL;
    int i_mode = 0;
    int positional_count = 0;
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "-h") == 0 || strcmp(argv[a], "--help") == 0) {
            usage(argv[0]); return 0;
        }
        if (strcmp(argv[a], "-level") == 0 && a + 1 < argc) {
            level = parse_level(argv[++a]); continue;
        }
        if (strcmp(argv[a], "-i") == 0) {
            i_mode = 1; continue;
        }
        if (argv[a][0] == '-') {
            fprintf(stderr, "unknown option '%s'\n", argv[a]);
            usage(argv[0]); return 1;
        }
        /* move to a temp argv */
        argv[positional_count + 1] = argv[a];
        positional_count++;
    }
    argv[positional_count + 1] = NULL;
    argc = positional_count + 1;

    if (positional_count == 0 || i_mode) {
        /* No file arguments: fall back to the system file picker. */
        int ok = process_dialog_selection(level);
        return ok > 0 ? 0 : 1;
    }
    int ok = 0, total = 0;
    for (int a = 1; a < argc; a++) {
        const char* path = argv[a];
        if (!path) continue;
        if (is_dir(path)) {
            ok += process_dir(path, level);
        } else {
            ok += process_one(path, level);
        }
        total++;
    }
    fprintf(stderr, "%d/%d ok\n", ok, total);
    return (ok == total) ? 0 : 1;
}
