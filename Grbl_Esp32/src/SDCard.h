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
    bool     begin();                    // 按上次成功频率（或 GRBL_SPI_FREQ）挂载
    // 指定最高频率挂载+读校验。last_resort=true 表示阶梯最后一档：
    // 目录两遍一致但首文件读不通时也接受挂载（文件/FAT 局部损坏
    // 不等于卡断开，不能因此整卡报 NotPresent）。
    bool     begin_at(uint32_t freq_khz, bool last_resort = false);
    // end() 默认不卸载：旧代码（打印结束、/upload 列表、$SD/List）
    // 习惯用完就 end()，但本机挂载成功率不高，卸掉后下次访问又要
    // 重新走一遍 CMD0/ACMD41，经常挂不回来。保持挂载、靠探活发现
    // 拔卡（FluidNC 同样挂一次常驻）。只有确认卡已拔/无响应时
    // 内部才 end(true) 真卸载，插回后才能重新初始化。
    void     end(bool force = false);
    // 内部真卸载：调用方须已用 BusyParsing 占住 SD 状态（探活失败/
    // CD 拔卡路径），保证卸载全程没有别的任务能 claim 或并发挂载。
    // 外部代码不要直接调，用 end(true)。
    void     forceUnmount();
    void     unmountBody();  // 内部：sd_mounting 已置位时执行真卸载
    bool     isMounted();
    uint32_t mountedFreqKhz();  // 当前挂载实际用的最高频率，未挂载为 0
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
    // 只读发送（字体分片/G-code 查看）：与 BusyUploading 分开，
    // 否则每次读完释放都按"上传过"失效容量缓存，下次列表要
    // 重扫 FAT 算空间；也避免状态语义误导。值 5 保证
    // Serial.cpp 的 get_sd_state(false) < Busy 判断仍成立。
    BusyReading   = 5,
};

extern bool                       SD_ready_next;
extern bool                       sd_show_mode;  // ESP221 viewing: ok must not advance/execute the file  // Grbl has processed a line and is waiting for another
// 正在执行 SD 文件的一行（Protocol 喂行 / runSDFile 首行）时为真。
// report_status_message 的 SD 副作用（置 ready_next / 出错关文件）
// 只认这个标志：不分来源时，无关命令的 error 会掐断书写任务、
// 查看文件期间的不支持指令会把被查看的行当 G-code 执行，
// readFileLine 自己的读错误报告还会反手关文件清掉错误标志。
extern volatile bool              sd_executing_line;
extern uint8_t                    SD_client;
extern WebUI::AuthenticationLevel SD_auth_level;

//bool sd_mount();
SDState  get_sd_state(bool refresh);
// 原子地把 SD 从 Idle 占用为 busy 状态（已挂载且无挂载/卸载进行中
// 才成功）。网页任务和主任务会并发碰 SD，先 get_sd_state 查 Idle
// 再赋状态占用的两步写法中间会被另一任务插队，必须用这个。
// 成功后由占用方负责 sd_release_claim(占用的状态) 释放。
bool     sd_try_claim(SDState busy);
// 原子释放：状态仍是 expected（自己 claim 的那个 Busy）才
// 回 Idle，返回是否真释放。无条件 set Idle 会在占用已被
// 释放并被别人重新 claim 时踩掉别人的占用、放第三个任务
// 进来并发碰卡，所以释放一律带期望状态走这里。
bool     sd_release_claim(SDState expected);
// 挂载代次：每次成功挂载 +1（卸载不减）。上层缓存（字体库
// 发现结果等）记下生成时的代次，换卡/重挂后代次变了就失效，
// 不会拿旧卡的目录当新卡的。0 = 从未挂载成功。
uint32_t sd_card_generation();
// 卡身份：CID（厂商/产品名/序列号/日期）+ 容量的哈希，同一张
// 卡跨重启/重挂不变，换卡就变。持久化缓存（字数）按它区分
// 卡，避免同路径同大小的另一张卡吃旧数。未挂载为 0。
uint32_t sd_card_id();
void sd_last_mount_error_copy(char* out, size_t cap);
// 删文件/删目录后容量缓存失效（上传释放已自动失效，删除走
// BusyParsing 不失效，3 秒内查剩余空间会低估、误报卡满）。
void     sd_space_invalidate();
// 脱机读是否因读错误/超长行停机（区别于正常 EOF）
bool     sd_read_failed();
bool     sd_path_bad(const char* path);
// 脱机文件是否还开着（停止关文件后 ok 报告不再置 ready_next）
bool     sd_file_open();
// 开机后台挂载：System 初始化（user_outputs 已置高）后调用，
// 先把 CS 拉高防误选，延时等电源稳定再在低优先级任务里挂载，
// 用户打开网页时卡通常已挂好，不用在请求里现挂现等。
void     sd_start_boot_mount();
void     listDir(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client);
boolean  openFile(fs::FS& fs, const char* path);
boolean  closeFile();
boolean  readFileLine(char* line, int len);
void     readFile(fs::FS& fs, const char* path);
float    sd_report_perc_complete();
uint32_t sd_get_current_line_number();
void     sd_get_current_filename(char* name);
