#ifndef BB_IOS_APP_INTERNAL_H
#define BB_IOS_APP_INTERNAL_H

#include <mach/mach.h>

/* Memory summary for the low address space below the shared cache. */
typedef struct { vm_size_t largest, used, by_tag[256]; } AppRoom;

/* app_main.c */
int app_switch_on(const char *name);

/* app_log.c */
void app_attach_log(void);
void app_drain_log(void);

/* app_diag.c */
int app_diag_enabled(void);
void app_probe_early_free_end(void);
void app_measure_room(AppRoom *room);
void app_print_room(const char *when, const AppRoom *room);
void app_report_room(const char *when);
void app_report_address_space(void);
void *app_address_space_report(void *unused);
void app_guard_test(void);
void app_file_memory_test(unsigned mib);

#ifdef BB_IOS_IN_LAUNCHER
/* orientation.m */
void bb_ios_set_display_hz(int hz);
void bb_ios_install_audio_bg_observers(void);
#endif

#endif
