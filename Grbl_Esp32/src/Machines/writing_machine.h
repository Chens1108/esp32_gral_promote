#pragma once
// clang-format off

/*
writing_machine.h
Part of Grbl_ESP32

写字机机器配置，按用户 FluidNC 配置 config-fixed.yaml 的
真实硬件填写（2026-12-12）：
- 板：ESP32-WROOM
- 运动学：CoreXY（Custom/CoreXY.cpp，无 MIDTBOT 几何修正）
- X/Y：CoreXY 两电机，80 步/mm，行程 X300 Y200
- Z：RC 舵机抬笔，GPIO17，50Hz，脉宽 500~1000us，
  行程 8mm。映射假设：Z8=抬笔(500us)，Z0=落笔(1000us)，
  依据是原 FluidNC 配置 startup 曾用 G92 Z8 把上电位置
  定义为 Z8（抬笔位），且 min_pulse=1000/max_pulse=500
  反向。实测若反了，把 DEFAULT_DIRECTION_INVERT_MASK
  的 Z 位去掉并调整舵机校准，见下。
- SD 卡 SPI：SCK16 MISO15 MOSI21 CS22，最高 4MHz（挂载时
  频率阶梯自动降频，见 SDCard.cpp get_sd_state）
- 无限位开关：回零/硬限位/软限位全关，手动定位后写。
- FluidNC 的 user_outputs digital0..5（GPIO14/13/4/19/18/5
  启动全置高）用途不明，本固件已照做（见下方 USER_DIGITAL/
  USER_EXTRA_OUTPUT 定义，System 初始化时全置高，reset 后
  恢复全高）。

WiFi：AP 或 STA 二选一（Radio/Mode 设置），首次上电默认
AP 热点 GRBL_ESP，密码 12345678，IP 192.168.0.1。
网页和内置字体（font.bin.gz）在 Flash SPIFFS，SD 卡作
次要字体/G-code 存储，详见 webui/INTEGRATION.md。

Grbl_ESP32 is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.
*/

#define MACHINE_NAME "WRITING_MACHINE"

// 设置版本号：改了本文件里的默认参数（步数/方向/行程/速率等）
// 就把这个数 +1。固件上电时发现 NVS 里存的版本比它小，会自动
// 把机器参数恢复为新默认值（保留 WiFi 凭据和启动行），用户不用
// 再手动发 $RST=*。版本相同则什么都不清。
#define WRITING_SETTINGS_VERSION 2

// CoreXY 运动学（不要定义 MIDTBOT，那是 midTbot 的几何修正）
#define CUSTOM_CODE_FILENAME "../Custom/CoreXY.cpp"

// ==================== 电机引脚（FluidNC 实测接线） ====================
#define X_STEP_PIN GPIO_NUM_25
#define X_DIRECTION_PIN GPIO_NUM_26 // FluidNC :high = 方向取反，见下方掩码
#define X_DISABLE_PIN GPIO_NUM_27   // FluidNC :high = 高电平禁用（驱动使能低有效）
#define Y_STEP_PIN GPIO_NUM_33
#define Y_DIRECTION_PIN GPIO_NUM_32 // FluidNC :low = 不取反
#define Y_DISABLE_PIN GPIO_NUM_23
#define Z_SERVO_PIN GPIO_NUM_17 // RC 舵机抬笔

// 无限位开关，不定义 X/Y/Z_LIMIT_PIN（默认 UNDEFINED_PIN）

// FluidNC user_outputs digital0..5（GPIO14/13/4/19/18/5），原配置
// startup_line0 用 M62 P0..P5 全部置高（用途未确认，可能是驱动/
// 外设供电或使能，SD 模块也可能靠它供电）。本固件照做：前 4 个
// 走标准 UserOutput（M62/M63 可控），后 2 个在 System 初始化时
// 直接置高。启动即置高，与 FluidNC 行为一致。
#define USER_DIGITAL_PIN_0 GPIO_NUM_14
#define USER_DIGITAL_PIN_1 GPIO_NUM_13
#define USER_DIGITAL_PIN_2 GPIO_NUM_4
#define USER_DIGITAL_PIN_3 GPIO_NUM_19
#define USER_EXTRA_OUTPUT_PIN_0 GPIO_NUM_18
#define USER_EXTRA_OUTPUT_PIN_1 GPIO_NUM_5
#define USER_OUTPUTS_START_HIGH 1

