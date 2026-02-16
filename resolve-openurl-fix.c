/*
 * LD_PRELOAD fix for DaVinci Resolve "Open File Location" on Linux
 *
 * Problem: Resolve calls system("xdg-open '<directory>'") but strips the
 * filename, so Dolphin opens the directory without highlighting the file.
 * Also, Resolve's env vars (LD_PRELOAD, LD_LIBRARY_PATH) cause the child
 * xdg-open/dolphin process to fail.
 *
 * Solution:
 * 1. Hook system() to intercept xdg-open calls
 * 2. GOT-patch 6 QFileInfo methods to capture the full file path
 *    before Resolve strips the filename
 * 3. Scan /proc/self/fd and /proc/self/maps as fallback
 * 4. Launch dolphin --select <file> with clean environment
 * 5. Force window focus with xdotool
 *
 * Build: gcc -shared -fPIC -o resolve-openurl-fix.so resolve-openurl-fix.c -ldl \
 *        -Wl,--version-script=resolve-openurl-fix.map -Wall -rdynamic
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <execinfo.h>
#include <link.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


/* ==================== Debug logging ==================== */

static void dbglog(const char *msg)
{
    FILE *f = fopen("/tmp/resolve-openurl-debug.log", "a");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
}

__attribute__((format(printf, 1, 2)))
static void dbglogf(const char *fmt, ...)
{
    FILE *f = fopen("/tmp/resolve-openurl-debug.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void dbg_backtrace(void)
{
    void *frames[32];
    int n = backtrace(frames, 32);
    FILE *f = fopen("/tmp/resolve-openurl-debug.log", "a");
    if (!f) return;
    char **syms = backtrace_symbols(frames, n);
    fprintf(f, "--- BACKTRACE (%d frames) ---\n", n);
    for (int i = 0; i < n; i++)
        fprintf(f, "  [%d] %p %s\n", i, frames[i], syms ? syms[i] : "?");
    fprintf(f, "--- END ---\n");
    free(syms);
    fclose(f);
}


/* ==================== Helpers ==================== */

static void shell_escape(char *buf, size_t bufsz, const char *path)
{
    size_t j = 0;
    for (size_t i = 0; path[i] && j + 4 < bufsz; i++) {
        if (path[i] == '\'') {
            buf[j++] = '\''; buf[j++] = '\\';
            buf[j++] = '\''; buf[j++] = '\'';
        } else {
            buf[j++] = path[i];
        }
    }
    buf[j] = '\0';
}


/* ==================== Thread-local captured file path ==================== */

static __thread char captured_filepath[4096];
static __thread int  captured_valid;


/* ==================== Qt5 internal structures ==================== */

/*
 * Qt5 QArrayData layout (x86-64):
 *   offset 0:  int ref          (atomic refcount, -1 = static/shared null)
 *   offset 4:  int size
 *   offset 8:  uint alloc:31 + capacityReserved:1
 *   offset 12: [4 bytes padding]
 *   offset 16: ptrdiff_t offset (data starts at (char*)this + offset)
 *   sizeof = 24
 *
 * Both QByteArray and QString contain a single pointer: Data *d;
 * constData() is: (const char *)d + d->offset
 * These are INLINE in Qt5 — no exported symbol exists for dlsym.
 */
typedef struct {
    int         ref;
    int         size;
    unsigned    alloc_bits;  /* alloc:31 + capacityReserved:1 */
    int         _pad;
    long        offset;
} Qt5ArrayData;

/* Read the char* data from a QByteArray object on the stack */
static const char *qba_constData(void *qba_stack)
{
    Qt5ArrayData *d = *(Qt5ArrayData **)qba_stack;
    if (!d) return NULL;
    return (const char *)d + d->offset;
}

/* Destroy a QByteArray/QString on the stack (same layout) */
static void qt5_destroy(void *obj_stack)
{
    Qt5ArrayData *d = *(Qt5ArrayData **)obj_stack;
    if (!d) return;
    if (d->ref == -1) return; /* static/shared null — don't touch */
    if (__sync_sub_and_fetch(&d->ref, 1) == 0)
        free(d);
}


/* ==================== Qt helper functions (lazy-resolved) ==================== */

/*
 * Qt5 ABI for non-trivially-copyable returns (QString, QByteArray, QDir):
 *   void func(RetType *result, const ThisType *self)
 */
typedef void (*qt_getter_fn)(void *result, const void *self);

static qt_getter_fn qt_absoluteFilePath = NULL;
static qt_getter_fn qt_toUtf8 = NULL;
static int qt_init_done = 0;

static void init_qt_helpers(void)
{
    if (qt_init_done) return;
    qt_init_done = 1;

    qt_absoluteFilePath = (qt_getter_fn)dlsym(RTLD_DEFAULT,
        "_ZNK9QFileInfo16absoluteFilePathEv");
    qt_toUtf8 = (qt_getter_fn)dlsym(RTLD_DEFAULT,
        "_ZNK7QString6toUtf8Ev");

    dbglogf("Qt: absFilePath=%p toUtf8=%p (constData/dtors=inline)",
        (void *)qt_absoluteFilePath, (void *)qt_toUtf8);
}

/* Convert a QString pointer to a C string. Uses thread-local buffer. */
static const char *qstring_to_cstr(void *qs)
{
    if (!qt_toUtf8) return NULL;

    char qba[16] __attribute__((aligned(8))) = {0};
    qt_toUtf8(qba, qs);

    const char *data = qba_constData(qba);
    static __thread char result[4096];
    if (data) {
        size_t len = strlen(data);
        if (len >= sizeof(result)) len = sizeof(result) - 1;
        memcpy(result, data, len);
        result[len] = '\0';
    } else {
        result[0] = '\0';
    }

    qt5_destroy(qba);
    return result;
}


/* ==================== QFileInfo path capture ==================== */

static __thread int in_qfi_hook;

/*
 * Called from every QFileInfo hook. Calls absoluteFilePath() on the
 * QFileInfo to get the FULL path (with filename) before Resolve strips it.
 */
static void capture_qfi_filepath(const void *qfi, const char *method)
{
    if (in_qfi_hook) return;
    in_qfi_hook = 1;

    init_qt_helpers();
    if (!qt_absoluteFilePath || !qt_toUtf8) {
        in_qfi_hook = 0;
        return;
    }

    char qs[16] __attribute__((aligned(8))) = {0};
    qt_absoluteFilePath(qs, qfi);

    const char *path = qstring_to_cstr(qs);
    qt5_destroy(qs);

    if (path && path[0] == '/') {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            size_t len = strlen(path);
            if (len < sizeof(captured_filepath)) {
                memcpy(captured_filepath, path, len + 1);
                captured_valid = 1;
                dbglogf("QFI CAPTURED [%s]: '%s'", method, path);
            }
        }
    }

    in_qfi_hook = 0;
}


/* ==================== GOT patching engine ==================== */

typedef struct {
    const char *sym;
    void       *hook;
    void      **real;
    int         count;
} got_target_t;

static got_target_t *g_targets;
static int           g_ntargets;

static void got_patch_one(void **entry, got_target_t *t, const char *lib)
{
    if (!*t->real) {
        void *r = dlsym(RTLD_DEFAULT, t->sym);
        *t->real = r ? r : *entry;
    }

    uintptr_t page = (uintptr_t)entry & ~(uintptr_t)0xFFF;
    if (mprotect((void *)page, 0x1000, PROT_READ | PROT_WRITE) != 0) {
        dbglogf("mprotect FAIL [%s] %s: %s", lib, t->sym, strerror(errno));
        return;
    }

    *entry = t->hook;
    t->count++;
    dbglogf("GOT patched [%s]: %s", lib, t->sym);
}

static int got_callback(struct dl_phdr_info *info, size_t sz, void *data)
{
    (void)sz; (void)data;

    int is_main = (info->dlpi_name[0] == '\0');
    int is_resolve = (strstr(info->dlpi_name, "/opt/resolve/") != NULL);
    if (!is_main && !is_resolve) return 0;

    const char *lib = is_main ? "main" : strrchr(info->dlpi_name, '/');
    if (lib && *lib == '/') lib++;
    if (!lib) lib = "?";

    for (int i = 0; i < (int)info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_DYNAMIC) continue;

        ElfW(Dyn) *dyn = (ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
        ElfW(Rela) *rela = NULL;
        size_t relasz = 0;
        ElfW(Sym) *sym = NULL;
        const char *str = NULL;

        for (ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
            switch (d->d_tag) {
                case DT_JMPREL:   rela = (ElfW(Rela) *)d->d_un.d_ptr; break;
                case DT_PLTRELSZ: relasz = d->d_un.d_val; break;
                case DT_SYMTAB:   sym = (ElfW(Sym) *)d->d_un.d_ptr; break;
                case DT_STRTAB:   str = (const char *)d->d_un.d_ptr; break;
            }
        }

        if (!rela || !sym || !str) break;

        size_t n = relasz / sizeof(ElfW(Rela));
        for (size_t j = 0; j < n; j++) {
            uint32_t si = ELF64_R_SYM(rela[j].r_info);
            const char *name = str + sym[si].st_name;

            for (int t = 0; t < g_ntargets; t++) {
                if (strcmp(name, g_targets[t].sym) == 0) {
                    void **got = (void **)(info->dlpi_addr + rela[j].r_offset);
                    got_patch_one(got, &g_targets[t], lib);
                }
            }
        }
        break;
    }
    return 0;
}


/* ==================== PRIMARY HOOK: QDir::cdUp() ==================== */

/*
 * From disassembly of RevealInOSBrowser (at VA 0x391efb0):
 *
 *   QDir dir(filePath);    // construct QDir from FULL file path
 *   dir.cdUp();            // <-- strips filename (navigate to parent)
 *   path = dir.path();     // get parent directory as string
 *
 * We hook cdUp() and capture dir.path() BEFORE cdUp strips the filename.
 * This gives us the full file path (e.g., /path/to/video.mp4).
 */

typedef bool (*qdir_cdUp_fn)(void *self);
static qdir_cdUp_fn real_cdUp = NULL;
static qt_getter_fn fn_qdir_path = NULL;  /* QDir::path() const */

static bool hooked_cdUp(void *self)
{
    if (!in_qfi_hook) {
        in_qfi_hook = 1;

        init_qt_helpers();

        /* Lazily resolve QDir::path() */
        if (!fn_qdir_path)
            fn_qdir_path = (qt_getter_fn)dlsym(RTLD_DEFAULT, "_ZNK4QDir4pathEv");

        if (!fn_qdir_path || !qt_toUtf8) {
            dbglogf("cdUp HOOK: missing fn (qdir_path=%p toUtf8=%p)",
                (void *)fn_qdir_path, (void *)qt_toUtf8);
        } else {
            /* Get the QDir's current path (BEFORE cdUp strips filename) */
            char qs[16] __attribute__((aligned(8))) = {0};
            fn_qdir_path(qs, self);

            const char *path = qstring_to_cstr(qs);
            qt5_destroy(qs);

            if (path && path[0] == '/') {
                struct stat st;
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                    size_t len = strlen(path);
                    if (len < sizeof(captured_filepath)) {
                        memcpy(captured_filepath, path, len + 1);
                        captured_valid = 1;
                        dbglogf("cdUp CAPTURED FILE: '%s'", path);
                    }
                } else {
                    dbglogf("cdUp called (not a file): '%s'", path ? path : "(null)");
                }
            } else {
                dbglogf("cdUp called (no path): ptr=%p", (void *)path);
            }
        }

        in_qfi_hook = 0;
    }

    return real_cdUp(self);
}


