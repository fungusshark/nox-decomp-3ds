#include "platform_3ds.h"
#include "perf_3ds.h"
#include "nox_3ds_version.h"

#ifndef NOX_3DS_VERSION_STR
#define NOX_3DS_VERSION_STR "3ds-dev"
#endif

#include <3ds.h>
#include <ctype.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Nox has functions with 75-144 KB stack frames; libctru's default 32 KB is insufficient. */
u32 __stacksize__ = 1024 * 1024;

/* Nox uses ~5.77 MiB of linearAlloc (2.23 MiB safety margin inside 8 MiB), whereas
 * libctru defaults to reserving ~31.9 MiB of linearAlloc on Old 3DS before letting
 * malloc grow past 24 MiB — reclaiming ~24 MiB of stranded FCRAM for the C heap. */
u32 __ctru_linear_heap_size = 8 * 1024 * 1024;

static nox_3ds_state_t g_3ds_state;
static PrintConsole g_boot_console;
static bool g_initialized = false;
static bool g_shutdown_done = false;
static bool g_console_detached = false;
static u64 g_start_ms = 0;
static uintptr_t s_main_tls = 0;
static volatile uint64_t s_main_sleep_ticks = 0;
static aptHookCookie g_apt_hook_cookie;
static bool g_apt_hook_registered = false;

static void nox_3ds_apt_hook_cb(APT_HookType hook, void *param)
{
    (void)param;
    switch (hook) {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
    case APTHOOK_ONEXIT:
        /* Mark Wi-Fi sockets suspended (lid close / HOME disconnects 3DS Wi-Fi)
         * and force a full fflush()/fsync() on open file descriptors. */
        nox_3ds_net_on_apt_suspend(true);
        nox_3ds_perf_log_flush();
        nox_3ds_commit_save();
        break;
    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        nox_3ds_net_on_apt_suspend(false);
        nox_3ds_video_invalidate_textures();
        nox_3ds_swbuf_invalidate_bottom();
        nox_3ds_invalidate_top_splash_tex();
        break;
    default:
        break;
    }
}

struct nox_3ds_mutex {
    RecursiveLock lock;
};

/* Swallow stdout tile writes once citro2d takes ownership of GFX_BOTTOM. */
static bool nox_3ds_console_sink(void *con, int c)
{
    (void)con;
    (void)c;
    return true;
}

