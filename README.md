# 滚雪球 · SNOWROLL

[![lang](https://img.shields.io/badge/lang-中文-red)](README.md) [![English](https://img.shields.io/badge/lang-English-blue)](README_EN.md)

> **已上架谷仓开放平台 · [sdgoods.ai](https://sdgoods.ai)** —— 搜索「**滚雪球**」，点安装即可体验，无需编译。
> 当前版本 **v1.0.0**

谷仓次元屏（ESP32-S3 / 360×360 圆屏 / LVGL 8.3.11）上的 **2.5D 体感滚雪球躲避游戏**。
倾斜机身左右横移、俯仰机身起跳，躲开木桩与迎面雪球，滚过 5 个关卡迎接「圣诞快乐」。

| 标题 | 游戏中 | 过关 | 全部通关 |
|---|---|---|---|
| ![title](docs/screenshots/snowroll_1_title.jpg) | ![play](docs/screenshots/snowroll_2_play.jpg) | ![clear](docs/screenshots/snowroll_3_clear.jpg) | ![win](docs/screenshots/snowroll_4_win.jpg) |

## 安装

**已在谷仓开放平台上架：[https://sdgoods.ai](https://sdgoods.ai)**

打开平台 → 应用市场搜索「**滚雪球**」→ 点安装。平台会把应用包写到设备并自动补齐引导层，
不需要自己编译、也不用接线；装好后从启动器进入即可。

- 当前版本：**v1.0.0**（`release/` 中的 `app.bin` 即平台发布版本）
- 适用硬件：谷仓次元屏（ESP32-S3-R8，16MB flash + 8MB PSRAM，360×360 圆屏）
- 包体：单个 `app.bin`，约 **1.63 MiB**，完全离线运行

> 想改代码自己编译 → 见下方「构建 / 烧录」。

## 玩法

- **左右横移**：倾斜机身，雪球沿车道平滑横移（QMI8658 重力投影 + 多帧零点标定 + 死区 + 缓慢零偏跟踪）
- **俯仰起跳**：上下倾机身（俯仰 > 25°）起跳，滞空约 0.57s、峰值约 62px，回到 12° 内才可再跳
- **障碍**：
  - 地面木桩横跨整条雪道（只能跳过去，撞上 -25 并减速）
  - 石头 / 姜饼人：可绕可跳
  - 迎面雪球：看颜色和标记——绿球 ✓ 加分、红球 ✕ 扣分、蓝球 ❄ 干扰
- **雪球量**：初始 100，吃雪堆 +24，撞障碍 -25，归零即「雪球融化了」
- **5 个关卡**：目标里程 120 / 150 / 180 / 210 / 240 m，逐关提速、障碍加密；过关奖励 +30 雪球并弹出「圣诞快乐」；第 5 关通过后进入「圣诞快乐！全部通关」结算
- **最高分**：存 NVS，重启保留
- **声音**：圣诞 Jingle Bells 八音盒 BGM + 起跳 / 加分 / 扣分 / 过关音效（离线，不需要 Wi-Fi / 蓝牙）

## 操作

| 操作 | 效果 |
|---|---|
| 倾斜机身左右 | 雪球左右横移 |
| 俯仰机身 | 起跳（越过木桩、空中吃加分项） |
| 游戏中双击屏幕 | 暂停（单击不打断游戏） |
| 暂停页单击 | 继续 |
| 顶部下滑 | 呼出控制中心（音量 / 设置 / 电源） |
| 短按电源键 / 控制中心 Power | 先暂停游戏，再询问「关闭设备？/ 返回启动器？」 |

## 实现要点

- `main/apps/ui_snowroll.c`：全部玩法逻辑 + 自绘帧缓冲渲染
  - PSRAM 360×360 大端 RGB565 帧缓冲；脏区恢复 + 精灵 blit（固定点缩放）+ 按行圆弦裁剪 + 椭圆阴影
  - `esp_lcd_panel_draw_bitmap` 直推上屏（约 8ms）
  - LVGL 只负责离屏 canvas 写字、触摸点按与外壳浮层
  - 透视投影 `s = F / (F + z)` 的 2.5D 雪道，实体越过雪球后继续放大下移直至滑出画面
- `main/apps/snowroll_assets.c`：由 `tools/gen_snowroll_assets.py` 从 `tools/src/*.png` 生成（圆形遮罩背景 + 雪球 12 帧滚动 + 障碍 + 路侧道具 + 标牌）
- `components/sdgoods_board`：QMI8658 加速度读取 `sdgoods_hw_accel()`、裁剪后的控制中心、音频引擎
- 音频：八音盒正弦 BGM（正弦基频 + 2/3 次泛音），起播采用静音阶梯（I2S 稳定 384ms → 开功放 → 160ms 建立 → 1.6s 淡入），杜绝起播杂音
- 单应用直启固件约 **1.71 MB**，已裁剪 Wi-Fi / 蓝牙 / 多余字库

## 构建 / 烧录

```bash
PYENV=$HOME/.espressif/python_env/idf5.5_py3.13_env
export IDF_PATH=$HOME/esp/esp-idf
eval "$("$PYENV/bin/python" "$IDF_PATH/tools/idf_tools.py" export --format=key-value)"
"$PYENV/bin/python" "$IDF_PATH/tools/idf.py" -B build_snowroll build

# 单应用直启：只写 app 到 0x10000，并清 otadata（2.0 大表 0xFF1000）
"$PYENV/bin/python" -m esptool --chip esp32s3 -p /dev/cu.usbmodemXXXX \
    write_flash 0x10000 build_snowroll/SNOWROLL.bin
"$PYENV/bin/python" -m esptool --chip esp32s3 -p /dev/cu.usbmodemXXXX \
    --after hard_reset erase_region 0xFF1000 0x2000
```

导出平台应用包（单文件、不带地址）：

```bash
python3 tools/pack_app.py -b build_snowroll   # → dist/SNOWROLL_app.bin
```

修改中文文案后需重跑 `python3 tools/gen_fonts.py` 重新生成字体子集，否则新字会显示成方框。

## 串口调试键（`sdgoods_console_ext_cmd`）

| 键 | 作用 |
|---|---|
| `g` | 开局 / 继续 |
| `e` | 强制结束（测试结算） |
| `p` | 暂停 / 继续 |
| `n` | 直接过关 / 进入下一关 |
| `z` | 开关「平放自动暂停」 |
| `a` / `d` / `q` | 模拟左倾 / 右倾 / 回中 |
| `w` / `x` / `j` | 模拟上仰 / 下俯 / 直接请求跳跃 |
| `b` / `o` | 生成地面木桩 / 迎面雪球 |
| `f` | 打印帧统计 |
| `t` / `r` | 测试辅助 |
| `1` | 合成点屏（走真实触摸链路） |
| `2` / `3` | 顶部下划出控制中心 / 底部上划关闭 |
| `k` / `m` | 合成点按控制中心 Settings / Power |
| `P` | 模拟电源键短按（暂停 + 电源确认弹窗） |

## 素材与许可

- 美术底图由 AI 生成（3D 卡通渲染风格），经 `tools/gen_snowroll_assets.py` 程序化切图、抠图与缩放，不包含任何第三方游戏素材。
- 平台层与应用层代码以 **Apache-2.0** 发布，详见 [LICENSE](LICENSE)、[LICENSING.md](LICENSING.md)、[NOTICE](NOTICE)。
- 字体为 Noto Sans SC 子集，遵循 SIL OFL 1.1；LVGL 补丁遵循 MIT。
- 平台基础工程：[SDGOODS/SDGOODS-ESP32S3](https://github.com/SDGOODS/SDGOODS-ESP32S3)。
