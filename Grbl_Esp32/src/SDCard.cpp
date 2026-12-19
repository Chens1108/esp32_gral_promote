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
#    include <sdmmc_cmd.h>          // sdmmc_read_sectors 探活直读扇区
#    include <esp_vfs_fat.h>
#    include <esp_err.h>
#    include <vfs_api.h>            // Arduino FS 的 VFSImpl，文件层复用
#    include <ff.h>  // f_getfree 算总/已用空间（IDF 3.2 无 statvfs）

File                       myFile;
bool                       SD_ready_next = false;
bool                       sd_show_mode  = false;  // Grbl has processed a line and is waiting for another
volatile bool              sd_executing_line = false;  // 见 SDCard.h：report 的 SD 副作用只认它
uint8_t                    SD_client     = CLIENT_SERIAL;
WebUI::AuthenticationLevel SD_auth_level = WebUI::AuthenticationLevel::LEVEL_GUEST;
uint32_t                   sd_current_line_number;     // stores the most recent line number read from the SD
static char                comment[LINE_BUFFER_SIZE];  // Line to be executed. Zero-terminated.
extern volatile SDState    sd_state;  // 定义在文件后部，closeFile 需提前引用

// attempt to mount the SD card
/*bool sd_mount()
{
  if(!SD.begin()) {
    report_status_message(Error::FsFailedMount, CLIENT_SERIAL);
    return false;
  }
  return true;
}*/

// 路径校验：反斜杠/控制字符/独立的 ".." 或 "." 段一律拒绝。
// VFS 层是 mountpoint+path 直接拼接（/sd + /../x），FatFs 虽然
// 把根目录的 .. 当根目录，但不依赖这一层行为做安全边界。
bool sd_path_bad(const char* path) {
    if (!path || !path[0]) {
        return true;
    }
    const char* seg = path;
    for (const char* p = path;; p++) {
        uint8_t c = (uint8_t)*p;
        if (c && (c < 0x20 || c == 0x7f || c == '\\')) {
            return true;
        }
        if (c == '/' || c == '\0') {
            size_t len = (size_t)(p - seg);
            if ((len == 1 && seg[0] == '.') || (len == 2 && seg[0] == '.' && seg[1] == '.')) {
                return true;
            }
            // FatFs 会剥掉段尾的 '.'/空格："fonts./x"、"fonts /x"
            // 实际打开的是 fonts/x，别名绕过字体目录保护，一律拒绝
            if (len > 0 && (seg[len - 1] == '.' || seg[len - 1] == ' ')) {
                return true;
            }
            if (c == '\0') {
                return false;
            }
            seg = p + 1;
        }
    }
}

// 离线书写逐行读的 4KB 缓冲：旧实现 myFile.read() 逐字节读，
// 每字节一次 VFS/fread 调用，一行 G-code 几十次系统调用；
// 现在一次 fread 4KB（8 个扇区）供几百行用。只在主任务
// （Protocol/WebSettings 的 readFileLine）使用，无并发。
static uint8_t sd_line_buf[1024];  // 4KB->1KB BSS 让堆，G-code 读调用增至 4 倍仍远胜逐字节
static size_t  sd_line_pos   = 0;  // 缓冲内下一个未读字节
static size_t  sd_line_len   = 0;  // 缓冲内有效字节数
static size_t  sd_file_size  = 0;  // openFile 时缓存，免每 4KB 查 size()
static bool    sd_line_eof   = false;
static bool    sd_line_error = false;
static size_t  sd_line_file_pos = 0;  // 已预读到的文件偏移，免每 1KB 调 position() 走 VFS
static void    sd_line_reset() {
    sd_line_pos   = 0;
    sd_line_len   = 0;
    sd_file_size  = 0;
    sd_line_eof   = false;
    sd_line_error = false;
    sd_line_file_pos = 0;
}

static void listDirBudget(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client, int& budget) {
    File root = fs.open(dirname);
    if (!root) {
        report_status_message(Error::FsFailedOpenDir, client);
        return;
    }
    if (!root.isDirectory()) {
        root.close();
        report_status_message(Error::FsDirNotFound, client);
        return;
    }
    File file = root.openNextFile();
    while (file) {
        if (budget-- <= 0) {
            file.close();
            if (budget == -1) {  // report once, not per ancestor level
                grbl_sendf(CLIENT_ALL, "[MSG:SD list truncated]\r\n");
            }
            break;
        }
        if (file.isDirectory()) {
            grbl_sendf(CLIENT_ALL, "[DIR:%s]\r\n", file.name());
            if (levels) {
                // 先关掉 entry 再递归：max_files 有限，每层多占一个
                // 打开句柄，目录深一点就 open 失败。名字先拷出来，
                // close 后 file.name() 指向的内存就没了。
                String subdir = file.name();
                file.close();
                if (!sd_path_bad(subdir.c_str())) {
                    listDirBudget(fs, subdir.c_str(), levels - 1, client, budget);
                }
            } else {
                file.close();
            }
        } else {
            // size() 是 size_t，旧 %d 在 >2GB 文件上是未定义行为
            grbl_sendf(CLIENT_ALL, "[FILE:%s|SIZE:%lu]\r\n", file.name(),
                       (unsigned long)file.size());
            file.close();
        }
        file = root.openNextFile();
    }
    root.close();
}

void listDir(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client) {
    if (sd_path_bad(dirname)) {
        report_status_message(Error::FsFailedOpenDir, client);
        return;
    }
    // 每层递归占 1 个目录句柄（levels=5 时最深 6 层 root
    // 同时打开），max_files=8；钳到 5 层留 2 个句柄余量给
    // 其他打开文件（书写/网页读），旧钳 6 只剩 1 个。
    if (levels > 5) {
        levels = 5;
    }
    int budget = 1024;
    listDirBudget(fs, dirname, levels, client, budget);
}

// BusyPrinting 占用是不是 openFile 这边拿的。closeFile 靠它
// 判断"释放的是不是自己那份"：只看 sd_state 不够，占用被
// 释放后别人重新 claim 成别的 Busy 状态时，旧 closeFile 无
// 条件 set Idle 会把别人的占用踩掉、放第三个任务进来并发碰卡。
static bool sd_print_claim_owned = false;

// 状态报告在 core0 读、文件在 core1 读/关：报告只许读这两份
// 静态缓存，不许碰 myFile（name() 是裸指针，关文件即释放，
// 跨核 strncpy 是 use-after-free；(bool)myFile 同理读共享对象）
static volatile bool sd_file_is_open = false;
static char          sd_current_filename[50] = "";

