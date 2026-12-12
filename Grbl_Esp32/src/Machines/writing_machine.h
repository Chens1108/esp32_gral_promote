#pragma once
// clang-format off

/*
writing_machine.h
Part of Grbl_ESP32

写字机机器配置（XY + Z 三轴，Z 轴负责抬笔/落笔）。
引脚默认按 Grbl_ESP32 官方三轴板 3axis_v4 的接法填写，
。

抬笔方式说明：
- 当前默认 Z 轴电机抬落笔，网页和 G-code 里抬笔是 G0 Z5、
落笔是 G1 Z0。如果你的笔是舵机抬落，这个固件版本里
没有现成的舵机抬笔实现（pen_laser.h 里的 USING_SERVO
只是个没人用的宏），需要另外加代码，先按 Z 轴方案接。

WiFi 说明：
- 固件同一时间只跑一种模式：AP（机器自己发热点）或
STA（连家里路由器），由设置项 Radio/Mode 决定，
不是编译开关。首次上电默认 AP 模式，连上机器热点后
打开网页即可；想改 STA 连路由器，用串口或网页指令
设置 SSID/密码并把 Radio/Mode 改为 STA 后重启。
- 网页服务（HTTP 80 端口 + WebSocket 81 端口）由
Config.h 里的 ENABLE_WIFI / ENABLE_HTTP 控制，已开启。

SD 卡说明：
- SD 卡走 SPI，默认引脚见下面 GRBL_SPI_* 四个宏
（ESP32 VSPI 默认脚）。网页文件放 SD 卡 /webui/index.html，
字体分片放 /fontdata/，详见 webui/INTEGRATION.md。

Grbl_ESP32 is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Grbl is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Grbl_ESP32. If not, see <http://www.gnu.org/licenses/>.
*/

#define MACHINE_NAME "WRITING_MACHINE"

// ==================== 待改：电机引脚 ====================
// X/Y/Z 三轴步进脉冲（STEP）和方向（DIR）引脚，
// 按你的驱动板实际接线改。默认值是官方三轴板的接法。
#define X_STEP_PIN GPIO_NUM_12
#define X_DIRECTION_PIN GPIO_NUM_14
#define Y_STEP_PIN GPIO_NUM_26
#define Y_DIRECTION_PIN GPIO_NUM_15
#define Z_STEP_PIN GPIO_NUM_27 // Z 轴 = 抬笔/落笔
#define Z_DIRECTION_PIN GPIO_NUM_33

// 步进驱动使能脚（低电平使能的驱动板常见）。不用可注释掉。
#define STEPPERS_DISABLE_PIN GPIO_NUM_13

// ==================== 待改：限位开关引脚 ====================
// 回零（$H）要用。没接限位开关就先别开下面的回零使能，
// 否则回零会一直找开关撞机。默认值是官方三轴板的接法。
#define X_LIMIT_PIN GPIO_NUM_17
#define Y_LIMIT_PIN GPIO_NUM_4
#define Z_LIMIT_PIN GPIO_NUM_16

// ==================== 待改：SD 卡 SPI 引脚 ====================
// SD 卡模块接 ESP32 的 VSPI：SCK=18 MISO=19 MOSI=23 CS=5。
// 你的 SD 模块如果接的不是这四个脚，改这里。
#define GRBL_SPI_SCK GPIO_NUM_18
#define GRBL_SPI_MISO GPIO_NUM_19
#define GRBL_SPI_MOSI GPIO_NUM_23
#define GRBL_SPI_SS GPIO_NUM_5
#define GRBL_SPI_FREQ 4000000 // SD 读卡不稳定时可降到 1000000；四个 SPI 脚要改必须连这个一起定义，否则会被 MachineCommon.h 的默认值覆盖

// 写字机没有主轴/激光，关掉
#define SPINDLE_TYPE SpindleType::NONE

