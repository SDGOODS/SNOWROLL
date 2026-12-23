/* ui_snowroll.h —— 滚雪球（SNOWROLL） */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void ui_snowroll_start(void);   /* 创建并进入游戏首屏 */
void ui_snowroll_poll(void);    /* 平台每帧轮询（本应用无额外事务） */
void ui_snowroll_pause_for_power(void);   /* 电源键短按 / 控制中心 Power 键：游戏进行中先暂停再弹确认框 */

#ifdef __cplusplus
}
#endif