boolean openFile(fs::FS& fs, const char* path) {
    // 先原子占用再开文件：调用方查完 Idle 到这里之间，网页任务
    // 可能已经占用 SD 在读/写，不能两边同时用。
    if (!sd_try_claim(SDState::BusyPrinting)) {
        return false;
    }
    sd_print_claim_owned = true;
    if (sd_path_bad(path)) {
        sd_print_claim_owned = false;
        sd_release_claim(SDState::BusyPrinting);
        return false;
    }
    myFile = fs.open(path);
    if (!myFile || myFile.isDirectory()) {
        // 目录不是可打印文件：旧代码会把目录当文件打开成功，
        // 后续 readFileLine 读不到内容却占着 BusyPrinting。
        if (myFile) {
            myFile.close();
        }
        sd_print_claim_owned = false;
        sd_release_claim(SDState::BusyPrinting);
        //report_status_message(Error::FsFailedRead, CLIENT_SERIAL);
        return false;
    }
    SD_ready_next          = false;  // this will get set to true when Grbl issues "ok" message
    sd_current_line_number = 0;
    sd_line_reset();
    sd_file_size = myFile.size();
    strncpy(sd_current_filename, myFile.name() ? myFile.name() : "", 49);
    sd_current_filename[49] = 0;
    sd_file_is_open         = true;
    return true;
}

boolean closeFile() {
    if (!sd_print_claim_owned && !myFile) {
        // 已关过也要清 SD_ready_next：旧写法直接 return，
        // ready_next 残留 true 时 Protocol 每轮调 readFileLine，
        // !myFile 每轮报 error:61 刷屏（停止后刷屏元凶）
        SD_ready_next = false;
        return false;  // 没占过/已关过：别人的占用绝不碰
    }
    bool owned             = sd_print_claim_owned;
    sd_print_claim_owned   = false;
    sd_file_is_open        = false;
    sd_current_filename[0] = 0;
    sd_show_mode           = false;
    SD_ready_next          = false;
    sd_current_line_number = 0;
    sd_line_reset();
    if (myFile) {
        myFile.close();
    }
    // 只释放自己那份占用，且仅当状态仍是 BusyPrinting（原子
    // 查-改，见 sd_release_claim）。句柄已失效但占用还在时
    // 同样走这里释放，不会永久忙；占用已被释放、状态变成
    // 别人的 BusyUploading/BusyParsing/BusyReading 或
    // Idle/NotPresent 时不踩，别人继续独占。
    if (owned) {
        sd_release_claim(SDState::BusyPrinting);
    }
    // 不卸载：保持挂载，下次访问免重挂（见 SDCard.h end() 说明）。
    // 拔卡由 get_sd_state 探活发现后真卸载。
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
    if (sd_line_error) {
        SD_ready_next = false;
        return false;  // 已报错停机，不重复刷错误
    }
    if (!line || maxlen < 2) {
        sd_line_error = true;
        SD_ready_next = false;
        report_status_message(Error::FsFailedRead, SD_client);
        return false;
    }
    if (!myFile) {
        // 停止/复位已关文件后被残留 ready_next 调进来：
        // 不是读错误，静默结束，绝不每轮报 error:61 刷屏
        SD_ready_next = false;
        return false;
    }
    sd_current_line_number += 1;
    int len = 0;
    while (true) {
        if (sd_line_pos >= sd_line_len) {
            if (sd_line_eof) {
                break;
            }
            // 按剩余大小读，区分真 EOF 与读错误：旧逐字节版
            // read() 出错返回 -1 被当成 0xFF 字符塞进 G-code，
            // 直到行长上限才停。现在剩余 >0 却读到 <=0 即报错。
            size_t pos  = sd_line_file_pos;
            size_t size = sd_file_size;
            if (pos >= size) {
                sd_line_eof = true;
                break;
            }
            size_t want = size - pos;
            if (want > sizeof(sd_line_buf)) {
                want = sizeof(sd_line_buf);
            }
            int v = myFile.read(sd_line_buf, want);
            if (v <= 0) {
                sd_line_error = true;
                line[len]     = '\0';
                report_status_message(Error::FsFailedRead, SD_client);
                return false;
            }
            sd_line_pos = 0;
            sd_line_len = (size_t)v;
            sd_line_file_pos += (size_t)v;
        }
        char c = (char)sd_line_buf[sd_line_pos++];
        if (c == '\0') {
            // 二进制文件误当 G-code 跑：NUL 会让 execute_line
            // 静默截断本行剩余部分，宁可明确报错停机。
            sd_line_error = true;
            line[len]     = '\0';
            report_status_message(Error::FsFailedRead, SD_client);
            return false;
        }
        if (c == '\n') {
            line[len] = '\0';
            return true;  // 空行也返回 true（len=0），与旧语义一致
        }
        if (len >= maxlen - 1) {
            // 超长行：明确报错停机，不能当 EOF 静默截断任务；
            // 预留 1 字节给结尾 \0 防越界写
            sd_line_error = true;
            line[len]     = '\0';
            report_status_message(Error::FsFailedRead, SD_client);
            return false;
        }
        line[len++] = c;
    }
    line[len] = '\0';
    if (len == 0 && sd_current_line_number > 0) {
        sd_current_line_number--;  // EOF-empty call is not a new line
    }
    return len > 0;  // 最后一行无换行符时返回该行，下次返回 false
}

// return a percentage complete 50.5 = 50.5%
float sd_report_perc_complete() {
    if (!sd_file_is_open || sd_file_size == 0) {
        return 0.0;  // 空文件除零保护
    }
    // position() 是预读到的位置，减去缓冲里还没消费的字节
    size_t buffered = sd_line_len - sd_line_pos;
    size_t pos      = sd_line_file_pos;
    pos             = pos > buffered ? pos - buffered : 0;
    float perc      = (float)pos / (float)sd_file_size * 100.0f;
    return perc > 100.0f ? 100.0f : perc;
}

uint32_t sd_get_current_line_number() {
    return sd_current_line_number;
}

// volatile：主任务与网页任务分处两核，状态/挂载标志跨核读写，
// 不加 volatile 编译器可能把旧值缓存在寄存器里长期看不到更新。
volatile SDState sd_state = SDState::Idle;

static char      sd_mount_error[96] = "";
static esp_err_t sd_last_mount_err  = ESP_OK;  // 阶梯据此判断无卡早退

static portMUX_TYPE sd_err_mux = portMUX_INITIALIZER_UNLOCKED;
static void sd_publish_mount_error(const char* msg) {
    portENTER_CRITICAL(&sd_err_mux);
    strlcpy(sd_mount_error, msg ? msg : "", sizeof(sd_mount_error));
    portEXIT_CRITICAL(&sd_err_mux);
}
void sd_last_mount_error_copy(char* out, size_t cap) {
    if (!out || cap == 0) return;
    portENTER_CRITICAL(&sd_err_mux);
    strlcpy(out, sd_mount_error, cap);
    portEXIT_CRITICAL(&sd_err_mux);
}

