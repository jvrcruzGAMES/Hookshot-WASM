/* Horizon OS layer, native host: process start and boot.

   What rtld and nn::init::Start do on hardware (see ports/zelda-totk/PORT.md, "How the game starts"), done here:
   map the guest window, load the relocated image (nx_image.py already linked it), make this host thread the
   guest main thread, run every module's DT_INIT in rtld's order (the SDK crt's _init: TLS registration with musl,
   then the module's constructors), then nninitStartup and nnMain.

   Usage: <game>.exe [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--prepare-shaders] [--compile-shaders all|most]
   Environment: HOS_TRACE=1 (log HLE calls), HOS_MEMORY_MB (memory the game is told it has),
                HOS_NVN_CONTINUE=1 (go on past nvnBootstrapLoader). */
#include "hos.h"
#include "save_backup.h"
#ifdef TRACY_ENABLE
#include "hos_tracy.h"
#endif
#ifndef HOOKSHOT_ENV_H   /* (env_on: the switches' one rule) */
#include "../gpu/vk/compat/hookshot_env.h"
#endif
#include "hos_paths.h"
#include "oot_heart_containers.h"   /* (the Discord status's pieces of heart) */
#include "game_layout.h"
#include "options_path.h"
#include "hos_wide_size.h"   /* (the widescreen picture's size, shared with the Insert menu) */
#include "ws_floor.h"        /* (the game's memory kept in RAM: HOS_WS_FLOOR_MB) */
#include "../gpu/vk/vk_api.h"
#include "../gpu/vk/oot_cheat_items.h"
#include "../gpu/vk/oot_teleport_capture.h"
#include "../gpu/vk/oot_tp_places_data.h"
#include "oot_teleport_check.h"   /* (the teleport's follow-up: a dropped request sent again) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef HOOKSHOT_VERSION   /* (nx2/build.py gives it: the release and a fingerprint of the sources, nx2/version.py) */
#define HOOKSHOT_VERSION "unknown"
#endif
const char *hos_version(void) { return HOOKSHOT_VERSION; }   /* (discord_rpc.c's status) */
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#else
#include <windows.h>   /* (linux: host/posix's) */
#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/sysinfo.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "hos_atomic_file.h"   /* (the files the saves' move copies, saves-moved.txt and the stand-ins' clean-up: whole or not at all) */
/* (linux) the separator of the paths the executable's folder is joined with */
#ifdef _WIN32
#define SEP 92
#define SEP_S "\\"
#else
#define SEP '/'
#define SEP_S "/"
#endif

#ifdef A64_MEM_ZERO
/* web: guest address = wasm address; the guest window is wasm memory below the host's data (-sGLOBAL_BASE) */
extern char __global_base;
uint64_t hos_space_end;
#define GUEST_SPACE (hos_space_end)
void web_fs_init(const char *manifest, const char *romfs);
int web_fetch_all(const char *url, void *dst, size_t cap);
#else
#define GUEST_SPACE HOS_GUEST_SPACE
#endif
#define IMAGE_BASE hos_image_base   /* (the lift's: Eden's layout) */

#ifdef _WIN32
static void no_power_throttling(void) {
    if (env_on("HOS_POWER_THROTTLING")) return;
    typedef BOOL(WINAPI * SetInfo)(HANDLE, int, LPVOID, DWORD);
    SetInfo set = (SetInfo)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    if (!set) return;
    struct { ULONG version, control, state; } s = {1, 0x1 | 0x4, 0};
    if (!set(GetCurrentProcess(), 4, &s, sizeof s)) {
        s.control = 0x1;
        set(GetCurrentProcess(), 4, &s, sizeof s);
    }
}
#endif

/* (hookshot) HOS_PROCESS_PRIORITY=0 normal, 1 above normal (default), 2 high: the process's own priority class while it runs (Windows puts
   it back when it exits). The game's threads run at the normal level, as the foreground window's threads do, and Windows raises
   those for a while on their window's events: on the terrace the 40-90 ms stalls came with another app's interface busy
   (its renderer 53 % of a core in the seconds with a stall against 6 % otherwise, hs205), the game's threads waiting, its
   render thread pinned to one core */
#ifdef _WIN32
static void process_priority(void) {
    const char *e = getenv("HOS_PROCESS_PRIORITY");
    const int level = e ? atoi(e) : 1;   /* (above normal by default since hs206-hs209, the same route alternated: frames >= 40 ms
                                             6 and 7 against 17 and 10, gaps >= 28 ms 23 and 21 against 34 and 27, the terrace's
                                             repeats 0.51 and 0.36 a second against 0.65 and 0.55) */
    const DWORD cls = level >= 2 ? HIGH_PRIORITY_CLASS : level == 1 ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    if (level > 0 && SetPriorityClass(GetCurrentProcess(), cls)) hos_log("process priority class: %s", level >= 2 ? "high" : "above normal");
}
#endif

#ifdef _WIN32
/* (hookshot) The game's memory kept in RAM under memory pressure: a soft working-set minimum (host/ws_floor.h, HOS_WS_FLOOR_MB) */
static void ws_floor(void) {
    uint64_t mb, ram_mb;
    unsigned long err;
    const int r = ws_floor_apply(getenv("HOS_WS_FLOOR_MB"), &mb, &ram_mb, &err);
    if (r > 0)
        hos_log("mem: the working set's minimum is %llu MB of the PC's %llu MB: Windows keeps that much of the game in RAM before "
                "it trims below it (HOS_WS_FLOOR_MB=0: Windows' own)", (unsigned long long)mb, (unsigned long long)ram_mb);
    else if (!r)
        hos_log("mem: the working set's minimum is Windows' own (HOS_WS_FLOOR_MB=0)");
    else
        hos_log("mem: a working set minimum of %llu MB was refused (error %lu): Windows' own stays", (unsigned long long)mb, err);
}
#endif

int hos_game_is_mkw(void) { return !strcmp(hos_main_build_id, "d00e4f399e411d0613aa8d26b1c02fef"); }

/* gen/hos_image.c (build.py lift) */
extern const uint64_t hos_main_stack_size;
extern const int hos_main_priority, hos_main_core, hos_module_count;
extern const uint64_t hos_module_init[];
extern const char *const hos_module_name[];
extern const uint64_t hos_entry_nninitStartup, hos_entry_nnMain;
extern const uint64_t hos_entry_init_libc0, hos_entry_init_libc1, hos_entry_init_libc2, hos_entry_nnosInitialize,
    hos_entry_nninitInitializeSdkModule;
/* nn_fs.c */
extern const char *hos_romfs_dir, *hos_user_dir;

/* HOS_LARGE_PAGES=1 (experiment): the guest window in 2 MB pages, for fewer TLB misses (the game touches hundreds of MB
   of scattered heap; 4 KB pages cover only ~12 MB of it in the CPU's TLB). The whole window is then physical memory at
   once (4 GB, locked), and Windows needs the account to hold "Lock pages in memory" (SeLockMemoryPrivilege, Local
   Security Policy > User Rights Assignment; log off and on after): without it this logs why and uses normal pages. */
int hos_large_pages;   /* (hos_mem.c: freed pages are not discarded then) */
#if defined(_WIN32) && !defined(A64_MEM_ZERO)
#pragma comment(lib, "advapi32.lib")   /* (the token privilege calls) */
static void *reserve_large(SIZE_T size) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return NULL;
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL looked = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid);
    const BOOL adjusted = looked && AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
    const DWORD err = GetLastError();
    CloseHandle(token);
    if (!adjusted || err == ERROR_NOT_ALL_ASSIGNED) {
        hos_log("mem: HOS_LARGE_PAGES: this account does not hold SeLockMemoryPrivilege (\"Lock pages in memory\"): "
                "normal pages");
        return NULL;
    }
    const SIZE_T large = GetLargePageMinimum();
    if (!large || size % large) return NULL;
    void *p = VirtualAlloc((void *)A64_HOST_BASE, size, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (!p) hos_log("mem: HOS_LARGE_PAGES: %llu MB of large pages not available (error %lu): normal pages",
                    (unsigned long long)(size >> 20), GetLastError());
    return p;
}
#endif

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
extern int hos_guest_memfd;   /* (below) */
static int startup_stderr = -1;   /* (keep startup warnings visible if stderr becomes hookshot_log.txt) */
#endif
/* The guest window lives at the constant A64_HOST_BASE (rt/a64.h), so lifted code never loads its base. */
static int reserve_guest(void) {
#if defined(A64_MEM_ZERO)
    hos_space_end = (uint64_t)(uintptr_t)&__global_base & ~0xFFFFULL;
    return hos_space_end >= (1ULL << 30);
#elif defined(_WIN32)
    /* Committed but untouched pages cost no physical memory. Not write-watched: lifted stores and host writes mark
       their pages themselves (the soft write watch, rt/a64.h A64_MARK), and the renderer reads those marks. */
    if (env_on("HOS_LARGE_PAGES") && reserve_large(GUEST_SPACE) == (void *)A64_HOST_BASE) {
        hos_large_pages = 1;
        hos_log("mem: the guest window is in large pages (%llu MB)", (unsigned long long)(GUEST_SPACE >> 20));
        return 1;
    }
    /* mkw-recomp: 512 GB reserved, committed as the runtime hands memory out (hos_commit) or on first touch */
    void hos_commit_init(void);
    hos_commit_init();
    int hos_reserve_guest_pages(int write_watch);   /* (mkw_glue.c: HOS_GUEST_PAGES=1, the heap and regions over a placeholder) */
    if (hos_reserve_guest_pages(0)) return 1;   /* (the window is not hardware write-watched: the soft write watch) */
    return VirtualAlloc((void *)A64_HOST_BASE, GUEST_SPACE, MEM_RESERVE, PAGE_NOACCESS) == (void *)A64_HOST_BASE;
#else
    /* (linux) the whole window readable and writable at once, its pages made as they are first touched (no commit
       step: MAP_NORESERVE). Decommitting is madvise (host/posix/win32_posix.c VirtualFree): the pages read as zero. */
    void hos_commit_init(void);
    hos_commit_init();   /* (the crash report) */
    /* The window is a memfd's, shared, so the Vulkan back end can hand the GPU the game's own pages as a dma-buf
       (udmabuf, gpu/vk/vk_memory.cpp import_dma_buf) instead of a host pointer: amdgpu checks every page of a host-pointer
       import again at each command submission, 15-45 ms a submission in Kokiri Forest. Pages of a shared mapping are freed
       with MADV_REMOVE, not MADV_DONTNEED (hos_posix_guest_discard). HOS_GUEST_MEMFD=0: anonymous memory, as before */
    {
        /* (only where /dev/udmabuf can be opened: a shared mapping's pages cannot be host-pointer imports (RADV:
           VK_ERROR_INVALID_EXTERNAL_HANDLE), so a pool udmabuf refused would be no import at all. A pool larger than udmabuf's
           size_limit_mb (64 MB unless raised) is imported as several dma-bufs bound into one sparse buffer, so no setting is
           needed. HOS_GUEST_MEMFD=1: the memfd all the same) */
        const char *e = getenv("HOS_GUEST_MEMFD");
        int usable = 0;
        unsigned long long limit_mb = 0;
        {
            const int u = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
            if (u < 0 && (errno == EACCES || errno == EPERM)) {
                const int err = errno;
                static int warned;
                if (!warned) {
                    warned = 1;
                    const char *warning = "WARNING: /dev/udmabuf permission denied; GPU imports may be slower, especially on AMD/RADV. "
                        "Ask your administrator for access via its device group or a device-specific udev rule "
                        "(see README, On Linux). Do not run the game as root.";
                    if (startup_stderr >= 0) dprintf(startup_stderr, "%s (%s)\n", warning, strerror(err));
                    hos_log("%s (%s)", warning, strerror(err));
                }
            }
            if (startup_stderr >= 0) close(startup_stderr), startup_stderr = -1;
            if (u >= 0) {
                close(u);
                FILE *f = fopen("/sys/module/udmabuf/parameters/size_limit_mb", "r");
                if (f) {
                    if (fscanf(f, "%llu", &limit_mb) != 1) limit_mb = 0;
                    fclose(f);
                } else {
                    /* A sandbox can expose the device without /sys/module. Match the renderer's conservative fallback;
                       a readable zero or malformed value must still keep automatic memfd selection off. */
                    limit_mb = 64;
                    if (!e) hos_log("mem: udmabuf's size limit is unavailable: trying the conservative 64 MB fallback");
                }
                usable = limit_mb > 0;
            }
            if (!usable && !e)
                hos_log("mem: guest memory stays host-pointer imports for the GPU (slow submissions on AMD): %s",
                        u < 0 ? "/dev/udmabuf cannot be opened" : "udmabuf's size_limit_mb cannot be read");
        }
        /* RX_VK_NO_DMABUF (set: the renderer makes no dma-bufs, gpu/vk/vk_memory.cpp import_dma_buf): anonymous memory, so
           its pools can be the host-pointer imports that switch asks for. Over the memfd they were no imports at all, every
           pool copied: 2-5 fps for ~15 s after the save loaded on an RX 9070 XT, and a teleport waited out that long
           arrival. HOS_GUEST_MEMFD=1: the memfd all the same */
        const int no_dmabuf = env_on("RX_VK_NO_DMABUF");   /* (as the renderer reads it: the switches' rule) */
        if (usable && no_dmabuf && !e)
            hos_log("mem: RX_VK_NO_DMABUF: the guest window is anonymous memory, for host-pointer imports");
        if (e ? !env_value_off(e) : usable && !no_dmabuf) {
            const int fd = (int)syscall(SYS_memfd_create, "hookshot-guest", 1u /* MFD_CLOEXEC */ | 2u /* MFD_ALLOW_SEALING */);
            if (fd >= 0 && ftruncate(fd, (off_t)GUEST_SPACE) == 0) {
                fcntl(fd, 1033 /* F_ADD_SEALS */, 0x0002 /* F_SEAL_SHRINK */ | 0x0004 /* F_SEAL_GROW */);
                void *p = mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, fd, 0);
                if (p == (void *)A64_HOST_BASE) {
                    hos_guest_memfd = fd;
                    hos_log("mem: the guest window is a memfd's (%d), shared with the GPU as dma-bufs", fd);
                    return 1;
                }
                if (p != MAP_FAILED) munmap(p, GUEST_SPACE);
            }
            if (fd >= 0) close(fd);
            hos_log("mem: no memfd for the guest window (errno %d): anonymous memory", errno);
        }
    }
    if (mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != (void *)A64_HOST_BASE)
        return 0;
    /* (issue 312) no transparent huge pages in the guest window: the renderer imports its pools as userptr memory, and every
       collapse khugepaged makes in them changes their mappings, which the kernel answers by pinning the pages again at the
       next submission: ~250 ms a submit on RADV while the GPU sat idle. HOS_THP=1: as before */
    if (!env_on("HOS_THP")) madvise((void *)A64_HOST_BASE, GUEST_SPACE, MADV_NOHUGEPAGE);
#ifdef __linux__
    /* (HOS_NO_THP=1, experiment: none outside the window either. With THP "always" 400-450 MB of the host heap's and the binary's bss are huge
       pages, each resident whole when any of its 2 MB is touched) */
    if (env_on("HOS_NO_THP")) prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
#endif
    return 1;
#endif
}

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
/* the guest window's memfd for the Vulkan back end (-1: anonymous memory), and freeing guest pages so that
   they read as zero again on either kind of mapping */
int hos_guest_memfd = -1;
int hos_posix_guest_memfd(void) { return hos_guest_memfd; }
int hos_posix_guest_discard(void *p, size_t n) {
    return madvise(p, n, hos_guest_memfd >= 0 ? MADV_REMOVE : MADV_DONTNEED);
}
#endif

/* The guest window, for the renderer (MkwVkHost.guest_base and guest_size, host/rx_backend.c). */
uint8_t *hos_guest_base(void) { return A64_MEM; }
uint64_t hos_guest_size(void) { return GUEST_SPACE; }

/* Call guest code at `addr` as a fresh call from the top of the main thread's stack, with whatever arguments the
   caller put in x0-x7 (call_guest clears x0 and x1 first; call_guest_args keeps them). */
static void call_guest_args(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    A64Fn f = a64_lookup(addr);
    if (!addr || !f) hos_fatal(c, "%s: no function at %#llx", what, (unsigned long long)addr);
    hos_log("boot: %s (%#llx)", what, (unsigned long long)addr);
    c->x[30] = 0;
    c->x[31] = sp;
    void hos_mem_checkpoint(const char *what);
    hos_mem_checkpoint(what);
    f(c);
}
static void call_guest(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    c->x[0] = c->x[1] = 0;
    call_guest_args(c, addr, sp, what);
}

#ifndef _WIN32
/* (linux) Saves live in $XDG_DATA_HOME/hookshot (~/.local/share/hookshot), so a rebuilt game folder still finds them.
   A user/ folder beside the executable from before is moved there the first time, entry by entry. Anything that
   cannot be moved keeps the old place. --user still wins.
   A symbolic link in it, to saves the player keeps elsewhere (a synced folder, another drive), is made again in the
   new place, to the same folder, and never entered. It was moved as it stood, and one written from where it stood
   ("../../saves") then named nothing; from another drive it was copied as the folder it names and delete_tree emptied
   that folder, which is not Hookshot's: the next start found the link still here, kept the old place, and showed no
   saves. A user/ that is a link itself is the player's choice of place, and is used as it is. */
static int is_dir(const char *p) {
    const DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int is_link(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
}
static const char *move_old, *move_from, *move_new;   /* (the user folder on the move, as realpath names it and as given, and the new place) */
static int moved_to(char *target, const char *dir) {   /* (a target under dir: named where it will be) */
    char there[MAX_PATH];
    const size_t n = dir && dir[0] == SEP ? strlen(dir) : 0;
    if (!n || strncmp(target, dir, n) || target[n] != SEP) return 0;
    snprintf(there, sizeof there, "%s%s", move_new, target + n);
    snprintf(target, MAX_PATH, "%s", there);
    return 1;
}
static int copy_link(const char *from, const char *to) {   /* (to what it names, in full; one that names nothing: as written) */
    char target[MAX_PATH];
    if (!realpath(from, target)) {
        const ssize_t n = readlink(from, target, sizeof target - 1);
        if (n < 0) return 0;
        target[n] = 0;
    }
    /* (to an entry that moves too: where it will be. One whose entry went first names nothing by now, so its text is
       checked too: else it named the old place, and only when the folder listed it before the entry) */
    if (!moved_to(target, move_old)) moved_to(target, move_from);
    return symlink(target, to) == 0;
}
static int has_link(const char *p) {
    if (is_link(p)) return 1;
    if (!is_dir(p)) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", p);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int found = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", p, fd.cFileName);
            found = has_link(a);
        } while (!found && FindNextFileA(h, &fd));
        FindClose(h);
    }
    return found;
}
static int copy_tree(const char *from, const char *to) {
    if (is_link(from)) return copy_link(from, to);
    if (!is_dir(from)) {
        return hos_atomic_copy_file(from, to);   /* (each file whole under its name, or not there) */
    }
    if (!CreateDirectoryA(to, NULL) && !is_dir(to)) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", from);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int ok = 1;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH], b[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", from, fd.cFileName);
            snprintf(b, sizeof b, "%s" SEP_S "%s", to, fd.cFileName);
            ok = copy_tree(a, b);
        } while (ok && FindNextFileA(h, &fd));
        FindClose(h);
    }
    return ok;
}
static void delete_tree(const char *p) {
    if (!is_dir(p) || is_link(p)) {   /* (a link goes; what it names stays) */
        DeleteFileA(p);
        return;
    }
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", p);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", p, fd.cFileName);
            delete_tree(a);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(p);
}
static const char *saves_dir(const char *beside) {
    static char dir[MAX_PATH];
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (is_link(beside)) return beside;
    if (xdg && xdg[0] == '/') snprintf(dir, sizeof dir, "%s", xdg);
    else if (home && home[0] == '/') {
        snprintf(dir, sizeof dir, "%s/.local", home);
        CreateDirectoryA(dir, NULL);
        snprintf(dir, sizeof dir, "%s/.local/share", home);
    } else return beside;
    CreateDirectoryA(dir, NULL);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "/hookshot");
    CreateDirectoryA(dir, NULL);
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES) return beside;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", beside);
    int moved = 0, kept = 0;
    char real[MAX_PATH];
    move_old = realpath(beside, real), move_from = beside, move_new = dir;
    /* (looked at first, then moved: with an entry the new place has already, the old place is kept, and it keeps them all.
       The others used to go all the same, and the game then ran here without them. So does one that cannot go, a copy that
       fails (a full disk): the entries that went before it come back, and a copied one's old place goes only once all are
       there. They used to stay in the new place, and the next start found them there and kept the old place without them) */
    struct { char *name; int copied; } *went = NULL;
    size_t n_went = 0;
    for (int move = 0; move < 2 && !kept; move++) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) return dir;
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..") || (move && kept)) continue;
            char from[MAX_PATH], to[MAX_PATH];
            snprintf(from, sizeof from, "%s" SEP_S "%s", beside, fd.cFileName);
            snprintf(to, sizeof to, "%s" SEP_S "%s", dir, fd.cFileName);
            if (!move) {
                kept += GetFileAttributesA(to) != INVALID_FILE_ATTRIBUTES;
                continue;
            }
            void *more = realloc(went, (n_went + 1) * sizeof *went);
            char *name = more ? strdup(fd.cFileName) : NULL;
            if (more) went = more;
            if (!name) kept++;
            else if (!has_link(from) && MoveFileExA(from, to, 0)) went[n_went].name = name, went[n_went++].copied = 0;
            else if (copy_tree(from, to)) went[n_went].name = name, went[n_went++].copied = 1;
            else delete_tree(to), free(name), kept++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (size_t i = 0; i < n_went; i++) {
        char from[MAX_PATH], to[MAX_PATH];
        snprintf(from, sizeof from, "%s" SEP_S "%s", beside, went[i].name);
        snprintf(to, sizeof to, "%s" SEP_S "%s", dir, went[i].name);
        if (!kept) {
            moved++;
            if (went[i].copied) delete_tree(from);
        } else if (went[i].copied) delete_tree(to);
        else if (!MoveFileExA(to, from, 0)) hos_log("saves: %s could not come back to %s", to, from);
        free(went[i].name);
    }
    free(went);
    if (kept) {
        hos_log("saves: %d of %s's entries could not go to %s: the saves stay in %s", kept, beside, dir, beside);
        return beside;
    }
    RemoveDirectoryA(beside);
    if (moved) {
        char note[MAX_PATH];
        const char *sep = strrchr(beside, SEP);
        snprintf(note, sizeof note, "%.*s" SEP_S "saves-moved.txt", sep ? (int)(sep - beside) : 0, beside);
        char text[MAX_PATH + 160];
        const int n = snprintf(text, sizeof text, "Hookshot's saves are now in\n%s\n\nThey moved there from the user folder that was here.\n", dir);
        if (n > 0 && (size_t)n < sizeof text) hos_atomic_write(note, text, (size_t)n);
        hos_log("saves: moved from %s to %s", beside, dir);
    }
    return dir;
}
#endif

