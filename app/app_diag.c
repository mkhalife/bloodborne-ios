/* Address space probes, room reports, memory/guard tests, and periodic thread monitor. */
#include "app_internal.h"
#include "../runtime/src/platform.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#if defined(__aarch64__)
#include <mach/arm/thread_status.h>
#endif
#include <os/proc.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* In libSystem on iOS too, but not in the iOS SDK headers. */
int proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t buffersize);

/* Before anything else allocates (and before platform.c reserves the guest ranges, priority
 * 101): the largest fixed reservation from 0x7000000000, i.e. where the free block ends. */
static uint64_t early_free_end;
void app_probe_early_free_end(void) {
    for (uint64_t size = UINT64_C(8) << 30; size >= (UINT64_C(256) << 20); size -= UINT64_C(64) << 20) {
        vm_address_t start = (vm_address_t)UINT64_C(0x7000000000);
        if (vm_allocate(mach_task_self(), &start, size, VM_FLAGS_FIXED) == KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), start, size);
            early_free_end = UINT64_C(0x7000000000) + size;
            return;
        }
    }
}

int app_diag_enabled(void) {
    return app_switch_on("BB_IOS_TEST") || app_switch_on("BB_IOS_DIAG");
}

/* After platform.c reserved the guest ranges (priority 101): the largest malloc left. */
__attribute__((constructor(102))) static void largest_malloc(void) {
    if (!app_diag_enabled()) return;
    size_t lo = 0, hi = (size_t)8 << 30;
    while (hi - lo > (1 << 20)) {
        const size_t mid = lo + (hi - lo) / 2;
        void *p = malloc(mid);
        if (p) { free(p); lo = mid; } else hi = mid;
    }
    printf("iOS PoC: after the guest reservation the largest malloc is %.0f MiB\n", (double)lo / (1 << 20));
}

typedef int (*VmRegionCallback)(vm_address_t at, vm_size_t size,
                                const vm_region_submap_info_data_64_t *info, void *ctx);

/* Walks task VM regions starting at `start` until exhausted or callback returns 0. */
static void walk_vm_regions(vm_address_t start, VmRegionCallback cb, void *ctx) {
    vm_address_t at = start;
    for (;;) {
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &at, &size, &depth,
                                 (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS) {
            break;
        }
        if (!cb(at, size, &info, ctx)) break;
        at += size;
    }
}

typedef struct {
    AppRoom *room;
    vm_address_t shared_cache;
    vm_address_t previous_end;
} MeasureRoomCtx;

static int measure_room_cb(vm_address_t at, vm_size_t size,
                           const vm_region_submap_info_data_64_t *info, void *raw) {
    MeasureRoomCtx *ctx = raw;
    if (at >= ctx->shared_cache) return 0;
    /* From the first region on (the app's image): below it is the zero page's edge. */
    if (ctx->previous_end && at > ctx->previous_end && at - ctx->previous_end > ctx->room->largest)
        ctx->room->largest = at - ctx->previous_end;
    const vm_address_t end = at + size < ctx->shared_cache ? at + size : ctx->shared_cache;
    ctx->room->by_tag[info->user_tag & 255] += end - at;
    ctx->room->used += end - at;
    ctx->previous_end = end;
    return 1;
}

/* The low address space (from the app's own image to the shared cache, where the host's
 * allocations go): its largest free gap, what uses it by memory tag (1-11 malloc, 21 IOKit,
 * 30 stacks, 33 dylibs, 63 JavaScriptCore; 0 untagged: mapped files and plain mmap), and the memory
 * left under the app's limit, to fd 2 (the log file): at the game's start and at an abort. */
void app_measure_room(AppRoom *room) {
    memset(room, 0, sizeof(*room));
    MeasureRoomCtx ctx = {
        .room = room,
        .shared_cache = (vm_address_t)0x180000000,
        .previous_end = 0,
    };
    walk_vm_regions((vm_address_t)1 << 32, measure_room_cb, &ctx);
    if (ctx.previous_end && ctx.shared_cache > ctx.previous_end &&
        ctx.shared_cache - ctx.previous_end > room->largest) {
        room->largest = ctx.shared_cache - ctx.previous_end;
    }
}

void app_print_room(const char *when, const AppRoom *room) {
    dprintf(2, "iOS PoC: room %s: largest free gap %lu MiB, %lu MiB used below the shared cache, %lu MiB left under the memory limit; by tag:",
            when, (unsigned long)(room->largest >> 20), (unsigned long)(room->used >> 20), (unsigned long)(os_proc_available_memory() >> 20));
    for (int tag = 0; tag < 256; ++tag)
        if (room->by_tag[tag] >= ((vm_size_t)8 << 20)) dprintf(2, " %d=%lu", tag, (unsigned long)(room->by_tag[tag] >> 20));
    dprintf(2, " MiB\n");
}

