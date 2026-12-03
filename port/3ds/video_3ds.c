#include "platform_3ds.h"
#include "perf_3ds.h"

#include <3ds.h>
#include <citro2d.h>
#include <citro3d.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SDL_FMT_RGB565   0x15151002u
#define SDL_FMT_RGBA5551 0x15421002u

typedef struct {
    C3D_Tex                  tex;
    uint16_t                *staging;
    bool                     inited;
    bool                     in_vram;
    bool                     has_content;
    GPU_TEXCOLOR             fmt;
    GPU_TEXTURE_FILTER_PARAM filter;
} nox_3ds_tex_slot_t;

static bool               s_video_inited = false;
static C3D_RenderTarget  *s_top_target = NULL;
static C3D_RenderTarget  *s_bot_target = NULL;
static nox_3ds_tex_slot_t s_top_slot;
static nox_3ds_tex_slot_t s_bot_slot;
static float              s_gamma = 1.0f;

#define PERF_RING_LEN  30
#define BOT_STRIP_H    8
#define BOT_MAX_STRIPS 64

typedef struct {
    float wall_ms;
    float cpu_ms;
    float gpu_ms;
    float sim_ms;
    float drw_ms;
    float cnv_ms;
    float bot_ms;
    /* Issue #49 split timers */
    float drw_sub_ms[NOX_3DS_DRW_COUNT];
    float cnv_eng_ms;
    float cnv_prep_ms;
    float cnv_gx_ms;
    float aud_ms;
    float aud_pump_ms;
} perf_frame_sample_t;

static perf_frame_sample_t s_perf_ring[PERF_RING_LEN];
static uint32_t            s_perf_ring_head = 0;
static uint32_t            s_perf_ring_count = 0;
static u64                 s_post_present_tick = 0;
static u64                 s_pending_sim_ticks = 0;
static u64                 s_pending_drw_ticks = 0;
static u64                 s_pending_cnv_ticks = 0;
static u64                 s_pending_bot_ticks = 0;
static u64                 s_pending_drw_sub_ticks[NOX_3DS_DRW_COUNT];
static u64                 s_pending_aud_ticks = 0;
static u64                 s_pending_aud_pump_ticks = 0;
static uint32_t            s_perf_window_ms = 0;
static u32                 s_last_vb0 = 0;
static bool                s_have_last_vb0 = false;

static bool                s_bot_clear_inited = false;
static uint16_t            s_bot_last_clear_rgb555 = 0;
static uint64_t            s_bot_sw_dirty_mask = ~0ULL;
static uint64_t            s_bot_bb_dirty_mask = ~0ULL;
static int                 s_bot_upload_y0 = 0;
static int                 s_bot_upload_y1 = NOX_3DS_LOGICAL_H;

void nox_3ds_bot_reset_dirty(void)
{
    s_bot_clear_inited = false;
    s_bot_sw_dirty_mask = ~0ULL;
    s_bot_bb_dirty_mask = ~0ULL;
    s_bot_upload_y0 = 0;
    s_bot_upload_y1 = NOX_3DS_LOGICAL_H;
}

void nox_3ds_bot_note_cursor_blit(int h)
{
    s_bot_bb_dirty_mask = ~0ULL;
    s_bot_upload_y0 = 0;
    s_bot_upload_y1 = (h > 0) ? h : NOX_3DS_LOGICAL_H;
}

static inline void fill_u32_burst(uint32_t * __restrict dst32, uint32_t pair, size_t n32)
{
    while (n32 >= 8u) {
        dst32[0] = pair;
        dst32[1] = pair;
        dst32[2] = pair;
        dst32[3] = pair;
        dst32[4] = pair;
        dst32[5] = pair;
        dst32[6] = pair;
        dst32[7] = pair;
        dst32 += 8;
        n32 -= 8u;
    }
    while (n32-- > 0u) {
        *dst32++ = pair;
    }
}

void nox_3ds_bot_fast_begin(uint16_t *swbuf, int w, int h, uint16_t clear_rgb555)
{
    if (!swbuf || w <= 0 || h <= 0)
        return;

    int strips = (h + BOT_STRIP_H - 1) / BOT_STRIP_H;
    uint32_t pair = ((uint32_t)clear_rgb555 << 16) | (uint32_t)clear_rgb555;

    if (!s_bot_clear_inited ||
        clear_rgb555 != s_bot_last_clear_rgb555 ||
        strips > BOT_MAX_STRIPS ||
        (w & 1) != 0 ||
        (((uintptr_t)swbuf) & 3u) != 0u) {
        size_t count = (size_t)w * (size_t)h;
        if (clear_rgb555 == 0u) {
            memset(swbuf, 0, count * sizeof(uint16_t));
        } else if ((((uintptr_t)swbuf) & 3u) == 0u) {
            fill_u32_burst((uint32_t *)(void *)swbuf, pair, count >> 1);
            if (count & 1u)
                swbuf[count - 1u] = clear_rgb555;
        } else {
            for (size_t i = 0; i < count; ++i)
                swbuf[i] = clear_rgb555;
        }
        s_bot_last_clear_rgb555 = clear_rgb555;
        s_bot_clear_inited = (strips <= BOT_MAX_STRIPS && (w & 1) == 0 && (((uintptr_t)swbuf) & 3u) == 0u);
        s_bot_sw_dirty_mask = 0ULL;
        s_bot_bb_dirty_mask = ~0ULL;
        return;
    }

    uint64_t mask = s_bot_sw_dirty_mask;
    for (int s = 0; s < strips && mask != 0ULL; ++s, mask >>= 1) {
        if (!(mask & 1ULL))
            continue;
        int y0 = s * BOT_STRIP_H;
        int rows = h - y0;
        if (rows > BOT_STRIP_H)
            rows = BOT_STRIP_H;
        uint32_t *dst32 = (uint32_t *)(void *)(swbuf + (size_t)y0 * (size_t)w);
        size_t n32 = ((size_t)rows * (size_t)w) >> 1;
        if (clear_rgb555 == 0u)
            memset(dst32, 0, n32 * sizeof(uint32_t));
        else
            fill_u32_burst(dst32, pair, n32);
    }
    s_bot_sw_dirty_mask = 0ULL;
}

