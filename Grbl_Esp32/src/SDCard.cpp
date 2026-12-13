/*
  SDCard.cpp - Adds SD Card Features to Grbl_ESP32
  Part of Grbl_ESP32

  Copyright (c) 2018 Barton Dring Buildlog.net

  Grbl is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Grbl is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Grbl.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "Config.h"
#ifdef ENABLE_SD_CARD
#    include "SDCard.h"
#    include <driver/gpio.h>
#    include <driver/sdspi_host.h>  // IDF sdmmc SPI host（FluidNC 同款）
#    include <esp_vfs_fat.h>
#    include <esp_err.h>
#    include <vfs_api.h>            // Arduino FS 的 VFSImpl，文件层复用
#    include <ff.h>  // f_getfree 算总/已用空间（IDF 3.2 无 statvfs）

File                       myFile;
bool                       SD_ready_next = false;  // Grbl has processed a line and is waiting for another
uint8_t                    SD_client     = CLIENT_SERIAL;
WebUI::AuthenticationLevel SD_auth_level = WebUI::AuthenticationLevel::LEVEL_GUEST;
uint32_t                   sd_current_line_number;     // stores the most recent line number read from the SD
static char                comment[LINE_BUFFER_SIZE];  // Line to be executed. Zero-terminated.

// attempt to mount the SD card
/*bool sd_mount()
{
  if(!SD.begin()) {
    report_status_message(Error::FsFailedMount, CLIENT_SERIAL);
    return false;
  }
  return true;
}*/

void listDir(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client) {
    //char temp_filename[128]; // to help filter by extension	TODO: 128 needs a definition based on something
    File root = fs.open(dirname);
    if (!root) {
        report_status_message(Error::FsFailedOpenDir, client);
        return;
    }
    if (!root.isDirectory()) {
        report_status_message(Error::FsDirNotFound, client);
        return;
    }
    File file = root.openNextFile();
    while (file) {
        if (file.isDirectory()) {
            if (levels) {
                // 先关掉 entry 再递归：max_files 有限，每层多占一个
                // 打开句柄，目录深一点就 open 失败。名字先拷出来，
                // close 后 file.name() 指向的内存就没了。
                String subdir = file.name();
                file.close();
                listDir(fs, subdir.c_str(), levels - 1, client);
            }
        } else {
            grbl_sendf(CLIENT_ALL, "[FILE:%s|SIZE:%d]\r\n", file.name(), file.size());
        }
        file = root.openNextFile();
    }
}

boolean openFile(fs::FS& fs, const char* path) {
    // 先原子占用再开文件：调用方查完 Idle 到这里之间，网页任务
    // 可能已经占用 SD 在读/写，不能两边同时用。
    if (!sd_try_claim(SDState::BusyPrinting)) {
        return false;
    }
    if (!path || !path[0]) {
        set_sd_state(SDState::Idle);
        return false;
    }
    myFile = fs.open(path);
    if (!myFile || myFile.isDirectory()) {
        // 目录不是可打印文件：旧代码会把目录当文件打开成功，
        // 后续 readFileLine 读不到内容却占着 BusyPrinting。
        if (myFile) {
            myFile.close();
        }
        set_sd_state(SDState::Idle);
        //report_status_message(Error::FsFailedRead, CLIENT_SERIAL);
        return false;
    }
    SD_ready_next          = false;  // this will get set to true when Grbl issues "ok" message
    sd_current_line_number = 0;
    return true;
}

boolean closeFile() {
    if (!myFile) {
        return false;
    }
    SD_ready_next          = false;
    sd_current_line_number = 0;
    myFile.close();  // 状态还是 BusyPrinting 时关，别人抢不进来
    set_sd_state(SDState::Idle);
    SD.end();  // 若这时已被别人占用，end() 会自己放弃卸载，挂载保留
    return true;
}

/*
  read a line from the SD card
  strip whitespace
  strip comments per http://linuxcnc.org/docs/ja/html/gcode/overview.html#gcode:comments
  make uppercase
  return true if a line is
*/
boolean readFileLine(char* line, int maxlen) {
    if (!myFile) {
        report_status_message(Error::FsFailedRead, SD_client);
        return false;
    }
    sd_current_line_number += 1;
    int len = 0;
    while (myFile.available()) {
        if (len >= maxlen - 1) {
            // 超长行：明确报错停机，不能当 EOF 静默截断任务；
            // 预留 1 字节给结尾 \0 防越界写
            report_status_message(Error::FsFailedRead, SD_client);
            return false;
        }
        char c = myFile.read();
        if (c == '\n') {
            break;
        }
        line[len++] = c;
    }
    line[len] = '\0';
    return len || myFile.available();
}