/* (hookshot) What a write of a setting that a kill cut left (host/hos_atomic_file.h), at the start, before the game reads any
   setting: a "<name>.hosnew" beside the setting. language.txt is the game folder's; mouse_sens.txt is the user folder's; the
   settings file is where options_path.c chose it (the user folder's with --user, HOS_OPTIONS_FILE's, else the game folder's):
   the options' one-time copy into the user folder leaves its stand-in there. */
static void recover_writes(void) {
    char path[MAX_PATH];
    const DWORD len = hos_game_path_a(path, MAX_PATH);
    char *slash = len ? strrchr(path, SEP) : NULL;
    if (slash) {
        snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "language.txt");
        hos_atomic_remove_stale(path);
    }
    if (hos_options_file()[0]) hos_atomic_remove_stale(hos_options_file());
    snprintf(path, sizeof path, "%s" SEP_S "mouse_sens.txt", hos_user_dir);
    hos_atomic_remove_stale(path);
}

/* hookshot_env.txt beside the game: NAME=VALUE lines set as environment variables before anything reads them, for the
   switches players are asked to test (RX_VK_NOOPT and the rest). Lines starting with # are notes. On Linux this runs
   before the window, so HOS_HEADLESS and HOS_WINDOW_SIZE are already set when the window is made.
   HOS_ENV_FILE=<path> reads that file instead: a scripted or A/B test run brings its own switches and leaves the
   player's hookshot_env.txt as it is.
   (hookshot) hookshot_env.txt is a file players pass around, so it sets only the game's own switches (RX_, HOS_,
   HOOKSHOT_, EDEN_, NVN_ and SDL_ names), never HOS_ENV_FILE, HOS_CONTROL_PEER_SID or SDL's library override, and no
   value that is a path but RX_VK_DLSS_DIR's: the system's variables (the Vulkan loader's layers, PATH and the like) can
   load code, and the dump switches write files where they name. The file HOS_ENV_FILE names sets anything. */
static int env_line_allowed(const char *name, const char *value) {
    static const char *const prefixes[] = {"RX_", "HOS_", "HL_", "HOOKSHOT_", "EDEN_", "NVN_", "SDL_"};
    int ok = 0;
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++) ok |= !strncmp(name, prefixes[i], strlen(prefixes[i]));
    if (!ok || !strcmp(name, "HOS_ENV_FILE") || !strcmp(name, "SDL_DYNAMIC_API")) return 0;
    /* (hookshot) nor HOS_CONTROL_PEER_SID: it lets one more account into the control bridge's pipe (host/control.c), so a
       shared file would let another user of this PC steer the game and read its memory. The environment still sets it */
    if (!strcmp(name, "HOS_CONTROL_PEER_SID")) return 0;
    /* (hookshot) nor the libraries SDL loads by name (SDL_VULKAN_LIBRARY, SDL_OPENGL_LIBRARY, SDL_VIDEO_GL_DRIVER,
       SDL_VIDEO_EGL_DRIVER...): a bare file name is looked for beside the game and in the current folder on Windows */
    if (!strncmp(name, "SDL_", 4) && (strstr(name, "_LIB") || strstr(name, "GL_DRIVER"))) return 0;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) return 0;
    /* (hookshot) the switches that name a file to write or a folder take no value here, not even a bare name: one
       resolves in the game's folder (HOS_SAMPLE_FILE=hookshot_vk.dll emptied the renderer) */
    const size_t nl = strlen(name);
    int names_file = (nl > 5 && (!strcmp(name + nl - 5, "_FILE") || !strcmp(name + nl - 4, "_DIR"))) ||
                     !strcmp(name, "RX_VK_FRAME_LOG") || !strcmp(name, "HOS_PRESENT_TRACE");
    /* (hookshot) and the test switches whose value is a file or folder under another name (HOS_AUDIO_DUMP=image.bin
       overwrote the game's image), or that press buttons and menu keys on a timer (a shared file erased a save from
       the file select) */
    static const char *const by_name[] = {
        "HOS_AUDIO_DUMP", "HOS_AUDIO_WB_DUMP", "HOS_SHADER_DUMP", "HOS_FS_OVERLAY", "HOS_MODS", "HOS_INPUT_LIVE",
        "HOS_INPUT_SCRIPT", "HOS_SAMPLE_ALL", "HOS_SLOW_FRAMES", "HOS_CHAIN", "HOS_WATCH", "HOS_CRASH_TEST", "HOOKSHOT_BUILDER_HOME", "RX_VK_SHOTS", "RX_VK_SHOT_GO",
        "RX_VK_FRAMELOG", "RX_VK_HANG_DUMP", "RX_VK_DUMP", "RX_VK_DUMP_SPV", "RX_VK_DUMP_MESH_SPV", "RX_VK_DUMP_STAGES",
        "RX_VK_DUMP_FAILED", "RX_VK_IR", "RX_VK_MENU_SCRIPT"};
    for (size_t i = 0; i < sizeof by_name / sizeof *by_name; i++) names_file |= !strcmp(name, by_name[i]);
    /* RX_VK_DLSS_DIR: a folder on this PC, not a share (\\server\x or //server/x) or a device path */
    if (!strcmp(name, "RX_VK_DLSS_DIR"))
        return !((value[0] == '\\' || value[0] == '/') && (value[1] == '\\' || value[1] == '/'));
    if (names_file) return 0;
    const int drive = ((value[0] | 0x20) >= 'a' && (value[0] | 0x20) <= 'z' && value[1] == ':');
    return !strpbrk(value, "/\\") && !drive && value[0] != '~' && strcmp(value, ".") && strcmp(value, "..");
}
/* (hookshot) what the file gave, for the log's second line: a player could not tell whether the file was read
   ("idk if it's doing something or not"). Kept here: the log is opened after the file is read */
static char hookshot_env_note[1024];
static void load_hookshot_env(void) {
    char path[MAX_PATH + 32];
    const char *other = getenv("HOS_ENV_FILE");
    FILE *f = NULL;
    if (other && *other) {
        snprintf(path, sizeof path, "%s", other);
        f = fopen(path, "r");
    } else {
        DWORD n = hos_game_path_a(path, MAX_PATH);
        while (n && path[n - 1] != 92 && path[n - 1] != 47) n--;
        memcpy(path + n, "hookshot_env.txt", sizeof "hookshot_env.txt");
        f = fopen(path, "r");
        /* (Notepad with the extensions hidden saves "hookshot_env.txt" as hookshot_env.txt.txt: taken too) */
        if (!f) memcpy(path + n, "hookshot_env.txt.txt", sizeof "hookshot_env.txt.txt"), f = fopen(path, "r");
    }
    if (!f) {
        snprintf(hookshot_env_note, sizeof hookshot_env_note, "env: no hookshot_env.txt beside the game (none read)");
        return;
    }
    /* The environment the game was started with wins over the file: a switch set for one launch (HOS_FULLSCREEN=0 in a
       shell, a script's RX_VK_PACE=1) beats the same name saved in the file. The file's own later lines still replace its
       earlier ones: the names it set are kept here (for the whole run: a second read sets them again), so they are not taken
       for the environment's */
    static char from_file[256][128];   /* (names of up to 127 characters; a file with more names than this has its later
                                          lines for the names past it taken as the environment's, logged as left out) */
    static int from_file_n;
    const char *base = path + strlen(path);
    while (base > path && base[-1] != 92 && base[-1] != 47) base--;
    int used = snprintf(hookshot_env_note, sizeof hookshot_env_note, "env: %s read:", base), count = 0;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s += 3;   /* (Notepad's BOM) */
        while (*s == ' ' || *s == 9) s++;
        size_t len = strlen(s);
        while (len && (s[len - 1] == 10 || s[len - 1] == 13 || s[len - 1] == ' ' || s[len - 1] == 9)) s[--len] = 0;
        if (!len || *s == '#' || !strchr(s, '=')) continue;
        char *eq = strchr(s, '=');
        *eq = 0;
        /* a note after the value ("HOS_AUDIO=0  # mute"): cut at a '#' that follows a space or a tab, and the spaces
           before it, so the note is not read as part of the value (where 0 once read as off, "0  # mute" would read
           as on) */
        for (char *v = eq + 1; *v; v++)
            if (*v == '#' && v > eq + 1 && (v[-1] == ' ' || v[-1] == 9)) {
                *v = 0;
                while (v > eq + 1 && (v[-1] == ' ' || v[-1] == 9)) *--v = 0;
                break;
            }
        if (!(other && *other) && !env_line_allowed(s, eq + 1)) {
            fprintf(stderr, "env: hookshot_env.txt: %s left out (only the game's switches, and no paths, are taken from it)\n", s);
            continue;
        }
        int ours = 0;
        for (int i = 0; i < from_file_n && !ours; i++) ours = !strcmp(from_file[i], s);
        if (!ours && getenv(s)) {
            fprintf(stderr, "env: %s: %s left out (set in the environment, which goes first)\n",
                    other && *other ? "HOS_ENV_FILE" : "hookshot_env.txt", s);
            continue;
        }
        if (!ours && from_file_n < (int)(sizeof from_file / sizeof *from_file) && strlen(s) < sizeof from_file[0])
            strcpy(from_file[from_file_n++], s);
        if (used > 0 && used < (int)sizeof hookshot_env_note - 1)
            used += snprintf(hookshot_env_note + used, sizeof hookshot_env_note - (size_t)used, " %s", s);
        count++;
#ifdef _WIN32
        *eq = '=';
        _putenv(s);
#else
        setenv(s, eq + 1, 1);
#endif
    }
    fclose(f);
    if (!count) snprintf(hookshot_env_note + used, sizeof hookshot_env_note - (size_t)used, " no NAME=VALUE line");
}

/* Switches this build no longer reads, still set (in the environment or hookshot_env.txt, as older issues told players):
   one log line each, naming what took its place, so a bug report shows the switch did nothing. Only the names of
   another family are left here: a removed RX_ or HOS_ switch is a GONE row of gpu/vk/switches.def, said by the
   renderer's start (switches.h) */
static void removed_switch_notes(void) {
    static const char *const gone[][2] = {
        {"TOTK_MINIMAL_LAYOUT", NULL},
    };
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++)
        if (getenv(gone[i][0])) {
            if (gone[i][1]) hos_log("env: %s is no longer read: use %s", gone[i][0], gone[i][1]);
            else hos_log("env: %s is no longer read: it does nothing", gone[i][0]);
        }
}

#ifdef __linux__
#include "hos_submit_thread.h"
/* (Linux) Mesa's submit thread (hos_submit_thread.h): decided in main() after load_hookshot_env (the switch may come from
   hookshot_env.txt) and before the first thread (SDL's, the log's, the game's): the setenv is not safe once another thread can
   getenv. The variable stays set for the process. The note goes to the log after its first line (game_main), and to the Vulkan
   back end, which says whether the device it picked is RADV (hos_posix_submit_thread_note, vk_main.cpp create_device) */
static char submit_thread_note[192];
const char *hos_posix_submit_thread_note(void) { return submit_thread_note; }

static void submit_thread_at_start(void) {
    const char *mesa = getenv("MESA_VK_ENABLE_SUBMIT_THREAD");
    const char *user = hos_submit_thread_user_value(mesa, getenv(HOS_SUBMIT_THREAD_MARK));
    if (mesa && !user) unsetenv("MESA_VK_ENABLE_SUBMIT_THREAD");   /* (inherited from a Hookshot: decided again here) */
    unsetenv(HOS_SUBMIT_THREAD_MARK);
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const unsigned threads = online > 0 ? (unsigned)online : 1u;
    const HosSubmitThread c =
        hos_submit_thread_decide(hos_drm_has_amdgpu("/sys/class/drm"), user, getenv("RX_VK_RADV_SUBMIT_THREAD"), threads);
    char *n = submit_thread_note;
    const size_t cap = sizeof submit_thread_note;
    switch (c) {
    case HOS_SUBMIT_THREAD_ON:
    case HOS_SUBMIT_THREAD_FORCED:
        setenv("MESA_VK_ENABLE_SUBMIT_THREAD", "1", 1);
        setenv(HOS_SUBMIT_THREAD_MARK, "1", 1);
        /* (the device is not picked yet: beside an AMD card another Mesa GPU's queues (ANV) get it too) */
        if (c == HOS_SUBMIT_THREAD_ON)
            snprintf(n, cap, "on: %u threads (RX_VK_RADV_SUBMIT_THREAD=0: off); it reaches any other Mesa GPU's queues too", threads);
        else snprintf(n, cap, "on: RX_VK_RADV_SUBMIT_THREAD=1 (%u threads); it reaches any other Mesa GPU's queues too", threads);
        break;
    case HOS_SUBMIT_THREAD_FEW_THREADS:
        snprintf(n, cap, "off: %u threads, below %u (RX_VK_RADV_SUBMIT_THREAD=1: on)", threads, HOS_SUBMIT_THREAD_MIN_THREADS);
        break;
    case HOS_SUBMIT_THREAD_SWITCH_OFF: snprintf(n, cap, "off: RX_VK_RADV_SUBMIT_THREAD=0 (Mesa's own choice)"); break;
    case HOS_SUBMIT_THREAD_USER_SET: snprintf(n, cap, "left as the user set it: MESA_VK_ENABLE_SUBMIT_THREAD=%.60s", user); break;
    case HOS_SUBMIT_THREAD_NO_AMDGPU: n[0] = 0; break;   /* (no AMD card: nothing to say) */
    }
}
#endif

int hos_oot_protect_hearts;
/* Trace the request before the save manager queues it. */
int hos_oot_trace_save(Ctx *c) {
    int rx_option(int id, int otherwise);
    const uint64_t caller = c->x[30];
    const uint64_t parent = caller == 0x80bc7764ULL ? recomp_load64(c, c->x[31] + 24) : 0;
    if (env_on("HOS_OOT_TRACE_SAVES")) hos_log("save trace: reason=%u mode=%u caller=%#llx request_site=%#llx", (unsigned)c->x[1], (unsigned)c->x[2],
            (unsigned long long)caller, (unsigned long long)(parent ? parent : caller));
    const unsigned reason = (uint32_t)c->x[1];
    /* A crossing can queue both arrival requests in addition to the transition request. */
    const int transition = (parent == 0x80bc7710ULL && reason == 6) ||
        (parent == 0x80bc7864ULL && reason == 2) ||
        (parent == 0x832a9764ULL && reason == 1);
    if (caller == 0x80bc7764ULL && transition &&
        (uint32_t)c->x[2] == 0 && !rx_option(HOS_OPT_TRANSITION_AUTOSAVE, 1)) {
        if (env_on("HOS_OOT_TRACE_SAVES")) hos_log("save trace: transition autosave suppressed");
        c->x[0] = 0;
        return 1;
    }
    return 0;
}

volatile int hos_oot_live_action;   /* (test runs) the live input file's "!cheat <action>": host/nn_hid.c */
/* (test runs) the live input file's "!pos x y z": Link moved there, as the mark and return cheats move him (actions 2, 3) */
volatile int hos_oot_live_pos_pending;
volatile float hos_oot_live_pos[3];

int hos_oot_hearts_enabled(void) {
    int rx_option(int id, int otherwise);
    const int menu = rx_option(HOS_OPT_CHEAT_HEARTS, -1);
    return menu < 0 ? hos_oot_protect_hearts : menu;
}

int hos_oot_is_player(Ctx *c, uint64_t actor) {
    if (recomp_load64(c, actor) != 0x84b6c460ULL) return 0;
    // Other actors share this vtable. The actor's resource record identifies Link.
    const uint64_t resource = recomp_load64(c, actor + 16);
    return resource && recomp_load32(c, resource + 88) == 0x79616c50 &&
           recomp_load16(c, resource + 92) == 0x7265 &&
           recomp_load8(c, resource + 94) == 0;
}

/* Movement speed (the Debug tab's row): Link's character controller and the row's percent, as oot_player_speed saw them on
   his last update (0: none, or 1x) */
static uint64_t oot_speed_controller;
static int oot_speed_percent = 100;

/* A character controller's forward speed being set (nx2/oot_patches.py patch_cct_speed: s0, in metres a second, or a frame when
   per_second is 0): Link's scaled by the row while it is above 1x and the player steers him (a scene's walk, as the one into a
   map, keeps its pace), the physics step moving him by it with its collisions. Only speeds up to 15 m/s (his run is 4.5): a ledge
   climb sets some 55 for a frame, and scaled it threw him past the ledge. Every other controller as it is. */
