/* Emscripten filesystem shim for Hookshot:
   - Read-only romfs paths read exact byte ranges from HTTP/OPFS via romfs_index.json.
   - Writable user/save/cache/temp paths use Emscripten POSIX storage backed by IDBFS. */
#include <windows.h>
#include "../host/hos.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int web_js_fetch_all(const char *url, void *dst, size_t cap);
extern int web_js_load_romfs_index(const char *url, char **out_buf, int *out_len);
extern int web_js_romfs_read_range(const char *rel_path, uint64_t offset, void *dst, uint32_t size);
extern void web_js_sync_saves(void);

enum { H_FILE = 0x57480005, H_FIND = 0x57480006 };

typedef struct {
    char *path;
    uint64_t size;
    int is_dir;
} RomEntry;

static RomEntry *rom_entries = NULL;
static int rom_entry_count = 0;
static char romfs_prefix[512] = "romfs";

static void norm_path(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < cap; i++) {
        char c = in[i] == '\\' ? '/' : in[i];
        if (c == '/' && j > 0 && out[j - 1] == '/') continue;
        out[j++] = c;
    }
    while (j > 1 && out[j - 1] == '/') j--;
    out[j] = 0;
}

static int cmp_rom_entry(const void *a, const void *b) {
    return strcmp(((const RomEntry *)a)->path, ((const RomEntry *)b)->path);
}

static const char *strip_romfs_prefix(const char *path) {
    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    size_t plen = strlen(romfs_prefix);
    if (strncmp(norm, romfs_prefix, plen) == 0) {
        if (norm[plen] == 0) return "";
        if (norm[plen] == '/') return norm + plen + 1;
    }
    if (strncmp(norm, "/romfs/", 7) == 0) return norm + 7;
    if (strcmp(norm, "/romfs") == 0 || strcmp(norm, "romfs") == 0) return "";
    if (strncmp(norm, "romfs/", 6) == 0) return norm + 6;
    return NULL;
}

static const RomEntry *find_rom_entry(const char *rel) {
    if (!rom_entries || !rel) return NULL;
    if (!*rel) {
        static const RomEntry root_dir = {"", 0, 1};
        return &root_dir;
    }
    RomEntry key = {(char *)rel, 0, 0};
    return (const RomEntry *)bsearch(&key, rom_entries, (size_t)rom_entry_count, sizeof(RomEntry), cmp_rom_entry);
}

void web_fs_init(const char *manifest, const char *romfs) {
    if (romfs && *romfs) {
        norm_path(romfs, romfs_prefix, sizeof romfs_prefix);
    }
    const char *url = (manifest && *manifest) ? manifest : "/wasm/romfs_index.json";
    char *json_buf = NULL;
    int json_len = 0;
    if (!web_js_load_romfs_index(url, &json_buf, &json_len) || !json_buf || json_len <= 0) {
        hos_log("web_fs: romfs index unavailable (%s); falling back to POSIX paths", url);
        free(json_buf);
        return;
    }
    /* Minimal parser for flat JSON object: {"rel/path": size, ...} */
    int cap = 1024;
    rom_entries = (RomEntry *)malloc((size_t)cap * sizeof(RomEntry));
    rom_entry_count = 0;
    const char *p = json_buf;
    const char *end = json_buf + json_len;
    while (p < end) {
        while (p < end && *p != '"') p++;
        if (p >= end) break;
        p++;
        const char *kstart = p;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) p += 2;
            else p++;
        }
        if (p >= end) break;
        size_t klen = (size_t)(p - kstart);
        p++;
        while (p < end && (*p == ' ' || *p == '\t' || *p == ':' || *p == '\n' || *p == '\r')) p++;
        uint64_t fsize = strtoull(p, (char **)&p, 10);
        if (rom_entry_count >= cap) {
            cap *= 2;
            rom_entries = (RomEntry *)realloc(rom_entries, (size_t)cap * sizeof(RomEntry));
        }
        char *rel = (char *)malloc(klen + 1);
        memcpy(rel, kstart, klen);
        rel[klen] = 0;
        rom_entries[rom_entry_count++] = (RomEntry){rel, fsize, 0};
    }
    free(json_buf);
    qsort(rom_entries, (size_t)rom_entry_count, sizeof(RomEntry), cmp_rom_entry);
    hos_log("web_fs: indexed %d romfs files from %s", rom_entry_count, url);
}

int web_fetch_all(const char *url, void *dst, size_t cap) {
    return web_js_fetch_all(url, dst, cap);
}

