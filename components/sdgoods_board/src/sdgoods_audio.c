/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于平台层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#include "sdgoods_audio.h"

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define RATE_HZ      16000u
#define SAMPLES      (RATE_HZ * AUDIO_RECPLAY_SEC)
#define MIC_SHIFT    14
#define PLAY_VOL     70
#define WARMUP_MS    200
#define PREFILL_MS   80
#define PA_SETTLE_MS 50
#define TAIL_MS      60
#define HPF_A_Q15    31800
#define NORM_RMS     3500
#define LEVEL_SKIP_MS 300
#define FADE_MS      60
#define GAIN_Q10_MAX (2 << 10)

static int16_t *s_pcm;
static size_t s_pcm_n;
static i2s_chan_handle_t s_rx;
static i2s_chan_handle_t s_tx;
static bool s_rx_on;
static bool s_tx_on;
static volatile bool s_abort;
static bool s_ready;
static int32_t s_mic_raw[512];
static int16_t s_spk_stereo[512];
static int16_t s_silence[128];

/* ---------------------------------------------------------------------------
 * BGM（背景音乐）循环 + 拍翅音效（SFX）
 * ------------------------------------------------------------------------- */
#define BGM_RATE      16000u
#define BGM_BEAT_MS   200u
#define BGM_NOTES     16
#define BGM_FLAP_MS   120u
#define BGM_FADE_STEPS 4u   /* 淡出块数：每块 240 帧 @16kHz = 15ms，共约 60ms */

static int16_t     *s_bgm;          /* 预生成的 BGM 立体声 PCM（循环播放） */
static size_t       s_bgm_frames;   /* 帧数（每帧 = 2 个 int16） */
static TaskHandle_t s_bgm_task;
static bool                s_bgm_run;
static audio_bgm_theme_t   s_bgm_theme = AUDIO_BGM_THEME_DEFAULT;
static volatile bool       s_bgm_fade_req;  /* 请求渐出（由 sdgoods_audio_bgm_stop 设置） */
static volatile bool s_bgm_stopped;   /* BGM 任务已完全退出（PA/SPK 已关、I2S 空闲） */
/* 音效请求槽：UI 线程写 (kind+1)，混音任务用 atomic_exchange 取走。
 * 🔴 不再把相位/包络放到跨线程的全局变量里 —— 之前 UI 线程直接写 s_sfx_ph=0，
 *    正好在波形上任意一点把相位清零，喇叭上就是一声"咔"。 */
static atomic_int   s_sfx_req = 0;
static bool         s_spk_inited;   /* 扬声器硬件（PA GPIO + I2S 通道）是否已初始化 */
static volatile int s_vol_pct = 10; /* 全局音量（0~100，默认 10%）；volatile：UI 线程改、BGM 任务读，防止编译器提升出循环 */
static bool        s_pa_keep;          /* 非静音主题：有 BGM 要一直放，功放常开 */
static int         s_pa_idle = 1 << 20;/* 无声块计数（每块 16ms），用于空闲关功放 */

/* 三套 8-bit 风格旋律；lead = 主旋律，bass = 低音伴奏 */
static const float g_flappy_lead_f[BGM_NOTES] = {
    329.63f, 392.00f, 523.25f, 392.00f,
    329.63f, 440.00f, 523.25f, 440.00f,
    293.66f, 392.00f, 493.88f, 392.00f,
    523.25f, 392.00f, 329.63f, 523.25f
};
static const float g_flappy_bass_f[BGM_NOTES] = {
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f
};

/* 飞机：E 小调激昂上行 */
static const float g_plane_lead_f[BGM_NOTES] = {
    329.63f, 329.63f, 392.00f, 440.00f,
    493.88f, 493.88f, 440.00f, 392.00f,
    659.25f, 587.33f, 493.88f, 440.00f,
    392.00f, 440.00f, 493.88f, 659.25f
};
static const float g_plane_bass_f[BGM_NOTES] = {
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f
};

/* 俄罗斯方块：Korobeiniki 经典片段简化 */
static const float g_tetris_lead_f[BGM_NOTES] = {
    329.63f, 246.94f, 261.63f, 293.66f,
    261.63f, 246.94f, 220.00f, 220.00f,
    261.63f, 329.63f, 293.66f, 261.63f,
    246.94f, 261.63f, 293.66f, 329.63f
};
static const float g_tetris_bass_f[BGM_NOTES] = {
    82.41f, 82.41f, 82.41f, 82.41f,
    82.41f, 82.41f, 82.41f, 82.41f,
    65.41f, 65.41f, 65.41f, 65.41f,
    65.41f, 65.41f, 65.41f, 65.41f
};

/* 圣诞 Jingle Bells（C 大调副歌两段循环）；eighths = 八分音符个数（1=八分, 2=四分, 4=二分） */
#define BGM_EIGHTH_MS 250u  /* 八分音符 250ms（四分 500ms ≈ 120 BPM） */
typedef struct { float lead; float bass; uint16_t eighths; } jingle_note_t;
#define JN(l, b, u) { (float)(l), (float)(b), (uint16_t)(u) }
static const jingle_note_t g_jingle[] = {
    /* Jingle bells, jingle bells, jingle all the way (C) */
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 2),
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 2),
    JN(329.63f, 130.81f, 1), JN(392.00f, 130.81f, 1), JN(261.63f, 130.81f, 1),
    JN(293.66f, 130.81f, 1), JN(329.63f, 130.81f, 4),
    /* Oh what fun it is to ride (F → C) */
    JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 2),
    JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 2),
    JN(349.23f, 87.31f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1),
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 4),
    /* in a one-horse open sleigh (G) */
    JN(329.63f, 98.00f, 1), JN(293.66f, 98.00f, 1), JN(293.66f, 98.00f, 1),
    JN(329.63f, 98.00f, 1), JN(293.66f, 98.00f, 2), JN(392.00f, 98.00f, 2),
    /* Jingle bells, jingle bells, jingle all the way (C) */
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 2),
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 2),
    JN(329.63f, 130.81f, 1), JN(392.00f, 130.81f, 1), JN(261.63f, 130.81f, 1),
    JN(293.66f, 130.81f, 1), JN(329.63f, 130.81f, 4),
    /* Oh what fun it is to ride (F → C) */
    JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 2),
    JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 1), JN(349.23f, 87.31f, 2),
    JN(349.23f, 87.31f, 1), JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 1),
    JN(329.63f, 130.81f, 1), JN(329.63f, 130.81f, 4),
    /* G G F D C */
    JN(392.00f, 98.00f, 1), JN(392.00f, 98.00f, 1), JN(349.23f, 87.31f, 1),
    JN(293.66f, 98.00f, 1), JN(261.63f, 130.81f, 4),
};

