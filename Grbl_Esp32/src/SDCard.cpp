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
#    include <driver/gpio.h>  // gpio_pullup_en：只开上拉，不动 IO_MUX 功能选择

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

// SD 独占 HSPI 总线，不用全局 SPI(VSPI)。
// 原因（C 思路）：全局 SPI 对象在 system_ini() 里 SPI.begin(16,15,21,22)
// 只在开机执行一次，引脚矩阵只挂一次；之后任何代码对这四个脚调
// pinMode()/ledcAttachPin() 都会把 IO_MUX 切回 GPIO，矩阵路由失效，
// 而 SPIClass::begin() 有 if(_spi) return; 守卫，永远不会重新挂矩阵。
// FluidNC 用 ESP-IDF sdmmc 驱动，每次挂载都重新配置 SPI host 与引脚，
// 所以同硬件同卡它能认、我们不能。修法照 FluidNC：SD 用独立总线，
// 每次挂载前 end()+begin() 把 SCK/MISO/MOSI 矩阵重新挂一遍。
static SPIClass sd_spi(HSPI);
static volatile bool sd_mounting = false;

// 原始 CMD0 探针：绕开 SD 库直接发 GO_IDLE_STATE，把 MISO 回读字节
// 打到串口。回 0x01 = 卡活着且 SPI 通路正常；全 0xFF = 卡没回话
// （供电/接线/时钟没到卡）；全 0x00 = MISO 被拉死。
static uint8_t sd_probe_cmd0(int cs_pin) {
    uint8_t resp[16];
    sd_spi.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
    digitalWrite(cs_pin, HIGH);
    for (int i = 0; i < 32; i++) {
        sd_spi.transfer(0xFF);  // CS 高 dummy clocks，规范 >=74 个
    }
    digitalWrite(cs_pin, LOW);
    const uint8_t cmd0[6] = { 0x40, 0x00, 0x00, 0x00, 0x00, 0x95 };
    for (int i = 0; i < 6; i++) {
        sd_spi.transfer(cmd0[i]);
    }
    uint8_t token = 0xFF;
    for (int i = 0; i < 16; i++) {
        resp[i] = sd_spi.transfer(0xFF);
        if (token == 0xFF && resp[i] != 0xFF) {
            token = resp[i];
        }
    }
    digitalWrite(cs_pin, HIGH);
    sd_spi.transfer(0xFF);
    sd_spi.endTransaction();
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                   "SD probe CMD0 resp: %02X %02X %02X %02X %02X %02X %02X %02X",
                   resp[0], resp[1], resp[2], resp[3], resp[4], resp[5], resp[6], resp[7]);
    return token;
}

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
    if (sd_state == SDState::Idle && SD.cardType() != CARD_NONE) {
        return sd_state;  // 已挂载绝不卸载重挂（上一轮修复保留）
    }
    if (sd_mounting) {
        return SDState::NotPresent;  // 并发请求直接返回，不互踩
    }
    sd_mounting = true;
    sd_state    = SDState::NotPresent;

    const int cs_pin = (GRBL_SPI_SS == -1) ? SS : GRBL_SPI_SS;
    const uint32_t freqs[] = { 400000, GRBL_SPI_FREQ, 400000 };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (SD.cardType() != CARD_NONE) {
            SD.end();
        }
        // 每次尝试都把总线拆了重建：end() 摘矩阵，begin() 按
        // SCK/MISO/MOSI 重新挂矩阵，任何先前 pinMode 的破坏都被覆盖。
        sd_spi.end();
        pinMode(cs_pin, OUTPUT);
        digitalWrite(cs_pin, HIGH);
        sd_spi.begin(GRBL_SPI_SCK, GRBL_SPI_MISO, GRBL_SPI_MOSI, cs_pin);
        if (GRBL_SPI_MISO != -1) {
            gpio_pullup_en((gpio_num_t)GRBL_SPI_MISO);  // 只置上拉位，不动 IO_MUX
        }
        delay(attempt == 0 ? 250 : 100);
        uint8_t probe = sd_probe_cmd0(cs_pin);
        if (probe != 0x01) {
            snprintf(sd_mount_error, sizeof(sd_mount_error),
                     "CMD0 probe no idle response (token 0x%02X)", probe);
            continue;  // 卡没回话就别进 SD 库，下一轮重建总线再探
        }
        if (SD.begin(cs_pin, sd_spi, freqs[attempt], "/sd", 2)) {
            if (SD.cardSize() > 0) {
                sd_state          = SDState::Idle;
                sd_mount_error[0] = '\0';
                sd_mounting       = false;
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                               "SD card mounted: %llu MB (attempt %d, %lu Hz, HSPI)",
                               SD.cardSize() / (1024ULL * 1024ULL), attempt + 1,
                               (unsigned long)freqs[attempt]);
                return sd_state;
            }
            snprintf(sd_mount_error, sizeof(sd_mount_error),
                     "card responds but size is 0 (format?)");
        } else {
            snprintf(sd_mount_error, sizeof(sd_mount_error),
                     "SD.begin failed after CMD0 ok (attempt %d)", attempt + 1);
        }
    }
    sd_mounting = false;
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD mount failed: %s (CS=%d SCK=%d MISO=%d MOSI=%d)",
                   sd_mount_error, cs_pin, GRBL_SPI_SCK, GRBL_SPI_MISO, GRBL_SPI_MOSI);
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
