/* SNOWROLL assets —— 由 tools/gen_snowroll_assets.py 生成，请勿手改 */
#pragma once
#include <stdint.h>

typedef struct {
    uint16_t w, h;
    const uint8_t *px;   /* w*h*2 字节，大端 RGB565（= LV_COLOR_16_SWAP 内存序） */
    const uint8_t *a;    /* w*h 字节 alpha；NULL 表示不透明 */
} sr_sprite_t;

extern const sr_sprite_t sr_bg;
extern const sr_sprite_t sr_ball;
extern const sr_sprite_t sr_ball_f1;
extern const sr_sprite_t sr_ball_f2;
extern const sr_sprite_t sr_ball_f3;
extern const sr_sprite_t sr_ball_f4;
extern const sr_sprite_t sr_ball_f5;
extern const sr_sprite_t sr_ball_f6;
extern const sr_sprite_t sr_ball_f7;
extern const sr_sprite_t sr_ball_f8;
extern const sr_sprite_t sr_ball_f9;
extern const sr_sprite_t sr_ball_f10;
extern const sr_sprite_t sr_ball_f11;
extern const sr_sprite_t sr_rock;
extern const sr_sprite_t sr_ginger;
extern const sr_sprite_t sr_pile;
extern const sr_sprite_t sr_ball_blue;
extern const sr_sprite_t sr_ball_green;
extern const sr_sprite_t sr_ball_red;
extern const sr_sprite_t sr_prop_tree;
extern const sr_sprite_t sr_prop_lamp;
extern const sr_sprite_t sr_prop_snowman;
extern const sr_sprite_t sr_prop_gift;
extern const sr_sprite_t sr_prop_house;
extern const sr_sprite_t sr_prop_pine;
extern const sr_sprite_t sr_prop_candy;
extern const sr_sprite_t sr_prop_mound;
extern const sr_sprite_t sr_barrier;
extern const sr_sprite_t sr_tag_minus;
extern const sr_sprite_t sr_tag_plus;
extern const sr_sprite_t sr_tag_plus20;
extern const sr_sprite_t sr_tag_minus30;
extern const sr_sprite_t sr_plate_blue;
extern const sr_sprite_t sr_plate_green;
extern const sr_sprite_t sr_plate_red;
extern const sr_sprite_t sr_ball_frames[12];