typedef struct {
    int type;
    int is_rom;
    int fd;
    int writable;
    uint64_t pos;
    uint64_t size;
    char rom_rel[MAX_PATH];
} WFile;

typedef struct {
    int type;
    DIR *dir;
    char dir_path[MAX_PATH];
    char pattern[256];
    int rom_mode;
    int rom_idx;
    char rom_prefix[MAX_PATH];
    char last_dir_emitted[256];
} WFind;

int web_fs_is_handle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE || (uintptr_t)h <= 0x10000) return 0;
    const int t = *(const int *)h;
    return t == H_FILE || t == H_FIND;
}

BOOL web_fs_close_handle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    const int t = *(const int *)h;
    if (t == H_FILE) {
        WFile *f = (WFile *)h;
        if (!f->is_rom && f->fd >= 0) close(f->fd);
        if (f->writable) web_js_sync_saves();
        free(f);
        return TRUE;
    }
    return FALSE;
}

static void make_parents(const char *path) {
    char buf[MAX_PATH];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    }
}

HANDLE CreateFileA(LPCSTR path, DWORD access, DWORD share, void *attr, DWORD disposition, DWORD flags, HANDLE tmpl) {
    (void)share, (void)attr, (void)flags, (void)tmpl;
    if (!path || !*path) return INVALID_HANDLE_VALUE;
    const char *rom_rel = strip_romfs_prefix(path);
    if (rom_rel != NULL && !(access & GENERIC_WRITE) && rom_entries != NULL) {
        const RomEntry *e = find_rom_entry(rom_rel);
        if (!e || e->is_dir) {
            SetLastError(ERROR_FILE_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
        WFile *f = (WFile *)calloc(1, sizeof *f);
        f->type = H_FILE;
        f->is_rom = 1;
        f->fd = -1;
        f->size = e->size;
        snprintf(f->rom_rel, sizeof f->rom_rel, "%s", rom_rel);
        return (HANDLE)f;
    }

    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    int oflags = (access & GENERIC_WRITE) ? ((access & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (disposition == CREATE_NEW) oflags |= O_CREAT | O_EXCL;
    else if (disposition == CREATE_ALWAYS) oflags |= O_CREAT | O_TRUNC;
    else if (disposition == OPEN_ALWAYS) oflags |= O_CREAT;
    else if (disposition == TRUNCATE_EXISTING) oflags |= O_TRUNC;

    if (oflags & O_CREAT) make_parents(norm);
    int fd = open(norm, oflags, 0644);
    if (fd < 0) {
        SetLastError(errno == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    struct stat st;
    fstat(fd, &st);
    WFile *f = (WFile *)calloc(1, sizeof *f);
    f->type = H_FILE;
    f->fd = fd;
    f->writable = (access & GENERIC_WRITE) != 0;
    f->size = (uint64_t)st.st_size;
    return (HANDLE)f;
}

BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, OVERLAPPED *ov) {
    if (got) *got = 0;
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE || !buf) return FALSE;
    WFile *f = (WFile *)h;
    uint64_t off = ov ? (((uint64_t)ov->OffsetHigh << 32) | ov->Offset) : f->pos;
    if (f->is_rom) {
        if (off >= f->size) return TRUE;
        uint32_t want = (uint32_t)((off + n > f->size) ? (f->size - off) : n);
        int rd = web_js_romfs_read_range(f->rom_rel, off, buf, want);
        if (rd < 0) return FALSE;
        if (!ov) f->pos = off + (uint64_t)rd;
        if (got) *got = (DWORD)rd;
        return TRUE;
    }
    ssize_t rd = pread(f->fd, buf, n, (off_t)off);
    if (rd < 0) return FALSE;
    if (!ov) f->pos = off + (uint64_t)rd;
    if (got) *got = (DWORD)rd;
    return TRUE;
}

BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *put, OVERLAPPED *ov) {
    if (put) *put = 0;
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE || !buf) return FALSE;
    WFile *f = (WFile *)h;
    if (f->is_rom) return FALSE;
    uint64_t off = ov ? (((uint64_t)ov->OffsetHigh << 32) | ov->Offset) : f->pos;
    ssize_t wr = pwrite(f->fd, buf, n, (off_t)off);
    if (wr < 0) return FALSE;
    if (!ov) f->pos = off + (uint64_t)wr;
    if (off + (uint64_t)wr > f->size) f->size = off + (uint64_t)wr;
    if (put) *put = (DWORD)wr;
    return TRUE;
}

BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER *pos, DWORD method) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE) return FALSE;
    WFile *f = (WFile *)h;
    int64_t base = method == FILE_CURRENT ? (int64_t)f->pos : method == FILE_END ? (int64_t)f->size : 0;
    int64_t np = base + dist.QuadPart;
    if (np < 0) return FALSE;
    f->pos = (uint64_t)np;
    if (!f->is_rom) lseek(f->fd, (off_t)np, SEEK_SET);
    if (pos) pos->QuadPart = np;
    return TRUE;
}

BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER *size) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE || !size) return FALSE;
    WFile *f = (WFile *)h;
    if (!f->is_rom) {
        struct stat st;
        if (fstat(f->fd, &st) == 0) f->size = (uint64_t)st.st_size;
    }
    size->QuadPart = (LONGLONG)f->size;
    return TRUE;
}

DWORD GetFileSize(HANDLE h, DWORD *high) {
    LARGE_INTEGER li;
    if (!GetFileSizeEx(h, &li)) return INVALID_FILE_SIZE;
    if (high) *high = (DWORD)(li.QuadPart >> 32);
    return (DWORD)(li.QuadPart & 0xFFFFFFFFu);
}

BOOL SetEndOfFile(HANDLE h) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE) return FALSE;
    WFile *f = (WFile *)h;
    if (f->is_rom) return FALSE;
    if (ftruncate(f->fd, (off_t)f->pos) != 0) return FALSE;
    f->size = f->pos;
    return TRUE;
}

BOOL FlushFileBuffers(HANDLE h) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FILE) return FALSE;
    WFile *f = (WFile *)h;
    if (!f->is_rom && f->writable) {
        fsync(f->fd);
        web_js_sync_saves();
    }
    return TRUE;
}

DWORD GetFileType(HANDLE h) {
    (void)h;
    return FILE_TYPE_DISK;
}

HANDLE GetStdHandle(DWORD which) { return (HANDLE)(intptr_t)(which == STD_INPUT_HANDLE ? 0 : which == STD_OUTPUT_HANDLE ? 1 : 2); }
BOOL GetConsoleMode(HANDLE h, DWORD *mode) { (void)h, (void)mode; return FALSE; }

DWORD GetFileAttributesA(LPCSTR path) {
    if (!path || !*path) return INVALID_FILE_ATTRIBUTES;
    const char *rom_rel = strip_romfs_prefix(path);
    if (rom_rel != NULL && rom_entries != NULL) {
        if (!*rom_rel) return FILE_ATTRIBUTE_DIRECTORY;
        if (find_rom_entry(rom_rel)) return FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY;
        size_t rlen = strlen(rom_rel);
        for (int i = 0; i < rom_entry_count; i++) {
            if (strncmp(rom_entries[i].path, rom_rel, rlen) == 0 && rom_entries[i].path[rlen] == '/') {
                return FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY;
            }
        }
        return INVALID_FILE_ATTRIBUTES;
    }
    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    struct stat st;
    if (stat(norm, &st) != 0) return INVALID_FILE_ATTRIBUTES;
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

BOOL CreateDirectoryA(LPCSTR path, void *attr) {
    (void)attr;
    if (!path || !*path) return FALSE;
    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    make_parents(norm);
    return mkdir(norm, 0755) == 0 || errno == EEXIST;
}

BOOL RemoveDirectoryA(LPCSTR path) {
    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    return rmdir(norm) == 0;
}

BOOL DeleteFileA(LPCSTR path) {
    char norm[MAX_PATH];
    norm_path(path, norm, sizeof norm);
    return unlink(norm) == 0;
}

BOOL MoveFileA(LPCSTR from, LPCSTR to) {
    char nf[MAX_PATH], nt[MAX_PATH];
    norm_path(from, nf, sizeof nf);
    norm_path(to, nt, sizeof nt);
    make_parents(nt);
    return rename(nf, nt) == 0;
}

BOOL MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags) {
    (void)flags;
    return MoveFileA(from, to);
}

BOOL CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists) {
    char nf[MAX_PATH], nt[MAX_PATH];
    norm_path(from, nf, sizeof nf);
    norm_path(to, nt, sizeof nt);
    if (fail_if_exists && access(nt, F_OK) == 0) return FALSE;
    FILE *src = fopen(nf, "rb");
    if (!src) return FALSE;
    make_parents(nt);
    FILE *dst = fopen(nt, "wb");
    if (!dst) { fclose(src); return FALSE; }
    char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, src)) > 0) fwrite(buf, 1, n, dst);
    fclose(src);
    fclose(dst);
    return TRUE;
}