int nox_3ds_bot_fast_end(uint16_t * const *swrows, int w, int h,
                         void *dst_pixels, int dst_pitch)
{
    if (!swrows || !dst_pixels || w <= 0 || h <= 0 || dst_pitch <= 0)
        return 0;

    const int blocks16 = w >> 4;
    const int rem = w & 15;
    const uint32_t mask555 = 0x7FFF7FFFu;
    const uint32_t alpha1  = 0x00010001u;

    int strips = (h + BOT_STRIP_H - 1) / BOT_STRIP_H;
    bool can_strip = s_bot_clear_inited &&
                     strips <= BOT_MAX_STRIPS &&
                     (w & 15) == 0 &&
                     (dst_pitch & 3) == 0 &&
                     ((((uintptr_t)swrows[0] | (uintptr_t)dst_pixels) & 3u) == 0u);

    if (!can_strip) {
        for (int y = 0; y < h; ++y) {
            const uint16_t *src = swrows[y];
            uint16_t *dst = (uint16_t *)(void *)((uint8_t *)dst_pixels + (size_t)y * (size_t)dst_pitch);
            int b = blocks16;
            if ((((uintptr_t)src | (uintptr_t)dst) & 3u) == 0u) {
                const uint32_t * __restrict src32 = (const uint32_t *)(const void *)src;
                uint32_t * __restrict dst32 = (uint32_t *)(void *)dst;
                while (b-- > 0) {
                    uint32_t w0 = src32[0], w1 = src32[1], w2 = src32[2], w3 = src32[3];
                    uint32_t w4 = src32[4], w5 = src32[5], w6 = src32[6], w7 = src32[7];
                    dst32[0] = ((w0 & mask555) << 1) | alpha1;
                    dst32[1] = ((w1 & mask555) << 1) | alpha1;
                    dst32[2] = ((w2 & mask555) << 1) | alpha1;
                    dst32[3] = ((w3 & mask555) << 1) | alpha1;
                    dst32[4] = ((w4 & mask555) << 1) | alpha1;
                    dst32[5] = ((w5 & mask555) << 1) | alpha1;
                    dst32[6] = ((w6 & mask555) << 1) | alpha1;
                    dst32[7] = ((w7 & mask555) << 1) | alpha1;
                    src32 += 8;
                    dst32 += 8;
                }
                src = (const uint16_t *)(const void *)src32;
                dst = (uint16_t *)(void *)dst32;
            } else {
                while (b-- > 0) {
                    for (int k = 0; k < 16; ++k)
                        dst[k] = (uint16_t)((src[k] << 1) | 1u);
                    src += 16;
                    dst += 16;
                }
            }
            for (int r = 0; r < rem; ++r)
                dst[r] = (uint16_t)((src[r] << 1) | 1u);
        }
        s_bot_sw_dirty_mask = ~0ULL;
        s_bot_bb_dirty_mask = ~0ULL;
        s_bot_upload_y0 = 0;
        s_bot_upload_y1 = h;
        return 1;
    }

    const uint32_t clear_pair = ((uint32_t)s_bot_last_clear_rgb555 << 16) | (uint32_t)s_bot_last_clear_rgb555;
    const uint32_t clear_5551 = ((clear_pair & mask555) << 1) | alpha1;
    const size_t row_u32 = (size_t)(w >> 1);
    uint64_t new_sw_dirty = 0ULL;
    uint64_t new_bb_dirty = 0ULL;
    int min_up_s = strips;
    int max_up_s = -1;

    for (int s = 0; s < strips; ++s) {
        int y0 = s * BOT_STRIP_H;
        int rows = h - y0;
        if (rows > BOT_STRIP_H)
            rows = BOT_STRIP_H;

        bool strip_dirty = false;
        for (int r = 0; r < rows && !strip_dirty; ++r) {
            const uint32_t * __restrict sp = (const uint32_t *)(const void *)swrows[y0 + r];
            int b = blocks16;
            while (b-- > 0) {
                uint32_t d = (sp[0] ^ clear_pair) | (sp[1] ^ clear_pair) |
                             (sp[2] ^ clear_pair) | (sp[3] ^ clear_pair) |
                             (sp[4] ^ clear_pair) | (sp[5] ^ clear_pair) |
                             (sp[6] ^ clear_pair) | (sp[7] ^ clear_pair);
                if (d != 0u) {
                    strip_dirty = true;
                    break;
                }
                sp += 8;
            }
        }

        uint64_t bit = 1ULL << s;
        if (strip_dirty) {
            new_sw_dirty |= bit;
            new_bb_dirty |= bit;
            if (s < min_up_s) min_up_s = s;
            if (s > max_up_s) max_up_s = s;

            for (int r = 0; r < rows; ++r) {
                const uint32_t * __restrict src32 = (const uint32_t *)(const void *)swrows[y0 + r];
                uint32_t * __restrict dst32 = (uint32_t *)(void *)((uint8_t *)dst_pixels + (size_t)(y0 + r) * (size_t)dst_pitch);
                int b = blocks16;
                while (b-- > 0) {
                    uint32_t w0 = src32[0], w1 = src32[1], w2 = src32[2], w3 = src32[3];
                    uint32_t w4 = src32[4], w5 = src32[5], w6 = src32[6], w7 = src32[7];
                    dst32[0] = ((w0 & mask555) << 1) | alpha1;
                    dst32[1] = ((w1 & mask555) << 1) | alpha1;
                    dst32[2] = ((w2 & mask555) << 1) | alpha1;
                    dst32[3] = ((w3 & mask555) << 1) | alpha1;
                    dst32[4] = ((w4 & mask555) << 1) | alpha1;
                    dst32[5] = ((w5 & mask555) << 1) | alpha1;
                    dst32[6] = ((w6 & mask555) << 1) | alpha1;
                    dst32[7] = ((w7 & mask555) << 1) | alpha1;
                    src32 += 8;
                    dst32 += 8;
                }
            }
        } else if (s_bot_bb_dirty_mask & bit) {
            /* Strip was dirty on a previous frame (e.g. Inventory/Dialog closed): wipe backbuffer strip cleanly */
            if (s < min_up_s) min_up_s = s;
            if (s > max_up_s) max_up_s = s;
            for (int r = 0; r < rows; ++r) {
                uint32_t * __restrict dst32 = (uint32_t *)(void *)((uint8_t *)dst_pixels + (size_t)(y0 + r) * (size_t)dst_pitch);
                fill_u32_burst(dst32, clear_5551, row_u32);
            }
        }
    }

    s_bot_sw_dirty_mask = new_sw_dirty;
    s_bot_bb_dirty_mask = new_bb_dirty;

    if (min_up_s > max_up_s) {
        if (s_bot_slot.inited && s_bot_slot.has_content) {
            s_bot_upload_y0 = 0;
            s_bot_upload_y1 = 0;
            return 2;
        }
        s_bot_upload_y0 = 0;
        s_bot_upload_y1 = h;
        return 1;
    }

    int uy0 = (min_up_s > 0) ? ((min_up_s - 1) * BOT_STRIP_H) : 0;
    int uy1 = (max_up_s + 2) * BOT_STRIP_H;
    if (uy1 > h) uy1 = h;
    s_bot_upload_y0 = uy0;
    s_bot_upload_y1 = uy1;
    return 1;
}