/* 功放开关：带状态记忆，重复调用不重复写 GPIO。
 * 为什么要记状态：混音任务每 16ms 都会判断"要不要开/关"，没有状态记忆会
 * 每秒写 60 次 GPIO；更重要的是首帧必须无条件写一次（初值未知）。 */
static int s_pa_state = -1;   /* -1 未知 / 0 关 / 1 开 */

static void pa_set(bool on)
{
    const int v = on ? 1 : 0;
    if (s_pa_state == v) {
        return;
    }
    s_pa_state = v;
    const int want = on ? BOARD_AUDIO_PA_EN_ACTIVE_LEVEL : (1 - BOARD_AUDIO_PA_EN_ACTIVE_LEVEL);
    gpio_set_level(BOARD_AUDIO_PA_EN_GPIO, want);
    ESP_LOGD("audio", "PA %s", on ? "ON" : "OFF");
}

/* 功放使能策略：仅当「BGM 正在播放」且「音量 > 0」时才开功放；
 * 否则关功放。这样「声音关了（vol=0）但 BGM 仍在跑」时不会把
 * DAC/I2S 的静音底噪放大出来（用户反馈：静音后仍有杂音）。 */
static void pa_apply(void)
{
    if (s_vol_pct <= 0) {
        pa_set(false);
        return;
    }
    /* 静音载波（只有音效、没有 BGM）时**不在这里强行开功放**：
     * 没有声音却一直给 PA 供电，喇叭上就是持续的沙沙底噪（用户反馈的"杂音"）。
     * 改由混音任务在真正有声前后 12ms 才开、静默 350ms 后关。 */
    if (s_bgm_run && !s_pa_keep) {
        return;
    }
    pa_set(s_bgm_run);
}


/* ---------------------------------------------------------------------------
 * 短音效合成引擎（整数相位 + 查表正弦 + 多 voice + 起止斜坡）
 *
 * 之前的三处毛病，正好对应三类"杂音"：
 *   1) 每采样调 sinf()：16kHz × 3 路时混音任务抖动，DMA 跟不上 → 断续/爆音；
 *   2) 包络从 1.0 起振：0.25ms 就冲到满幅，听感是一声"啪"（起振瞬态）；
 *   3) 触发时把相位清 0：上一声没播完就从任意幅值跳到 0 → "咔"。
 * 现在：
 *   · 相位用 32 位整数累加 + 1024 点正弦表线性插值，不用 sinf；
 *   · 每个音 5ms 起振、8ms 收尾，首尾都从 0 抬起来、落回 0；
 *   · 相位/包络只在混音任务里推进，UI 线程只往请求槽里丢一个 int；
 *   · 没有音要放时功放断电（静默 350ms 后），喇叭不带载波也就没有底噪。
 * ------------------------------------------------------------------------- */
#define SFX_VOICES         3
#define SIN_BITS           10
#define SIN_LEN            (1 << SIN_BITS)
#define SFX_ATTACK_MS      5
#define SFX_RELEASE_MS     8
#define SFX_WARMUP_MS      12     /* 开功放后先喂这么久静音，等 PA 稳定再出声 */
#define SFX_PA_IDLE_BLOCKS 22     /* 22 × 16ms ≈ 350ms 无声后关功放 */

typedef struct {
    uint32_t ph;      /* 32 位相位累加器（高 10 位查表） */
    int32_t  step;    /* 当前每采样相位增量 */
    int32_t  dstep;   /* 每采样增量变化（线性扫频） */
    int      age;     /* 已播采样数；负数 = 预热延迟中 */
    int      total;
    int      attack;
    int      release;
    int      amp;     /* 峰值幅度（int16 量纲，<= 12000 留混音余量） */
    uint8_t  active;
} sfx_voice_t;

static sfx_voice_t s_voice[SFX_VOICES];
static int16_t     s_sin_tab[SIN_LEN + 1];
static bool        s_sin_ready;

static void sin_tab_init(void)
{
    if (s_sin_ready) {
        return;
    }
    for (int i = 0; i <= SIN_LEN; i++) {
        s_sin_tab[i] = (int16_t)lrintf(32767.0f * sinf(6.283185307f * (float)i / (float)SIN_LEN));
    }
    s_sin_ready = true;
}

static inline int32_t hz_to_step(float hz)
{
    return (int32_t)(hz * (4294967296.0f / (float)BGM_RATE));
}

/* 1024 点表 + 8 位小数线性插值：频率误差 < 0.05%，量化噪声比直接取点低约 30dB */
static inline int32_t sin_lookup(uint32_t ph)
{
    const uint32_t idx  = ph >> (32 - SIN_BITS);
    const uint32_t frac = (ph >> (32 - SIN_BITS - 8)) & 0xFFu;
    const int32_t  a    = s_sin_tab[idx];
    const int32_t  b    = s_sin_tab[idx + 1];
    return a + (((b - a) * (int32_t)frac) >> 8);
}