void app_report_room(const char *when) {
    static AppRoom room; /* static: also called from the abort handler, on a small stack */
    app_measure_room(&room);
    app_print_room(when, &room);
}

static int report_regions_cb(vm_address_t at, vm_size_t size,
                             const vm_region_submap_info_data_64_t *info, void *raw) {
    vm_address_t *previous_end = raw;
    if (at > *previous_end && at - *previous_end >= (UINT64_C(256) << 20))
        printf("  free %#llx-%#llx (%.1f GiB)\n", (unsigned long long)*previous_end, (unsigned long long)at,
               (double)(at - *previous_end) / (1 << 30));
    if (size >= (UINT64_C(256) << 20))
        printf("  %#llx-%#llx %.1f GiB prot %d/%d tag %u\n", (unsigned long long)at, (unsigned long long)(at + size),
               (double)size / (1 << 30), info->protection, info->max_protection, info->user_tag);
    *previous_end = at + size;
    return 1;
}

/* Which parts of the address space iOS lets this app reserve (the guest layout must fit there):
 * a 1 GiB fixed reservation tried every 8 GiB up to 1 TiB, then released. */
void app_report_address_space(void) {
    printf("iOS PoC: address space probe (1 GiB at each 8 GiB step):\n");
    for (uint64_t at = UINT64_C(8) << 30; at < (UINT64_C(1) << 40); at += UINT64_C(8) << 30) {
        vm_address_t address = (vm_address_t)at;
        kern_return_t result = vm_allocate(mach_task_self(), &address, UINT64_C(1) << 30, VM_FLAGS_FIXED);
        printf("  %#llx: %s\n", (unsigned long long)at, result == KERN_SUCCESS ? "ok" : mach_error_string(result));
        if (result == KERN_SUCCESS) vm_deallocate(mach_task_self(), address, UINT64_C(1) << 30);
    }
    /* The map itself: every region up to the end of the address space, and the free gaps. */
    printf("iOS PoC: regions (start-end size prot/max tag):\n");
    vm_address_t previous_end = 0;
    walk_vm_regions(0, report_regions_cb, &previous_end);
    printf("  end of the map at %#llx\n", (unsigned long long)previous_end);
    printf("iOS PoC: at start the free block from 0x7000000000 ends at %#llx (%.2f GiB)\n", (unsigned long long)early_free_end,
           early_free_end ? (double)(early_free_end - UINT64_C(0x7000000000)) / (1 << 30) : 0.0);
    printf("iOS PoC: memory available to this app before it is stopped: %.2f GiB\n", (double)os_proc_available_memory() / (1 << 30));
    fflush(stdout);
}

/* BB_IOS_FILE_TEST=MiB: does memory backed by a mapped file count against the app's memory
 * limit? Maps an unlinked temporary file of that size, writes every page and logs the memory
 * still available after each 256 MiB. */
