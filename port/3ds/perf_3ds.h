#ifndef NOX_PERF_3DS_H
#define NOX_PERF_3DS_H

#pragma pack(push)
#pragma pack()

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool     valid;
    uint16_t fps_x10;
    uint16_t cpu_ms_x10;
    uint16_t gpu_ms_x10;
    uint16_t sim_ms_x10;
    uint16_t drw_ms_x10;
    uint16_t cnv_ms_x10;
    uint16_t bot_ms_x10;
    uint16_t vp_w;
    uint8_t  tex_floors;
} nox_3ds_perf_snapshot_t;

uint64_t nox_3ds_perf_consume_main_sleep_ticks(void);
void     nox_3ds_perf_hud_update(const nox_3ds_perf_snapshot_t *snap);
void     nox_3ds_perf_get_snapshot(nox_3ds_perf_snapshot_t *out);
void     nox_3ds_perf_log_sample(const nox_3ds_perf_snapshot_t *snap);
void     nox_3ds_perf_log_flush(void);
bool     nox_3ds_perf_hud_is_enabled(void);
void     nox_3ds_perf_hud_toggle(void);
void     nox_3ds_perf_hud_draw_bottom(int target_w, int target_h);
void     nox_3ds_font_show_custom_toast(const char *msg, bool green);

#pragma pack(pop)

#endif