// return a percentage complete 50.5 = 50.5%
float sd_report_perc_complete() {
    if (!myFile || myFile.size() == 0) {
        return 0.0;  // 空文件除零保护
    }
    return (float)myFile.position() / (float)myFile.size() * 100.0f;
}

uint32_t sd_get_current_line_number() {
    return sd_current_line_number;
}

SDState sd_state = SDState::Idle;

static char sd_mount_error[96] = "";

const char* sd_last_mount_error() {
    return sd_mount_error;
}

// ---- sdmmc 挂载层（FluidNC 同款路径）----
// IDF 3.2.3 的 sdspi 接口与 4.x 不同：引脚和 DMA 通道全在
// sdspi_slot_config_t 里，esp_vfs_fat_sdmmc_mount 内部依次做
// sdspi_host_init_slot（spi_bus_initialize + 引脚矩阵）-> 卡初始化
// （CMD0/CMD8/ACMD41，驱动自己压到 400kHz 走完再升速）-> FAT 挂载
// -> 注册 VFS /sd。每次 begin() 都是一套全新初始化，和 FluidNC 一样。
static sdmmc_card_t* sd_card    = NULL;
static bool          sd_mounted = false;
// 挂载/卸载进行中标志。网页处理跑在 clientCheckTask、$SD/Run 等
// 命令跑在主任务，两个核真并发：不互斥的话两边同时 begin()，
// 输的一方拿到 INVALID_STATE 后调 unmount 清理，会把赢家刚挂好
// 的卡卸掉，而 sd_mounted 还是 true，从此永远挂不回来。
// sd_mux 只保护这几个标志的查-改原子性，不在临界区里做挂载。
static volatile bool sd_mounting = false;
// 无卡/挂载失败负缓存：失败后 5 秒内 get_sd_state 直接报
// NotPresent，不再每次状态查询都跑 3 次 sdmmc 挂载尝试
// （网页 2 秒轮询时无卡会反复卡住几百毫秒）。插卡后最多等 5 秒。
static uint32_t sd_mount_fail_ms    = 0;
static bool     sd_mount_fail_valid = false;
static portMUX_TYPE  sd_mux      = portMUX_INITIALIZER_UNLOCKED;

bool sd_try_claim(SDState busy) {
    bool ok = false;
    portENTER_CRITICAL(&sd_mux);
    if (sd_state == SDState::Idle && sd_mounted && !sd_mounting) {
        sd_state = busy;
        ok       = true;
    }
    portEXIT_CRITICAL(&sd_mux);
    return ok;
}

SdMmcFS::SdMmcFS() : ::fs::FS(std::shared_ptr<::fs::FSImpl>(new VFSImpl())) {}

bool SdMmcFS::isMounted() {
    return sd_mounted;
}

bool SdMmcFS::begin() {
    portENTER_CRITICAL(&sd_mux);
    if (sd_mounted) {
        portEXIT_CRITICAL(&sd_mux);
        return true;
    }
    if (sd_mounting) {
        // 另一任务正在挂载/卸载：直接失败，调用方的重试会在它
        // 完成后拿到已挂载结果，绝不能并发进 esp_vfs_fat_sdmmc_mount。
        portEXIT_CRITICAL(&sd_mux);
        return false;
    }
    sd_mounting = true;
    portEXIT_CRITICAL(&sd_mux);
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = HSPI_HOST;
    host.max_freq_khz = GRBL_SPI_FREQ / 1000;  // 与 FluidNC 一致 1MHz

    sdspi_slot_config_t slot = SDSPI_SLOT_CONFIG_DEFAULT();
    slot.gpio_miso           = (gpio_num_t)GRBL_SPI_MISO;
    slot.gpio_mosi           = (gpio_num_t)GRBL_SPI_MOSI;
    slot.gpio_sck            = (gpio_num_t)GRBL_SPI_SCK;
    slot.gpio_cs             = (gpio_num_t)GRBL_SPI_SS;
    slot.gpio_cd             = SDSPI_SLOT_NO_CD;
    slot.gpio_wp             = SDSPI_SLOT_NO_WP;
    slot.dma_channel         = 1;

    esp_vfs_fat_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed     = false;  // 绝不格式化用户的卡
    // 同时打开的文件数上限。目录遍历每层占 1 个句柄、deleteRecursive
    // 类似，5 个只够两三层深；8 个每份 FIL 约几百字节，堆上可接受。
    mount_config.max_files                  = 8;
    // 只在 format_if_mount_failed 时才用得上，这里不格式化，无影响；
    // 128/256MB 老卡的 FAT12/16 由 f_mount 直接识别，不靠这个参数。
    mount_config.allocation_unit_size       = 0;

    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sd", &host, &slot, &mount_config, &sd_card);
    if (err != ESP_OK) {
        // IDF 3.2 的 mount 失败路径自己已做完整清理（host deinit、
        // 注销 VFS/diskio、free 并置空内部 s_card，核对过预编译库），
        // 所以重试不会 INVALID_STATE；这里再调 unmount 只是双保险，
        // 此时它只会回 INVALID_STATE，无副作用。
        esp_vfs_fat_sdmmc_unmount();
        sd_card = NULL;
        snprintf(sd_mount_error, sizeof(sd_mount_error),
                 "sdmmc mount failed: %s (0x%x)", esp_err_to_name(err), (unsigned)err);
        sd_mounting = false;
        return false;
    }
    _impl->mountpoint("/sd");
    sd_mounted          = true;
    sd_mount_fail_valid = false;
    sd_mount_error[0] = '\0';
    sd_mounting       = false;
    return true;
}

