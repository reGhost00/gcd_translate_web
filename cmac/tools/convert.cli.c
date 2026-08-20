/* convert.cli.c — encode WAV / ADPCM-WAV to APE, or decode APE to WAV.
 *
 * Usage:
 *     convert.cli [-level fast|normal|high|extra|insane] [file...]
 *     convert.cli                    # no args: show file picker dialog
 *     convert.cli -i                 # same as the no-args form
 *
 * Each input path can be a file or a directory (the latter is walked
 * for *.wav / *.ape). Output is written next to the input with the
 * matching opposite suffix.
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

#ifndef _WIN32
#include <glob.h>
#endif

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>

static wchar_t* utf8_to_wide(const char* utf8)
{
    int n;
    wchar_t* w;
    if (!utf8) return NULL;
    n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0) return NULL;
    w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
    return w;
}

static FILE* open_utf8(const char* path, const wchar_t* wmode)
{
    wchar_t* wpath = utf8_to_wide(path);
    FILE* f;
    if (!wpath) return NULL;
    f = _wfopen(wpath, wmode);
    free(wpath);
    return f;
}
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

static int has_ext(const char* path, const char* ext)
{
    const char* dot = strrchr(path, '.');
    size_t n;
    if (!dot || !dot[1] || !ext) return 0;
    n = strlen(ext);
    for (size_t i = 0; i < n; i++) {
        if (!dot[1 + i] || tolower((unsigned char)dot[1 + i]) != ext[i])
            return 0;
    }
    return dot[1 + n] == 0;
}

static const char* derive_output_path(const char* in_path, char* scratch, size_t scratch_size)
{
    size_t n = strlen(in_path);
    const char* repl = NULL;
    if (n >= 4 && has_ext(in_path, "wav"))
        repl = "ape";
    else if (n >= 4 && has_ext(in_path, "ape"))
        repl = "wav";
    if (!repl) {
        snprintf(scratch, scratch_size, "%s.wav", in_path);
        return scratch;
    }
    if (n + 4 >= scratch_size) {
        snprintf(scratch, scratch_size, "%s.%s", in_path, repl);
        return scratch;
    }
    memcpy(scratch, in_path, n - 3);
    memcpy(scratch + (n - 3), repl, 4);
    return scratch;
}

static int write_file(const char* path, const uint8_t* bytes, uint32_t n)
{
#ifdef _WIN32
    FILE* f = open_utf8(path, L"wb");
#else
    FILE* f = fopen(path, "wb");
#endif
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
    mac_error_t* err = NULL;
    uint32_t n = 0;
    uint8_t* blob = NULL;
    char scratch[2048];
    const char* out;
    int encode;

    fprintf(stdout, "%s -> ", in_path);
    fflush(stdout);

    if (has_ext(in_path, "wav"))
        encode = 1;
    else if (has_ext(in_path, "ape"))
        encode = 0;
    else {
        fprintf(stdout, "SKIP (not wav/ape)\n");
        return false;
    }

    if (encode)
        blob = mac_encoder_convert(in_path, level, NULL, &n, &err);
    else
        blob = mac_decoder_convert(in_path, NULL, &n, &err);
    if (!blob) {
        fprintf(stdout, "FAILED\n");
        if (err)
            mac_error_print_and_free(err);
        return false;
    }
    out = derive_output_path(in_path, scratch, sizeof(scratch));
    if (!write_file(out, blob, n)) {
        mac_misc_free(blob);
        return false;
    }
    mac_misc_free(blob);
    fprintf(stdout, "%s (%u bytes)\n", out, n);
    return true;
}

static int process_dialog_selection(mac_encode_levels_e level)
{
    const char* filter[] = { "*.wav", "*.ape" };
    const char* sel = tinyfd_openFileDialog("Select WAV / APE file(s)",
                                            NULL, 2, filter, "WAV / APE",
                                            1);
    if (!sel) return 0;

    int n_ok = 0, n_in = 0;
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
                if (has_ext(path, "wav") || has_ext(path, "ape")) {
                    if (process_one(path, level)) n_ok++;
                    n_in++;
                }
                free(path);
            }
        }
        s = *end ? end + 1 : end;
    }
    fprintf(stderr, "%d/%d files ok\n", n_ok, n_in);
    return n_ok;
}

static int is_dir(const char* path)
{
#ifdef _WIN32
    wchar_t* wpath = utf8_to_wide(path);
    DWORD attr;
    if (!wpath) return 0;
    attr = GetFileAttributesW(wpath);
    free(wpath);
    return (attr != INVALID_FILE_ATTRIBUTES) && (attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode);
#endif
}

#ifdef _WIN32
static int process_dir_ext(const char* dir, const char* ext, mac_encode_levels_e level, int* n_files)
{
    char pattern[1024];
    int n_ok = 0;
    snprintf(pattern, sizeof(pattern), "%s\\*.%s", dir, ext);
    {
        wchar_t* wpattern = utf8_to_wide(pattern);
        WIN32_FIND_DATAW fd;
        HANDLE h;
        if (!wpattern) return 0;
        h = FindFirstFileW(wpattern, &fd);
        free(wpattern);
        if (h == INVALID_HANDLE_VALUE) return 0;
        do {
            char* name;
            char full[2048];
            int n;
            if (fd.cFileName[0] == '.') continue;
            n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
            if (n <= 0) continue;
            name = (char*)malloc((size_t)n);
            if (!name) continue;
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, n, NULL, NULL);
            snprintf(full, sizeof(full), "%s\\%s", dir, name);
            free(name);
            if (process_one(full, level)) n_ok++;
            (*n_files)++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return n_ok;
}
#endif

static int process_dir(const char* dir, mac_encode_levels_e level)
{
    int n_files = 0, n_ok = 0;
#ifdef _WIN32
    n_ok += process_dir_ext(dir, "wav", level, &n_files);
    n_ok += process_dir_ext(dir, "ape", level, &n_files);
#else
    const char* exts[] = { "wav", "ape" };
    for (int e = 0; e < 2; e++) {
        char pattern[2048];
        snprintf(pattern, sizeof(pattern), "%s/*.%s", dir, exts[e]);
        glob_t g = {0};
        if (glob(pattern, 0, NULL, &g) == 0) {
            for (size_t k = 0; k < g.gl_pathc; k++) {
                if (process_one(g.gl_pathv[k], level)) n_ok++;
                n_files++;
            }
            globfree(&g);
        }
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
        "  -level  L  compression level for WAV->APE (default normal)\n"
        "  file    .wav encodes to sibling .ape; .ape decodes to sibling .wav\n"
        "          directories are walked for both suffixes.\n",
        prog);
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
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
        argv[positional_count + 1] = argv[a];
        positional_count++;
    }
    argv[positional_count + 1] = NULL;
    argc = positional_count + 1;

    if (positional_count == 0 || i_mode) {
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