static uint16_t ms_to_x10_u16(float ms)
{
    if (ms <= 0.0f)
        return 0u;
    float v = ms * 10.0f + 0.5f;
    if (v >= 65535.0f)
        return 65535u;
    return (uint16_t)v;
}

static void perf_reset_pending_subphases(void)
{
    s_pending_sim_ticks = 0;
    s_pending_drw_ticks = 0;
    s_pending_cnv_ticks = 0;
    s_pending_bot_ticks = 0;
    memset(s_pending_drw_sub_ticks, 0, sizeof(s_pending_drw_sub_ticks));
    s_pending_aud_ticks = 0;
    s_pending_aud_pump_ticks = 0;
}

void nox_3ds_perf_drw_add(unsigned phase, uint64_t ticks)
{
    if (phase < (unsigned)NOX_3DS_DRW_OTH)
        s_pending_drw_sub_ticks[phase] += ticks;
}

void nox_3ds_perf_note_audio(uint64_t total_ticks, uint64_t pump_ticks)
{
    s_pending_aud_ticks += total_ticks;
    s_pending_aud_pump_ticks += pump_ticks;
}

static float perf_ticks_to_ms(u64 ticks)
{
    return (float)((double)ticks / CPU_TICKS_PER_MSEC);
}

void nox_3ds_perf_note_subphases(uint64_t sim_ticks, uint64_t drw_ticks,
                                 uint64_t cnv_ticks, uint64_t bot_ticks)
{
    s_pending_sim_ticks += sim_ticks;
    s_pending_drw_ticks += drw_ticks;
    s_pending_cnv_ticks += cnv_ticks;
    s_pending_bot_ticks += bot_ticks;
}

