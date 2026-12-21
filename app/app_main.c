/* iOS proof of concept: the app around bb-probe. SDL3 runs the iOS application;
 * the runtime (src/probe.c, compiled with -Dmain=bb_probe_main) runs on its own thread with the
 * files the Mac prepared, all in the app's Documents folder (shared with Finder and Files):
 *   game/                 the game folder (CUSA03173 with 1.09 merged): the runtime prepares its
 *                         executable and links its system modules here, in memory (`-`)
 *   patches.bin           from run.sh on the Mac (runtime out/)
 *   boot-linked.bin, content.bin   from the Mac too, only with BB_IOS_PREPARE=0
 *   user/                 saves (created when missing)
 *   bb-ios.log            the runtime's output
 * Milestone P1: --cpu-only, nothing drawn. The recompiled library is the app's
 * Frameworks/librecomp.dylib; with no JIT on iOS the rest of the game's code is interpreted. */
#include <SDL3/SDL.h>
#ifdef BB_IOS_IN_LAUNCHER
#define SDL_MAIN_HANDLED /* the launcher's app (Tauri) owns main: only SDL_SetMainReady */
#endif
#include <SDL3/SDL_main.h>

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <malloc/malloc.h>
/* In libSystem on iOS too, but not in the iOS SDK headers. */
int proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t buffersize);
#include <errno.h>
#include <execinfo.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <mach/mach.h>
#if defined(__aarch64__)
#include <mach/arm/thread_status.h>
#endif
#include <os/proc.h>
#include <stdint.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* A test switch: set and not "0" or empty (devicectl keeps an app's earlier launch variables). */
static int switch_on(const char *name) { const char *v = getenv(name); return v && *v && *v != '0'; }

int bb_probe_main(int argc, char **argv);
int bb_patches_scaled_sizes(const char *settings, int render[2], int output[2]);
void bb_ios_metal_test(unsigned mib); /* metal_test.m */

/* Before anything else allocates (and before platform.c reserves the guest ranges, priority
 * 101): the largest fixed reservation from 0x7000000000, i.e. where the free block ends. */
static uint64_t early_free_end;
/* After platform.c reserved the guest ranges (priority 101): the largest malloc left. */
__attribute__((constructor(102))) static void largest_malloc(void) {
    size_t lo = 0, hi = (size_t)8 << 30;
    while (hi - lo > (1 << 20)) {
        const size_t mid = lo + (hi - lo) / 2;
        void *p = malloc(mid);
        if (p) { free(p); lo = mid; } else hi = mid;
    }
    printf("iOS PoC: after the guest reservation the largest malloc is %.0f MiB\n", (double)lo / (1 << 20));
}

/* The log's pipe, file and console (the first initializer sets them before its thread reads). */
static volatile int tee_fds[3] = {-1, -1, -1};
static void *tee_log(void *unused) {
    (void)unused;
    pthread_setname_np("bb:TeeLog");
    while (tee_fds[0] < 0) usleep(1000);
    char buffer[16384];
    for (;;) {
        const ssize_t n = read(tee_fds[0], buffer, sizeof(buffer));
        if (n <= 0) break;
        write(tee_fds[1], buffer, (size_t)n);
        write(tee_fds[2], buffer, (size_t)n);
    }
    return NULL;
}

/* The log's pipe, its file and the original console (the first initializer opens them). */
static int pipe_fds[2] = {-1, -1}, log_fd = -1, console_fd = -1;
/* stdout through the pipe (file and console), stderr straight into the file. */
static void attach_log(void) {
    if (log_fd < 0 || pipe_fds[1] < 0) return;
    dup2(pipe_fds[1], 1);
    /* stderr straight into the file: the runtime's fault report is written there and then
     * _exit(1) ends the tee thread, so through the pipe it was lost. */
    dup2(log_fd, 2);
}

/* Before the app exits: what is still in the log's pipe reaches the file and the console (exit
 * ends the tee thread with it, and a runtime that stops at once left an empty log). At most 2 s. */
static void drain_log(void) {
    fflush(NULL);
    for (int waited = 0; tee_fds[0] >= 0 && waited < 200; ++waited) {
        int pending = 0;
        if (ioctl(tee_fds[0], FIONREAD, &pending) || pending <= 0) break;
        usleep(10000);
    }
    usleep(50000); /* the tee thread's last write */
}

/* Any exit: where it came from, into the log (exit(1) with nothing logged before it). */
static void exit_backtrace(void) {
    void *frames[64];
    const int count = backtrace(frames, 64);
    dprintf(2, "iOS PoC: exit; backtrace:\n");
    backtrace_symbols_fd(frames, count, 2);
    drain_log();
}

/* The low address space (from the app's own image to the shared cache, where the host's
 * allocations go): its largest free gap, what uses it by memory tag (1-11 malloc, 21 IOKit,
 * 30 stacks, 33 dylibs, 63 JavaScriptCore; 0 untagged: mapped files and plain mmap), and the memory
 * left under the app's limit, to fd 2 (the log file): at the game's start and at an abort. */
typedef struct { vm_size_t largest, used, by_tag[256]; } Room;
static void measure_room(Room *room) {
    const vm_address_t shared_cache = (vm_address_t)0x180000000;
    vm_address_t at = (vm_address_t)1 << 32, previous_end = 0;
    vm_size_t largest = 0, used = 0, *by_tag = room->by_tag;
    memset(room, 0, sizeof(*room));
    for (;;) {
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        const int found = vm_region_recurse_64(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &count) == KERN_SUCCESS;
        if (!found || at >= shared_cache) {
            if (previous_end && shared_cache > previous_end && shared_cache - previous_end > largest) largest = shared_cache - previous_end;
            break;
        }
        /* From the first region on (the app's image): below it is the zero page's edge. */
        if (previous_end && at > previous_end && at - previous_end > largest) largest = at - previous_end;
        const vm_address_t end = at + size < shared_cache ? at + size : shared_cache;
        by_tag[info.user_tag & 255] += end - at;
        used += end - at;
        previous_end = end;
        at += size;
    }
    room->largest = largest, room->used = used;
}
static void print_room(const char *when, const Room *room) {
    dprintf(2, "iOS PoC: room %s: largest free gap %lu MiB, %lu MiB used below the shared cache, %lu MiB left under the memory limit; by tag:",
            when, (unsigned long)(room->largest >> 20), (unsigned long)(room->used >> 20), (unsigned long)(os_proc_available_memory() >> 20));
    for (int tag = 0; tag < 256; ++tag)
        if (room->by_tag[tag] >= ((vm_size_t)8 << 20)) dprintf(2, " %d=%lu", tag, (unsigned long)(room->by_tag[tag] >> 20));
    dprintf(2, " MiB\n");
}
static void report_room(const char *when) {
    static Room room; /* static: also called from the abort handler, on a small stack */
    measure_room(&room);
    print_room(when, &room);
}