HANDLE FindFirstFileA(LPCSTR pattern, WIN32_FIND_DATAA *fd) {
    if (!pattern || !fd) return INVALID_HANDLE_VALUE;
    char norm[MAX_PATH];
    norm_path(pattern, norm, sizeof norm);
    char *slash = strrchr(norm, '/');
    char dir[MAX_PATH], pat[256];
    if (slash) {
        size_t dl = (size_t)(slash - norm);
        if (dl == 0) strcpy(dir, "/");
        else { memcpy(dir, norm, dl); dir[dl] = 0; }
        snprintf(pat, sizeof pat, "%s", slash + 1);
    } else {
        strcpy(dir, ".");
        snprintf(pat, sizeof pat, "%s", norm);
    }
    if (strcmp(pat, "*.*") == 0) strcpy(pat, "*");

    const char *rom_rel = strip_romfs_prefix(dir);
    if (rom_rel != NULL && rom_entries != NULL) {
        WFind *wf = (WFind *)calloc(1, sizeof *wf);
        wf->type = H_FIND;
        wf->rom_mode = 1;
        snprintf(wf->rom_prefix, sizeof wf->rom_prefix, "%s", rom_rel);
        snprintf(wf->pattern, sizeof wf->pattern, "%s", pat);
        if (FindNextFileA((HANDLE)wf, fd)) return (HANDLE)wf;
        free(wf);
        SetLastError(ERROR_NO_MORE_FILES);
        return INVALID_HANDLE_VALUE;
    }

    DIR *d = opendir(dir);
    if (!d) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    WFind *wf = (WFind *)calloc(1, sizeof *wf);
    wf->type = H_FIND;
    wf->dir = d;
    snprintf(wf->dir_path, sizeof wf->dir_path, "%s", dir);
    snprintf(wf->pattern, sizeof wf->pattern, "%s", pat);
    if (FindNextFileA((HANDLE)wf, fd)) return (HANDLE)wf;
    closedir(d);
    free(wf);
    SetLastError(ERROR_NO_MORE_FILES);
    return INVALID_HANDLE_VALUE;
}

BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FIND || !fd) return FALSE;
    WFind *wf = (WFind *)h;
    if (wf->rom_mode) {
        size_t plen = strlen(wf->rom_prefix);
        while (wf->rom_idx < rom_entry_count) {
            const RomEntry *e = &rom_entries[wf->rom_idx++];
            const char *rest = e->path;
            if (plen > 0) {
                if (strncmp(e->path, wf->rom_prefix, plen) != 0 || e->path[plen] != '/') continue;
                rest = e->path + plen + 1;
            }
            const char *sl = strchr(rest, '/');
            char name[256];
            int is_dir = sl != NULL;
            if (is_dir) {
                size_t nl = (size_t)(sl - rest);
                if (nl >= sizeof name) nl = sizeof name - 1;
                memcpy(name, rest, nl);
                name[nl] = 0;
                if (strcmp(name, wf->last_dir_emitted) == 0) continue;
                snprintf(wf->last_dir_emitted, sizeof wf->last_dir_emitted, "%s", name);
            } else {
                snprintf(name, sizeof name, "%s", rest);
            }
            if (fnmatch(wf->pattern, name, 0) != 0) continue;
            memset(fd, 0, sizeof *fd);
            fd->dwFileAttributes = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            fd->nFileSizeLow = (DWORD)(e->size & 0xFFFFFFFFu);
            fd->nFileSizeHigh = (DWORD)(e->size >> 32);
            snprintf(fd->cFileName, sizeof fd->cFileName, "%s", name);
            return TRUE;
        }
        SetLastError(ERROR_NO_MORE_FILES);
        return FALSE;
    }

    struct dirent *de;
    while ((de = readdir(wf->dir)) != NULL) {
        if (fnmatch(wf->pattern, de->d_name, 0) != 0) continue;
        char full[MAX_PATH];
        snprintf(full, sizeof full, "%s/%s", wf->dir_path, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        memset(fd, 0, sizeof *fd);
        fd->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        fd->nFileSizeLow = (DWORD)((uint64_t)st.st_size & 0xFFFFFFFFu);
        fd->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", de->d_name);
        return TRUE;
    }
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

BOOL FindClose(HANDLE h) {
    if (!web_fs_is_handle(h) || *(int *)h != H_FIND) return FALSE;
    WFind *wf = (WFind *)h;
    if (wf->dir) closedir(wf->dir);
    free(wf);
    return TRUE;
}