bool nox_3ds_init(void)
{
    if (g_initialized)
        return true;

    osSetSpeedupEnable(true);
    g_start_ms = osGetTime();
    s_main_tls = (uintptr_t)getThreadLocalStorage();
    s_main_sleep_ticks = 0;

    gfxInitDefault();
    consoleInit(GFX_BOTTOM, &g_boot_console);
    consoleDebugInit(debugDevice_CONSOLE);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    memset(&g_3ds_state, 0, sizeof(g_3ds_state));
    g_3ds_state.bottom_console_mode = true;
    g_3ds_state.wide_stretch = true;
    g_3ds_state.touch_to_aim = false;
    g_3ds_state.aim_mode = NOX_3DS_AIM_RADIAL;
    g_3ds_state.cstick_mode = NOX_3DS_CSTICK_AIM_CAMERA;

    bool is_n3ds = false;
    if (R_SUCCEEDED(APT_CheckNew3DS(&is_n3ds))) {
        g_3ds_state.is_new_3ds = is_n3ds;
    }

    g_3ds_state.linear_free_bytes = (uint32_t)linearSpaceFree();
    g_3ds_state.heap_used_bytes = (uint32_t)mallinfo().uordblks;

    printf("=== Nox New 3DS Port [%s] ===\n", NOX_3DS_VERSION_STR);
    printf("[3ds] Ported by Fungus Shark / Giraffepus | Orig: Westwood Studios\n");
    printf("[3ds] Model: %s\n", g_3ds_state.is_new_3ds ? "New 3DS (804MHz + L2)" : "WARNING: Old 3DS (268MHz)");
    printf("[3ds] Stack: %u KB | linearFree: %u KB\n",
           (unsigned)(__stacksize__ / 1024u),
           (unsigned)(g_3ds_state.linear_free_bytes / 1024u));

    Result rc = romfsInit();
    if (R_SUCCEEDED(rc)) {
        g_3ds_state.romfs_mounted = true;
        printf("[3ds] romfs mounted OK\n");
    } else {
        g_3ds_state.romfs_mounted = false;
        printf("[3ds] romfs not bundled; using SDMC\n");
    }

    struct stat st;
    if (stat(NOX_3DS_DATA_ROOT, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (chdir(NOX_3DS_DATA_ROOT) == 0) {
            g_3ds_state.sdmc_root_ready = true;
            printf("[3ds] chdir(%s) OK\n", NOX_3DS_DATA_ROOT);
            nox_3ds_ensure_dir(NOX_3DS_DATA_ROOT "/save");
            nox_3ds_ensure_dir(NOX_3DS_DATA_ROOT "/gui");
        } else {
            printf("[3ds] WARN: chdir(%s) failed\n", NOX_3DS_DATA_ROOT);
        }
    } else {
        printf("[3ds] WARN: %s not found on SD card\n", NOX_3DS_DATA_ROOT);
    }

    nox_3ds_net_init();
    nox_3ds_input_init();
    nox_3ds_audio_init();

    aptHook(&g_apt_hook_cookie, nox_3ds_apt_hook_cb, NULL);
    g_apt_hook_registered = true;

    atexit(nox_3ds_shutdown);
    g_initialized = true;
    g_console_detached = false;
    gspWaitForVBlank();
    return true;
}

void nox_3ds_console_detach(void)
{
    if (g_console_detached)
        return;

    /* Prevent libctru PrintConsole from writing CPU RGB565 glyphs into GFX_BOTTOM
     * while citro2d owns the bottom screen in BGR8 double-buffered GPU mode. */
    g_boot_console.PrintChar = nox_3ds_console_sink;
    consoleDebugInit(debugDevice_SVC);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    gfxSwapBuffersGpu();
    gspWaitForVBlank();
    g_3ds_state.bottom_console_mode = false;
    g_console_detached = true;
}

void nox_3ds_shutdown(void)
{
    if (g_shutdown_done || !g_initialized)
        return;
    g_shutdown_done = true;

    nox_3ds_perf_log_flush();
    nox_3ds_commit_save();
    nox_3ds_load_log_flush();
    nox_3ds_crypt_cache_clear();
    if (g_apt_hook_registered) {
        aptUnhook(&g_apt_hook_cookie);
        g_apt_hook_registered = false;
    }
    nox_3ds_audio_shutdown();
    nox_3ds_video_shutdown();
    nox_3ds_net_shutdown();

    /* Only restore the bottom console and pause on exit when requested for diagnostics. */
    g_console_detached = false;
    g_3ds_state.bottom_console_mode = true;

    const char *w = getenv("NOX_3DS_WAIT_ON_EXIT");
    if (w && w[0] == '1') {
        consoleInit(GFX_BOTTOM, NULL);
        consoleDebugInit(debugDevice_CONSOLE);

        printf("\n[3ds] Engine exited. Press START to exit.\n");
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();

        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START)
                break;
            gspWaitForVBlank();
        }
    }

    if (g_3ds_state.romfs_mounted) {
        romfsExit();
        g_3ds_state.romfs_mounted = false;
    }
    gfxExit();
}

bool nox_3ds_apt_ok(void)
{
    if (!aptMainLoop()) {
        return false;
    }
    /* Only swap via GSP CPU buffers before citro3d owns the screens. */
    if (!nox_3ds_video_is_active()) {
        gfxFlushBuffers();
        gfxSwapBuffers();
    }
    return true;
}

uint32_t nox_3ds_get_ticks_ms(void)
{
    u64 now = osGetTime();
    if (now < g_start_ms)
        return 0;
    return (uint32_t)(now - g_start_ms);
}

uint64_t nox_3ds_get_perf_counter(void)
{
    return (uint64_t)svcGetSystemTick();
}

uint64_t nox_3ds_get_perf_freq(void)
{
    return (uint64_t)SYSCLOCK_ARM11;
}