void app_file_memory_test(unsigned mib) {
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
void app_guard_test(void) {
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

typedef struct {
    uint64_t by_tag[256];
    uint64_t used;
    uint64_t largest_gap;
    uint64_t previous_end;
    struct { uint64_t start, size; unsigned tag; } top[8];
} AddrMonCtx;

static int addrmon_region_cb(vm_address_t at, vm_size_t size,
                             const vm_region_submap_info_data_64_t *info, void *raw) {
    AddrMonCtx *ctx = raw;
    if (at >= UINT64_C(0x180000000) && at < UINT64_C(0x1000000000)) {
        ctx->previous_end = at + size;
        return 1; /* shared cache */
    }
    if (at >= UINT64_C(0x1000000000)) return 0; /* the guard and the game's ranges */
    if (at < UINT64_C(0x180000000)) {
        for (int i = 0; i < 8; ++i)
            if (size > ctx->top[i].size) {
                memmove(&ctx->top[i + 1], &ctx->top[i], (7 - i) * sizeof(ctx->top[0]));
                ctx->top[i].start = at; ctx->top[i].size = size; ctx->top[i].tag = info->user_tag;
                break;
            }
    }
    if (at > ctx->previous_end && at - ctx->previous_end > ctx->largest_gap)
        ctx->largest_gap = at - ctx->previous_end;
    ctx->by_tag[info->user_tag & 255] += size;
    ctx->used += size;
    ctx->previous_end = at + size;
    return 1;
}

typedef struct {
    BbThreadTime *threads;
    int count, capacity;
    uint64_t at;
} CpuSnapshot;

/* bb_list_threads releases every Mach right even when the buffer fills. */
static void sample_cpu(CpuSnapshot *sample) {
    for (;;) {
        if (!sample->capacity || sample->count == sample->capacity) {
            int capacity = sample->capacity ? sample->capacity * 2 : 256;
            BbThreadTime *threads = realloc(sample->threads, capacity * sizeof(*threads));
            if (!threads) { sample->count = 0; return; }
            sample->threads = threads;
            sample->capacity = capacity;
        }
        sample->count = bb_list_threads(sample->threads, sample->capacity);
        sample->at = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (sample->count < sample->capacity) return;
    }
}

static void report_family_cpu(const CpuSnapshot *prev, const CpuSnapshot *now) {
    static const char *const families[] = {
        "bb:GameMain", "GXWorker", "HavokWorker", "CSChrThread", "EzWorkPool",
        "GXRenderThread", "GpuCommandProcessor", "bb:VkRecorder", "FMOD",
        "CSClothThread", "MOMainThread", "Other"
    };
    enum { family_count = sizeof(families) / sizeof(families[0]) };
    uint64_t cpu[family_count] = {0};
    if (!prev->count || !now->count || now->at <= prev->at) return;
    const uint64_t elapsed = now->at - prev->at;
    for (int i = 0; i < now->count; ++i) {
        const BbThreadTime *t = &now->threads[i];
        uint64_t delta = t->cpu_ns; /* A thread created during this window. */
        for (int j = 0; j < prev->count; ++j) {
            if (prev->threads[j].id != t->id) continue;
            uint64_t before = prev->threads[j].cpu_ns;
            delta = delta >= before ? delta - before : 0;
            break;
        }
        /* Names may have a subsystem prefix or a numbered worker suffix. */
        int family = 0;
        while (family < family_count - 1 && !strstr(t->name, families[family])) ++family;
        cpu[family] += delta > elapsed ? elapsed : delta;
    }
    char line[family_count * 48] = "fam_cpu:";
    size_t used = strlen(line);
    for (int i = 0; i < family_count; ++i) {
        double percent = 100.0 * cpu[i] / elapsed;
        if (percent < 0.5) continue;
        int n = snprintf(line + used, sizeof(line) - used, " %s=%.1f%%", families[i], percent);
        if (n < 0 || (size_t)n >= sizeof(line) - used) break;
        used += (size_t)n;
    }
    puts(line);
}

/* Periodically reports the address space in use outside the game's ranges, by memory tag,
 * the largest free gap, and busiest threads. Runs at background QoS (E-cores) so it never
 * preempts frame threads. Interval: BB_ADDRMON_SEC (0 disables; default 30s). */
void *app_address_space_report(void *unused) {
    (void)unused;
    pthread_setname_np("bb:AddrMon");
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
    int interval = 30;
    const char *env = getenv("BB_ADDRMON_SEC");
    if (env && *env) interval = atoi(env);
    if (interval <= 0) return NULL;
    CpuSnapshot snapshots[2] = {0};
    int current = 0;
    sample_cpu(&snapshots[current]);
    const uint64_t second = 1000000000;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    uint64_t cpu_due = start + 5 * second, vm_due = start + interval * second;
    for (;;) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        uint64_t due = cpu_due < vm_due ? cpu_due : vm_due;
        if (now < due) {
            uint64_t delay = due - now;
            struct timespec ts = { (time_t)(delay / second), (long)(delay % second) };
            nanosleep(&ts, NULL);
            continue;
        }
        if (now >= cpu_due) {
            sample_cpu(&snapshots[current ^ 1]);
            report_family_cpu(&snapshots[current], &snapshots[current ^ 1]);
            current ^= 1;
            cpu_due = now + 5 * second;
            fflush(stdout);
        }
        if (now < vm_due) continue;
        vm_due = now + interval * second;
        AddrMonCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.previous_end = UINT64_C(0x100000000);
        walk_vm_regions(0, addrmon_region_cb, &ctx);
        printf("Address space: %.0f MiB used below the shared cache, largest free gap %.0f MiB; by tag:",
               (double)ctx.used / (1 << 20), (double)ctx.largest_gap / (1 << 20));
        for (int tag = 0; tag < 256; ++tag)
            if (ctx.by_tag[tag] >= (UINT64_C(16) << 20))
                printf(" %d=%.0f", tag, (double)ctx.by_tag[tag] / (1 << 20));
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
        for (int i = 0; i < 8 && ctx.top[i].size; ++i) {
            char name[1024] = "";
            proc_regionfilename(getpid(), ctx.top[i].start, name, sizeof(name));
            printf("  %#llx %.0f MiB tag %u %s\n", (unsigned long long)ctx.top[i].start,
                   (double)ctx.top[i].size / (1 << 20), ctx.top[i].tag, name);
        }
        fflush(stdout);
    }
    return NULL;
}
