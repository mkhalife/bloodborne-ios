/* iOS app shell around bb-probe (src/probe.c, compiled with -Dmain=bb_probe_main).
 * SDL3 hosts the Metal game window and input; game data and settings live in Documents:
 *   game/                 game dump (prepared in memory on device with `-`)
 *   user/                 saves and caches (created when missing)
 *   bbport.ini            runtime settings (written by the launcher on Play; seeded in standalone)
 *   patches.bin           standalone build patches (--patches)
 *   boot-linked.bin, content.bin   used only when BB_IOS_PREPARE=0
 *   bb-ios.log            runtime output (previous session rotated to bb-ios.prev.log)
 * The recompiled library ships at Frameworks/librecomp.dylib; without JIT on iOS, functions
 * outside it run through the interpreter. Companion files: app_log.c, app_diag.c, app_internal.h. */
#include "app_internal.h"

#include <SDL3/SDL.h>
#ifdef BB_IOS_IN_LAUNCHER
#define SDL_MAIN_HANDLED /* the launcher's app (Tauri) owns main: only SDL_SetMainReady */
#endif
#include <SDL3/SDL_main.h>

#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <os/proc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* A test switch: set and not "0" or empty (devicectl keeps an app's earlier launch variables). */
int app_switch_on(const char *name) { const char *v = getenv(name); return v && *v && *v != '0'; }

struct env_switch { const char *label, *env, *fallback; };

static void log_env_switches(const char *prefix, const struct env_switch *vars, size_t n) {
    flockfile(stdout);
    fputs(prefix, stdout);
    for (size_t i = 0; i < n; ++i) {
        const char *val = getenv(vars[i].env);
        printf(" %s=%s", vars[i].label, val ? (*val ? val : "(empty)") : vars[i].fallback);
    }
    putchar('\n');
    funlockfile(stdout);
}

int bb_probe_main(int argc, char **argv);
int bb_patches_scaled_sizes(const char *settings, int render[2], int output[2]);
void bb_ios_metal_test(unsigned mib); /* metal_test.m */

#ifdef BB_IOS_IN_LAUNCHER
#include <libgen.h>
#include <mach-o/dyld.h>
/* The recompiled library (about 350 MB) needs one gap of its size in the address space. Inside
 * the launcher, Play comes after its web view and the rest of the app have used the large gaps
 * (mmap failed with ENOMEM), so it is loaded here, when the app loads; start() then finds it
 * loaded. Its pages are mapped from the file, so an unused library costs little memory. */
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
    const int cpu_only = app_switch_on("BB_IOS_CPU_ONLY");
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
        char seed[1100];
        snprintf(seed, sizeof(seed), "%spatches/pipelines-seen.bin", base ? base : "");
        if (access(seed, R_OK) == 0) setenv("BB_PIPELINE_SEED", seed, 0);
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
    app_drain_log();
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

/* What clear_cache_dir_r did: the files removed, and the failures that left something behind (a
 * directory it could not read, a name it could not keep or remove, a directory nested too deep).
 * Each leftover counts once: a directory that stays because something in it stayed adds nothing. */
typedef struct { unsigned removed, left; } ClearCount;

/* Removes everything under dir (not dir itself), depth first. Each directory's names are read in
 * full before any is removed: readdir may skip entries when the directory changes under it. A dir
 * that does not exist is already clear. */