void hos_oot_cct_speed(Ctx *c, uint64_t controller, int per_second) {
    if (!controller || controller != __atomic_load_n(&oot_speed_controller, __ATOMIC_RELAXED)) return;
    const int percent = __atomic_load_n(&oot_speed_percent, __ATOMIC_RELAXED);
    int hos_move_stick_held(void);   /* host/nn_hid.c */
    if (percent <= 100 || percent > 400 || !hos_move_stick_held()) return;
    float speed;
    memcpy(&speed, &c->vreg[0][0], sizeof speed);
    if (!(fabsf(speed) * (per_second ? 1.0f : 60.0f) <= 15.0f)) return;   /* (and NaN) */
    speed *= percent / 100.0f;
    memcpy(&c->vreg[0][0], &speed, sizeof speed);
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
/* OneShotAddOrRemovePouchContent (f_828d4a70) for one pouch content by actor name: delta > 0 adds, < 0 removes.
   Returns the event status (top bits of the result word), or -1 when the pouch is not ready. */
static int oot_pouch_change(Ctx *c, const char *name, int delta) {
    const uint64_t pouch_singleton = recomp_load64(c, 0x84c9e0d0ULL);
    const uint64_t state_singleton = recomp_load64(c, 0x84c9e2a8ULL);
    const uint64_t actor_db = recomp_load64(c, 0x84eb6888ULL);
    const uint64_t actor_info = recomp_load64(c, 0x84e8c060ULL);
    A64Fn edit = a64_lookup(0x828d4a70ULL);
    if (!edit || !pouch_singleton || !recomp_load64(c, pouch_singleton) ||
        !state_singleton || !recomp_load64(c, state_singleton) || !actor_db || !actor_info || !delta ||
        strlen(name) >= 0x60) return -1;

    // OneShotAddOrRemovePouchContent reads the event parameters through pointers.
    const Ctx saved = *c;
    const uint64_t event = (c->x[31] - 0xe0) & ~0xfULL;
    memset(A64_PTR(event), 0, 0xe0);
    memcpy(A64_PTR(event + 0x80), name, strlen(name) + 1);
    recomp_store64_sp(c, event + 0x20, event + 0x60);
    recomp_store64_sp(c, event + 0x30, event + 0x70);
    recomp_store64_sp(c, event + 0x38, event + 0x68);
    recomp_store64_sp(c, event + 0x48, event + 0x74);
    recomp_store64_sp(c, event + 0x50, event + 0x74);
    recomp_store64_sp(c, event + 0x60, event + 0x80);
    recomp_store64_sp(c, event + 0x68, 0x83f0a6d8ULL); // Script
    recomp_store32_sp(c, event + 0x70, (uint32_t)delta);
    c->x[31] = event;
    c->x[0] = event;
    edit(c);
    const int result = (int)(recomp_load32(c, event + 0x18) >> 30);
    *c = saved;
    return result;
}

/* QueryGetPouchContentNumByActorName (f_82a3c260): f_805b63e0(pouch manager, &name, 0, 0) counts one content. */
static int oot_pouch_count(Ctx *c, const char *name) {
    const uint64_t manager = recomp_load64(c, 0x84e98e28ULL);
    A64Fn count = a64_lookup(0x805b63e0ULL);
    if (!manager || !count || strlen(name) >= 0x60) return -1;
    const Ctx saved = *c;
    const uint64_t frame = (c->x[31] - 0x80) & ~0xfULL;
    memcpy(A64_PTR(frame + 0x10), name, strlen(name) + 1);
    recomp_store64_sp(c, frame, frame + 0x10);
    c->x[31] = frame;
    c->x[0] = manager, c->x[1] = frame, c->x[2] = 0, c->x[3] = 0;
    count(c);
    const int n = (int)(int32_t)c->x[0];
    *c = saved;
    return n;
}

static void oot_edit_pouch(Ctx *c, int action) {
    static const char *const items[] = {
        "Item_DekuSeed", "Item_DekuNut", "Item_DekuStick", "Item_Bomb", "Item_Arrow_Normal"
    };
    const unsigned item = (unsigned)(action - 200) / 32;
    const int delta = (action - 200) % 32 - 10;
    if (item >= sizeof items / sizeof items[0] || !delta || delta < -10 || delta > 10) return;
    const int result = oot_pouch_change(c, items[item], delta);
    if (result >= 0) hos_log("cheats: pouch %s %+d (event status %d)", items[item], delta, result);
}

/* The Inventory page (gpu/vk/oot_cheat_items.h): counts go to the menu twice a second, edits come back as actions. */
#define OOT_ITEM_NAME(label, name, kind) name,
#define OOT_ITEM_KIND(label, name, kind) kind,
#define OOT_NO_SECTION(name)
static const char *const oot_item_names[] = {OOT_CHEAT_ITEMS(OOT_NO_SECTION, OOT_ITEM_NAME)};
static const unsigned char oot_item_kinds[] = {OOT_CHEAT_ITEMS(OOT_NO_SECTION, OOT_ITEM_KIND)};
#define OOT_ITEM_COUNT (sizeof oot_item_names / sizeof oot_item_names[0])

static int oot_item_count(Ctx *c, const char *name);
static int oot_gamedata_bool(Ctx *c, uint32_t hash, int *value);
static int oot_gamedata_set_bool(Ctx *c, uint32_t hash, int value);
static uint64_t oot_gamedata_int_at(Ctx *c, uint32_t hash);
#define OOT_RUPEES_HASH 0xa77921d7u   /* PlayerStatus.CurrentRupee (Int) */
static int oot_gamedata_string(Ctx *c, uint32_t hash, char *buf, size_t size);

static void oot_inventory_refresh(Ctx *c, int64_t now) {
    void rx_option_set(int id, int value);
    static int64_t next;
    static int probed;
    if (now < next) return;
    next = now + 500000000LL;
    int loaded = 0;   /* (a save's counts read: the first item's is not -1) */
    for (unsigned i = 0; i < OOT_ITEM_COUNT; i++) {
        const int count = oot_item_count(c, oot_item_names[i]);
        if (!i) loaded = count >= 0;
        rx_option_set(OOT_CHEAT_ITEM_BASE + (int)i, count);
    }
    {   /* Link's age for the Debug tab's Switch age row: 0 child, 1 adult, -1 no save loaded (Sequence_IsChildhood) */
        int child = 1;
        rx_option_set(OOT_CHEAT_AGE_ID, loaded && oot_gamedata_bool(c, 0xcea220d3u, &child) ? (child ? 0 : 1) : -1);
    }
    {   /* Link's rupees for the Debug tab's Rupees row, -1 no save loaded */
        const uint64_t at = loaded ? oot_gamedata_int_at(c, OOT_RUPEES_HASH) : 0;
        rx_option_set(OOT_CHEAT_RUPEES_ID, at ? (int)recomp_load32(c, at) : -1);
    }
    if (loaded) {   /* the map Link is in and his age, logged when either changes: where a log's problem happened, the "Where in
                       the game" of the Insert menu's Bug report (gpu/vk/vk_bug_report.cpp reads the last of these lines) */
        static char logged[100];
        char map[80], line[100];
        int child = 1;
        if (oot_gamedata_string(c, 0x1d6189dau, map, sizeof map) && map[0]) {   /* Sequence_CurrentBanc */
            snprintf(line, sizeof line, "%s (%s)", map,
                     oot_gamedata_bool(c, 0xcea220d3u, &child) ? (child ? "child" : "adult") : "age not known");
            if (strcmp(line, logged)) hos_log("map: %s", line), snprintf(logged, sizeof logged, "%s", line);
        }
    }
    if (!probed && oot_pouch_count(c, "Item_DekuSeed") >= 0) {
        probed = 1;   /* (each editor value, plus the alternative pouch spellings) */
        static const char *const probes[] = {OOT_CHEAT_ITEM_PROBES};
        const unsigned total = (unsigned)(OOT_ITEM_COUNT + sizeof probes / sizeof probes[0]);
        char line[512];
        size_t used = 0;
        for (unsigned i = 0; i < total; i++) {   /* (several short lines: the log cuts long ones) */
            const char *name = i < OOT_ITEM_COUNT ? oot_item_names[i] : probes[i - OOT_ITEM_COUNT];
            const int count = i < OOT_ITEM_COUNT ? oot_item_count(c, name) : oot_pouch_count(c, name);
            used += (size_t)snprintf(line + used, sizeof line - used, " %s=%d", name, count);
            if (used > 300 || i + 1 == total) hos_log("cheats: inventory probe:%s", line), used = 0;
        }
    }
}

/* Learned songs use saved IsGet.<actor> Bool flags rather than pouch quantities.
   These are their MurmurHash3 x86-32 hashes with seed 0. */
static uint32_t oot_song_flag(const char *name) {
    static const struct { const char *name; uint32_t hash; } songs[] = {
        {"Item_Melody_ZeldaLullaby", 0x01c20002u},
        {"Item_Melody_EponaSong", 0xb492ac33u},
        {"Item_Melody_SariaSong", 0xd3f8bfccu},
        {"Item_Melody_SunSong", 0x165dd1adu},
        {"Item_Melody_TimeSong", 0x03b3450eu},
        {"Item_Melody_StormSong", 0x2b39dd4fu},
        {"Item_Melody_ForestMinuet", 0xdc0a0b54u},
        {"Item_Melody_FireBolero", 0x49041ab9u},
        {"Item_Melody_WaterSerenade", 0x3fa63986u},
        {"Item_Melody_ShadowNocturne", 0xc2fb95f4u},
        {"Item_Melody_SpiritRequiem", 0x802a36a8u},
        {"Item_Melody_LightPrelude", 0xd6320ba4u},
    };
    for (unsigned i = 0; i < sizeof songs / sizeof songs[0]; i++)
        if (!strcmp(name, songs[i].name)) return songs[i].hash;
    return 0;
}

/* Masks share one slot (the Happy Mask Shop lends one at a time). The game takes "Item_Mask_X" when adding one and
   may keep it as "Armor_Child_Mask_X", so both spellings count and a new mask first returns the one held. */
static int oot_mask_alias(const char *name, char *alias, size_t size) {
    if (!strncmp(name, "Armor_Child_Mask_", 17)) return snprintf(alias, size, "Item_Mask_%s", name + 17), 1;
    return 0;
}

static int oot_item_count(Ctx *c, const char *name) {
    const uint32_t song = oot_song_flag(name);
    if (song) {
        int learned = 0;
        return oot_gamedata_bool(c, song, &learned) ? learned : -1;
    }
    char alias[64];
    const int n = oot_pouch_count(c, name);
    if (!oot_mask_alias(name, alias, sizeof alias)) return n;
    const int m = oot_pouch_count(c, alias);
    return n > m ? n : m;
}

static void oot_inventory_edit(Ctx *c, int action) {
    const unsigned item = (unsigned)(action - OOT_CHEAT_ITEM_ACTION) / 256, op = (unsigned)(action - OOT_CHEAT_ITEM_ACTION) % 256;
    if (item >= OOT_ITEM_COUNT) return;
    const char *name = oot_item_names[item];
    const int have = oot_item_count(c, name);
    const uint32_t song = oot_song_flag(name);
    if (song) {
        if (op != 200 || have < 0) return;   /* songs have no editable quantity */
        if (!oot_gamedata_set_bool(c, song, !have)) {
            hos_log("cheats: song %s: learned flag unavailable", name);
            return;
        }
        hos_log("cheats: song %s %s (had %d, now %d)", name, have ? "relocked" : "unlocked", have, oot_item_count(c, name));
        return;
    }
    char alias[64];
    const int is_mask = oot_mask_alias(name, alias, sizeof alias);
    int delta = 0;
    if (op == 200) delta = have > 0 ? -have : 1;   /* unlock / relock */
    else if (op < 128) delta = (int)op - 64;
    if (!delta || have < 0) return;
    if (is_mask && delta > 0) {   /* return whichever mask is in the slot first */
        for (unsigned i = 0; i < OOT_ITEM_COUNT; i++) {
            char other_alias[64];
            if (i == item || !oot_mask_alias(oot_item_names[i], other_alias, sizeof other_alias)) continue;
            const char *spellings[2] = {oot_item_names[i], other_alias};
            for (unsigned k = 0; k < 2; k++) {
                const int held = oot_pouch_count(c, spellings[k]);
                if (held > 0) hos_log("cheats: inventory returned %s (status %d)", spellings[k], oot_pouch_change(c, spellings[k], -held));
            }
        }
        delta = 1;
    }
    int result = -1;
    if (is_mask && delta < 0) {   /* remove under whichever spelling holds it */
        const char *spellings[2] = {name, alias};
        for (unsigned k = 0; k < 2; k++) {
            const int held = oot_pouch_count(c, spellings[k]);
            if (held > 0) result = oot_pouch_change(c, spellings[k], -held);
        }
    } else {
        result = oot_pouch_change(c, is_mask ? alias : name, delta);   /* (masks are added as Item_Mask_X, as the shop does) */
    }
    hos_log("cheats: inventory %s %+d (had %d, now %d, event status %d)", name, delta, have, oot_item_count(c, name), result);
}

static void oot_set_time(Ctx *c, unsigned hour) {
    // ExecuteWmSetTime passes seconds since midnight to the world manager.
    const uint64_t singleton = recomp_load64(c, 0x84c9e898ULL);
    const uint64_t world = singleton ? recomp_load64(c, singleton) : 0;
    A64Fn set_time = a64_lookup(0x834722d0ULL);
    if (!set_time || !world || !recomp_load64(c, world + 0x510)) {
        hos_log("cheats: world clock unavailable");
        return;
    }
    const Ctx saved = *c;
    c->x[0] = world;
    c->x[1] = hour * 3600;
    set_time(c);
    *c = saved;
    hos_log("cheats: requested %02u:00", hour);
}

/* Cross-map teleport (build e0f3ccfa). Map changes in this game only run through an event: an entrance actor
   requests the Dm_SY_BancChangeGo event with NextBanc / NextStartPos / BootEventName arguments, the event calls
   GameSystemActor's ReserveBancChange, and the sequence's ChangeBancOnEvent loads the map when the event ends.
   This builds the same event request (see work/oot-teleport-research.md). The menu labels in gpu/vk/vk_menu.cpp
   (teleport_names) follow this table's order. */
typedef struct {
    const char *child_banc, *child_start, *child_boot;
    const char *adult_banc, *adult_start, *adult_boot;
} OotDestination;
static const OotDestination oot_destinations[] = {   /* (generated: work/oot-teleport-tools/write_destinations.py) */
    {"KokiriForest_Child", "LostWoodBridge_FrontOfHyruleField", "Dm_SY_BancChangeArrive",
     "KokiriForest_Adult", "LostWoodBridge_FrontOfHyruleField", "Dm_SY_BancChangeArrive"},   /* Kokiri Forest */
    {"HyruleField_Child", "HyruleField_FrontOfLostWoodBridge", "Dm_SY_BancChangeArrive",
     "HyruleField_Adult", "HyruleField_FrontOfLostWoodBridge", "Dm_SY_BancChangeArrive"},   /* Hyrule Field */
    {"KakarikoVillage_Child", "KakarikoVillage_Entrance", "Dm_SY_BancChangeArrive_KakarikoVillage_01",
     "KakarikoVillage_Adult", "KakarikoVillage_Entrance", "Dm_SY_BancChangeArrive_KakarikoVillage_01"},   /* Kakariko Village */
    {"Market_Child", "Market_Entrance", "Dm_SY_BancChangeArrive_Market_02",
     "Market_Adult", "Market_Entrance", "Dm_SY_BancChangeArrive_Market_02"},   /* Market */
    {"HyruleCastle", "HyruleCastle_Entrance", "Dm_SY_BancChangeArrive_HyruleCastle_01",
     "GanonCastle", "GanonCastleEntrance", "Dm_SY_BancChangeArrive_GanonCastle_01"},   /* Hyrule Castle */
    {"LostWood_Child", "LostWood_FrontOfSacredForestMeadow", "Dm_SY_BancChangeArrive_LostWood",
     "LostWood_Adult", "LostWood_FrontOfSacredForestMeadow", "Dm_SY_BancChangeArrive_LostWood"},   /* Lost Woods */
    {"SacredForestMeadow_Child", "OutsideOfForestTemple", "Dm_SY_BancChangeArrive_SacredForestMeadow_01",
     "SacredForestMeadow_Adult", "OutsideOfForestTemple", "Dm_SY_BancChangeArrive_SacredForestMeadow_01"},   /* Sacred Forest Meadow */
    {"HyruleField_Child", "LakeHylia_FromGerudoValley", "Dm_SY_BancChangeArrive_LakeHylia_02",
     "HyruleField_Adult", "LakeHylia_FromGerudoValley", "Dm_SY_BancChangeArrive_LakeHylia_02"},   /* Lake Hylia */
    {"Graveyard_Child", "GraveYard_KakarikoSide", "Dm_SY_BancChangeArrive_Graveyard_01",
     "Graveyard_Adult", "GraveYard_KakarikoSide", "Dm_SY_BancChangeArrive_Graveyard_01"},   /* Graveyard */
    {"DeathMountainTrail_Child", "MountainTrail_KakarikoSide", "Dm_SY_BancChangeArrive_DeathMountainTrail_01",
     "DeathMountainTrail_Adult", "MountainTrail_KakarikoSide", "Dm_SY_BancChangeArrive_DeathMountainTrail_01"},   /* Death Mountain Trail */
    {"DeathMountainCrater_Child", "Crater_GoronCitySide", "DeathMountainCrater_Arrive",
     "DeathMountainCrater_Adult", "Crater_GoronCitySide", "DeathMountainCrater_Arrive"},   /* Death Mountain Crater */
    {"GoronCity_Child", "GoronCity_MountainTrailSide", "Dm_SY_BancChangeArrive_GoronCity_01",
     "GoronCity_Adult", "GoronCity_MountainTrailSide", "Dm_SY_BancChangeArrive_GoronCity_01"},   /* Goron City */
    {"ZoraRiver_Child", "ZoraRiver_Entrance", "Dm_SY_BancChangeArrive",
     "ZoraRiver_Adult", "ZoraRiver_Entrance", "Dm_SY_BancChangeArrive"},   /* Zora's River */
    {"ZoraDomain_Child", "ZoraDomain_FromZoraRiver", "Dm_SY_BancChangeArrive",
     "ZoraDomain_Adult", "ZoraDomain_FromZoraRiver", "Dm_SY_BancChangeArrive"},   /* Zora's Domain */
    {"ZoraFountain_Child", "ZoraFountain_FromZoraDomain", "Dm_SY_BancChangeArrive",
     "ZoraFountain_Adult", "ZoraFountain_FromZoraDomain", "Dm_SY_BancChangeArrive"},   /* Zora's Fountain */
    {"GerudoValley_Child", "GerudoValley_Entrance", "FromHyruleField_ArriveGerudoValley",
     "GerudoValley_Adult", "GerudoValley_Entrance", "FromHyruleField_ArriveGerudoValley"},   /* Gerudo Valley */
    {NULL, NULL, NULL,
     "GerudoFortress_Adult", "GerudoFortress_FromHountedWasteland", "Dm_SY_BancChangeArrive_GerudoFortress_02"},   /* Gerudo Fortress */
    {"HountedWasteland_Child", "HountedWasteland_FromGerudoFortress", "FromGerudoFortress_ArriveWateland",
     "HountedWasteland_Adult", "HountedWasteland_FromGerudoFortress", "FromGerudoFortress_ArriveWateland"},   /* Haunted Wasteland */
    {"DesertColossus_Child", "DesertColossus_FromHountedWasteland", "Dm_SY_BancChangeArrive_DesertColossus_01",
     "DesertColossus_Adult", "DesertColossus_FromHountedWasteland", "Dm_SY_BancChangeArrive_DesertColossus_01"},   /* Desert Colossus */
    {"InsideTheDekuTree", "Entrance", "Dm_SY_BancChangeArrive_InsideTheDekuTree_01",
     "InsideTheDekuTree", "Entrance", "Dm_SY_BancChangeArrive_InsideTheDekuTree_01"},   /* Inside the Deku Tree */
    {"DodongoCavern", "DodongoCavern_MountainTrailSide", "Dm_SY_BancChangeArrive",
     "DodongoCavern", "DodongoCavern_MountainTrailSide", "Dm_SY_BancChangeArrive"},   /* Dodongo's Cavern */
    {"InsideJabuJabuBelly", "InsideJabuJabuBelly_FromZoraFountain", "Dm_SY_BancChangeArrive",
     "InsideJabuJabuBelly", "InsideJabuJabuBelly_FromZoraFountain", "Dm_SY_BancChangeArrive"},   /* Jabu-Jabu's Belly */
    {"ForestTemple", "ForestTemple", "Dm_SY_BancChangeArrive",
     "ForestTemple", "ForestTemple", "Dm_SY_BancChangeArrive"},   /* Forest Temple */
    {"FireTemple", "FireTemple", "Dm_SY_BancChangeArrive",
     "FireTemple", "FireTemple", "Dm_SY_BancChangeArrive"},   /* Fire Temple */
    {"WaterTemple", "WaterTemple_FromLakeHylia", "SageOfWater_Arrival_WaterTemple",
     "WaterTemple", "WaterTemple_FromLakeHylia", "SageOfWater_Arrival_WaterTemple"},   /* Water Temple */
    {"ShadowTemple", "Entrance", "ShadowTemple_Arrive",
     "ShadowTemple", "Entrance", "ShadowTemple_Arrive"},   /* Shadow Temple */
    {"SpiritTemple", "SpiritTemple_FromRightHand", "Dm_SY_BancChangeArrive",
     "SpiritTemple", "SpiritTemple_FromRightHand", "Dm_SY_BancChangeArrive"},   /* Spirit Temple */
    {"BottomOfTheWell", "Well_KakarikoSide", "Dm_SY_BancChangeArrive",
     "BottomOfTheWell", "Well_KakarikoSide", "Dm_SY_BancChangeArrive"},   /* Bottom of the Well */
    {"IceCavern", "IceCavern_FromZoraFountain", "SageOfWater_Arrival_IceCavern",
     "IceCavern", "IceCavern_FromZoraFountain", "SageOfWater_Arrival_IceCavern"},   /* Ice Cavern */
    {"GerudoTrainingGround", "GerudoTrainingGround_FromGerudoFortress", "FromGerudoFortress_ArriveTrainingGround",
     "GerudoTrainingGround", "GerudoTrainingGround_FromGerudoFortress", "FromGerudoFortress_ArriveTrainingGround"},   /* Gerudo Training Ground */
    {"InsideGanonCastle", "Entrance", "Dm_SY_BancChangeArrive_InsideGanonCastle_01",
     "InsideGanonCastle", "Entrance", "Dm_SY_BancChangeArrive_InsideGanonCastle_01"},   /* Ganon's Castle */
};
#define OOT_AGE_ACTION 999   /* (the Cheats page's Age row) */
#define OOT_TELEPORT_ACTION 1000   /* (pouch edits use 200 to 348) */
#define OOT_GAMEDATA_SLOT 0x84c9e180ULL   /* GameDataMgr, as ReserveBancChange's readers load it */
#define OOT_EVENTMGR_SLOT 0x84c9e090ULL   /* EventMgr, as SeqOneShotRequestEvent loads it */
#define OOT_EVENT_ARG_SIZE 0x1b20ULL      /* EventRequestArg: SeqOneShotRequestEvent reserves this much stack */

static uint64_t oot_singleton(Ctx *c, uint64_t slot) {
    const uint64_t holder = recomp_load64(c, slot);
    return holder ? recomp_load64(c, holder) : 0;
}

/* GameDataMgr getters by MurMur3 name hash: f_8022d9c0 (bool) and f_80cd0ea0 (String64). 1 when found. */
static int oot_gamedata_bool(Ctx *c, uint32_t hash, int *value) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    A64Fn get = a64_lookup(0x8022d9c0ULL);
    if (!mgr || !get) return 0;
    const Ctx saved = *c;
    const uint64_t out = (c->x[31] - 0x40) & ~0xfULL;
    recomp_store64_sp(c, out, 0);
    c->x[31] = out;
    c->x[0] = mgr, c->x[1] = out, c->x[2] = hash;
    get(c);
    const int found = (int)(c->x[0] & 1);
    *value = recomp_load8(c, out) & 1;
    *c = saved;
    return found;
}

