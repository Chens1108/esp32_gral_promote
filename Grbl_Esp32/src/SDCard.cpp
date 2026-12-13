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

SDState get_sd_state(bool refresh) {
    if (SDCARD_DET_PIN != UNDEFINED_PIN) {
        if (digitalRead(SDCARD_DET_PIN) != SDCARD_DET_VAL) {
            sd_state = SDState::NotPresent;
            return sd_state;
            //no need to go further if SD detect is not correct
        }
    }

    //if busy doing something return state
    if (!((sd_state == SDState::NotPresent) || (sd_state == SDState::Idle))) {
        return sd_state;
    }
    if (!refresh) {
        return sd_state;  //to avoid refresh=true + busy to reset SD and waste time
    }
    // 已挂载且空闲：直接返回，绝不卸载重挂。旧逻辑 Idle+refresh
    // 每次都走 SD.end()+SD.begin()，网页轮询 /fontdata/status、
    // SD 列表时会反复卸载/重挂，并发请求互相踩（一个在挂、一个
    // SD.end()），老卡重挂成功率低，表现为永远挂不上。
    if (sd_state == SDState::Idle && SD.cardType() != CARD_NONE) {
        return sd_state;
    }

    //SD is idle or not detected, let see if still the case
    sd_state = SDState::NotPresent;
    // Mount with retries. 硬件上 CS/MOSI/MISO 已有 10k 上拉到 3V3，
    // 不需要再开内部上拉；更不能对 MISO 调 pinMode()——那会重写
    // IO_MUX 功能选择（MCU_SEL=GPIO），干扰 SPI 外设引脚配置。
    // 真要开内部上拉只能用 gpio_pullup_en() 只置上拉位。
    // 老 SDSC 卡上电/重挂需要更长稳定时间 + CS 高电平 dummy
    // clocks（规范至少 74 个时钟 = 10 字节，这里给 32 字节），
    // 首次尝试就降到 400kHz（SD 规范初始化时钟 100~400kHz）。
    const int cs_pin = (GRBL_SPI_SS == -1) ? SS : GRBL_SPI_SS;
    if (GRBL_SPI_MISO != -1) {
        gpio_pullup_en((gpio_num_t)GRBL_SPI_MISO);
    }
    pinMode(cs_pin, OUTPUT);
    digitalWrite(cs_pin, HIGH);
    const uint32_t freqs[] = { 400000, GRBL_SPI_FREQ, 400000 };
    for (int attempt = 0; attempt < 3; attempt++) {
        if (SD.cardType() != CARD_NONE) {
            SD.end();
        }
        digitalWrite(cs_pin, HIGH);
        delay(attempt == 0 ? 250 : 100);
        SPI.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
        for (int i = 0; i < 32; i++) {
            SPI.transfer(0xFF);
        }
        SPI.endTransaction();
        if (SD.begin(cs_pin, SPI, freqs[attempt], "/sd", 2)) {
            if (SD.cardSize() > 0) {
                sd_state            = SDState::Idle;
                sd_mount_error[0]   = '\0';
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                               "SD card mounted: %llu MB (attempt %d, %lu Hz)",
                               SD.cardSize() / (1024ULL * 1024ULL), attempt + 1,
                               (unsigned long)freqs[attempt]);
                return sd_state;
            }
            snprintf(sd_mount_error, sizeof(sd_mount_error),
                     "card responds but size is 0 (format?)");
        } else {
            snprintf(sd_mount_error, sizeof(sd_mount_error),
                     "SD.begin failed after %d attempts (no card, wiring, or format)",
                     attempt + 1);
        }
    }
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