/* ==================== QFileInfo hook definitions (backup) ==================== */

/*
 * These are kept as backup hooks in case Resolve uses a different code path.
 * The primary hook is QDir::cdUp() above.
 */

#define DEFINE_QFI_HOOK(name, real_var)                           \
    static qt_getter_fn real_var = NULL;                         \
    static void hooked_##name(void *result, const void *self) {  \
        capture_qfi_filepath(self, #name);                       \
        real_var(result, self);                                   \
    }

DEFINE_QFI_HOOK(absolutePath,  real_absolutePath)
DEFINE_QFI_HOOK(path,          real_path)
DEFINE_QFI_HOOK(absoluteDir,   real_absoluteDir)
DEFINE_QFI_HOOK(dir,           real_dir)
DEFINE_QFI_HOOK(canonicalPath, real_canonicalPath)
DEFINE_QFI_HOOK(fileName,      real_fileName)


/* ==================== File discovery strategies ==================== */

/*
 * Strategy B: Scan /proc/self/fd for open files in the target directory.
 * Returns the file with the highest fd number (most recently opened).
 */
static const char *scan_proc_fd(const char *dir, size_t dirlen)
{
    static __thread char result[4096];
    DIR *d = opendir("/proc/self/fd");
    if (!d) return NULL;

    result[0] = '\0';
    int best_fd = -1;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;

        char lnk[64];
        snprintf(lnk, sizeof(lnk), "/proc/self/fd/%s", ent->d_name);

        char target[4096];
        ssize_t len = readlink(lnk, target, sizeof(target) - 1);
        if (len <= 0) continue;
        target[len] = '\0';

        /* Must be in the target directory (not a subdirectory) */
        if (strncmp(target, dir, dirlen) != 0 || target[dirlen] != '/') continue;
        if (strchr(target + dirlen + 1, '/')) continue;

        /* Must be a regular file, not hidden */
        if (target[dirlen + 1] == '.') continue;
        struct stat st;
        if (stat(target, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        int fd_num = atoi(ent->d_name);
        if (fd_num > best_fd) {
            best_fd = fd_num;
            memcpy(result, target, (size_t)len + 1);
        }

        dbglogf("  fd %s -> '%s'", ent->d_name, target);
    }
    closedir(d);

    return result[0] ? result : NULL;
}

/*
 * Strategy C: Scan /proc/self/maps for memory-mapped files in the directory.
 */
static const char *scan_proc_maps(const char *dir, size_t dirlen)
{
    static __thread char result[4096];
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return NULL;

    result[0] = '\0';
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        char *p = strchr(line, '/');
        if (!p) continue;
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';

        if (strncmp(p, dir, dirlen) != 0 || p[dirlen] != '/') continue;
        if (strchr(p + dirlen + 1, '/')) continue;
        if (p[dirlen + 1] == '.') continue;

        strncpy(result, p, sizeof(result) - 1);
        result[sizeof(result) - 1] = '\0';
        dbglogf("  maps: '%s'", result);
        break;
    }
    fclose(f);

    return result[0] ? result : NULL;
}