// ---- sdmmc 挂载层（FluidNC 同款路径）----
// IDF 3.2.3 的 sdspi 接口与 4.x 不同：引脚和 DMA 通道全在
// sdspi_slot_config_t 里，esp_vfs_fat_sdmmc_mount 内部依次做
// sdspi_host_init_slot（spi_bus_initialize + 引脚矩阵）-> 卡初始化
// （CMD0/CMD8/ACMD41，驱动自己压到 400kHz 走完再升速）-> FAT 挂载
// -> 注册 VFS /sd。每次 begin() 都是一套全新初始化，和 FluidNC 一样。
static sdmmc_card_t* sd_card             = NULL;
static volatile bool sd_mounted          = false;
// 挂载代次与卡身份，见 SDCard.h sd_card_generation/sd_card_id。
static volatile uint32_t sd_card_gen    = 0;
static volatile uint32_t sd_card_id_val = 0;
// 挂载/卸载进行中标志。网页处理跑在 clientCheckTask、$SD/Run 等
// 命令跑在主任务，两个核真并发：不互斥的话两边同时 begin()，
// 输的一方拿到 INVALID_STATE 后调 unmount 清理，会把赢家刚挂好
// 的卡卸掉，而 sd_mounted 还是 true，从此永远挂不回来。
// sd_mux 只保护这几个标志的查-改原子性，不在临界区里做挂载。
static volatile bool sd_mounting = false;
// 无卡/挂载失败负缓存：失败后短时间内 get_sd_state 直接报
// NotPresent，避免无卡时每次查询都跑完整挂载阶梯。旧值 5 秒
// 太长：用户手动重扫落在窗口内会拿到假的"无卡"且网页还会
// 缓存这个结果，看起来就是"扫几次才识别"。1.5 秒足够防风暴
// （无卡时 CMD0 无应答、阶梯本身失败很快），插卡后最多等 1.5 秒。
static uint32_t sd_mount_fail_ms    = 0;
static bool     sd_mount_fail_valid = false;
static portMUX_TYPE  sd_mux      = portMUX_INITIALIZER_UNLOCKED;
// 上次挂载成功用的频率（kHz），下次优先用它，免得每次都从
// 高频试起、白白失败一轮。0 = 还没成功过。
static uint32_t sd_last_good_freq_khz = 0;
static uint32_t sd_mounted_freq_khz   = 0;
// 探活失败时正在用的频率：该频率下数据通路已实际断过一次，
// 立即重挂时从低一档起步，不要又在同一频率挂上、过一会儿
// 再断，循环"经常断开"。挂载成功后清零；重启后 last_good
// 本来就清零，会重新从最高频试。
static uint32_t sd_suspect_freq_khz = 0;
// 最近一次探活/挂载成功时刻。get_sd_state 每次被调用都打开
// 根目录探活的话，网页连发几个接口就要重复读目录；1.5 秒内
// 刚确认过活着就跳过探活（拔卡最多晚 1.5 秒发现，可接受）。
static uint32_t sd_last_ok_ms    = 0;
static bool     sd_last_ok_valid = false;  // millis()==0/回绕时不能拿 0 当哨兵
// 容量缓存：f_getfree 在 FSINFO 失效时要扫整张 FAT（老卡可达
// 上百 KB、1MHz 下秒级），而 totalBytes/usedBytes 旧代码各扫
// 一遍。合并成一次计算并缓存 15 秒，上传释放占用时失效。
// 挂载预留块：esp_vfs_fat_sdmmc_mount 要连着分配 SPI DMA
// 缓冲/sdmmc_card/FATFS/VFS 文件表（max_files=12），开机
// 首挂时堆还整没问题；首挂因 CRC/超时失败后，预扫描预分
// 配+网页已把堆占满，热插拔重试挂载直接 ESP_ERR_NO_MEM
// (0x101)，卡再也挂不回来（实测）。开机早期先占一块连续
// 内存保底：begin_at 真挂载前释放给挂载用，挂载失败/卸载
// 后立刻重新占回，期间网页/扫描的分配吃不掉这块。挂载成
// 功则预留已被挂载分配消费、不再占回（占回只会挤运行期
// 堆），卸载时挂载内存释放后再占回给下次挂载。
static const size_t SD_MOUNT_RESERVE_BYTES = 16384;
static void*        sd_mount_reserve       = NULL;
static void sd_mount_reserve_hold() {
    if (!sd_mount_reserve) {
        sd_mount_reserve = malloc(SD_MOUNT_RESERVE_BYTES);
        if (!sd_mount_reserve) {
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD mount reserve alloc failed");
        }
    }
}
static void sd_mount_reserve_release() {
    free(sd_mount_reserve);
    sd_mount_reserve = NULL;
}
static uint64_t sd_space_total    = 0;
static uint64_t sd_space_used     = 0;
static uint32_t sd_space_ms       = 0;
static bool     sd_space_valid    = false;

// 挂载前引脚预备。IDF 3.2 的 sdspi 驱动不做 SD 规范要求的
// 上电序列（CS/MOSI 拉高、发 >=74 个时钟再 CMD0），FluidNC
// 用的新版 IDF 驱动做了，这就是同硬件 FluidNC 能认、本固件
// 时认时不认的主要差别。卡座若没上拉电阻，MISO 浮空也会让
// CMD0 应答不可靠，所以这里一并开内部上拉。
// 每次挂载尝试前都做：上次失败可能把卡留在半截事务里，
// CS 拉高 + 一串时钟能让卡回到空闲态再重新 CMD0。
static void sd_prepare_pins() {
    const gpio_num_t miso = (gpio_num_t)GRBL_SPI_MISO;
    const gpio_num_t mosi = (gpio_num_t)GRBL_SPI_MOSI;
    const gpio_num_t sck  = (gpio_num_t)GRBL_SPI_SCK;
    const gpio_num_t cs   = (gpio_num_t)GRBL_SPI_SS;
    // 先断开 GPIO 矩阵（上次挂载/卸载后引脚可能还连着 SPI
    // 外设，不 reset 的话 gpio_set_level 驱动不到焊盘）。
    // CS 先配成输出高电平再动其他脚：reset 后引脚是输入浮空，
    // 先 reset 全部再逐个配的话，CS 浮空期间卡可能被误选，
    // 后面的 dummy clocks 就打进半截事务里。
    gpio_reset_pin(cs);
    gpio_set_direction(cs, GPIO_MODE_OUTPUT);
    gpio_set_pull_mode(cs, GPIO_PULLUP_ONLY);
    gpio_set_level(cs, 1);  // 不选中
    gpio_reset_pin(miso);
    gpio_reset_pin(mosi);
    gpio_reset_pin(sck);
    gpio_set_direction(miso, GPIO_MODE_INPUT);
    gpio_set_pull_mode(miso, GPIO_PULLUP_ONLY);
    gpio_set_direction(mosi, GPIO_MODE_OUTPUT);
    gpio_set_pull_mode(mosi, GPIO_PULLUP_ONLY);
    gpio_set_direction(sck, GPIO_MODE_OUTPUT);
    gpio_set_pull_mode(sck, GPIO_PULLDOWN_ONLY);  // SPI mode0 时钟空闲低
    gpio_set_level(mosi, 1);  // 规范要求 dummy clocks 期间 MOSI 高
    gpio_set_level(sck, 0);
    // 96 个 dummy clocks（约 250kHz），覆盖规范的 >=74 个。
    for (int i = 0; i < 96; i++) {
        gpio_set_level(sck, 1);
        delayMicroseconds(2);
        gpio_set_level(sck, 0);
        delayMicroseconds(2);
    }
    delay(1);  // 给卡一点稳定时间再进 CMD0
}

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

