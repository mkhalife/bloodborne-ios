/* Early log redirection, tee thread, log rotation, exit/abort backtraces, early
 * BB_GPU_USER_DIR and WebKit heap env setup, and the early free-block probe.
 * Link app_log.o before app_diag.o and app_main.o so constructor(100) runs first. */
#include "app_internal.h"

#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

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
void app_attach_log(void) {
    if (log_fd < 0 || pipe_fds[1] < 0) return;
    dup2(pipe_fds[1], 1);
    /* stderr straight into the file: the runtime's fault report is written there and then
     * _exit(1) ends the tee thread, so through the pipe it was lost. */
    dup2(log_fd, 2);
}

/* Before the app exits: what is still in the log's pipe reaches the file and the console (exit
 * ends the tee thread with it, and a runtime that stops at once left an empty log). At most 2 s. */
void app_drain_log(void) {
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
    app_drain_log();
}

/* An abort (also before main, in an initializer): the backtrace, then the address space left, into
 * the log. No stdio streams or heap here: app_report_room measures into a static buffer and writes
 * to the descriptor with dprintf. The backtrace goes first, so a fault in the report loses only the
 * report. */
static void abort_backtrace(int sig) {
    static const char msg[] = "iOS PoC: SIGABRT received; backtrace:\n";
    (void)write(2, msg, sizeof(msg) - 1);
    void *frames[64];
    const int count = backtrace(frames, 64);
    backtrace_symbols_fd(frames, count, 2);
    app_report_room("at the abort");
    _exit(128 + sig);
}

__attribute__((constructor(100))) static void app_log_init(void) {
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
        app_attach_log();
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
    /* Probe before platform.c's constructor(101) reserves the guest ranges. */
    app_probe_early_free_end();
}

#ifdef BB_IOS_IN_LAUNCHER
/* WebKit's allocators reserve address space in the app's own process: 256 MiB tagged 53 (bmalloc)
 * and 256-512 MiB tagged 63 (JavaScriptCore) at Play, of the ~2 GiB the game's start also needs.
 * The system allocator instead (Malloc=1) and no Gigacage: set before the web view is made.
 * BB_IOS_WEBKIT_HEAP=1 leaves WebKit's own (comparisons). */
__attribute__((constructor(100))) static void small_webkit_heap(void) {
    if (app_switch_on("BB_IOS_WEBKIT_HEAP")) return;
    setenv("Malloc", "1", 0);
    setenv("GIGACAGE_ENABLED", "no", 0);
}
#endif