/* ==================== Launch file manager ==================== */

/*
 * Uses D-Bus org.freedesktop.FileManager1.ShowItems as primary method
 * (the standard used by Firefox, Chromium, VS Code for "Show in Folder").
 * Falls back to dolphin --select, then plain dolphin.
 */
static void launch_file_manager(const char *path, int select_file)
{
    char escaped[4096];
    shell_escape(escaped, sizeof(escaped), path);

    char cmd[8192];

    /*
     * Use dolphin directly — D-Bus ShowItems silently fails when Dolphin
     * isn't running (D-Bus auto-activation returns success but Dolphin
     * drops the request before it finishes initializing).
     * dolphin --select always works: starts Dolphin if needed, highlights file.
     */
    if (select_file) {
        snprintf(cmd, sizeof(cmd),
            "env -u LD_PRELOAD -u LD_LIBRARY_PATH "
            "-u QT_PLUGIN_PATH -u QT_QPA_PLATFORM_PLUGIN_PATH "
            "dolphin --select '%s' >>/tmp/resolve-openurl-debug.log 2>&1",
            escaped);
    } else {
        snprintf(cmd, sizeof(cmd),
            "env -u LD_PRELOAD -u LD_LIBRARY_PATH "
            "-u QT_PLUGIN_PATH -u QT_QPA_PLATFORM_PLUGIN_PATH "
            "dolphin '%s' >>/tmp/resolve-openurl-debug.log 2>&1",
            escaped);
    }

    dbglogf("launch: %s '%s'", select_file ? "ShowItems" : "ShowFolders", path);

    /* Double-fork to avoid zombie processes */
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            for (int fd = 3; fd < 256; fd++) close(fd);
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) {
        int e = errno;
        waitpid(pid, NULL, 0);
        errno = e;
    }
}