static int oot_gamedata_string(Ctx *c, uint32_t hash, char *buf, size_t size) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    A64Fn get = a64_lookup(0x80cd0ea0ULL);
    buf[0] = 0;
    if (!mgr || !get) return 0;
    const Ctx saved = *c;
    const uint64_t out = (c->x[31] - 0x40) & ~0xfULL;
    recomp_store64_sp(c, out, 0);
    c->x[31] = out;
    c->x[0] = mgr, c->x[1] = out, c->x[2] = hash;
    get(c);
    const int found = (int)(c->x[0] & 1);
    const uint64_t text = recomp_load64(c, out);
    *c = saved;
    if (!found || !text) return 0;
    for (size_t i = 0; i + 1 < size; i++) {
        buf[i] = (char)recomp_load8(c, text + i);
        buf[i + 1] = 0;
        if (!buf[i]) break;
    }
    return 1;
}

/* One argument of an EventRequestArg: the array of 200-byte entries at arg+8, capacity arg+0, count arg+16.
   Entry: +0 type (1 string pointer, 4 bool), +8 name buffer, +16 its capacity, +152 the value. As
   QueryBancChangeEventRequestArg (f_829df380) fills them. A string value is a pointer the request does not copy. */
static int oot_event_arg(Ctx *c, uint64_t arg, const char *name, uint32_t type, uint64_t value) {
    const uint32_t capacity = recomp_load32(c, arg), count = recomp_load32(c, arg + 16);
    if (count >= capacity) return 0;
    const uint64_t entry = recomp_load64(c, arg + 8) + (uint64_t)count * 200;
    const uint64_t name_buf = recomp_load64(c, entry + 8);
    const uint32_t name_cap = recomp_load32(c, entry + 16);
    const size_t length = strlen(name);
    void *to = name_buf && length + 1 <= name_cap ? hos_guest_range(name_buf, length + 1) : NULL;   /* (hookshot) */
    if (!to) return 0;
    memcpy(to, name, length + 1);
    if (type == 4) recomp_store8(c, entry + 152, value & 1);
    else recomp_store64(c, entry + 152, value);
    recomp_store32(c, entry, type);
    recomp_store32(c, arg + 16, count + 1);
    return 1;
}

/* (the Main sequence's "Event" test: an event is playing) */
static int oot_event_playing(Ctx *c) {
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    return events && recomp_load64(c, events + 104);
}

static struct {
    int64_t requested_at, check_at;
    unsigned destination;
    const char *why, *banc;   /* (the last call's: why it was not sent, the map it was sent to; the control bridge's reply) */
    uint64_t result;          /* (and the event manager's answer to the request: 0 seen when the map did not change) */
    int resent;               /* (the follow-up sent this request again: not a third time) */
    const char *pending;      /* (the map of the last request sent, which the follow-up checks: a later call that is
                                 refused clears banc, the bridge's reply, and must not cancel this one's retry) */
} teleport;

static struct { const char *banc, *start, *boot; int carrier; } place_target;   /* (set: oot_teleport goes there instead;
   carrier: by the empty DefaultParentEvent and the reserved next map, for a point no entrance leads to) */
static int oot_teleport(Ctx *c, uint64_t actor, unsigned index) {
    teleport.why = "no such destination", teleport.banc = NULL;
    if (index >= sizeof oot_destinations / sizeof oot_destinations[0]) return 0;
    const int64_t now = hos_now_ns();
    if (teleport.requested_at && now - teleport.requested_at < 8000000000LL) {
        hos_log("cheats: teleport ignored, a request is still in progress");
        teleport.why = "another teleport is still in progress (one every 8 s)";
        return 0;
    }
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    A64Fn make_arg = a64_lookup(0x80d99f10ULL), request = a64_lookup(0x80d9a820ULL);
    A64Fn set_link = a64_lookup(0x802dc440ULL), release_link = a64_lookup(0x8022b6f0ULL);
    if (!events || !make_arg || !request || !set_link || !release_link) {
        hos_log("cheats: teleport unavailable (event manager %#llx)", (unsigned long long)events);
        teleport.why = "the game's event manager is not there yet";
        return 0;
    }
    if (recomp_load64(c, events + 104)) {   /* (the Main sequence's "Event" test: an event is playing) */
        hos_log("cheats: teleport waits until the current event ends");
        teleport.why = "an event is playing (a cutscene, a map change's)";
        return 0;
    }
    int loading = 0, child = 1;
    if (oot_gamedata_bool(c, 0xef2b60c2u, &loading) && loading) {   /* Sequence_IsLoadingBanc */
        hos_log("cheats: teleport ignored while a map loads");
        teleport.why = "a map is loading";
        return 0;
    }
    if (!oot_gamedata_bool(c, 0xcea220d3u, &child)) hos_log("cheats: Sequence_IsChildhood not found, using child maps");
    const OotDestination *d = &oot_destinations[index];
    const char *banc = child ? d->child_banc : d->adult_banc;
    const char *start = child ? d->child_start : d->adult_start;
    const char *boot = child ? d->child_boot : d->adult_boot;
    if (place_target.banc) banc = place_target.banc, start = place_target.start, boot = place_target.boot;
    if (!banc) {
        hos_log("cheats: teleport %u has no %s map", index, child ? "child" : "adult");
        teleport.why = child ? "this destination has no map for the child" : "this destination has no map for the adult";
        return 0;
    }

    /* The event reads its string arguments after this request returns, so they live in memory that stays. */
    static uint64_t strings;
    if (!strings) strings = hos_sys_alloc(512, 16);
    if (!strings) return teleport.why = "out of memory", 0;
    memset(A64_PTR(strings), 0, 512);
    memcpy(A64_PTR(strings), banc, strlen(banc) + 1);
    memcpy(A64_PTR(strings + 128), start, strlen(start) + 1);
    memcpy(A64_PTR(strings + 256), boot, strlen(boot) + 1);

    const char *event_env = getenv("HOS_OOT_TELEPORT_EVENT");
    const int carrier = place_target.banc && place_target.carrier;
    const char *event = carrier ? "DefaultParentEvent" : event_env && *event_env ? event_env : "Dm_SY_BancChangeGo";
    const char *starter_env = getenv("HOS_OOT_TELEPORT_STARTER");
    const int with_starter = !carrier && !(starter_env && !strcmp(starter_env, "0"));
    if (carrier) {   /* (the reserved strings are written once the request is taken: room for them in the game data's queue) */
        const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
        const int32_t cap = mgr ? (int32_t)recomp_load32(c, mgr + 1584) : 0;
        if (!mgr || cap <= 0 || (int32_t)(recomp_load32(c, mgr + 1600) & 0xFFFFF) + 2 > cap) {
            hos_log("cheats: teleport waits: the game data's text queue is full");
            return 0;
        }
    }

    const Ctx saved = *c;
    const uint64_t arg = (c->x[31] - OOT_EVENT_ARG_SIZE - 0x100) & ~0xfULL;
    c->x[31] = arg;
    c->x[0] = arg;
    make_arg(c);
    int ok = 1;
    {   /* the event's name: arg+6800 points at its buffer, arg+6808 the capacity */
        const uint64_t buf = recomp_load64(c, arg + 6800);
        const uint32_t cap = recomp_load32(c, arg + 6808);
        void *to = buf && strlen(event) + 1 <= cap ? hos_guest_range(buf, strlen(event) + 1) : NULL;   /* (hookshot) */
        if (!to) ok = 0;
        else memcpy(to, event, strlen(event) + 1);
    }
    ok = ok && (carrier || oot_event_arg(c, arg, "NextBanc", 1, strings));
    ok = ok && (carrier || oot_event_arg(c, arg, "NextStartPos", 1, strings + 128));
    ok = ok && (carrier || oot_event_arg(c, arg, "BootEventName", 1, strings + 256));
    ok = ok && (carrier || oot_event_arg(c, arg, "IsCheckAir", 4, 0));
    if (ok && with_starter) {   /* the starter actor (arg+0x1950), as OneShotEventMemberRequestEventByEventName sets it */
        c->x[31] = arg;
        c->x[0] = arg + 0x1950, c->x[1] = actor, c->x[2] = 0;
        set_link(c);
    }
    uint64_t result = 0;
    if (ok) {
        c->x[31] = arg;
        c->x[0] = events, c->x[1] = arg;
        request(c);
        result = c->x[0];
    }
    /* SeqOneShotRequestEvent's cleanup of the arg's two actor links */
    for (unsigned i = 0; i < 2; i++) {
        const uint64_t link = arg + (i ? 0x1950 : 0x1968);
        recomp_store64(c, link, 0x84994b20ULL);
        c->x[31] = arg;
        c->x[0] = link;
        release_link(c);
    }
    *c = saved;
    /* (issues 2217, 2588) A map-hiding area can leave this saved flag set when a debug teleport skips its exit.
       Only clear it once the event manager takes the request; the destination may hide its own minimap.
       Use the game's Bool setter (mgr, value, hash): it queues the change for the live value AND the save's copy.
       Writing only the live byte restores the HUD until the next load, but saves keep the old hidden value. */
    int hidden = 0;
    if (ok && result && oot_gamedata_bool(c, 0x9a4dd779u, &hidden) && hidden) {
        A64Fn set_bool = a64_lookup(0x806a2b20ULL);
        const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
        if (set_bool && mgr) {
            c->x[0] = mgr, c->x[1] = 0, c->x[2] = 0x9a4dd779u;   /* MapIconDeactivateByAreaActor */
            set_bool(c);
            *c = saved;
            hos_log("cheats: teleport: the area left had hidden the minimap (MapIconDeactivateByAreaActor): restore queued");
        } else {   /* (another game build: say so, a report's log then shows why the minimap stayed away) */
            hos_log("cheats: teleport: the area left had hidden the minimap (MapIconDeactivateByAreaActor): %s not found, left hidden",
                    set_bool ? "the game data manager" : "the game's Bool setter");
        }
    }
    if (carrier && ok && (result & 1)) {   /* (Sequence_ReservedNextBanc and _StartPosName: the game's String64 setter,
                                              (mgr, const char **value, hash), queued; the texts and their pointers stay) */
        A64Fn set_string = a64_lookup(0x80d44e50ULL);
        const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
        if (set_string && mgr) {
            recomp_store64(c, strings + 384, strings), recomp_store64(c, strings + 392, strings + 128);
            const uint32_t hashes[2] = {0xee27bf71u, 0x0b570ab2u};
            for (unsigned i = 0; i < 2; i++) {
                c->x[31] = (saved.x[31] - 0x200) & ~0xfULL;
                c->x[0] = mgr, c->x[1] = strings + 384 + 8 * i, c->x[2] = hashes[i], c->x[30] = 0;
                set_string(c);
                *c = saved;
            }
        } else {
            hos_log("cheats: teleport: the game's String64 setter is not in this build: the warp stays where it is");
        }
    }
    teleport.requested_at = now;
    teleport.check_at = now + 1500000000LL;
    teleport.resent = 0;   /* (a new request: the follow-up may send it once more) */
    teleport.destination = index;
    teleport.pending = ok ? banc : NULL;
    hos_log("cheats: teleport %s to %s at %s (boot %s, event %s, starter %d): request %s, result %#llx",
            child ? "child" : "adult", banc, start, boot, event, with_starter, ok ? "sent" : "not built",
            (unsigned long long)result);
    teleport.result = result;
    if (ok) teleport.banc = banc;
    else teleport.why = "the game's event request could not be built";
    return ok;   /* (sent; the request's own result is only logged) */
}

/* Writes a GameData bool directly: GameDataMgr+32 is the (hash, index) table (+44 its size), the bools are 24-byte
   entries at GameDataMgr+24 (+16 their count) with the value at +22, as f_8022d9c0 reads them. 1 when found. */
static int oot_gamedata_set_bool(Ctx *c, uint32_t hash, int value) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    if (!mgr) return 0;
    const uint64_t table = recomp_load64(c, mgr + 32);
    const uint32_t size = recomp_load32(c, mgr + 44);
    if (!table || !size) return 0;
    for (uint32_t probe = 0, slot = hash % size; probe < size; probe++, slot = (slot + 1) % size) {
        const uint32_t key = recomp_load32(c, table + slot * 8ULL);
        if (!key) return 0;
        if (key != hash) continue;
        const uint32_t index = recomp_load32(c, table + slot * 8ULL + 4), count = recomp_load32(c, mgr + 16);
        if (index >= count) return 0;
        recomp_store8(c, recomp_load64(c, mgr + 24) + index * 24ULL + 22, value ? 1 : 0);
        return 1;
    }
    return 0;
}

/* A GameData int's value, found as oot_gamedata_set_bool finds a bool: the ints are the container at GameDataMgr+0xc8 (its
   entry count at +0xd0, 40-byte entries at +0xd8 with the value at +28, the (hash, index) table at +0xe0, +0xec its size), as
   host/oot_state_tap.c reads them. The value's guest address, 0 when the save has none. */
static uint64_t oot_gamedata_int_at(Ctx *c, uint32_t hash) {
    const uint64_t mgr = oot_singleton(c, OOT_GAMEDATA_SLOT);
    if (!mgr) return 0;
    const uint64_t table = recomp_load64(c, mgr + 0xe0), entries = recomp_load64(c, mgr + 0xd8);
    const uint32_t size = recomp_load32(c, mgr + 0xec), count = recomp_load32(c, mgr + 0xd0);
    if (!table || !entries || !size || size > (1u << 22)) return 0;
    for (uint32_t probe = 0, slot = hash % size; probe < size; probe++, slot = (slot + 1) % size) {
        const uint32_t key = recomp_load32(c, table + slot * 8ULL);
        if (!key) return 0;
        if (key != hash) continue;
        const uint32_t index = recomp_load32(c, table + slot * 8ULL + 4);
        return index < count ? entries + index * 40ULL + 28 : 0;
    }
    return 0;
}

/* What Link's wallet holds: each wallet's MaxNum in romfs Pack/Actor/Pouch_Wallet_*.pack
   (GameParameter/ExpansionMaxNumActor/Item_Wallet_*.game__actor__ExpansionMaxNumActor.bgyml): the Giant's 1000, the
   Adult's 500, the child's 200 */
static int oot_wallet_capacity(Ctx *c) {
    if (oot_item_count(c, "Item_Wallet_Large") > 0) return 1000;
    if (oot_item_count(c, "Item_Wallet_Medium") > 0) return 500;
    return 200;
}

/* The Debug tab's Rupees row: adds (or takes) delta rupees, kept from 0 to what the wallet holds */
static void oot_add_rupees(Ctx *c, int delta) {
    const uint64_t at = oot_gamedata_int_at(c, OOT_RUPEES_HASH);
    if (!at) {
        hos_log("cheats: rupees: no PlayerStatus.CurrentRupee (no save loaded?)");
        return;
    }
    const int have = (int)recomp_load32(c, at), cap = oot_wallet_capacity(c);
    int now = have + delta;
    if (now > cap) now = cap;
    if (now < 0) now = 0;
    recomp_store32(c, at, (uint32_t)now);
    hos_log("cheats: rupees %d -> %d (%+d asked, wallet %d)", have, now, delta, cap);
}

/* Age toggle: flips Sequence_IsChildhood (what the Temple of Time event sets) and reloads the current map, or the
   Market when this map is not in oot_destinations, through the teleport so the other age's map and Link load. 1: the map
   change was sent (teleport.banc its map); 0: not, teleport.why says why (the control bridge's reply) */
static int oot_toggle_age(Ctx *c, uint64_t actor) {
    int child = 1;
    if (!oot_gamedata_bool(c, 0xcea220d3u, &child)) {
        hos_log("cheats: age toggle: Sequence_IsChildhood not found");
        teleport.why = "Link's age is not in the game's data (Sequence_IsChildhood not found)", teleport.banc = NULL;
        return 0;
    }
    char current[80];
    oot_gamedata_string(c, 0x1d6189dau, current, sizeof current);   /* Sequence_CurrentBanc */
    unsigned target = 3;   /* Market (the Temple of Time is in it) */
    for (unsigned i = 0; i < sizeof oot_destinations / sizeof oot_destinations[0]; i++) {
        const OotDestination *d = &oot_destinations[i];
        const char *other = child ? d->adult_banc : d->child_banc;
        if (other && ((d->child_banc && !strcmp(d->child_banc, current)) || (d->adult_banc && !strcmp(d->adult_banc, current)))) {
            target = i;
            break;
        }
    }
    if (!oot_gamedata_set_bool(c, 0xcea220d3u, !child)) {
        hos_log("cheats: age toggle: could not write Sequence_IsChildhood");
        teleport.why = "Link's age could not be written (Sequence_IsChildhood)", teleport.banc = NULL;
        return 0;
    }
    hos_log("cheats: age toggle: %s -> %s, reloading via destination %u (current map \"%s\")",
            child ? "child" : "adult", child ? "adult" : "child", target, current);
    if (!oot_teleport(c, actor, target)) {
        oot_gamedata_set_bool(c, 0xcea220d3u, child);
        hos_log("cheats: age toggle undone, the map change was not requested");
        return 0;
    }
    return 1;
}

/* The Teleport places' data from the player's dump (teleport_places.bin, nx2/teleport_places.py), read once: by main before
   the game's thread starts, so the game's thread only finds it read */
static const OotTpPlaceData *oot_places_data(void) {
    static OotTpPlaceData data[OOT_TP_PLACES];
    static int read;
    if (!read) {
        read = 1;
        char path[MAX_PATH + 32];
        const DWORD n = hos_game_path_a(path, MAX_PATH);
        char *slash = n ? strrchr(path, SEP) : NULL;
        if (slash) snprintf(slash + 1, (size_t)(path + sizeof path - slash - 1), "teleport_places.bin");
        const int found = slash ? oot_tp_places_read(path, data) : 0;
        hos_log("cheats: Teleport places: %d of %d from teleport_places.bin%s", found, OOT_TP_PLACES,
                found ? "" : " (none: the places arrive with the plain event, no screenshots taken)");
    }
    return data;
}