static int32_t voice_next(sfx_voice_t *v)
{
    if (!v->active) {
        return 0;
    }
    if (v->age < 0) {              /* 预热：只走时间，不推进相位、不出声 */
        v->age++;
        return 0;
    }
    if (v->age >= v->total) {
        v->active = 0;
        return 0;
    }

    int32_t env;
    if (v->age < v->attack) {                        /* 起振斜坡 */
        env = (int32_t)((int64_t)v->amp * v->age / v->attack);
    } else if (v->age >= v->total - v->release) {    /* 收尾斜坡 */
        env = (int32_t)((int64_t)v->amp * (v->total - v->age) / (v->release + 1));
    } else {
        env = v->amp;
    }

    const int32_t wave = sin_lookup(v->ph);
    v->ph   += (uint32_t)v->step;
    v->step += v->dstep;
    v->age++;
    return (wave * env) >> 15;
}

static sfx_voice_t *voice_alloc(void)
{
    sfx_voice_t *oldest = &s_voice[0];
    for (int i = 0; i < SFX_VOICES; i++) {
        if (!s_voice[i].active) {
            return &s_voice[i];
        }
        if (s_voice[i].age > oldest->age) {
            oldest = &s_voice[i];
        }
    }
    return oldest;   /* 全忙：抢最接近播完的那路（它已接近收尾，跳变最小） */
}

static void voice_start_raw(sfx_voice_t *v, int f0, int f1, int amp, int ms, int delay_ms)
{
    const int total = (int)((BGM_RATE * (unsigned)ms) / 1000u);
    v->total   = total > 16 ? total : 16;
    v->attack  = (int)((BGM_RATE * SFX_ATTACK_MS) / 1000u);
    v->release = (int)((BGM_RATE * SFX_RELEASE_MS) / 1000u);
    if (v->attack + v->release > v->total) {
        v->attack  = v->total / 4;
        v->release = v->total / 4;
    }
    v->amp   = amp;
    v->step  = hz_to_step((float)f0);
    v->dstep = (hz_to_step((float)f1) - v->step) / v->total;
    v->age   = -(int)((BGM_RATE * (unsigned)delay_ms) / 1000u);
    /* 相位**不清零**：接着上一次的相位往下走，波形不会出现台阶 */
    v->active = 1;
}

static void voice_start(int kind)
{
    switch (kind) {
    case AUDIO_SFX_HIT:
        /* 撞击：低频下坠 + 稍长尾巴，像"咚"而不是"哔" */
        voice_start_raw(voice_alloc(), 420, 110, 10000, 220, 0);
        break;
    case AUDIO_SFX_SCORE:
        /* 得分：两声分离的"叮—咚"，各自独立起振，不做频率硬切 */
        voice_start_raw(voice_alloc(), 1046, 1046, 7200, 90, 0);
        voice_start_raw(voice_alloc(), 1568, 1568, 7200, 90, 85);
        break;
    case AUDIO_SFX_GAIN:
        /* 加分：两声分离的「叮—铃」（C6 → G6），各自独立起振，不与 BGM 抢相位 */
        voice_start_raw(voice_alloc(), 1046, 1046, 11000, 90, 0);
        voice_start_raw(voice_alloc(), 1568, 1568, 11000, 90, 100);  /* 第二声延迟 100ms，与第一声不重叠，满音量也不削波 */
        break;
    case AUDIO_SFX_LOSE:
        /* 扣分：低音下坠「咚」（420 → 150Hz），闷但不刺耳 */
        /* 撞到：低音下坠「咚」；小喇叭对 150~420Hz 低频几乎发不出声（用户反馈撞到声音太小），
         * 音高上移到 650→200Hz 并把幅度拉到 24000，明显更响更实；其他音效保持不变。 */
        voice_start_raw(voice_alloc(), 650, 200, 24000, 250, 0);
        break;
    case AUDIO_SFX_JUMP:
    default:
        /* 跳跃：480→980Hz 上扫（"啾"） */
        voice_start_raw(voice_alloc(), 480, 980, 11500, 130, 0);
        break;
    }
}

static inline int16_t sat16(int32_t s)
{
    if (s > 32767) {
        return 32767;
    }
    if (s < -32768) {
        return -32768;
    }
    return (int16_t)s;
}

static void rf_quiet_for_mic(bool quiet)
{
    /* dinorun 已裁掉 WiFi/蓝牙：没有射频需要静默，这里保持空实现。
     * 保留函数是为了让录音/回放路径的调用点不用改。 */
    (void)quiet;
}

static int32_t isqrt64(int64_t x)
{
    if (x <= 0) {
        return 0;
    }
    int64_t y = x;
    for (int k = 0; k < 10; k++) {
        y = (y + x / y) / 2;
        if (y <= 0) {
            return 0;
        }
    }
    return (int32_t)y;
}

static esp_err_t mic_ensure(void)
{
    if (s_rx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    chan.dma_desc_num = 8;
    chan.dma_frame_num = 256;
    esp_err_t err = i2s_new_channel(&chan, NULL, &s_rx);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE_HZ),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = BOARD_MIC_I2S_GPIO_BCLK,
            .ws = BOARD_MIC_I2S_GPIO_WS,
            .dout = GPIO_NUM_NC,
            .din = BOARD_MIC_I2S_GPIO_DIN,
            .invert_flags = { false, false, false },
        },
    };
    std.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    err = i2s_channel_init_std_mode(s_rx, &std);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }
    return ESP_OK;
}

static esp_err_t spk_ensure(void)
{
    if (s_tx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    chan.dma_desc_num = 6;
    chan.dma_frame_num = 240;
    esp_err_t err = i2s_new_channel(&chan, &s_tx, NULL);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE_HZ),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_SPK_I2S_GPIO_MCLK,
            .bclk = BOARD_SPK_I2S_GPIO_BCLK,
            .ws = BOARD_SPK_I2S_GPIO_WS,
            .dout = BOARD_SPK_I2S_GPIO_DOUT,
            .din = GPIO_NUM_NC,
            .invert_flags = { false, false, false },
        },
    };
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
    err = i2s_channel_init_std_mode(s_tx, &std);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return err;
    }
    return ESP_OK;
}