/* An abort before main (an initializer): its backtrace into the log. */
static void abort_backtrace(int signal) {
    void *frames[64];
    const int count = backtrace(frames, 64);
    report_room("at the abort");
    dprintf(2, "iOS PoC: signal %d; backtrace:\n", signal);
    backtrace_symbols_fd(frames, count, 2);
    _exit(128 + signal);
}

__attribute__((constructor(100))) static void measure_free_block(void) {
    /* The log first, before every other initializer: messages from those (libc++'s "terminating
     * due to ...") go to stderr. */
    const char *home = getenv("HOME");
    char log[1100], prev_log[1100];
    snprintf(log, sizeof(log), "%s/Documents/bb-ios.log", home ? home : ".");
    snprintf(prev_log, sizeof(prev_log), "%s/Documents/bb-ios.prev.log", home ? home : ".");
    /* Preserve a real gameplay session log when reopening the launcher (which only writes ~160 B). */
    struct stat st;
    if (stat(log, &st) == 0 && st.st_size > 1024) {
        rename(log, prev_log);
    }
    /* Into the log file and to the original console too (devicectl ... --console streams it). */
    log_fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    console_fd = dup(2);
    if (log_fd >= 0 && console_fd >= 0 && !pipe(pipe_fds)) {
        attach_log();
        setvbuf(stdout, NULL, _IOLBF, 0);
        pthread_t tee;
        if (!pthread_create(&tee, NULL, tee_log, NULL)) pthread_detach(tee);
        tee_fds[0] = pipe_fds[0]; tee_fds[1] = log_fd; tee_fds[2] = console_fd;
    }
    printf("iOS PoC: log open (first initializer)\n");
    signal(SIGABRT, abort_backtrace);
    atexit(exit_backtrace);
    /* The GPU library's paths are made by a static initializer (path_util.cpp: its user folders
     * under BB_GPU_USER_DIR, else under the working directory, "/" before main): set before it. */
    char user[1100];
    snprintf(user, sizeof(user), "%s/Documents/user", home ? home : ".");
    mkdir(user, 0755);
    setenv("BB_GPU_USER_DIR", user, 0);
    for (uint64_t size = UINT64_C(8) << 30; size >= (UINT64_C(256) << 20); size -= UINT64_C(64) << 20) {
        vm_address_t start = (vm_address_t)UINT64_C(0x7000000000);
        if (vm_allocate(mach_task_self(), &start, size, VM_FLAGS_FIXED) == KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), start, size);
            early_free_end = UINT64_C(0x7000000000) + size;
            return;
        }
    }
}

#ifdef BB_IOS_IN_LAUNCHER
#include <libgen.h>
#include <mach-o/dyld.h>
/* The recompiled library (about 350 MB) needs one gap of its size in the address space. Inside
 * the launcher, Play comes after its web view and the rest of the app have used the large gaps
 * (mmap failed with ENOMEM), so it is loaded here, when the app loads; start() then finds it
 * loaded. Its pages are mapped from the file, so an unused library costs little memory. */
/* WebKit's allocators reserve address space in the app's own process: 256 MiB tagged 53 (bmalloc)
 * and 256-512 MiB tagged 63 (JavaScriptCore) at Play, of the ~2 GiB the game's start also needs.
 * The system allocator instead (Malloc=1) and no Gigacage: set before the web view is made.
 * BB_IOS_WEBKIT_HEAP=1 leaves WebKit's own (comparisons). */
__attribute__((constructor(100))) static void small_webkit_heap(void) {
    if (switch_on("BB_IOS_WEBKIT_HEAP")) return;
    setenv("Malloc", "1", 0);
    setenv("GIGACAGE_ENABLED", "no", 0);
}
__attribute__((constructor(103))) static void load_recompiled_library(void) {
    char executable[1024];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size)) return;
    char library[1100];
    snprintf(library, sizeof(library), "%s/Frameworks/librecomp.dylib", dirname(executable));
    if (access(library, R_OK)) return;
    if (dlopen(library, RTLD_NOW | RTLD_LOCAL)) printf("iOS PoC: recompiled library loaded when the app loaded\n");
    else printf("iOS PoC: loading the recompiled library failed: %s\n", dlerror());
}

#endif

/* Which parts of the address space iOS lets this app reserve (the guest layout must fit there):
 * a 1 GiB fixed reservation tried every 8 GiB up to 1 TiB, then released. */
static void report_address_space(void) {
    printf("iOS PoC: address space probe (1 GiB at each 8 GiB step):\n");
    for (uint64_t at = UINT64_C(8) << 30; at < (UINT64_C(1) << 40); at += UINT64_C(8) << 30) {
        vm_address_t address = (vm_address_t)at;
        kern_return_t result = vm_allocate(mach_task_self(), &address, UINT64_C(1) << 30, VM_FLAGS_FIXED);
        printf("  %#llx: %s\n", (unsigned long long)at, result == KERN_SUCCESS ? "ok" : mach_error_string(result));
        if (result == KERN_SUCCESS) vm_deallocate(mach_task_self(), address, UINT64_C(1) << 30);
    }
    /* The map itself: every region up to the end of the address space, and the free gaps. */
    printf("iOS PoC: regions (start-end size prot/max tag):\n");
    vm_address_t at = 0, previous_end = 0;
    for (;;) {
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS) break;
        if (at > previous_end && at - previous_end >= (UINT64_C(256) << 20))
            printf("  free %#llx-%#llx (%.1f GiB)\n", (unsigned long long)previous_end, (unsigned long long)at, (double)(at - previous_end) / (1 << 30));
        if (size >= (UINT64_C(256) << 20))
            printf("  %#llx-%#llx %.1f GiB prot %d/%d tag %u\n", (unsigned long long)at, (unsigned long long)(at + size),
                   (double)size / (1 << 30), info.protection, info.max_protection, info.user_tag);
        previous_end = at + size;
        at += size;
    }
    printf("  end of the map at %#llx\n", (unsigned long long)previous_end);
    printf("iOS PoC: at start the free block from 0x7000000000 ends at %#llx (%.2f GiB)\n", (unsigned long long)early_free_end,
           early_free_end ? (double)(early_free_end - UINT64_C(0x7000000000)) / (1 << 30) : 0.0);
    printf("iOS PoC: memory available to this app before it is stopped: %.2f GiB\n", (double)os_proc_available_memory() / (1 << 30));
    fflush(stdout);
}

