#pragma once

/*
 * Connect the SD card to the following pins:
 *
 * SD Card | ESP32
 *    D2       -
 *    D3       SS
 *    CMD      MOSI
 *    VSS      GND
 *    VDD      3.3V
 *    CLK      SCK
 *    VSS      GND
 *    D0       MISO
 *    D1       -
 */

#include "Grbl.h"
#include <FS.h>

// SD 挂载层走 ESP-IDF sdmmc 驱动（FluidNC 同款路径），不再用 Arduino
// SD 库。原因：Arduino SD 库（core 1.0.4 手写 SPI 协议层）在这块板上
// CMD0 探针全 0xFF 无应答，而 FluidNC 的 sdmmc 驱动同硬件同卡能认。
// 文件层仍用 Arduino fs::FS/VFSImpl：sdmmc 把 FAT 挂到 VFS 的 /sd，
// 上层 SD.open/exists/remove 等调用全部不变，只是底层换了驱动。
// 用 C 的话说：SD 这个全局对象还是那个对象，begin()/end() 内部实现
// 从 Arduino 库换成 IDF 驱动，接口签名保持兼容。
class SdMmcFS : public ::fs::FS {
public:
    SdMmcFS();
    bool     begin();   // sdmmc 挂载到 /sd，已挂载直接返回 true
    void     end();     // 卸载；未挂载时无操作
    bool     isMounted();
    uint64_t cardSize();
    uint64_t totalBytes();
    uint64_t usedBytes();
};

extern SdMmcFS SD;

//#define SDCARD_DET_PIN -1
const int SDCARD_DET_VAL = 0;  // for now, CD is close to ground

enum class SDState : uint8_t {
    Idle          = 0,
    NotPresent    = 1,
    Busy          = 2,
    BusyPrinting  = 2,
    BusyUploading = 3,
    BusyParsing   = 4,
};

extern bool                       SD_ready_next;  // Grbl has processed a line and is waiting for another
extern uint8_t                    SD_client;
extern WebUI::AuthenticationLevel SD_auth_level;

//bool sd_mount();
SDState  get_sd_state(bool refresh);
// 原子地把 SD 从 Idle 占用为 busy 状态（已挂载且无挂载/卸载进行中
// 才成功）。网页任务和主任务会并发碰 SD，先 get_sd_state 查 Idle
// 再 set_sd_state 占用的两步写法中间会被另一任务插队，必须用这个。
// 成功后由占用方负责 set_sd_state(SDState::Idle) 释放。
bool     sd_try_claim(SDState busy);
const char* sd_last_mount_error();  // last mount failure reason, "" if mounted ok
SDState  set_sd_state(SDState state);
void     listDir(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client);
boolean  openFile(fs::FS& fs, const char* path);
boolean  closeFile();
boolean  readFileLine(char* line, int len);
void     readFile(fs::FS& fs, const char* path);
float    sd_report_perc_complete();
uint32_t sd_get_current_line_number();
void     sd_get_current_filename(char* name);
