#ifndef NOX_PERF_3DS_H
#define NOX_PERF_3DS_H

#pragma pack(push)
#pragma pack()

#include <stdbool.h>
#include <stdint.h>

/*
 * Issue #49: Drw sub-phase buckets for the gameplay top-screen path. Every bucket is
 * accumulated by caller-level svcGetSystemTick() laps (a few per frame, never inside
 * per-pixel loops). NOX_3DS_DRW_OTH is never measured directly: it is derived as
 * Drw - sum(other buckets) per frame so the parts always add up to Drw.
 */
typedef enum {
    NOX_3DS_DRW_CLI = 0, /* sub_435F80 client update around the world draw (input, client net, drawables) */
    NOX_3DS_DRW_VIS,     /* sub_496150 line-of-sight / visibility polygon */
    NOX_3DS_DRW_LIT,     /* [3807132] light map build: sub_468F80 (16-bit) / sub_484E60 (8-bit) */
    NOX_3DS_DRW_FLR,     /* sub_481C20 floors: tex sub_4815E0 + sub_481900 / flat sub_481770 */
    NOX_3DS_DRW_OCC,     /* sub_4C5500 unseen-area (fog-of-war) span fill */
    NOX_3DS_DRW_WAL,     /* wall gather + sub_473C10 back walls, then front walls (80812) */
    NOX_3DS_DRW_OBJ,     /* sub_4754F0 gather, sub_475F10/sub_475FE0, sub_4773C0, qsort, depth-sorted draw */
    NOX_3DS_DRW_FX,      /* sub_4AFD40 client effect list, sub_4C5060 rays, sub_44D9F0(0) fades */
    NOX_3DS_DRW_OVL,     /* top overlays: HP/MP bars, sub_4738E0, mainloop sub_431720 + cursor/tooltip */
    NOX_3DS_DRW_OTH,     /* derived remainder: Drw - sum(above) */
    NOX_3DS_DRW_COUNT
} nox_3ds_drw_phase_t;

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
    /* Issue #49 split timers (appended; ms x10 averaged over the HUD window) */
    uint16_t drw_sub_ms_x10[NOX_3DS_DRW_COUNT];
    uint16_t cnv_eng_ms_x10;   /* engine present sub_4AD170 (+ cursor blit) */
    uint16_t cnv_prep_ms_x10;  /* prepare_frame_slot: cache flush / staging copy (top) */
    uint16_t cnv_gx_ms_x10;    /* enqueue_frame_upload: blocking C3D_SyncDisplayTransfer (top) */
    uint16_t aud_ms_x10;       /* AIL_serve(): Miles timer dispatch + ndsp pump */
    uint16_t aud_pump_ms_x10;  /* nox_3ds_audio_pump() part of aud */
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