/* BB_IOS_FILE_TEST=MiB: does memory backed by a mapped file count against the app's memory
 * limit? Maps an unlinked temporary file of that size, writes every page and logs the memory
 * still available after each 256 MiB. */
static void file_memory_test(unsigned mib) {
    const char *tmp = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/bb-file-test", tmp ? tmp : "/tmp");
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { printf("file test: open: %s\n", strerror(errno)); return; }
    unlink(path);
    uint64_t size = (uint64_t)mib << 20;
    if (ftruncate(fd, (off_t)size)) { printf("file test: ftruncate: %s\n", strerror(errno)); return; }
    unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { printf("file test: mmap: %s\n", strerror(errno)); return; }
    printf("file test: %u MiB mapped at %p; available %.2f GiB\n", mib, (void *)p, (double)os_proc_available_memory() / (1 << 30));
    fflush(stdout);
    for (uint64_t at = 0; at < size; at += 16384) {
        p[at] = 1;
        if ((at + 16384) % (UINT64_C(256) << 20) == 0) {
            printf("file test: %llu MiB written, available %.2f GiB\n", (unsigned long long)((at + 16384) >> 20),
                   (double)os_proc_available_memory() / (1 << 30));
            fflush(stdout);
        }
    }
    printf("file test: done, all %u MiB written and kept mapped\n", mib);
    fflush(stdout);
}

/* BB_IOS_GUARD_TEST=1: can this app release part of the 384 GiB guard reservation
 * (VM_MEMORY_GUARD, 0x1000000000-0x7000000000) and allocate there? */
static void guard_test(void) {
    const vm_address_t at = UINT64_C(0x2000000000);
    const vm_size_t size = UINT64_C(16) << 30;
    kern_return_t freed = vm_deallocate(mach_task_self(), at, size);
    printf("guard test: vm_deallocate 16 GiB at %#llx: %s\n", (unsigned long long)at, mach_error_string(freed));
    vm_address_t address = at;
    kern_return_t made = vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED);
    printf("guard test: vm_allocate there: %s\n", mach_error_string(made));
    void *p = mmap((void *)at, UINT64_C(1) << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    printf("guard test: mmap MAP_FIXED 1 GiB there: %s\n", p == MAP_FAILED ? strerror(errno) : "ok");
    if (p != MAP_FAILED) { ((volatile unsigned char *)p)[0] = 1; printf("guard test: written\n"); }
    fflush(stdout);
}

/* Periodically reports the address space in use outside the game's ranges, by memory tag,
 * the largest free gap, and busiest threads. Runs at background QoS (E-cores) so it never
 * preempts frame threads. Interval: BB_ADDRMON_SEC (0 disables; default 30s under BB_IOS_TEST=1,
 * 60s in dev, disabled in BB_IOS_PROD). */
static void *address_space_report(void *unused) {
    (void)unused;
    pthread_setname_np("bb:AddrMon");
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
    int interval = 0;
    const char *env = getenv("BB_ADDRMON_SEC");
    if (env && *env) {
        interval = atoi(env);
    } else {
#ifdef BB_IOS_PROD
        interval = 0;
#else
        interval = switch_on("BB_IOS_TEST") ? 30 : 60;
#endif
    }
    if (interval <= 0) return NULL;
    for (;;) {
        sleep((unsigned)interval);
        uint64_t by_tag[256] = {0}, used = 0, largest_gap = 0, previous_end = UINT64_C(0x100000000);
        struct { uint64_t start, size; unsigned tag; } top[8] = {{0}};
        vm_address_t at = 0;
        for (;;) {
            vm_size_t size = 0;
            natural_t depth = 0;
            vm_region_submap_info_data_64_t info;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
            if (vm_region_recurse_64(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS) break;
            if (at >= UINT64_C(0x180000000) && at < UINT64_C(0x1000000000)) { previous_end = at + size; at += size; continue; } /* shared cache */
            if (at >= UINT64_C(0x1000000000)) break; /* the guard and the game's ranges */
            if (at < UINT64_C(0x180000000)) {
                for (int i = 0; i < 8; ++i)
                    if (size > top[i].size) {
                        memmove(&top[i + 1], &top[i], (7 - i) * sizeof(top[0]));
                        top[i].start = at; top[i].size = size; top[i].tag = info.user_tag;
                        break;
                    }
            }
            if (at > previous_end && at - previous_end > largest_gap) largest_gap = at - previous_end;
            by_tag[info.user_tag & 255] += size;
            used += size;
            previous_end = at + size;
            at += size;
        }
        printf("Address space: %.0f MiB used below the shared cache, largest free gap %.0f MiB; by tag:", (double)used / (1 << 20),
               (double)largest_gap / (1 << 20));
        for (int tag = 0; tag < 256; ++tag)
            if (by_tag[tag] >= (UINT64_C(16) << 20)) printf(" %d=%.0f", tag, (double)by_tag[tag] / (1 << 20));
        printf(" MiB\n");
        /* The busiest threads (CPU use as Mach reports it, 100% = one core) with their names. */
        thread_act_array_t threads;
        mach_msg_type_number_t thread_count = 0;
        if (task_threads(mach_task_self(), &threads, &thread_count) == KERN_SUCCESS) {
            struct { double use; char name[64]; } busy[10] = {{0}};
            double total = 0;
            for (mach_msg_type_number_t t = 0; t < thread_count; ++t) {
                thread_extended_info_data_t info;
                mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
                if (thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
                    const double use = info.pth_cpu_usage / 10.0;
                    total += use;
                    for (int i = 0; i < 10; ++i)
                        if (use > busy[i].use) {
                            memmove(&busy[i + 1], &busy[i], (9 - i) * sizeof(busy[0]));
                            busy[i].use = use;
                            const int is_tokio = strncmp(info.pth_name, "tokio-rt-worker", 15) == 0;
                            if (info.pth_name[0] && !(is_tokio && use >= 2.0)) {
                                snprintf(busy[i].name, sizeof(busy[i].name), "%s", info.pth_name);
                            } else {
#if defined(__aarch64__)
                                arm_thread_state64_t st;
                                mach_msg_type_number_t st_count = ARM_THREAD_STATE64_COUNT;
                                if (use >= 1.0 && thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &st_count) == KERN_SUCCESS) {
                                    const uint64_t pc = (uint64_t)arm_thread_state64_get_pc(st);
                                    Dl_info dl;
                                    memset(&dl, 0, sizeof(dl));
                                    const char *prefix = is_tokio ? "tokio-rt-worker" : "?";
                                    if (dladdr((void *)(uintptr_t)pc, &dl) && dl.dli_fname) {
                                        const char *slash = strrchr(dl.dli_fname, '/');
                                        const char *img = slash ? slash + 1 : dl.dli_fname;
                                        if (dl.dli_sname) {
                                            snprintf(busy[i].name, sizeof(busy[i].name), "%s:%s@%s", prefix, dl.dli_sname, img);
                                        } else {
                                            snprintf(busy[i].name, sizeof(busy[i].name), "%s:%s+%#lx", prefix, img,
                                                     (unsigned long)(pc - (uint64_t)(uintptr_t)dl.dli_fbase));
                                        }
                                    } else {
                                        snprintf(busy[i].name, sizeof(busy[i].name), "%s:%#llx", prefix, (unsigned long long)pc);
                                    }
                                } else {
                                    snprintf(busy[i].name, sizeof(busy[i].name), "%s", info.pth_name);
                                }
#else
                                snprintf(busy[i].name, sizeof(busy[i].name), "%s", info.pth_name);
#endif
                            }
                            break;
                        }
                }
                mach_port_deallocate(mach_task_self(), threads[t]);
            }
            vm_deallocate(mach_task_self(), (vm_address_t)threads, thread_count * sizeof(*threads));
            printf("Threads: %u, %.0f%% CPU in all; busiest:", thread_count, total);
            for (int i = 0; i < 10 && busy[i].use >= 1.0; ++i) printf(" [%s] %.0f%%", busy[i].name[0] ? busy[i].name : "?", busy[i].use);
            printf("\n");
        }
        for (int i = 0; i < 8 && top[i].size; ++i) {
            char name[1024] = "";
            proc_regionfilename(getpid(), top[i].start, name, sizeof(name));
            printf("  %#llx %.0f MiB tag %u %s\n", (unsigned long long)top[i].start, (double)top[i].size / (1 << 20), top[i].tag, name);
        }
        fflush(stdout);
    }
    return NULL;
}