static void clear_cache_dir_r(const char *dir, int depth, ClearCount *count) {
    DIR *d = opendir(dir);
    if (!d) {
        if (errno != ENOENT) ++count->left;
        return;
    }
    size_t n = 0, cap = 0;
    char **names = NULL;
    errno = 0;
    for (struct dirent *e; (e = readdir(d)); errno = 0) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        if (n == cap) {
            const size_t grown = cap ? cap * 2 : 64;
            char **more = realloc(names, grown * sizeof(*names));
            if (!more) { ++count->left; continue; }
            names = more;
            cap = grown;
        }
        if (!(names[n] = strdup(e->d_name))) { ++count->left; continue; }
        ++n;
    }
    if (errno) ++count->left; /* a read error: entries after it were not seen */
    closedir(d);
    for (size_t i = 0; i < n; ++i) {
        char path[1400];
        if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, names[i]) >= sizeof(path)) {
            ++count->left;
        } else {
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                const unsigned left_before = count->left;
                if (depth < 16) clear_cache_dir_r(path, depth + 1, count);
                if (rmdir(path) != 0 && count->left == left_before) ++count->left;
            } else if (unlink(path) == 0) {
                ++count->removed;
            } else {
                ++count->left;
            }
        }
        free(names[i]);
    }
    free(names);
}

static void clear_cache_dir(const char *dir) {
    ClearCount count = {0, 0};
    clear_cache_dir_r(dir, 0, &count);
    if (count.left)
        printf("iOS PoC: cleared %u cached files in %s; %u entries could not be removed\n", count.removed, dir, count.left);
    else
        printf("iOS PoC: cleared %u cached files in %s\n", count.removed, dir);
}

/* Sets up the empty pad file (press.sh), grab trigger path, and grab directory (grab.sh). */
static void setup_test_io(const char *data_dir, int clear_grab) {
    char grab_trigger[1100], grab_dir[1100], pad_file[1100];
    snprintf(grab_trigger, sizeof(grab_trigger), "%s/grab.trigger", data_dir);
    snprintf(grab_dir, sizeof(grab_dir), "%s/grab", data_dir);
    snprintf(pad_file, sizeof(pad_file), "%s/pad", data_dir);
    FILE *pad = fopen(pad_file, "w"); /* empty: nothing held */
    if (pad) fclose(pad);
    mkdir(grab_dir, 0755);
    if (clear_grab) clear_cache_dir(grab_dir);
    setenv("BB_PAD_FILE", pad_file, 0);
    setenv("BB_PRESENT_DUMP_TRIGGER", grab_trigger, 0);
    setenv("BB_DUMP_DIR", grab_dir, 0);
}

/* Resolve BB_DISPLAY_HZ: "0"/"off" disables, "30"/"40"/"60" sets explicitly,
 * unset/"auto" follows the effective target FPS (<=30 -> 30, <=40 -> 40, <=60 -> 60, else 0). */