static void perf_record_completed_frame(u64 pre_vblank_tick, u64 sleep_ticks,
                                        u64 c3d_t0, u64 c3d_t1,
                                        u64 top_prep_ticks, u64 top_gx_ticks,
                                        u64 bot_prep_ticks, u64 bot_gx_ticks)
{
    uint32_t now_ms = nox_3ds_get_ticks_ms();
    if (s_perf_window_ms == 0)
        s_perf_window_ms = now_ms;

    if (s_post_present_tick != 0 && c3d_t1 > s_post_present_tick) {
        u64 wall_ticks = c3d_t1 - s_post_present_tick;
        u64 pre_ticks  = (pre_vblank_tick > s_post_present_tick) ? (pre_vblank_tick - s_post_present_tick) : 0;
        u64 act_pre    = (pre_ticks > sleep_ticks) ? (pre_ticks - sleep_ticks) : 0;
        u64 act_c3d    = (c3d_t1 > c3d_t0) ? (c3d_t1 - c3d_t0) : 0;
        u64 cnv_ticks  = s_pending_cnv_ticks + top_prep_ticks + top_gx_ticks;
        u64 bot_ticks  = s_pending_bot_ticks + bot_prep_ticks + bot_gx_ticks;

        perf_frame_sample_t *slot = &s_perf_ring[s_perf_ring_head];
        slot->wall_ms = (float)((double)wall_ticks / CPU_TICKS_PER_MSEC);
        slot->cpu_ms  = (float)((double)(act_pre + act_c3d) / CPU_TICKS_PER_MSEC);
        /* C3D_GetDrawingTime() calls libctru osTickCounterRead() -> exact PICA200 GPU ms */
        slot->gpu_ms  = C3D_GetDrawingTime();
        slot->sim_ms  = (float)((double)s_pending_sim_ticks / CPU_TICKS_PER_MSEC);
        slot->drw_ms  = (float)((double)s_pending_drw_ticks / CPU_TICKS_PER_MSEC);
        slot->cnv_ms  = (float)((double)cnv_ticks / CPU_TICKS_PER_MSEC);
        slot->bot_ms  = (float)((double)bot_ticks / CPU_TICKS_PER_MSEC);

        /* Issue #49: Drw sub-phases; OTH = Drw - sum(measured) so the parts add up to Drw. */
        u64 drw_sub_sum = 0;
        for (unsigned p = 0; p < (unsigned)NOX_3DS_DRW_OTH; ++p) {
            drw_sub_sum += s_pending_drw_sub_ticks[p];
            slot->drw_sub_ms[p] = perf_ticks_to_ms(s_pending_drw_sub_ticks[p]);
        }
        slot->drw_sub_ms[NOX_3DS_DRW_OTH] = perf_ticks_to_ms(
            (s_pending_drw_ticks > drw_sub_sum) ? (s_pending_drw_ticks - drw_sub_sum) : 0);
        /* Cnv = engine present (GAME1 sub_4AD170 window) + top prep + top GX transfer wait */
        slot->cnv_eng_ms  = perf_ticks_to_ms(s_pending_cnv_ticks);
        slot->cnv_prep_ms = perf_ticks_to_ms(top_prep_ticks);
        slot->cnv_gx_ms   = perf_ticks_to_ms(top_gx_ticks);
        slot->aud_ms      = perf_ticks_to_ms(s_pending_aud_ticks);
        slot->aud_pump_ms = perf_ticks_to_ms(s_pending_aud_pump_ticks);

        s_perf_ring_head = (s_perf_ring_head + 1u) % PERF_RING_LEN;
        if (s_perf_ring_count < PERF_RING_LEN)
            ++s_perf_ring_count;
    }

    perf_reset_pending_subphases();
    (void)nox_3ds_perf_consume_main_sleep_ticks();
    s_post_present_tick = c3d_t1;

    uint32_t elapsed = now_ms - s_perf_window_ms;
    if (elapsed >= 500u && s_perf_ring_count > 0) {
        float sum_wall = 0.0f, sum_cpu = 0.0f, sum_gpu = 0.0f;
        float sum_sim = 0.0f, sum_drw = 0.0f, sum_cnv = 0.0f, sum_bot = 0.0f;
        float sum_drw_sub[NOX_3DS_DRW_COUNT];
        float sum_cnv_eng = 0.0f, sum_cnv_prep = 0.0f, sum_cnv_gx = 0.0f;
        float sum_aud = 0.0f, sum_aud_pump = 0.0f;
        memset(sum_drw_sub, 0, sizeof(sum_drw_sub));
        for (uint32_t i = 0; i < s_perf_ring_count; ++i) {
            sum_wall += s_perf_ring[i].wall_ms;
            sum_cpu  += s_perf_ring[i].cpu_ms;
            sum_gpu  += s_perf_ring[i].gpu_ms;
            sum_sim  += s_perf_ring[i].sim_ms;
            sum_drw  += s_perf_ring[i].drw_ms;
            sum_cnv  += s_perf_ring[i].cnv_ms;
            sum_bot  += s_perf_ring[i].bot_ms;
            for (unsigned p = 0; p < (unsigned)NOX_3DS_DRW_COUNT; ++p)
                sum_drw_sub[p] += s_perf_ring[i].drw_sub_ms[p];
            sum_cnv_eng  += s_perf_ring[i].cnv_eng_ms;
            sum_cnv_prep += s_perf_ring[i].cnv_prep_ms;
            sum_cnv_gx   += s_perf_ring[i].cnv_gx_ms;
            sum_aud      += s_perf_ring[i].aud_ms;
            sum_aud_pump += s_perf_ring[i].aud_pump_ms;
        }
        float inv_n = 1.0f / (float)s_perf_ring_count;
        float avg_wall = sum_wall * inv_n;
        float fps = (avg_wall > 0.1f) ? (1000.0f / avg_wall) : 0.0f;

        int vp_w = NOX_3DS_VP_W;
        nox_3ds_get_top_viewport(NULL, NULL, NULL, NULL, &vp_w, NULL);

        nox_3ds_perf_snapshot_t snap;
        memset(&snap, 0, sizeof(snap));
        snap.valid      = true;
        snap.fps_x10    = ms_to_x10_u16(fps);
        snap.cpu_ms_x10 = ms_to_x10_u16(sum_cpu * inv_n);
        snap.gpu_ms_x10 = ms_to_x10_u16(sum_gpu * inv_n);
        snap.sim_ms_x10 = ms_to_x10_u16(sum_sim * inv_n);
        snap.drw_ms_x10 = ms_to_x10_u16(sum_drw * inv_n);
        snap.cnv_ms_x10 = ms_to_x10_u16(sum_cnv * inv_n);
        snap.bot_ms_x10 = ms_to_x10_u16(sum_bot * inv_n);
        snap.vp_w       = (uint16_t)vp_w;
        snap.tex_floors = nox_3ds_get_textured_floors() ? 1u : 0u;
        for (unsigned p = 0; p < (unsigned)NOX_3DS_DRW_COUNT; ++p)
            snap.drw_sub_ms_x10[p] = ms_to_x10_u16(sum_drw_sub[p] * inv_n);
        snap.cnv_eng_ms_x10  = ms_to_x10_u16(sum_cnv_eng * inv_n);
        snap.cnv_prep_ms_x10 = ms_to_x10_u16(sum_cnv_prep * inv_n);
        snap.cnv_gx_ms_x10   = ms_to_x10_u16(sum_cnv_gx * inv_n);
        snap.aud_ms_x10      = ms_to_x10_u16(sum_aud * inv_n);
        snap.aud_pump_ms_x10 = ms_to_x10_u16(sum_aud_pump * inv_n);

        nox_3ds_perf_hud_update(&snap);
        nox_3ds_perf_log_sample(&snap);
        nox_3ds_state_mut()->fps = (uint32_t)(fps + 0.5f);
        s_perf_window_ms = now_ms;
    }
}

static GPU_TEXCOLOR gpu_fmt_for_sdl(uint32_t sdl_format)
{
    if (sdl_format == SDL_FMT_RGB565)
        return GPU_RGB565;
    return GPU_RGBA5551;
}

static GX_TRANSFER_FORMAT gx_fmt_for_sdl(uint32_t sdl_format)
{
    if (sdl_format == SDL_FMT_RGB565)
        return GX_TRANSFER_FMT_RGB565;
    return GX_TRANSFER_FMT_RGB5A1;
}