static char documents[1024];

static void *run_game(void *unused) {
    (void)unused;
    char boot[1100], content[1100], patches[1100], game[1100], user[1100];
    snprintf(boot, sizeof(boot), "%s/boot-linked.bin", documents);
    snprintf(content, sizeof(content), "%s/content.bin", documents);
    snprintf(patches, sizeof(patches), "%s/patches.bin", documents);
    snprintf(game, sizeof(game), "%s/game", documents);
    /* BB_IOS_SAVE=mac-save: the Mac save copied to Documents/mac-save; otherwise Documents/user. */
    const char *save = getenv("BB_IOS_SAVE");
    snprintf(user, sizeof(user), "%s/%s", documents, save && *save && strcmp(save, "0") ? save : "user");
    mkdir(user, 0755);
    const char *timeout = getenv("BB_IOS_TIMEOUT");
    const int cpu_only = switch_on("BB_IOS_CPU_ONLY");
    /* The executable prepared on the phone from game/ (the runtime's `-`), unless BB_IOS_PREPARE=0:
     * then the files the Mac prepared. */
    const char *prepare = getenv("BB_IOS_PREPARE");
    const int on_phone = !(prepare && !strcmp(prepare, "0"));
    char *argv[16];
    int n = 0;
    argv[n++] = "bb-probe";
    argv[n++] = on_phone ? "-" : boot;
    if (!on_phone) argv[n++] = "--content-profile", argv[n++] = content;
#ifdef BB_IOS_IN_LAUNCHER
    /* The game builds its patches at start (the runtime's `--patches -`) from the app's
     * patches/Bloodborne.xml and the launcher's bbport.ini and patch folder. */
    {
        const char *base = SDL_GetBasePath();
        char xml[1100];
        snprintf(xml, sizeof(xml), "%spatches/Bloodborne.xml", base ? base : "");
        setenv("BB_PATCHES_XML", xml, 0);
        snprintf(patches, sizeof(patches), "-");
    }
#endif
    argv[n++] = "--patches", argv[n++] = patches, argv[n++] = "--app0", argv[n++] = game;
    argv[n++] = "--user", argv[n++] = user, argv[n++] = "--timeout", argv[n++] = (char *)(timeout ? timeout : "0");
    if (cpu_only) argv[n++] = "--cpu-only";
    argv[n] = NULL;
    printf("iOS PoC: starting the runtime (%s; the executable %s)\n", cpu_only ? "CPU only" : "Metal",
           on_phone ? "prepared here" : "the Mac prepared");
    int argc = 0;
    while (argv[argc]) ++argc;
    int code = bb_probe_main(argc, argv);
    printf("iOS PoC: the runtime returned %d\n", code);
    drain_log();
    exit(code);
}

#ifdef BB_IOS_IN_LAUNCHER
void bb_ios_screen_pixels(int *width, int *height); /* orientation.m */
int bb_ios_is_large_display(void);                  /* orientation.m */
/* The game's output on the iPhone: the launcher's choice (bbport.ini output_res and
 * aspect_ratio, its Graphics page), 360..1440 lines tall (default 540 until higher resolutions are
 * verified on-device), at the screen's own ratio for auto (e.g. unfolded Duo 1.43:1 -> 772x540),
 * else at the chosen ratio. bbport.ini gets that output, so the camera and the HUD follow it (the
 * launcher writes the file again at every Play). OUT: "WxH". */