/* ==================== HOOK: system() ==================== */

int __hook_system(const char *command);
__asm__(".symver __hook_system, system@@GLIBC_2.2.5");

int __hook_system(const char *command)
{
    int (*real)(const char *) = dlsym(RTLD_NEXT, "system");
    if (!real) return -1;
    if (!command) return real(command);

    /* Only intercept xdg-open calls */
    const char *xdg = strstr(command, "xdg-open");
    if (!xdg) return real(command);

    dbglogf("INTERCEPTED: %.400s", command);
    dbg_backtrace();

    /* Extract path from: xdg-open 'path' or xdg-open "path" or xdg-open path */
    const char *a = xdg + 8;
    while (*a == ' ') a++;

    char path[4096] = "";
    if (*a == '\'') {
        const char *s = a + 1;
        const char *e = command + strlen(command);
        while (e > s && (e[-1] == ' ' || e[-1] == '&' || e[-1] == '\n')) e--;
        if (e > s && e[-1] == '\'') e--;
        else { const char *q = strrchr(s, '\''); if (q) e = q; }
        if (e > s && (size_t)(e - s) < sizeof(path)) {
            memcpy(path, s, (size_t)(e - s));
            path[e - s] = '\0';
        }
    } else if (*a == '"') {
        const char *s = a + 1, *e = strchr(s, '"');
        if (e && (size_t)(e - s) < sizeof(path)) {
            memcpy(path, s, (size_t)(e - s));
            path[e - s] = '\0';
        }
    } else if (*a && *a != '&') {
        const char *s = a, *e = strpbrk(s, " &\n\t");
        if (!e) e = s + strlen(s);
        if ((size_t)(e - s) < sizeof(path)) {
            memcpy(path, s, (size_t)(e - s));
            path[e - s] = '\0';
        }
    }

    /* Handle file:// prefix */
    if (strncmp(path, "file://", 7) == 0)
        memmove(path, path + 7, strlen(path + 7) + 1);

    if (path[0] != '/') {
        dbglog("No valid path, passthrough");
        return real(command);
    }

    dbglogf("Path: '%s'", path);

    struct stat st;
    if (stat(path, &st) != 0) {
        dbglog("Path missing, passthrough");
        return real(command);
    }

    /* Case 1: Already a file (not expected, but handle it) */
    if (S_ISREG(st.st_mode)) {
        dbglog("Path is FILE -> dolphin --select");
        launch_file_manager(path, 1);
        return 0;
    }

    if (!S_ISDIR(st.st_mode)) return real(command);

    /* Case 2: Directory — try to find the actual file */
    dbglog("Path is DIRECTORY -> searching for file...");

    /* Normalize: remove trailing slashes */
    size_t plen = strlen(path);
    while (plen > 1 && path[plen - 1] == '/') path[--plen] = '\0';

    /* Strategy A: Use file path captured by QFileInfo GOT hooks */
    if (captured_valid && captured_filepath[0]) {
        size_t clen = strlen(captured_filepath);
        if (clen > plen + 1 &&
            strncmp(captured_filepath, path, plen) == 0 &&
            captured_filepath[plen] == '/')
        {
            struct stat cst;
            if (stat(captured_filepath, &cst) == 0 && S_ISREG(cst.st_mode)) {
                dbglogf("FOUND [QFI capture]: '%s'", captured_filepath);
                launch_file_manager(captured_filepath, 1);
                captured_valid = 0;
                return 0;
            }
        }
        captured_valid = 0;
    }

    /* Strategy B: Scan /proc/self/fd for open files in this directory */
    const char *found = scan_proc_fd(path, plen);
    if (found) {
        dbglogf("FOUND [fd scan]: '%s'", found);
        launch_file_manager(found, 1);
        return 0;
    }

    /* Strategy C: Scan /proc/self/maps for memory-mapped files */
    found = scan_proc_maps(path, plen);
    if (found) {
        dbglogf("FOUND [maps scan]: '%s'", found);
        launch_file_manager(found, 1);
        return 0;
    }

    /* Fallback: Open the directory without file selection */
    dbglog("No file found -> opening directory");
    launch_file_manager(path, 0);
    return 0;
}