static bool ensure_tex_slot(nox_3ds_tex_slot_t *slot, GPU_TEXCOLOR fmt, const char *label)
{
    if (slot->inited && slot->fmt == fmt)
        return true;

    if (slot->inited) {
        C3D_TexDelete(&slot->tex);
        slot->inited = false;
        slot->has_content = false;
    }

    slot->in_vram = C3D_TexInitVRAM(&slot->tex, NOX_3DS_TEX_W, NOX_3DS_TEX_H, fmt);
    if (!slot->in_vram) {
        if (!C3D_TexInit(&slot->tex, NOX_3DS_TEX_W, NOX_3DS_TEX_H, fmt)) {
            fprintf(stderr, "[video3ds] ERROR: C3D_TexInit(%s %ux%u, fmt=%d) failed\n",
                    label, NOX_3DS_TEX_W, NOX_3DS_TEX_H, (int)fmt);
            return false;
        }
    }

    slot->filter = GPU_LINEAR;
    C3D_TexSetFilter(&slot->tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&slot->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    slot->fmt = fmt;
    slot->inited = true;
    slot->has_content = false;

    fprintf(stderr, "[video3ds] %s tex %ux%u (%s, %s)\n",
            label, NOX_3DS_TEX_W, NOX_3DS_TEX_H,
            slot->in_vram ? "VRAM" : "FCRAM",
            (fmt == GPU_RGB565) ? "RGB565" : "RGBA5551");
    return true;
}

static bool prepare_frame_slot(nox_3ds_tex_slot_t *slot,
                               const nox_3ds_screen_frame_t *frame,
                               const char *label,
                               const void **out_xfer_src,
                               GX_TRANSFER_FORMAT *out_gx_fmt,
                               int *out_y0,
                               int *out_h_aligned)
{
    if (!frame || !frame->pixels || frame->w <= 0 || frame->h <= 0 || frame->pitch <= 0)
        return false;

    GPU_TEXCOLOR gpu_fmt = gpu_fmt_for_sdl(frame->sdl_format);
    GX_TRANSFER_FORMAT gx_fmt = gx_fmt_for_sdl(frame->sdl_format);
    if (!ensure_tex_slot(slot, gpu_fmt, label))
        return false;

    int w = frame->w;
    int h = frame->h;
    if (w > NOX_3DS_TEX_W) w = NOX_3DS_TEX_W;
    if (h > NOX_3DS_TEX_H) h = NOX_3DS_TEX_H;

    int fy = (frame->crop_h > 0) ? (frame->crop_y - 2) : 0;
    int fe = (frame->crop_h > 0) ? (frame->crop_y + frame->crop_h + 2) : h;
    if (slot == &s_bot_slot && slot->has_content && s_bot_upload_y1 > s_bot_upload_y0) {
        if (s_bot_upload_y0 > fy) fy = s_bot_upload_y0;
        if (s_bot_upload_y1 < fe) fe = s_bot_upload_y1;
    }
    if (fy < 0) fy = 0;
    if (fe > h) fe = h;

    const void *xfer_src = NULL;
    if (frame->is_linear && frame->pitch == NOX_3DS_TEX_W * 2) {
        if (fe > fy) {
            GSPGPU_FlushDataCache(
                (uint8_t *)frame->pixels + (size_t)fy * (size_t)frame->pitch,
                (u32)((size_t)(fe - fy) * (size_t)frame->pitch)
            );
        }
        xfer_src = frame->pixels;
    } else {
        if (!slot->staging) {
            slot->staging = (uint16_t *)linearAlloc((size_t)NOX_3DS_TEX_W * (size_t)NOX_3DS_TEX_H * 2u);
            if (!slot->staging)
                return false;
            memset(slot->staging, 0, (size_t)NOX_3DS_TEX_W * (size_t)NOX_3DS_TEX_H * 2u);
        }
        const uint8_t *src_row = (const uint8_t *)frame->pixels + (size_t)fy * (size_t)frame->pitch;
        uint8_t *dst_row = (uint8_t *)slot->staging + (size_t)fy * (size_t)NOX_3DS_TEX_W * 2u;
        const size_t copy_bytes = (size_t)w * 2u;
        for (int y = fy; y < fe; ++y) {
            memcpy(dst_row, src_row, copy_bytes);
            src_row += frame->pitch;
            dst_row += NOX_3DS_TEX_W * 2;
        }
        if (fe > fy) {
            GSPGPU_FlushDataCache(
                (uint8_t *)slot->staging + (size_t)fy * (size_t)NOX_3DS_TEX_W * 2u,
                (u32)((size_t)NOX_3DS_TEX_W * (size_t)(fe - fy) * 2u)
            );
        }
        xfer_src = slot->staging;
    }

    /* Morton swizzle tiles are 8x8: restrict GX DMA to the 8-row aligned active sub-strip. */
    int y0 = fy & ~7;
    int y1 = (fe + 7) & ~7;
    if (y1 > NOX_3DS_TEX_H) y1 = NOX_3DS_TEX_H;
    if (y1 <= y0) {
        y0 = 0;
        y1 = NOX_3DS_TEX_H;
    }

    *out_xfer_src = xfer_src;
    *out_gx_fmt = gx_fmt;
    *out_y0 = y0;
    *out_h_aligned = y1 - y0;
    return true;
}

static void enqueue_frame_upload(nox_3ds_tex_slot_t *slot,
                                 const void *xfer_src,
                                 GX_TRANSFER_FORMAT gx_fmt,
                                 int y0,
                                 int h_aligned)
{
    const u32 xfer_flags =
        GX_TRANSFER_FLIP_VERT(0) |
        GX_TRANSFER_OUT_TILED(1) |
        GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(gx_fmt) |
        GX_TRANSFER_OUT_FORMAT(gx_fmt) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

    const size_t byte_off = (size_t)y0 * (size_t)NOX_3DS_TEX_W * 2u;
    C3D_SyncDisplayTransfer(
        (u32 *)((const uint8_t *)xfer_src + byte_off),
        GX_BUFFER_DIM(NOX_3DS_TEX_W, h_aligned),
        (u32 *)((uint8_t *)slot->tex.data + byte_off),
        GX_BUFFER_DIM(NOX_3DS_TEX_W, h_aligned),
        xfer_flags
    );
    slot->has_content = true;
}

static void build_subtex(Tex3DS_SubTexture *subtex, const nox_3ds_screen_frame_t *frame)
{
    int cx = frame->crop_x;
    int cy = frame->crop_y;
    int cw = (frame->crop_w > 0) ? frame->crop_w : frame->w;
    int ch = (frame->crop_h > 0) ? frame->crop_h : frame->h;

    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx + cw > NOX_3DS_TEX_W) cw = NOX_3DS_TEX_W - cx;
    if (cy + ch > NOX_3DS_TEX_H) ch = NOX_3DS_TEX_H - cy;
    if (cw <= 0) cw = 1;
    if (ch <= 0) ch = 1;

    /*
     * PICA200 / citro2d maps texture row 0 to V = 1.0 (top) and row (TEX_H - 1)
     * to V = 0.0 (bottom). With GX_TRANSFER_FLIP_VERT(0), source row y lands at
     * V = (TEX_H - y) / TEX_H. Keeping top > bottom ensures subtex is unrotated.
     */
    subtex->width  = (u16)cw;
    subtex->height = (u16)ch;
    subtex->left   = (float)cx / (float)NOX_3DS_TEX_W;
    subtex->right  = (float)(cx + cw) / (float)NOX_3DS_TEX_W;
    subtex->top    = (float)(NOX_3DS_TEX_H - cy) / (float)NOX_3DS_TEX_H;
    subtex->bottom = (float)(NOX_3DS_TEX_H - (cy + ch)) / (float)NOX_3DS_TEX_H;
}