static void mic_set(bool on)
{
    if (!s_rx || s_rx_on == on) {
        return;
    }
    if (on) {
        (void)i2s_channel_enable(s_rx);
    } else {
        (void)i2s_channel_disable(s_rx);
    }
    s_rx_on = on;
}

static void spk_set(bool on)
{
    if (!s_tx || s_tx_on == on) {
        return;
    }
    if (on) {
        (void)i2s_channel_enable(s_tx);
    } else {
        (void)i2s_channel_disable(s_tx);
    }
    s_tx_on = on;
}

static void write_silence_ms(uint32_t ms)
{
    if (!s_tx_on || ms == 0) {
        return;
    }
    memset(s_silence, 0, sizeof(s_silence));
    const size_t frames = (RATE_HZ * ms) / 1000u;
    size_t left = frames;
    while (left > 0 && !s_abort) {
        size_t n = left > 64 ? 64 : left;
        size_t bw = 0;
        (void)i2s_channel_write(s_tx, s_silence, n * 2 * sizeof(int16_t), &bw, 500 /* ms，不是 tick */);
        left -= n;
    }
}

static void pcm_remove_dc(void)
{
    if (s_pcm_n == 0) {
        return;
    }
    int64_t sum = 0;
    for (size_t i = 0; i < s_pcm_n; i++) {
        sum += s_pcm[i];
    }
    const int16_t dc = (int16_t)(sum / (int64_t)s_pcm_n);
    if (dc == 0) {
        return;
    }
    for (size_t i = 0; i < s_pcm_n; i++) {
        s_pcm[i] = sat16((int32_t)s_pcm[i] - dc);
    }
}

static void pcm_hpf(void)
{
    if (s_pcm_n == 0) {
        return;
    }
    int32_t x1 = s_pcm[0];
    int32_t y1 = 0;
    s_pcm[0] = 0;
    for (size_t i = 1; i < s_pcm_n; i++) {
        const int32_t x0 = s_pcm[i];
        const int32_t y0 = (HPF_A_Q15 * (y1 + x0 - x1)) >> 15;
        s_pcm[i] = sat16(y0);
        x1 = x0;
        y1 = y0;
    }
}

static void pcm_normalize_body(void)
{
    size_t skip = (RATE_HZ * LEVEL_SKIP_MS) / 1000u;
    if (skip + 1000u > s_pcm_n) {
        skip = s_pcm_n / 5u;
    }
    int64_t sum_sq = 0;
    int32_t peak = 0;
    size_t n = 0;
    for (size_t i = skip; i < s_pcm_n; i++) {
        const int32_t s = s_pcm[i];
        const int32_t a = s < 0 ? -s : s;
        if (a > peak) {
            peak = a;
        }
        sum_sq += (int64_t)s * (int64_t)s;
        n++;
    }
    if (n == 0 || peak < 40) {
        return;
    }
    const int32_t rms = isqrt64(sum_sq / (int64_t)n);
    int32_t gain_q10 = (rms > 0) ? ((NORM_RMS << 10) / rms) : 1024;
    if (gain_q10 > GAIN_Q10_MAX) {
        gain_q10 = GAIN_Q10_MAX;
    }
    if (gain_q10 < 512) {
        gain_q10 = 512;
    }
    if (peak > 0) {
        const int32_t max_g = (20000 << 10) / peak;
        if (gain_q10 > max_g) {
            gain_q10 = max_g;
        }
    }
    for (size_t i = 0; i < s_pcm_n; i++) {
        s_pcm[i] = sat16(((int32_t)s_pcm[i] * gain_q10) >> 10);
    }
}

static void pcm_fade_in(void)
{
    const size_t fade = (RATE_HZ * FADE_MS) / 1000u;
    if (fade == 0 || fade > s_pcm_n) {
        return;
    }
    for (size_t i = 0; i < fade; i++) {
        s_pcm[i] = (int16_t)(((int32_t)s_pcm[i] * (int32_t)i) / (int32_t)fade);
    }
}

static void pcm_fade_out(void)
{
    const size_t fade = (RATE_HZ * FADE_MS) / 1000u;
    if (fade == 0 || fade > s_pcm_n) {
        return;
    }
    for (size_t i = 0; i < fade; i++) {
        const size_t idx = s_pcm_n - fade + i;
        s_pcm[idx] = (int16_t)(((int32_t)s_pcm[idx] * (int32_t)(fade - 1 - i)) / (int32_t)fade);
    }
}

/* 扬声器硬件初始化：PA 功放 GPIO + I2S 发送通道（幂等，可被录音/BGM 共用） */
static void spk_hw_init(void)
{
    if (s_spk_inited) {
        return;
    }
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_AUDIO_PA_EN_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    pa_set(false);
    spk_ensure();
    s_spk_inited = true;
}