static void ios_output(const char *config, char *out, size_t out_size) {
    char text[16384] = "", aspect[16] = "";
    int chosen_height = 0;
    size_t length = 0;
    FILE *f = fopen(config, "r");
    if (f) {
        length = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
    }
    text[length] = 0;
    for (char *line = text; line && *line;) {
        if (!strncmp(line, "aspect_ratio=", 13)) sscanf(line + 13, "%15[^\r\n]", aspect);
        if (!strncmp(line, "output_res=", 11)) sscanf(line + 11, "%*dx%d", &chosen_height);
        line = strchr(line, '\n');
        if (line) ++line;
    }
    int screen_w = 0, screen_h = 0;
    bb_ios_screen_pixels(&screen_w, &screen_h);
    double ratio = screen_h > 0 ? (double)screen_w / screen_h : 16.0 / 9.0;
    const int screen_ratio = !*aspect || !strcmp(aspect, "auto");
    if (!strcmp(aspect, "4:3")) ratio = 4.0 / 3.0;
    else if (!strcmp(aspect, "16:9")) ratio = 16.0 / 9.0;
    else if (!strcmp(aspect, "16:10")) ratio = 16.0 / 10.0;
    else if (!strcmp(aspect, "21:9")) ratio = 64.0 / 27.0;
    else if (!strcmp(aspect, "32:9")) ratio = 32.0 / 9.0;
    const int height = chosen_height >= 360 && chosen_height <= 1440 ? chosen_height : 540;
    const int width = (int)(height * ratio / 2.0 + 0.5) * 2;
    snprintf(out, out_size, "%dx%d", width, height);
    /* bbport.ini with that output (through a temporary file, so a crash keeps the old one). */
    char temp[1200];
    snprintf(temp, sizeof(temp), "%s.ios", config);
    FILE *w = fopen(temp, "w");
    if (!w) return;
    for (char *line = text; line && *line;) {
        char *end = strchr(line, '\n');
        const size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        if (strncmp(line, "output_res=", 11) && !(screen_ratio && !strncmp(line, "aspect_ratio=", 13))) fwrite(line, 1, n, w);
        line = end ? end + 1 : NULL;
    }
    fprintf(w, "output_res=%s\n", out);
    if (screen_ratio) fputs("aspect_ratio=auto\n", w);
    if (fclose(w) == 0) rename(temp, config);
    printf("iOS PoC: output %s (%s, the screen %dx%d)\n", out, screen_ratio ? "the screen's ratio" : aspect, screen_w, screen_h);
}
#endif