static void draw_screen_pass(C3D_RenderTarget *target,
                             nox_3ds_tex_slot_t *slot,
                             const nox_3ds_screen_frame_t *frame,
                             int target_w, int target_h,
                             u32 clear_color,
                             int screen_id)
{
    C2D_TargetClear(target, clear_color);
    C2D_SceneBegin(target);

    if (!frame || !slot->inited) {
        if (screen_id == NOX_3DS_SWBUF_BOTTOM) {
            nox_3ds_font_render_screen(screen_id, 0, 0, NOX_3DS_LOGICAL_W, NOX_3DS_LOGICAL_H,
                                       0.0f, 0.0f, (float)target_w, (float)target_h, s_gamma);
        }
        return;
    }

    Tex3DS_SubTexture subtex;
    build_subtex(&subtex, frame);

    /* Use crisp nearest-neighbor when rendering native 1:1 400x240 gameplay,
     * and smooth bilinear filtering when scaling 640x480 -> 400x240 or 320x240. */
    GPU_TEXTURE_FILTER_PARAM want_filter =
        (subtex.width == (u16)target_w && subtex.height == (u16)target_h)
            ? GPU_NEAREST
            : GPU_LINEAR;
    if (slot->filter != want_filter) {
        C3D_TexSetFilter(&slot->tex, want_filter, want_filter);
        slot->filter = want_filter;
    }

    float dst_w = (float)target_w;
    float dst_h = (float)target_h;
    const nox_3ds_state_t *st = nox_3ds_state_mut();
    bool fill_screen = frame->fill_screen && (target != s_top_target || st->wide_stretch);
    if (!fill_screen && subtex.height > 0) {
        float src_aspect = (float)subtex.width / (float)subtex.height;
        float dst_aspect = dst_w / dst_h;
        if (src_aspect < dst_aspect) {
            dst_w = dst_h * src_aspect;
        } else if (src_aspect > dst_aspect) {
            dst_h = dst_w / src_aspect;
        }
    }

    float draw_x  = ((float)target_w - dst_w) * 0.5f;
    float draw_y  = ((float)target_h - dst_h) * 0.5f;
    float scale_x = dst_w / (float)subtex.width;
    float scale_y = dst_h / (float)subtex.height;

    C2D_Image img;
    img.tex    = &slot->tex;
    img.subtex = &subtex;

    if (s_gamma < 0.98f) {
        C2D_ImageTint tint;
        C2D_SetTintMode(C2D_TintMult);
        C2D_PlainImageTint(&tint, C2D_Color32f(s_gamma, s_gamma, s_gamma, 1.0f), 1.0f);
        C2D_DrawImageAt(img, draw_x, draw_y, 0.0f, &tint, scale_x, scale_y);
    } else {
        C2D_DrawImageAt(img, draw_x, draw_y, 0.0f, NULL, scale_x, scale_y);
    }

    if (screen_id >= 0) {
        int cx = (frame->crop_x >= 0) ? frame->crop_x : 0;
        int cy = (frame->crop_y >= 0) ? frame->crop_y : 0;
        int cw = (frame->crop_w > 0) ? frame->crop_w : frame->w;
        int ch = (frame->crop_h > 0) ? frame->crop_h : frame->h;
        nox_3ds_font_render_screen(screen_id, cx, cy, cw, ch,
                                   draw_x, draw_y, dst_w, dst_h, s_gamma);
    }
}

bool nox_3ds_video_init(int logical_w, int logical_h)
{
    (void)logical_w;
    (void)logical_h;

    if (s_video_inited)
        return true;

    /* Hand GFX_BOTTOM cleanly from boot PrintConsole to citro2d BGR8 double-buffer. */
    nox_3ds_console_detach();

    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) {
        fprintf(stderr, "[video3ds] ERROR: C3D_Init failed\n");
        return false;
    }
    if (!C2D_Init(C2D_DEFAULT_MAX_OBJECTS)) {
        fprintf(stderr, "[video3ds] ERROR: C2D_Init failed\n");
        C3D_Fini();
        return false;
    }
    C2D_Prepare();

    s_top_target = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    s_bot_target = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!s_top_target || !s_bot_target) {
        fprintf(stderr, "[video3ds] ERROR: C2D_CreateScreenTarget failed (top=%p bot=%p)\n",
                (void *)s_top_target, (void *)s_bot_target);
        C2D_Fini();
        C3D_Fini();
        s_top_target = NULL;
        s_bot_target = NULL;
        return false;
    }

    memset(&s_top_slot, 0, sizeof(s_top_slot));
    memset(&s_bot_slot, 0, sizeof(s_bot_slot));

    if (!ensure_tex_slot(&s_top_slot, GPU_RGBA5551, "Top") ||
        !ensure_tex_slot(&s_bot_slot, GPU_RGBA5551, "Bottom")) {
        nox_3ds_video_shutdown();
        return false;
    }

    nox_3ds_font_init();

    s_perf_ring_head = 0;
    s_perf_ring_count = 0;
    s_post_present_tick = 0;
    perf_reset_pending_subphases();
    nox_3ds_bot_reset_dirty();
    s_perf_window_ms = nox_3ds_get_ticks_ms();
    s_last_vb0 = 0;
    s_have_last_vb0 = false;
    s_video_inited = true;

    fprintf(stderr, "[video3ds] Dual-screen citro2d active: Top 400x240 + Bottom 320x240\n");
    return true;
}

void nox_3ds_video_shutdown(void)
{
    if (!s_video_inited && !s_top_target && !s_bot_target)
        return;

    nox_3ds_font_shutdown();

    if (s_top_slot.staging) {
        linearFree(s_top_slot.staging);
        s_top_slot.staging = NULL;
    }
    if (s_bot_slot.staging) {
        linearFree(s_bot_slot.staging);
        s_bot_slot.staging = NULL;
    }
    if (s_top_slot.inited) {
        C3D_TexDelete(&s_top_slot.tex);
        s_top_slot.inited = false;
        s_top_slot.has_content = false;
    }
    if (s_bot_slot.inited) {
        C3D_TexDelete(&s_bot_slot.tex);
        s_bot_slot.inited = false;
        s_bot_slot.has_content = false;
    }
    s_top_target = NULL;
    s_bot_target = NULL;
    C2D_Fini();
    C3D_Fini();
    s_last_vb0 = 0;
    s_have_last_vb0 = false;
    nox_3ds_bot_reset_dirty();
    s_video_inited = false;
}

bool nox_3ds_video_is_active(void)
{
    return s_video_inited;
}