void SdMmcFS::end() {
    portENTER_CRITICAL(&sd_mux);
    if (!sd_mounted || sd_mounting ||
        (sd_state != SDState::Idle && sd_state != SDState::NotPresent)) {
        // 没挂载、正在挂载/卸载、或正被某任务占用（书写/上传/解析）
        // 时绝不卸载：卸掉正在用的卡会让对方手里的 File 指向已释放
        // 的 VFS 上下文。放弃卸载只是保留挂载，下次使用直接复用，
        // 没有副作用。占用检查与 sd_try_claim 共用同一把锁，所以
        // 不会出现"查完 Idle、卸载途中别人占用成功"的窗口。
        portEXIT_CRITICAL(&sd_mux);
        return;
    }
    sd_mounting = true;
    portEXIT_CRITICAL(&sd_mux);
    _impl->mountpoint(NULL);
    esp_vfs_fat_sdmmc_unmount();
    sd_card     = NULL;
    sd_mounted  = false;
    sd_mounting = false;
}

uint64_t SdMmcFS::cardSize() {
    if (!sd_mounted || sd_card == NULL) {
        return 0;
    }
    return (uint64_t)sd_card->csd.capacity * (uint64_t)sd_card->csd.sector_size;
}

// FATFS 驱动号由 esp_vfs_fat 动态分配（通常是 0），逐个试 f_getfree
static bool sd_fatfs_space(uint64_t* total, uint64_t* used) {
    for (int drv = 0; drv < 4; drv++) {
        char     path[4] = { (char)('0' + drv), ':', '\0', '\0' };
        FATFS*   fsinfo  = NULL;
        DWORD    fre_clust;
        if (f_getfree(path, &fre_clust, &fsinfo) == FR_OK && fsinfo != NULL) {
            uint64_t cluster_bytes = (uint64_t)fsinfo->csize * 512;
            DWORD    total_clust   = fsinfo->n_fatent - 2;
            if (fre_clust > total_clust) {
                fre_clust = total_clust;  // FAT 损坏时防无符号下溢出天文数字
            }
            *total = cluster_bytes * (uint64_t)total_clust;
            *used  = cluster_bytes * (uint64_t)(total_clust - fre_clust);
            return true;
        }
    }
    return false;
}

uint64_t SdMmcFS::totalBytes() {
    uint64_t total = 0, used = 0;
    if (!sd_mounted || !sd_fatfs_space(&total, &used)) {
        return 0;
    }
    return total;
}

uint64_t SdMmcFS::usedBytes() {
    uint64_t total = 0, used = 0;
    if (!sd_mounted || !sd_fatfs_space(&total, &used)) {
        return 0;
    }
    return used;
}

SdMmcFS SD;

