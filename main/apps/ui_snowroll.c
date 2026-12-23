/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层 · SNOWROLL 滚雪球（360 圆屏 2.5D 体感躲避）
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * ui_snowroll.c —— 滚雪球
 *
 * 玩法：手持机身左右倾斜 → 雪球在雪道上横移；吃雪堆 +24、撞障碍 -25、
 *       迎面雪球看清颜色和标记（蓝 ❄ 干扰 / 绿 ✓ +20 / 红 ✕ -30）；雪球量归零融化。
 *
 * 渲染（v2 直接推屏）：
 *   · 自己画 360×360 大端 RGB565 帧缓冲（PSRAM）：底图 memcpy → 按深度贴精灵 →
 *     玩家雪球 → 飘字 → HUD（圆角胶囊 + 文字，文字用 LVGL 离屏 canvas 绘制）
 *   · 每帧用 sdgoods_lcd_draw_bitmap_safe 整帧推屏（~10ms 级，单面板锁）
 *   · LVGL 只负责：屏幕上的 canvas（控制中心浮层打开/关闭时重绘用）、触摸点按、外壳浮层
 *   · 控制中心打开时外壳 pause 回调停推屏；LVGL 正在 flush 时本帧不推，避免 SPI 抢总线
 *
 * 控制：QMI8658 加速度计（复用 SNOWBALL 已验证的重力向量投影：δ=ĝ−ĝ0，左右=−δy）。
 */

#include "ui_snowroll.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snowroll_assets.h"
#include "sdgoods_audio.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdgoods_app_shell.h"
#include "sdgoods_board.h"
#include "sdgoods_hw_info.h"
#include "sdgoods_lcd.h"
#include "sdgoods_tap.h"

LV_FONT_DECLARE(cn_font_14);
LV_FONT_DECLARE(cn_font_16);

static const char *TAG = "snowroll";

#define W 360
#define H 360
#define HORIZON_Y 150
#define BALL_Y 262
#define BALL_X_MIN 102.0f
#define BALL_X_MAX 258.0f
#define LANE_DX 75.0f
#define DEPTH_F 7.0f
#define Z_FAR 32.0f
#define Z_NEAR (-4.5f)      /* 越过雪球后继续冲到镜头外才消失 */
#define TICK_MS 16
#define MAX_ENT 24
#define MAX_FTAG 4

/* 玩法数值 */
#define AMOUNT_START 100.0f
#define AMOUNT_MAX 999.0f
#define GAIN_PILE 24.0f
#define LOSS_OBSTACLE 25.0f
#define GAIN_GREEN 20.0f
#define LOSS_RED 30.0f
#define SPEED_MIN 10.0f
#define SPEED_MAX 22.0f
#define SPEED_RAMP 0.13f
#define LATERAL_SPEED 300.0f
#define HIT_LANE 0.62f
#define HIT_Z 0.9f
#define SLOW_TIME 0.5f
#define SLOW_FACTOR 0.7f
#define HINT_TIME 2.5f
#define FTAG_TIME 0.7f
/* 跳跃玩法：横跨全路的地面木桩（只能跳过去） */
#define BARRIER_W_SCALE 1.15f
/* 上下倾跳跃：v0/g 决定弹跳高度与滞空（峰值 ~62px、滞空 ~0.57s） */
#define JUMP_V0 430.0f
#define JUMP_G 1500.0f
#define JUMP_TH_ON 0.42f     /* 俯仰超过 ~25° 触发跳跃 */
#define JUMP_TH_OFF 0.20f    /* 回到 ~12° 以内才重新上膛（滞回，防抖） */
#define JUMP_AIR_H 20.0f     /* 离地高于此值视为跳起：越过地面障碍 */
#define JUMP_DEAD_PX 20.0f

/* 关卡：每关有目标里程，达到即过关；共 5 关，通关后结束（不会无限滚）。
 * 越往后基础速度越快、障碍越密、热身期越短。 */
typedef struct {
    float target;      /* 本关目标里程（m） */
    float speed_min;   /* 本关起步速度 */
    float speed_max;   /* 本关速度上限 */
    float speed_ramp;  /* 每秒加速量 */
    float gap_scale;   /* 刷怪间隔缩放（越小越密） */
    float early_s;     /* 本关热身期（秒）：只出温和障碍 */
} level_t;
#define LVL_COUNT 5
#define LEVEL_BONUS 30.0f  /* 每过一关奖励的雪球量 */
static const level_t g_levels[LVL_COUNT] = {
    { 120.0f, 10.0f, 13.0f, 0.08f, 1.15f, 8.0f },
    { 150.0f, 11.5f, 15.0f, 0.08f, 1.05f, 5.0f },
    { 180.0f, 13.0f, 17.5f, 0.08f, 0.95f, 4.0f },
    { 210.0f, 14.5f, 19.5f, 0.08f, 0.88f, 3.0f },
    { 240.0f, 16.0f, 22.0f, 0.08f, 0.80f, 2.0f },
};

typedef enum { ST_TITLE = 0, ST_PLAY, ST_OVER, ST_PAUSE, ST_CLEAR, ST_WIN } state_t;
typedef enum { K_ROCK = 0, K_GINGER, K_PILE, K_BLUE, K_GREEN, K_RED, K_BARRIER } kind_t;

typedef struct {
    bool  active;
    bool  passed;     /* 已越过判定深度（命中或跳过），不再参与碰撞 */
    uint8_t kind;
    float lane;
    float z;
    float vz;
} ent_t;

typedef struct {
    bool  active;
    const sr_sprite_t *sp;
    float x, y, t;
} ftag_t;

/* ---------------- 帧缓冲与 LVGL 对象 ---------------- */
static lv_obj_t   *s_scr;
static lv_obj_t   *s_canvas;    /* 挂在屏上的 canvas（内容 = s_fb，供外壳浮层重绘） */
static lv_obj_t   *s_draw;      /* 不挂屏的 canvas，同一块 s_fb：用于往帧缓冲里画文字 */
static lv_timer_t *s_timer;
static sdgoods_tap_ctx_t s_tap_ctx;
static uint8_t    *s_fb;        /* 360*360*2 大端 RGB565 */
static uint8_t    *s_bg_ram;    /* 底图 PSRAM 副本 */

/* ---------------- 游戏状态 ---------------- */
static state_t s_state = ST_TITLE;
static bool    s_paused_by_shell;
static ent_t   s_ent[MAX_ENT];
static ftag_t  s_ftag[MAX_FTAG];

static float s_px;
static float s_amount;
static float s_disp_d;
static float s_speed;
static float s_roll_phase;   /* 雪球滚动圈数（按行进距离累计） */
static float s_jump_h;       /* 雪球离地高度 px */
static float s_jump_v;       /* 垂直速度 px/s（向上为正） */
static float s_dist;
static float s_time;
static float s_spawn_acc;
static float s_slow_t;
static float s_hint_t;
static float s_peak;
static int   s_best;
static int   s_level;        /* 当前关卡索引（0 起）；过关后 +1，等于 LVL_COUNT 即全部通关 */
static float s_lvl_dist0;    /* 本关起始总里程，用于算本关进度 */

/* ---------------- IMU ---------------- */
static bool  s_zero_ok;
static int   s_calib_n;                       /* 零点标定累计帧数 */
static float s_calib_sx, s_calib_sy, s_calib_sz;
static float s_trim_t;                        /* 小倾角持续时间（缓慢零偏跟踪用） */
static float s_g0x, s_g0y, s_g0z;
static float s_tilt;
static float s_last_gx, s_last_gy, s_last_gz;
static bool  s_last_g_ok;
static bool  s_imu_fail_logged;
static float s_flat_t;
static bool  s_flat_pause_en = false;  /* 默认关闭「平放自动暂停」：正常握持平着看屏时 gz≈1，0.6s 就会误暂停（用户反馈「为什么一会就暂停」）；需要时串口 z 可开 */
static volatile int  s_sim_tilt = 0;
static volatile int  s_sim_pitch = 0;   /* 模拟俯仰：+1 上仰 / -1 下俯（仅调试） */
static bool  s_jump_armed = true;       /* 俯仰滞回：回到小角度才允许下一次跳 */
static bool  s_jump_req;                /* 本帧请求跳跃（IMU 触发或调试键） */
static volatile char s_dbg_cmd;
static int64_t s_last_tap_us;   /* 上一次点按时间：游戏中仅「双击」才暂停，单击不打断 */
static float   s_bgm_delay = -1.0f;   /* 标题页延迟起播 BGM 的倒计时（等界面/系统初始化稳定后再出声） */

/* ---------------- 帧统计 ---------------- */
static int64_t  s_tick_prev_us;
static int64_t  s_work_sum_us, s_work_max_us;
static int64_t  s_gap_sum_us, s_gap_max_us;
static int64_t  s_rend_sum_us, s_push_sum_us;
static uint32_t s_frames;

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void load_best(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open("snowroll", NVS_READONLY, &h) == ESP_OK) {
        (void)nvs_get_u32(h, "best", &v);
        nvs_close(h);
    }
    s_best = (int)v;
}