/* A Teleport place (gpu/vk/oot_tp_places.h) in the age asked for: Sequence_IsChildhood set first when it differs (as the age
   toggle does), then the map change to the place's arrival point with its arrival event (a destination's own where it is that
   very point, else the dump's; another point's event left the screen black) */
static int oot_travel_place(Ctx *c, uint64_t actor, unsigned index, int adult) {
    if (index >= (unsigned)OOT_TP_PLACES) return 0;
    const OotTpPlace *p = &oot_tp_places[index];
    const char *boot = oot_places_data()[index].event;   /* ("": no ordinary arrival: the carrier warp) */
    for (unsigned i = 0; i < sizeof oot_destinations / sizeof oot_destinations[0]; i++) {
        const OotDestination *d = &oot_destinations[i];
        if (d->child_banc && !strcmp(d->child_banc, p->banc) && !strcmp(d->child_start, p->spawn)) boot = d->child_boot;
        else if (d->adult_banc && !strcmp(d->adult_banc, p->banc) && !strcmp(d->adult_start, p->spawn)) boot = d->adult_boot;
    }
    int child = 1;
    const int known = oot_gamedata_bool(c, 0xcea220d3u, &child);
    const int switch_age = known && child == adult;
    if (switch_age && !oot_gamedata_set_bool(c, 0xcea220d3u, !adult)) {
        hos_log("cheats: place %s: could not write Sequence_IsChildhood", p->label);
        return 0;
    }
    hos_log("cheats: place '%s' (%s), %s%s: map %s at %s, arriving with %s", p->label, p->key, adult ? "adult" : "child",
            switch_age ? " (age switched)" : "", p->banc, p->spawn, boot);
    place_target.banc = p->banc, place_target.start = p->spawn, place_target.boot = boot;
    place_target.carrier = !boot[0];   /* (a warp's or a scene's point: arrived at by the carrier warp) */
    if (place_target.carrier) boot = "", place_target.boot = "DefaultParentEvent";
    const int sent = oot_teleport(c, actor, 0);
    place_target.banc = NULL;
    if (!sent && switch_age) oot_gamedata_set_bool(c, 0xcea220d3u, child);
    return sent;
}

static void oot_teleport_followup(Ctx *c, uint64_t actor) {
    if (!teleport.check_at || hos_now_ns() < teleport.check_at) return;
    teleport.check_at = 0;
    char next[80] = "", current[80] = "";
    oot_gamedata_string(c, 0xee27bf71u, next, sizeof next);     /* Sequence_ReservedNextBanc */
    oot_gamedata_string(c, 0x1d6189dau, current, sizeof current);   /* Sequence_CurrentBanc */
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    const int playing = events && recomp_load64(c, events + 104) ? 1 : 0;
    int loading = 0;
    oot_gamedata_bool(c, 0xef2b60c2u, &loading);   /* Sequence_IsLoadingBanc */
    hos_log("cheats: teleport check: reserved \"%s\", current \"%s\", event playing %d", next, current, playing);
    /* (dropped by the game, as a request a few frames after a save has loaded is: sent once more, the 8 s guard aside, so
       the control bridge's wait for the map sees it arrive. oot_teleport_check.h) */
    if (oot_teleport_dropped(next, current, teleport.pending, playing, loading, teleport.result, teleport.resent)) {
        hos_log("cheats: teleport to %s dropped by the game (answered 0, nothing reserved, no event): sending it again",
                teleport.pending);
        teleport.requested_at = 0;
        const int sent = oot_teleport(c, actor, teleport.destination);
        teleport.resent = 1;   /* (oot_teleport set it for a new request: this one is the same) */
        if (!sent) hos_log("cheats: teleport to %s: not sent again: %s", teleport.pending, teleport.why);
    }
}

/* (hookshot) the control bridge (host/control.c): the map the game is in (Sequence_CurrentBanc), read on the game's thread
   with the player's update every 250 ms and kept for the bridge's thread; the last one known (it stays through loads and
   menus, where Link is not updated). And the debug teleport by destination, as the Cheats page asks for it: taken at the
   next update of the player, in play, and what came of it (sent, or refused and why) kept for the bridge's reply */
static SRWLOCK oot_map_lock = SRWLOCK_INIT;
static char oot_map[80];
static int oot_flags = -1;   /* (1 an event playing, 2 a map loading, 4 the child; -1 not read yet) */
/* (with the map, for the Discord status: Link's life and its most in quarter hearts, his rupees, his Gold Skulltula
   tokens, his pieces of heart; -1 not known) */
static int oot_stats[5] = {-1, -1, -1, -1, -1};
int hos_oot_gamedata_int(uint32_t hash, int64_t *v);   /* (host/oot_state_tap.c) */
static void oot_map_refresh(Ctx *c, int64_t now) {
    static int64_t next;
    if (now < next) return;
    next = now + 250000000LL;
    char map[80];
    if (!oot_gamedata_string(c, 0x1d6189dau, map, sizeof map) || !map[0]) return;   /* Sequence_CurrentBanc */
    int loading = 0, child = 1;
    oot_gamedata_bool(c, 0xef2b60c2u, &loading);   /* Sequence_IsLoadingBanc */
    oot_gamedata_bool(c, 0xcea220d3u, &child);     /* Sequence_IsChildhood */
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    const int flags = (events && recomp_load64(c, events + 104) ? 1 : 0) | (loading ? 2 : 0) | (child ? 4 : 0);
    int stats[5] = {-1, -1, -1, -1, -1};
    static const uint32_t hashes[3] = {0x31ab5580u, 0xfbe01da1u, 0xa77921d7u};   /* PlayerStatus.Life, .MaxLife, .CurrentRupee */
    for (int i = 0; i < 3; i++) {
        int64_t v;
        if (hos_oot_gamedata_int(hashes[i], &v) && v >= 0 && v < 100000) stats[i] = (int)v;
    }
    /* (the Gold Skulltula tokens, as the Cheats page counts them, -1 none: a call into the game, so every 2 s, not 250 ms; the
       Discord status changes at most every 15 s) */
    static int tokens = -1, pieces = -1;
    static unsigned refreshes;
    if (refreshes++ % 8 == 0) {
        tokens = oot_pouch_count(c, "Item_Token_Gold");
        /* (the pieces of heart he found: from those he holds, 0-3, Pouch_Heart_Piece's pouch content by its actor name,
           his most life and the boss containers he took; -1 until host/oot_heart_containers.c has their ids) */
        pieces = heart_pieces_total(stats[1], hos_oot_heart_containers_taken(), oot_pouch_count(c, "Obj_Heart_Piece"));
    }
    stats[3] = tokens, stats[4] = pieces;
    AcquireSRWLockExclusive(&oot_map_lock);
    memcpy(oot_map, map, sizeof oot_map);
    oot_flags = flags;
    memcpy(oot_stats, stats, sizeof oot_stats);
    ReleaseSRWLockExclusive(&oot_map_lock);
}
/* (with the map, host/discord_rpc.c) Link's life and its most in quarter hearts, his rupees, Gold Skulltula tokens and pieces
   of heart, each -1 when not known; 0 before any */
int hos_oot_stats(int *life, int *max_life, int *rupees, int *tokens, int *pieces) {
    AcquireSRWLockShared(&oot_map_lock);
    const int have = oot_flags >= 0;
    *life = oot_stats[0], *max_life = oot_stats[1], *rupees = oot_stats[2], *tokens = oot_stats[3], *pieces = oot_stats[4];
    ReleaseSRWLockShared(&oot_map_lock);
    return have;
}
/* (with the map) whether an event (a cutscene, a map change's) is playing, a map is loading, Link is the child: 0 before any */
int hos_oot_state(int *event, int *loading, int *child) {
    AcquireSRWLockShared(&oot_map_lock);
    const int f = oot_flags;
    ReleaseSRWLockShared(&oot_map_lock);
    if (f < 0) return 0;
    *event = f & 1, *loading = (f >> 1) & 1, *child = (f >> 2) & 1;
    return 1;
}
int hos_oot_current_map(char *out, size_t cap) {
    AcquireSRWLockShared(&oot_map_lock);
    const int have = oot_map[0] != 0;
    if (have) snprintf(out, cap, "%s", oot_map);
    ReleaseSRWLockShared(&oot_map_lock);
    return have;
}
int hos_oot_destination(int index, const char **child, const char **adult) {
    if (index < 0 || index >= (int)(sizeof oot_destinations / sizeof oot_destinations[0])) return 0;
    *child = oot_destinations[index].child_banc, *adult = oot_destinations[index].adult_banc;
    return 1;
}
/* The bridge's teleport: asked on its thread, taken at the player's next update (oot_bridge_teleport_take), and what came
   of it kept for the bridge, by ticket. A later ask replaces one not taken yet. (oot_map_lock) */
#define OOT_BRIDGE_AGE 0x10000   /* (oot_bridge_tp.asked: the age switch to the child, | 1 to the adult; not a destination) */
static struct {
    int asked;    /* the destination + 1 waiting to be taken, OOT_BRIDGE_AGE | adult the age switch; 0 none */
    int ticket;   /* the last ask's */
    int taking;   /* the ticket taken by the player's update and not done yet (it is not replaced meanwhile) */
    int done_ticket, result, accepted;   /* the last one taken: 1 sent, -1 refused, 2 (the age switch) Link was that age
                                            already; accepted: the event manager's answer */
    char why[96], map[80];
} oot_bridge_tp;
int hos_oot_teleport_ask(int index) {
    if (index < 0 || index >= (int)(sizeof oot_destinations / sizeof oot_destinations[0])) return 0;
    AcquireSRWLockExclusive(&oot_map_lock);
    const int ticket = ++oot_bridge_tp.ticket;
    __atomic_store_n(&oot_bridge_tp.asked, index + 1, __ATOMIC_RELAXED);   /* (read without the lock first: take) */
    ReleaseSRWLockExclusive(&oot_map_lock);
    return ticket;
}
/* The bridge's age switch to the adult (1) or the child (0): the Debug tab's Switch age (oot_toggle_age), asked and taken as
   a teleport is, with the same tickets, result and cancel. The age wanted goes with it and is checked when it is taken (the
   bridge's sample of Link's age can be old): already that age, nothing is done (result 2) */
int hos_oot_age_ask(int adult) {
    AcquireSRWLockExclusive(&oot_map_lock);
    const int ticket = ++oot_bridge_tp.ticket;
    __atomic_store_n(&oot_bridge_tp.asked, OOT_BRIDGE_AGE | (adult ? 1 : 0), __ATOMIC_RELAXED);
    ReleaseSRWLockExclusive(&oot_map_lock);
    return ticket;
}
/* 1 sent (map: the map it goes to; accepted: whether the game's event manager took the request), -1 refused (why: the
   reason), 2 (the age switch) Link was that age already, nothing done, 0 not taken yet (or being taken), -2 replaced by a
   later ask or cancelled */
int hos_oot_teleport_result(int ticket, char *why, size_t why_cap, char *map, size_t map_cap, int *accepted) {
    AcquireSRWLockShared(&oot_map_lock);
    int r = -2;
    if (oot_bridge_tp.done_ticket == ticket) {
        r = oot_bridge_tp.result, *accepted = oot_bridge_tp.accepted;
        snprintf(why, why_cap, "%s", oot_bridge_tp.why);
        snprintf(map, map_cap, "%s", oot_bridge_tp.map);
    } else if (oot_bridge_tp.taking == ticket || (oot_bridge_tp.ticket == ticket && oot_bridge_tp.asked)) r = 0;
    ReleaseSRWLockShared(&oot_map_lock);
    return r;
}
void hos_oot_teleport_cancel(int ticket) {   /* (the bridge gave up waiting: not taken later behind its back) */
    AcquireSRWLockExclusive(&oot_map_lock);
    if (oot_bridge_tp.ticket == ticket) __atomic_store_n(&oot_bridge_tp.asked, 0, __ATOMIC_RELAXED);
    ReleaseSRWLockExclusive(&oot_map_lock);
}
static int oot_bridge_teleport_take(int *ticket) {   /* (the player's update) the destination + 1 asked for, or 0 */
    if (!__atomic_load_n(&oot_bridge_tp.asked, __ATOMIC_RELAXED)) return 0;
    AcquireSRWLockExclusive(&oot_map_lock);
    const int asked = oot_bridge_tp.asked;
    *ticket = oot_bridge_tp.ticket;
    if (asked) oot_bridge_tp.taking = *ticket;   /* (still "not taken yet" to the bridge until done) */
    __atomic_store_n(&oot_bridge_tp.asked, 0, __ATOMIC_RELAXED);
    ReleaseSRWLockExclusive(&oot_map_lock);
    return asked;
}
static void oot_bridge_teleport_done(int ticket, int sent) {   /* sent: 1, 0 refused (teleport.why), 2 already that age */
    AcquireSRWLockExclusive(&oot_map_lock);
    if (sent == 2) {
        oot_bridge_tp.done_ticket = ticket, oot_bridge_tp.result = 2, oot_bridge_tp.taking = 0, oot_bridge_tp.accepted = 0;
        oot_bridge_tp.why[0] = oot_bridge_tp.map[0] = 0;
        ReleaseSRWLockExclusive(&oot_map_lock);
        return;
    }
    oot_bridge_tp.done_ticket = ticket, oot_bridge_tp.result = sent ? 1 : -1, oot_bridge_tp.taking = 0;
    oot_bridge_tp.accepted = sent && teleport.result != 0;
    snprintf(oot_bridge_tp.why, sizeof oot_bridge_tp.why, "%s", sent || !teleport.why ? "" : teleport.why);
    snprintf(oot_bridge_tp.map, sizeof oot_bridge_tp.map, "%s", sent && teleport.banc ? teleport.banc : "");
    ReleaseSRWLockExclusive(&oot_map_lock);
}

static uint64_t oot_gameplay_view(Ctx *c) {
    const uint64_t singleton = recomp_load64(c, 0x84ca6bc0ULL);
    const uint64_t manager = singleton ? recomp_load64(c, singleton) : 0;
    const uint64_t cameras = manager && recomp_load32(c, manager + 32) ? recomp_load64(c, manager + 40) : 0;
    const uint64_t camera = cameras ? recomp_load64(c, cameras) : 0;
    return camera ? recomp_load64(c, camera + 120) : 0;
}

static float oot_load_float(Ctx *c, uint64_t addr) {
    const uint32_t bits = recomp_load32(c, addr);
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static _Thread_local uint64_t flight_transform_controller;
static _Thread_local uint64_t flight_pose_actor;
static _Thread_local float flight_transform_yaw;
static int64_t flight_player_seen;
static int64_t player_free_seen;   /* (Link updated with no event playing: the Auto run row, hos_oot_player_free) */

/* Link's controller (vtable 0x84c54f10, the one OneShotPhysicsCctChangePosition moves) from his components, 0 when the chain
   is not there */
static uint64_t oot_player_controller(Ctx *c, uint64_t components) {
    const unsigned offsets[] = {80, 32, 16, 8};
    uint64_t controller = components;
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        controller = recomp_load64(c, controller + offsets[i]);
        if (!controller) return 0;
    }
    return recomp_load64(c, controller) == 0x84c54f10ULL ? controller : 0;
}

/* Movement speed (the Debug tab's row, HOS_OPT_CHEAT_SPEED in percent): Link's controller and the percent for
   hos_oot_cct_speed, which scales the forward speed the game sets on it. (The controller's speed rate beside it, +476, is no
   use: the game sets it again before each step.) */
static void oot_player_speed(Ctx *c, uint64_t components) {
    int rx_option(int id, int otherwise);
    static int logged = 100;
    int percent = rx_option(HOS_OPT_CHEAT_SPEED, 100);
    if (percent < 100 || percent > 400) percent = 100;
    __atomic_store_n(&oot_speed_controller, percent > 100 ? oot_player_controller(c, components) : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&oot_speed_percent, percent, __ATOMIC_RELAXED);
    if (percent != logged) hos_log("cheats: movement speed %d%%", percent);
    logged = percent;
}

/* Whether the game moved Link since the flight last placed him: he is more than 2 units (the flight moves him 4 a second)
   from where it holds him. A respawn after a fall or a warp keeps his actor, so the flight took him straight back to
   where it had him, over the same drop: he fell, respawned and fell again until the flight was switched off. It starts
   again from where the game put him instead. */
static int oot_flight_moved_away(Ctx *c, uint64_t actor, const float held[3]) {
    float apart = 0;
    for (unsigned i = 0; i < 3; i++) {
        const float d = oot_load_float(c, actor + 796 + i * 4) - held[i];
        apart += d * d;
    }
    return apart > 2.0f * 2.0f;
}

/* The Teleport places' screenshots (gpu/vk/vk_menu.cpp): the place of this map nearest Link is the one a retake takes
   (OOT_TP_MAP_ID); once Link has stayed 3 s within OOT_PLACE_NEAR of the same place, with no map loading and no event
   playing, the menu is told (OOT_TP_CAPTURE_ID) and takes the picture if it has none of that place yet. Told again only
   after another place. Runs with the player's update, which stops while the game is paused; and only while the menu takes
   screenshots (HOS_OPT_TELEPORT_PICTURES: once the Travel page has been opened), so no one else's game folder gets pictures
   for a page they never open. */
#define OOT_PLACE_NEAR 40.0f   /* (an entrance's arrival leaves Link walked in ~26 from its point) */
static void oot_capture_tick(Ctx *c, uint64_t actor, int64_t now) {
    int rx_option(int id, int otherwise);
    void rx_option_set(int id, int value);
    static char banc[64];
    static int64_t since;
    static int told = 1, place = -1, retake = -2;
    char now_banc[64];
    if (!rx_option(HOS_OPT_TELEPORT_PICTURES, 0)) {
        if (banc[0]) banc[0] = 0, rx_option_set(OOT_TP_MAP_ID, -1);   /* (switched on again: the map Link is in starts over) */
        return;
    }
    if (!oot_gamedata_string(c, 0x1d6189dau, now_banc, sizeof now_banc) || !now_banc[0]) return;   /* Sequence_CurrentBanc */
    int loading = 0;
    const uint64_t events = oot_singleton(c, OOT_EVENTMGR_SLOT);
    const int busy = !events || recomp_load64(c, events + 104) ||
                     (oot_gamedata_bool(c, 0xef2b60c2u, &loading) && loading);   /* an event, Sequence_IsLoadingBanc */
    if (strcmp(now_banc, banc)) {
        snprintf(banc, sizeof banc, "%s", now_banc);
        since = now, told = 0, place = -1;
        if (retake != -1) retake = -1, rx_option_set(OOT_TP_MAP_ID, -1);   /* (no retake until settled here) */
        return;
    }
    if (busy) {
        since = now;
        return;
    }
    float at[3];
    for (unsigned i = 0; i < 3; i++) at[i] = oot_load_float(c, actor + 796 + i * 4);
    int nearest = -1;
    float best = 0;
    for (int i = 0; i < OOT_TP_PLACES; i++) {
        if (strcmp(oot_tp_places[i].banc, banc)) continue;
        const OotTpPlaceData *pd = &oot_places_data()[i];
        if (!pd->found) continue;   /* (not in teleport_places.bin: no position. A place warped to has no event, but has one) */
        const float dx = at[0] - pd->pos[0], dy = at[1] - pd->pos[1], dz = at[2] - pd->pos[2];
        const float d = dx * dx + dy * dy + dz * dz;
        if (nearest < 0 || d < best) nearest = i, best = d;
    }
    if (nearest != retake && now - since >= 1000000000LL) {
        retake = nearest;
        rx_option_set(OOT_TP_MAP_ID, nearest);   /* (the place a retake takes: the Retake picture button) */
        if (nearest >= 0)
            hos_log("cheats: nearest place '%s' (%s), %.1f away; Link at %.2f %.2f %.2f", oot_tp_places[nearest].label,
                    oot_tp_places[nearest].key, sqrtf(best), at[0], at[1], at[2]);
    }
    const int near_place = nearest >= 0 && best <= OOT_PLACE_NEAR * OOT_PLACE_NEAR ? nearest : -1;
    if (near_place != place) place = near_place, since = now, told = 0;
    if (place < 0 || told || now - since < 3000000000LL) return;
    told = 1;
    rx_option_set(OOT_TP_CAPTURE_ID, place);
}