/* Sets up and runs the game; returns only if it could not start (as main's exit code). */
static int start(const char *data_dir) {
    snprintf(documents, sizeof(documents), "%s", data_dir);
    if (chdir(documents)) return 1;
    /* The recompiled library inside the app; the translator's JIT is compiled out on iOS. */
    const char *base = SDL_GetBasePath();
    char library[1100];
    snprintf(library, sizeof(library), "%sFrameworks/librecomp.dylib", base ? base : "");
    if (!access(library, R_OK)) {
        setenv("BB_RECOMP_LIB", library, 0);
        /* Loaded now, while the address space still has a gap of its size (about 400 MB): the
         * renderer's allocations take the gaps later. The runtime's own dlopen finds it loaded. */
        if (!dlopen(library, RTLD_NOW | RTLD_LOCAL)) printf("iOS PoC: early dlopen failed: %s\n", dlerror());
    }
    /* No extra direct memory past the PS4's 5056 MiB: it would cost address space (platform.h). */
    setenv("BB_DMEM_EXTRA_MB", "0", 0);
    /* Reduced direct memory (4608 MiB; Bloodborne allocates 4589.1 MiB at startup) paired with
     * BB_POOL_OVERLAP_MB=64 cuts Metal guest-pool usage by 896 MiB (verified on Mac A/B at
     * identical 60.0 FPS and visuals). Paid team enables increased-memory-limit + EVA. */
    setenv("BB_DMEM_MB", "4608", 0);
    /* What run.sh sets on Apple Silicon (the native Metal frame, the 0.3 memory model, copies of
     * GPU buffers at submit, write twins, a 60 Hz vblank), the saves and settings in Documents,
     * English, frame statistics in the log, and the test banner every test run shows. */
    char user_dir[1100], config[1100];
    snprintf(user_dir, sizeof(user_dir), "%s/user", documents);
    snprintf(config, sizeof(config), "%s/bbport.ini", documents);
#ifndef BB_IOS_IN_LAUNCHER
    /* The proof of concept's test hooks; the launcher's game has none (a test run of it passes
     * BB_TEST_TITLE and BB_TEST_DETAIL itself, for the banner). */
    char grab_trigger[1100], grab_dir[1100];
    /* tools/grab.sh's frame dumps: the game's own frame when Documents/grab.trigger appears. */
    snprintf(grab_trigger, sizeof(grab_trigger), "%s/grab.trigger", documents);
    snprintf(grab_dir, sizeof(grab_dir), "%s/grab", documents);
    char pad_file[1100];
    snprintf(pad_file, sizeof(pad_file), "%s/pad", documents);
    FILE *pad = fopen(pad_file, "w"); /* empty: nothing held */
    if (pad) fclose(pad);
    char clock_file[1100];
    snprintf(clock_file, sizeof(clock_file), "%s/test.clock", documents);
    FILE *clock_out = fopen(clock_file, "w"); /* empty: the banner counts up until trial.sh sets the end */
    if (clock_out) fclose(clock_out);
    mkdir(grab_dir, 0755);
#endif
#ifdef BB_IOS_IN_LAUNCHER
    /* The game's output takes the screen's shape (ios_output below); BB_RENDER_RES and
     * BB_OUTPUT_RES set by a test run win. When an upscaler is enabled, use bb_patches_scaled_sizes
     * so BB_RENDER_RES is the internal scaled size instead of forcing native AA. */
    {
        char output[32], render_res[32], output_res[32];
        ios_output(config, output, sizeof(output));
        int scaled_render[2] = {0, 0}, scaled_output[2] = {0, 0};
        if (bb_patches_scaled_sizes(config, scaled_render, scaled_output)) {
            snprintf(render_res, sizeof(render_res), "%dx%d", scaled_render[0], scaled_render[1]);
            snprintf(output_res, sizeof(output_res), "%dx%d", scaled_output[0], scaled_output[1]);
            setenv("BB_RENDER_RES", render_res, 0);
            setenv("BB_OUTPUT_RES", output_res, 0);
            printf("iOS PoC: scaled render %s -> output %s\n", render_res, output_res);
        } else {
            setenv("BB_RENDER_RES", output, 0);
            setenv("BB_OUTPUT_RES", output, 0);
        }
    }
#endif
    const char *defaults[][2] = {
        {"BB_METAL_FRAME", "1"}, {"BB_METAL_NATIVE_BOOT", "1"}, {"BB_GFX_BACKEND", "metal"},
        {"BB_PC_MODEL", "0"}, {"BB_GUEST_IN_PLACE", "0"}, {"BB_UFFD", "0"}, {"BB_PREUPLOAD", "1"},
        {"BB_COPY_GPU_BUFFERS", "1"}, {"BB_GPU_WRITE_TWINS", "1"}, {"BB_GPU_WRITE_TWINS_MAX", "65536"},
        /* Deferred Vulkan recording with a single recorder thread + copy hoisting + async submit
         * cuts A20 Pro TBDR render-pass breaks by ~88% (647-729 -> 75-94/s, CopyBuffer ~500 -> 1-10/s)
         * and lifts GPU idle headroom by +5.5% to +11.3% across all 4 DLC bosses (4/4 AUDIO GATE: PASS,
         * all thermal nominal, zero missing geometry). */
        {"BB_VK_RECORD_THREAD", "1"}, {"BB_VK_RECORD_THREADS", "1"}, {"BB_HOIST_COPIES", "1"},
        {"BB_ASYNC_SUBMIT", "1"}, {"BB_METAL_FENCED_ORDERING", "0"},
        /* Disable in-pass barriers, compute copies, and MRT shader constants on iOS: increases
         * A20 Pro GPU thread idle headroom (~69% vs ~58%) at locked 30.0 FPS. */
        {"BB_BARRIERS_IN_PASS", "0"}, {"BB_COPIES_AS_COMPUTE", "0"}, {"BB_MRT_CONSTANTS", "0"},
        {"BB_GPU_USER_DIR", user_dir}, {"BB_CONFIG", config},
        {"BB_UI_SCALE", "1.75"},
        /* Clean RW backing_base alias (0x7300000000 via extended-virtual-addressing) plus mid-pass
         * address_generation UseAddressBuffers refresh fix iOS PoolPieces: cuts Metal RAM from
         * ~6.2-6.4 GiB to ~3.77 GiB (~26 buffers, 0 evictions in Central Yharnam, bounded to 3072 MiB
         * guest pool across multi-zone play). Keep BB_METAL_FENCED_ORDERING=0 (fenced=1 was slower
         * on A20 Pro); BB_POOL_OVERLAP_MB=64 stays as the split-window fallback. */
        {"BB_POOL_SPLIT", "0"},
        {"BB_POOL_OVERLAP_MB", "64"},
        {"BB_POOL_PIECE_MB", "64"},
        {"BB_POOL_BUDGET_MB", "3072"},
        /* Match the real A20 Pro Metal working set: with BB_POOL_SPLIT=1 (5,952 MiB guest pool),
         * 5120 kept usage (6.4–7.4 GiB) permanently above the 95% critical threshold (4,863 MiB),
         * causing 300–500 texture eviction storms; 7680 puts pressure/critical at 6,528/7,296 MiB,
         * keeping ~660 MiB below iOS's 7,956 MiB limit while staying above the ~6.6 GiB base. */
        {"BB_GC_BUDGET_CAP_MB", "7680"},
        /* Hold off pressure evictions for 15 s (default 5 s, lowered from 30 s) to reclaim old-area
         * textures behind the player twice as fast without thrashing during quick camera pans. */
        {"BB_GC_PRESSURE_IDLE_SECONDS", "15"},
        /* Promote guest threads to QOS_CLASS_USER_INTERACTIVE on iOS so the game loop and
         * GXWorkers stay on P-cores ahead of background threads. */
        {"BB_THREAD_QOS", "interactive"},
        {"BB_SELECTIVE_QOS", "1"},
        {"BB_FMOD_QOS", "interactive"},
        {"BB_WORKER_QOS", "default"},
        {"BB_BG_QOS", "utility"},
        {"BB_LATENCY_CRITICAL", "1"},
        /* Background draw-prep workers (QOS_CLASS_BACKGROUND) starved on 6-core iPhones
         * (0 / 157,696 hits) while still copying and scanning every submission on the GPU thread. */
        {"BB_PREP_WORKERS", "0"},
        {"BB_AUTO_RENDER_RES", "1"},
#ifndef BB_IOS_IN_LAUNCHER
        /* 960x540 for now (the patches.bin copied over is made for it): a quarter of 1080p's
         * targets, memory and address space. */
        {"BB_RENDER_RES", "960x540"}, {"BB_OUTPUT_RES", "960x540"},
#endif
#ifdef BB_IOS_IN_LAUNCHER
        /* Metal binary archive enabled with extended-virtual-addressing active. BB_METAL_ARCHIVE=0
         * disables it for comparisons. */
        {"BB_METAL_ARCHIVE", "1"},
#ifndef BB_IOS_PROD
        {"BB_LONG_FRAMES", "60"},
#endif
#else
        {"BB_LANGUAGE", "1"}, {"BB_UI_LANGUAGE", "en"}, {"BB_FRAME_STATS", "1"},
        {"BB_PAD_FILE", pad_file}, /* scripts/ios/press.sh: buttons pressed from the Mac */
        {"BB_TEST_CLOCK", clock_file}, /* scripts/ios/trial.sh: when it closes the app */
        {"BB_PRESENT_DUMP_TRIGGER", grab_trigger}, {"BB_DUMP_DIR", grab_dir},
        {"BB_TEST_TITLE", "iOS PoC P2: Metal on the iPhone"},
        {"BB_TEST_DETAIL", "Native 1080p, recompiled library, no JIT, file-backed guest memory"},
#endif
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(*defaults); ++i) setenv(defaults[i][0], defaults[i][1], 0);
    /* Native 30 FPS pacer sleeps on 60 Hz vblanks instead of busy-spinning at 480 Hz inside
     * BbFrameRate's uncap hooks (cuts bb:GameMain from ~90% to ~3-33% CPU and tightens p99
     * pacing from 66.4 ms to 33.35 ms). Keep 480 Hz + hooks when targeting > 30 FPS. */
    const char *fps_env = getenv("BB_FPS");
    const char *fps_lim = getenv("BB_FPS_LIMIT");
    const int mode_fps = (!fps_env || !*fps_env || !strcmp(fps_env, "uncap")) ? 480 : atoi(fps_env);
    const int lim_fps = (fps_lim && *fps_lim) ? atoi(fps_lim) : 0;
    const int target_fps = (lim_fps > 0 && lim_fps < mode_fps) ? lim_fps : mode_fps;
    if (target_fps > 0 && target_fps <= 30) {
        setenv("BB_FRAME_HOOKS", "0", 0);
        setenv("BB_VBLANK_HZ", "60", 0);
    } else {
        setenv("BB_VBLANK_HZ", "480", 0);
    }
#ifdef BB_IOS_IN_LAUNCHER
    /* Opt-in automated Wi-Fi test harness (devicectl launch with BB_IOS_TEST=1).
     * Zero effect during normal user launches. */
    if (switch_on("BB_IOS_TEST")) {
        char grab_trigger[1100], grab_dir[1100], pad_file[1100];
        snprintf(grab_trigger, sizeof(grab_trigger), "%s/grab.trigger", documents);
        snprintf(grab_dir, sizeof(grab_dir), "%s/grab", documents);
        snprintf(pad_file, sizeof(pad_file), "%s/pad", documents);
        FILE *pad = fopen(pad_file, "w");
        if (pad) fclose(pad);
        mkdir(grab_dir, 0755);
        setenv("BB_PAD_FILE", pad_file, 0);
        setenv("BB_PRESENT_DUMP_TRIGGER", grab_trigger, 0);
        setenv("BB_DUMP_DIR", grab_dir, 0);
        setenv("BB_FRAME_STATS", "1", 0);
        setenv("BB_AUDIO_STATS", "1", 0);
        setenv("BB_LOG_LONG_CB_MS", "25", 0);
        setenv("BB_LONG_FRAMES", "60", 0);
        const char *m = getenv("BB_TEST_MODS_ENABLED");
        if (m && *m) {
            setenv("BB_MODS_ENABLED", m, 1);
        }
        printf("iOS test: archive=%s pool_piece=%s pool_split=%s fenced=%s barriers=%s copies_compute=%s mrt_const=%s mods=%s rec_thread=%s rec_threads=%s hoist=%s async_sub=%s rec_qos=%s promo_pace=%s present_min_ms=%s vblank=%s frame_hooks=%s residency_batch=%s selective_qos=%s fmod_qos=%s worker_qos=%s havok_qos=%s bg_qos=%s lat_crit=%s ncpu=%s mutex_norm=%s\n",
               getenv("BB_METAL_ARCHIVE") ? getenv("BB_METAL_ARCHIVE") : "(unset)",
               getenv("BB_POOL_PIECE_MB") ? getenv("BB_POOL_PIECE_MB") : "(unset)",
               getenv("BB_POOL_SPLIT") ? getenv("BB_POOL_SPLIT") : "(unset)",
               getenv("BB_METAL_FENCED_ORDERING") ? getenv("BB_METAL_FENCED_ORDERING") : "(unset)",
               getenv("BB_BARRIERS_IN_PASS") ? getenv("BB_BARRIERS_IN_PASS") : "(unset)",
               getenv("BB_COPIES_AS_COMPUTE") ? getenv("BB_COPIES_AS_COMPUTE") : "(unset)",
               getenv("BB_MRT_CONSTANTS") ? getenv("BB_MRT_CONSTANTS") : "(unset)",
               getenv("BB_MODS_ENABLED") ? getenv("BB_MODS_ENABLED") : "(unset)",
               getenv("BB_VK_RECORD_THREAD") ? getenv("BB_VK_RECORD_THREAD") : "(unset)",
               getenv("BB_VK_RECORD_THREADS") ? getenv("BB_VK_RECORD_THREADS") : "(unset)",
               getenv("BB_HOIST_COPIES") ? getenv("BB_HOIST_COPIES") : "(unset)",
               getenv("BB_ASYNC_SUBMIT") ? getenv("BB_ASYNC_SUBMIT") : "(unset)",
               getenv("BB_RECORDER_QOS") ? getenv("BB_RECORDER_QOS") : "interactive",
               getenv("BB_PROMOTION_PACING") ? getenv("BB_PROMOTION_PACING") : "1",
               getenv("BB_PRESENT_MIN_MS") ? getenv("BB_PRESENT_MIN_MS") : "(auto)",
               getenv("BB_VBLANK_HZ") ? getenv("BB_VBLANK_HZ") : "(unset)",
               getenv("BB_FRAME_HOOKS") ? getenv("BB_FRAME_HOOKS") : "(unset)",
               getenv("BB_RESIDENCY_BATCH") ? getenv("BB_RESIDENCY_BATCH") : "(unset)",
               getenv("BB_SELECTIVE_QOS") ? getenv("BB_SELECTIVE_QOS") : "(unset)",
               getenv("BB_FMOD_QOS") ? getenv("BB_FMOD_QOS") : "(unset)",
               getenv("BB_WORKER_QOS") ? getenv("BB_WORKER_QOS") : "(unset)",
               getenv("BB_HAVOK_QOS") ? getenv("BB_HAVOK_QOS") : "(unset)",
               getenv("BB_BG_QOS") ? getenv("BB_BG_QOS") : "(unset)",
               getenv("BB_LATENCY_CRITICAL") ? getenv("BB_LATENCY_CRITICAL") : "(unset)",
               getenv("BB_GUEST_NCPU") ? getenv("BB_GUEST_NCPU") : "(unset)",
               getenv("BB_MUTEX_FAST_NORMAL") ? getenv("BB_MUTEX_FAST_NORMAL") : "(unset)");
    }
#endif
    /* bbport.ini's starting values: the FPS counter on, large, at the bottom left (clear of the
     * test banner at the top), and the output the patch was made for (the overlay shows it),
     * unless the file already sets the position. */
    FILE *ini = fopen(config, "r");
    char line[256];
    int has_position = 0;
    while (ini && fgets(line, sizeof(line), ini)) has_position |= !strncmp(line, "fps_position=", 13);
    if (ini) fclose(ini);
    if (!has_position && (ini = fopen(config, "a"))) {
        fputs("show_fps=1\nfps_size=big\nfps_position=bottom_left\noutput_res=960x540\n", ini);
        fclose(ini);
    }
    printf("iOS PoC: Documents %s, recompiled library %s\n", documents,
           access(library, R_OK) ? "missing (interpreter only)" : library);
    report_address_space();
    if (switch_on("BB_IOS_GUARD_TEST")) guard_test();
    if (switch_on("BB_IOS_METAL_TEST")) bb_ios_metal_test((unsigned)strtoul(getenv("BB_IOS_METAL_TEST"), NULL, 10));
    if (switch_on("BB_IOS_FILE_TEST")) file_memory_test((unsigned)strtoul(getenv("BB_IOS_FILE_TEST"), NULL, 10));
    if (switch_on("BB_IOS_PROBE_ONLY")) for (;;) { SDL_PumpEvents(); SDL_Delay(100); }
    pthread_t reporter;
    if (!pthread_create(&reporter, NULL, address_space_report, NULL)) pthread_detach(reporter);
    if (!switch_on("BB_IOS_CPU_ONLY")) {
        /* The probe on the main thread: it makes the window there and keeps pumping its events
         * (bbgpu_window_loop), as UIKit requires; the game runs on the probe's own thread. */
        run_game(NULL);
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_t thread;
    if (pthread_create(&thread, &attr, run_game, NULL)) {
        printf("iOS PoC: no runtime thread (%s)\n", strerror(errno));
        return 1;
    }
    /* The main thread keeps the application responsive. */
    for (;;) {
        SDL_PumpEvents();
        SDL_Delay(100);
    }
}

#ifdef BB_IOS_IN_LAUNCHER
/* bloodborne-launcher's Play (its platform.rs, start_in_app) on the main thread, from the main
 * dispatch queue: UIKit is already up (Tauri's), so SDL's main does not run. DATA_DIR is the
 * launcher's data folder, the app's Documents as here. */
void bb_ios_landscape(void); /* orientation.m */
static char launcher_data_dir[1024];
static void demote_launcher_threads(void) {
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) != KERN_SUCCESS) {
        return;
    }
    unsigned demoted = 0, bg_demoted = 0;
    for (mach_msg_type_number_t t = 0; t < thread_count; ++t) {
        thread_extended_info_data_t info;
        mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS &&
            strncmp(info.pth_name, "tokio-rt-worker", 15) == 0) {
            thread_precedence_policy_data_t prec = { .importance = -20 };
            if (thread_policy_set(threads[t], THREAD_PRECEDENCE_POLICY, (thread_policy_t)&prec,
                                  THREAD_PRECEDENCE_POLICY_COUNT) == KERN_SUCCESS) {
                ++demoted;
            }
            thread_background_policy_data_t bg = { .priority = THREAD_BACKGROUND_POLICY_DARWIN_BG };
            if (thread_policy_set(threads[t], THREAD_BACKGROUND_POLICY, (thread_policy_t)&bg,
                                  THREAD_BACKGROUND_POLICY_COUNT) == KERN_SUCCESS) {
                ++bg_demoted;
            }
        }
        mach_port_deallocate(mach_task_self(), threads[t]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, thread_count * sizeof(*threads));
    printf("iOS PoC: demoted %u tokio-rt-worker threads (darwin_bg=%u)\n", demoted, bg_demoted);
}

