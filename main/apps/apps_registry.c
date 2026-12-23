/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

/*
 * apps_registry.c —— 应用注册表（单应用直启形态）
 *
 * 本工程是「滚雪球」独立固件：唯一应用 ui_snowroll，开机直入；
 * 退出（控制中心返回 / 应用退出）后仍回到它。
 */

#include "apps_registry.h"

#include <stddef.h>

#include "sdgoods_board.h"
#include "sdgoods_cc.h"     /* sdgoods_cc_power_short / sdgoods_cc_power_confirm / sdgoods_cc_power_request */
#include "ui_snowroll.h"

static const sdgoods_app_t s_apps[] = {
    { .label_zh = "滚雪球", .label_en = "Snowroll", .icon = "snow",
      .show = ui_snowroll_start, .poll = ui_snowroll_poll },
};

const sdgoods_app_t *const g_sdgoods_app   = s_apps;
const int                  g_sdgoods_app_count = (int)(sizeof(s_apps) / sizeof(s_apps[0]));

static void apps_poll(void)
{
    for (int i = 0; i < g_sdgoods_app_count; i++) {
        if (s_apps[i].poll) {
            s_apps[i].poll();
        }
    }
}

static void home_create_show(void)
{
    ui_snowroll_start();
}

static void home_show(void)
{
    /* 单应用固件：首屏 / 返回 / 退出都回到游戏。ui_snowroll_start 自带 s_scr 守卫，
       已创建时不会重建，保持当前对局。 */
    ui_snowroll_start();
}

/* 电源键短按（与点控制中心 Power 键同一条出口）：
 *   · 控制中心开着 → 先关浮层（本次短按到此为止）；
 *   · 否则 → 先暂停游戏，再弹「是否关机 / 是否返回启动器」确认框。
 * 返回 true = 已消费，平台层不再执行默认「直接深睡 / 回启动器」。 */
static bool app_power_short(void)
{
    if (sdgoods_cc_power_short()) {
        return true;
    }
    ui_snowroll_pause_for_power();
    sdgoods_cc_power_confirm();
    return true;
}

/* 强符号覆盖 sdgoods_cc.c 的弱默认：控制中心里点 Power 键也走同一条路 ——
 * 先暂停游戏，再由 sdgoods_cc_power_confirm() 关闭控制中心并弹出确认框。 */
bool sdgoods_cc_power_request(void)
{
    ui_snowroll_pause_for_power();
    sdgoods_cc_power_confirm();
    return true;
}

void apps_register(void)
{
    sdgoods_apps_set_poll(apps_poll);
    sdgoods_set_power_short_handler(app_power_short);

    static const sdgoods_nav_t nav = {
        .home_create_show = home_create_show,
        .home_show        = home_show,
        .apps_show        = home_show,
    };
    sdgoods_ui_set_nav(&nav);
}