static void oot_update_player_cheats(Ctx *c, uint64_t actor, uint64_t components) {
    int rx_option(int id, int otherwise);
    static uint64_t flying_actor, marked_actor, marked_controller;
    static int64_t last_tick, last_player_tick;
    static float target[3], velocity[3], mark[3], yaw;
    int flying = rx_option(HOS_OPT_CHEAT_FLIGHT, 0) > 0;
    /* An event that takes Link (a map change he flew into, the age toggle's, a cutscene) waits for him to stand, and the
       flight holds him in the air: the screen the event had faded stayed black until the flight was switched off, and a
       second request met "waits until the current event ends". While an event plays he is let go and lands; the flight
       takes him again, from where he then stands, when it has ended. */
    if (flying && oot_event_playing(c)) flying = 0;
    if (!flying) flying_actor = 0;
    const int64_t now = hos_now_ns();
    __atomic_store_n(&flight_player_seen, now, __ATOMIC_RELAXED);
    if (marked_actor != actor || now - last_player_tick > 2000000000LL) marked_controller = 0;
    last_player_tick = now;
    int action = rx_option(HOS_OPT_CHEAT_ACTION, 0);
    if (!action) action = __atomic_exchange_n(&hos_oot_live_action, 0, __ATOMIC_RELAXED);
    int bridge_ticket = 0;   /* (the control bridge's teleport or age switch, host/control.c: what came of it is kept for its reply) */
    int bridge_adult = -1;   /* (the bridge's age switch: the age wanted, 1 the adult) */
    if (!action) {
        const int asked = oot_bridge_teleport_take(&bridge_ticket);
        if (asked & OOT_BRIDGE_AGE) action = OOT_AGE_ACTION, bridge_adult = asked & 1;
        else if (asked) action = OOT_TELEPORT_ACTION + asked - 1;
    }
    oot_teleport_followup(c, actor);
    oot_inventory_refresh(c, now);
    oot_player_speed(c, components);
    oot_map_refresh(c, now);
    oot_capture_tick(c, actor, now);   /* (hookshot: the Travel page's pictures) */
    if (action >= OOT_CHEAT_ITEM_ACTION && action < OOT_CHEAT_ITEM_ACTION + 256 * (int)OOT_ITEM_COUNT) {
        oot_inventory_edit(c, action);
    } else if (action == OOT_AGE_ACTION) {
        int child = 1;   /* (the bridge's: Link's age now, not its sample's; already the age wanted, nothing to flip) */
        if (bridge_adult >= 0 && oot_gamedata_bool(c, 0xcea220d3u, &child) && !child == bridge_adult) {
            hos_log("cheats: age toggle: Link is the %s already", child ? "child" : "adult");
            oot_bridge_teleport_done(bridge_ticket, 2);
        } else {
            const int sent = oot_toggle_age(c, actor);
            if (bridge_ticket) oot_bridge_teleport_done(bridge_ticket, sent);
        }
    } else if (action >= OOT_PLACE_ACTION && action < OOT_PLACE_ACTION + 2 * OOT_TP_PLACES) {   /* (hookshot: the Travel page) */
        oot_travel_place(c, actor, (unsigned)(action - OOT_PLACE_ACTION) / 2, (action - OOT_PLACE_ACTION) & 1);
    } else if (action >= OOT_TELEPORT_ACTION) {
        const int sent = oot_teleport(c, actor, (unsigned)(action - OOT_TELEPORT_ACTION));
        if (bridge_ticket) oot_bridge_teleport_done(bridge_ticket, sent);
    } else if (action >= OOT_RUPEE_ACTION && action < OOT_RUPEE_ACTION + 32) {
        static const int steps[] = {OOT_RUPEE_STEPS};
        const unsigned step = (unsigned)(action - OOT_RUPEE_ACTION);
        if (step < sizeof steps / sizeof steps[0]) oot_add_rupees(c, steps[step]);
    } else if (action >= 200) {
        oot_edit_pouch(c, action);
    } else if (action >= 100 && action < 124) {
        oot_set_time(c, action - 100);
    }
    if (!flying && action != 2 && action != 3) return;

    // Follow OneShotPhysicsCctChangePosition to Link's controller.
    const uint64_t controller = oot_player_controller(c, components);
    if (!controller || recomp_load64(c, 0x84c54f10ULL + 0xe8) != 0x806d2530ULL) return;
    A64Fn change_position = a64_lookup(0x806d2530ULL);
    if (!change_position) return;

    if (action == 3 && __atomic_exchange_n(&hos_oot_live_pos_pending, 0, __ATOMIC_ACQ_REL)) {
        /* (test runs, the live input file's "!pos x y z": host/nn_hid.c) the mark set there, then the return below moves Link */
        memcpy(mark, (const float *)hos_oot_live_pos, sizeof mark);
        marked_actor = actor;
        marked_controller = controller;
        hos_log("cheats: position set by the live input to %.2f %.2f %.2f", mark[0], mark[1], mark[2]);
    }
    if (action == 2) {
        for (unsigned i = 0; i < 3; i++) {
            const uint32_t bits = recomp_load32(c, actor + 796 + i * 4);
            memcpy(&mark[i], &bits, sizeof bits);
        }
        marked_actor = actor;
        marked_controller = controller;
        hos_log("cheats: marked position %.2f %.2f %.2f", mark[0], mark[1], mark[2]);
    }
    const int returning = action == 3 && marked_controller == controller;
    if (action == 3 && !returning) hos_log("cheats: no mark for this player controller");
    if (!flying && !returning) return;
    const int64_t elapsed = now - last_tick;
    if (flying_actor != actor)
        yaw = atan2f(oot_load_float(c, actor + 816), oot_load_float(c, actor + 840));
    if (returning) {
        memcpy(target, mark, sizeof target);
        memset(velocity, 0, sizeof velocity);
        flying_actor = flying ? actor : 0;
    } else if (flying_actor != actor || elapsed < 0 || elapsed > 250000000 || oot_flight_moved_away(c, actor, target)) {
        for (unsigned i = 0; i < 3; i++) target[i] = oot_load_float(c, actor + 796 + i * 4);
        memset(velocity, 0, sizeof velocity);
        flying_actor = actor;
        last_tick = now;
        return;
    } else if (elapsed == 0) {
        return;
    }
    last_tick = now;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    if (!returning) {
        const float dt = fminf((float)elapsed * 1e-9f, 0.05f);
        float desired[3] = {0};
        if (foreground == GetCurrentProcessId() && !rx_option(1, 0) && !rx_option(HOS_OPT_CHEAT_CAMERA, 0)) {
            uint64_t hos_flight_input(void);
            const uint64_t axes = hos_flight_input();
            const float right = (int16_t)axes / 32767.0f, forward = (int16_t)(axes >> 16) / 32767.0f;
            const int vertical = (GetAsyncKeyState(VK_PRIOR) < 0) - (GetAsyncKeyState(VK_NEXT) < 0);
            const uint64_t view = oot_gameplay_view(c);
            float rx = 1, rz = 0;
            if (view && recomp_load64(c, view) == 0x84c18a88ULL) {
                const float x = oot_load_float(c, view + 8), z = oot_load_float(c, view + 16);
                const float length = hypotf(x, z);
                if (length > 0.01f) rx = x / length, rz = z / length;
            }
            desired[0] = rx * right + rz * forward;
            desired[1] = vertical ? vertical : (int16_t)(axes >> 32);
            desired[2] = rz * right - rx * forward;
        }
        const float length = sqrtf(desired[0] * desired[0] + desired[1] * desired[1] + desired[2] * desired[2]);
        const float speed = 4.0f / fmaxf(1.0f, length);
        const float blend = 1.0f - expf(-12.0f * dt);
        for (unsigned i = 0; i < 3; i++) {
            velocity[i] += (desired[i] * speed - velocity[i]) * blend;
            target[i] += velocity[i] * dt;
        }
        if (hypotf(desired[0], desired[2]) > 0.08f) {
            const float delta = remainderf(atan2f(desired[0], desired[2]) - yaw, 6.28318531f);
            yaw += fmaxf(-8.0f * dt, fminf(delta, 8.0f * dt));
        }
    }

    const Ctx saved = *c;
    const uint64_t arg = c->x[31] - 16;
    for (unsigned i = 0; i < 3; i++) {
        uint32_t bits;
        memcpy(&bits, &target[i], sizeof bits);
        recomp_store32_sp(c, arg + i * 4, bits);
    }
    recomp_store32_sp(c, arg + 12, 0);
    c->x[31] = arg;
    c->x[0] = controller;
    c->x[1] = arg;
    flight_transform_yaw = yaw;
    flight_pose_actor = flying && !returning ? actor : 0;
    flight_transform_controller = flying && !returning ? controller : 0;
    change_position(c);
    flight_transform_controller = 0;
    *c = saved;
    if (returning) hos_log("cheats: returned to %.2f %.2f %.2f", mark[0], mark[1], mark[2]);
}
#endif

/* (the Insert menu's Auto run, host/auto_run.h) Link is the player's to move: updated within the last 250 ms with no
   event playing (a cutscene, a talk). A paused game stops his updates */
int hos_oot_player_free(void) {
#if defined(_WIN32) || defined(__linux__)
    const int64_t seen = __atomic_load_n(&player_free_seen, __ATOMIC_RELAXED);
    return seen && hos_now_ns() - seen < 250000000;
#else
    return 0;
#endif
}

/* (host/discord_rpc.c) when Link's update last ran (hos_now_ns), 0 never: the place in the Discord status is his map's while
   he has been seen lately */
int64_t hos_oot_player_seen_ns(void) {
#if defined(_WIN32) || defined(__linux__)
    return __atomic_load_n(&flight_player_seen, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

int hos_oot_player_seen(void) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    const int64_t seen = __atomic_load_n(&flight_player_seen, __ATOMIC_RELAXED);
    return seen && hos_now_ns() - seen < 250000000;
#else
    return 0;
#endif
}

int hos_oot_flight_shortcut_ready(void) {
    return hos_oot_player_seen();
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
static void oot_write_flight_rotation(Ctx *c, uint64_t matrix) {
    const float s = sinf(flight_transform_yaw), co = cosf(flight_transform_yaw);
    const float rotation[3][3] = {{co, 0, s}, {0, 1, 0}, {-s, 0, co}};
    for (unsigned row = 0; row < 3; row++) {
        for (unsigned col = 0; col < 3; col++) {
            uint32_t bits;
            memcpy(&bits, &rotation[row][col], sizeof bits);
            recomp_store32(c, matrix + row * 16 + col * 4, bits);
        }
    }
}
#endif

void hos_oot_flight_rotation(Ctx *c, uint64_t controller, uint64_t matrix) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    if (flight_transform_controller == controller) oot_write_flight_rotation(c, matrix);
#else
    (void)c;
    (void)controller;
    (void)matrix;
#endif
}

void hos_oot_flight_pose(Ctx *c, uint64_t actor, uint64_t matrix) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    if (flight_pose_actor == actor) {
        flight_pose_actor = 0;
        oot_write_flight_rotation(c, matrix);
    }
#else
    (void)c;
    (void)actor;
    (void)matrix;
#endif
}

/* The new-game opening, build e0f3ccfaf50065ae4ea01eb5aeb13b1a45da3348. Sequence/Opening.module.ainb requests
   Opening_Introduction and Opening_LoadingKokiriForest (SeqOneShotRequestEvent, f_80d9a820; the event name is the
   pointer at the request arg + 6800, which that function reads). Opening_Introduction's flowchart writes the state
   on both paths: the clock at 6:00, Meet_DekuTree's challenge Step01, the forest terrain pin, then
   EventTransition of the timeline Dm_Kokiri_0030. Its own skip query (IsEventSkipedMostRecent, f_80de6cb0) then
   takes the short edge: Navi warped to the position that edge names, the in-game music, Navi's talked flag, the
   camera handed back, and an autosave. Opening_LoadingKokiriForest's flowchart plays the timeline Dm_Kokiri_0000
   and then waits until the forest banc has loaded. Neither timeline writes save data. Meet_DekuTree is a later
   flow and is not one of these names.

   With Skip opening on, the request is still sent, so the flowchart applies that edge. The two timelines are not
   started: f_83b5bfb0 is their only starter (EventTransition at 0x80eaba00). Leaving bit 0 of the timeline player
   + 0xf25 clear makes that caller take its own exit at 0x80eac5e0, which finishes the action node, instead of the
   exit at 0x80eac640 that leaves the timeline running. The skip query is answered yes only while one of these two
   requests is the current one, so the short edge runs and a title demo that uses the same query does not. The
   cutscene frame counter is not moved. mode 0 observes a request, 1 a timeline start (return 1: do not start it),
   2 the skip query (return 1: x0 is 1), 3 Link is updating and no event is playing (the opening has let him go). */
int hos_oot_opening(Ctx *c, int mode) {
    int rx_option(int id, int otherwise);
    static int armed;
    static char logged[64];
    char name[80];
    uint64_t p = 0;
    if (mode == 3) {
        armed = 0;
        logged[0] = 0;
        return 0;
    }
    if (!c || rx_option(HOS_OPT_SKIP_OPENING, 0) <= 0) {
        armed = 0;
        return 0;
    }
    name[0] = 0;
    if (mode == 0) {
        const uint64_t arg = c->x[1];
        p = arg ? recomp_load64(c, arg + 6800) : 0;
    } else if (mode == 1 && c->x[1]) {
        p = recomp_load64(c, c->x[1]);   /* EventTransition passes a pointer to the timeline's name */
    }
    if (p) {
        size_t i = 0;
        for (; i + 1 < sizeof name; i++) {
            name[i] = (char)recomp_load8(c, p + i);
            name[i + 1] = 0;
            if (!name[i]) break;
        }
    }
    if (mode == 0) {
        if (!strcmp(name, "Opening_Introduction") || !strcmp(name, "Opening_LoadingKokiriForest")) {
            armed = 1;
            if (strcmp(logged, name)) {
                size_t i = 0;
                for (; name[i] && i + 1 < sizeof logged; i++) logged[i] = name[i];
                logged[i] = 0;
                hos_log("opening skip: %s request sent", name);
            }
        } else if (name[0]) {
            /* a different event (Meet_DekuTree included) is not skipped and drops the arm */
            armed = 0;
            logged[0] = 0;
        }
        return 0;   /* the request is still sent */
    }
    if (!armed) return 0;
    if (mode == 2) {
        c->x[0] = 1;
        return 1;
    }
    if (mode == 1 && (!strcmp(name, "Dm_Kokiri_0000") || !strcmp(name, "Dm_Kokiri_0030"))) {
        const uint64_t player = c->x[0];
        if (player) recomp_store8(c, player + 0xf25, recomp_load8(c, player + 0xf25) & ~(uint64_t)1);
        return 1;
    }
    return 0;
}

void hos_oot_lift_player(Ctx *c, uint64_t actor) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    flight_pose_actor = 0;
    if (recomp_load64(c, actor) != 0x84b45e18ULL) return;
    const uint64_t components = recomp_load64(c, actor + 624);
    const uint64_t movement = components ? recomp_load64(c, components + 800) : 0;
    if (movement < HOS_HEAP_BASE + 0x1d50 || recomp_load64(c, movement + 24) != actor ||
        !hos_oot_is_player(c, movement - 0x1d50)) return;
    if (!oot_event_playing(c)) hos_oot_opening(c, 3);   /* the opening has let Link go: later events keep their own skip */
    void hos_oot_note_link(uint64_t components);   /* host/oot_high_fps.c: his driven body's target above 60 fps (here, in the
                                                     debug tools' block, as the player's other hooks: built on both) */
    hos_oot_note_link(components);
    __atomic_store_n(&player_free_seen, oot_event_playing(c) ? 0 : hos_now_ns(), __ATOMIC_RELAXED);

    // Link can be updated by different guest workers on successive frames.
    static SRWLOCK cheats_lock = SRWLOCK_INIT;
    if (!TryAcquireSRWLockExclusive(&cheats_lock)) return;
    oot_update_player_cheats(c, actor, components);
    void hos_oot_state_tap(uint64_t actor);   /* the control bridge's copied snapshot and per-connection samples */
    hos_oot_state_tap(actor);
    ReleaseSRWLockExclusive(&cheats_lock);
#else
    (void)c;
    (void)actor;
#endif
}

#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
static void oot_build_free_view(Ctx *c, uint64_t view, uint64_t out) {
    int rx_option(int id, int otherwise);
    static uint64_t active_view;
    static int64_t last_tick;
    static double eye[3], yaw, pitch;
    const int64_t now = hos_now_ns();
    const int64_t elapsed = now - last_tick;

    if (!view) {
        active_view = 0;
        return;
    }
    if (active_view != view || elapsed > 500000000) {
        double target[3];
        memcpy(eye, A64_PTR(view + 96), sizeof eye);
        memcpy(target, A64_PTR(view + 120), sizeof target);
        const double x = eye[0] - target[0], y = eye[1] - target[1], z = eye[2] - target[2];
        yaw = atan2(x, z);
        pitch = atan2(y, hypot(x, z));
        active_view = view;
        hos_log("cheats: free camera at %.2f %.2f %.2f", eye[0], eye[1], eye[2]);
    }
    last_tick = now;
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    const double dt = elapsed > 0 && elapsed < 100000000 ? (double)elapsed * 1e-9 : 0;
    const int control = foreground == GetCurrentProcessId() && !rx_option(1, 0);
    int height = 0;
    uint64_t hos_free_camera_input(int *height);
    const uint64_t input = control ? hos_free_camera_input(&height) : 0;
    if (control) {
        yaw -= 1.6 * dt * (int16_t)(input >> 32) / 32767.0;
        pitch -= 1.2 * dt * (int16_t)(input >> 48) / 32767.0;
        pitch = fmax(-1.55, fmin(1.55, pitch));
    }
    const double sy = sin(yaw), cy = cos(yaw), sp = sin(pitch), cp = cos(pitch);
    const double axes[3][3] = {{cy, 0, -sy}, {-sp * sy, cp, -sp * cy}, {cp * sy, sp, cp * cy}};
    if (control) {
        const double step = dt * (GetAsyncKeyState(VK_CONTROL) < 0 ? 30.0 : 8.0);
        const double right = (int16_t)input / 32767.0;
        const double forward = (int16_t)(input >> 16) / 32767.0;
        const int key_height = (GetAsyncKeyState(VK_PRIOR) < 0) - (GetAsyncKeyState(VK_NEXT) < 0);
        eye[1] += step * (key_height ? key_height : height);
        for (int i = 0; i < 3; i++)
            eye[i] += step * (right * axes[0][i] - forward * axes[2][i]);
    }
    for (int row = 0; row < 3; row++) {
        const double *axis = axes[row];
        const float values[4] = {(float)axis[0], (float)axis[1], (float)axis[2],
            (float)-(axis[0] * eye[0] + axis[1] * eye[1] + axis[2] * eye[2])};
        for (int col = 0; col < 4; col++) {
            uint32_t bits;
            memcpy(&bits, &values[col], sizeof bits);
            recomp_store32(c, out + (row * 4 + col) * 4, bits);
        }
    }
}
#endif

void hos_oot_free_view(Ctx *c, uint64_t view) {
#if defined(_WIN32) || defined(__linux__)   /* (the debug tools: host/posix has what they call) */
    int rx_option(int id, int otherwise);
    if (!view || recomp_load64(c, view) != 0x84c18a88ULL) return;

    // Camera zero supplies the gameplay view. The same matrix routine also serves other cameras.
    if (oot_gameplay_view(c) != view) return;

    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    const int enabled = rx_option(HOS_OPT_CHEAT_CAMERA, 0);
    oot_build_free_view(c, enabled ? view : 0, view + 8);
    ReleaseSRWLockExclusive(&lock);
#else
    (void)c;
    (void)view;
#endif
}

float hos_aspect_ratio = 0;   /* (the window's default shape: host/display.c) */
/* (nx2/oot_wide.py) read by the widescreen patches in the game's code; 0: the game's own 16:9 */
volatile uint64_t hos_wide_out, hos_wide_scene;
volatile float hos_wide_ratio, hos_wide_squeeze, hos_wide_margin;
int hos_camera_trace_enabled(void) {
    FILE *marker = fopen("camera-clearance.trace", "rb");
    if (!marker) return 0;
    fclose(marker);
    return 1;
}
volatile uint32_t hos_wide_keep_mask = 0xf;   /* (nx2/oot_wide.py KEEP_VTABLES: the screens that keep the whole picture, a bit each; MkwVkHost.wide_menus) */
/* The loading cover between two areas (the game's UILoadingFadeScreen, KEEP_VTABLES[3]): a black picture over the whole
   3840 x 2160 UI grid, and an icon. Drawn in the middle 16:9 with the menus, it leaves the sides open, and the game draws
   the new area under it for some frames before it opens: the sides showed that area, overbright at first, beside a black
   middle (issue 2220). The renderer closes the sides by as much as the cover is closed (MkwVkHost.wide_cover), which is
   read here from the screen's layout. The layout ([[screen + 0x28] + 0x80]) has its panes at [+0x100], 0xb0 bytes each
   (the layout again at +0x18, the size at +0x58, the opacity at +0x74), and their tree at [+0x110], 8 bytes a pane with
   the parent's index at +2. Pane 2 is the black picture, under pane 1 (the one the fade animates) under the root, and
   what it is drawn with is the three opacities multiplied. Anything else found there, as another game version would
   have: 0, the sides as they were. */