/* The game, from a run-loop timer on the main thread (as SDL's own main starts it): run from the
 * launcher's block on the main dispatch queue, it never returned, and UIKit then delivered no
 * touch to SDL's window (the main queue runs one block at a time). */
static void start_from_timer(CFRunLoopTimerRef timer, void *unused) {
    (void)unused;
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
    /* The launcher's window was destroyed (its Rust side, at Play): WebKit's teardown runs on the
     * main run loop. Up to 3 s for it, free malloc memory given back each 100 ms, the low region
     * measured and logged when it changes; the game starts once it is steady for a second. */
    static Room room, last;
    measure_room(&last);
    print_room("after the launcher's window was destroyed", &last);
    for (int tick = 0, steady = 0; tick < 30 && steady < 10; ++tick) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
        malloc_zone_pressure_relief(NULL, 0);
        measure_room(&room);
        if (room.used == last.used && room.largest == last.largest) {
            ++steady;
            continue;
        }
        steady = 0;
        char when[64];
        snprintf(when, sizeof(when), "%.1f s later", (tick + 1) / 10.0);
        print_room(when, &room);
        last = room;
    }
    report_room("when the game starts");
    demote_launcher_threads();
    const int code = start(launcher_data_dir);
    printf("iOS PoC: the game could not start (%d)\n", code);
}
int bb_ios_start_game(const char *data_dir) {
    /* Once: the call returns at once, and a second Play while the first game was still loading
     * made a second game window ("Only one window allowed per display"). */
    static int started;
    if (started) return 0;
    started = 1;
    /* The launcher's own start-up (Tauri) points stdout and stderr elsewhere after the first
     * initializer: back to the game's log. */
    /* Keep Tauri's StdoutRedirector pipe write ends open so its DispatchSourceRead
     * handlers (tauri 2.12.2 Logger.swift, which never cancel on EOF) stay asleep in
     * kqueue at 0% CPU instead of spinning two cores forever after dup2(). */
    static int tauri_stdout_keepalive = -1, tauri_stderr_keepalive = -1;
    if (tauri_stdout_keepalive < 0) tauri_stdout_keepalive = dup(1);
    if (tauri_stderr_keepalive < 0) tauri_stderr_keepalive = dup(2);
    attach_log();
    SDL_SetMainReady();
    /* On narrow folded iPhones, lock SDL's window to landscape; on unfolded iPhone Duo / iPad-class
     * displays, allow all orientations so SDL does not fight the windowing geometry. */
    if (!bb_ios_is_large_display())
        SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    /* BB_IOS_EVENT_LOG=1: SDL logs its events (into the log): does a touch reach SDL? */
    if (switch_on("BB_IOS_EVENT_LOG")) SDL_SetHint(SDL_HINT_EVENT_LOGGING, "1");
    bb_ios_landscape();
    report_room("when the game starts");
    snprintf(launcher_data_dir, sizeof(launcher_data_dir), "%s", data_dir);
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 0, 0, 0, start_from_timer, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    return 0; /* started: the timer runs the game once this block returns */
}
#else
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    const char *home = getenv("HOME");
    char data_dir[1024];
    snprintf(data_dir, sizeof(data_dir), "%s/Documents", home ? home : ".");
    return start(data_dir);
}
#endif