#ifdef BB_IOS_IN_LAUNCHER
static int resolve_display_hz(int target_fps) {
    const char *env = getenv("BB_DISPLAY_HZ");
    if (env && *env) {
        if (!strcmp(env, "0") || !strcmp(env, "off")) return 0;
        if (!strcmp(env, "30")) return 30;
        if (!strcmp(env, "40")) return 40;
        if (!strcmp(env, "60")) return 60;
        if (strcmp(env, "auto") != 0) {
            printf("iOS PoC: ignoring invalid BB_DISPLAY_HZ='%s'; using auto\n", env);
        }
    }
    if (target_fps > 0 && target_fps <= 30) return 30;
    if (target_fps > 30 && target_fps <= 40) return 40;
    if (target_fps > 40 && target_fps <= 60) return 60;
    return 0;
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
    /* Direct memory sized to Bloodborne's startup demand (4589.1 MiB) so guest pools stay compact
     * alongside BB_POOL_OVERLAP_MB=64. */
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
    setup_test_io(documents, 0);
    char clock_file[1100];
    snprintf(clock_file, sizeof(clock_file), "%s/test.clock", documents);
    FILE *clock_out = fopen(clock_file, "w"); /* empty: the banner counts up until trial.sh sets the end */
    if (clock_out) fclose(clock_out);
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
        /* Deferred recording on a single recorder thread with copy hoisting and async submit
         * minimizes A20 Pro TBDR render-pass breaks while preserving GPU idle headroom. Fenced
         * ordering stays off: on the A20 Pro it draws a flat grey trapezoid and reduces idle
         * headroom. */
        {"BB_VK_RECORD_THREAD", "1"}, {"BB_VK_RECORD_THREADS", "1"}, {"BB_HOIST_COPIES", "1"},
        {"BB_ASYNC_SUBMIT", "1"}, {"BB_METAL_FENCED_ORDERING", "0"},
        /* Default-on iOS pipeline settings (environment overrides still win via setenv(..., 0)).
         * BB_HOIST_TESS=1 keeps tessellated passes batched; BB_TEX_LAYER=native uploads eligible
         * immutable 2D textures directly to MTLStorageModePrivate; BB_RENDER_BOUNDARY=direct skips
         * guest PM4 encoding and GPU-thread PM4 decoding for matched draws;
         * BB_NATIVE_SURFACE_OPS/HAVOK/SKEL/FMOD replace hot guest routines with hash-verified
         * native paths. Diagnostic stats stay off by default. */
        {"BB_HOIST_TESS", "1"},
        {"BB_TEX_LAYER", "native"},
        {"BB_RENDER_BOUNDARY", "direct"},
        {"BB_NATIVE_SURFACE_OPS", "1"},
        {"BB_NATIVE_HAVOK", "1"},
        {"BB_NATIVE_SKEL", "1"},
        {"BB_NATIVE_FMOD", "1"},
        {"BB_TEX_LAYER_STATS", "0"},
        {"BB_TESS_DIAG", "0"},
        {"BB_RENDER_BOUNDARY_STATS", "0"},
        /* Off on iOS: in-pass barriers and compute copies reduce A20 Pro GPU thread idle headroom
         * at 30 FPS. */
        {"BB_BARRIERS_IN_PASS", "0"}, {"BB_COPIES_AS_COMPUTE", "0"},
        /* MRT shader constants match macOS defaults on A20 Pro (Metal binary archive caches the
         * specialized fragment functions). */
        {"BB_MRT_CONSTANTS", "1"},
        {"BB_GPU_USER_DIR", user_dir}, {"BB_CONFIG", config},
        {"BB_UI_SCALE", "1.75"},
        /* 128 MiB PoolPieces (backed by the RW alias under extended-virtual-addressing) bound
         * Metal guest-pool memory across multi-zone play with fewer declared device-address
         * buffers per encoder than 64 MiB pieces. BB_POOL_BUDGET_MB is set below based on
         * physical RAM (3840 MiB on >=11 GiB devices, 3072 MiB otherwise).
         * BB_POOL_OVERLAP_MB=64 serves as the split-window overlap fallback. */
        {"BB_POOL_SPLIT", "0"},
        {"BB_POOL_OVERLAP_MB", "64"},
        {"BB_POOL_PIECE_MB", "128"},
        /* Texture GC cap placing idle/pressure/critical thresholds at 5,376/6,528/7,296 MiB:
         * above the pre-PoolPieces ~6.6 GiB working set (with BB_POOL_BUDGET_MB=3072, v9 peaked
         * at 5,010 MiB) and below iOS's ~8 GiB entitled limit. */
        {"BB_GC_BUDGET_CAP_MB", "7680"},
        /* Wait 15 s (default 5 s) before pressure eviction so old-area textures reclaim promptly
         * without thrashing during quick camera pans. */
        {"BB_GC_PRESSURE_IDLE_SECONDS", "15"},
        /* Selective QoS keeps render and FMOD threads on P-cores (interactive), frame-critical
         * workers (GXWorker, HavokWorker, SpCloth, CSCloth, CSChrThread) at initiated, job-pool,
         * streaming, and save-load workers at default, and background/unrecognized threads on
         * E-cores (utility). Adaptive Mach real-time scheduling (BB_RT_THREADS=1, active only when
         * FrameStep is hooked) declares a time constraint for bb:GameMain and bb:VkRecorder. */
        {"BB_THREAD_QOS", "interactive"},
        {"BB_SELECTIVE_QOS", "1"},
        {"BB_FMOD_QOS", "interactive"},
        {"BB_FRAME_WORKER_QOS", "initiated"},
        {"BB_WORKER_QOS", "default"},
        {"BB_BG_QOS", "utility"},
        {"BB_RT_THREADS", "1"},
        {"BB_LATENCY_CRITICAL", "1"},
        /* Off on iOS: background draw-prep workers starve on 6-core iPhones while still adding
         * submission scan overhead on the GPU thread. */
        {"BB_PREP_WORKERS", "0"},
        /* Off on iOS: native runAndWait backoff regressed 30 FPS pacing in the serious thermal
         * state on device (28.0-29.2 vs 29.9-30.0 FPS); BB_JOB_WAIT_BACKOFF=1 enables it. */
        {"BB_JOB_WAIT_BACKOFF", "0"},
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
#else
        {"BB_LANGUAGE", "1"}, {"BB_UI_LANGUAGE", "en"}, {"BB_FRAME_STATS", "1"},
        {"BB_TEST_CLOCK", clock_file}, /* scripts/ios/trial.sh: when it closes the app */
        {"BB_TEST_TITLE", "iOS PoC P2: Metal on the iPhone"},
        {"BB_TEST_DETAIL", "Native 1080p, recompiled library, no JIT, file-backed guest memory"},
#endif
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(*defaults); ++i) setenv(defaults[i][0], defaults[i][1], 0);
    /* 3840 MiB on >=11 GiB devices with >=7 GiB process memory headroom avoids the mid-play
     * 512 MiB PoolPieces eviction and re-import hitches seen at 3072 MiB (where v9 peaked at
     * 5,010 MiB; adding 768 MiB yields ~5.8 GiB, which may pass the 5,376 MiB 70% idle-eviction
     * trigger but stays below the 6,528 MiB pressure mark and ~8 GiB entitled limit). Keep
     * 3072 MiB on smaller-RAM or unentitled builds so they stay clear of critical texture GC. */
    uint64_t phys_mem = 0;
    size_t phys_sz = sizeof(phys_mem);
    const int has_11gib = sysctlbyname("hw.memsize", &phys_mem, &phys_sz, NULL, 0) == 0 &&
                          phys_sz == sizeof(phys_mem) && phys_mem >= (11ULL << 30) &&
                          os_proc_available_memory() >= (7ULL << 30);
    setenv("BB_POOL_BUDGET_MB", has_11gib ? "3840" : "3072", 0);
    /* Native 30 FPS and <=30 FPS limited modes sleep on 60 Hz vblanks. Limited 31..120 FPS modes
     * use 120 Hz (lim_fps > 0 keeps immediate flips active in PresentThread). Unlimited 60/90/uncap
     * modes and limits above 120 stay at 480 Hz so PresentThread remains uncapped and flips
     * immediately. BB_FRAME_HOOKS=0 is keyed on BB_FPS because it makes runtime_patches.c apply
     * that mode's community patches. */
    const char *fps_env = getenv("BB_FPS");
    const char *fps_lim = getenv("BB_FPS_LIMIT");
    const int mode_fps = (!fps_env || !*fps_env || !strcmp(fps_env, "uncap")) ? 480 : atoi(fps_env);
    const int lim_fps = (fps_lim && *fps_lim) ? atoi(fps_lim) : 0;
    const int eff_target_fps =
        (lim_fps > 0 && (mode_fps <= 0 || lim_fps < mode_fps)) ? lim_fps : mode_fps;
    if (mode_fps > 0 && mode_fps <= 30) {
        setenv("BB_FRAME_HOOKS", "0", 0);
        setenv("BB_VBLANK_HZ", "60", 0);
    } else if (eff_target_fps > 0 && eff_target_fps <= 30) {
        setenv("BB_VBLANK_HZ", "60", 0);
    } else if (lim_fps > 0 && eff_target_fps > 30 && eff_target_fps <= 120) {
        setenv("BB_VBLANK_HZ", "120", 0);
    } else {
        setenv("BB_VBLANK_HZ", "480", 0);
    }
    if (app_diag_enabled()) {
        /* Diagnostic setting only; kept outside defaults[] so normal launches skip it. */
        setenv("BB_LONG_FRAMES", "60", 0);
    }
    /* Log active feature and diagnostic switches on every launch. */
    {
        static const struct env_switch cfg_vars[] = {
            {"hoist_tess", "BB_HOIST_TESS", "1"},
            {"tex_layer", "BB_TEX_LAYER", "native"},
            {"tex_stats", "BB_TEX_LAYER_STATS", "0"},
            {"tess_diag", "BB_TESS_DIAG", "0"},
            {"prefetch_nop", "BB_NATIVE_PREFETCH_NOP", "1"},
            {"render_boundary", "BB_RENDER_BOUNDARY", "direct"},
            {"rb_stats", "BB_RENDER_BOUNDARY_STATS", "0"},
            {"surface_ops", "BB_NATIVE_SURFACE_OPS", "1"},
            {"havok_native", "BB_NATIVE_HAVOK", "1"},
            {"skel_native", "BB_NATIVE_SKEL", "1"},
            {"fmod_native", "BB_NATIVE_FMOD", "1"},
            {"fenced", "BB_METAL_FENCED_ORDERING", "0"},
            {"rt_threads", "BB_RT_THREADS", "1"},
            {"display_hz", "BB_DISPLAY_HZ", "auto"},
            {"rec_spin", "BB_RECORDER_SPIN_US", "20"},
            {"bind_spin", "BB_BIND_SPIN_US", "100"},
            {"honest_flush_us", "BB_HONEST_FLUSH_US", "2000"},
            {"honest_idle_us", "BB_HONEST_IDLE_MIN_US", "0"},
            {"submit_ahead", "BB_SUBMIT_AHEAD", "0"},
            {"honest_flips", "BB_HONEST_FLIPS", "1"},
            {"aniso", "BB_ANISO", "4"},
            {"pacer_spin_us", "BB_PACER_SPIN_US", "500"},
            {"long_frames", "BB_LONG_FRAMES", "0"},
        };
        log_env_switches("iOS config:", cfg_vars, sizeof(cfg_vars) / sizeof(cfg_vars[0]));
    }
    {
        const char *fc = getenv("BB_FREE_CHECK");
        const char *hs = getenv("BB_HEAP_SITES");
        const int fc_on = fc && fc[0] == '1';
        const int hs_on = hs && hs[0] == '1';
        if (fc_on || hs_on) {
            printf("iOS PoC: WARNING: heavy heap diagnostic enabled (BB_FREE_CHECK=%s BB_HEAP_SITES=%s); "
                   "disable crash diagnostics or clear extra env vars for normal play\n",
                   fc_on ? fc : "0", hs_on ? hs : "0");
        }
    }