SDState get_sd_state(bool refresh) {
    // 正被占用（书写/上传/解析/挂载中）时原样返回，CD 引脚也不
    // 能把 Busy 状态改成 NotPresent，否则占用方释放时状态全乱。
    if (sd_state != SDState::NotPresent && sd_state != SDState::Idle) {
        return sd_state;
    }
    if (SDCARD_DET_PIN != UNDEFINED_PIN) {
        if (digitalRead(SDCARD_DET_PIN) != SDCARD_DET_VAL && !sd_mounting) {
            if (SD.isMounted()) {
                SD.end();  // 卡已拔：卸掉旧挂载，插回后才能真重挂
            }
            sd_state = SDState::NotPresent;
            return sd_state;
        }
    }
    if (!refresh) {
        return sd_state;
    }
    // 原子决定谁来挂载：挂载期间状态占为 BusyParsing，另一任务
    // 进来直接看到 Busy 返回，不会并发 begin()，也不会把挂载方
    // 的结果状态（Idle/NotPresent）踩掉。旧写法只查 sd_mounting
    // 布尔量，查-改之间有窗口，两个核能同时穿过去。
    // 已挂载：先探活再报 Idle。没有 CD 引脚时拔卡不会有任何
    // 信号，旧代码 sd_mounted 永远 true、所有操作对着已拔的卡
    // 失败还报 mounted。探活 = 打开根目录，失败即失效挂载
    // （SD.end 卸载 VFS），并记负缓存，5 秒后才允许重挂。
    // 探活期间把状态占为 BusyParsing，防另一任务同时 claim
    // 后与探活并发碰卡；探活成功恢复 Idle。
    portENTER_CRITICAL(&sd_mux);
    if (sd_state == SDState::Idle && sd_mounted && !sd_mounting) {
        sd_state = SDState::BusyParsing;
        portEXIT_CRITICAL(&sd_mux);
        File root = SD.open("/");
        bool alive = root && root.isDirectory();
        if (root) {
            root.close();
        }
        if (alive) {
            sd_state = SDState::Idle;
            return SDState::Idle;  // 已挂载且活着，绝不卸载重挂
        }
        // 卡已拔/无响应：先置 NotPresent（SD.end 只允许 Idle/
        // NotPresent 时卸载），再卸载失效挂载。
        sd_state = SDState::NotPresent;
        SD.end();
        snprintf(sd_mount_error, sizeof(sd_mount_error), "SD card not responding (removed?)");
        sd_mount_fail_ms    = millis();
        sd_mount_fail_valid = true;
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD card lost: %s", sd_mount_error);
        return SDState::NotPresent;
    }
    if (sd_mounting) {
        portEXIT_CRITICAL(&sd_mux);
        return SDState::BusyParsing;  // 正在挂载/卸载，按忙处理
    }
    if (sd_state == SDState::Idle && sd_mounted) {
        // 挂载/卸载进行中但状态还是 Idle：按忙处理，不并发碰卡
        portEXIT_CRITICAL(&sd_mux);
        return SDState::BusyParsing;
    }
    // 负缓存：上次挂载失败 5 秒内直接报无卡，不重试挂载
    if (sd_mount_fail_valid && (uint32_t)(millis() - sd_mount_fail_ms) < 5000) {
        portEXIT_CRITICAL(&sd_mux);
        sd_state = SDState::NotPresent;
        return SDState::NotPresent;
    }
    sd_state = SDState::BusyParsing;
    portEXIT_CRITICAL(&sd_mux);

    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            delay(100);
        }
        if (SD.begin()) {
            sd_state = SDState::Idle;
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                           "SD card mounted: %llu MB (sdmmc, attempt %d, %lu Hz)",
                           SD.cardSize() / (1024ULL * 1024ULL), attempt + 1,
                           (unsigned long)GRBL_SPI_FREQ);
            return sd_state;
        }
    }
    sd_state            = SDState::NotPresent;
    sd_mount_fail_ms    = millis();  // 负缓存 5 秒，见上
    sd_mount_fail_valid = true;
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD mount failed: %s (CS=%d SCK=%d MISO=%d MOSI=%d)",
                   sd_mount_error, GRBL_SPI_SS, GRBL_SPI_SCK, GRBL_SPI_MISO, GRBL_SPI_MOSI);
    return sd_state;
}

SDState set_sd_state(SDState state) {
    sd_state = state;
    return sd_state;
}

void sd_get_current_filename(char* name) {
    // 调用方缓冲均为 char[50]（Protocol.cpp/Report.cpp），签名
    // 无长度参数，只能按 50 上界截断，防长文件名溢出。
    if (myFile && myFile.name()) {
        strncpy(name, myFile.name(), 49);
        name[49] = 0;
    } else {
        name[0] = 0;
    }
}
#endif  //ENABLE_SD_CARD