// 原子地"状态还是我占的那个 Busy 才释放回 Idle"：占用已
// 被释放并被别人重新 claim 时状态对不上，不踩别人的占用。
// 分开查 sd_state 再赋值中间有窗口，必须同一临界区查-改。
bool sd_release_claim(SDState expected) {
    if (expected == SDState::Idle || expected == SDState::NotPresent) {
        return false;  // 没占着还释放：不把 NotPresent 踩成 Idle 假装有卡
    }
    bool ok = false;
    portENTER_CRITICAL(&sd_mux);
    if (sd_state == expected) {
        // 容量失效必须在置 Idle 前、同一临界区内：否则
        // 另一任务立刻 claim 并读到旧容量缓存
        if (expected == SDState::BusyUploading) sd_space_valid = false;
        sd_state = SDState::Idle;
        ok       = true;
    }
    portEXIT_CRITICAL(&sd_mux);
    // 释放时故意不刷新探活时刻：这里不知道刚才的操作是成功
    // 还是因卡断开失败。无条件刷新会让失效挂载永远轮不到
    // 探活卸载重挂；探活时刻只由真探活/挂载成功刷新。
    return ok;
}

uint32_t sd_card_generation() {
    return sd_card_gen;
}

uint32_t sd_card_id() {
    return sd_mounted ? sd_card_id_val : 0;
}

// CID+容量哈希出卡身份。压到 31 位：字数缓存落盘用十进制
// 文本、读回走 String::toInt()（有符号 32 位），超了会溢出。
static uint32_t sd_compute_card_id(const sdmmc_card_t* card) {
    uint32_t hash = 2166136261u;
    auto     mix  = [&hash](uint32_t v) {
        for (int i = 0; i < 4; i++) {
            hash = (hash ^ (v & 0xff)) * 16777619u;
            v >>= 8;
        }
    };
    mix((uint32_t)card->cid.mfg_id);
    mix((uint32_t)card->cid.oem_id);
    for (int i = 0; i < 8; i++) {  // name[8] 不保证 NUL 结尾
        hash = (hash ^ (uint8_t)card->cid.name[i]) * 16777619u;
    }
    mix((uint32_t)card->cid.revision);
    mix((uint32_t)card->cid.serial);
    mix((uint32_t)card->cid.date);
    mix((uint32_t)card->csd.capacity);
    mix((uint32_t)card->csd.sector_size);
    hash &= 0x7fffffffu;
    return hash ? hash : 1;
}

SdMmcFS::SdMmcFS() : ::fs::FS(std::shared_ptr<::fs::FSImpl>(new VFSImpl())) {}

bool SdMmcFS::isMounted() {
    return sd_mounted;
}

uint32_t SdMmcFS::mountedFreqKhz() {
    return sd_mounted ? sd_mounted_freq_khz : 0;
}

// 挂载后读校验：mount 成功只说明 CMD0/ACMD41（400kHz 初始化
// 阶段）通了，升到目标频率后数据传输可能因信号完整性出错，
// 表现为"识别成功但文件/字体读不出"。这里在目标频率下把根
// 目录列两遍比对条目数与名字哈希，再把根目录第一个文件读
// 两遍比对内容，不一致就判该频率不可用、由调用方降频重试。
// 空卡（根目录无条目）视为校验通过。
static bool sd_verify_mounted(bool file_required) {
    String   cand[3];
    uint32_t candSize[3] = {0,0,0};
    int candCount = 0;
    uint32_t prevCount = 0;
    uint32_t prevHash  = 0;
    for (int pass = 0; pass < 2; pass++) {
        File root = SD.open("/");
        if (!root || !root.isDirectory()) {
            if (root) {
                root.close();
            }
            return false;
        }
        uint32_t count = 0;
        uint32_t hash  = 5381;
        File     entry = root.openNextFile();
        while (entry && count < 64) {
            const char* name = entry.name();
            if (name) {
                for (const char* p = name; *p; p++) {
                    hash = hash * 33 + (uint8_t)*p;
                }
                if (pass == 0 && !entry.isDirectory() && entry.size() > 0 &&
                    candCount < 3) {
                    // 只收前 3 个候选：旧写法满了还往 cand[2] 写，
                    // 第 3 个候选被后面每个文件覆盖，实际验的
                    // 是第 1、2 个加最后一个，中间文件从没验过
                    cand[candCount]     = name;
                    candSize[candCount] = entry.size();
                    candCount++;
                }
            }
            count++;
            entry.close();
            entry = root.openNextFile();
        }
        if (entry) {
            entry.close();
        }
        root.close();
        if (pass == 0) {
            prevCount = count;
            prevHash  = hash;
        } else if (count != prevCount || hash != prevHash) {
            return false;
        }
    }
    if (candCount == 0 && file_required) {
        // Card layout is fonts/<lib>/... + gcode/...: root usually has
        // only directories, so root-only candidates verified nothing but
        // directory names. Drill one level for a real data file.
        const char* drill[2] = { "/fonts", "/gcode" };
        for (int d = 0; d < 2 && candCount < 3; d++) {
            File dir = SD.open(drill[d]);
            if (!dir || !dir.isDirectory()) { if (dir) dir.close(); continue; }
            File e = dir.openNextFile();
            while (e && candCount < 3) {
                String p = e.name();
                if (p.length() && p[0] != '/') p = String(drill[d]) + "/" + p;
                if (!e.isDirectory() && e.size() > 0) {
                    cand[candCount] = p; candSize[candCount] = e.size(); candCount++;
                } else if (e.isDirectory() && d == 0) {
                    File sub = SD.open(p);
                    if (sub && sub.isDirectory()) {
                        File se = sub.openNextFile();
                        while (se && candCount < 3) {
                            String sp = se.name();
                            if (sp.length() && sp[0] != '/') sp = p + "/" + sp;
                            if (!se.isDirectory() && se.size() > 0) {
                                cand[candCount] = sp; candSize[candCount] = se.size(); candCount++;
                            }
                            se.close(); se = sub.openNextFile();
                        }
                    }
                    if (sub) sub.close();
                }
                e.close(); e = dir.openNextFile();
            }
            dir.close();
        }
    }
    if (candCount == 0 || !file_required) {
        return true;
    }
    // 同一文件读两遍比对哈希：单遍读成功不代表数据没错位。
    // 读前 8KB（16 个扇区）：512B 只验一个扇区，信号问题
    // 常在多扇区连续传输才暴露，字体分片就是这种读法。
    // 单缓冲算哈希省 4KB BSS（网页 IO 缓冲扩容后 BSS 紧张）。
    static uint8_t buf[1024];  // 挂载校验读缓冲 4KB->1KB BSS，校验总长不变
    for (int c = 0; c < candCount; c++) {
    size_t         want = candSize[c] > 8192 ? 8192 : candSize[c];
    uint32_t       prevFileHash = 0;
    for (int pass = 0; pass < 2; pass++) {
        File f = SD.open(cand[c], FILE_READ);
        if (!f || f.isDirectory()) {
            if (f) {
                f.close();
            }
            return false;
        }
        uint32_t hash = 2166136261u;
        size_t   done = 0;
        while (done < want) {
            size_t chunk = want - done > sizeof(buf) ? sizeof(buf) : want - done;
            int    v     = f.read(buf, chunk);
            if (v != (int)chunk) {
                f.close();
                return false;
            }
            for (size_t i = 0; i < chunk; i++) {
                hash = (hash ^ buf[i]) * 16777619u;
            }
            done += chunk;
        }
        f.close();
        if (pass == 0) {
            prevFileHash = hash;
        } else if (hash != prevFileHash) {
            return false;
        }
    }
    }
    return true;
}