volatile uint64_t hos_wide_cover_screen;   /* (nx2/oot_wide.py's HUD site: the cover's screen, a guest address, noted as its projection is set up) */
static int wide_cover_read(uint64_t a, void *out, uint64_t n) {
    /* (the first MB is never mapped: a null pointer in the chain, and what would hang off it, is no layout) */
    const void *p = a >= 0x100000 ? hos_guest_range(a, n) : NULL;
    if (p) memcpy(out, p, n);
    return p != NULL;
}
float hos_wide_cover(void) {
    enum { PANE = 0xb0, COVER = 2 };
    const float squeeze = hos_wide_squeeze;
    const uint64_t screen = hos_wide_cover_screen;
    /* (a 16:9 or narrower picture has no sides; with bit 3 kept the cover is drawn over the whole picture) */
    if (!(squeeze > 0.0f && squeeze < 1.0f) || (hos_wide_keep_mask & 8) || !screen) return 0.0f;
    uint64_t vtable, holder, layout, panes, tree, owner;
    float size[2], level = 1.0f;
    uint16_t parent, grandparent;
    if (!wide_cover_read(screen, &vtable, 8) || vtable != 0x80020000ULL + 0x4be7b30 || !wide_cover_read(screen + 0x28, &holder, 8) ||
        !wide_cover_read(holder + 0x80, &layout, 8) || !wide_cover_read(layout + 0x100, &panes, 8) ||
        !wide_cover_read(layout + 0x110, &tree, 8))
        return 0.0f;
    if (!wide_cover_read(panes + COVER * PANE + 0x18, &owner, 8) || owner != layout ||
        !wide_cover_read(panes + COVER * PANE + 0x58, size, 8) || size[0] != 3840.0f || size[1] != 2160.0f ||
        !wide_cover_read(tree + COVER * 8 + 2, &parent, 2) || parent != 1 || !wide_cover_read(tree + 1 * 8 + 2, &grandparent, 2) ||
        grandparent != 0)
        return 0.0f;
    for (int k = 0; k <= COVER; k++) {
        float opacity;
        if (!wide_cover_read(panes + k * PANE + 0x74, &opacity, 4) || !(opacity >= 0.0f && opacity <= 1.0f)) return 0.0f;
        level *= opacity;
    }
    return level;
}
/* (issues 1241, 2838) Swap can keep a small Linux PC from running out of backing storage without keeping it responsive.
   Warn below the existing 10 GiB floor in physical RAM there too; this is not a promise that 10 GiB is enough.
   The game starts anyway, and headless runs only log the warning. Windows keeps its commit-limit check. */
#define HOS_MEMORY_NEEDED_MB 10240ull
static int memory_notice_text(unsigned long long ram_mb, unsigned long long swap_mb, char *out, size_t cap) {
#if defined(__linux__) && !defined(_WIN32)
    if (ram_mb < HOS_MEMORY_NEEDED_MB) {
        snprintf(out, cap,
                 "This PC has %.1f GiB of RAM and %.1f GiB of swap. Hookshot recommends 16 GB of RAM or more; "
                 "the game alone can use more than 13 GiB.\n\n"
                 "Swap can prevent an out-of-memory exit, but heavy swapping can make the game and desktop unresponsive. "
                 "Close other programs before playing. More swap is not a replacement for RAM. The game starts anyway.",
                 ram_mb / 1024.0, swap_mb / 1024.0);
        return 1;
    }
#endif
    if (ram_mb + swap_mb >= HOS_MEMORY_NEEDED_MB) return 0;
    snprintf(out, cap,
             "This PC has %.1f GB of memory and %.1f GB of swap (the page file on Windows). The game needs about %llu GB of the "
             "two together; with less it can close by itself while it loads.\n\nClose other programs, or add swap (on Windows: "
             "let it manage the page file's size), then start the game again. It starts now anyway.",
             ram_mb / 1024.0, swap_mb / 1024.0, HOS_MEMORY_NEEDED_MB / 1024);
    return 1;
}
#ifndef A64_MEM_ZERO
static void memory_notice(void) {
    unsigned long long ram = 0, swap = 0;   /* (MB) */
#ifdef _WIN32
    MEMORYSTATUSEX m = {sizeof m};
    if (!GlobalMemoryStatusEx(&m)) return;
    ram = m.ullTotalPhys >> 20;
    swap = m.ullTotalPageFile > m.ullTotalPhys ? (m.ullTotalPageFile - m.ullTotalPhys) >> 20 : 0;   /* (the commit limit: RAM and page file) */
#elif defined(__linux__)
    struct sysinfo si;
    if (sysinfo(&si)) return;
    ram = ((unsigned long long)si.totalram * si.mem_unit) >> 20, swap = ((unsigned long long)si.totalswap * si.mem_unit) >> 20;
#else
    return;
#endif
    char text[512];
    if (!memory_notice_text(ram, swap, text, sizeof text)) {
        hos_log("boot: %llu MB of memory, %llu MB of swap", ram, swap);
        return;
    }
#if defined(__linux__) && !defined(_WIN32)
    hos_log("boot: LOW MEMORY: %llu MB of memory, %llu MB of swap; below %llu MB of physical RAM: heavy swapping can make "
            "the game and desktop unresponsive (16 GB RAM or more recommended)", ram, swap, HOS_MEMORY_NEEDED_MB);
#else
    hos_log("boot: LOW MEMORY: %llu MB of memory, %llu MB of swap, below the ~%llu MB the game needs", ram, swap, HOS_MEMORY_NEEDED_MB);
#endif
    if (env_on("HOS_HEADLESS")) return;
#ifndef _WIN32
    int hos_sdl_load(void);
    hos_sdl_load();   /* (host/posix MessageBoxA shows it through the SDL already loaded) */
#endif
    MessageBoxA(NULL, text, "Hookshot", MB_OK | MB_ICONWARNING);
}
#endif
/* (hookshot, linux) What driver_env_choose did with the driver's environment, said again in the game's own log once it is open
   (it runs before, when stderr is still the launcher's) */
static char driver_env_said[1024];
static void driver_env_log(void) {
    if (driver_env_said[0]) hos_log("%s", driver_env_said);
}
#ifdef _WIN32
/* (hookshot) On laptops with two GPUs, the drivers run a program on the dedicated one when it exports these (NVIDIA Optimus, AMD
   PowerXpress): without them a laptop could put the game on its integrated GPU, 5 fps (issue 176) */
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

/* (hookshot) The game's paths are UTF-8 char strings through Windows' A functions and fopen: its manifest (nx2/win_manifest.py)
   makes the process's code page UTF-8, from Windows 10 1903 on. Before that, or with the manifest missing, those take the system's
   ANSI code page, and a folder name it cannot spell (Japanese on a Western Windows, an emoji) comes back as "?": nothing opens and
   the game closed with no window and no log. The exe's own path through GetModuleFileNameA must name the exe (a name past MAX_PATH
   bytes fails the same way); when it does not, a message says why (none for the builder's --prepare-shaders run: its log has it). */
static int narrow_paths_ok(int argc, char **argv) {
    char a[MAX_PATH];
    const DWORD n = GetModuleFileNameA(NULL, a, MAX_PATH);
    if (n && n < MAX_PATH && GetFileAttributesA(a) != INVALID_FILE_ATTRIBUTES) return 1;
    wchar_t w[MAX_PATH * 2] = L"";
    GetModuleFileNameW(NULL, w, MAX_PATH * 2);
    fprintf(stderr, "hookshot: this folder's path cannot be opened (code page %u, %s): move the game to a folder with a plain name\n",
            GetACP(), n >= MAX_PATH ? "too long" : "has characters the code page lacks");
    int quiet = env_on("HOS_HEADLESS");
    for (int i = 1; i < argc; i++) quiet |= !strcmp(argv[i], "--prepare-shaders");
    if (!quiet) {
        wchar_t text[MAX_PATH * 2 + 640];
        _snwprintf(text, sizeof text / sizeof text[0],
                   L"Hookshot can't open its files in this folder:\n\n%ls\n\n"
                   L"%ls\n\nMove the game folder somewhere with a shorter name of plain letters and digits (for example C:\\Games\\Hookshot), "
                   L"or update Windows.",
                   w, GetACP() == CP_UTF8 ? L"The path is too long."
                                          : L"Its name has characters this Windows can only give the game from Windows 10 version 1903 on.");
        text[sizeof text / sizeof text[0] - 1] = 0;
        MessageBoxW(NULL, text, L"Hookshot", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    }
    return 0;
}

int main(int argc, char **argv) {
#else
static int game_main(int argc, char **argv) {
#endif
#ifdef _WIN32
    {   /* (hookshot) the crash window's helper of this run (host/hos_crash_dialog.c): first, so it starts nothing of the game */
        int hos_crash_helper_main(int argc, char **argv);
        const int helper = hos_crash_helper_main(argc, argv);
        if (helper >= 0) return helper;
    }
#ifdef TRACY_ENABLE
    hos_tracy_start();   /* (HOOKSHOT_TRACY: the profiler's client, in the game alone: host/hos_tracy.h) */
#endif
    if (!narrow_paths_ok(argc, argv)) return 1;
    hos_game_layout();   /* (the game folder's cache/ and logs/, before anything writes there: host/game_layout.c) */
    {
        void hos_relaunch_keep_env(void);   /* (host/hos_relaunch.c: the environment before the file's lines, for a restart) */
        hos_relaunch_keep_env();
    }
    load_hookshot_env();
    hos_profiling_env();   /* (HOS_PROFILE=1, host/profiling.c: after the file, which may set it) */
    oot_places_data();   /* (hookshot: the Travel places' file read here, before the game's code runs: the game's thread reads no file) */
#endif
    /* (the settings file, in the user folder: chosen before the crash window's helper, the Discord status and the renderer read
       it, and after hookshot_env.txt, which may set HOS_OPTIONS_FILE; Linux's main chose it already: host/options_path.c) */
    hos_options_choose(argc, argv);
    {
        const char *protect_hearts = getenv("HOS_OOT_PROTECT_HEARTS");
        hos_oot_protect_hearts = protect_hearts && !strcmp(protect_hearts, "1");
    }
#ifdef _WIN32
    {   // (the whole process, not only the window's thread: the renderer asks the window's size from its own, and on a 4K screen at 150%
        // Windows answered such a thread 2560 x 1440: the picture was that size, in the corner of the window)
        typedef BOOL(WINAPI * SetAware)(void *);
        SetAware set = (SetAware)(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");
        if (set && !env_on("HOS_DPI_UNAWARE")) set((void *)(intptr_t)-4);
    }
#endif
    void hos_crash_record_prepare(const char *log_path);
    int hos_log_redact_file(const char *path, const char *run_id);   /* (host/log_redact.h) */
    {   // (started from its icon the game has nowhere to log to: hookshot_log.txt in the game folder's logs/ (host/game_layout.c), for players to send in)
#ifdef _WIN32
        {   /* (started again by the Insert menu's Restart now (host/hos_relaunch.c): the run before still has its log open until
               it exits, so wait for it (up to 10 s) before the log moves to .1, or the move fails and its log is overwritten) */
            const char *of = getenv("HOS_RESTART_OF");
            if (of && *of) {
                HANDLE before = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(of, NULL, 10));
                if (before) WaitForSingleObject(before, 10000), CloseHandle(before);
                SetEnvironmentVariableA("HOS_RESTART_OF", NULL);   /* (not passed on: a later restart sets its own) */
                _putenv("HOS_RESTART_OF=");
            }
        }
#endif
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        const DWORD err_kind = (!err || err == INVALID_HANDLE_VALUE) ? FILE_TYPE_UNKNOWN : GetFileType(err);
        /* Steam markers say the process came from Steam, not that its stderr is Steam's log pipe: the launcher's build
           steps (nx2/make_game.py's run: stdout=PIPE, stderr merged into it, its lines read for @@progress and its
           silence accounted) keep Steam's markers through game_env's filter, and their stderr is a pipe the builder
           reads. A --prepare-shaders run is that builder subprocess, never a played game: its pipe stays the
           builder's, the log gate does not fire for it. (An icon start under UNKNOWN still writes its log as always;
           only the new PIPE arm steps aside for the build step.) */
        int prepare_only = 0;
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--prepare-shaders")) prepare_only = 1;
        /* (Steam's Gaming mode hands the game its own log pipe on stderr — measured on Deck hardware 2026-11-17: fd/2 is an
           anonymous FIFO shared with Steam, drained into Steam's console-linux.txt. The player cannot see that sink, and a
           Gaming-mode crash report came with no game log: the game saw "external stderr" and wrote no file, while
           the report collector read the game folder's logs/ and found nothing. Steam's own pipe counts as
           nowhere-to-log-to like /dev/null does: the game writes its own log, and the crash report's readlink of fd/2
           then finds a regular file, exactly as in Desktop mode. Two things say this pipe is STEAM's rather than a
           pipe the player chose or a developer's live stream: Steam's marker variables (SteamGameId/SteamAppId, set in
           everything Steam starts, non-Steam games and the launcher's routed Play included), and stdin — Steam gives
           the programs it starts /dev/null there (measured), while a developer's own terminal session has a tty and
           keeps its live stream even with Steam's markers in the environment. A player's `game | tee` carries neither
           marker; a terminal stderr streams; a redirect to a real file (DISK) is honored as it was) */
        if (err_kind == FILE_TYPE_UNKNOWN
#ifndef _WIN32
            || (!prepare_only && err_kind == FILE_TYPE_PIPE &&
                (getenv("SteamGameId") || getenv("SteamAppId")) && !isatty(STDIN_FILENO))
#endif
            ) {
            char path[MAX_PATH + 32];
            DWORD n = hos_game_path_a(path, MAX_PATH);
            while (n && path[n - 1] != 92 && path[n - 1] != 47) n--;
            if (n && n + 5 < MAX_PATH) {   /* (its logs/, which hos_game_layout made; else beside the game, as before) */
                memcpy(path + n, "logs", 5);
                if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) path[n + 4] = path[n - 1], n += 5;
            }
            memcpy(path + n, "hookshot_log.txt", 17);
            hos_crash_record_prepare(path);   /* recovery before rotation; keep this run's actual destination */
            /* (the four runs before stay as hookshot_log.1.txt (the last) to .4.txt: a player who started the game again after a
               crash sent in the new run's log, and the crash was gone) */
            char from[MAX_PATH + 32], to[MAX_PATH + 32];
            for (int k = 4; k >= 1; k--) {
                if (k == 1) memcpy(from + n, "hookshot_log.txt", 17), memcpy(from, path, n);
                else memcpy(from, path, n), snprintf(from + n, 32, "hookshot_log.%d.txt", k - 1);
                memcpy(to, path, n), snprintf(to + n, 32, "hookshot_log.%d.txt", k);
                MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
            }
            /* (hookshot) the run before's log without the player's user name: its own lines were written so, and what wrote to
               stderr itself (the Vulkan loader, SDL) is redacted here when its crash watch did not (host/log_redact.h) */
            hos_log_redact_file(to, NULL);
#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
            startup_stderr = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 0);
#endif
            /* (opened first: freopen closes stderr when it cannot open the file, and the next file opened would take its
               descriptor. A log that cannot be written leaves the stderr the game was started with) */
            FILE *log = fopen(path, "w");
            if (log) {
                fclose(log);
                if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
            }
        } else hos_crash_record_prepare(NULL);   /* an externally supplied stderr, not the game's log */
    }
    hos_log("hookshot %s", HOOKSHOT_VERSION);   /* (the log's first line: which build a report comes from) */
    const char *hos_report_run_id(void);
    hos_log("run_id: %s", hos_report_run_id());
    hos_log_flush();   /* (the run's own boundary, on disk before anything written straight to stderr: on Windows
                          hos_log batches up to 250 ms, and a fast start that fails right after (no image, a guest
                          window that can't be reserved, an image that can't be opened) writes its line direct —
                          physically before the queued banner, so the crash dialog's reader gated at the run's
                          run_id would never see the failure it is there to explain. The flush costs one write at
                          start, and the report keeps both the version and the startup-failure line) */
    hos_game_layout_log();
    driver_env_log();
    void hos_crash_record_log_notes(void);
    hos_crash_record_log_notes();
    removed_switch_notes();
    void hos_control_start(const char *version);
    hos_control_start(HOOKSHOT_VERSION);   /* (HOS_CONTROL=<socket>: the control bridge, host/control.c) */
    /* (hookshot) the window after a crash: a helper that waits for this run to end (host/hos_crash_dialog.c), started before
       the guest, the renderer, the sound and the input; none for --prepare-shaders, HOS_HEADLESS or HOS_CRASH_WATCH=0 */
    void hos_crash_watch_start(int argc, char **argv);
    hos_crash_watch_start(argc, argv);
    if (hookshot_env_note[0]) hos_log("%s", hookshot_env_note);   /* (what hookshot_env.txt gave) */
#ifdef __linux__
    if (submit_thread_note[0])   /* (decided in main, before any thread: submit_thread_at_start) */
        hos_log("env: Mesa's submit thread %s", submit_thread_note);
#endif
    const char *image = NULL;
    /* (hookshot) --compile-shaders all or most: what a preparation of this run builds (gpu/vk/vk_draw.cpp compile_all), over
       compile_shaders= in hookshot_options.ini; as RX_VK_COMPILE_SHADERS, set before --prepare-shaders runs, wherever it stands */
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--compile-shaders")) {
#ifdef _WIN32
            char set[64];
            snprintf(set, sizeof set, "RX_VK_COMPILE_SHADERS=%s", argv[i + 1]);
            _putenv(set);
#else
            setenv("RX_VK_COMPILE_SHADERS", argv[i + 1], 1);
#endif
        }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--romfs") && i + 1 < argc) hos_romfs_dir = argv[++i];
        else if (!strcmp(argv[i], "--compile-shaders") && i + 1 < argc) i++;   /* (taken above) */
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) hos_user_dir = argv[++i];
        else if (!strcmp(argv[i], "--trace")) hos_trace = 1;
        else if (!strcmp(argv[i], "--prepare-shaders")) {   /* (hookshot) a build's last step: no game */
#ifdef _WIN32
            _putenv("HOOKSHOT_PREPARE_ONLY=1");
#else
            setenv("HOOKSHOT_PREPARE_ONLY", "1", 1);
#endif
            int rx_prepare_shaders(void);
            if (rx_prepare_shaders()) {
                printf("@@done shaders\n");
                return 0;
            }
            printf("@@error no usable Vulkan here: the game prepares its shaders at its first start\n");
            return 3;
        }
        else if (!image) image = argv[i];
    }
#ifdef _WIN32
    {   /* (hookshot) the Discord status (discord_rpc.c), a game run only (a --prepare-shaders run returned above). Linux starts
           it in its own main, below; on Windows it was never started: no status and no "discord:" line in any log */
        void hos_discord_start(void);
        hos_discord_start();
    }