// ==================== 待改：机械参数 ====================
// 每毫米步数 = 电机每圈步数 × 细分 ÷ 皮带轮一圈走的毫米数。
// 例：200 步电机、16 细分、GT2 皮带 20 齿轮（40mm/圈）
// = 200×16÷40 = 80。丝杆则除以导程（如 T8 导程 8mm）。
// 写字写出来大小不对就调这三个数（也可用 $100/$101/$102 在线改）。
#define DEFAULT_X_STEPS_PER_MM 80.0
#define DEFAULT_Y_STEPS_PER_MM 80.0
#define DEFAULT_Z_STEPS_PER_MM 80.0

// 最大速度（mm/min）和加速度（mm/s^2），写字不用太快，
// 太快笔画会抖。可用 $110~$112 / $120~$122 在线改。
#define DEFAULT_X_MAX_RATE 3000.0
#define DEFAULT_Y_MAX_RATE 3000.0
#define DEFAULT_Z_MAX_RATE 1000.0
#define DEFAULT_X_ACCELERATION 100.0
#define DEFAULT_Y_ACCELERATION 100.0
#define DEFAULT_Z_ACCELERATION 50.0

// 行程（mm，必须为正数）。按你的机器实际能走的范围改，
// A4 纸面 210×297，行程要比纸面大一圈才放得下。
// Z 行程就是抬笔高度范围，网页抬笔 Z5、落笔 Z0，留 20 足够。
#define DEFAULT_X_MAX_TRAVEL 320.0
#define DEFAULT_Y_MAX_TRAVEL 320.0
#define DEFAULT_Z_MAX_TRAVEL 20.0

// ==================== 回零与限位 ====================
// 限位开关接好、方向确认无误后再把回零使能改成 1。
// 没接开关时保持 0，网页点“回零”会报错但不会撞机，
// 此时手动把笔移到纸面左下角，用 $X 解锁后直接写即可。
#define DEFAULT_HOMING_ENABLE 0
#define DEFAULT_HARD_LIMIT_ENABLE 0
#define DEFAULT_SOFT_LIMIT_ENABLE 0
// 回零方向掩码：bit0=X bit1=Y bit2=Z，1 表示往正方向找开关。
// 默认 0 = 三轴都往负方向。笔抬起方向和 Z 正方向要一致，
// 不一致就改这个掩码的 Z 位或 DEFAULT_DIRECTION_INVERT_MASK。
#define DEFAULT_HOMING_DIR_MASK 0
#define DEFAULT_HOMING_FEED_RATE 200.0 // 找开关的慢速 mm/min
#define DEFAULT_HOMING_SEEK_RATE 1000.0 // 找开关的快速 mm/min
#define DEFAULT_HOMING_DEBOUNCE_DELAY 250
#define DEFAULT_HOMING_PULLOFF 3.0 // 回零后退开的距离 mm

// 方向取反掩码：bit0=X bit1=Y bit2=Z，哪根轴方向反了就置 1。
// 也可用 $3 在线改。限位开关是常开还是常闭用 $5 改。
#define DEFAULT_DIRECTION_INVERT_MASK 0
#define DEFAULT_STEPPING_INVERT_MASK 0
#define DEFAULT_INVERT_ST_ENABLE 0
#define DEFAULT_INVERT_LIMIT_PINS 1 // 官方板限位默认取反，按你的开关改
#define DEFAULT_INVERT_PROBE_PIN 0

// ==================== 其他默认 ====================
#define DEFAULT_STEP_PULSE_MICROSECONDS 3
#define DEFAULT_STEPPER_IDLE_LOCK_TIME 250 // 停机后电机保持锁定的时间（ms），255=一直锁
#define DEFAULT_STATUS_REPORT_MASK 1 // 状态报告带机器坐标，网页解析坐标靠它
#define DEFAULT_JUNCTION_DEVIATION 0.01
#define DEFAULT_ARC_TOLERANCE 0.002
#define DEFAULT_REPORT_INCHES 0 // 0=毫米
#define DEFAULT_LASER_MODE 0
#define DEFAULT_SPINDLE_RPM_MAX 1000.0
#define DEFAULT_SPINDLE_RPM_MIN 0.0