/* 预生成一段循环 BGM 到 PSRAM（方波主旋律 + 低音，带轻 ADSR 包络消除爆音） */
static esp_err_t gen_bgm(audio_bgm_theme_t theme)
{
    if (s_bgm && s_bgm_theme == theme) {
        return ESP_OK;
    }
    if (s_bgm) {
        heap_caps_free(s_bgm);
        s_bgm = NULL;
        s_bgm_frames = 0;
    }
    s_bgm_theme = theme;

    s_pa_keep = true;      /* 有 BGM：功放常开 */

    if (theme == AUDIO_BGM_THEME_JINGLE) {
        sin_tab_init();
        const size_t nnote = sizeof(g_jingle) / sizeof(g_jingle[0]);
        size_t units = 0;
        for (size_t i = 0; i < nnote; i++) {
            units += g_jingle[i].eighths;
        }
        const size_t unit = (BGM_RATE * BGM_EIGHTH_MS) / 1000u;
        const size_t frames = units * unit;
        s_bgm = heap_caps_malloc(frames * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bgm) {
            return ESP_ERR_NO_MEM;
        }
        s_bgm_frames = frames;
        /* 柔和「八音盒 / 雪橇铃」音色：正弦基频 + 少量 2/3 次泛音 + 轻衰减包络。
         * 全部用 1024 点正弦表 + 线性插值（整数相位），不再逐采样 sinf：
         * 生成快（开局不卡）、也彻底杜绝高频混叠（之前方波听感就是一堆杂音）。 */
        const uint32_t at  = (BGM_RATE * 6u) / 1000u;    /* 起音 6ms */
        const uint32_t rel = (BGM_RATE * 28u) / 1000u;   /* 释音 28ms */
        uint32_t lead_ph = 0, bass_ph = 0;
        size_t p = 0;
        for (size_t i = 0; i < nnote; i++) {
            const uint32_t beat = (uint32_t)g_jingle[i].eighths * (uint32_t)unit;
            const uint32_t wl = (uint32_t)hz_to_step(g_jingle[i].lead);
            const uint32_t wb = (uint32_t)hz_to_step(g_jingle[i].bass);
            for (uint32_t s = 0; s < beat; s++) {
                lead_ph += wl;
                bass_ph += wb;
                const int32_t l1 = sin_lookup(lead_ph);
                const int32_t l2 = sin_lookup(lead_ph * 2u);
                const int32_t l3 = sin_lookup(lead_ph * 3u);
                const int32_t lead = l1 + ((l2 * 72) >> 8) + ((l3 * 26) >> 8);  /* +0.28·sin2 +0.10·sin3 */
                const int32_t bass = sin_lookup(bass_ph);
                /* env / decay 都用 Q15 整数（0..32768） */
                int32_t env = 32768;
                if (s < at) {
                    env = (int32_t)(((int64_t)32768 * s) / at);
                } else if (s > beat - rel) {
                    env = (int32_t)(((int64_t)32768 * (beat - s)) / rel);
                }
                const int32_t decay = 32768 - (int32_t)(((int64_t)14746 * s) / beat);  /* 1 → 0.55 */
                /* 幅度抬高约 2.4×：之前峰值只有 5921（-15dBFS），再乘全局音量
                 * （默认 35%）后几乎听不见（用户反馈「bgm 有点小声」）。
                 * 现在峰值 ≈ 16100，留足余量与音效混音不削波。 */
                int32_t v = (int32_t)(((int64_t)lead * 7600) >> 15)
                          + (int32_t)(((int64_t)bass * 5600) >> 15);
                v = (int32_t)(((int64_t)v * env) >> 15);
                v = (int32_t)(((int64_t)v * decay) >> 15);
                if (v > 32767) {
                    v = 32767;
                } else if (v < -32768) {
                    v = -32768;
                }
                const int16_t sv = (int16_t)v;
                s_bgm[p * 2]     = sv;
                s_bgm[p * 2 + 1] = sv;
                p++;
            }
        }
        return ESP_OK;
    }

    const float *lead_f = g_flappy_lead_f;
    const float *bass_f = g_flappy_bass_f;
    switch (theme) {
    case AUDIO_BGM_THEME_PLANE:
        lead_f = g_plane_lead_f;
        bass_f = g_plane_bass_f;
        break;
    case AUDIO_BGM_THEME_TETRIS:
        lead_f = g_tetris_lead_f;
        bass_f = g_tetris_bass_f;
        break;
    case AUDIO_BGM_THEME_FLAPPY:
    default:
        lead_f = g_flappy_lead_f;
        bass_f = g_flappy_bass_f;
        break;
    }

    const size_t frames = BGM_NOTES * ((BGM_RATE * BGM_BEAT_MS) / 1000u);
    s_bgm = heap_caps_malloc(frames * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_bgm) {
        return ESP_ERR_NO_MEM;
    }
    s_bgm_frames = frames;

    const float at  = (BGM_RATE * 12u) / 1000.0f;   /* 起音 12ms */
    const float rel = (BGM_RATE * 30u) / 1000.0f;   /* 释音 30ms */
    float lead_ph = 0.0f;
    float bass_ph = 0.0f;
    const size_t beat = (BGM_RATE * BGM_BEAT_MS) / 1000u;

    for (int n = 0; n < BGM_NOTES; n++) {
        for (size_t s = 0; s < beat; s++) {
            lead_ph += 2.0f * 3.14159265f * lead_f[n] / (float)BGM_RATE;
            if (lead_ph > 3.14159265f * 2.0f) {
                lead_ph -= 3.14159265f * 2.0f;
            }
            bass_ph += 2.0f * 3.14159265f * bass_f[n] / (float)BGM_RATE;
            if (bass_ph > 3.14159265f * 2.0f) {
                bass_ph -= 3.14159265f * 2.0f;
            }
            float env = 1.0f;
            if (s < at) {
                env = (float)s / at;
            } else if (s > beat - rel) {
                env = (float)(beat - s) / rel;
            }
            const float lead = (sinf(lead_ph) >= 0.0f) ? 1.0f : -1.0f;
            const float bass = (sinf(bass_ph) >= 0.0f) ? 1.0f : -1.0f;
            int32_t v = (int32_t)(lead * 5000.0f * env + bass * 3000.0f * env);
            if (v > 32767) {
                v = 32767;
            }
            if (v < -32768) {
                v = -32768;
            }
            const int16_t sv = (int16_t)v;
            s_bgm[n * beat * 2 + s * 2]     = sv;
            s_bgm[n * beat * 2 + s * 2 + 1] = sv;
        }
    }
    return ESP_OK;
}

