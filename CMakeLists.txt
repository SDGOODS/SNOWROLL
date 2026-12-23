# 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
# 谷仓次元屏（谷仓电子徽章）固件 —— ESP32-S3 + ST77916 QSPI + LVGL
# Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
#
# 工程名决定固件产物名：编译后得到 build*/DOODLEPLANE.bin（烧到 0x10000）。
# SNOWROLL = 滚雪球（360 圆屏 2.5D 体感躲避，单应用直启）。
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(SNOWROLL)