void nox_3ds_sleep_ms(uint32_t ms)
{
    u64 t0 = svcGetSystemTick();
    svcSleepThread((s64)ms * 1000000LL);
    u64 dt = svcGetSystemTick() - t0;
    if (s_main_tls != 0 && (uintptr_t)getThreadLocalStorage() == s_main_tls) {
        s_main_sleep_ticks += dt;
    }
}

uint64_t nox_3ds_perf_consume_main_sleep_ticks(void)
{
    uint64_t ticks = s_main_sleep_ticks;
    s_main_sleep_ticks = 0;
    return ticks;
}

const nox_3ds_state_t *nox_3ds_get_state(void)
{
    return &g_3ds_state;
}

nox_3ds_state_t *nox_3ds_state_mut(void)
{
    return &g_3ds_state;
}

nox_3ds_mutex_t *nox_3ds_mutex_create(void)
{
    nox_3ds_mutex_t *m = (nox_3ds_mutex_t *)calloc(1, sizeof(nox_3ds_mutex_t));
    if (m) {
        RecursiveLock_Init(&m->lock);
    }
    return m;
}

void nox_3ds_mutex_destroy(nox_3ds_mutex_t *m)
{
    free(m);
}

void nox_3ds_mutex_lock(nox_3ds_mutex_t *m)
{
    if (m) {
        RecursiveLock_Lock(&m->lock);
    }
}

void nox_3ds_mutex_unlock(nox_3ds_mutex_t *m)
{
    if (m) {
        RecursiveLock_Unlock(&m->lock);
    }
}

void nox_3ds_movie_log(const char *fmt, ...)
{
    static bool s_log_started = false;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    uint32_t ms = nox_3ds_get_ticks_ms();
    fprintf(stderr, "[movie3ds %ums] %s\n", (unsigned)ms, msg);

    const char *mode = s_log_started ? "a" : "w";
    FILE *f = fopen(NOX_3DS_DATA_ROOT "/movie.log", mode);
    if (f) {
        s_log_started = true;
        fprintf(f, "[%ums] %s\n", (unsigned)ms, msg);
        fflush(f);
        fclose(f);
    }
}

extern unsigned char byte_587000[];
extern unsigned char byte_5D4594[];
extern int sub_481420(void);