#ifdef BB_IOS_IN_LAUNCHER
    bb_ios_install_audio_bg_observers();
    bb_ios_set_display_hz(resolve_display_hz(eff_target_fps));
#endif
#ifdef BB_IOS_IN_LAUNCHER
    /* Opt-in automated Wi-Fi test harness (devicectl launch with BB_IOS_TEST=1).
     * Zero effect during normal user launches. */
    if (app_switch_on("BB_IOS_TEST")) {
        setup_test_io(documents, 1);
        setenv("BB_FRAME_STATS", "1", 0);
        setenv("BB_AUDIO_STATS", "1", 0);
        setenv("BB_LOG_LONG_CB_MS", "25", 0);
        const char *m = getenv("BB_TEST_MODS_ENABLED");
        if (m && *m) {
            setenv("BB_MODS_ENABLED", m, 1);
        }
        if (app_switch_on("BB_IOS_CLEAR_CACHE")) {
            char cache_dir[1200], mtl_dir[1300];
            snprintf(cache_dir, sizeof(cache_dir), "%s/cache", user_dir);
            /* The CUSA*-arm64-srt entries (up to 16; more are reported), named before any is removed. */
            DIR *cd = opendir(cache_dir);
            if (cd) {
                char srt_names[16][256];
                unsigned srt_n = 0, srt_more = 0;
                errno = 0;
                for (struct dirent *e; (e = readdir(cd)); errno = 0) {
                    if (strncmp(e->d_name, "CUSA", 4) != 0 || !strstr(e->d_name, "-arm64-srt")) continue;
                    if (srt_n < 16) snprintf(srt_names[srt_n++], sizeof(srt_names[0]), "%s", e->d_name);
                    else ++srt_more;
                }
                if (errno) printf("iOS PoC: could not read all of %s (%s)\n", cache_dir, strerror(errno));
                closedir(cd);
                for (unsigned i = 0; i < srt_n; ++i) {
                    char srt_path[1400];
                    if ((size_t)snprintf(srt_path, sizeof(srt_path), "%s/%s", cache_dir, srt_names[i]) >= sizeof(srt_path)) {
                        printf("iOS PoC: could not remove %s/%s (path too long)\n", cache_dir, srt_names[i]);
                        continue;
                    }
                    struct stat st;
                    if (lstat(srt_path, &st) == 0 && S_ISDIR(st.st_mode)) clear_cache_dir(srt_path);
                    else if (unlink(srt_path) != 0) printf("iOS PoC: could not remove %s (%s)\n", srt_path, strerror(errno));
                }
                if (srt_more) printf("iOS PoC: %u more CUSA*-arm64-srt caches left in %s\n", srt_more, cache_dir);
            } else if (errno != ENOENT) {
                printf("iOS PoC: could not read %s (%s)\n", cache_dir, strerror(errno));
            }
            snprintf(mtl_dir, sizeof(mtl_dir), "%s/metal-shadow", cache_dir);
            clear_cache_dir(mtl_dir);
        }
        static const struct env_switch test_vars[] = {
            {"archive", "BB_METAL_ARCHIVE", "(unset)"},
            {"pool_piece", "BB_POOL_PIECE_MB", "(unset)"},
            {"pool_split", "BB_POOL_SPLIT", "(unset)"},
            {"fenced", "BB_METAL_FENCED_ORDERING", "(unset)"},
            {"barriers", "BB_BARRIERS_IN_PASS", "(unset)"},
            {"copies_compute", "BB_COPIES_AS_COMPUTE", "(unset)"},
            {"mrt_const", "BB_MRT_CONSTANTS", "(unset)"},
            {"mods", "BB_MODS_ENABLED", "(unset)"},
            {"rec_thread", "BB_VK_RECORD_THREAD", "(unset)"},
            {"rec_threads", "BB_VK_RECORD_THREADS", "(unset)"},
            {"hoist", "BB_HOIST_COPIES", "(unset)"},
            {"hoist_tess", "BB_HOIST_TESS", "(unset)"},
            {"async_sub", "BB_ASYNC_SUBMIT", "(unset)"},
            {"rec_qos", "BB_RECORDER_QOS", "interactive"},
            {"rec_spin_us", "BB_RECORDER_SPIN_US", "(auto)"},
            {"promo_pace", "BB_PROMOTION_PACING", "1"},
            {"present_min_ms", "BB_PRESENT_MIN_MS", "(auto)"},
            {"display_hz", "BB_DISPLAY_HZ", "auto"},
            {"vblank", "BB_VBLANK_HZ", "(unset)"},
            {"frame_hooks", "BB_FRAME_HOOKS", "(unset)"},
            {"residency_batch", "BB_RESIDENCY_BATCH", "(unset)"},
            {"selective_qos", "BB_SELECTIVE_QOS", "(unset)"},
            {"fmod_qos", "BB_FMOD_QOS", "(unset)"},
            {"frame_worker_qos", "BB_FRAME_WORKER_QOS", "(unset)"},
            {"worker_qos", "BB_WORKER_QOS", "(unset)"},
            {"havok_qos", "BB_HAVOK_QOS", "(unset)"},
            {"bg_qos", "BB_BG_QOS", "(unset)"},
            {"rt_threads", "BB_RT_THREADS", "1"},
            {"thermal_step", "BB_THERMAL_STEP_DOWN", "0"},
            {"lat_crit", "BB_LATENCY_CRITICAL", "(unset)"},
            {"ncpu", "BB_GUEST_NCPU", "(unset)"},
            {"mutex_norm", "BB_MUTEX_FAST_NORMAL", "(unset)"},
            {"job_wait", "BB_JOB_WAIT_BACKOFF", "(unset)"},
        };
        log_env_switches("iOS test:", test_vars, sizeof(test_vars) / sizeof(test_vars[0]));
    }