/* 生成一块混音输出（frames 帧立体声）：BGM 循环采样 + 三路音效 voice，按全局音量缩放 */
static void bgm_mix_block(int16_t *out, size_t frames, size_t *pp, int gain)
{
    size_t p = *pp;
    for (size_t i = 0; i < frames; i++) {
        int32_t l = 0;
        int32_t r = 0;
        if (s_bgm_frames > 0) {
            if (p >= s_bgm_frames) {
                p = 0;
            }
            l = s_bgm[p * 2];
            r = s_bgm[p * 2 + 1];
            p++;
        }

        /* 三路 voice 叠加（各音独立相位/包络，互相打断也不会产生台阶） */
        const int32_t sfx = voice_next(&s_voice[0])
                          + voice_next(&s_voice[1])
                          + voice_next(&s_voice[2]);

        /* 真正按全局音量缩放：之前写死 *7/10（70%），导致调音量无效 */
        const int vol = s_vol_pct;   /* 读一次 volatile（0=静音） */
        int32_t ol = (int32_t)((int64_t)l * vol / 100) + (int32_t)((int64_t)sfx * vol / 100);
        int32_t or = (int32_t)((int64_t)r * vol / 100) + (int32_t)((int64_t)sfx * vol / 100);
        ol = ol * gain / 100;   /* 渐出/淡入增益 */
        or = or * gain / 100;
        if (ol > 32767) {
            ol = 32767;
        } else if (ol < -32768) {
            ol = -32768;
        }
        if (or > 32767) {
            or = 32767;
        } else if (or < -32768) {
            or = -32768;
        }
        out[i * 2]     = (int16_t)ol;
        out[i * 2 + 1] = (int16_t)or;
    }
    *pp = p;
}

/* BGM 播放任务：循环读 BGM 缓冲，并实时混合短音效，写入 I2S。
 *
 * 起播流程照搬「极速漂移 SLINGDRIFT」已量产验证的静音阶梯（用户 2026-12-23：
 * 参考极速漂移的声音处理）：
 *   ① bgm_start 里先使能 I2S 并灌 60ms 静音 —— 此时功放还关着，DMA 残留/时钟起振听不到；
 *   ② 任务先送 12 块 × 32ms = 384ms 纯静音：让 I2S 时钟/帧同步彻底稳定；
 *   ③ 这时才开功放（输入端已经连着 384ms 的 0）；
 *   ④ 开 PA 后再送 5 块 = 160ms 纯静音：等功放上电建立（隔直电容充电）；
 *   ⑤ 之后才开始放音乐，并从 0 增益缓慢爬升 1.6s（每块 +2%，首块纯 0）。
 * 之前「声音开始有杂音」的根因就是功放上电瞬态落在起头波形上；现在三段互不重叠。 */
#define BGM_BLK_FRAMES 512u   /* 32ms/块：开机建界面被抢 CPU 时留给 DMA 的余量更大（DMA 共 90ms） */