#endif
    static char beside_image[MAX_PATH], beside_romfs[MAX_PATH], beside_user[MAX_PATH];
    if (!image) {   /* (hookshot) started with nothing, as a game is: everything beside the executable (the builder's folder) */
        char dir[MAX_PATH];
        const DWORD len = hos_game_path_a(dir, MAX_PATH);
        char *slash = len ? strrchr(dir, SEP) : NULL;
        if (slash) {
            *slash = 0;
            SetCurrentDirectoryA(dir);
            snprintf(beside_image, MAX_PATH, "%s" SEP_S "image.bin", dir);
            snprintf(beside_romfs, MAX_PATH, "%s" SEP_S "romfs", dir);
            snprintf(beside_user, MAX_PATH, "%s" SEP_S "user", dir);
            if (GetFileAttributesA(beside_image) != INVALID_FILE_ATTRIBUTES) {
                image = beside_image;
                if (!hos_romfs_dir) hos_romfs_dir = beside_romfs;
#ifndef _WIN32
                if (!hos_user_dir) hos_user_dir = saves_dir(beside_user);
#else
                if (!hos_user_dir) hos_user_dir = beside_user;
#endif
            }
        }
    }
    if (!image) {
        fprintf(stderr, "usage: %s [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--prepare-shaders] [--compile-shaders all|most]\n",
                argv[0]);
        return 2;
    }
    if (env_on("HOS_TRACE")) hos_trace = 1;
    if (env_on("HOS_HLE_STATS")) {
        void hos_hle_stats_start(void);
        hos_hle_stats_start();
    }
    if (!hos_user_dir) hos_user_dir = "user";
    recover_writes();   /* (what a write of a setting that a kill cut left: before anything reads the settings) */
    CreateDirectoryA(hos_user_dir, NULL);
    hos_options_carry();   /* (a game folder's settings from before into the user folder, once: host/options_path.c) */
    /* (host/save_backup.c: an empty save folder takes the newest backup from outside the game folder, before the game reads
       its saves; then this start's saves are backed up when something is newer than the last backup) */
    hos_save_restore_if_empty(hos_user_dir);
    hos_save_backup(hos_user_dir, "at start");
    if (!reserve_guest()) {
        fprintf(stderr, "cannot reserve the guest window\n");
        return 1;
    }
    void hos_crash_test_arm(void);
    hos_crash_test_arm();   /* (HOS_CRASH_TEST: a crash on purpose, once the crash handlers are set up: host/hos_crash_dialog.c) */
#ifdef A64_MEM_ZERO
    web_fs_init(NULL, hos_romfs_dir);
    /* (the whole file, no range: the server sends it brotli-compressed, 85 -> 26 MB) */
    const int got = web_fetch_all(image, A64_MEM + IMAGE_BASE, GUEST_SPACE - IMAGE_BASE);
    if (got < 0) {
        fprintf(stderr, "cannot fetch %s\n", image);
        return 1;
    }
    size_t n = (size_t)got;
#else
    FILE *f = fopen(image, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", image);
        return 1;
    }
    /* exactly the file's size: a read into "the rest of the guest window" (~4 GB) made Windows commit physical memory
       for ~2 GB of it before the game ran (the whole heap was resident from the start, ~1.3 GB of it never used) */
    fseek(f, 0, SEEK_END);
    const long long file_size = _ftelli64(f);
    fseek(f, 0, SEEK_SET);
    if (file_size > 0) hos_commit(IMAGE_BASE, (uint64_t)file_size);
    size_t n = file_size > 0 && (uint64_t)file_size <= GUEST_SPACE - IMAGE_BASE
                   ? fread(A64_MEM + IMAGE_BASE, 1, (size_t)file_size, f) : 0;
    fclose(f);
#endif
    if (IMAGE_BASE + n != hos_image_end) {
        fprintf(stderr, "%s: %zu bytes, the lifted code expects %#llx: lift and image do not match\n", image, n,
                (unsigned long long)(hos_image_end - IMAGE_BASE));
        return 1;
    }
    hos_mem_init(hos_image_end);
    {   /* (hookshot) Widescreen and ultrawide (nx2/oot_wide.py): HOS_ASPECT=<ratio> (2.3889 for 3440x1440), else the Insert menu's
           Aspect ratio (on unless it says 0) takes the main monitor's shape. The game's picture takes that shape at its own height (the
           world wider at the sides on an ultrawide screen, narrower on a 16:10 or 4:3 one), its 16:9 cameras the picture's ratio.
           An output that is not 16:9 takes precedence over both HOS_ASPECT and the Aspect ratio, matching the menu's picture. Wider
           than 16:9 the HUD, menus and movies keep the middle 16:9; narrower they fill the picture's width. Until now the one 16:9
           constant in the game's data was changed and the 16:9 picture stretched to the window. */
        const char *e = getenv("HOS_ASPECT");
        float want = e ? (float)atof(e) : 0.0f;
        if (!e) {
            int saved = -1, version = 0;   /* (the Aspect ratio's ultrawide= and options_version=, -1 / 0 without them) */
            FILE *o = fopen(hos_options_file(), "r");
            if (o) {
                char line[80];
                while (fgets(line, sizeof line, o)) {
                    if (!strncmp(line, "ultrawide=", 10)) saved = atoi(line + 10) != 0;
                    if (!strncmp(line, "options_version=", 16)) version = atoi(line + 16);
                }
                fclose(o);
            }
            void hos_monitor_prepare(void);
            int hos_monitor_screen_size(int *,int *);
            hos_monitor_prepare();
            int sw=0,sh=0;
            if (!hos_monitor_screen_size(&sw,&sh)) {
                sw=GetSystemMetrics(SM_CXSCREEN); sh=GetSystemMetrics(SM_CYSCREEN);
            }
            /* (no line: the monitor's shape; an older file's 16:9 on a screen narrower than 16:9 too: hos_aspect_on) */
            const int on = hos_aspect_on(saved, version, sw, sh);
            if (on && sh > 0) want = (float)sw / (float)sh;
        }
        extern volatile uint64_t hos_wide_out, hos_wide_scene;
        extern volatile float hos_wide_ratio, hos_wide_squeeze, hos_wide_margin;
        uint32_t hos_output_size(int height);
        const uint32_t output_w = hos_output_size(0), output_h = hos_output_size(1);
        /* An output of a shape of its own (the Insert menu's Aspect ratio: 21:9, 16:10, 4:3, a 32:9 surround...) asks for that
           shape, over HOS_ASPECT and Ultrawide, even if the OS reports one monitor (host/hos_wide_size.h) */
        if (hos_output_own_shape(output_w, output_h)) want = (float)output_w / (float)output_h;
        const double game = 16.0 / 9.0;
        /* (a screen narrower than 16:9 too, 16:10 to 5:4: the picture keeps the game's height and is narrower, the
           cameras take its ratio, and the HUD fills its width instead of a middle 16:9 wider than the screen. A 4:3 CRT
           at the 1440 output: picture 1920 x 1440, scene 1440 x 1080, HUD 100%) */
        if (want > game * 1.01 || (want > 1.0f && want < game * 0.99)) {
            const double r = hos_wide_clamp(want);
            /* (the height kept, the width at the screen's ratio, at most hos_wide_max_px() pixels (5120 x 2160's, a 21:9 screen's
               native at the 4K output) with the shape kept: host/hos_wide_size.h, which the Insert menu's Output and Render
               resolution rows share; issue 1031) */
            unsigned ow, oh;
            hos_wide_size(output_h, r, hos_wide_max_px(), &ow, &oh);
            const unsigned sh = oh * 3 / 4, sw = (unsigned)(ow * 0.75 / 8 + 0.5) * 8;   /* (the scene, 3/4 of the picture as shipped) */
            hos_wide_out = (uint64_t)oh << 32 | ow;
            hos_wide_scene = (uint64_t)sh << 32 | sw;
            hos_wide_ratio = (float)ow / (float)oh;
            hos_wide_squeeze = (float)fmin(1.0, game / ((double)ow / oh));   /* (a narrower screen: the whole width) */
            hos_wide_margin = (1.0f - hos_wide_squeeze) / 2.0f;
            hos_aspect_ratio = hos_wide_ratio;
            hos_log("boot: widescreen: picture %ux%u, scene %ux%u, camera ratio %.4f, HUD and movies in the middle %.1f%%", ow, oh, sw, sh,
                    (double)hos_wide_ratio, hos_wide_squeeze * 100.0);
        } else if (want > 1.0f) {
            hos_log("boot: widescreen: a %.4f screen is 16:9: the game's own picture", (double)want);
        }
    }
    hos_log("boot: image %zu MB at %#llx, %llu MB of memory for the game", n >> 20, IMAGE_BASE,
            (unsigned long long)(hos_total_memory >> 20));
#ifndef A64_MEM_ZERO
    memory_notice();
#endif
    void hos_mods_init(const char *image_path);
    hos_mods_init(image);   /* mods.c: <exe folder>\mods (RomFS files) */
    void hos_cheats_init(void);
    hos_cheats_init();   /* (hookshot) cheats.c: the cheats of the mods that are on */

    Ctx *c = hos_boot_main_thread(hos_main_stack_size);
    uint64_t sp = c->x[31];
    void hos_prof_start(void);
    hos_prof_start();   /* HOS_PROFILE_EVERY=<seconds>, the samplers, HOS_PROFILE=1 */
    hos_jt_start();     /* HOS_JOBTRACE=<path>: the guest threads' blocking and waking, a short window (hos_jobtrace.c) */
    void hos_chain_start(void);
    hos_chain_start();  /* HOS_CHAIN=<path> */
    hos_ab_start();     /* (hookshot) HOS_AB=<switch>=<value>: an A/B within the run (host/hos_ab.c), before the game's threads */
#ifdef _WIN32
    timeBeginPeriod(1);   /* 1 ms timer resolution: the 60 Hz vsync and the game's frame pacing sleep in short steps */
    no_power_throttling();
    process_priority();
    ws_floor();   /* (the game's memory kept in RAM under memory pressure: host/ws_floor.h) */
#endif
    void hos_display_start(void);
    hos_display_start();  /* the game's window; HOS_HEADLESS=1 for none */
    /* nn::init::Start's order (sdk+0xfa060), with rtld's three callbacks done here: f1 only marks rtld initialized,
       f2 is every module's DT_INIT, f3 the DT_FINIs (not needed: we never return from nnMain to unload). */
    call_guest(c, hos_entry_init_libc0, sp, "_init_libc0");
    c->x[0] = hos_thread_handle(hos_self());   /* the main thread's handle */
    c->x[1] = 0;                               /* program arguments: none (an unmapped address) */
    call_guest_args(c, hos_entry_nnosInitialize, sp, "nnosInitialize");
    void hos_thread_adopt_guest(HosThread *t);
    hos_thread_adopt_guest(hos_self());
    call_guest(c, hos_entry_init_libc1, sp, "_init_libc1");
    /* nninitInitializeSdkModule (sdk+0xfa000) only opens the SDK's service clients (sm:, diag, oe, aoc, err, fs,
       pctl) over IPC; the HLE stands in for every one of them, so it is not run. */
    call_guest(c, hos_entry_nninitStartup, sp, "nninitStartup");
    call_guest(c, hos_entry_init_libc2, sp, "_init_libc2");
    for (int i = 0; i < hos_module_count; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s DT_INIT", hos_module_name[i]);
        call_guest(c, hos_module_init[i], sp, what);
    }
    call_guest(c, hos_entry_nnMain, sp, "nnMain");
    /* (hookshot) the game is over: RenHDrum's backends stop and let go of the pads (host/rumble_renhdrum.c) */
    void hos_sdl_vibration_shutdown(void);
    hos_sdl_vibration_shutdown();
    hos_log("nnMain returned");
    void hos_crash_clean_end(void);
    hos_crash_clean_end();
    return 0;
}

#ifndef _WIN32
/* (linux) The window belongs on the process's main thread (SDL), so the game runs on a thread of its own, with the
   stack the guest main thread's lifted code needs (the main thread has the system's 8 MB): host/posix/display_sdl.c */
static int game_argc;
static char **game_argv;
static DWORD WINAPI game_thread(void *p) {
    (void)p;
    const UINT result = (UINT)game_main(game_argc, game_argv);
    void hos_crash_clean_end(void);
    hos_crash_clean_end();
    ExitProcess(result);
}
/* (hookshot, linux) Room in the drivers' own shader caches for what the preparation builds. The pipelines the notes predict (~43,000
   in OoT, vk_draw.cpp predict_run) are built into the driver's disk cache alone, not into hookshot_vk_pipelines.bin, which is read in whole
   at every start. NVIDIA's cache holds 1 GiB by default and cleans itself down to that as it is written: a full preparation filled
   it to the limit (1026 MB) and the pipelines it dropped were compiled again in play. Mesa's (RADV, ANV) has the same 1 GiB default.
   Raised for this process only, before anything loads Vulkan; a value the player set (or hookshot_env.txt) is kept. Windows: the
   NVIDIA driver takes its size from the control panel's Shader Cache Size alone (no environment variable), for every program;
   a launcher can raise it through NVIDIA's driver settings, and the game
   reads it for the log and the pipeline cache file's rule (gpu/vk/nvidia_cache_limit.h) */
static void driver_cache_room(void) {
    setenv("__GL_SHADER_DISK_CACHE_SIZE", "10737418240", 0);   /* (10 GiB, bytes) */
    setenv("MESA_SHADER_CACHE_MAX_SIZE", "10G", 0);
}
#include <errno.h>
#include <sys/stat.h>
/* (hookshot, linux) NVIDIA's driver keeps no shader cache at all when __GL_SHADER_DISK_CACHE_PATH names a folder that does not exist:
   it neither creates it nor falls back to ~/.cache/nvidia, and every start compiles every pipeline again (a test of 300 pipelines:
   7.9 ms each at the first start and at the second, against 0.06 ms from the cache; driver 620.70). The folder a player or a
   launcher named is made here, before anything loads Vulkan. Mesa makes its own (MESA_SHADER_CACHE_DIR, parents too). Not needed:
   NVIDIA files the cache by the program's file name alone (bin/hookshot), not its folder, bytes or date, nor VkApplicationInfo, so
   an update in place, a folder moved or copied and every Hookshot folder on the PC share one cache (a cache of another driver or
   GPU is the driver's to drop) */
static void driver_cache_folder(void) {
    const char *dir = getenv("__GL_SHADER_DISK_CACHE_PATH");
    if (!dir || !*dir || strlen(dir) >= 4096) return;
    char path[4096];
    strcpy(path, dir);
    for (char *p = path + 1;; p++) {   /* (each parent, then the folder itself: mkdir -p) */
        const char c = *p;
        if (c != '/' && c) continue;
        *p = 0;
        if (mkdir(path, 0700) != 0 && errno != EEXIST) {
            fprintf(stderr, "vk: __GL_SHADER_DISK_CACHE_PATH %s: cannot make %s (%s): NVIDIA's driver keeps no shader cache\n", dir,
                    path, strerror(errno));
            return;
        }
        if (!c) {   /* (a file already at that name counts as made for mkdir, but the driver can't use it) */
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
                fprintf(stderr, "vk: __GL_SHADER_DISK_CACHE_PATH %s: cannot make it, a file has that name: NVIDIA's driver keeps no shader cache\n", dir);
            return;
        }
        *p = '/';
    }
}
/* (hookshot, linux) RADV_FORCE_VRS_CONFIG_FILE dropped before anything loads Vulkan. The Steam Deck's Game Mode sets it for
   Steam and everything it starts, naming a file it writes the Half Rate Shading rate to (/tmp/radv_vrs.<random>, "1x1" when
   off). When that file exists, RADV forces VRS for the device and puts that into every graphics pipeline's key, so nothing
   built without it is found, in the driver's cache or in ours: measured on a Steam Deck OLED (RADV, Mesa 26.2.0-devel), the
   same install compiled its 32,438 noted pipelines at about 20 a second (25-30 minutes) with the variable naming a file, empty
   or "1x1", and loaded them in 22 s without it or with it naming no file. The preparation (the Builder, a first start from the
   desktop) runs without it, so every start from Game Mode compiled again what it built. Dropped only when it names a file that
   exists, which is when RADV reads it; no other driver reads it. RX_VK_HALF_RATE_SHADING=1 keeps it: Steam's Half Rate Shading
   works for Hookshot then (little: RADV leaves a fragment program that reads its position at full rate, and nearly all of
   ours do), and the starts in Game Mode compile their own pipelines. RADV_FORCE_VRS, a rate someone set by hand, is kept.
   The variable is named in HOOKSHOT_DRIVER_ENV_SET for the renderer's driver cache line. A restart (hos_relaunch.c) starts
   again from the first environment and drops it again */
static void driver_env_choose(void) {
    const char *file = getenv("RADV_FORCE_VRS_CONFIG_FILE");
    struct stat st;
    if (!file || !*file || stat(file, &st) != 0) return;
    const char *keep = getenv("RX_VK_HALF_RATE_SHADING");
    if (keep && !strcmp(keep, "1")) {
        snprintf(driver_env_said, sizeof driver_env_said,
                 "vk: RADV_FORCE_VRS_CONFIG_FILE kept (RX_VK_HALF_RATE_SHADING=1): Steam's Half Rate Shading reaches the game, "
                 "and RADV gives every graphics pipeline another key than the preparation's, so they are compiled again");
    } else {
        snprintf(driver_env_said, sizeof driver_env_said,
                 "vk: RADV_FORCE_VRS_CONFIG_FILE=%.300s dropped: with it RADV gives every graphics pipeline another key than the "
                 "preparation's and compiles them all again; Steam's Half Rate Shading has no effect on Hookshot "
                 "(RX_VK_HALF_RATE_SHADING=1 keeps it)", file);
        unsetenv("RADV_FORCE_VRS_CONFIG_FILE");
        setenv("HOOKSHOT_DRIVER_ENV_SET", "RADV_FORCE_VRS_CONFIG_FILE", 1);
    }
    fprintf(stderr, "%s\n", driver_env_said);
}
int main(int argc, char **argv) {
    {   /* (hookshot) the crash window's helper of this run (host/hos_crash_dialog.c): first, so it starts nothing of the game */
        int hos_crash_helper_main(int argc, char **argv);
        const int helper = hos_crash_helper_main(argc, argv);
        if (helper >= 0) return helper;
    }
#ifdef TRACY_ENABLE
    hos_tracy_start();   /* (HOOKSHOT_TRACY: the profiler's client, in the game alone: host/hos_tracy.h) */
#endif
    int hos_display_init(void);
    void hos_display_loop(void);
    hos_game_layout();   /* (the game folder's cache/ and logs/, before anything writes there, --prepare-shaders too: host/game_layout.c) */
    {
        void hos_relaunch_keep_env(void);   /* (host/hos_relaunch.c: whether the game was given a stderr, for a restart) */
        hos_relaunch_keep_env();
    }
    load_hookshot_env();
    hos_profiling_env();   /* (HOS_PROFILE=1, host/profiling.c: after the file, which may set it) */
    hos_options_choose(argc, argv);   /* (before the Discord status reads it, below: host/options_path.c) */
    driver_cache_room();
    driver_cache_folder();
    driver_env_choose();
#ifdef __linux__
    /* (after hookshot_env.txt, which may set RX_VK_RADV_SUBMIT_THREAD, and before hos_display_init's SDL_Init, the first
       thread: its setenv is safe only while this is the one thread. HL_TRACE's dump threads, a constructor's, are the one
       exception, as for load_hookshot_env's own setenv) */
    submit_thread_at_start();
    /* (hookshot) Mesa's Intel compiler (driconf shader_spilling_rate, read when the driver loads, ignored by the others; set
       here, before any thread, not in the Vulkan back end, where a setenv is not safe): when a program does not fit its
       registers it spills some and allocates the whole program again, rounds of one at first and then of (spilled so far /
       rate). Held to 32 lanes an Iris Xe has 32 registers a lane, and the game's large compute programs spill thousands: at
       Mesa 26.2's default abccf81b45c5eb50, which play dispatches, was not built after 20 minutes and 13 GB, at 2 in 32 s and
       1.7 GB; 7a548525c239b91b 531 s and 7.6 GB, at 2 87 s and 4 GB (i9-13900H, 2026-11-14). The programs that do not spill
       are built as before. A value the player set is kept */
    setenv("shader_spilling_rate", "2", 0);
#endif
    game_argc = argc, game_argv = argv;
    int prepare_shaders = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--prepare-shaders")) prepare_shaders = 1;
        else if (!strcmp(argv[i], "--romfs") || !strcmp(argv[i], "--user") || !strcmp(argv[i], "--compile-shaders")) i++;
    }
    /* The builder's preparation worker needs Vulkan, but no SDL display. */
    const int window = prepare_shaders ? 0 : hos_display_init();
    if (window < 0) {
        hos_log_flush();
        return 1;
    }
    if (!prepare_shaders) {   /* (hookshot) the Discord status (discord_rpc.c): only a game run */
        void hos_discord_start(void);
        hos_discord_start();
    }
    HANDLE t = CreateThread(NULL, 64u << 20, game_thread, NULL, 0, NULL);
    if (!t) {
        fprintf(stderr, "cannot start the game's thread\n");
        return 1;
    }
    SetThreadDescription(t, L"Game");
    if (window) hos_display_loop();   /* (does not return: the window's events until the process ends) */
    WaitForSingleObject(t, INFINITE);
    return 0;
}
#endif