static void save_best(int v)
{
    nvs_handle_t h;
    if (nvs_open("snowroll", NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_u32(h, "best", (uint32_t)v);
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

/* ============================ 帧缓冲绘制 ============================ */

static bool s_blit_clip_circle;   /* 路侧道具画在圆屏外要裁掉 */

static void fb_blit(const sr_sprite_t *sp, int cx, int cy, int dw, int dh, int amul)
{
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    const int x0 = cx - dw / 2, y0 = cy - dh / 2;
    const int xs = x0 < 0 ? -x0 : 0;
    const int xe = (x0 + dw) > W ? (W - x0) : dw;
    if (xe <= xs) return;

    const uint32_t stepx = ((uint32_t)sp->w << 16) / (uint32_t)dw;
    for (int y = 0; y < dh; y++) {
        const int dy = y0 + y;
        if ((unsigned)dy >= (unsigned)H) continue;
        int xa = xs, xb = xe;   /* 精灵局部 x 范围 */
        if (s_blit_clip_circle) {
            /* 每行先算圆屏弦，和精灵横向范围求交，循环里不再逐像素判定 */
            const int qy = 2 * dy - 359;
            const int lim = 356 * 356 - qy * qy;
            if (lim <= 0) continue;
            const int h = (int)sqrtf((float)lim);
            const int xl = (359 - h + 1) >> 1;
            const int xr = (359 + h) >> 1;
            if (xl > x0 + xa) xa = xl - x0;
            if (xr < x0 + xb - 1) xb = xr - x0 + 1;
            if (xa >= xb) continue;
        }
        const int sy = (int)(((uint32_t)y * sp->h) / (uint32_t)dh);
        const uint8_t *srow = sp->px + (size_t)sy * sp->w * 2;
        const uint8_t *arow = sp->a ? sp->a + (size_t)sy * sp->w : NULL;
        uint8_t *d = s_fb + ((size_t)dy * W + x0 + xa) * 2;
        uint32_t sx_acc = (uint32_t)xa * stepx;
        const int n = xb - xa;
        for (int i = 0; i < n; i++, sx_acc += stepx, d += 2) {
            const int sx = (int)(sx_acc >> 16);
            uint8_t a = arow ? arow[sx] : 255;
            if (amul != 255) a = (uint8_t)((a * amul) / 255);
            if (a == 0) continue;
            const uint8_t sh = srow[sx * 2], sl = srow[sx * 2 + 1];
            if (a == 255) {
                d[0] = sh; d[1] = sl;
                continue;
            }
            const uint16_t sc = (uint16_t)((sh << 8) | sl);
            const uint16_t dc = (uint16_t)((d[0] << 8) | d[1]);
            const int sr = (sc >> 11) & 31, sg = (sc >> 5) & 63, sb = sc & 31;
            const int dr = (dc >> 11) & 31, dg = (dc >> 5) & 63, db = dc & 31;
            const int ia = 255 - a;
            const int r = (sr * a + dr * ia) / 255;
            const int g = (sg * a + dg * ia) / 255;
            const int b = (sb * a + db * ia) / 255;
            const uint16_t oc = (uint16_t)((r << 11) | (g << 5) | b);
            d[0] = (uint8_t)(oc >> 8);
            d[1] = (uint8_t)(oc & 0xFF);
        }
    }
}

/* 实心圆角矩形（alpha 混合到帧缓冲） */
static void fb_round_rect(int rx, int ry, int w, int h, int r, uint32_t rgb888, int alpha)
{
    const int sr = (rgb888 >> 19) & 31, sg = (rgb888 >> 10) & 63, sb = (rgb888 >> 3) & 31;
    const uint16_t c565 = (uint16_t)((sr << 11) | (sg << 5) | sb);
    const int ia = 255 - alpha;
    for (int i = 0; i < h; i++) {
        const int y = ry + i;
        if ((unsigned)y >= (unsigned)H) continue;
        float inset = 0.0f;
        if (i < r) {
            const float dy = (float)(r - i) - 0.5f;
            inset = (float)r - sqrtf((float)(r * r) - dy * dy);
        } else if (i >= h - r) {
            const float dy = (float)(i - (h - r)) + 0.5f;
            inset = (float)r - sqrtf((float)(r * r) - dy * dy);
        }
        int x1 = rx + (int)lroundf(inset);
        int x2 = rx + w - 1 - (int)lroundf(inset);
        if (x1 < 0) x1 = 0;
        if (x2 >= W) x2 = W - 1;
        if (x1 > x2) continue;
        uint8_t *d = s_fb + ((size_t)y * W + x1) * 2;
        if (alpha >= 255) {
            for (int x = x1; x <= x2; x++, d += 2) {
                d[0] = (uint8_t)(c565 >> 8);
                d[1] = (uint8_t)(c565 & 0xFF);
            }
        } else {
            for (int x = x1; x <= x2; x++, d += 2) {
                const uint16_t dc = (uint16_t)((d[0] << 8) | d[1]);
                const int dr = (dc >> 11) & 31, dg = (dc >> 5) & 63, db = dc & 31;
                const int rr = (sr * alpha + dr * ia) / 255;
                const int gg = (sg * alpha + dg * ia) / 255;
                const int bb = (sb * alpha + db * ia) / 255;
                const uint16_t oc = (uint16_t)((rr << 11) | (gg << 5) | bb);
                d[0] = (uint8_t)(oc >> 8);
                d[1] = (uint8_t)(oc & 0xFF);
            }
        }
    }
}

/* 椭圆软阴影（径向衰减，平方曲线边缘更软），直接混合到帧缓冲 */
static void fb_shadow(int cx, int cy, int rx, int ry, int max_alpha)
{
    if (rx < 1) rx = 1;
    if (ry < 1) ry = 1;
    int ix1 = cx - rx, ix2 = cx + rx;
    int iy1 = cy - ry, iy2 = cy + ry;
    if (ix1 < 0) ix1 = 0;
    if (ix2 >= W) ix2 = W - 1;
    if (iy1 < 0) iy1 = 0;
    if (iy2 >= H) iy2 = H - 1;
    if (ix1 > ix2 || iy1 > iy2) return;
    const float inv_rx = 1.0f / (float)rx, inv_ry = 1.0f / (float)ry;
    for (int y = iy1; y <= iy2; y++) {
        const float dy = (float)(y - cy) * inv_ry;
        const float dy2 = dy * dy;
        if (dy2 >= 1.0f) continue;
        int xa = ix1, xb = ix2;
        if (s_blit_clip_circle) {
            const int qy = 2 * y - 359;
            const int lim = 356 * 356 - qy * qy;
            if (lim <= 0) continue;
            const int h = (int)sqrtf((float)lim);
            const int xl = (359 - h + 1) >> 1;
            const int xr = (359 + h) >> 1;
            if (xl > xa) xa = xl;
            if (xr < xb) xb = xr;
            if (xa > xb) continue;
        }
        uint8_t *d = s_fb + ((size_t)y * W + xa) * 2;
        for (int x = xa; x <= xb; x++, d += 2) {
            const float dx = (float)(x - cx) * inv_rx;
            const float r2 = dx * dx + dy2;
            if (r2 >= 1.0f) continue;
            const int a = (int)((float)max_alpha * (1.0f - r2));
            if (a <= 0) continue;
            const uint16_t dc = (uint16_t)((d[0] << 8) | d[1]);
            const int dr = (dc >> 11) & 31, dg = (dc >> 5) & 63, db = dc & 31;
            const int ia = 255 - a;
            /* 冷深蓝阴影色 (0, 2, 8) in RGB565 */
            const int rr = (dr * ia) / 255;
            const int gg = (2 * a + dg * ia) / 255;
            const int bb = (8 * a + db * ia) / 255;
            const uint16_t oc = (uint16_t)((rr << 11) | (gg << 5) | bb);
            d[0] = (uint8_t)(oc >> 8);
            d[1] = (uint8_t)(oc & 0xFF);
        }
    }
}

/* 用 LVGL 离屏 canvas 往 s_fb 上写字 */
static void fb_text(const char *txt, int x, int y, int max_w, const lv_font_t *font,
                    uint32_t color, lv_text_align_t align)
{
    if (!s_draw) return;
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.color = lv_color_hex(color);
    dsc.font = font;
    dsc.align = align;
    dsc.opa = LV_OPA_COVER;
    lv_canvas_draw_text(s_draw, x, y, max_w, &dsc, txt);
}

/* ============================ HUD / 覆盖层 ============================ */

static void draw_hud(void)
{
    fb_round_rect(80, 62, 200, 34, 17, 0x26384F, 235);
    if (s_hint_t > 0.0f) {
        fb_text("迎面雪球 看清颜色和标记", 80, 62 + (34 - 14) / 2, 200, &cn_font_14, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
    } else {
        char buf[32];
        const int lv = (s_state == ST_CLEAR) ? s_level : ((s_level < LVL_COUNT ? s_level : LVL_COUNT - 1) + 1);
        snprintf(buf, sizeof(buf), "第%d关 雪球量%d", lv, (int)lroundf(s_amount));
        fb_text(buf, 80, 62 + (34 - 16) / 2, 200, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
    }
    /* 本关进度条（HUD 胶囊下方） */
    if (s_level < LVL_COUNT) {
        float prog = (s_dist - s_lvl_dist0) / g_levels[s_level].target;
        prog = clampf(prog, 0.0f, 1.0f);
        fb_round_rect(110, 101, 140, 7, 3, 0x101C2C, 190);
        const int fw = (int)(140.0f * prog);
        if (fw > 4) {
            fb_round_rect(110, 101, fw, 7, 3, 0xFFD166, 240);
        }
    }
}

static void draw_overlay(int which)   /* 1 title / 2 over / 3 pause */
{
    if (which == 1) {
        fb_round_rect(50, 92, 260, 180, 22, 0x12233A, 208);
        fb_text("SNOWROLL", 50, 100, 260, &lv_font_montserrat_28, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        fb_text("滚雪球", 50, 142, 260, &cn_font_16, 0xFFD166, LV_TEXT_ALIGN_CENTER);
        fb_text("倾斜机身左右躲障碍", 50, 168, 260, &cn_font_14, 0xDFE9F5, LV_TEXT_ALIGN_CENTER);
        fb_text("点屏开始", 50, 196, 260, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        char buf[32];
        snprintf(buf, sizeof(buf), "最高分 %d", s_best);
        fb_text(buf, 50, 226, 260, &cn_font_14, 0xB9C8DA, LV_TEXT_ALIGN_CENTER);
    } else if (which == 2) {
        fb_round_rect(60, 104, 240, 156, 22, 0x12233A, 208);
        fb_text("雪球融化了", 60, 118, 240, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        char buf[40];
        snprintf(buf, sizeof(buf), "第%d关 里程%d m", s_level + 1, (int)s_dist);
        fb_text(buf, 60, 148, 240, &cn_font_14, 0xDFE9F5, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "最高分 %d", s_best);
        fb_text(buf, 60, 172, 240, &cn_font_14, 0xFFD166, LV_TEXT_ALIGN_CENTER);
        fb_text("点屏再来一局", 60, 204, 240, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
    } else if (which == 3) {
        fb_round_rect(90, 138, 180, 88, 20, 0x12233A, 208);
        fb_text("已暂停", 90, 152, 180, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        fb_text("点屏继续", 90, 182, 180, &cn_font_14, 0xDFE9F5, LV_TEXT_ALIGN_CENTER);
    } else if (which == 4) {   /* 过关 */
        char buf[40];
        fb_round_rect(50, 100, 260, 156, 22, 0x12233A, 214);
        fb_text("圣诞快乐", 50, 112, 260, &cn_font_16, 0xFFD166, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "第 %d 关 通过", s_level);
        fb_text(buf, 50, 142, 260, &cn_font_14, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "奖励 +%d 雪球", (int)LEVEL_BONUS);
        fb_text(buf, 50, 166, 260, &cn_font_14, 0xDFE9F5, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "点屏进入第 %d 关", s_level + 1);
        fb_text(buf, 50, 204, 260, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
    } else if (which == 5) {   /* 全部通关 */
        char buf[40];
        fb_round_rect(46, 86, 268, 190, 22, 0x12233A, 214);
        fb_text("圣诞快乐！", 46, 98, 268, &cn_font_16, 0xFFD166, LV_TEXT_ALIGN_CENTER);
        fb_text("全部通关", 46, 126, 268, &cn_font_14, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "总里程 %d m", (int)s_dist);
        fb_text(buf, 46, 154, 268, &cn_font_14, 0xDFE9F5, LV_TEXT_ALIGN_CENTER);
        snprintf(buf, sizeof(buf), "最高分 %d", s_best);
        fb_text(buf, 46, 178, 268, &cn_font_14, 0xFFD166, LV_TEXT_ALIGN_CENTER);
        fb_text("点屏再玩一次", 46, 216, 268, &cn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_CENTER);
    }
}

/* ============================ 2.5D 渲染 ============================ */

static const sr_sprite_t *ent_sprite(uint8_t k)
{
    switch (k) {
    case K_ROCK:   return &sr_rock;
    case K_GINGER: return &sr_ginger;
    case K_PILE:   return &sr_pile;
    case K_BLUE:   return &sr_ball_blue;
    case K_GREEN:  return &sr_ball_green;
    case K_RED:    return &sr_ball_red;
    case K_BARRIER: return &sr_barrier;
    default:       return &sr_rock;
    }
}

static const sr_sprite_t *ent_tag(uint8_t k)
{
    switch (k) {
    case K_ROCK:
    case K_GINGER: return &sr_tag_minus;
    case K_PILE:   return &sr_tag_plus;
    case K_BLUE:   return &sr_plate_blue;
    case K_GREEN:  return &sr_plate_green;
    case K_RED:    return &sr_plate_red;
    case K_BARRIER: return &sr_tag_minus;
    default:       return NULL;
    }
}

typedef struct { int x1, y1, x2, y2; } rect_t;
static rect_t s_prev_bbox;
static bool   s_prev_valid;

static void bbox_add(rect_t *b, int x1, int y1, int x2, int y2)
{
    if (x1 < b->x1) b->x1 = x1;
    if (y1 < b->y1) b->y1 = y1;
    if (x2 > b->x2) b->x2 = x2;
    if (y2 > b->y2) b->y2 = y2;
}

static void restore_rect(int x1, int y1, int x2, int y2)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= W) x2 = W - 1;
    if (y2 >= H) y2 = H - 1;
    if (x1 > x2 || y1 > y2) return;
    const uint8_t *bg = s_bg_ram ? s_bg_ram : sr_bg.px;
    const size_t row_bytes = (size_t)(x2 - x1 + 1) * 2;
    for (int y = y1; y <= y2; y++) {
        memcpy(s_fb + ((size_t)y * W + x1) * 2, bg + ((size_t)y * W + x1) * 2, row_bytes);
    }
}

/* 动态车道虚线：随行进距离 s_dist 向近处滚动（透视投影与实体同一深度映射）。
 * 底图已把静态虚线抹掉，这里按 3 条分隔线（左/中/右）逐段重画。 */
#define DASH_GAP 3.0f
#define DASH_LEN 1.5f
static void draw_dashes(void)
{
    const uint16_t c565 = (uint16_t)((28 << 11) | (18 << 5) | 9);  /* 红 ~ #E5484D */
    const float base = fmodf(s_dist, DASH_GAP);
    for (int k = -1; k < 14; k++) {
        float z1 = (float)k * DASH_GAP - base;   /* 近端 */
        if (z1 > Z_FAR) break;
        float z2 = z1 + DASH_LEN;                /* 远端 */
        if (z2 < -3.2f) continue;
        if (z1 < -3.2f) z1 = -3.2f;
        const float s1 = DEPTH_F / (DEPTH_F + z1);
        const float s2 = DEPTH_F / (DEPTH_F + z2);
        int y1 = (int)lroundf((float)HORIZON_Y + (float)(BALL_Y - HORIZON_Y) * s1);
        int y2 = (int)lroundf((float)HORIZON_Y + (float)(BALL_Y - HORIZON_Y) * s2);
        if (y1 > 359) y1 = 359;
        if (y2 < HORIZON_Y + 1) y2 = HORIZON_Y + 1;
        if (y1 <= y2) continue;
        const float inv = 1.0f / (float)(y1 - y2);
        for (int y = y2; y <= y1; y++) {
            const float t = (float)(y - y2) * inv;
            const float s = s2 + (s1 - s2) * t;
            int hw = (int)lroundf(2.2f * s);
            if (hw < 1) hw = 1;
            uint8_t *row = s_fb + (size_t)y * W * 2;
            for (int side = -1; side <= 1; side++) {
                const int xc = (int)lroundf(180.0f + (float)side * 44.0f * s);
                int x0 = xc - hw, x1 = xc + hw;
                if (x0 < 0) x0 = 0;
                if (x1 >= W) x1 = W - 1;
                for (int x = x0; x <= x1; x++) {
                    uint8_t *d = row + (size_t)x * 2;
                    d[0] = (uint8_t)(c565 >> 8);
                    d[1] = (uint8_t)(c565 & 0xFF);
                }
            }
        }
    }
}

/* 路侧滚动道具：沿路肩外成排、等距、底部踩在雪坡上，随 z 向近处滚动。
 * 路缘线实测世界坐标 u_edge(s) ≈ 105 + 20/s，道具放在 u_edge 之外就不会压到路面。 */
#define PROP_GAP 2.6f

static const sr_sprite_t *prop_by_id(int t)
{
    static const sr_sprite_t *const P[8] = {
        &sr_prop_tree, &sr_prop_lamp, &sr_prop_snowman, &sr_prop_gift,
        &sr_prop_house, &sr_prop_pine, &sr_prop_candy, &sr_prop_mound,
    };
    return P[t & 7];
}

static void prop_draw(const sr_sprite_t *sp, float z, int side, float du, float pscale, rect_t *bb)
{
    if (z <= -6.0f || z > Z_FAR) return;
    const float s = DEPTH_F / (DEPTH_F + z);
    if (s > 1.9f) return;
    const float ground_y = (float)HORIZON_Y + (float)(BALL_Y - HORIZON_Y) * s;
    const float edge_u = 105.0f + 20.0f / s;
    const float u = edge_u + du;
    const int cx = (int)lroundf(180.0f + (float)side * u * s);
    int dw = (int)lroundf((float)sp->w * s * pscale);
    int dh = (int)lroundf((float)sp->h * s * pscale);
    if (dw < 2 || dh < 2) return;
    /* 底部踩在雪面上（略微埋进雪里 5% 显得踏实） */
    const int cy = (int)lroundf(ground_y - (float)dh * 0.45f);
    /* 整个精灵在圆屏外就先跳过（不然 fb_blit/fb_shadow 还要逐像素裁剪） */
    {
        const int rx0 = cx - dw / 2, rx1 = cx + dw / 2;
        const int ry0 = cy - dh / 2, ry1 = cy + dh / 2;
        const int nx = 179 - (rx0 > 179 ? rx0 : (rx1 < 179 ? rx1 : 179));
        const int ny = 179 - (ry0 > 179 ? ry0 : (ry1 < 179 ? ry1 : 179));
        if (nx * nx + ny * ny > 178 * 178) return;
    }
    const int shy = (int)lroundf(ground_y);
    const int shrx = (int)lroundf((float)dw * 0.42f);
    const int shry = (int)lroundf((float)dh * 0.09f);
    if (shry >= 1) {
        fb_shadow(cx, shy, shrx, shry, 110);
        bbox_add(bb, cx - shrx - 1, shy - shry - 1, cx + shrx + 1, shy + shry + 1);
    }
    fb_blit(sp, cx, cy, dw, dh, 255);
    bbox_add(bb, cx - dw / 2 - 2, cy - dh / 2 - 2, cx + dw / 2 + 2, cy + dh / 2 + 2);
}

static void draw_props(rect_t *bb)
{
    const float base = fmodf(s_dist, PROP_GAP);
    s_blit_clip_circle = true;
    for (int k = 22; k >= -1; k--) {
        const float z = (float)k * PROP_GAP - base;
        /* 前排在 z，后排在 z+1.3（更远一点、更靠外）；从远到近画 */
        if ((k & 3) == 0) {
            const float zb = z + 1.3f;
            prop_draw(prop_by_id(4 + (k / 2)), zb, 1, 34.0f + 6.0f * (float)((k / 2) % 3), 1.18f, bb);
            prop_draw(prop_by_id(5 + (k / 2) * 3), zb, -1, 34.0f + 6.0f * (float)((k / 2) % 3), 1.18f, bb);
        }
        /* 前排：左右两侧同一深度成对，类型错开，等距排列 */
        const int kl = ((k % 12) + 12) % 12;
        const int kr = ((k % 12) + 12) % 12;
        static const uint8_t seqL[12] = { 0, 1, 2, 0, 4, 1, 3, 0, 5, 6, 2, 7 };
        static const uint8_t seqR[12] = { 1, 5, 2, 1, 0, 6, 4, 0, 1, 3, 5, 7 };
        /* 两侧都从雪坡上开始，离路缘留一点点雪边 */
        prop_draw(prop_by_id(seqL[kl]), z, -1, 12.0f + 4.0f * (float)(kl % 2), 1.0f, bb);
        prop_draw(prop_by_id(seqR[kr]), z, 1, 12.0f + 4.0f * (float)(kr % 2), 1.0f, bb);
    }
    s_blit_clip_circle = false;
}

/* 画单个实体（含地面阴影与标牌）。越过雪球（z<0）后不淡出：按真实透视继续放大并滑到屏幕下方，
 * 直到彻底出画（z<Z_NEAR）才注销，视觉上就是「滚过雪球继续跑到身后」 */
static void draw_ent(const ent_t *e, rect_t *bb)
{
    float s = DEPTH_F / (DEPTH_F + e->z);
    if (s > 2.6f) s = 2.6f;
    const int a = 255;
    const sr_sprite_t *sp = ent_sprite(e->kind);
    int dw = (int)lroundf((float)sp->w * s);
    int dh = (int)lroundf((float)sp->h * s);
    if (e->kind == K_BARRIER) {
        dw = (int)lroundf((float)dw * BARRIER_W_SCALE);
        dh = (int)lroundf((float)dh * BARRIER_W_SCALE);
    }
    const int cx = (int)lroundf(180.0f + e->lane * LANE_DX * s);
    const int cy = (int)lroundf((float)HORIZON_Y + (float)(BALL_Y - HORIZON_Y) * s);
    /* 地面软阴影（随深度缩放），先画在实体下面 */
    {
        const int shy = cy + (int)lroundf((float)dh * 0.40f);
        const int shrx = (int)lroundf((float)dw * 0.48f);
        const int shry = (int)lroundf((float)dh * 0.13f);
        const int sha = (int)lroundf(100.0f * (s > 1.0f ? 1.0f : s));
        if (shry >= 1 && sha > 0) {
            fb_shadow(cx, shy, shrx, shry, sha);
            bbox_add(bb, cx - shrx - 1, shy - shry - 1, cx + shrx + 1, shy + shry + 1);
        }
    }
    fb_blit(sp, cx, cy, dw, dh, a);
    bbox_add(bb, cx - dw / 2 - 1, cy - dh / 2 - 1, cx + dw / 2 + 1, cy + dh / 2 + 1);

    const sr_sprite_t *tg = ent_tag(e->kind);
    if (tg) {
        int tw = (int)lroundf((float)tg->w * s);
        if (tw < 26) tw = 26;
        const int th = tw * tg->h / tg->w;
        const int ty = cy - dh / 2 - th / 2 - (int)(4.0f * s);
        fb_blit(tg, cx, ty, tw, th, a);
        bbox_add(bb, cx - tw / 2 - 1, ty - th / 2 - 1, cx + tw / 2 + 1, ty + th / 2 + 1);
    }
}

/* 画场景动态层（实体/雪球/飘字），并把占用的包围盒累加进 bb */
static void draw_scene(rect_t *bb)
{
    int idx[MAX_ENT];
    int n = 0;
    for (int i = 0; i < MAX_ENT; i++) {
        if (s_ent[i].active && s_ent[i].z > Z_NEAR) idx[n++] = i;
    }
    for (int i = 1; i < n; i++) {
        const int v = idx[i];
        int j = i - 1;
        while (j >= 0 && s_ent[idx[j]].z < s_ent[v].z) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = v;
    }

    /* 动态车道虚线（最底层：实体/雪球都压在上面） */
    draw_dashes();
    bbox_add(bb, 86, HORIZON_Y + 2, 274, 359);
    /* 路侧滚动道具（远景烘焙底图之上、实体之下） */
    draw_props(bb);

    /* 比雪球远的实体先画（雪球压在它们上面） */
    for (int k = 0; k < n; k++) {
        if (s_ent[idx[k]].z >= 0.0f) draw_ent(&s_ent[idx[k]], bb);
    }

    const int ball_d = (int)lroundf(s_disp_d);
    const int ball_x = (int)lroundf(s_px);
    const float jh = s_jump_h;
    const float shk = 1.0f / (1.0f + jh / 110.0f);   /* 跳得越高，影子越小越淡 */
    /* 雪球落地软阴影：略宽于球、向下偏移，露出球底一圈压暗的雪地；跳起时留在地面 */
    {
        const int shy = BALL_Y + (int)lroundf((float)ball_d * 0.42f);
        const int shrx = (int)lroundf((float)ball_d * 0.52f * shk);
        const int shry = (int)lroundf((float)ball_d * 0.16f * shk);
        const int sha = (int)lroundf(135.0f * shk);
        if (shry >= 1) {
            fb_shadow(ball_x, shy, shrx, shry, sha);
            bbox_add(bb, ball_x - shrx - 1, shy - shry - 1, ball_x + shrx + 1, shy + shry + 1);
        }
    }
    int fidx = (int)(s_roll_phase * 12.0f) % 12;
    if (fidx < 0) fidx = 0;
    const int ball_y = BALL_Y - (int)lroundf(jh);
    fb_blit(&sr_ball_frames[fidx], ball_x, ball_y, ball_d, ball_d, 255);
    bbox_add(bb, ball_x - ball_d / 2 - 1, ball_y - ball_d / 2 - 1, ball_x + ball_d / 2 + 1, ball_y + ball_d / 2 + 1);

    for (int i = 0; i < MAX_FTAG; i++) {
        if (!s_ftag[i].active) continue;
        const float t = s_ftag[i].t / FTAG_TIME;
        const int y = (int)(s_ftag[i].y - 30.0f * t);
        int a = (int)(255.0f * (1.0f - t));
        if (a < 0) a = 0;
        if (a > 255) a = 255;
        const int fx = (int)s_ftag[i].x;
        fb_blit(s_ftag[i].sp, fx, y, 46, 24, a);
        bbox_add(bb, fx - 24, y - 13, fx + 24, y + 13);
    }

    /* 比雪球近（已越过）的实体最后画：压在雪球上面，继续放大下移直到出画 */
    s_blit_clip_circle = true;
    for (int k = 0; k < n; k++) {
        if (s_ent[idx[k]].z < 0.0f) draw_ent(&s_ent[idx[k]], bb);
    }
    s_blit_clip_circle = false;
}

/* 整屏重绘（状态切换用）：底图 + 场景 + HUD/覆盖层 */
static void render_full(void)
{
    memcpy(s_fb, s_bg_ram ? s_bg_ram : sr_bg.px, (size_t)W * H * 2);
    rect_t bb = { W, H, -1, -1 };
    draw_scene(&bb);
    if (s_state == ST_PLAY || s_state == ST_PAUSE || s_state == ST_CLEAR) draw_hud();
    if (s_state == ST_TITLE) draw_overlay(1);
    else if (s_state == ST_OVER) draw_overlay(2);
    else if (s_state == ST_PAUSE) draw_overlay(3);
    else if (s_state == ST_CLEAR) draw_overlay(4);
    else if (s_state == ST_WIN) draw_overlay(5);
    s_prev_valid = false;
}

/* 游戏中逐帧重绘（脏区）：只恢复上一帧动态区 + HUD 区，避免每帧 259KB 全屏 memcpy */
static void render_play(void)
{
    if (s_prev_valid) restore_rect(s_prev_bbox.x1, s_prev_bbox.y1, s_prev_bbox.x2, s_prev_bbox.y2);
    rect_t bb = { W, H, -1, -1 };
    /* HUD 区总是重画（胶囊半透明，底下要先恢复底图） */
    restore_rect(78, 60, 282, 110);
    draw_scene(&bb);
    draw_hud();
    bbox_add(&bb, 78, 60, 282, 110);
    s_prev_bbox = bb;
    s_prev_valid = true;
}

/* LVGL 是否正在推屏（异步 flush）：正在推就跳过本帧直接推，避免抢 SPI */
static bool lvgl_flushing(void)
{
    lv_disp_t *d = lv_disp_get_default();
    if (!d) return false;
    lv_disp_draw_buf_t *db = lv_disp_get_draw_buf(d);
    return db && db->flushing;
}

/* 整帧推屏：直接走 esp_lcd_panel_draw_bitmap（与 LVGL 异步 flush 同一条路，
 * 流式分片 6~10ms；平台 safe 版本按 8KB 弹跳带逐带同步等待，整屏要 55ms，不能用）。
 * PSRAM 源必须先 cache 回写（C2M）。LVGL 正在 flush 时本帧跳过。 */
static void push_frame(void)
{
    if (lvgl_flushing()) return;
#if CONFIG_SPIRAM && SOC_CACHE_WRITEBACK_SUPPORTED
    if (esp_ptr_external_ram(s_fb)) {
        (void)esp_cache_msync((void *)s_fb, (size_t)W * H * 2,
                              ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
#endif
    (void)esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, W, H, s_fb);
}

/* ============================ IMU 控制 ============================ */

/* 重开零点标定：接下来 CALIB_N 帧取平均作为零点（单帧容易抓到抖动/偏姿态） */
#define CALIB_N 14
static void imu_capture_zero(void)
{
    s_zero_ok = false;
    s_calib_n = 0;
    s_calib_sx = s_calib_sy = s_calib_sz = 0.0f;
    s_trim_t = 0.0f;
    s_tilt = 0.0f;
}

/* 采样一次加速度计 → 单位重力向量（s_last_g*） */
static bool imu_sample(void)
{
    int ax, ay, az;
    if (!sdgoods_hw_accel(&ax, &ay, &az)) {
        if (!s_imu_fail_logged) {
            s_imu_fail_logged = true;
            ESP_LOGW(TAG, "accel read failed (IMU unavailable?)");
        }
        return false;
    }
    const float mag = sqrtf((float)ax * (float)ax + (float)ay * (float)ay + (float)az * (float)az);
    if (mag < 400.0f || mag > 3000.0f) return false;
    s_last_gx = (float)ax / mag;
    s_last_gy = (float)ay / mag;
    s_last_gz = (float)az / mag;
    s_last_g_ok = true;
    return true;
}

static void imu_update(float dt)
{
    if (!imu_sample()) return;

    if (fabsf(s_last_gz) > 0.85f) s_flat_t += dt;
    else s_flat_t = 0.0f;

    if (!s_zero_ok) {
        /* 标定中：累计重力向量，取平均做零点；期间雪球保持不动 */
        s_calib_sx += s_last_gx;
        s_calib_sy += s_last_gy;
        s_calib_sz += s_last_gz;
        if (++s_calib_n >= CALIB_N) {
            const float inv = 1.0f / (float)s_calib_n;
            float x = s_calib_sx * inv, y = s_calib_sy * inv, z = s_calib_sz * inv;
            const float m = sqrtf(x * x + y * y + z * z);
            if (m > 0.5f) {
                s_g0x = x / m; s_g0y = y / m; s_g0z = z / m;
                s_zero_ok = true;
                s_tilt = 0.0f;
                s_jump_armed = true;
                s_jump_req = false;
                ESP_LOGI(TAG, "imu zero: g=(%.2f,%.2f,%.2f) n=%d", s_g0x, s_g0y, s_g0z, s_calib_n);
            } else {
                s_calib_n = 0; s_calib_sx = s_calib_sy = s_calib_sz = 0.0f;
            }
        }
        s_tilt = 0.0f;
        return;
    }

    const float day = s_last_gy - s_g0y;
    const float raw = -day / 0.7071f;

    /* 俯仰（上下倾）：绕机身左右轴转，重力变化在 x-z 平面；与左右倾（y 分量）分开 */
    const float pdx = s_last_gx - s_g0x;
    const float pdz = s_last_gz - s_g0z;
    float pitch = sqrtf(pdx * pdx + pdz * pdz) / 0.7071f;
    if (s_sim_pitch != 0) pitch = (float)(s_sim_pitch > 0 ? s_sim_pitch : -s_sim_pitch);

    /* 缓慢零偏跟踪：左右端平（|raw|<0.22）且不俯仰时，慢慢把 y 零点挪向当前重力，
     * 消掉起身后姿势和开局零点不一致造成的偏左/偏右；只动 y 分量，不动 x/z 俯仰基准 */
    if (fabsf(raw) < 0.22f && pitch < 0.15f) {
        s_trim_t += dt;
        if (s_trim_t > 1.2f) {
            const float k = clampf(dt * 1.2f, 0.0f, 1.0f);
            float nx = s_g0x, ny = s_g0y + (s_last_gy - s_g0y) * k, nz = s_g0z;
            const float m = sqrtf(nx * nx + ny * ny + nz * nz);
            if (m > 0.5f) { s_g0x = nx / m; s_g0y = ny / m; s_g0z = nz / m; }
        }
    } else {
        s_trim_t = 0.0f;
    }

    /* 跳跃触发（滞回）：俯仰角超过 JUMP_TH_ON 触发一次；回到 JUMP_TH_OFF 以内重新上膛 */
    if (s_jump_armed) {
        if (pitch > JUMP_TH_ON) {
            s_jump_armed = false;
            s_jump_req = true;
        }
    } else if (pitch < JUMP_TH_OFF) {
        s_jump_armed = true;
    }
    /* 死区 ±5°（0.09 归一量）：水平持机时传感器零偏/手抖不推雪球；
     * 出死区后线性映射到 [-1,1]，满偏 ±45° 左右 */
    const float DZ = 0.09f;
    float vx;
    if (fabsf(raw) <= DZ) vx = 0.0f;
    else {
        const float mag = (fabsf(raw) - DZ) / (1.0f - DZ);
        vx = (raw > 0.0f ? 1.0f : -1.0f) * (mag > 1.0f ? 1.0f : mag);
    }
    if (s_sim_tilt != 0) vx = (float)s_sim_tilt;
    s_tilt += (vx - s_tilt) * clampf(dt * 16.0f, 0.0f, 1.0f);
}

/* ============================ 实体与生成 ============================ */

static void ent_add_z(uint8_t kind, float lane, float vz, float z)
{
    for (int i = 0; i < MAX_ENT; i++) {
        if (!s_ent[i].active) {
            s_ent[i].active = true;
            s_ent[i].passed = false;
            s_ent[i].kind = kind;
            s_ent[i].lane = lane;
            s_ent[i].z = z;
            s_ent[i].vz = vz;
            return;
        }
    }
}

static void ent_add(uint8_t kind, float lane, float vz)
{
    ent_add_z(kind, lane, vz, Z_FAR);
}

static int rand_lane(void)
{
    return (int)(esp_random() % 3u) - 1;
}

static int rand_other_lane(int not_lane)
{
    int l = rand_lane();
    if (l == not_lane) l = (l == 1) ? -1 : l + 1;
    return l;
}

static void spawn_row(void)
{
    const uint32_t r = esp_random() % 100u;
    const float early_s = (s_level < LVL_COUNT) ? g_levels[s_level].early_s : 0.0f;
    const bool early = (s_time < early_s);

    if (early) {
        if (r < 30u) {                       /* 地面木桩：横跨全路，只能跳过去 */
            ent_add(K_BARRIER, 0.0f, 0.0f);
        } else if (r < 80u) {
            ent_add((esp_random() & 1u) ? K_ROCK : K_GINGER, (float)rand_lane(), 0.0f);
        } else {
            ent_add(K_PILE, (float)rand_lane(), 0.0f);
        }
        return;
    }

    if (r < 16u) {
        /* 地面木桩：横跨全路，只能跳过去 */
        ent_add(K_BARRIER, 0.0f, 0.0f);
    } else if (r < 32u) {
        const int lane = rand_lane();
        ent_add(K_PILE, (float)lane, 0.0f);
        if ((esp_random() % 100u) < 40u) ent_add(K_PILE, (float)rand_other_lane(lane), 0.0f);
    } else if (r < 52u) {
        const int lane = rand_lane();
        ent_add((esp_random() & 1u) ? K_ROCK : K_GINGER, (float)lane, 0.0f);
        if ((esp_random() % 100u) < 35u) ent_add(K_PILE, (float)rand_other_lane(lane), 0.0f);
    } else if (r < 64u) {
        const int free_lane = rand_lane();
        for (int l = -1; l <= 1; l++) {
            if (l != free_lane) ent_add((esp_random() & 1u) ? K_ROCK : K_GINGER, (float)l, 0.0f);
        }
    } else if (r < 76u) {
        static const uint8_t kinds[3] = { K_BLUE, K_GREEN, K_RED };
        ent_add(kinds[esp_random() % 3u], (float)rand_lane(), 8.0f);
        s_hint_t = HINT_TIME;
    } else if (r < 90u) {
        const int lane = rand_lane();
        ent_add(K_PILE, (float)lane, 0.0f);
        if ((esp_random() % 100u) < 40u) ent_add(K_PILE, (float)rand_other_lane(lane), 0.0f);
    } else {
        static const uint8_t kinds[3] = { K_BLUE, K_GREEN, K_RED };
        ent_add(kinds[esp_random() % 3u], (float)rand_lane(), 8.0f);
        s_hint_t = HINT_TIME;
    }
}

static void add_ftag(const sr_sprite_t *sp)
{
    for (int i = 0; i < MAX_FTAG; i++) {
        if (!s_ftag[i].active) {
            s_ftag[i].active = true;
            s_ftag[i].sp = sp;
            s_ftag[i].x = s_px;
            s_ftag[i].y = (float)(BALL_Y - 46);
            s_ftag[i].t = 0.0f;
            return;
        }
    }
}

/* ============================ 音频 ============================ */
/* 圣诞 BGM：标题/游戏中/暂停恢复时播放，暂停/结算/退出时淡出停止。
 * 控制中心里调音量时 BGM 保持（能直接试听）；若被控制中心停掉，关闭后会重新拉起。 */
static void bgm_play(void)
{
    (void)sdgoods_audio_bgm_start(AUDIO_BGM_THEME_JINGLE);
}

static void bgm_halt(void)
{
    sdgoods_audio_bgm_stop();
}

/* ============================ 状态切换 ============================ */

static void start_play(void)
{
    memset(s_ent, 0, sizeof(s_ent));
    memset(s_ftag, 0, sizeof(s_ftag));
    s_px = 180.0f;
    s_amount = AMOUNT_START;
    s_disp_d = 64.0f;
    s_speed = SPEED_MIN;
    s_roll_phase = 0.0f;
    s_jump_h = 0.0f;
    s_jump_v = 0.0f;
    s_jump_req = false;
    s_jump_armed = true;
    s_dist = 0.0f;
    s_level = 0;
    s_lvl_dist0 = 0.0f;
    s_time = 0.0f;
    s_spawn_acc = 0.0f;
    s_slow_t = 0.0f;
    s_hint_t = 0.0f;
    s_peak = AMOUNT_START;
    s_last_tap_us = 0;
    s_bgm_delay = -1.0f;
    s_state = ST_PLAY;
    s_tick_prev_us = 0;
    s_frames = 0; s_work_sum_us = 0; s_work_max_us = 0;
    s_gap_sum_us = 0; s_gap_max_us = 0; s_rend_sum_us = 0; s_push_sum_us = 0;
    imu_sample();          /* 先拿一帧新鲜读数，再以当前姿态为零点 */
    imu_capture_zero();
    bgm_play();
    render_full();
    push_frame();
    ESP_LOGI(TAG, "start play");
}

static void game_over(void)
{
    s_state = ST_OVER;
    const int score = (int)s_dist;
    if (score > s_best) {
        s_best = score;
        save_best(score);
    }
    bgm_halt();
    render_full();
    push_frame();
    ESP_LOGI(TAG, "game over score=%d best=%d peak=%.0f", score, s_best, s_peak);
}

/* 进入第 lv 关（0 起）：清场、重置本关计时/刷怪节奏，位置与雪球量延续 */
static void start_level(int lv)
{
    s_level = lv;
    memset(s_ent, 0, sizeof(s_ent));
    memset(s_ftag, 0, sizeof(s_ftag));
    s_time = 0.0f;
    s_spawn_acc = 0.0f;
    s_slow_t = 0.0f;
    s_hint_t = 0.0f;
    s_jump_h = 0.0f;
    s_jump_v = 0.0f;
    s_jump_req = false;
    s_jump_armed = true;
    s_speed = g_levels[lv].speed_min;
    s_state = ST_PLAY;
    s_tick_prev_us = 0;
    bgm_play();
    render_full();
    push_frame();
    ESP_LOGI(TAG, "level start %d target=%.0f dist=%.0f amt=%.0f", lv + 1, (double)g_levels[lv].target,
             (double)s_dist, (double)s_amount);
}

/* 本关目标里程达成：奖励雪球；还有下一关 → ST_CLEAR 等点屏，否则 ST_WIN 全部通关 */
static void level_clear(void)
{
    s_amount += LEVEL_BONUS;
    if (s_amount > AMOUNT_MAX) s_amount = AMOUNT_MAX;
    if (s_amount > s_peak) s_peak = s_amount;
    memset(s_ent, 0, sizeof(s_ent));
    memset(s_ftag, 0, sizeof(s_ftag));
    s_jump_h = 0.0f;
    s_jump_v = 0.0f;
    s_slow_t = 0.0f;
    s_speed = 0.0f;
    s_level++;
    s_lvl_dist0 = s_dist;
    sdgoods_audio_sfx(AUDIO_SFX_SCORE);
    if (s_level >= LVL_COUNT) {
        s_state = ST_WIN;
        const int score = (int)s_dist;
        if (score > s_best) {
            s_best = score;
            save_best(score);
        }
        render_full();
        push_frame();
        ESP_LOGI(TAG, "all clear! score=%d best=%d peak=%.0f", score, s_best, s_peak);
    } else {
        s_state = ST_CLEAR;
        render_full();
        push_frame();
        ESP_LOGI(TAG, "level clear -> next=%d dist=%.0f amt=%.0f", s_level + 1, (double)s_dist, (double)s_amount);
    }
}

static void enter_pause(void)
{
    if (s_state != ST_PLAY) return;
    s_state = ST_PAUSE;
    bgm_halt();
    render_full();
    push_frame();
    ESP_LOGI(TAG, "paused");
}

static void resume_play(void)
{
    if (s_state != ST_PAUSE) return;
    s_state = ST_PLAY;
    s_flat_t = 0.0f;
    s_tick_prev_us = 0;
    bgm_play();
    render_full();
    push_frame();
    ESP_LOGI(TAG, "resumed");
}

/* ============================ 逻辑更新 ============================ */

static void apply_hit(const ent_t *e)
{
    switch (e->kind) {
    case K_ROCK:
    case K_GINGER:
        s_amount -= LOSS_OBSTACLE;
        s_slow_t = SLOW_TIME;
        add_ftag(&sr_tag_minus);
        sdgoods_audio_sfx_lose();
        break;
    case K_PILE:
        s_amount += GAIN_PILE;
        add_ftag(&sr_tag_plus);
        sdgoods_audio_sfx_gain();
        break;
    case K_GREEN:
        s_amount += GAIN_GREEN;
        add_ftag(&sr_tag_plus20);
        sdgoods_audio_sfx_gain();
        break;
    case K_RED:
        s_amount -= LOSS_RED;
        s_slow_t = SLOW_TIME;
        add_ftag(&sr_tag_minus30);
        sdgoods_audio_sfx_lose();
        break;
    case K_BARRIER:
        s_amount -= LOSS_OBSTACLE;
        s_slow_t = SLOW_TIME;
        add_ftag(&sr_tag_minus);
        sdgoods_audio_sfx_lose();
        break;
    case K_BLUE:
    default:
        break;
    }
    if (s_amount > AMOUNT_MAX) s_amount = AMOUNT_MAX;
    if (s_amount > s_peak) s_peak = s_amount;
    ESP_LOGI(TAG, "hit k=%d amt=%d", (int)e->kind, (int)lroundf(s_amount));
    if (s_amount <= 0.0f) {
        s_amount = 0.0f;
        game_over();
    }
}

static void jump_now(void)
{
    if (s_state != ST_PLAY) return;
    if (s_jump_h > 0.5f) return;      /* 空中不能二段跳 */
    s_jump_v = JUMP_V0;
    s_jump_h = 0.5f;
    sdgoods_audio_sfx_flap();   /* 起跳音效（上扫「啾」） */
    ESP_LOGI(TAG, "jump");
}

static void update_play(float dt)
{
    const level_t *L = &g_levels[s_level < LVL_COUNT ? s_level : LVL_COUNT - 1];
    s_time += dt;
    s_speed = L->speed_min + s_time * L->speed_ramp;
    if (s_speed > L->speed_max) s_speed = L->speed_max;

    float eff = s_speed;
    if (s_slow_t > 0.0f) {
        s_slow_t -= dt;
        eff *= SLOW_FACTOR;
    }
    s_dist += eff * dt;
    /* 到达本关目标里程 → 过关 */
    if (s_dist - s_lvl_dist0 >= L->target) {
        level_clear();
        return;
    }
    /* 雪球滚动：近处 1 世界单位 ≈ 16px，按周长换算圈数 */
    s_roll_phase += (16.0f * eff * dt) / (3.14159f * (s_disp_d > 1.0f ? s_disp_d : 64.0f));

    s_px += s_tilt * LATERAL_SPEED * dt;
    s_px = clampf(s_px, BALL_X_MIN, BALL_X_MAX);

    /* 跳跃：触发请求 → 抛体运动 */
    if (s_jump_req) {
        s_jump_req = false;
        jump_now();
    }
    if (s_jump_h > 0.0f || s_jump_v > 0.0f) {
        s_jump_h += s_jump_v * dt;
        s_jump_v -= JUMP_G * dt;
        if (s_jump_h <= 0.0f) {
            s_jump_h = 0.0f;
            s_jump_v = 0.0f;
        }
    }
    const bool airborne = (s_jump_h > JUMP_AIR_H);

    const float player_lane = (s_px - 180.0f) / LANE_DX;
    for (int i = 0; i < MAX_ENT; i++) {
        ent_t *e = &s_ent[i];
        if (!e->active) continue;
        e->z -= (eff + e->vz) * dt;
        if (!e->passed && e->z <= HIT_Z) {
            e->passed = true;
            if (e->kind == K_BARRIER) {
                /* 横跨全路的地面木桩：只能跳过去 */
                if (!airborne) {
                    apply_hit(e);
                    if (s_state != ST_PLAY) return;
                } else {
                    ESP_LOGI(TAG, "jump over barrier");
                }
            } else if (!airborne && fabsf(player_lane - e->lane) < HIT_LANE) {
                apply_hit(e);
                /* 岩石/姜饼人撞到后不立刻消失（继续滚过雪球再淡出）；雪堆、迎面球是收集/触碰物，立即消失 */
                if (e->kind == K_PILE || e->kind == K_BLUE || e->kind == K_GREEN || e->kind == K_RED) {
                    e->active = false;
                    if (s_state != ST_PLAY) return;
                    continue;
                }
                if (s_state != ST_PLAY) return;
            }
        }
        if (e->z < Z_NEAR) e->active = false;
    }

    s_spawn_acc += eff * dt;
    const float gap = (6.5f + s_speed * 0.25f) * L->gap_scale;
    if (s_spawn_acc >= gap) {
        s_spawn_acc = 0.0f;
        spawn_row();
    }

    for (int i = 0; i < MAX_FTAG; i++) {
        if (!s_ftag[i].active) continue;
        s_ftag[i].t += dt;
        if (s_ftag[i].t >= FTAG_TIME) s_ftag[i].active = false;
    }
    if (s_hint_t > 0.0f) s_hint_t -= dt;

    const float tgt = 64.0f + (clampf(s_amount, AMOUNT_START, AMOUNT_MAX) - AMOUNT_START) *
                              (28.0f / (AMOUNT_MAX - AMOUNT_START));
    s_disp_d += (tgt - s_disp_d) * (1.0f - expf(-8.0f * dt));

    if (s_flat_pause_en && s_flat_t > 0.6f) enter_pause();
}

/* ============================ tick ============================ */

static void frame_stats_log(void)
{
    if (s_frames == 0) return;
    ESP_LOGI(TAG, "frame n=%u work avg=%.1fms max=%.1fms gap avg=%.1fms max=%.1fms render avg=%.1fms push avg=%.1fms",
             (unsigned)s_frames,
             (double)s_work_sum_us / 1000.0 / (double)s_frames,
             (double)s_work_max_us / 1000.0,
             (double)s_gap_sum_us / 1000.0 / (double)s_frames,
             (double)s_gap_max_us / 1000.0,
             (double)s_rend_sum_us / 1000.0 / (double)s_frames,
             (double)s_push_sum_us / 1000.0 / (double)s_frames);
    s_frames = 0; s_work_sum_us = 0; s_work_max_us = 0;
    s_gap_sum_us = 0; s_gap_max_us = 0; s_rend_sum_us = 0; s_push_sum_us = 0;
}

static void snowroll_tick(lv_timer_t *t)
{
    (void)t;
    const int64_t now = esp_timer_get_time();
    float dt = 0.0f;
    const bool was_play = (s_state == ST_PLAY && !s_paused_by_shell);
    if (s_tick_prev_us > 0) {
        dt = (float)(now - s_tick_prev_us) / 1e6f;
        if (dt > 0.05f) dt = 0.05f;
        if (was_play) {
            const int64_t gap = now - s_tick_prev_us;
            s_gap_sum_us += gap;
            if (gap > s_gap_max_us) s_gap_max_us = gap;
        }
    }
    s_tick_prev_us = now;

    /* 标题页延迟起播 BGM（等系统初始化完成，声音慢慢起来） */
    if (s_bgm_delay > 0.0f && s_state == ST_TITLE && !s_paused_by_shell) {
        s_bgm_delay -= dt;
        if (s_bgm_delay <= 0.0f) {
            s_bgm_delay = -1.0f;
            bgm_play();
        }
    }

    const char c = s_dbg_cmd;
    if (c) {
        s_dbg_cmd = 0;
        switch (c) {
        case 'g':
            if (s_state == ST_TITLE || s_state == ST_OVER || s_state == ST_WIN) start_play();
            else if (s_state == ST_PAUSE) resume_play();
            break;
        case 'n':
            if (s_state == ST_PLAY) s_dist = s_lvl_dist0 + g_levels[s_level].target;  /* 调试：直接过关 */
            else if (s_state == ST_CLEAR) start_level(s_level);
            break;
        case 'P':
            sdgoods_power_key_short_action();   /* 调试：模拟电源键短按（走生产路径：暂停+电源确认弹窗） */
            break;
        case 'z':
            s_flat_pause_en = !s_flat_pause_en;
            ESP_LOGI(TAG, "flat pause %s", s_flat_pause_en ? "on" : "off");
            break;
        case 'e':
            if (s_state == ST_PLAY) { s_amount = 0.0f; game_over(); }
            break;
        case 'p':
            if (s_state == ST_PLAY) enter_pause();
            else if (s_state == ST_PAUSE) resume_play();
            break;
        case 'a': s_sim_tilt = -1; break;
        case 'd': s_sim_tilt = 1; break;
        case 'q': s_sim_tilt = 0; s_sim_pitch = 0; break;
        case 'w': s_sim_pitch = 1; break;      /* 模拟上仰（触发跳跃） */
        case 'x': s_sim_pitch = -1; break;     /* 模拟下俯 */
        case 'j': s_jump_req = true; break;    /* 直接请求跳跃 */
        case 'b':
            if (s_state == ST_PLAY) ent_add(K_BARRIER, 0.0f, 0.0f);
            break;
        case 'f': frame_stats_log(); break;
        case 't':
            ESP_LOGI(TAG, "tilt %.3f g=(%.3f,%.3f,%.3f) zero=(%.3f,%.3f,%.3f)",
                     (double)s_tilt, (double)s_last_gx, (double)s_last_gy, (double)s_last_gz,
                     (double)s_g0x, (double)s_g0y, (double)s_g0z);
            break;
        case 'r':
            imu_capture_zero();
            ESP_LOGI(TAG, "recalib zero");
            break;
        case 'o': {
            static int oi = 0;
            static const uint8_t kk[3] = { K_BLUE, K_GREEN, K_RED };
            if (s_state == ST_PLAY) {
                ent_add(kk[oi++ % 3], 0.0f, 8.0f);
                s_hint_t = HINT_TIME;
            }
            break;
        }
        default: break;
        }
    }

    if (s_state == ST_PLAY && !s_paused_by_shell) {
        imu_update(dt);
        update_play(dt);
        if (s_state == ST_PLAY) {
            const int64_t t0 = esp_timer_get_time();
            render_play();
            const int64_t t1 = esp_timer_get_time();
            push_frame();
            const int64_t t2 = esp_timer_get_time();
            s_rend_sum_us += t1 - t0;
            s_push_sum_us += t2 - t1;
        }
    }

    if (s_state == ST_PLAY) {
        const int64_t work = esp_timer_get_time() - now;
        s_work_sum_us += work;
        if (work > s_work_max_us) s_work_max_us = work;
        s_frames++;
        if (s_frames == 300) frame_stats_log();
    }
}

/* 电源确认前暂停：仅当正在游戏（ST_PLAY）时进入暂停页（停 BGM、画面停住）。
 * 取消关机弹窗后停在「已暂停」，避免游戏在弹窗后面继续跑。 */
void ui_snowroll_pause_for_power(void)
{
    if (s_state == ST_PLAY) {
        enter_pause();
    }
}

/* ============================ 触摸 / 外壳 ============================ */

static void on_screen_tap(void *ud)
{
    (void)ud;
    switch (s_state) {
    case ST_TITLE:
    case ST_OVER:
    case ST_WIN:
        start_play();
        break;
    case ST_PLAY: {
        /* 之前单击就暂停，玩的时候一碰就停（用户反馈「为什么点一下就暂停」）。
         * 改成游戏中的单击不响应，只有 400ms 内点两下（双击）才暂停；
         * 平放机身自动暂停与控制中心仍照常可用。 */
        const int64_t now = esp_timer_get_time();
        if (s_last_tap_us > 0 && now - s_last_tap_us < 400000) {
            s_last_tap_us = 0;
            enter_pause();
        } else {
            s_last_tap_us = now;
        }
        break;
    }
    case ST_PAUSE:
        resume_play();
        break;
    case ST_CLEAR:
        start_level(s_level);
        break;
    }
}

static void on_shell_pause(void)  { s_paused_by_shell = true; }
static void on_shell_resume(void)
{
    s_paused_by_shell = false;
    s_tick_prev_us = 0;
    if (s_state == ST_PLAY || s_state == ST_TITLE || s_state == ST_CLEAR) bgm_play();   /* 控制中心可能停过 BGM，回来后恢复 */
}

static void on_shell_exit(void)
{
    if (s_timer) { lv_timer_del(s_timer); s_timer = NULL; }
    if (s_scr) {
        lv_obj_t *scr = s_scr;
        s_scr = NULL;
        s_canvas = NULL;
        s_draw = NULL;
        lv_obj_del(scr);
    }
    if (s_fb) { heap_caps_free(s_fb); s_fb = NULL; }
    if (s_bg_ram) { heap_caps_free(s_bg_ram); s_bg_ram = NULL; }
    bgm_halt();
    s_state = ST_TITLE;
    ESP_LOGI(TAG, "app closed");
}

/* ============================ 入口 ============================ */

void ui_snowroll_start(void)
{
    if (s_scr) {
        lv_scr_load(s_scr);
        return;
    }

    s_best = 0;
    load_best();
    s_paused_by_shell = false;
    s_state = ST_TITLE;

    s_fb = heap_caps_aligned_alloc(64, (size_t)W * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        ESP_LOGE(TAG, "canvas fb alloc failed");
        return;
    }
    s_bg_ram = heap_caps_malloc((size_t)W * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_bg_ram) memcpy(s_bg_ram, sr_bg.px, (size_t)W * H * 2);
    else ESP_LOGW(TAG, "bg ram copy alloc failed");

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 挂在屏上的 canvas（内容 = s_fb）：控制中心开/关时 LVGL 重绘屏幕能看到当前帧 */
    s_canvas = lv_canvas_create(s_scr);
    lv_canvas_set_buffer(s_canvas, s_fb, W, H, LV_IMG_CF_TRUE_COLOR);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);

    /* 不挂屏的 canvas，同一块 s_fb：用来往帧缓冲里画文字（invalidate 无效，不会触发 LVGL 重绘） */
    s_draw = lv_canvas_create(NULL);
    lv_canvas_set_buffer(s_draw, s_fb, W, H, LV_IMG_CF_TRUE_COLOR);

    memset(s_ent, 0, sizeof(s_ent));
    memset(s_ftag, 0, sizeof(s_ftag));
    s_px = 180.0f;
    s_amount = AMOUNT_START;
    s_disp_d = 64.0f;
    s_hint_t = 0.0f;
    s_jump_h = 0.0f;
    s_jump_v = 0.0f;
    s_jump_req = false;
    s_jump_armed = true;

    render_full();
    s_bgm_delay = 0.3f;   /* 标题页稍等 0.3s 再起播圣诞 BGM；音频引擎本身有 384ms 静音稳定 +
                           * 160ms 功放建立 + 1.6s 淡入（同极速漂移的静音阶梯） */

    sdgoods_app_shell_set_exit_cb(on_shell_exit);
    sdgoods_app_shell_set_pause_cb(on_shell_pause);
    sdgoods_app_shell_set_resume_cb(on_shell_resume);
    sdgoods_app_shell_bind(s_scr);

    /* 点按：绑在屏幕对象上（全屏透明按钮会触发 LVGL 重绘，改为绑 screen 本身） */
    sdgoods_tap_bind(s_scr, &s_tap_ctx, on_screen_tap, NULL);

    lv_scr_load(s_scr);
    lv_refr_now(NULL);   /* 让 LVGL 把首屏（s_fb）推上屏 */

    s_timer = lv_timer_create(snowroll_tick, TICK_MS, NULL);
    ESP_LOGI(TAG, "ui_snowroll_start: best=%d fb=%p", s_best, (void *)s_fb);
}

void ui_snowroll_poll(void)
{
    /* 电源键由平台统一处理 */
}

/* 串口调试命令（只置标志，真正的操作在 LVGL 线程 tick 里执行）
 *   g=开局/继续  e=强制结束  p=暂停/继续  z=开关平放自动暂停
 *   a=模拟左倾  d=模拟右倾  q=回中  w=模拟上仰  x=模拟下俯  j=直接跳跃
 *   b=生成地面木桩（测试）  f=打印帧统计  o=生成一颗迎面雪球（测试）
 *   1=合成点屏（走真实触摸链路） 2=顶部下划出控制中心 3=底部上划回主页 */
void sdgoods_console_ext_cmd(char c)
{
    switch (c) {
    case 'g': case 'e': case 'p': case 'a': case 'd': case 'q': case 'f': case 'z': case 'o': case 't': case 'r':
    case 'w': case 'x': case 'j': case 'b': case 'n': case 'P':
        s_dbg_cmd = c;
        break;
    case '1':
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT / 2, 0, 0, 1);
        break;
    case '2':
        sdgoods_tap_synth(LCD_WIDTH / 2, 40, 0, 25, 3);
        break;
    case '3':
        sdgoods_tap_synth(LCD_WIDTH / 2, LCD_HEIGHT - 40, 0, -25, 3);
        break;
    case 'k':   /* 合成点按控制中心一级页 Settings 按钮 (84,169)：测试用 */
        sdgoods_tap_synth(84, 169, 0, 0, 1);
        break;
    case 'm':   /* 合成点按控制中心一级页 Power 按钮 (276,169)：测试用 */
        sdgoods_tap_synth(276, 169, 0, 0, 1);
        break;
    default:
        break;
    }
}
