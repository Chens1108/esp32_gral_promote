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
                listDir(fs, file.name(), levels - 1, client);
            }
        } else {
            grbl_sendf(CLIENT_ALL, "[FILE:%s|SIZE:%d]\r\n", file.name(), file.size());
        }
        file = root.openNextFile();
    }
}

boolean openFile(fs::FS& fs, const char* path) {
    myFile = fs.open(path);
    if (!myFile) {
        //report_status_message(Error::FsFailedRead, CLIENT_SERIAL);
        return false;
    }
    set_sd_state(SDState::BusyPrinting);
    SD_ready_next          = false;  // this will get set to true when Grbl issues "ok" message
    sd_current_line_number = 0;
    return true;
}

boolean closeFile() {
    if (!myFile) {
        return false;
    }
    set_sd_state(SDState::Idle);
    SD_ready_next          = false;
    sd_current_line_number = 0;
    myFile.close();
    SD.end();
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
    if (!myFile) {
        return 0.0;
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
static volatile bool sd_mounting = false;

SdMmcFS::SdMmcFS() : ::fs::FS(std::shared_ptr<::fs::FSImpl>(new VFSImpl())) {}

bool SdMmcFS::isMounted() {
    return sd_mounted;
}

bool SdMmcFS::begin() {
    if (sd_mounted) {
        return true;
    }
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
    mount_config.max_files                  = 5;
    mount_config.allocation_unit_size       = 0;

    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sd", &host, &slot, &mount_config, &sd_card);
    if (err != ESP_OK) {
        // 失败后清掉半成品注册状态，否则下次 mount 报 INVALID_STATE
        esp_vfs_fat_sdmmc_unmount();
        sd_card = NULL;
        snprintf(sd_mount_error, sizeof(sd_mount_error),
                 "sdmmc mount failed: %s (0x%x)", esp_err_to_name(err), (unsigned)err);
        return false;
    }
    _impl->mountpoint("/sd");
    sd_mounted        = true;
    sd_mount_error[0] = '\0';
    return true;
}

void SdMmcFS::end() {
    if (!sd_mounted) {
        return;
    }
    _impl->mountpoint(NULL);
    esp_vfs_fat_sdmmc_unmount();
    sd_card    = NULL;
    sd_mounted = false;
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
            *total                 = cluster_bytes * (uint64_t)(fsinfo->n_fatent - 2);
            *used                  = cluster_bytes * (uint64_t)(fsinfo->n_fatent - 2 - fre_clust);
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
    if (SDCARD_DET_PIN != UNDEFINED_PIN) {
        if (digitalRead(SDCARD_DET_PIN) != SDCARD_DET_VAL) {
            sd_state = SDState::NotPresent;
            return sd_state;
        }
    }
    if (!((sd_state == SDState::NotPresent) || (sd_state == SDState::Idle))) {
        return sd_state;
    }
    if (!refresh) {
        return sd_state;
    }
    if (sd_state == SDState::Idle && SD.isMounted()) {
        return sd_state;  // 已挂载绝不卸载重挂
    }
    if (sd_mounting) {
        return SDState::NotPresent;  // 并发请求直接返回，不互踩
    }
    sd_mounting = true;
    sd_state    = SDState::NotPresent;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            delay(100);
        }
        if (SD.begin()) {
            sd_state    = SDState::Idle;
            sd_mounting = false;
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                           "SD card mounted: %llu MB (sdmmc, attempt %d, %lu Hz)",
                           SD.cardSize() / (1024ULL * 1024ULL), attempt + 1,
                           (unsigned long)GRBL_SPI_FREQ);
            return sd_state;
        }
    }
    sd_mounting = false;
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD mount failed: %s (CS=%d SCK=%d MISO=%d MOSI=%d)",
                   sd_mount_error, GRBL_SPI_SS, GRBL_SPI_SCK, GRBL_SPI_MISO, GRBL_SPI_MOSI);
    return sd_state;
}

SDState set_sd_state(SDState state) {
    sd_state = state;
    return sd_state;
}

void sd_get_current_filename(char* name) {
    if (myFile) {
        strcpy(name, myFile.name());
    } else {
        name[0] = 0;
    }
}
#endif  //ENABLE_SD_CARD