static void bgm_task(void *arg)
{
    (void)arg;
    size_t p = 0;
    static int16_t buf[BGM_BLK_FRAMES * 2];   /* 2048 字节，不放栈 */
    bool fading = false;
    unsigned fade_idx = 0;
    static int16_t sil_blk[BGM_BLK_FRAMES * 2]; /* 全零：静音阶梯用（BSS 零初始化，不被写） */
    int settle = 12;      /* 12 × 32ms = 384ms 纯静音等 I2S 稳定 */
    int post_pa = 0;      /* 开 PA 后再喂 5 × 32ms = 160ms 静音 */
    int fade_in = 0;      /* 音乐增益 0→100，每块 +2 ⇒ 50 块 ≈ 1.6s 淡入 */

    /* 节奏探针：每块 32ms。over = 单块耗时 > 70ms（逼近 90ms DMA 上限）的块数；
     * short = i2s 写入不足一整块的次数（断流直接证据）。 */
    unsigned blk = 0, over = 0, shortw = 0, bw_min = 0xFFFFu;
    int werr_last = 0;
    uint32_t max_us = 0;
    unsigned warm = 0;   /* 起始前 2 个统计窗（约 4s）不计告警 */

    while (s_bgm_run) {
        const uint32_t t_blk = (uint32_t)esp_timer_get_time();
        /* 收到停止请求 -> 进入渐出：音量按块线性降到 0，避免直接静音/关功放产生爆音 */
        if (s_bgm_fade_req) {
            s_bgm_fade_req = false;
            fading = true;
            fade_idx = 0;
        }
        int gain = 100;
        if (fading) {
            fade_idx++;
            if (fade_idx > BGM_FADE_STEPS) {
                break;   /* 已降到 0，退出循环做收尾 */
            }
            gain = (int)(100u * (BGM_FADE_STEPS - fade_idx) / BGM_FADE_STEPS);
        }

        /* 取走一次音效请求（UI 线程写、本任务读，atomic_exchange 保证不丢） */
        const int req = atomic_exchange(&s_sfx_req, 0);
        if (req > 0) {
            voice_start(req - 1);
        }

        /* 功放按需开关（静音载波主题用）；有 BGM 的主题走 s_pa_keep 常开逻辑 */
        bool sfx_busy = false;
        for (int vi = 0; vi < SFX_VOICES; vi++) {
            if (s_voice[vi].active) {
                sfx_busy = true;
                break;
            }
        }
        if (!s_pa_keep) {
            if (sfx_busy && s_vol_pct > 0) {
                pa_set(true);
                s_pa_idle = 0;
            } else if (!sfx_busy) {
                if (s_pa_idle < SFX_PA_IDLE_BLOCKS) {
                    s_pa_idle++;
                } else if (s_pa_state == 1) {
                    pa_set(false);
                }
            }
        }

        /* 开机静音阶梯：① 前 384ms 只送静音；② 再开功放；③ 再送 160ms 静音；④ 才出音乐 */
        bool muted = false;
        if (settle > 0) {
            settle--;
            muted = true;
            if (settle == 0) {
                if (s_vol_pct > 0) {
                    pa_set(true);
                }
                post_pa = 5;
                ESP_LOGI("audio", "bgm: i2s settled(384ms), pa on");
            }
        } else if (post_pa > 0) {
            post_pa--;
            muted = true;
            if (post_pa == 0) {
                ESP_LOGI("audio", "bgm: music start, fade-in 1.6s");
            }
        }

        if (muted) {
            memcpy(buf, sil_blk, sizeof(buf));
        } else {
            if (!fading && fade_in < 100) {
                /* 先用当前 gain 再递增 ⇒ 第一块是纯 0（PCM 起点不为 0，直接 4% 也有台阶） */
                gain = gain * fade_in / 100;
                fade_in += 2;
                if (fade_in > 100) {
                    fade_in = 100;
                }
            }
            bgm_mix_block(buf, BGM_BLK_FRAMES, &p, gain);
        }

        /* 循环补齐：驱动在 DMA 满时可能只写入一部分就返回，丢掉剩余 = 断音（听感是噼啪）。
         * 这里必须写到整块交付。注意 timeout 单位是毫秒，不能套 pdMS_TO_TICKS。 */
        size_t off = 0;
        esp_err_t werr = ESP_OK;
        while (off < sizeof(buf)) {
            size_t bw = 0;
            werr = i2s_channel_write(s_tx, (uint8_t *)buf + off,
                                     sizeof(buf) - off, &bw, 500 /* ms */);
            if (bw == 0) {
                break;          /* 超时/通道关闭：本块放弃，统计里能看到 */
            }
            off += bw;
        }
        if (off != sizeof(buf)) {
            if (shortw < 0xFFFFu) {
                shortw++;
            }
            if (bw_min > off) {
                bw_min = (unsigned)off;
            }
            werr_last = (int)werr;
        }

        const uint32_t us = (uint32_t)esp_timer_get_time() - t_blk;
        if (us > max_us) {
            max_us = us;
        }
        if (us > 70000u) {
            over++;
        }
        if (++blk >= 60u) {          /* 60 × 32ms ≈ 1.9s */
            /* 🔴 正常运行**不打日志**：115200 下一行要 4ms，打日志本身会把音频拖出抖动。
             *    只有出现断流（short）或明显超时（over）才告警 —— 异常自证。 */
            if (warm < 120u) {
                warm += blk;
            } else if (shortw > 0 || over > 2u) {
                ESP_LOGW("audio", "bgm glitch: over=%u short=%u minw=%u err=%d max_us=%u",
                         over, shortw, bw_min == 0xFFFFu ? (unsigned)sizeof(buf) : bw_min,
                         werr_last, (unsigned)max_us);
            }
            blk = 0; over = 0; shortw = 0; bw_min = 0xFFFFu; werr_last = 0; max_us = 0;
        }
    }

    /* 收尾：DMA 里最多还排着 90ms 缓冲（含刚写的淡出尾巴），灌 4 块×32ms=128ms 静音
     * 把尾巴全部送完再关功放，杜绝硬切「啪」声。 */
    for (int k = 0; k < 4; k++) {
        size_t bw = 0;
        if (i2s_channel_write(s_tx, sil_blk, sizeof(sil_blk), &bw, 300 /* ms */) != ESP_OK || bw == 0) {
            break;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(8));

    pa_set(false);
    spk_set(false);
    s_bgm_run = false;
    s_bgm_stopped = true;
    s_bgm_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t sdgoods_audio_bgm_start(audio_bgm_theme_t theme)
{
    spk_hw_init();
    if (!s_tx) {
        return ESP_FAIL;
    }
    /* 🔴 顺序很重要：已在运行时直接返回，别让 gen_bgm 去 free 混音任务正在读的缓冲 */
    if (s_bgm_run) {
        return ESP_OK;
    }
    if (gen_bgm(theme) != ESP_OK) {
        return ESP_FAIL;
    }
    s_bgm_run = true;
    s_bgm_fade_req = false;
    s_bgm_stopped = false;
    atomic_store(&s_sfx_req, 0);
    memset(s_voice, 0, sizeof(s_voice));
    s_pa_idle = 1 << 20;
    sin_tab_init();
    pa_set(false);   /* 功放先关着：由 bgm_task 在 I2S 稳定输出 384ms 静音后再开 */
    spk_set(true);   /* 使能 I2S；此时功放关着，DMA 残留/时钟起振都听不到 */
    write_silence_ms(60);   /* 先灌 60ms 静音进 DMA，让通道起来时不是空缓冲 */
    /* 🔴 栈 8192（块缓冲 2048B + 日志 vsnprintf）；优先级 6 高于界面渲染/刷新，
     *    保证开机建界面时 BGM 也能按时喂 I2S（欠载会咔）。失败则退回 6144 再试。 */
    if (xTaskCreate(bgm_task, "bgm", 8192, NULL, 6, &s_bgm_task) != pdPASS &&
        xTaskCreate(bgm_task, "bgm", 6144, NULL, 6, &s_bgm_task) != pdPASS) {
        s_bgm_run = false;
        pa_set(false);
        spk_set(false);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void sdgoods_audio_bgm_stop(void)
{
    if (!s_bgm_run && !s_bgm_task) {
        if (s_spk_inited) {     /* 硬件未初始化时不要动 PA GPIO */
            pa_set(false);      /* 未在运行：确保功放/扬声器处于关闭态 */
            spk_set(false);
        }
        return;
    }
    s_bgm_fade_req = true;  /* 请求渐出，任务降到 0 后自行关功放并退出 */

    /* 等待任务真正退出（最长 500ms），保证返回后 I2S 发送通道空闲，
       录音/回放路径随后复用该通道不会发生竞争。用 vTaskDelay 让出 CPU。 */
    const TickType_t t0 = xTaskGetTickCount();
    while (!s_bgm_stopped && (xTaskGetTickCount() - t0) < pdMS_TO_TICKS(500)) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!s_bgm_stopped) {
        s_bgm_run = false;              /* 超时兜底 */
        vTaskDelay(pdMS_TO_TICKS(40));
        pa_set(false);
        spk_set(false);
    }
    s_bgm_stopped = false;
}

void sdgoods_audio_sfx(audio_sfx_t kind)
{
    if (!s_bgm_run) {
        return;   /* 仅在 BGM / 静音载波任务运行时才有混音循环 */
    }
    if ((int)kind < 0 || (int)kind > (int)AUDIO_SFX_LOSE) {
        kind = AUDIO_SFX_JUMP;
    }

    /* 立刻给功放上电：混音任务下次醒来（≤16ms）就能在预热段里把声音接上；
     * 若等任务自己发现"有音要放"才开，开 PA + 预热会白等 ~28ms。 */
    if (!s_pa_keep && s_vol_pct > 0) {
        pa_set(true);
        s_pa_idle = 0;
    }

    /* 只丢一个请求；相位/包络完全由混音任务推进（不跨线程写波形状态） */
    atomic_store(&s_sfx_req, (int)kind + 1);
}

void sdgoods_audio_sfx_flap(void)
{
    sdgoods_audio_sfx(AUDIO_SFX_JUMP);
}

void sdgoods_audio_sfx_gain(void)
{
    sdgoods_audio_sfx(AUDIO_SFX_GAIN);
}

void sdgoods_audio_sfx_lose(void)
{
    sdgoods_audio_sfx(AUDIO_SFX_LOSE);
}

/* 设置/读取全局音量（0~100）。背景音与拍翅音效都按此比例缩放；0 = 静音 */
void sdgoods_audio_set_volume(int pct)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_vol_pct = pct;
    pa_apply();   /* 音量归零立刻关功放，消除静音底噪；调大再开功放 */
    ESP_LOGI("audio", "volume=%d%% -> PA %s", pct, (s_bgm_run && pct > 0) ? "ON" : "OFF");
}

int sdgoods_audio_get_volume(void)
{
    return s_vol_pct;
}

esp_err_t sdgoods_audio_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    spk_hw_init();

    s_pcm = heap_caps_malloc(SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pcm) {
        return ESP_ERR_NO_MEM;
    }
    memset(s_pcm, 0, SAMPLES * sizeof(int16_t));

    ESP_ERROR_CHECK(mic_ensure());
    s_rx_on = false;
    s_tx_on = false;

    s_ready = true;
    return ESP_OK;
}

void sdgoods_audio_abort(void)
{
    s_abort = true;
}

esp_err_t sdgoods_audio_record(void)
{
    if (!s_ready && sdgoods_audio_init() != ESP_OK) {
        return ESP_FAIL;
    }
    sdgoods_audio_bgm_stop();   /* 避免与游戏 BGM 抢占同一 I2S 发送通道 */
    s_abort = false;
    s_pcm_n = 0;

    pa_set(false);
    spk_set(false);
    rf_quiet_for_mic(true);
    mic_set(true);

    {
        const size_t drop = (RATE_HZ * WARMUP_MS) / 1000u;
        size_t got = 0;
        while (got < drop && !s_abort) {
            size_t br = 0;
            if (i2s_channel_read(s_rx, s_mic_raw, sizeof(s_mic_raw), &br, pdMS_TO_TICKS(500)) != ESP_OK || br == 0) {
                continue;
            }
            got += br / sizeof(int32_t);
        }
    }

    while (s_pcm_n < SAMPLES && !s_abort) {
        size_t br = 0;
        if (i2s_channel_read(s_rx, s_mic_raw, sizeof(s_mic_raw), &br, pdMS_TO_TICKS(1000)) != ESP_OK || br == 0) {
            continue;
        }
        const size_t n = br / sizeof(int32_t);
        for (size_t i = 0; i < n && s_pcm_n < SAMPLES; i++) {
            s_pcm[s_pcm_n++] = sat16(s_mic_raw[i] >> MIC_SHIFT);
        }
    }

    mic_set(false);
    rf_quiet_for_mic(false);
    if (s_abort) {
        return ESP_ERR_INVALID_STATE;
    }
    pcm_remove_dc();
    pcm_hpf();
    pcm_normalize_body();
    pcm_fade_in();
    pcm_fade_out();
    return ESP_OK;
}

esp_err_t sdgoods_audio_play(void)
{
    if (!s_ready || s_pcm_n == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    sdgoods_audio_bgm_stop();   /* 避免与游戏 BGM 抢占同一 I2S 发送通道 */
    s_abort = false;

    mic_set(false);
    
    spk_set(true);
    write_silence_ms(PREFILL_MS);
    pa_set(true);
    write_silence_ms(PA_SETTLE_MS);

    size_t off = 0;
    while (off < s_pcm_n && !s_abort) {
        size_t n = s_pcm_n - off;
        if (n > 256) {
            n = 256;
        }
        for (size_t i = 0; i < n; i++) {
            const int32_t s = ((int32_t)s_pcm[off + i] * PLAY_VOL) / 100;
            s_spk_stereo[i * 2] = (int16_t)s;
            s_spk_stereo[i * 2 + 1] = (int16_t)s;
        }
        const size_t need = n * 2 * sizeof(int16_t);
        size_t bw = 0;
        (void)i2s_channel_write(s_tx, s_spk_stereo, need, &bw, 500 /* ms */);
        off += n;
    }

    write_silence_ms(TAIL_MS);
    pa_set(false);
    write_silence_ms(20);
    spk_set(false);

    if (s_abort) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}