bool SdMmcFS::begin() {
    uint32_t freq = sd_last_good_freq_khz ? sd_last_good_freq_khz : (GRBL_SPI_FREQ / 1000);
    return begin_at(freq);
}

bool SdMmcFS::begin_at(uint32_t freq_khz, bool last_resort) {
    portENTER_CRITICAL(&sd_mux);
    if (sd_mounted) {
        sd_last_mount_err = ESP_OK;
        portEXIT_CRITICAL(&sd_mux);
        return true;
    }
    if (sd_mounting) {
        // 另一任务正在挂载/卸载：直接失败，调用方的重试会在它
        // 完成后拿到已挂载结果，绝不能并发进 esp_vfs_fat_sdmmc_mount。
        // 错误码必须刷新：旧值若是上次的 TIMEOUT，阶梯会误以为
        // 本档也是无应答而提前结束、报无卡。
        sd_last_mount_err = ESP_ERR_INVALID_STATE;
        portEXIT_CRITICAL(&sd_mux);
        return false;
    }
    sd_mounting = true;
    portEXIT_CRITICAL(&sd_mux);
    sd_prepare_pins();  // 上电序列+上拉，见函数注释
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = HSPI_HOST;
    host.max_freq_khz = (int)freq_khz;
    // 单命令超时：默认 0 走驱动默认值（约 1s）。老卡写扇区
    // 擦除忙等待可超 1s，超时会让上传/写文件偶发失败；给 2s。
    // 无卡时 CMD0 是无应答不是忙等待，不会因此拖慢挂载阶梯。
    host.command_timeout_ms = 2000;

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
    // 类似，5 个只够两三层深；12 个每份 FIL 约几百字节，堆上可接受。
    mount_config.max_files                  = 8;  // deleteRecursive 先关目录再递归，不占层句柄；省 FIL 表堆
    // 只在 format_if_mount_failed 时才用得上，这里不格式化，无影响；
    // 128/256MB 老卡的 FAT12/16 由 f_mount 直接识别，不靠这个参数。
    mount_config.allocation_unit_size       = 0;

    sd_mount_reserve_release();  // 预留块让给挂载分配，见上
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sd", &host, &slot, &mount_config, &sd_card);
    if (err != ESP_OK) {
        // Unmount cleanup first, then re-hold the reserve: holding first
        // can fail while partial mount allocations are still live, and
        // nothing re-held it after unmount freed them.
        esp_vfs_fat_sdmmc_unmount();
        sd_mount_reserve_hold();
        sd_card           = NULL;
        sd_card_id_val    = 0;
        sd_last_mount_err = err;
        char errBuf[96];
        snprintf(errBuf, sizeof(errBuf),
                 "sdmmc mount failed: %s (0x%x) at %lu kHz", esp_err_to_name(err),
                 (unsigned)err, (unsigned long)freq_khz);
        sd_publish_mount_error(errBuf);
        sd_mounting = false;
        return false;
    }
    _impl->mountpoint("/sd");
    // 校验失败先原地重试一遍再降频：400kHz 初始化阶段都
    // 有 CRC 毛刺（串口 send_cid CRC failed），一次校验
    // 撞毛刺就整档放弃会一路降到 400kHz 且再也升不回来
    // （last_good 黏住低频），字数/分片全程慢速。
    if (!sd_verify_mounted(!last_resort) &&
        !sd_verify_mounted(!last_resort)) {
        // 挂上了但目标频率下读数据不可靠：卸掉让调用方降频重试，
        // 不能把这种半通状态报成 Idle（文件/字体会时有时无）。
        _impl->mountpoint(NULL);
        esp_vfs_fat_sdmmc_unmount();
        sd_mount_reserve_hold();  // 卸载已还内存，占回保底
        sd_card           = NULL;
        sd_card_id_val    = 0;
        sd_last_mount_err = ESP_ERR_INVALID_RESPONSE;  // 非超时：继续降频阶梯
        char errBuf[96];
        snprintf(errBuf, sizeof(errBuf),
                 "SD read verify failed at %lu kHz", (unsigned long)freq_khz);
        sd_publish_mount_error(errBuf);
        sd_mounting = false;
        return false;
    }
    // id/gen/freq 先写完再发布 mounted：无锁读者不会读到
    // mounted=true 但 id=0/旧 gen 的组合
    // 新挂载 = 新代次（哪怕同一张卡重挂）：上层发现缓存据此
    // 失效重扫，不会把拔卡前的目录当现在的。卡身份同卡不变，
    // 字数持久缓存重插同卡仍可命中、换卡自动对不上。
    sd_card_id_val        = sd_compute_card_id(sd_card);
    if (++sd_card_gen == 0) {
        sd_card_gen = 1;  // 回绕跳过 0（0 表示从未挂载）
    }
    sd_mounted_freq_khz   = freq_khz;
    sd_last_good_freq_khz = freq_khz;
    sd_suspect_freq_khz   = 0;
    sd_last_ok_ms         = millis();
    sd_last_ok_valid      = true;
    sd_space_valid        = false;
    sd_mount_fail_valid   = false;
    sd_last_mount_err     = ESP_OK;
    sd_mounted            = true;
    sd_publish_mount_error("");
    portENTER_CRITICAL(&sd_mux);
    sd_mounting = false;  // 最后发布：此前 claim/探活都按忙处理
    portEXIT_CRITICAL(&sd_mux);
    return true;
}