void *nox_3ds_linear_alloc(size_t size)
{
    if (size == 0)
        return NULL;
    void *p = linearAlloc(size);
    if (p) {
        memset(p, 0, size);
    }
    return p;
}

void nox_3ds_linear_free(void *ptr)
{
    if (ptr) {
        linearFree(ptr);
    }
}

void nox_3ds_video_set_gamma(float gamma)
{
    if (gamma < 0.2f) gamma = 0.2f;
    if (gamma > 2.5f) gamma = 2.5f;
    s_gamma = gamma;
}

void nox_3ds_video_toggle_wide(void)
{
    nox_3ds_state_t *st = nox_3ds_state_mut();
    st->wide_stretch = !st->wide_stretch;
}

void nox_3ds_video_invalidate_textures(void)
{
    s_top_slot.has_content = false;
    s_bot_slot.has_content = false;
    nox_3ds_bot_reset_dirty();
}

void nox_3ds_video_present_dual(const nox_3ds_screen_frame_t *top,
                                const nox_3ds_screen_frame_t *bottom)
{
    if (!s_video_inited) {
        if (!nox_3ds_video_init(NOX_3DS_LOGICAL_W, NOX_3DS_LOGICAL_H)) {
            nox_3ds_invalidate_top_splash_tex();
            nox_3ds_swbuf_invalidate_bottom();
            return;
        }
    }

    const void *top_src = NULL;
    const void *bot_src = NULL;
    GX_TRANSFER_FORMAT top_gx_fmt = GX_TRANSFER_FMT_RGB5A1;
    GX_TRANSFER_FORMAT bot_gx_fmt = GX_TRANSFER_FMT_RGB5A1;
    int top_y0 = 0, top_h_al = NOX_3DS_TEX_H;
    int bot_y0 = 0, bot_h_al = NOX_3DS_TEX_H;
    bool top_reuse = (top && top->reuse_tex && s_top_slot.inited && s_top_slot.has_content);
    u64 tp0 = svcGetSystemTick();
    bool top_upload = top_reuse
        ? false
        : prepare_frame_slot(&s_top_slot, top, "Top", &top_src, &top_gx_fmt, &top_y0, &top_h_al);
    u64 tp1 = svcGetSystemTick();
    if (!top_reuse && !top_upload)
        nox_3ds_invalidate_top_splash_tex();
    bool top_draw = top_reuse || top_upload;
    bool bot_reuse = (bottom && bottom->reuse_tex && s_bot_slot.inited && s_bot_slot.has_content);
    bool bot_upload = bot_reuse
        ? false
        : prepare_frame_slot(&s_bot_slot, bottom, "Bottom", &bot_src, &bot_gx_fmt, &bot_y0, &bot_h_al);
    u64 pre_vblank_tick = svcGetSystemTick();
    u64 sleep_ticks = nox_3ds_perf_consume_main_sleep_ticks();
    if (!bot_reuse && !bot_upload && bottom)
        nox_3ds_swbuf_invalidate_bottom();
    bool bot_draw = bot_reuse || bot_upload;

    nox_3ds_net_pump_rx();
    if (s_have_last_vb0) {
        int spins = 0;
        while ((u32)(C3D_FrameCounter(0) - s_last_vb0) < 2u && aptMainLoop() && spins++ < 4) {
            gspWaitForEvent(GSPGPU_EVENT_VBlank0, false);
            nox_3ds_net_pump_rx();
        }
    }
    s_last_vb0 = C3D_FrameCounter(0);
    s_have_last_vb0 = true;

    u64 c3d_t0 = svcGetSystemTick();
    u64 top_gx_ticks = 0;
    u64 bot_gx_ticks = 0;

    if (C3D_FrameBegin(0)) {
        nox_3ds_font_upload_pending();
        if (top_upload) {
            u64 gx0 = svcGetSystemTick();
            enqueue_frame_upload(&s_top_slot, top_src, top_gx_fmt, top_y0, top_h_al);
            top_gx_ticks = svcGetSystemTick() - gx0;
        }
        if (bot_upload) {
            u64 gx0 = svcGetSystemTick();
            enqueue_frame_upload(&s_bot_slot, bot_src, bot_gx_fmt, bot_y0, bot_h_al);
            bot_gx_ticks = svcGetSystemTick() - gx0;
        }

        draw_screen_pass(
            s_top_target, &s_top_slot,
            top_draw ? top : NULL,
            NOX_3DS_TOP_W, NOX_3DS_TOP_H,
            C2D_Color32(0, 0, 0, 255),
            NOX_3DS_SWBUF_TOP
        );

        draw_screen_pass(
            s_bot_target, &s_bot_slot,
            bot_draw ? bottom : NULL,
            NOX_3DS_BOT_W, NOX_3DS_BOT_H,
            C2D_Color32(16, 16, 20, 255),
            NOX_3DS_SWBUF_BOTTOM
        );

        C3D_FrameEnd(0);
    } else {
        if (top_upload)
            nox_3ds_invalidate_top_splash_tex();
        if (bot_upload)
            nox_3ds_swbuf_invalidate_bottom();
    }

    u64 c3d_t1 = svcGetSystemTick();
    if (top_draw) {
        perf_record_completed_frame(pre_vblank_tick, sleep_ticks, c3d_t0, c3d_t1,
                                    tp1 - tp0, top_gx_ticks,
                                    pre_vblank_tick - tp1, bot_gx_ticks);
    } else {
        perf_reset_pending_subphases();
        (void)nox_3ds_perf_consume_main_sleep_ticks();
        s_post_present_tick = c3d_t1;
    }
}

void nox_3ds_video_present(const void *pixels, int w, int h, int pitch,
                           uint32_t sdl_format, bool is_linear)
{
    nox_3ds_invalidate_top_splash_tex();
    nox_3ds_screen_frame_t top;
    memset(&top, 0, sizeof(top));
    top.pixels      = pixels;
    top.w           = w;
    top.h           = h;
    top.pitch       = pitch;
    top.sdl_format  = sdl_format;
    top.is_linear   = is_linear;
    top.crop_x      = 0;
    top.crop_y      = 0;
    top.crop_w      = w;
    top.crop_h      = h;
    top.fill_screen = true;
    nox_3ds_video_present_dual(&top, NULL);
}