/* ==================== Constructor ==================== */

__attribute__((constructor))
static void init(void)
{
    dbglog("=== resolve-openurl-fix.so loaded ===");

    /*
     * PRIMARY: QDir::cdUp() — the EXACT function Resolve uses to strip
     * the filename from the path (confirmed via binary disassembly).
     *
     * BACKUP: 6 QFileInfo methods in case a different code path is used.
     */
    static got_target_t targets[] = {
        /* PRIMARY TARGET — QDir::cdUp() */
        { "_ZN4QDir4cdUpEv",                (void *)hooked_cdUp,
          (void **)&real_cdUp, 0 },
        /* Backup QFileInfo targets */
        { "_ZNK9QFileInfo12absolutePathEv",  (void *)hooked_absolutePath,
          (void **)&real_absolutePath, 0 },
        { "_ZNK9QFileInfo4pathEv",           (void *)hooked_path,
          (void **)&real_path, 0 },
        { "_ZNK9QFileInfo11absoluteDirEv",   (void *)hooked_absoluteDir,
          (void **)&real_absoluteDir, 0 },
        { "_ZNK9QFileInfo3dirEv",            (void *)hooked_dir,
          (void **)&real_dir, 0 },
        { "_ZNK9QFileInfo13canonicalPathEv", (void *)hooked_canonicalPath,
          (void **)&real_canonicalPath, 0 },
        { "_ZNK9QFileInfo8fileNameEv",       (void *)hooked_fileName,
          (void **)&real_fileName, 0 },
    };

    g_targets = targets;
    g_ntargets = (int)(sizeof(targets) / sizeof(targets[0]));

    dl_iterate_phdr(got_callback, NULL);

    dbglogf("GOT: cdUp=%d | absPath=%d path=%d absDir=%d dir=%d canPath=%d fileName=%d",
        targets[0].count,
        targets[1].count, targets[2].count, targets[3].count,
        targets[4].count, targets[5].count, targets[6].count);
}