// 真卸载主体。调用前须已在 sd_mux 内把 sd_mounting 置 true
// （end/forceUnmount 负责），卸载全程别的任务 claim 不了、
// 也进不了 begin_at，不会出现卸到一半有人开始用卡。
void SdMmcFS::unmountBody() {
    _impl->mountpoint(NULL);
    esp_vfs_fat_sdmmc_unmount();
    sd_mounted          = false;  // 先撤 mounted 再清 id
    sd_card             = NULL;
    sd_card_id_val      = 0;  // 代次不减，下次挂载再 +1
    sd_mounted_freq_khz = 0;
    sd_last_ok_ms       = 0;
    sd_last_ok_valid    = false;
    sd_space_valid      = false;
    // 引脚预备在清 sd_mounting 之前做完：清掉之后阶梯立刻能
    // begin_at 并同样动引脚，两边 dummy clocks 交错会把卡
    // 打进半截事务。
    sd_prepare_pins();  // CS 拉高+上拉，插回的卡从干净状态开始
    sd_mount_reserve_hold();  // 挂载内存已释放，占回给下次挂载
    portENTER_CRITICAL(&sd_mux);
    sd_mounting = false;
    portEXIT_CRITICAL(&sd_mux);
}

void SdMmcFS::forceUnmount() {
    portENTER_CRITICAL(&sd_mux);
    if (!sd_mounted || sd_mounting) {
        portEXIT_CRITICAL(&sd_mux);
        return;
    }
    sd_mounting = true;
    portEXIT_CRITICAL(&sd_mux);
    unmountBody();
}

void SdMmcFS::end(bool force) {
    if (!force) {
        return;  // 旧调用方习惯用完卸载；保持挂载，见 SDCard.h
    }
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
    unmountBody();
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
            if (fsinfo->n_fatent <= 2 || fsinfo->csize == 0) {
                continue;  // corrupt FAT: n_fatent-2 would underflow
            }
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

// total/used 共用一次 f_getfree 并缓存 3 秒（见 sd_space_* 注释）。
// 调用方须已 claim SD（或挂载流程内），与旧接口约定一致。
static bool sd_space_cached(uint64_t* total, uint64_t* used) {
    if (!sd_mounted) {
        return false;
    }
    if (sd_space_valid && (uint32_t)(millis() - sd_space_ms) < 15000) {
        *total = sd_space_total;
        *used  = sd_space_used;
        return true;
    }
    if (!sd_fatfs_space(total, used)) {
        return false;
    }
    sd_space_total = *total;
    sd_space_used  = *used;
    sd_space_ms    = millis();
    sd_space_valid = true;
    return true;
}

uint64_t SdMmcFS::totalBytes() {
    uint64_t total = 0, used = 0;
    return sd_space_cached(&total, &used) ? total : 0;
}

uint64_t SdMmcFS::usedBytes() {
    uint64_t total = 0, used = 0;
    return sd_space_cached(&total, &used) ? used : 0;
}

SdMmcFS SD;

// 探活：直读 0 号扇区，不走 FatFs。旧探活是 SD.open("/")，
// FatFs 目录扇区有窗口缓存，拔卡后可能命中缓存假报活着；
// 反过来一次 SPI 毛刺 open 失败就真卸载整张卡，之后重挂
// 又不一定一次成功，表现为"经常断开"。直读扇区绕开缓存
// 真碰卡，连试 3 次（间隔 50ms，覆盖卡刚写完的忙等待），
// 3 次全失败才判丢失。调用方须已用 BusyParsing 占住状态。
static bool sd_cid_matches() {
    if (!sd_card) return false;
    uint8_t raw[16] = {};
    sdmmc_command_t cmd = {};
    cmd.opcode = 10;
    cmd.flags = SCF_CMD_ADTC | SCF_CMD_READ | SCF_RSP_R1;
    cmd.data = raw;
    cmd.datalen = sizeof(raw);
    cmd.blklen = sizeof(raw);
    cmd.timeout_ms = 1000;
    if (sd_card->host.do_transaction(sd_card->host.slot, &cmd) != ESP_OK) return false;
    // CID 全字段比对（旧写法只比厂商+序列号）：热插拔换上
    // 同厂商、序列号碰巧相同的另一张卡会被当成原卡，旧目录
    // /字体缓存继续对着新卡用。SD CID 布局：[0]厂商
    // [1..2]OEM [3..7]产品名 [8]版本 [9..12]序列号
    // [13]低4位+[14]制造日期 [15]CRC7<<1|1。
    const sdmmc_cid_t& cid = sd_card->cid;
    uint32_t serial = ((uint32_t)raw[9] << 24) | ((uint32_t)raw[10] << 16) |
                      ((uint32_t)raw[11] << 8) | raw[12];
    uint32_t date   = ((uint32_t)(raw[13] & 0x0f) << 8) | raw[14];
    if (raw[0] != (uint8_t)cid.mfg_id ||
        (((uint32_t)raw[1] << 8) | raw[2]) != (uint32_t)cid.oem_id ||
        memcmp(raw + 3, cid.name, 5) != 0 ||
        raw[8] != (uint8_t)cid.revision ||
        serial != (uint32_t)cid.serial ||
        date != (uint32_t)cid.date) {
        return false;
    }
    // CRC7（多项式 x^7+x^3+1）覆盖前 15 字节，末字节高 7 位
    // 是校验值、最低位是停止位 1：数据毛刺改了任何一字节
    // 都在这里露出来，不会把读错的 CID 当成换卡/原卡
    uint8_t crc = 0;
    for (int i = 0; i < 15; i++) {
        for (int bit = 7; bit >= 0; bit--) {
            uint8_t fb = (uint8_t)(((crc >> 6) & 1) ^ ((raw[i] >> bit) & 1));
            crc        = (uint8_t)((crc << 1) & 0x7f);
            if (fb) {
                crc ^= 0x09;  // x^7+x^3+1 去掉最高项
            }
        }
    }
    return (raw[15] & 1) == 1 && (raw[15] >> 1) == crc;
}
static bool sd_probe_alive() {
    if (!sd_mounted || sd_card == NULL) {
        return false;
    }
    static uint8_t sector[512];  // 探活只读 1 扇区，sector_size>512 走目录探活回退
    if (sd_card->csd.sector_size > sizeof(sector)) {
        File root = SD.open("/");
        bool alive = root && root.isDirectory();
        if (root) {
            root.close();
        }
        return alive && sd_cid_matches();
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt) {
            delay(50);
        }
        if (sdmmc_read_sectors(sd_card, sector, 0, 1) == ESP_OK && sd_cid_matches()) {
            return true;
        }
    }
    return false;
}