#endif
#ifndef BB_IOS_IN_LAUNCHER
    /* bbport.ini's starting values for the standalone test app (the launcher build owns output_res
     * via ios_output): FPS counter on, large, bottom left (clear of the top test banner). */
    FILE *ini = fopen(config, "r");
    char line[256];
    int has_position = 0;
    while (ini && fgets(line, sizeof(line), ini)) has_position |= !strncmp(line, "fps_position=", 13);
    if (ini) fclose(ini);
    if (!has_position && (ini = fopen(config, "a"))) {
        fputs("show_fps=1\nfps_size=big\nfps_position=bottom_left\noutput_res=960x540\n", ini);
        fclose(ini);
    }
#endif
    printf("iOS PoC: Documents %s, recompiled library %s\n", documents,
           access(library, R_OK) ? "missing (interpreter only)" : library);
    if (app_diag_enabled()) app_report_address_space();
    if (app_switch_on("BB_IOS_GUARD_TEST")) app_guard_test();
    if (app_switch_on("BB_IOS_METAL_TEST")) bb_ios_metal_test((unsigned)strtoul(getenv("BB_IOS_METAL_TEST"), NULL, 10));
    if (app_switch_on("BB_IOS_FILE_TEST")) app_file_memory_test((unsigned)strtoul(getenv("BB_IOS_FILE_TEST"), NULL, 10));
    if (app_switch_on("BB_IOS_PROBE_ONLY")) for (;;) { SDL_PumpEvents(); SDL_Delay(100); }
    if (app_diag_enabled()) {
        pthread_t reporter;
        if (!pthread_create(&reporter, NULL, app_address_space_report, NULL)) pthread_detach(reporter);
    }
    if (!app_switch_on("BB_IOS_CPU_ONLY")) {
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
    static AppRoom room, last;
    app_measure_room(&last);
    app_print_room("after the launcher's window was destroyed", &last);
    for (int tick = 0, steady = 0; tick < 30 && steady < 10; ++tick) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
        malloc_zone_pressure_relief(NULL, 0);
        app_measure_room(&room);
        if (room.used == last.used && room.largest == last.largest) {
            ++steady;
            continue;
        }
        steady = 0;
        char when[64];
        snprintf(when, sizeof(when), "%.1f s later", (tick + 1) / 10.0);
        app_print_room(when, &room);
        last = room;
    }
    app_report_room("when the game starts");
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
    app_attach_log();
    SDL_SetMainReady();
    /* On narrow folded iPhones, lock SDL's window to landscape; on unfolded iPhone Duo / iPad-class
     * displays, allow all orientations so SDL does not fight the windowing geometry. */
    if (!bb_ios_is_large_display())
        SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    /* BB_IOS_EVENT_LOG=1: SDL logs its events (into the log): does a touch reach SDL? */
    if (app_switch_on("BB_IOS_EVENT_LOG")) SDL_SetHint(SDL_HINT_EVENT_LOGGING, "1");
    bb_ios_landscape();
    app_report_room("when the game starts");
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