/*
 * Dedicated hardware-scaled movie frame bridge:
 * Uploads the engine's 640x480 software-decoded linear buffer directly to the
 * 1024x512 PICA200 VRAM texture via GX/C3D_SyncDisplayTransfer (zero CPU scale
 * and zero CPU copy when pitch == 2048 & linearAlloc), then hardware-scales
 * the texture down to 400x240 on the Top Screen via citro2d GPU_LINEAR.
 * Bottom Screen is cleared to black (plus optional FPS HUD) with zero texture upload overhead.
 */
void nox_3ds_video_present_movie(const void *pixels, int w, int h, int pitch,
                                 uint32_t sdl_format, bool is_linear,
                                 int crop_x, int crop_y, int crop_w, int crop_h)
{
    nox_3ds_invalidate_top_splash_tex();
    nox_3ds_swbuf_invalidate_bottom();

    if (!s_video_inited) {
        if (!nox_3ds_video_init(NOX_3DS_LOGICAL_W, NOX_3DS_LOGICAL_H))
            return;
    }

    nox_3ds_screen_frame_t top;
    memset(&top, 0, sizeof(top));
    top.pixels      = pixels;
    top.w           = w;
    top.h           = h;
    top.pitch       = pitch;
    top.sdl_format  = sdl_format;
    top.is_linear   = is_linear;
    top.crop_x      = (crop_x >= 0) ? crop_x : 0;
    top.crop_y      = (crop_y >= 0) ? crop_y : 0;
    top.crop_w      = (crop_w > 0) ? crop_w : w;
    top.crop_h      = (crop_h > 0) ? crop_h : h;
    top.fill_screen = true;

    const void *top_src = NULL;
    GX_TRANSFER_FORMAT top_gx_fmt = GX_TRANSFER_FMT_RGB5A1;
    int top_y0 = 0, top_h_al = NOX_3DS_TEX_H;
    u64 tp0 = svcGetSystemTick();
    bool top_ready = prepare_frame_slot(&s_top_slot, &top, "MovieTop", &top_src, &top_gx_fmt, &top_y0, &top_h_al);
    u64 pre_vblank_tick = svcGetSystemTick();
    u64 sleep_ticks = nox_3ds_perf_consume_main_sleep_ticks();

    /* Ensure full brightness during cutscenes regardless of prior menu fade gamma. */
    float prev_gamma = s_gamma;
    s_gamma = 1.0f;

    s_have_last_vb0 = false;
    u64 c3d_t0 = svcGetSystemTick();
    u64 top_gx_ticks = 0;

    if (C3D_FrameBegin(0)) {
        nox_3ds_font_upload_pending();
        if (top_ready) {
            u64 gx0 = svcGetSystemTick();
            enqueue_frame_upload(&s_top_slot, top_src, top_gx_fmt, top_y0, top_h_al);
            top_gx_ticks = svcGetSystemTick() - gx0;
        }

        draw_screen_pass(
            s_top_target, &s_top_slot,
            top_ready ? &top : NULL,
            NOX_3DS_TOP_W, NOX_3DS_TOP_H,
            C2D_Color32(0, 0, 0, 255),
            -1
        );

        C2D_TargetClear(s_bot_target, C2D_Color32(0, 0, 0, 255));
        C2D_SceneBegin(s_bot_target);
        nox_3ds_perf_hud_draw_bottom(NOX_3DS_BOT_W, NOX_3DS_BOT_H);

        C3D_FrameEnd(0);
    }

    s_gamma = prev_gamma;
    u64 c3d_t1 = svcGetSystemTick();
    if (top_ready) {
        perf_record_completed_frame(pre_vblank_tick, sleep_ticks, c3d_t0, c3d_t1,
                                    pre_vblank_tick - tp0, top_gx_ticks, 0, 0);
    } else {
        perf_reset_pending_subphases();
        (void)nox_3ds_perf_consume_main_sleep_ticks();
        s_post_present_tick = c3d_t1;
    }
}

int nox_3ds_blit_scaled_16(const void *src_pixels, int sw_surf, int sh_surf, int spitch,
                           bool has_ckey, uint16_t ckey,
                           int sx, int sy, int sw, int sh,
                           void *dst_pixels, int dw_surf, int dh_surf, int dpitch,
                           int dx, int dy, int dw, int dh)
{
    if (!src_pixels || !dst_pixels || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
        return 0;

    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sx + sw > sw_surf) sw = sw_surf - sx;
    if (sy + sh > sh_surf) sh = sh_surf - sy;
    if (sw <= 0 || sh <= 0) return 0;

    int x0 = dx;
    int y0 = dy;
    int x1 = dx + dw;
    int y1 = dy + dh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dw_surf) x1 = dw_surf;
    if (y1 > dh_surf) y1 = dh_surf;
    if (x0 >= x1 || y0 >= y1) return 0;

    const uint8_t *sbase = (const uint8_t *)src_pixels;
    uint8_t *dbase = (uint8_t *)dst_pixels;

    if (sw == dw && sh == dh) {
        int s_off_x = sx + (x0 - dx);
        int s_off_y = sy + (y0 - dy);
        int copy_w = x1 - x0;
        int copy_h = y1 - y0;

        for (int row = 0; row < copy_h; ++row) {
            const uint16_t *sp = (const uint16_t *)(const void *)(sbase + (s_off_y + row) * spitch) + s_off_x;
            uint16_t *dp = (uint16_t *)(void *)(dbase + (y0 + row) * dpitch) + x0;
            if (!has_ckey) {
                memcpy(dp, sp, (size_t)copy_w * 2u);
            } else {
                for (int col = 0; col < copy_w; ++col) {
                    uint16_t px = sp[col];
                    if (px != ckey)
                        dp[col] = px;
                }
            }
        }
        return 0;
    }

    for (int dst_y = y0; dst_y < y1; ++dst_y) {
        int src_y = sy + ((dst_y - dy) * sh) / dh;
        const uint16_t *sp = (const uint16_t *)(const void *)(sbase + src_y * spitch);
        uint16_t *dp = (uint16_t *)(void *)(dbase + dst_y * dpitch);
        for (int dst_x = x0; dst_x < x1; ++dst_x) {
            int src_x = sx + ((dst_x - dx) * sw) / dw;
            uint16_t px = sp[src_x];
            if (!has_ckey || px != ckey) {
                dp[dst_x] = px;
            }
        }
    }
    return 0;
}