// 挂载阶梯。调用方须已用 BusyParsing 占住状态（挂载期间
// 别的任务看到 Busy 直接返回/等待，不会并发 begin，也不会
// 踩结果状态）；本函数负责最后发布 Idle/NotPresent。
static SDState sd_mount_ladder() {
    // 起步频率：探活刚在某频率断过就从低一档起（同频重挂
    // 只会再断）；否则上次成功频率；从未成功过用最高频。
    // 起步同频试两次（初始化偶发失败第二次常能过），之后
    // 只向下逐档降。旧阶梯第二档固定最高频：上次已降频
    // 成功说明信号在高频不稳，每次重挂还先去高频失败一轮，
    // 既拖慢恢复，偶尔挂上又埋下再次断开的种子。换了更
    // 好的卡想升速，重启后 last_good 清零自然从最高频试。
    const uint32_t maxKhz = GRBL_SPI_FREQ / 1000;
    uint32_t       start  = maxKhz;
    if (sd_suspect_freq_khz) {
        const uint32_t steps[5] = { 10000, 4000, 2000, 1000, 400 };
        start                   = 400;
        for (int i = 0; i < 5; i++) {
            if (steps[i] < sd_suspect_freq_khz) {
                start = steps[i];
                break;
            }
        }
        if (start > maxKhz) {
            start = maxKhz;
        }
    } else if (sd_last_good_freq_khz) {
        start = sd_last_good_freq_khz;
    }
    uint32_t cand[7] = { start, start, 4000, 2000, 2000, 1000, 400 };
    uint32_t plan[7];
    int      planCount = 0;
    for (int i = 0; i < 7; i++) {
        if (cand[i] > start) {
            continue;  // 只降不升，见上
        }
        bool dup = false;
        for (int j = 0; j < planCount; j++) {
            dup = dup || plan[j] == cand[i];
        }
        // 首两档同频、2000 档两次是故意重试（初始化 CRC
        // 毛刺与频率无关，多给中频一次机会免得直降 400）；
        // 其余重复档纯属空等，跳过。
        if (!dup || i == 1 || i == 4) {
            plan[planCount++] = cand[i];
        }
    }
    const uint32_t backoffMs[7] = { 0, 100, 200, 300, 300, 500, 500 };
    int timeouts = 0;
    const uint32_t ladderStart = millis();
    for (int attempt = 0; attempt < planCount; attempt++) {
        // 阶梯总时限 10s：CRC 反复失败+低频读校验时旧写法
        // 六档全跑可堵 handler/预扫描几十秒，网页 aborted。
        // 超时先报无卡走负缓存，热插拔探测稍后整梯重试。
        if (attempt > 0 && (uint32_t)(millis() - ladderStart) > 10000) {
            break;
        }
        if (backoffMs[attempt]) {
            delay(backoffMs[attempt]);
        }
        if (SD.begin_at(plan[attempt], attempt == planCount - 1)) {
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                           "SD card mounted: %llu MB (sdmmc, attempt %d, %lu kHz)",
                           SD.cardSize() / (1024ULL * 1024ULL), attempt + 1,
                           (unsigned long)SD.mountedFreqKhz());
            portENTER_CRITICAL(&sd_mux);
            sd_state = SDState::Idle;
            portEXIT_CRITICAL(&sd_mux);
            return SDState::Idle;
        }
        // 初始化阶段驱动固定压到 400kHz 走 CMD0/ACMD41，与目标
        // 频率无关：连续两次超时 = 卡无应答（未插/没电），再
        // 降频试也一样，只会让无卡检测多等几秒。读校验/CRC 类
        // 失败才与频率有关，继续走完阶梯。
        timeouts = (sd_last_mount_err == ESP_ERR_TIMEOUT) ? timeouts + 1 : 0;
        if (timeouts >= 2) break;
    }
    // 负缓存时间戳先写、状态最后发布：旧写法先发布
    // NotPresent 再写时间戳，中间另一任务进来看到负缓存
    // 已过期就并发启动第二套阶梯，两边互相踩状态。
    sd_mount_fail_ms    = millis();  // 负缓存 1.5 秒
    sd_mount_fail_valid = true;
    // 热插拔探测会周期试挂载，无卡时失败日志限频 60 秒，
    // 免得串口每几秒刷一条；真插卡挂载成功不受影响。
    static uint32_t sd_mount_fail_log_ms = 0;
    if (!sd_mount_fail_log_ms ||
        (uint32_t)(millis() - sd_mount_fail_log_ms) >= 60000) {
        sd_mount_fail_log_ms = millis();
        char errCopy[96];
        sd_last_mount_error_copy(errCopy, sizeof(errCopy));
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD mount failed: %s (CS=%d SCK=%d MISO=%d MOSI=%d)",
                       errCopy, GRBL_SPI_SS, GRBL_SPI_SCK, GRBL_SPI_MISO, GRBL_SPI_MOSI);
    }
    portENTER_CRITICAL(&sd_mux);
    sd_state = SDState::NotPresent;
    portEXIT_CRITICAL(&sd_mux);
    return SDState::NotPresent;
}

