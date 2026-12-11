# esp32_gral_promote

基于 ESP32 的写字机 GRBL 固件，在 [Grbl_ESP32](https://github.com/bdring/Grbl_Esp32) 基础上改造，目标是适配个人写字机硬件，并逐步加入自动排版写字的工作流。

## 项目目标

- 以 Grbl_ESP32 为运动控制基线（G 代码解析、步进电机加减速规划、WiFi / WebUI / SD 卡运行 G 代码等能力直接复用）
- 针对写字机场景做裁剪与改造：
  - 抬笔 / 落笔控制（舵机或 Z 轴电机，待硬件确认后定版）
  - 机器参数按写字机行程、步进电机与传动结构重新配置（步数/mm、最大速度、加速度、回零方式）
  - 去掉与写字无关的主轴、冷却液、安全门等 CNC 外设逻辑，精简固件
- 后续规划：上位机 / 网页端上传 doc、pdf 后自动排版（只输入纸张大小），生成标准 GRBL 方言 G 代码（.nc）下发到本固件执行；排版决策与逐字坐标计算在上位机完成，固件只负责可靠执行

## 当前状态

- 仓库基线为 Grbl_ESP32 原版代码，尚未开始功能改造
- 改造计划：
  - [ ] 确认写字机硬件参数（行程、电机、驱动、抬笔方式）
  - [ ] 建立写字机专属 machine 配置文件
  - [ ] 裁剪无关外设与主轴逻辑
  - [ ] 抬笔 / 落笔指令适配与测试
  - [ ] 与上位机排版管线联调

## 编译

- 使用 PlatformIO 编译（仓库根目录 `platformio.ini`），或按上游文档使用 Arduino IDE + ESP32 开发板支持包
- 目标板为 ESP32 Dev Module 类开发板

## 上游与许可

本项目是 [bdring/Grbl_Esp32](https://github.com/bdring/Grbl_Esp32) 的衍生作品；Grbl_ESP32 本身是将 [gnea/grbl](https://github.com/gnea/grbl)（作者 Sungeon (Sonny) Jeon）移植到 ESP32 的成果，WebUI 基于 [luc-github/ESP3D-WEBUI](https://github.com/luc-github/ESP3D-WEBUI)。

本项目遵循 GNU General Public License v3.0（见仓库根目录 `LICENSE` 文件），后续修改同样以 GPL-3.0 发布。源码文件头部的原始版权声明予以保留。