// ==================== SD 卡 SPI ====================
#define GRBL_SPI_SCK GPIO_NUM_16
#define GRBL_SPI_MISO GPIO_NUM_15
#define GRBL_SPI_MOSI GPIO_NUM_21
#define GRBL_SPI_SS GPIO_NUM_22
// SD SPI 最高频率。挂载走频率阶梯 10->4->2->1MHz->400kHz
// 并做读校验，信号不行会自动降下来，不会因为提速挂不上；
// 校验通过的频率才会被记住复用。SD 卡 SPI 模式规范支持到
// 25MHz，10MHz 对板上短走线是保守值，字体分片/上传下载
// 直接受益。四个 SPI 脚要改必须连这个一起定义。
#define GRBL_SPI_FREQ 10000000

#define SPINDLE_TYPE SpindleType::NONE

// ==================== 机械参数（FluidNC） ====================
#define DEFAULT_X_STEPS_PER_MM 80.0
#define DEFAULT_Y_STEPS_PER_MM 80.0
#define DEFAULT_Z_STEPS_PER_MM 100.0 // 舵机轴，FluidNC 同值

#define DEFAULT_X_MAX_RATE 10000.0
#define DEFAULT_Y_MAX_RATE 10000.0
#define DEFAULT_Z_MAX_RATE 5000.0
#define DEFAULT_X_ACCELERATION 1000.0
#define DEFAULT_Y_ACCELERATION 1000.0
#define DEFAULT_Z_ACCELERATION 500.0

#define DEFAULT_X_MAX_TRAVEL 300.0
#define DEFAULT_Y_MAX_TRAVEL 200.0
#define DEFAULT_Z_MAX_TRAVEL 8.0 // 舵机行程：Z0 落笔 ~ Z8 抬笔
#define DEFAULT_Z_HOMING_MPOS 0.0

// 舵机脉宽校准：固件基准 1000~2000us，Z 方向取反时
// pulse_min=2000*(2-cal_min)，pulse_max=1000*(2-cal_max)。
// cal 都取 1.5 => Z0=1000us（落笔），Z8=500us（抬笔），
// 与 FluidNC min_pulse=1000/max_pulse=500 对应。
// 也可用 $Z/RcServo/Cal/Min、$Z/RcServo/Cal/Max 在线微调。
#define RC_SERVO_CAL_MIN_DEFAULT 1.5
#define RC_SERVO_CAL_MAX_DEFAULT 1.5

// ==================== 回零与限位（全关） ====================
#define DEFAULT_HOMING_ENABLE 0
#define DEFAULT_HARD_LIMIT_ENABLE 0
#define DEFAULT_SOFT_LIMIT_ENABLE 0
// Z 位=1 使舵机位置映射范围为 0..8（limitsMin/MaxPosition），
// 与回零无关（回零已关）。X/Y 位保持 0。
#define DEFAULT_HOMING_DIR_MASK (bit(Z_AXIS))
#define DEFAULT_HOMING_FEED_RATE 200.0
#define DEFAULT_HOMING_SEEK_RATE 1000.0
#define DEFAULT_HOMING_DEBOUNCE_DELAY 250
#define DEFAULT_HOMING_PULLOFF 3.0

// 方向取反掩码 bit0=X bit1=Y bit2=Z：
// X 取反（FluidNC gpio26:high），Y 不取反，Z 取反（舵机脉宽反向）。
// 也可用 $3 在线改。注意：旧 NVS 设置会覆盖这些默认值，
// 首次烧录后建议发 $RST=* 恢复默认再测。
#define DEFAULT_DIRECTION_INVERT_MASK (bit(X_AXIS) | bit(Z_AXIS))
#define DEFAULT_STEPPING_INVERT_MASK 0
#define DEFAULT_INVERT_ST_ENABLE 0 // 禁用脚高电平=禁用，与 FluidNC :high 一致
#define DEFAULT_INVERT_LIMIT_PINS 1
#define DEFAULT_INVERT_PROBE_PIN 0

// ==================== 其他默认 ====================
#define DEFAULT_STEP_PULSE_MICROSECONDS 4 // FluidNC pulse_us=4
#define DEFAULT_STEPPER_IDLE_LOCK_TIME 255 // 一直锁定（FluidNC idle_ms=3000，Grbl 上限 255=常锁，取常锁防丢位）
#define DEFAULT_STATUS_REPORT_MASK 1
#define DEFAULT_JUNCTION_DEVIATION 0.01
#define DEFAULT_ARC_TOLERANCE 0.002
// 舵机 PWM 更新周期（tick≈ms）：默认 75ms 时落笔后 XY 已启动、
// 笔还没完全落下，每笔开头一段偏淡/缺失；10ms 跟得上落笔段
#define SERVO_TIMER_INTERVAL 10
#define DEFAULT_REPORT_INCHES 0
#define DEFAULT_LASER_MODE 0
#define DEFAULT_SPINDLE_RPM_MAX 1000.0
#define DEFAULT_SPINDLE_RPM_MIN 0.0