SDState get_sd_state(bool refresh) {
    // 正被占用（书写/上传/解析/挂载中）时原样返回，CD 引脚也
    // 不能把 Busy 状态改成 NotPresent，否则占用方释放时状态全乱。
    if (sd_state != SDState::NotPresent && sd_state != SDState::Idle) {
        return sd_state;
    }
    if (SDCARD_DET_PIN != UNDEFINED_PIN &&
        digitalRead(SDCARD_DET_PIN) != SDCARD_DET_VAL) {
        // CD 确认拔卡。先原子占为 BusyParsing 再卸载：旧写法先
        // 发布 NotPresent 再 end(true)，中间另一任务进来看到
        // "未挂载+负缓存过期"就启动挂载阶梯，begin_at 见
        // sd_mounted 还为 true 直接报成功发布 Idle，随后这边
        // 把卡卸掉，对方以为挂着实际已断（并发拆台）。
        portENTER_CRITICAL(&sd_mux);
        if (sd_state != SDState::Idle && sd_state != SDState::NotPresent) {
            SDState cur = sd_state;
            portEXIT_CRITICAL(&sd_mux);
            return cur;
        }
        if (sd_mounting) {
            portEXIT_CRITICAL(&sd_mux);
            return SDState::BusyParsing;
        }
        bool wasMounted = sd_mounted;
        sd_state        = SDState::BusyParsing;
        portEXIT_CRITICAL(&sd_mux);
        if (wasMounted) {
            SD.forceUnmount();  // 卸掉旧挂载，插回后才能真重挂
        }
        sd_suspect_freq_khz = 0;  // 真拔卡与频率无关，插回按上次成功频率
        portENTER_CRITICAL(&sd_mux);
        sd_state = SDState::NotPresent;
        portEXIT_CRITICAL(&sd_mux);
        return SDState::NotPresent;
    }
    if (!refresh) {
        return sd_state;
    }
    // 原子决定本任务做什么：探活、挂载、还是直接返回。探活/
    // 挂载期间状态占为 BusyParsing，另一任务进来直接看到
    // Busy，不会并发碰卡，也不会踩结果状态。
    // 已挂载先探活再报 Idle（无 CD 引脚时拔卡没有任何信号，
    // 不探活 sd_mounted 永远 true、所有操作对着已拔的卡
    // 失败还报 mounted）；1.5 秒内刚确认过活着就跳过探活，
    // 网页连发接口时不重复碰卡（拔卡最多晚 1.5 秒发现）。
    bool doProbe = false;
    portENTER_CRITICAL(&sd_mux);
    if (sd_state != SDState::Idle && sd_state != SDState::NotPresent) {
        SDState cur = sd_state;  // 锁外查完到这里之间被别人占了
        portEXIT_CRITICAL(&sd_mux);
        return cur;
    }
    if (sd_state == SDState::Idle && sd_mounted && !sd_mounting &&
        sd_last_ok_valid && (uint32_t)(millis() - sd_last_ok_ms) < 1500) {
        portEXIT_CRITICAL(&sd_mux);
        return SDState::Idle;
    }
    if (sd_mounting) {
        portEXIT_CRITICAL(&sd_mux);
        return SDState::BusyParsing;  // 正在挂载/卸载，按忙处理
    }
    if (sd_state == SDState::Idle && sd_mounted) {
        sd_state = SDState::BusyParsing;
        doProbe  = true;
        portEXIT_CRITICAL(&sd_mux);
    } else {
        // 未挂载：负缓存期内直接报无卡，不重试挂载。无卡时
        // 阶梯本身失败很快，1.5 秒足够防请求风暴；再长会让
        // 插卡后手动重扫拿到假的"无卡"。
        if (sd_mount_fail_valid && (uint32_t)(millis() - sd_mount_fail_ms) < 1500) {
            sd_state = SDState::NotPresent;
            portEXIT_CRITICAL(&sd_mux);
            return SDState::NotPresent;
        }
        sd_state = SDState::BusyParsing;
        portEXIT_CRITICAL(&sd_mux);
    }
    if (!doProbe) {
        return sd_mount_ladder();
    }
    // 探活失败先隔 200ms 再探一轮：单轮 3 次全撞 CRC 毛刺
    // 就卸载+走完整挂载阶梯（最长 10s 占卡），网页全超时；
    // 真拔卡多等 200ms 无影响。
    if (sd_probe_alive() || (delay(200), sd_probe_alive())) {
        sd_last_ok_ms    = millis();
        sd_last_ok_valid = true;
        portENTER_CRITICAL(&sd_mux);
        sd_state = SDState::Idle;
        portEXIT_CRITICAL(&sd_mux);
        return SDState::Idle;  // 已挂载且活着，绝不卸载重挂
    }
    // 探活 3 次全失败：卡已拔或数据通路断了。保持 BusyParsing
    // 占住状态完成卸载（防并发拆台，见 CD 路径注释），然后
    // 立刻在同一请求里走挂载阶梯恢复——旧写法直接报
    // NotPresent 并记负缓存，一次毛刺就变成至少 1.5 秒的
    // "断开"，网页还可能把无卡结果缓存下来。重挂从低一档
    // 频率起（sd_suspect_freq_khz），真拔卡时阶梯两次超时
    // 提前结束并记负缓存，不会无限阻塞。
    sd_suspect_freq_khz = SD.mountedFreqKhz();
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error,
                   "SD card lost at %lu kHz, remounting", (unsigned long)sd_suspect_freq_khz);
    SD.forceUnmount();
    return sd_mount_ladder();
}

void sd_space_invalidate() {
    sd_space_valid = false;
}

bool sd_read_failed() {
    return sd_line_error;
}

bool sd_file_open() {
    return sd_file_is_open;  // 静态标志，不跨核读 myFile 对象
}

// 开机后台挂载任务：等电源/user_outputs 稳定后挂一次。
// 挂载失败也没关系，负缓存 1.5 秒后网页请求会再触发阶梯重试，
// 不会像旧代码那样等用户打开页面才在请求里现挂（还要跟网页
// 的 10 秒超时赛跑）。
static void sd_boot_mount_task(void* arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    get_sd_state(true);
    vTaskDelete(NULL);
}

void sd_start_boot_mount() {
    static bool started = false;
    if (started) {
        return;
    }
    sd_mount_reserve_hold();  // 堆还整时先占挂载预留块
    sd_prepare_pins();  // 立刻 CS 拉高+上拉，防开机期间误选卡
    // 创建失败（堆不足）不能把 started 置死，否则永远没有
    // 后台挂载且无任何日志；失败时下次调用还能重试。
    if (xTaskCreatePinnedToCore(sd_boot_mount_task, "sd_mount", 8192, NULL, 1, NULL, 0) == pdPASS) {
        started = true;
    } else {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "SD boot mount task create failed");
    }
}

void sd_get_current_filename(char* name) {
    // 调用方缓冲均为 char[50]（Protocol.cpp/Report.cpp），签名
    // 无长度参数，只能按 50 上界截断，防长文件名溢出。
    // 只读 openFile 时拷好的静态缓存：core0 状态报告直接读
    // myFile.name() 裸指针，与 core1 关文件释放竞态是 UAF
    strncpy(name, sd_current_filename, 49);
    name[49] = 0;
}
#endif  //ENABLE_SD_CARD
