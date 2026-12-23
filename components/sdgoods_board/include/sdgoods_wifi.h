/* SNOWROLL：Wi-Fi 功能已整体裁剪（离线单应用游戏），这里只保留 app_sdk.h 用到的两个常量，
 * 不再提供任何 Wi-Fi 接口实现。 */
#pragma once

#define SDGOODS_WIFI_NAME_MAX  32
#define SDGOODS_WIFI_PASS_MAX  64

#include <stdbool.h>

/* 唯二被保留页面（时钟/设置状态行）引用的状态查询：无网络固件恒返回 false */
bool sdgoods_wifi_is_connected(void);