static inline uint32_t p3ds_read_u32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void p3ds_write_u32(void *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

static int s_active_vp_w = 0; /* 0 = uninitialized, else 400 / 512 / 640 */

static void viewport_dims_for_width(int req_w, int *out_w, int *out_h)
{
    if (req_w <= 400) {
        *out_w = 400;
        *out_h = 240;
    } else if (req_w <= 512) {
        *out_w = 512;
        *out_h = 304;
    } else {
        *out_w = 640;
        *out_h = 384;
    }
}

void nox_3ds_get_top_viewport(int *out_l, int *out_t, int *out_r, int *out_b,
                              int *out_w, int *out_h)
{
    if (s_active_vp_w == 0) {
        /* Default both Old 3DS and New 3DS to original 640x384 ([0..639]x[48..431]);
         * NOX_3DS_TOP_RES and NOX_PT_OP_CFG (400 / 512 / 640) remain live-switchable. */
        int def_w = 640;
        const char *env_res = getenv("NOX_3DS_TOP_RES");
        if (env_res && *env_res) {
            if (strcmp(env_res, "400") == 0 || strcmp(env_res, "400x240") == 0 || strcmp(env_res, "0") == 0)
                def_w = 400;
            else if (strcmp(env_res, "512") == 0 || strcmp(env_res, "512x304") == 0)
                def_w = 512;
            else if (strcmp(env_res, "640") == 0 || strcmp(env_res, "640x384") == 0 || strcmp(env_res, "1") == 0)
                def_w = 640;
        }
        s_active_vp_w = def_w;
    }

    int w = 640, h = 384;
    viewport_dims_for_width(s_active_vp_w, &w, &h);
    int l = (NOX_3DS_LOGICAL_W - w) / 2;
    int t = (NOX_3DS_LOGICAL_H - h) / 2;

    if (out_l) *out_l = l;
    if (out_t) *out_t = t;
    if (out_r) *out_r = l + w - 1;
    if (out_b) *out_b = t + h - 1;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

bool nox_3ds_set_top_viewport_width(int vp_w)
{
    if (vp_w != 400 && vp_w != 512 && vp_w != 640)
        return false;

    nox_3ds_perf_log_flush();
    s_active_vp_w = vp_w;

    int l, t, r, b, w, h;
    nox_3ds_get_top_viewport(&l, &t, &r, &b, &w, &h);

    /* Update live engine viewport rect (sub_437250 = &byte_5D4594[811068]) and mark
     * floor ringbuffer + visibility tables dirty so live mid-map FOV changes take effect cleanly. */
    p3ds_write_u32(&byte_5D4594[811068],  (uint32_t)l);
    p3ds_write_u32(&byte_5D4594[811072],  (uint32_t)t);
    p3ds_write_u32(&byte_5D4594[811076],  (uint32_t)r);
    p3ds_write_u32(&byte_5D4594[811080],  (uint32_t)b);
    p3ds_write_u32(&byte_5D4594[811100],  (uint32_t)w);
    p3ds_write_u32(&byte_5D4594[811104],  (uint32_t)h);
    p3ds_write_u32(&byte_5D4594[1193188], 1u);
    p3ds_write_u32(&byte_5D4594[3799524], 1u);

    nox_3ds_clear_top_swbuf();

    char toast[32];
    snprintf(toast, sizeof(toast), "FOV: %dx%d", w, h);
    nox_3ds_font_show_custom_toast(toast, true);
    printf("[3ds] Live Top viewport set to %dx%d ([%d..%d]x[%d..%d])\n", w, h, l, r, t, b);
    return true;
}

void nox_3ds_set_textured_floors(bool enabled)
{
    uint32_t v = enabled ? 1u : 0u;
    nox_3ds_perf_log_flush();
    p3ds_write_u32(&byte_587000[154956],  v);
    p3ds_write_u32(&byte_587000[154960],  v);
    p3ds_write_u32(&byte_5D4594[1193156], 0u);
    sub_481420(); /* updates floor callbacks and sets byte_5D4594[1193188] = 1 */
    nox_3ds_font_show_custom_toast(enabled ? "TEX FLOORS: ON" : "TEX FLOORS: OFF", enabled);
    printf("[3ds] Live TexturedFloors set to %u\n", (unsigned)v);
}

bool nox_3ds_get_textured_floors(void)
{
    return p3ds_read_u32(&byte_587000[154956]) != 0u;
}

static char     s_perf_log_buf[4096];
static size_t   s_perf_log_len = 0;
static bool     s_perf_log_started = false;
static uint32_t s_perf_last_sample_ms = 0;
static uint32_t s_perf_last_flush_ms = 0;
/* perf.log is opt-in: always on in NOX_PLAYTEST_HOOK (dev) builds, otherwise only
 * if NOX_3DS_DATA_ROOT/perf.flag exists. Resolved lazily on the first sample
 * (one stat()): -1 = not checked yet, 0 = off, 1 = on. The on-screen perf HUD
 * does not depend on this. */
static int      s_perf_log_enabled = -1;
/* Longest nox_3ds_perf_log_flush() (ms x10) since the previous logged line,
 * reported as flush_ms= on the next line (clamped to 6553.5 ms). */
static uint32_t s_perf_flush_max_x10 = 0;

static bool nox_3ds_perf_log_enabled(void)
{
    if (s_perf_log_enabled < 0) {
#ifdef NOX_PLAYTEST_HOOK
        s_perf_log_enabled = 1;
#else
        struct stat st;
        s_perf_log_enabled = stat(NOX_3DS_DATA_ROOT "/perf.flag", &st) == 0 ? 1 : 0;
#endif
    }
    return s_perf_log_enabled > 0;
}

void nox_3ds_perf_log_flush(void)
{
    if (s_perf_log_enabled <= 0 || s_perf_log_len == 0)
        return;

    uint64_t t0 = svcGetSystemTick();
    const char *mode = s_perf_log_started ? "a" : "w";
    FILE *f = fopen(NOX_3DS_DATA_ROOT "/perf.log", mode);
    if (f) {
        s_perf_log_started = true;
        fwrite(s_perf_log_buf, 1, s_perf_log_len, f);
        fflush(f);
        fclose(f);
    }
    s_perf_log_len = 0;
    s_perf_last_flush_ms = nox_3ds_get_ticks_ms();

    uint64_t x10 = (svcGetSystemTick() - t0) * 10000u / (uint64_t)SYSCLOCK_ARM11;
    if (x10 > 65535u)
        x10 = 65535u;
    if ((uint32_t)x10 > s_perf_flush_max_x10)
        s_perf_flush_max_x10 = (uint32_t)x10;
}

void nox_3ds_perf_log_sample(const nox_3ds_perf_snapshot_t *snap)
{
    if (!nox_3ds_perf_log_enabled())
        return;
    if (!snap || !snap->valid)
        return;

    uint32_t now_ms = nox_3ds_get_ticks_ms();
    if (s_perf_last_sample_ms != 0 && (uint32_t)(now_ms - s_perf_last_sample_ms) < 3000u)
        return;
    s_perf_last_sample_ms = now_ms;
    if (s_perf_last_flush_ms == 0)
        s_perf_last_flush_ms = now_ms;

    char line[384];
    int n = snprintf(line, sizeof(line),
                     "[%ums] fps=%u.%u cpu=%u.%ums gpu=%u.%ums sim=%u.%ums drw=%u.%ums cnv=%u.%ums bot=%u.%ums vp=%u tex=%u\n",
                     (unsigned)now_ms,
                     (unsigned)(snap->fps_x10 / 10u), (unsigned)(snap->fps_x10 % 10u),
                     (unsigned)(snap->cpu_ms_x10 / 10u), (unsigned)(snap->cpu_ms_x10 % 10u),
                     (unsigned)(snap->gpu_ms_x10 / 10u), (unsigned)(snap->gpu_ms_x10 % 10u),
                     (unsigned)(snap->sim_ms_x10 / 10u), (unsigned)(snap->sim_ms_x10 % 10u),
                     (unsigned)(snap->drw_ms_x10 / 10u), (unsigned)(snap->drw_ms_x10 % 10u),
                     (unsigned)(snap->cnv_ms_x10 / 10u), (unsigned)(snap->cnv_ms_x10 % 10u),
                     (unsigned)(snap->bot_ms_x10 / 10u), (unsigned)(snap->bot_ms_x10 % 10u),
                     (unsigned)snap->vp_w, (unsigned)snap->tex_floors);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = (int)(sizeof(line) - 1u);

    /* Issue #49: append split-timer key=value pairs after the legacy fields (legacy order
     * unchanged so existing parsers keep working). d_* sum to drw; c_* sum to cnv.
     * flush_ms= (SD write time of perf.log itself) is last. Worst case (every field
     * at its type max) is 360 B incl. '\n', inside line[384]. */
    if (n > 0 && line[n - 1] == '\n')
        --n;
    {
        static const char *const k_drw_keys[NOX_3DS_DRW_COUNT] = {
            "d_cli", "d_vis", "d_lit", "d_flr", "d_occ",
            "d_wal", "d_obj", "d_fx", "d_ovl", "d_oth"
        };
        for (unsigned p = 0; p < (unsigned)NOX_3DS_DRW_COUNT && (size_t)n < sizeof(line); ++p) {
            int m = snprintf(line + n, sizeof(line) - (size_t)n, " %s=%u.%ums", k_drw_keys[p],
                             (unsigned)(snap->drw_sub_ms_x10[p] / 10u),
                             (unsigned)(snap->drw_sub_ms_x10[p] % 10u));
            if (m > 0)
                n += m;
        }
        if ((size_t)n < sizeof(line)) {
            int m = snprintf(line + n, sizeof(line) - (size_t)n,
                             " c_eng=%u.%ums c_prep=%u.%ums c_gx=%u.%ums aud=%u.%ums a_pump=%u.%ums"
                             " flush_ms=%u.%u\n",
                             (unsigned)(snap->cnv_eng_ms_x10 / 10u), (unsigned)(snap->cnv_eng_ms_x10 % 10u),
                             (unsigned)(snap->cnv_prep_ms_x10 / 10u), (unsigned)(snap->cnv_prep_ms_x10 % 10u),
                             (unsigned)(snap->cnv_gx_ms_x10 / 10u), (unsigned)(snap->cnv_gx_ms_x10 % 10u),
                             (unsigned)(snap->aud_ms_x10 / 10u), (unsigned)(snap->aud_ms_x10 % 10u),
                             (unsigned)(snap->aud_pump_ms_x10 / 10u), (unsigned)(snap->aud_pump_ms_x10 % 10u),
                             (unsigned)(s_perf_flush_max_x10 / 10u), (unsigned)(s_perf_flush_max_x10 % 10u));
            if (m > 0)
                n += m;
        }
        s_perf_flush_max_x10 = 0;
        if ((size_t)n >= sizeof(line)) {
            n = (int)(sizeof(line) - 1u);
            line[n - 1] = '\n';
        }
    }

    if (s_perf_log_len + (size_t)n >= sizeof(s_perf_log_buf)) {
        nox_3ds_perf_log_flush();
    }
    if (s_perf_log_len + (size_t)n < sizeof(s_perf_log_buf)) {
        memcpy(s_perf_log_buf + s_perf_log_len, line, (size_t)n);
        s_perf_log_len += (size_t)n;
    }

    if ((uint32_t)(now_ms - s_perf_last_flush_ms) >= 15000u) {
        nox_3ds_perf_log_flush();
    }
}

void nox_3ds_apply_o3ds_fast_gfx(void)
{
    /* Disable optional expensive software blend/high-res passes on Old 3DS (268 MHz, no L2),
     * while keeping TexturedFloors = 1 (~4 ms with RAM-cached video.bag), DrawFrontWalls = 1,
     * and RenderGUI = 1 active for authentic visuals and gameplay readability. */
    p3ds_write_u32(&byte_5D4594[2650636], p3ds_read_u32(&byte_5D4594[2650636]) & ~0x400u); /* SoftShadowEdge = 0 */
    p3ds_write_u32(&byte_587000[80812],   1u); /* DrawFrontWalls = 1 */
    p3ds_write_u32(&byte_5D4594[805844],  0u); /* TranslucentFrontWalls = 0 */
    p3ds_write_u32(&byte_587000[80820],   0u); /* HighResFrontWalls = 0 */
    p3ds_write_u32(&byte_587000[154952],  0u); /* HighResFloors = 0 */
    p3ds_write_u32(&byte_5D4594[1193152], 0u); /* LockHighResFloors = 0 */
    p3ds_write_u32(&byte_587000[154956],  1u); /* TexturedFloors = 1 */
    p3ds_write_u32(&byte_587000[154960],  1u); /* TexturedFloors UI mirror = 1 */
    p3ds_write_u32(&byte_5D4594[1193156], 0u); /* Clear temporary pit-tile override */
    sub_481420();                              /* Rebind floor callbacks -> sub_4815E0 + sub_481900 */
    p3ds_write_u32(&byte_587000[80824],   0u); /* TranslucentConsole = 0 */
    p3ds_write_u32(&byte_5D4594[805852],  0u); /* RenderGlow = 0 */
    p3ds_write_u32(&byte_587000[80828],   1u); /* RenderGUI = 1 */
    p3ds_write_u32(&byte_587000[80832],   1u); /* RenderGUI mirror = 1 */
    p3ds_write_u32(&byte_587000[80836],   0u); /* FadeObjects = 0 */
    p3ds_write_u32(&byte_587000[80844],   0u); /* RenderBubbles (HUD vial bubbles) = 0 */
}

bool nox_3ds_migrate_o3ds_fast_gfx_once(void)
{
    if (g_3ds_state.is_new_3ds)
        return false;

    const char *flag_path = NOX_3DS_DATA_ROOT "/o3ds_fast_v2.flag";
    struct stat st;
    if (stat(flag_path, &st) == 0)
        return false;

    nox_3ds_apply_o3ds_fast_gfx();

    FILE *f = fopen(flag_path, "wb");
    if (f) {
        fputs("o3ds_fast_v2\n", f);
        fflush(f);
        fclose(f);
        nox_3ds_commit_save();
    }
    printf("[3ds] Applied one-time Old 3DS fast graphics defaults (%s)\n", flag_path);
    return true;
}
