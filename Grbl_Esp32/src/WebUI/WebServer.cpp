/*
  WebServer.cpp -  web server functions class

  Copyright (c) 2014 Luc Lebosse. All rights reserved.

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "../Grbl.h"
#include <new>  // nothrow：堆不足降级不 abort

#if defined(ENABLE_WIFI) && defined(ENABLE_HTTP)

#    include "WifiServices.h"

#    include "ESPResponse.h"
#    include "Serial2Socket.h"
#    include "WebServer.h"
#    include <WebSocketsServer.h>
#    include <WiFi.h>
#    include <FS.h>
#    include <SPIFFS.h>
#    include <esp_spiffs.h>  // esp_spiffs_info 一次拿 total+used
#    ifdef ENABLE_SD_CARD
#        include "../SDCard.h"
#    endif
#    include <WebServer.h>
#    include <StreamString.h>
#    include <nvs.h>  // 写字机：抬/落笔高度存 NVS（/config/apply）
#    ifdef ENABLE_OTA
#        include <Update.h>
#    endif
#    include <esp_wifi_types.h>
#    ifdef ENABLE_MDNS
#        include <ESPmDNS.h>
#    endif
#    ifdef ENABLE_SSDP
#        include <ESP32SSDP.h>
#    endif
#    ifdef ENABLE_CAPTIVE_PORTAL
#        include <DNSServer.h>

namespace WebUI {
    const byte DNS_PORT = 53;
    DNSServer  dnsServer;
}

#    endif
#    include <esp_ota_ops.h>
#    include <esp_system.h>  // esp_random（会话 ID）

//embedded response file if no files on SPIFFS
#    include "NoFile.h"

namespace WebUI {
    //Default 404
    const char PAGE_404[] =
        "<HTML>\n<HEAD>\n<title>Redirecting...</title> \n</HEAD>\n<BODY>\n<CENTER>Unknown page : $QUERY$- you will be "
        "redirected...\n<BR><BR>\nif not redirected, <a href='http://$WEB_ADDRESS$'>click here</a>\n<BR><BR>\n<PROGRESS name='prg' "
        "id='prg'></PROGRESS>\n\n<script>\nvar i = 0; \nvar x = document.getElementById(\"prg\"); \nx.max=5; \nvar "
        "interval=setInterval(function(){\ni=i+1; \nvar x = document.getElementById(\"prg\"); \nx.value=i; \nif (i>5) "
        "\n{\nclearInterval(interval);\nwindow.location.href='/';\n}\n},1000);\n</script>\n</CENTER>\n</BODY>\n</HTML>\n\n";
    const char PAGE_CAPTIVE[] =
        "<HTML>\n<HEAD>\n<title>Captive Portal</title> \n</HEAD>\n<BODY>\n<CENTER>Captive Portal page : $QUERY$- you will be "
        "redirected...\n<BR><BR>\nif not redirected, <a href='http://$WEB_ADDRESS$'>click here</a>\n<BR><BR>\n<PROGRESS name='prg' "
        "id='prg'></PROGRESS>\n\n<script>\nvar i = 0; \nvar x = document.getElementById(\"prg\"); \nx.max=5; \nvar "
        "interval=setInterval(function(){\ni=i+1; \nvar x = document.getElementById(\"prg\"); \nx.value=i; \nif (i>5) "
        "\n{\nclearInterval(interval);\nwindow.location.href='/';\n}\n},1000);\n</script>\n</CENTER>\n</BODY>\n</HTML>\n\n";

    // Error codes for upload
    const int ESP_ERROR_AUTHENTICATION   = 1;
    const int ESP_ERROR_FILE_CREATION    = 2;
    const int ESP_ERROR_FILE_WRITE       = 3;
    const int ESP_ERROR_UPLOAD           = 4;
    const int ESP_ERROR_NOT_ENOUGH_SPACE = 5;
    const int ESP_ERROR_UPLOAD_CANCELLED = 6;
    const int ESP_ERROR_FILE_CLOSE       = 7;

    Web_Server        web_server;
    bool              Web_Server::_setupdone     = false;
    uint16_t          Web_Server::_port          = 0;
    long              Web_Server::_id_connection = 0;
    UploadStatusType  Web_Server::_upload_status = UploadStatusType::NONE;
    WebServer*        Web_Server::_webserver     = NULL;
    WebSocketsServer* Web_Server::_socket_server = NULL;
#    ifdef ENABLE_AUTHENTICATION
    AuthenticationIP* Web_Server::_head  = NULL;
    uint8_t           Web_Server::_nb_ip = 0;
    const int         MAX_AUTH_IP        = 10;
#    endif
    Web_Server::Web_Server() {}
    Web_Server::~Web_Server() { end(); }

    long Web_Server::get_client_ID() { return _id_connection; }

    bool Web_Server::begin() {
        bool no_error = true;
#    ifdef ENABLE_SD_CARD
        config_boot_apply();  // SPIFFS 已挂载：生成/应用 config.yaml
#    endif
        if (_webserver || _socket_server) {
            end();  // 重复 begin 先释放旧实例，防泄漏+端口双绑
        }
        _setupdone    = false;
        if (http_enable->get() == 0) {
            return false;
        }
        _port = http_port->get();

        //create instance
        _webserver = new (std::nothrow) WebServer(_port);
        if (!_webserver) return false;
        // Cookie 供鉴权，If-None-Match 供 SD 字体分片 ETag 复验
        // （304 时免整片重读重发，见 send_sd_file）。
        const char* headerkeys[]   = { "Cookie", "If-None-Match" };
        size_t      headerkeyssize = sizeof(headerkeys) / sizeof(char*);
        _webserver->collectHeaders(headerkeys, headerkeyssize);
        _socket_server = new (std::nothrow) WebSocketsServer(_port + 1);
        if (!_socket_server) return false;
        _socket_server->begin();
        _socket_server->onEvent(handle_Websocket_Event);
        // 注：本版 WebSocketsServer 无 enableHeartbeat，
        // 半开连接靠网页探活 + 长循环 ws_pump 维持。

        //Websocket output
        Serial2Socket.attachWS(_socket_server);

        //events functions
        //_web_events->onConnect(handle_onevent_connect);
        //events management
        // _webserver->addHandler(_web_events);

        //Websocket function
        //_web_socket->onEvent(handle_Websocket_Event);
        //Websocket management
        //_webserver->addHandler(_web_socket);

        //Web server handlers
        //trick to catch command line on "/" before file being processed
        _webserver->on("/", HTTP_ANY, handle_root);

        //Page not found handler
        _webserver->onNotFound(handle_not_found);

        //need to be there even no authentication to say to UI no authentication
        _webserver->on("/login", HTTP_ANY, handle_login);

        //web commands
        _webserver->on("/command", HTTP_ANY, handle_web_command);
        _webserver->on("/command_silent", HTTP_ANY, handle_web_command_silent);

        //SPIFFS
        _webserver->on("/files", HTTP_ANY, handleFileList, SPIFFSFileupload);

        //web update
#    ifdef ENABLE_OTA
        _webserver->on("/updatefw", HTTP_ANY, handleUpdate, WebUpdateUpload);
#    endif

#    ifdef ENABLE_SD_CARD
        //Direct SD management
        _webserver->on("/upload", HTTP_ANY, handle_direct_SDFileList, SDFile_direct_upload);
        // 写字机：字体库检测与 SD 卡 G-code 文件管理
        _webserver->on("/fontdata/status", HTTP_GET, handle_fontdata_status);
        _webserver->on("/sd/dir", HTTP_ANY, handle_sd_dir);
        _webserver->on("/sd/gcode/list", HTTP_GET, handle_sd_gcode_list);
        _webserver->on("/sd/gcode/view", HTTP_GET, handle_sd_gcode_view);
        _webserver->on("/sd/gcode/delete", HTTP_POST, handle_sd_gcode_delete);
        // 写字机：文件管理（Flash/SD 全量列表）+ 配置文件 /config.yaml
        _webserver->on("/flash/list", HTTP_GET, handle_flash_list);
        _webserver->on("/sd/list", HTTP_GET, handle_sd_list);
        _webserver->on("/config", HTTP_GET, handle_config_get);
        _webserver->on("/config", HTTP_POST, handle_config_post);
        _webserver->on("/config/apply", HTTP_POST, handle_config_apply);
        // 写字机：字体库管理（上传到 SD / 列表 / 删除整库）
        _webserver->on("/fonts/list", HTTP_GET, handle_fonts_list);
        _webserver->on("/fonts/glyphs", HTTP_POST, handle_fonts_glyphs);
        _webserver->on("/fonts/preview", HTTP_GET, handle_fonts_preview);
        _webserver->on("/prescan/status", HTTP_GET, handle_prescan_status);
        _webserver->on("/fonts/upload", HTTP_POST, handle_fonts_upload, handle_fonts_upload_file);
        _webserver->on("/fonts/delete", HTTP_POST, handle_fonts_delete);
        //_webserver->on("/SD", HTTP_ANY, handle_SDCARD);
#    endif
        // 写字机：WiFi 配置页
        _webserver->on("/wifi/status", HTTP_GET, handle_wifi_status);
        _webserver->on("/wifi/config", HTTP_POST, handle_wifi_config);
        _webserver->on("/wifi/apply", HTTP_POST, handle_wifi_apply);
        _webserver->on("/wifi/ap", HTTP_POST, handle_wifi_ap_config);

#    ifdef ENABLE_CAPTIVE_PORTAL
        if (WiFi.getMode() == WIFI_AP) {
            // if DNSServer is started with "*" for domain name, it will reply with
            // provided IP to all DNS request
            dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
            grbl_send(CLIENT_ALL, "[MSG:Captive Portal Started]\r\n");
            // 系统连通性探针只回小重定向，不发整页（见
            // handle_captive_probe）。覆盖 Android/iOS/Windows。
            _webserver->on("/generate_204", HTTP_ANY, handle_captive_probe);
            _webserver->on("/gen_204", HTTP_ANY, handle_captive_probe);
            _webserver->on("/hotspot-detect.html", HTTP_ANY, handle_captive_probe);
            _webserver->on("/ncsi.txt", HTTP_ANY, handle_captive_probe);
            _webserver->on("/connecttest.txt", HTTP_ANY, handle_captive_probe);
            //do not forget the / at the end
            _webserver->on("/fwlink/", HTTP_ANY, handle_captive_probe);
        }
#    endif

#    ifdef ENABLE_SSDP
        //SSDP service presentation
        if (WiFi.getMode() == WIFI_STA) {
            _webserver->on("/description.xml", HTTP_GET, handle_SSDP);
            //Add specific for SSDP
            SSDP.setSchemaURL("description.xml");
            SSDP.setHTTPPort(_port);
            SSDP.setName(wifi_config.Hostname());
            SSDP.setURL("/");
            SSDP.setDeviceType("upnp:rootdevice");
            /*Any customization could be here
        SSDP.setModelName (ESP32_MODEL_NAME);
        SSDP.setModelURL (ESP32_MODEL_URL);
        SSDP.setModelNumber (ESP_MODEL_NUMBER);
        SSDP.setManufacturer (ESP_MANUFACTURER_NAME);
        SSDP.setManufacturerURL (ESP_MANUFACTURER_URL);
        */

            //Start SSDP
            grbl_send(CLIENT_ALL, "[MSG:SSDP Started]\r\n");
            SSDP.begin();
        }
#    endif
        grbl_send(CLIENT_ALL, "[MSG:HTTP Started]\r\n");
        //start webserver
        _webserver->begin();
#    ifdef ENABLE_MDNS
        //add mDNS
        if (WiFi.getMode() == WIFI_STA) {
            MDNS.addService("http", "tcp", _port);
        }
#    endif
        _setupdone = true;
#    ifdef ENABLE_SD_CARD
        prescan_task_start();
#    endif
        return no_error;
    }

    void Web_Server::end() {
        _setupdone = false;
#    ifdef ENABLE_SSDP
        SSDP.end();
#    endif  //ENABLE_SSDP
#    ifdef ENABLE_MDNS
        //remove mDNS
        mdns_service_remove("_http", "_tcp");
#    endif
        if (_socket_server) {
            delete _socket_server;
            _socket_server = NULL;
        }

        if (_webserver) {
            delete _webserver;
            _webserver = NULL;
        }

#    ifdef ENABLE_AUTHENTICATION
        while (_head) {
            AuthenticationIP* current = _head;
            _head                     = _head->_next;
            delete current;
        }
        _nb_ip = 0;
#    endif
    }


    // ---- 写字机：公共校验/转义（原 json_escape 只在 ENABLE_SD_CARD
    // 段内定义，WiFi 接口也用它，无 SD 构建会编不过，移到这里）----
    // JSON 字符串转义。文件名/字体名可能含中文/空格/引号，
    // 只转义引号、反斜杠和控制字符，UTF-8 字节原样输出。
    // 转义直接写进目标串：旧写法每条目返回一个临时 String，
    // 列表/快照拼 JSON 时反复分配释放打碎堆（largest 只剩
    // 1-5KB 时库内裸 new 直接 abort）。builder 一律用 _into。
    static void json_escape_into(String& out, const char* str, size_t len) {
        for (size_t i = 0; i < len; i++) {
            uint8_t c = (uint8_t)str[i];
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\b':
                    out += "\\b";
                    break;
                case '\f':
                    out += "\\f";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (c < 0x20) {
                        char buf[7];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += (char)c;
                    }
                    break;
            }
        }
    }
    static void json_escape_into(String& out, const String& s) {
        json_escape_into(out, s.c_str(), s.length());
    }
    static String json_escape(const String& s) {
        String out;
        out.reserve(s.length() + 8);
        json_escape_into(out, s);
        return out;
    }
    // 数字直接 append 栈缓冲，不造 String(数值) 临时串
    static void append_u32(String& out, uint32_t v) {
        char buf[12];
        snprintf(buf, sizeof(buf), "%lu", (unsigned long)v);
        out += buf;
    }
    static void append_u64(String& out, uint64_t v) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
        out += buf;
    }

    // 路径穿越校验：反斜杠、控制字符一律拒绝（反斜杠在 FAT 上
    // 不是分隔符，但下游/前端可能当分隔符，统一禁）。
    static bool has_bad_path_chars(const String& s) {
        for (size_t i = 0; i < s.length(); i++) {
            uint8_t c = (uint8_t)s[i];
            if (c < 0x20 || c == 0x7f || c == '\\') {
                return true;
            }
        }
        return false;
    }

    // 逐段检查：任一段是 ".." 或 "." 即穿越/别名，拒绝。
    // 名字里带 ".." 子串（如 a..b.gcode）不是穿越段，放行。
    // 段尾 '.'/空格也拒绝：FatFs 打开时剥掉段尾点/空格，
    // "fonts./x"、"fonts /x" 实际就是 fonts/x，能绕过字体
    // 目录保护（prot 只认 "/fonts/" 前缀）。
    static bool has_dot_segment(const String& path) {
        int start = 0;
        while (start <= (int)path.length()) {
            int    slash = path.indexOf('/', start);
            String seg   = slash < 0 ? path.substring(start) : path.substring(start, slash);
            if (seg == ".." || seg == "." ||
                (seg.length() > 0 &&
                 (seg[seg.length() - 1] == '.' || seg[seg.length() - 1] == ' '))) {
                return true;
            }
            if (slash < 0) {
                break;
            }
            start = slash + 1;
        }
        return false;
    }

    // legacy action 的 filename：相对名，可含子目录 /，但不许
    // 绝对路径、空段、.. 段、反斜杠、控制字符。
    static bool valid_rel_name(const String& name) {
        if (name.length() == 0 || name.length() > 160) {
            return false;
        }
        if (name[0] == '/' || name.endsWith("/") || name.indexOf("//") >= 0) {
            return false;
        }
        return !has_bad_path_chars(name) && !has_dot_segment(name);
    }

    // legacy action 的 path（目录）：接受 ""、"/"、"sub"、"/sub/"，
    // 规范化为带首尾 / 的形式（根目录 "/"）。非法返回 false。
    static bool normalize_dir_path(String arg, String& out) {
        arg.trim();
        if (arg.length() > 160 || has_bad_path_chars(arg) || has_dot_segment(arg)) {
            return false;
        }
        while (arg.startsWith("/")) {
            arg = arg.substring(1);
        }
        while (arg.length() > 0 && arg.endsWith("/")) {
            arg = arg.substring(0, arg.length() - 1);
        }
        if (arg.length() == 0) {
            out = "/";
            return true;
        }
        if (arg.indexOf("//") >= 0) {
            return false;
        }
        out = "/" + arg + "/";
        return true;
    }

    static String u64_str(uint64_t v) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
        return String(buf);
    }

    // SPIFFS total/used 一次查询：totalBytes()+usedBytes() 各调
    // 一遍 esp_spiffs_info（遍历块表），列表/上传预检每处都双扫。
    static void spiffs_space(size_t& total, size_t& used) {
        if (esp_spiffs_info(NULL, &total, &used) != ESP_OK) {
            total = 0;
            used  = 0;
        }
    }
    static size_t spiffs_free() {
        size_t total = 0, used = 0;
        spiffs_space(total, used);
        return total > used ? total - used : 0;
    }

    // ---- 上传本次请求标志（L4）----
    // multipart 无文件字段时上传回调根本不触发，主 handler 若
    // 直接读静态结果会把上一次上传的成功/失败当成本次结果。
    // seen 由上传回调 START 置位、主 handler 消费后清零；
    // rejected 表示本次请求已出现第二个文件字段（多文件拒绝）。
    static bool spiffs_upload_seen     = false;
    static bool spiffs_upload_rejected = false;

    // 网页任务专用 16KB IO 缓冲（发送/查看/数字数/上传聚合共用，
    // 都只在网页任务串行执行，不会并发重入）。16KB 让 SD 读/
    // 写走多扇区连续传输、TCP 一次喂满发送窗口，VFS 调用次数
    // 降到 8KB 时的 1/2。（32KB 实测 BSS 溢出 7.6KB，16KB 是上限附近的安全值。）
    static uint8_t web_io_buf[4096];  // 4KB：与 scan_buf 合计 8KB，防堆碎 abort（曾双 8KB）
    // ---- 双核分工（老老鼠定版重分配）----
    // core 0：WiFi 协议栈 + 网页/WS（clientCheckTask，优先
    // 级 2，见 Serial.cpp）+ 预扫描任务（优先级 1）；core 1：
    // Arduino loop（运动规划/协议）+ 步进定时器 ISR + 舵机，
    // 运动独占。网页与扫描同核：分配串行化，不再双核同时
    // malloc 打碎堆致库内裸 new abort（此前网页连上瞬间
    // core 1 abort）；网页优先级高于扫描，请求先跑、扫描
    // 让行，handler 等 scan 锁时扫描照常推进。注意同核后
    // 不能再按核区分网页/扫描上下文（缓冲/抽字表/ws_pump），
    // 一律按任务身份 in_prescan_task() 区分。
    // 共享状态四把递归锁，固定加锁顺序防死锁：
    // scan > snap，scan > preview；snap/preview 只短
    // 暂持有（拷 JSON/改标记），绝不跨扫描持有，网页读快照
    // 不等扫描。scan 锁串行化全部 builder 共享缓冲（字体发现
    // 缓冲/字数缓存/job/目录快照构建），handler 须现扫时才等
    // 它（等完通常快照已新鲜）。SD 本身仍靠 sd_try_claim 互
    // 斥：扫描 claim BusyParsing，书写/上传/抽字 claim 优先，
    // 扫描撞忙退避不抢卡。
    // 扫描进度（网页角落显示 + 互斥操作弹窗等待）：volatile
    // 对齐读写原子，/prescan/status 不加锁直接读，不等扫描。
    static volatile uint32_t prescan_progress = (7u << 8) | 100u;
    static void prescan_set(bool scanning, int stage, int pct) {
        uint32_t st = stage < 0 ? 7u : (uint32_t)stage;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        // 同一轮扫描内进度只进不退：字数续数换下一分片时
        // offset 从 0 重来、阶段重试也会把 pct 打回小值，
        // 网页进度条来回跳看起来像卡死/重扫。上一状态不是
        // scanning（新一轮/暂停后恢复）才允许从小值开始。
        uint32_t prev = prescan_progress;
        if (scanning && (prev & (1u << 16)) && pct < (int)(prev & 0xff)) {
            pct = (int)(prev & 0xff);
        }
        prescan_progress = (scanning ? 1u << 16 : 0) | (st << 8) | (uint32_t)pct;
    }
    // 暂停（运动/书写上传占用）时清 scanning：旧写法直接
    // return，scanning 停在 true，网页角标一直转、互斥操作
    // 的 waitPrescan 一直等到超时。pct 保留当前值不假装完成。
    static void prescan_pause_clear() {
        uint32_t prev = prescan_progress;
        if (prev & (1u << 16)) {
            prescan_progress = (7u << 8) | (prev & 0xff);
        }
    }
    static SemaphoreHandle_t scan_mux    = nullptr;
    static SemaphoreHandle_t snap_mux    = nullptr;
    static SemaphoreHandle_t preview_mux = nullptr;
    // SPIFFS 锁：core 0 预扫描落字数缓存/job 与 core 1 发
    // 首页/传文件并发碰 SPIFFS，IDF spiffs 锁粒度不可靠，
    // 应用层串行化。锁序固定 scan > spiffs > snap/preview，
    // 不得反向（glyph_cache_save 持 spiffs 时失效 snap）。
    static SemaphoreHandle_t spiffs_mux  = nullptr;
    static bool              scan_locks_init() {
        if (scan_mux && snap_mux && preview_mux && spiffs_mux) return true;
        SemaphoreHandle_t s1 = xSemaphoreCreateRecursiveMutex();
        SemaphoreHandle_t s2 = xSemaphoreCreateRecursiveMutex();
        SemaphoreHandle_t s3 = xSemaphoreCreateRecursiveMutex();
        SemaphoreHandle_t s4 = xSemaphoreCreateRecursiveMutex();
        static portMUX_TYPE init_mux = portMUX_INITIALIZER_UNLOCKED;
        portENTER_CRITICAL(&init_mux);
        if (!scan_mux && !snap_mux && !preview_mux && !spiffs_mux &&
            s1 && s2 && s3 && s4) {
            snap_mux = s1; preview_mux = s2; scan_mux = s3; spiffs_mux = s4;
            s1 = s2 = s3 = s4 = nullptr;
        }
        bool ok = scan_mux && snap_mux && preview_mux && spiffs_mux;
        portEXIT_CRITICAL(&init_mux);
        if (s1) vSemaphoreDelete(s1);
        if (s2) vSemaphoreDelete(s2);
        if (s3) vSemaphoreDelete(s3);
        if (s4) vSemaphoreDelete(s4);
        return ok;
    }
    // 扫描与网页错峰：core 1 正在处理 HTTP/WS 时 core 0 扫描
    // 暂停分配/读卡，避免双核同时 malloc 打碎堆、库内裸 new
    // 在 largest 只剩几 KB 时 abort。http_active 由 handle()
    // 置位；last_http_ms 供预扫描阶段级让行（见 prescan_tick）。
    static size_t heap_largest() {
        return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    }
    // 真释放 String 容量（赋值 "" 只清长度、缓冲常驻）。
    // 只用于可重建的副本/临时表，功能缓存不走这里。
    static void string_release(String& s) {
        s.~String();
        new (&s) String();
    }
    // scratch 容量上限：大 JSON 拼完发送后真释放，防数 KB 容量常驻
    static void scratch_trim(String& s) {
        if (s.length() > 2048) string_release(s); else s = "";
    }
    static volatile bool     http_active  = false;
    // 上传 handler 正在等 SD claim：扫描切片见到立刻让出。
    // font_upload_quiet_until：多文件字体上传每传完一片刷新，
    // 静默期内预扫描不执行单库待扫——旧写法传完 latin 就扫
    // 未传完的库、数它的字数，下一片 medians/6 到时卡被扫描
    // 占着，claim 等 4s 超时报 SD busy。传完静默期过后只扫
    // 新库一次（handler 读列表时也可立即单库更新）。
    static volatile bool     sd_upload_claim_waiting = false;
    // handler 正在等 SD claim（读分片/抽字/列表 builder）：
    // 预扫描计数/发现/抽预览见到立刻让出本切片放 claim。
    // 旧写法只有上传等 claim 才让行，读分片等 3s 超时被
    // 回 404 假报文件不存在（kuaile latin/medians 404 元凶：
    // 预扫描 6s 计数切片占着卡，handler 等不到 claim）。
    static volatile int      sd_claim_waiting = 0;
    // 笔画抽字请求正在等 SD（/fonts/glyphs）：优先级最高，
    // 后台字数/预览/发现/目录扫描见到立刻让出本切片放
    // claim，预扫描也不开新阶段插队。用户急着打印时笔画
    // 数据先行，后台慢扫等它拿完卡再续（进度不丢）。
    static volatile int      stroke_waiting = 0;
    static volatile uint32_t font_upload_quiet_until = 0;
    static volatile uint32_t last_http_ms = 0;
    // WS 已连接客户端数（core1 事件回调增减，core0 只读）。
    // 实测崩溃时机：stage1 数字数中途网页连上、WS 握手完
    // 成瞬间 core1 abort，heap 54KB/largest 15KB——总量不
    // 缺，是双核同时 malloc（core0 计数开文件/拼 JSON/
    // 落盘 + core1 首页/WS/接口分配）把堆打碎后库内裸
    // new 失败 abort。根治靠隔离不靠再砍常驻：网页客户
    // 端在场期间 core0 不跑扫描阶段、已在跑的计数/抽字/
    // 发现中途让出（进度已持久化/下轮续），handler 自己
    // 续数不受影响；客户端离开 5 秒后预扫描自动恢复。
    static volatile int ws_connected_count = 0;
    // 预扫描任务句柄：网页与扫描同在 core 0 后，上下文区分
    // 靠任务身份不靠核号。prescan_task_start 创建时写入。
    static TaskHandle_t prescan_task_handle = nullptr;
    static bool in_prescan_task() {
        return prescan_task_handle &&
               xTaskGetCurrentTaskHandle() == prescan_task_handle;
    }
    static bool web_client_active() {
        // 只认真正在处理 HTTP 请求：WS 常连/状态轮询不算忙，
        // 否则打开网页后预扫描被无限让行、上电缓存永远建不
        // 好（老老鼠 2026-12-15 实测切换目录还要现读）。
        // 网页与预扫描同在 core 0 且网页优先级更高，请求本
        // 就先跑，扫描在请求间隙推进即可。
        return http_active;
    }
    // core0 扫描中途让出判断：网页客户端在场就停本切片。
    static volatile int scan_handler_waiting = 0;
    static bool scan_yield_to_web() {
        // 只在真有人等 scan 锁/等 SD claim（上传）时让出。
        // 旧写法 http_active 一真就中止切片：网页轮询不断，
        // 预扫描抽预览字每轮刚开始就被中止、无进展退避，
        // 次要字体预览永远「未加载」。同核网页优先级更高，
        // 请求本就先跑，扫描在间隙推进即可。
        return in_prescan_task() &&
               (stroke_waiting > 0 || scan_handler_waiting > 0 ||
                sd_upload_claim_waiting || sd_claim_waiting > 0);
    }
    static void scan_wait_http() {
        if (!in_prescan_task()) return;
        // 只短暂让行找空隙，绝不等满：handler 撞上 scan 锁
        // 时阻塞在 handleClient 里，http_active 常真，旧写法
        // 每块等满 3s、扫描 2KB/3s 爬行、handler 又等扫描
        // 释放 scan 锁，活锁到网页 30s 超时 aborted。60ms
        // 足够错开一轮分配峰值，阶段级让行另有 last_http。
        // 节流：最多每 100ms 让行一次。计数/抽字每 2KB 块
        // 都等的话 http 忙时扫描被压到 34KB/s、预览永远
        // 抽不完分片后部。
        if (scan_handler_waiting > 0) return;  // handler 等锁时不拖延放锁
        static uint32_t lastWaitMs = 0;
        uint32_t now = millis();
        if ((uint32_t)(now - lastWaitMs) < 100) return;
        lastWaitMs = now;
        uint32_t start = now;
        while (http_active && (uint32_t)(millis() - start) < 60) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    // 运动中途中止扫描：阶段开始查一次不够，stage 跑到
    // 一半开始书写时须尽快释放 SD claim/scan 锁。
    static bool scan_should_abort() {
        return in_prescan_task() &&
               (sys.state == State::Cycle || sys.state == State::Hold ||
                sys.state == State::Jog || sys.state == State::Homing);
    }
    // handler 正在等 scan 锁的个数：预扫描 tick 见到就让行，
    // 不与 core1 抢锁。旧写法 tick 每 50ms 无条件抢 scan 锁，
    // defer 时拿了又放、下一 tick 再抢，FreeRTOS mutex 不保证
    // 公平，handler 能被 core0 反复插队饿死到网页超时。
    struct MuxLock {
        SemaphoreHandle_t m = nullptr;
        bool locked = false;
        explicit MuxLock(SemaphoreHandle_t& mux) {
            scan_locks_init();
            m = mux;
            locked = m && xSemaphoreTakeRecursive(m, portMAX_DELAY) == pdTRUE;
        }
        // 限时版：handler 等 scan 锁超时回旧快照/busy，不堵
        // 单线程 HTTP 到网页 30s aborted（预扫描阶段最长数秒，
        // 撞上慢卡重挂/抽字时旧写法无限等）。
        MuxLock(SemaphoreHandle_t& mux, uint32_t timeout_ms) {
            scan_locks_init();
            m = mux;
            bool track = m && m == scan_mux;
            if (track) scan_handler_waiting++;
            locked = m && xSemaphoreTakeRecursive(
                              m, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
            if (track) scan_handler_waiting--;
        }
        void unlock() {
            if (locked) {
                xSemaphoreGiveRecursive(m);
                locked = false;
            }
        }
        ~MuxLock() { unlock(); }
        MuxLock(const MuxLock&)            = delete;
        MuxLock& operator=(const MuxLock&) = delete;
    };
#    ifdef ENABLE_SD_CARD
    // 扫描专用 IO 缓冲：字数统计/预览抽字在 core 0 跑，不能
    // 与网页任务的 web_io_buf（发送/上传聚合）共用。堆分配
    // 一次 16KB；分配失败回退 web_io_buf 时靠 scan 锁串行
    // （handler 抽字走 BusyReading claim 与扫描 BusyParsing
    // 互斥，不会同时用）。
    static uint8_t* scan_buf_ptr = nullptr;
    static size_t   scan_buf_size = 0;
    static bool scan_io_buf_init() {
        if (scan_buf_ptr) return true;
        // 8KB 与网页缓冲同级：旧 2KB 时字数统计每 2KB 一次
        // FATFS/SPI 事务，慢卡上事务开销占大头、6MB 分片数
        // 几分钟。开机堆整时一次分配常驻（heap_prealloc），
        // 不反复分配打碎堆；分配不到逐级降档保底能跑。
        for (size_t want : {(size_t)8192, (size_t)4096, (size_t)2048}) {
            scan_buf_ptr = (uint8_t*)malloc(want);
            if (scan_buf_ptr) {
                scan_buf_size = want;
                return true;
            }
        }
        scan_buf_size = 0;
        return false;
    }
    static uint8_t* scan_io_buf() { return scan_buf_ptr; }
    static size_t io_buf_size_for_task() {
        return in_prescan_task() ? scan_buf_size : sizeof(web_io_buf);
    }
    // 当前任务该用的 IO 缓冲：预扫描用独立 scan_buf，网页
    // handler 用 web_io_buf。两者同在 core 0 且网页优先级
    // 更高，handler 会抢占扫描中途，必须分开缓冲不能共用。
    static uint8_t* io_buf_for_task() {
        return in_prescan_task() ? scan_io_buf() : web_io_buf;
    }
#    endif
    // TCP write 可能只写一部分（发送缓冲满）：必须循环补写，
    // 旧代码把部分写当错误断开连接，大分片必 Failed to fetch。
    // 连续 10 秒毫无进展才判死（客户端真断开/卡死）。
    static bool web_write_all(WebServer* srv, const uint8_t* data, size_t len) {
        // 关 Nagle：小响应/分片尾块不等 40ms 合并定时器，
        // 局域网直连延迟优先。setNoDelay 重复调用无副作用。
        srv->client().setNoDelay(true);
        size_t   sent     = 0;
        uint32_t lastProg = millis();
        int      spins    = 0;
        while (sent < len) {
            if (!srv->client().connected()) {
                return false;
            }
            size_t n = srv->client().write(data + sent, len - sent);
            if (n > 0) {
                sent += n;
                lastProg = millis();
                spins    = 0;
            } else {
                if ((uint32_t)(millis() - lastProg) > 10000) {
                    return false;
                }
                // 发送窗口满：先让出 CPU 等 ACK，连续多次没
                // 进展才睡 1 tick，避免每块都吃满 1ms 延迟。
                if (++spins > 8) {
                    vTaskDelay(1);
                    spins = 0;
                } else {
                    taskYIELD();
                }
            }
        }
        return true;
    }

    // 大响应体可靠发送：框架 send(code,type,String) 内部只做
    // 一次 client.write，TCP 发送缓冲满时部分写就截断——列表
    // JSON 512 条可达几十 KB，浏览器收到 Content-Length 对不
    // 上的半截 JSON 直接解析失败。先用 send(code,type,"") 只
    // 发状态行+已排队的 sendHeader（Content-Length 预先设好），
    // 正文走 web_write_all 循环补写；写不完主动断连接，让客户
    // 端明确知道截断而不是把半截当完整。调用方须在此之前排好
    // Cache-Control 等 sendHeader（与旧 send 用法一致）。
    static void web_send_reliable(WebServer* srv, int code, const char* contentType,
                                  const String& body) {
        srv->setContentLength(body.length());
        srv->send(code, contentType, "");
        if (body.length() > 0 &&
            !web_write_all(srv, (const uint8_t*)body.c_str(), body.length())) {
            srv->client().stop();
        }
    }

    // 列表接口扫描上限：输出条数已有 512 上限，但扫描条数
    // 旧代码不限——目录里几万个不匹配/隐藏/子目录条目时
    // openNextFile 全扫一遍，慢卡上单线程 HTTP 被堵几十秒。
    // 扫满上限就停并回 truncated=true，网页据此提示不完整。
    static const int LIST_SCAN_MAX = 2048;

    // 上传聚合写：multipart 每块只有 1436 字节，逐块 f.write
    // 要穿过 VFS/stdio/FatFs 三层且扇区不对齐。聚合到 16KB
    // （32 扇区）再落盘，写调用次数降到约 1/11，SD 上传明显
    // 变快、老卡写放大也小。END/ABORTED 时必须 flush/reset。
    struct UploadBufWriter {
        size_t len = 0;
        void   reset() { len = 0; }
        bool   flush(File& f) {
            if (len == 0) {
                return true;
            }
            bool ok = f && f.write(web_io_buf, len) == len;
            len     = 0;
            return ok;
        }
        bool write(File& f, const uint8_t* data, size_t n) {
            while (n > 0) {
                size_t room = sizeof(web_io_buf) - len;
                size_t take = n < room ? n : room;
                memcpy(web_io_buf + len, data, take);
                len += take;
                data += take;
                n -= take;
                if (len == sizeof(web_io_buf) && !flush(f)) {
                    return false;
                }
            }
            return true;
        }
    };
#    ifdef ENABLE_SD_CARD
    static bool     sd_upload_seen     = false;
    static bool     sd_upload_rejected = false;
    static uint32_t sd_upload_last_ms  = 0;
    static String   font_upload_error;
    static size_t   font_upload_bytes    = 0;
    static bool     font_upload_seen     = false;
    static bool     font_upload_rejected = false;
    static bool     font_upload_no_sd    = false;  // 本次失败因未插 SD 卡（回 503）
    static uint32_t font_upload_last_ms  = 0;

    // SD 剩余空间；查不到（total=0）返回 0，调用方按不足拒绝。
    static uint64_t sd_free_bytes() {
        uint64_t total = SD.totalBytes();
        uint64_t used  = SD.usedBytes();
        return total > used ? total - used : 0;
    }

    // 临时文件成功替换目标：旧文件先改名 .bak，tmp 改名到位
    // 后删 .bak；tmp 改名失败把 .bak 改回，旧文件不丢。
    // 调用方须已 claim SD。失败时 tmp 保留与否由调用方决定。
    static bool sd_commit_tmp(const String& tmp, const String& target, size_t expectedSize, String& err) {
        File t = SD.open(tmp, FILE_READ);
        bool sizeOk = t && !t.isDirectory() && t.size() == expectedSize;
        if (t) t.close();
        if (!sizeOk) { err = "uploaded file size mismatch on SD"; return false; }
        String bak = target + ".bak";
        // target/bak 是目录时绝不能动：rename 会把整个目录
        // 改名成 .bak、tmp 再占 target 名，字体库目录就这么
        // 被一次上传搬走；bak 是目录时 remove 删不掉、后续
        // rename 失败还会把旧文件留在 .bak 名下对不上。
        {
            File tf = SD.open(target, FILE_READ);
            bool targetIsDir = tf && tf.isDirectory();
            if (tf) tf.close();
            File bf = SD.open(bak, FILE_READ);
            bool bakIsDir = bf && bf.isDirectory();
            if (bf) bf.close();
            if (targetIsDir || bakIsDir) {
                err = "target or backup is a directory";
                return false;
            }
        }
        if (!SD.exists(target) && SD.exists(bak) && !SD.rename(bak, target)) {
            err = "cannot restore backup file";
            return false;
        }
        if (SD.exists(target)) SD.remove(bak);
        bool hadOld = SD.rename(target, bak);
        if (!hadOld && SD.exists(target)) {
            // 改名失败但旧文件还在 = 真失败（旧文件不存在则
            // rename 本就该失败，不是错误）
            err = "cannot backup old file";
            return false;
        }
        if (!SD.rename(tmp, target)) {
            err = (hadOld && !SD.rename(bak, target))
                ? "cannot move uploaded file into place; old file kept as .bak"
                : "cannot move uploaded file into place";
            return false;
        }
        if (hadOld) {
            SD.remove(bak);
        }
        return true;
    }

    // 等待式 claim：SD 正在挂载/探活/被别的任务短暂解析
    // （BusyParsing）时等一会儿再试，而不是立刻回 busy+空列表。
    // 旧写法开机扫字体时若撞上挂载进行中，接口回 busy、
    // libraries=[]，网页把这个结果缓存下来，表现为"SD 识别
    // 成功但字体库识别不出"，要手动重扫才好。书写/上传占用
    // （BusyPrinting/BusyUploading）是真忙，立即返回不等待。
    static SDState claim_sd_wait(SDState busy, bool& claimed, uint32_t wait_ms = 4000) {
        struct UploadWaitGuard {
            bool on;
            bool claimWait;
            ~UploadWaitGuard() {
                if (on) sd_upload_claim_waiting = false;
                if (claimWait) sd_claim_waiting--;
            }
        } waitGuard{busy == SDState::BusyUploading, !in_prescan_task()};
        if (waitGuard.on) sd_upload_claim_waiting = true;
        if (waitGuard.claimWait) sd_claim_waiting++;
        uint32_t start = millis();
        while (true) {
            SDState state = get_sd_state(true);
            if (state == SDState::Idle) {
                claimed = sd_try_claim(busy);
                if (claimed) {
                    return state;
                }
                // claim 输给刚插队的任务：按忙类型继续判断
                state = get_sd_state(false);
                if (state != SDState::BusyParsing) {
                    return state;
                }
            } else if (state != SDState::BusyParsing) {
                claimed = false;
                return state;  // NotPresent 或真忙
            }
            if ((uint32_t)(millis() - start) >= wait_ms) {
                claimed = false;
                return SDState::BusyParsing;
            }
            delay(25);
        }
    }

    // ---- 字体库发现与扫描（/fontdata/status 与 /fonts/list 共用）----
    // 库的规范位置是 /fontdata 与 /fonts/<名>/，但用户拷卡方式
    // 五花八门：解压多套一层（/fontdata/fontdata/...）、整个
    // 字体文件夹直接放根目录（/楷体/...）、大小写不同
    // （/FONTDATA）。旧代码只认规范路径，拷错一层就报"未检测
    // 到"。这里扫根目录实际条目做发现：规范位置优先，其次
    // 嵌套一层、根目录下含 latin.json 的任意目录。
    // 扫描用目录列表一次拿全 9 个分片的大小，不再逐个 open
    // （旧代码一个库 9 次 open、status 还重复查两遍）。
    static bool valid_font_lib_name(const char* name) {
        size_t len = name ? strlen(name) : 0;
        if (len == 0 || len > 48 || name[0] == '.' ||
            name[len - 1] == '.' || name[len - 1] == ' ') return false;
        for (size_t i = 0; i < len; i++) {
            uint8_t c = (uint8_t)name[i];
            if (c < 0x20 || c == '/' || c == '\\' || c == '"' || c == ':')
                return false;
            if (c == '.' && i + 1 < len && name[i + 1] == '.') return false;
        }
        return true;
    }
    static bool valid_font_lib_name(const String& name) {
        if (name.length() == 0 || name.length() > 48 || name[0] == '.' ||
            name[name.length() - 1] == '.' ||
            name[name.length() - 1] == ' ') {
            return false;  // 段尾点/空格会被 FatFs 剥掉成别名
        }
        for (size_t i = 0; i < name.length(); i++) {
            uint8_t c = (uint8_t)name[i];
            if (c < 0x20 || c == '/' || c == '\\' || c == '"' || c == ':') {
                return false;
            }
        }
        return name.indexOf("..") < 0;
    }
    static String font_lib_path(const String& lib) {
        return "/fonts/" + lib;  // 约定：字体库全存 fonts/（含 fontdata）
    }

    // 一个库 9 个分片的扫描结果：[0]=latin，[1..8]=medians/2..9。
    // rel 是实际相对路径（可能是 .json.gz，发送时固件优先发 gz，
    // 检测也应认 gz，否则只有 gz 时误报缺片）。
    struct FontLibScan {
        bool     dirExists    = false;
        bool     present[9]   = {};
        bool     gz[9]        = {};  // 只记是否 .gz，路径按 canonical 现拼（曾 9 String/库常驻打碎堆）
        uint32_t size[9]      = {};
        uint32_t mtime[9]     = {};
        int      presentCount = 0;
        bool     complete() const { return presentCount == 9; }
    };
    static const char* font_rel_canonical(int idx) {
        static const char* rels[9] = { "latin.json",     "medians/2.json", "medians/3.json",
                                       "medians/4.json", "medians/5.json", "medians/6.json",
                                       "medians/7.json", "medians/8.json", "medians/9.json" };
        return rels[idx];
    }
    static void font_rel_append(String& out, int idx, bool gz) {
        out += font_rel_canonical(idx);
        if (gz) out += ".gz";
    }
    // 目录条目名取基名（VFSImpl 的 name() 是完整路径）。
    static String entry_basename(const String& name) {
        String n = name;
        while (n.length() > 1 && n.endsWith("/")) {
            n = n.substring(0, n.length() - 1);
        }
        int pos = n.lastIndexOf('/');
        return pos >= 0 ? n.substring(pos + 1) : n;
    }
    // 条目名基名指针（name() 是完整路径）：原地比较，目录里
    // 条目多时省每条两次 String 分配（basename+toLowerCase）。
    static const char* entry_basename_ptr(const char* name) {
        if (!name) {
            return "";
        }
        const char* slash = strrchr(name, '/');
        return slash ? slash + 1 : name;
    }
    // 字体发现是否不完整（deadline 到期或扫描上限截断）：
    // discover_font_libs 开始时清零，任一环节没扫完置位，
    // discover_font_libs_cached 据此决定不缓存（见下）。
    static bool font_discover_incomplete = false;
    static bool font_discover_truncated = false;
    static bool font_discover_expired(uint32_t deadline) {
        // 发现扫描每条目都查这里，顺带泵 WS 并周期性让出
        // CPU：慢卡扫满 4s 上限期间状态通道不被堵断、其它
        // 任务不被饿死（均 50ms 节流）。
        Web_Server::ws_pump();
        static uint32_t lastYield = 0;
        if ((uint32_t)(millis() - lastYield) >= 50) {
            lastYield = millis();
            COMMANDS::wait(0);
            scan_wait_http();
            vTaskDelay(1);
        }
        if (scan_should_abort() || scan_yield_to_web()) return true;
        return deadline != 0 && (int32_t)(millis() - deadline) >= 0;
    }
    // 扫一个库目录。调用方须已 claim SD。deadline=0 表示无
    // 时限（删库前单库核查走这条）；发现流程传入全程共用的
    // deadline，根目录/medians 两段扫描都受它约束——旧代码
    // deadline 只查根目录一处，后面每库两级目录各扫 256 条
    // 不受限，慢卡上 4 秒上限形同虚设、单线程服务器被堵死。
    static FontLibScan scan_font_lib(const String& path, uint32_t deadline = 0) {
        FontLibScan scan;
        // 库根目录：找 latin.json(.gz)；.gz 只在没有 plain 时用。
        File dir = SD.open(path);
        if (!dir || !dir.isDirectory()) {
            bool isFile = dir && !dir.isDirectory();
            if (dir) dir.close();
            if (!isFile && SD.exists(path)) font_discover_incomplete = true;
            return scan;
        }
        scan.dirExists = true;
        File entry     = dir.openNextFile();
        int  scanned   = 0;
        while (entry && scanned < 256) {
            if (font_discover_expired(deadline)) {
                // latin 已找到（plain/gz 任一）时根目录再扫也
                // 只是找 plain 替换 gz，库已完整识别，不算
                // 不完整，免得发现结果永远不进缓存反复重扫
                if (!scan.present[0]) font_discover_incomplete = true;
                break;
            }
            scanned++;
            if (!entry.isDirectory()) {
                const char* base = entry_basename_ptr(entry.name());
                if (strcasecmp(base, "latin.json") == 0 && entry.size() > 0) {
                    scan.present[0] = true;
                    scan.size[0]    = entry.size();
                    scan.mtime[0]   = (uint32_t)entry.getLastWrite();
                    scan.gz[0] = false;
                    entry.close();
                    break;  // plain latin 已找到，根目录其余条目无关
                } else if (strcasecmp(base, "latin.json.gz") == 0 && entry.size() > 0 && !scan.present[0]) {
                    scan.present[0] = true;
                    scan.size[0]    = entry.size();
                    scan.mtime[0]   = (uint32_t)entry.getLastWrite();
                    scan.gz[0]      = true;
                }
            }
            entry.close();
            entry = dir.openNextFile();
        }
        if (entry) {
            // 扫满 256 上限仍有条目且 latin 还没找到：结果
            // 可能漏片，算不完整。latin 已找到（plain 主动
            // break，或 gz 已在手）是找全了，不算截断。
            if (scanned >= 256 && !scan.present[0]) {
                font_discover_incomplete = true;
            }
            entry.close();  // 扫满上限/到期时多打开的那个
        }
        dir.close();
        // medians 子目录：一次列表拿 2~9.json(.gz) 全部大小。
        // FatFs 路径大小写不敏感，MEDIANS 也能这样打开。
        if (font_discover_expired(deadline)) {
            font_discover_incomplete = true;
            for (int i = 0; i < 9; i++) {
                if (scan.present[i]) {
                    scan.presentCount++;
                }
            }
            return scan;
        }
        File mdir = SD.open(path + "/medians");
        if (mdir && mdir.isDirectory()) {
            entry   = mdir.openNextFile();
            scanned = 0;
            while (entry && scanned < 256) {
                if (font_discover_expired(deadline)) {
                    int have = 0;
                    for (int k = 1; k < 9; k++) have += scan.present[k] ? 1 : 0;
                    if (have < 8) font_discover_incomplete = true;
                    break;
                }
                scanned++;
                if (!entry.isDirectory()) {
                    const char* base   = entry_basename_ptr(entry.name());
                    size_t      blen   = strlen(base);
                    bool        gz     = blen == 9 && strcasecmp(base + 1, ".json.gz") == 0;
                    bool        plain  = blen == 6 && strcasecmp(base + 1, ".json") == 0;
                    if ((gz || plain) && base[0] >= '2' && base[0] <= '9' &&
                        entry.size() > 0) {
                        int idx = base[0] - '2' + 1;
                        // plain 优先于 gz：已记录 plain 时不被 gz 覆盖
                        if (!scan.present[idx] || !gz) {
                            scan.present[idx] = true;
                            scan.size[idx]    = entry.size();
                            scan.mtime[idx]   = (uint32_t)entry.getLastWrite();
                            scan.gz[idx] = gz;
                        }
                        if (!gz) {
                            int plain = 0;
                            for (int k = 1; k < 9; k++) {
                                plain += (scan.present[k] &&
                                          !scan.gz[k]) ? 1 : 0;
                            }
                            if (plain == 8) {
                                entry.close();
                                entry = File();
                                break;  // 8 片 plain 齐了，不再扫
                            }
                        }
                    }
                }
                entry.close();
                entry = mdir.openNextFile();
            }
            if (entry) {
                if (scanned >= 256) {
                    // 8 片已齐（plain/gz 任一）是找全了，扫满
                    // 上限只是没机会用 plain 替换 gz，不算漏片
                    int have = 0;
                    for (int k = 1; k < 9; k++) have += scan.present[k] ? 1 : 0;
                    if (have < 8) font_discover_incomplete = true;
                }
                entry.close();
            }
        }
        if ((!mdir || !mdir.isDirectory()) && SD.exists(path + "/medians")) {
            font_discover_incomplete = true;
        }
        if (mdir) {
            mdir.close();
        }
        for (int i = 0; i < 9; i++) {
            if (scan.present[i]) {
                scan.presentCount++;
            }
        }
        return scan;
    }

    static uint32_t font_preview_sig(const FontLibScan& scan);
    struct FontLibInfo {
        String      lib;   // fontdata 或库名（删除/上传用）
        String      path;  // 实际路径（可能是嵌套/根目录位置）
        FontLibScan scan;
    };
    // 发现全部字体库，返回个数（<= maxOut）。调用方须已 claim SD。
    // deadline 全程共用：根目录、/fonts 名单、每库根+medians、
    // 嵌套层扫描都查它，到期就停并置 font_discover_incomplete。
    static int discover_font_libs(FontLibInfo* out, int maxOut) {
        const uint32_t deadline = millis() + 2500;
        font_discover_incomplete = false;
        font_discover_truncated = false;
        // 先扫根目录，收集实际目录名（保留真实大小写）。
        static String rootDirs[32];  // 容量常驻，扫描串行于 scan 锁
        int    rootDirCount = 0;
        File   root         = SD.open("/");
        if (!root || !root.isDirectory()) font_discover_incomplete = true;
        if (root && root.isDirectory()) {
            File entry   = root.openNextFile();
            int  scanned = 0;
            // 不能一满 32 个目录就停扫：fontdata/fonts 排在后面时
            // 会被漏掉、字体库报未检测到。规范目录优先占位，
            // 其余目录满了就只继续找规范目录。
            while (entry && scanned < 512 && !font_discover_expired(deadline)) {
                scanned++;
                if (entry.isDirectory()) {
                    const char* base = entry_basename_ptr(entry.name());
                    if (base[0] && base[0] != '.') {
                        bool canonical = strcasecmp(base, "fontdata") == 0 ||
                                         strcasecmp(base, "fonts") == 0;
                        if (rootDirCount < 32) {
                            rootDirs[rootDirCount++] = base;
                        } else {
                            font_discover_truncated = true;
                            if (canonical) {
                            // 挤掉最后一个非规范目录给规范目录让位
                            for (int i = rootDirCount - 1; i >= 0; i--) {
                                if (!rootDirs[i].equalsIgnoreCase("fontdata") &&
                                    !rootDirs[i].equalsIgnoreCase("fonts")) {
                                    rootDirs[i] = base;
                                    break;
                                }
                            }
                            }
                        }
                    }
                }
                entry.close();
                entry = root.openNextFile();
            }
            if (entry) {
                // 到期或扫满 512 仍有条目：规范目录可能还没
                // 扫到，算不完整；但名单已满 32 且 fontdata/
                // fonts 都已占位时再扫也收不进新目录（只能
                // 挤掉非规范目录给规范目录让位，而规范目录
                // 已在），这是容量截断不是没扫完
                bool canonFull = rootDirCount >= 32;
                if (canonFull) {
                    bool hasFontdata = false, hasFonts = false;
                    for (int i = 0; i < rootDirCount; i++) {
                        hasFontdata = hasFontdata || rootDirs[i].equalsIgnoreCase("fontdata");
                        hasFonts    = hasFonts || rootDirs[i].equalsIgnoreCase("fonts");
                    }
                    canonFull = hasFontdata && hasFonts;
                }
                if (canonFull) {
                    font_discover_truncated = true;
                } else {
                    font_discover_incomplete = true;
                }
                entry.close();
            }
        }
        if (root) {
            root.close();
        }
        auto findRootDir = [&](const char* lowerName) -> const String& {
            static const String empty;
            for (int i = 0; i < rootDirCount; i++) {
                if (rootDirs[i].equalsIgnoreCase(lowerName)) {
                    return rootDirs[i];
                }
            }
            return empty;
        };
        int count = 0;
        // 在 base 与 base/<nested> 之间选更完整的一个（解压多套
        // 一层时外层只有内层目录、9 片全缺，内层才是真库）。
        auto pickBest = [&](const String& base, const String& nestedName,
                            FontLibScan& bestScan) -> String {
            FontLibScan scan = scan_font_lib(base, deadline);
            if (!scan.complete() && nestedName.length() > 0) {
                if (font_discover_expired(deadline)) {
                    font_discover_incomplete = true;  // 嵌套层没来得及看
                } else {
                    String nestedPath = base; nestedPath += "/"; nestedPath += nestedName;
                    FontLibScan nested = scan_font_lib(nestedPath, deadline);
                    if (nested.presentCount > scan.presentCount) {
                        bestScan = nested;
                        return nestedPath;
                    }
                }
            }
            bestScan = scan;
            return base;
        };
        // 1) /fontdata（实际大小写以卡上为准）
        const String& fontdataDir = findRootDir("fontdata");
        if (fontdataDir.length() > 0 && count < maxOut && font_discover_expired(deadline)) {
            font_discover_incomplete = true;
        } else if (fontdataDir.length() > 0 && count < maxOut) {
            FontLibScan scan;
            String      path = pickBest("/" + fontdataDir, fontdataDir, scan);
            if (scan.dirExists) {
                out[count].lib  = "fontdata";
                out[count].path = path;
                out[count].scan = scan;
                count++;
            }
        }
        // 2) /fonts/<名>/
        const String& fontsDirName = findRootDir("fonts");
        if (fontsDirName.length() > 0) {
            static String names[16];
            int    nameCount = 0;
            File   fontsDir  = SD.open("/" + fontsDirName);
            if (!fontsDir || !fontsDir.isDirectory()) font_discover_incomplete = true;
            if (fontsDir && fontsDir.isDirectory()) {
                File entry   = fontsDir.openNextFile();
                int  scanned = 0;
                while (entry && nameCount < 16 && scanned < 256 && !font_discover_expired(deadline)) {
                    scanned++;
                    if (entry.isDirectory()) {
                        const char* base = entry_basename_ptr(entry.name());
                        if (valid_font_lib_name(base)) {
                            names[nameCount++] = base;
                        }
                    }
                    entry.close();
                    entry = fontsDir.openNextFile();
                }
                if (entry) {
                    // 到期/扫满 256 仍有条目算不完整；nameCount
                    // 已满 16 是名单上限找全了（再扫也收不进），
                    // 只算截断不算不完整，免得结果永远不缓存
                    if (nameCount >= 16) {
                        font_discover_truncated = true;
                    } else if (font_discover_expired(deadline) || scanned >= 256) {
                        font_discover_incomplete = true;
                    }
                    entry.close();
                }
            }
            if (fontsDir) {
                fontsDir.close();
            }
            if (count + nameCount > maxOut) font_discover_truncated = true;
            for (int i = 0; i < nameCount && count < maxOut; i++) {
                if (font_discover_expired(deadline)) {
                    font_discover_incomplete = true;
                    break;
                }
                FontLibScan scan;
                String      path = pickBest("/" + fontsDirName + "/" + names[i], names[i], scan);
                if (scan.dirExists) {
                    out[count].lib  = names[i];
                    out[count].path = path;
                    out[count].scan = scan;
                    count++;
                }
            }
            for (int i = 0; i < 16; i++) string_release(names[i]);
        }
        // 3) 根目录下其他含字体分片的目录（整个字体文件夹直接
        // 放根目录的拷法）。含 latin 或至少 4 个 medians 才算库，
        // 免得把 writing/webui 之类目录误列进来。
        if (count >= maxOut && rootDirCount > 2) font_discover_truncated = true;
        for (int i = 0; i < rootDirCount && count < maxOut; i++) {
            if (rootDirs[i].equalsIgnoreCase("fontdata") ||
                rootDirs[i].equalsIgnoreCase("fonts") ||
                !valid_font_lib_name(rootDirs[i])) {
                continue;
            }
            if (font_discover_expired(deadline)) {
                font_discover_incomplete = true;
                break;
            }
            FontLibScan scan;
            String      path = pickBest("/" + rootDirs[i], rootDirs[i], scan);
            if (scan.dirExists && (scan.present[0] || scan.presentCount >= 4)) {
                out[count].lib  = rootDirs[i];
                out[count].path = path;
                out[count].scan = scan;
                count++;
            }
        }
        for (int i = 0; i < 32; i++) string_release(rootDirs[i]);
        return count;
    }
    // 发现结果缓冲：17 个库带 String 数组放栈上要几 KB，网页
    // 任务栈总共 8KB，所以 static。只在网页任务、且 claim SD
    // 期间使用，不存在并发重入。
    static const int FONT_LIB_MAX = 8;  // 内存优先：8 库够用（曾 17）
    static FontLibInfo font_libs_buf[FONT_LIB_MAX];
    // 发现结果按卡常驻缓存（老老鼠定版策略）：字体库只在
    // 上电（或换卡）时全扫一次，之后不周期重扫——扫根目录
    // +每库两级目录在慢卡上要秒级、字数统计更久。上传/删除
    // 一个库只重扫那一个库并更新本缓冲（见 font_request_
    // rescan）；手动重新检测带 ?force=1 才全量重扫。
    // 不完整结果（deadline 到期/扫描上限截断，可能漏库漏片）
    // 不进缓存：本次回已扫到的部分，下轮预扫描重试到完整。
    static uint32_t font_libs_cache_ms    = 0;
    static int      font_libs_cache_count = 0;
    static bool     font_libs_cache_valid = false;
    static uint32_t font_libs_cache_gen   = 0;  // 生成时的挂载代次
    static uint32_t font_libs_cache_card  = 0;  // 生成时的卡身份，同一张卡重挂仍命中
    // 定义在字体库管理段；前面的删文件/上传接口也要失效缓存
    static void glyph_cache_invalidate(const String& pathPrefix);
    // 缓冲是否对应当前卡：卡身份对得上（同一张卡拔插/重挂
    // 不重扫）；卡身份读不出（0）时退回挂载代次比对。
    static bool font_libs_cache_current() {
        if (!font_libs_cache_valid) {
            return false;
        }
        uint32_t card = sd_card_id();
        return card != 0 && font_libs_cache_card == card;
    }
    // 热插拔增量对比：插卡后保留旧库清单，只重新发现目录
    // 清单与旧清单对比（增/删/改），未变库不重抽预览、不
    // 重数字数（预览按签名、字数按路径+大小+卡身份缓存，
    // 天然只更新变化项）；同大小改内容无法靠清单发现。
    static volatile bool font_insert_compare = false;
    static volatile bool sd_insert_compare   = false;
    static int      discover_font_libs_cached(bool force = false) {
        if (!force && !font_insert_compare && font_libs_cache_valid &&
            font_libs_cache_card != 0 &&
            font_libs_cache_card == sd_card_id() &&
            font_libs_cache_gen != sd_card_generation()) {
            // 同卡重挂代次变了：忙/运动期可能错过拔卡事件，
            // 卡上文件可能被改，走增量对比不吃旧清单
            font_insert_compare = true;
        }
        if (!force && !font_insert_compare &&
            font_libs_cache_current()) {
            font_discover_incomplete = false;
            return font_libs_cache_count;
        }
        // 对比基线：旧清单先拷出，发现结果写回同一缓冲
        FontLibInfo* oldLibs = nullptr;  // 只为增量对比临时拷，完事释放
        if (font_insert_compare && font_libs_cache_valid) {
            oldLibs = new (std::nothrow) FontLibInfo[FONT_LIB_MAX];
        }
        int oldCount = 0;
        if (oldLibs) {
            oldCount = font_libs_cache_count;
            for (int i = 0; i < oldCount; i++) {
                oldLibs[i] = font_libs_buf[i];
            }
        }
        font_libs_cache_count = discover_font_libs(font_libs_buf, FONT_LIB_MAX);
        if (font_insert_compare && !font_discover_incomplete) {
            font_insert_compare = false;
            int added = 0, removed = 0, changed = 0, same = 0;
            for (int i = 0; i < font_libs_cache_count; i++) {
                int at = -1;
                for (int k = 0; k < oldCount; k++) {
                    if (oldLibs[k].path == font_libs_buf[i].path) {
                        at = k;
                        break;
                    }
                }
                if (at < 0) {
                    added++;
                    continue;
                }
                bool diff = false;
                for (int idx = 0; idx < 9; idx++) {
                    diff = diff ||
                           oldLibs[at].scan.present[idx] !=
                               font_libs_buf[i].scan.present[idx] ||
                           oldLibs[at].scan.size[idx] !=
                               font_libs_buf[i].scan.size[idx];
                }
                if (diff) {
                    changed++;
                } else {
                    same++;
                }
            }
            for (int k = 0; k < oldCount; k++) {
                bool found = false;
                for (int i = 0; i < font_libs_cache_count; i++) {
                    found = found ||
                            font_libs_buf[i].path == oldLibs[k].path;
                }
                if (!found) {
                    removed++;
                }
            }
            grbl_sendf(CLIENT_SERIAL,
                       "[MSG:Font libs compare +%d -%d ~%d =%d]\r\n",
                       added, removed, changed, same);
        }
        delete[] oldLibs;  // 对比副本不常驻：17 库 String 容量留着打碎堆
        font_libs_cache_ms    = millis();
        font_libs_cache_gen   = sd_card_generation();
        font_libs_cache_card  = sd_card_id();
        font_libs_cache_valid = !font_discover_incomplete;
        return font_libs_cache_count;
    }

    // ---- 上电预扫描快照缓存 ----
    // 四个列表接口（/fontdata/status、/fonts/list、/sd/list 整
    // 棵目录树、/flash/list）的 JSON 快照：后台在 handle() 空闲时预
    // 扫，网页打开直接回快照，不再每次现扫堵单线程 HTTP。
    // 扫描策略（老老鼠定版）：字体库只上电（或换卡）全扫一
    // 次、字数全数完进缓冲，之后不周期扫字体库，上传/删除
    // 一个库只扫那一个库更新缓冲；SD 整树/Flash 上电扫一次、
    // 之后不周期重扫（老老鼠定版）。字体/SD/Flash 快照
    // 均无 TTL（按卡身份/失效入口认，换卡失效）；未挂载
    // 结果只缓存 5s，插卡后尽快认；busy 结果不缓存；发现
    // 扫描不完整（deadline 到期/截
    // 断）不缓存，免得半截库表被当真；fonts 的
    // glyphsPending=true 时 handler 不回缓存（须
    // 重扫续数，否则网页轮询永远推进不了字数），后台则继续数
    // 到完为止。SD 递归扫全部子目录、每目录一份快照（上限
    // 96 目录/总扫 2048 条/深度 8，超限标 truncated），手动
    // 刷新（force）任意目录都整树重扫，进子目录直接回快照。
    // 只存 RAM 不落 NVS：列表落盘易陈旧（换卡/拔卡后还报旧目
    // 录）且定期刷新写 NVS 磨损；字数已有 SPIFFS 持久缓存，
    // 重启后预扫描靠它免重扫几 MB，列表本身现扫一轮即可。
    struct PrescanSnap {
        String   json;
        uint32_t ms            = 0;  // 生成时刻
        uint32_t gen           = 0;  // 生成时挂载代次，换卡/重挂失效
        uint32_t card          = 0;  // 生成时卡身份，字体快照按它认（同卡重挂不失效）
        bool     valid         = false;
        bool     mounted       = true;   // false=未挂载结果，TTL 缩短
        bool     glyphsPending = false;  // 仅 fonts 快照用
        bool     sdBound       = true;   // false=Flash 快照，与 SD 卡身份无关
    };
    // 复用 scratch：builder/handler 的 JSON 串容量常驻保留，
    // 每轮只清长度不释放。旧写法每轮局部 String 分配-释放
    // （续数轮 100ms 一轮重拼 fonts JSON），堆被打碎到
    // largest 1-5KB。builder 串行于 scan 锁、handler 串行
    // 于 core 1，各一份足够。开机预分配见 heap_prealloc。
    static String build_scratch;
    static String http_scratch;
    static void   heap_prealloc();
    static PrescanSnap snap_fontdata;
    static PrescanSnap snap_fonts;
    static PrescanSnap snap_flash;
    static volatile uint32_t snap_epoch_fonts = 0;
    static volatile uint32_t snap_epoch_flash = 0;
    static volatile uint32_t snap_epoch_sd = 0;
    static const uint32_t SNAP_TTL_MS        = 660000;  // 11 分钟
    static const uint32_t SNAP_TTL_NOCARD_MS = 5000;
    // 调用方须已持 snap_mux（fresh 判断与拷贝 JSON 必须同一
    // 把锁内完成，分开加锁中间快照可能被失效/换成新卡的，
    // 拷到的就是刚判新鲜的那份之外的旧数据）
    static bool snap_fresh_locked(const PrescanSnap& snap) {
        if (!snap.valid) return false;
        // Flash 快照不耦合 SD 身份：换卡/拔卡不该让 Flash
        // 列表失效，生成途中卡身份变了也不该拒绝存入
        if (snap.sdBound && snap.gen != sd_card_generation()) return false;
        // 已挂载快照无 TTL（老老鼠定版）：上电预扫描进缓冲，
        // 切换只回缓冲；手动刷新/删加字体库/上传 G-code/
        // 删文件/拔插卡由失效入口清掉后才重扫一次。
        // 未挂载结果仍只缓存 5s，插卡后尽快认。
        if (snap.mounted) return true;
        return (uint32_t)(millis() - snap.ms) < SNAP_TTL_NOCARD_MS;
    }
    static bool snap_fresh_font_locked(const PrescanSnap& snap) {
        if (!snap.valid) {
            return false;
        }
        if (!snap.mounted) {
            return (uint32_t)(millis() - snap.ms) < SNAP_TTL_NOCARD_MS;
        }
        uint32_t card = sd_card_id();
        return card != 0 && snap.card == card &&
               snap.gen == sd_card_generation();
    }
    // String::concat(ptr,len) 是 protected；分段拷进栈缓冲
    // 再 +=，避免整段临时 String 拷贝打碎堆
    static void string_append_range(String& out, const char* ptr, size_t len) {
        char buf[257];
        while (len > 0) {
            size_t take = len < 256 ? len : 256;
            memcpy(buf, ptr, take); buf[take] = 0;
            out += buf; ptr += take; len -= take;
        }
    }
    static void snap_cached_json_locked(const PrescanSnap& snap, String& out) {
        out = "";
        if (!snap.json.endsWith("}")) { out = snap.json; return; }
        out.reserve(snap.json.length() + 40);
        string_append_range(out, snap.json.c_str(), snap.json.length() - 1);
        out += ",\"cached\":true,\"cacheAgeMs\":";
        append_u32(out, (uint32_t)(millis() - snap.ms));
        out += "}";
    }
    // fresh 判断+拷贝同一持锁；font=true 用字体口径（无 TTL
    // 按卡认），requireDone 时 glyphsPending 的快照不回
    // （网页靠轮询续数）。命中返回 true 且 out 为带 cached
    // 标记的 JSON。
    static bool snap_fresh_copy(const PrescanSnap& snap, bool font,
                                bool requireDone, String& out) {
        MuxLock lock(snap_mux);
        bool fresh = font ? snap_fresh_font_locked(snap)
                          : snap_fresh_locked(snap);
        if (!fresh || (requireDone && snap.glyphsPending)) return false;
        snap_cached_json_locked(snap, out);
        return true;
    }
    // 忙时兜底拷贝：忽略 TTL/字数未完，只要还是当前卡的
    // 快照就回旧数据，胜过 busy+空表被网页缓存/超时。
    static bool snap_stale_copy(const PrescanSnap& snap, String& out) {
        MuxLock lock(snap_mux);
        if (!snap.valid || !snap.json.length()) return false;
        if (snap.sdBound && snap.mounted &&
            (snap.card != sd_card_id() ||
             snap.gen != sd_card_generation())) return false;
        snap_cached_json_locked(snap, out);
        return true;
    }
    static bool snap_glyphs_pending() {
        MuxLock lock(snap_mux);
        return snap_fonts.valid && snap_fonts.glyphsPending;
    }
    // 字体快照无 TTL（snap_fresh_font_locked）：上电扫完一直
    // 用，上传/删库时单库更新缓冲；只有换卡（卡身份变）/
    // 拔卡才失效，未挂载结果仍只缓存 5s 以便插卡后尽快认。
    // builder 结果：busy=true 表示 SD 真忙/解析中（不进快照，
    // 后台本阶段稍后重试）；cacheable=false 且非 busy 表示结果
    // 不完整（不进快照但不重试，本轮照常推进）。
    struct SnapBuild {
        bool cacheable     = false;
        bool busy          = false;
        bool mounted       = true;
        bool glyphsPending = false;
        bool onlyPending   = false;  // 单库模式下待扫库字数未完
        bool sdBound       = true;  // false=Flash builder，不认 SD 身份
        uint32_t epoch = 0;
        uint32_t gen = 0;
        uint32_t card = 0;
        uint32_t builtMs = 0;
        bool captured = false;
    };
    static void snap_capture(SnapBuild& b, uint32_t epoch) {
        b.epoch = epoch; b.gen = sd_card_generation();
        b.card = sd_card_id(); b.builtMs = millis(); b.captured = true;
    }
    static void snap_store(PrescanSnap& snap, const String& json, const SnapBuild& b) {
        MuxLock lock(snap_mux);
        if (!b.cacheable) return;
        // 低堆拼出的半截 JSON 不进无 TTL 快照，否则永久
        // 服务截断数据；超 24KB 也不缓存，保 largest 给 WS
        if (!json.endsWith("}") || json.length() > 24576) return;
        uint32_t curEpoch = (&snap == &snap_flash) ? snap_epoch_flash : snap_epoch_fonts;
        if (b.captured && b.epoch != curEpoch) return;
        if (b.sdBound && b.mounted && b.captured && b.card &&
            sd_card_id() != b.card) return;
        if (b.sdBound && !b.mounted && b.captured &&
            sd_card_id() != 0) return;
        snap.json          = json;
        snap.ms            = b.captured ? b.builtMs : millis();
        snap.gen           = b.sdBound
                                 ? (b.captured ? b.gen : sd_card_generation())
                                 : 0;
        snap.card          = b.sdBound
                                 ? (b.captured ? b.card : sd_card_id())
                                 : 0;
        snap.mounted       = b.mounted;
        snap.glyphsPending = b.glyphsPending;
        snap.sdBound       = b.sdBound;
        snap.valid         = true;
    }
    // 回缓存时注入标记（snap_cached_json_locked），实测能
    // 看出是快照及年龄；一律经 snap_fresh_copy 同锁拷贝。
    // SD 整树快照：每目录一份（path 无尾斜杠，根为 "/"）。
    static const int SD_SNAP_DIR_MAX = 24;  // 96 份 x3 数组常驻太占堆
    struct SdDirSnap {
        String      path;
        PrescanSnap snap;
    };
    // 堆分配不用静态数组：96 份快照静态放 BSS 会溢出 dram
    static SdDirSnap* snap_sd_dirs      = nullptr;
    static int        snap_sd_dir_count = 0;
    static bool snap_sd_ensure() {
        SdDirSnap* fresh = nullptr;
        { MuxLock lock(snap_mux); if (snap_sd_dirs) return true; }
        fresh = new (std::nothrow) SdDirSnap[SD_SNAP_DIR_MAX];
        MuxLock lock(snap_mux);
        if (!snap_sd_dirs) snap_sd_dirs = fresh; else delete[] fresh;
        return snap_sd_dirs != nullptr;
    }
    static SdDirSnap* snap_sd_find(const String& path) {
        for (int i = 0; snap_sd_dirs && i < snap_sd_dir_count; i++) {
            if (snap_sd_dirs[i].path == path) {
                return &snap_sd_dirs[i];
            }
        }
        return nullptr;
    }
    static void snap_sd_invalidate_all() {
        MuxLock lock(snap_mux);
        snap_epoch_sd++;
        for (int i = 0; snap_sd_dirs && i < snap_sd_dir_count; i++) {
            string_release(snap_sd_dirs[i].path);
            string_release(snap_sd_dirs[i].snap.json);
            snap_sd_dirs[i].snap.valid = false;
        }
        snap_sd_dir_count = 0;
    }
    // 失效入口：SD 内容变了只失效整树列表，字体表走单库
    // 待扫更新缓冲（不全量失效）；Flash 增删只动 flash 表。
    static void snap_invalidate_fonts() {
        MuxLock lock(snap_mux);
        snap_epoch_fonts++;
        snap_fonts.valid    = false;
        snap_fontdata.valid = false;
        string_release(snap_fonts.json);
        string_release(snap_fontdata.json);
    }
    static void snap_invalidate_flash() {
        MuxLock lock(snap_mux);
        snap_epoch_flash++;
        snap_flash.valid = false;
        string_release(snap_flash.json);
    }
    static void snap_invalidate_spiffs_file(const String& path) {
        snap_invalidate_flash();
        String lower = path; lower.toLowerCase();
        if (lower == "/font.bin" || lower == "/font.bin.gz") snap_invalidate_fonts();
    }
    // 字体库上电全扫是否已完成（发现完整+字数全数完），按卡
    // 身份记：同一张卡重挂不重扫，换卡自动重扫一次。完成
    // 后预扫描周期轮只扫 SD 整树/Flash，不再碰字体库。
    static volatile bool font_boot_done = false;
    static uint32_t font_boot_card = 0;
    static bool font_boot_current() {
        return font_boot_done && font_boot_card != 0 &&
               font_boot_card == sd_card_id();
    }
    // 单库待扫队列：上传/删除一个字体库只登记那一个库，
    // 由预扫描或下一个字体接口只扫它并更新缓冲+快照，其余
    // 库不扫。登记时调用方还占着 SD（上传/删除 handler 内），
    // 这里只记名不碰卡。队列满（极少）退回全量失效重扫。
    struct FontRescanReq {
        String lib;
        String path;
        bool   scanned = false;  // 目录已扫、只剩字数续数时不重扫目录
    };
    static FontRescanReq font_rescan_queue[8];
    static volatile int  font_rescan_count = 0;  // 对齐 int 读写原子，快读不加锁
    static bool font_rescan_pending() { return font_rescan_count > 0; }
    static void font_request_rescan(const String& lib, const String& path) {
        // 队列与执行方（预扫描/handler 单库更新）共用 scan
        // 锁串行；调用方占 SD claim 时扫描撞忙退避，不死等。
        MuxLock lock(scan_mux, 2000);
        if (!lock.locked) {
            // 预扫描长阶段占锁：不堵 handler，标记全量重扫
            font_libs_cache_valid = false;
            font_boot_done        = false;
            snap_invalidate_fonts();
            return;
        }
        for (int i = 0; i < font_rescan_count; i++) {
            // 以 path 为键不以 lib 名为键：同名库可同时存在
            // 于 /楷体 与 /fonts/楷体，按名去重会把两个库的
            // 待扫合并成一个、另一个永远不更新。FAT 大小写
            // 不敏感，路径比较也按不敏感（/Fonts/楷体 与
            // /fonts/楷体 是同一个库）。
            if (font_rescan_queue[i].path.equalsIgnoreCase(path)) {
                font_rescan_queue[i].lib     = lib;
                font_rescan_queue[i].scanned = false;  // 又有新分片，目录要重扫
                return;
            }
        }
        if (font_rescan_count >= 8) {
            font_libs_cache_valid = false;
            font_boot_done        = false;
            snap_invalidate_fonts();
            return;
        }
        font_rescan_queue[font_rescan_count].lib     = lib;
        font_rescan_queue[font_rescan_count].path    = path;
        font_rescan_queue[font_rescan_count].scanned = false;
        font_rescan_count++;
    }
    // 执行单库待扫（定义在 build_fonts_json 之后）；返回
    // true=队列已清（含字数数完），false=忙/字数未完下轮续。
    static bool font_apply_pending_rescan(bool waitClaim, uint32_t countBudgetMs);
    // builder 共用 claim：waitClaim=true 走等待式 claim（handler
    // 用，撞上挂载/解析等它完成，不回 busy+空表）；false 只试
    // 一次（后台用，忙就跳过本阶段下轮再来，绝不堵网页任务等
    // SD）。get_sd_state(true) 在 Idle/NotPresent 时会探活/试挂
    // 载——开机预扫描正靠它把卡挂上；Busy* 原样返回不碰卡。
    static SDState claim_sd_for_build(bool waitClaim, bool& claimed) {
        if (waitClaim) {
            return claim_sd_wait(SDState::BusyParsing, claimed);
        }
        SDState state = get_sd_state(true);
        claimed       = state == SDState::Idle && sd_try_claim(SDState::BusyParsing);
        if (!claimed && state == SDState::Idle) {
            state = get_sd_state(false);  // claim 输给插队者，按其忙类型报
        }
        return state;
    }
    // builder 前置声明：定义在各自 handler 段（fonts builder 要
    // 用字数缓存，定义在其后），handler 与后台预扫描共用同一份
    // 扫描逻辑，不复制。force 绕过字体发现缓存（换卡重检）。
    static SnapBuild build_fontdata_json(String& out, bool force, bool waitClaim);
    static SnapBuild build_fonts_json(String& out, bool force, bool waitClaim,
                                      uint32_t countBudgetMs = 2500,
                                      const FontRescanReq* onlyQueue = nullptr,
                                      int onlyCount = 0);
    static SnapBuild build_flash_json(String& out);
    // 递归扫整棵 SD 目录树并刷新全部目录快照，out 回 wantPath
    // 那份；wantPath 不存在/非目录时 notDir=true，handler 回
    // 404（与旧行为一致）。wantPath 排队首先扫，超上限时它
    // 也保证有快照。
    static SnapBuild build_sd_tree(const String& wantPath, String& out, bool waitClaim, bool& notDir, bool dirOnly = true);
#    endif
#    ifndef ENABLE_SD_CARD
    // /files 的 Flash 删/传不在 SD 守卫内，无 SD 构建时失效为空操作
    static void snap_invalidate_flash() {}
    static void snap_invalidate_spiffs_file(const String&) {}
#endif


    //Root of Webserver/////////////////////////////////////////////////////

#    ifdef ENABLE_SD_CARD
    // 写字机：从 SD 卡流式发送一个静态文件。
    // 字体分片最大约 1.4MB，整文件读进内存会爆，所以分块边读边发。
    // path 是 SD 卡上的绝对路径，如 /webui/index.html、/fontdata/medians/4.json。
    // 同名 .gz 存在时优先发压缩版并带 Content-Encoding: gzip 头。
    // 文件不存在或 SD 真忙（正在书写/上传）时返回 false，由调用方
    // 决定回退或报错；只是挂载/解析中则等它完成再发，免得开机
    // 首次加载分片撞上挂载就 404。
    bool Web_Server::send_sd_file(const String& path, bool noEtag,
                                  int* errCode) {
        if (errCode) *errCode = 404;
        bool claimed = false;
        claim_sd_wait(SDState::BusyReading, claimed, 3000);  // 只读发送，见 SDState::BusyReading
        if (!claimed) {
            // 忙/未挂载回 503 与真不存在 404 分开：旧写法一律
            // 404，网页把暂时忙当文件缺失进 60s 负缓存，
            // 字体分片明明在卡上却一直报 404 加载失败。
            if (errCode) *errCode = 503;
            return false;
        }
        // 直接试开 .gz 再试原文件：旧写法 exists(.gz)+exists(原)
        // +open 三次目录查找，每次都是 FatFs 目录扫描，字体
        // 分片连发 9 个时白白多 18 次。path 本身以 .gz 结尾时
        // 不再叠一层 .gz.gz。空 .gz（上传中断/拷卡半成品）一律
        // 回退未压缩版：旧写法直请求 .gz 时空文件也照发 200+
        // gzip 头，浏览器解压空体直接报错，明明有 plain 可用。
        File   file;
        bool   gzipped       = false;
        String effectivePath = path;  // 实际供文件路径（定 Content-Type）
        if (!path.endsWith(".gz")) {
            file = SD.open(path + ".gz", FILE_READ);
            if (file && !file.isDirectory() && file.size() > 0) {
                gzipped = true;
            } else {
                if (file) {
                    file.close();
                }
                file = SD.open(path, FILE_READ);
            }
        } else {
            file = SD.open(path, FILE_READ);
            if (file && !file.isDirectory() && file.size() > 0) {
                gzipped = true;
            } else {
                if (file) {
                    file.close();
                }
                effectivePath = path.substring(0, path.length() - 3);
                file          = SD.open(effectivePath, FILE_READ);
            }
        }
        if (!file || file.isDirectory() || file.size() == 0) {
            if (file) {
                file.close();
            }
            sd_release_claim(SDState::BusyReading);
            return false;
        }
        // ETag 复验：字体分片每次开页面都重拉 9 片共几 MB，
        // no-cache+ETag 让浏览器带 If-None-Match 来问，文件没变
        // 回 304 免整片重读 SD+重发；上传替换后大小/时间变，
        // ETag 跟着变不会吃旧分片。
        String etag = "\"" + String(file.size()) + "-"
                      + String((uint32_t)file.getLastWrite())
                      + (gzipped ? "-gz" : "") + "\"";
        // noEtag（首页 SD 回退）：ETag 只由大小+修改时间组成，
        // 换了同大小页面或时间没变时会 304 让浏览器继续用
        // 旧页，表现为烧了新版还是旧界面。首页不走复验。
        if (!noEtag && _webserver->header("If-None-Match") == etag) {
            file.close();
            _webserver->sendHeader("ETag", etag);
            _webserver->sendHeader("Cache-Control",
                (path.indexOf("/medians/") >= 0 || path.indexOf("latin.json") >= 0)
                    ? "public, max-age=86400" : "no-cache");
            _webserver->send(304, getContentType(effectivePath), "");
            sd_release_claim(SDState::BusyReading);
            return true;
        }
        if (!noEtag) {
            _webserver->sendHeader("ETag", etag);
        }
        _webserver->setContentLength(file.size());
        if (gzipped) {
            _webserver->sendHeader("Content-Encoding", "gzip");
        }
        // 字体分片带版本参数（?v=库总字节）请求，浏览器可缓存
        // 一天免重拉整片；换库大小变 URL 跟着变，不吃旧片。
        _webserver->sendHeader("Cache-Control", noEtag ? "no-store"
            : (path.indexOf("/medians/") >= 0 || path.indexOf("latin.json") >= 0)
                ? "public, max-age=86400" : "no-cache");
        _webserver->send(200, getContentType(effectivePath), "");
        // 16KB 块（共用 web_io_buf）。按剩余大小读以区分 EOF
        // 与读错误；client.write 返回值必须查：旧代码不查，
        // 客户端断开/TCP 写不满时静默丢字节，浏览器拿到截断
        // 的分片却以为完整（Content-Length 对不上才报错）。
        // 读错/写错时主动断开连接，让客户端明确知道截断。
        size_t total  = file.size();
        size_t sent   = 0;
        int    chunks = 0;
        bool   ioError = false;
        while (sent < total) {
            size_t want = total - sent;
            if (want > sizeof(web_io_buf)) {
                want = sizeof(web_io_buf);
            }
            int v = file.read(web_io_buf, want);
            if (v <= 0) {
                ioError = true;
                break;
            }
            if (!web_write_all(_webserver, web_io_buf, (size_t)v)) {
                ioError = true;
                break;
            }
            sent += (size_t)v;
            if (++chunks >= 8) {  // 每 128KB 让一次 CPU 并泵 WS
                chunks = 0;
                ws_pump();
                vTaskDelay(1);
            }
        }
        file.close();
        if (ioError) {
            _webserver->client().stop();
        }
        sd_release_claim(SDState::BusyReading);
        return true;
    }
#    endif

    // 长 HTTP 处理（大分片发送/扫卡/抽字/数字数）都在网页
    // 任务里同步跑，期间 handle() 不被调用、WS loop 不转：
    // 状态查询 "?" 排队、回复发不出，堵过网页 30 秒探活
    // 就被判半开主动断开重连——概率性断开的主因。长循环
    // 里周期性泵一下 WS（50ms 节流，loop 本身很轻）。
    void Web_Server::ws_pump() {
        // WS 服务器只在网页任务（core 0 handle）跑；预扫描
        // 任务调到这里直接返回，同核抢占碰 WS 内部状态会
        // 竞态。长 handler 期间靠这里泵送维持 WS。
        if (in_prescan_task()) {
            return;
        }
        static uint32_t last = 0;
        uint32_t        now  = millis();
        if (_socket_server && _setupdone && (uint32_t)(now - last) >= 50) {
            last = now;
            _socket_server->loop();
        }
    }

    void Web_Server::handle_root() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        String path        = "/index.html";
        String contentType = getContentType(path);
        String pathWithGz  = path + ".gz";
        bool   forceFallback = _webserver->hasArg("forcefallback") &&
                             _webserver->arg("forcefallback") == "yes";
        // 页面本体由 pre_build_web.py 在 uploadfs 前把
        // webui/index.html 压成 Grbl_Esp32/data/index.html.gz
        // 烧进 SPIFFS，所以 .gz 才是当前版本，必须优先。
        // 旧写法未压缩 index.html 优先：SPIFFS 里只要残留一份
        // 旧的未压缩页（早期部署/手动上传），uploadfs 烧了
        // 新 .gz 也永远盖不过它，表现为烧了新版还是旧界面。
        // 未压缩版只作 .gz 缺失时的兜底；再没有才回退 SD。
        // Cache-Control 用 no-store：no-cache 仍允许浏览器
        // 存副本再复验，旧固件无缓存头时留下的启发式缓存
        // 也可能直接复用旧页。首页 72KB，重拉代价可接受。
        if (!forceFallback) {
            File file = SPIFFS.open(pathWithGz, FILE_READ);
            bool gz   = file && !file.isDirectory() && file.size() > 0;
            if (!gz) {
                if (file) {
                    file.close();
                }
                file = SPIFFS.open(path, FILE_READ);
            }
            // 空 .gz 已在上面回退 plain；plain 也空时不供空页，
            // 继续走 SD/内嵌页回退。
            if (file && !file.isDirectory() && file.size() > 0) {
                // 串口标明页面来源：再出现旧界面时看日志就知道
                // 是 SPIFFS 的哪份、还是 SD 回退在供页。
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                               "Web page from SPIFFS %s (%lu B)",
                               gz ? "index.html.gz" : "index.html",
                               (unsigned long)file.size());
                // 注意：不要手动加 Content-Encoding: gzip 头！
                // Arduino core 的 streamFile() 对 .gz 文件会自动加，
                // 手动再加一次会变成重复头，浏览器以为双重压缩、
                // 解两次失败（ERR_CONTENT_DECODING_FAILED，整页空白）。
                _webserver->sendHeader("Cache-Control", "no-store");
                spiffsLock.unlock();  // 发送不持锁堵 core0 落盘
                _webserver->streamFile(file, contentType);
                file.close();
                return;
            }
            if (file) {
                file.close();
            }
        }
        spiffsLock.unlock();  // SD 回退/内嵌页不碰 SPIFFS
#    ifdef ENABLE_SD_CARD
        if (!forceFallback) {
            // SD 回退是旧部署方式，卡上很可能是旧页；供页时
            // 串口明确警告，并绕开 ETag 复验防浏览器吃旧缓存。
            if (send_sd_file("/webui/index.html", true) ||
                send_sd_file("/index.html", true)) {
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error,
                               "Web page from SD fallback (SPIFFS page missing, run Upload Filesystem Image)");
                return;
            }
        }
#    endif

        //if no lets launch the default content
        _webserver->sendHeader("Cache-Control", "no-store");
        _webserver->sendHeader("Content-Encoding", "gzip");
        _webserver->send_P(200, "text/html", PAGE_NOFILES, PAGE_NOFILES_SIZE);
    }

    // 系统连通性探针（电脑/手机连热点后自动发）：按各系统
    // 期望的成功响应回复。旧写法回 302 重定向，Windows/
    // Android 会把热点判定为"无 Internet/受限"，进而自动
    // 切回有网的 WiFi——表现为热点经常断开。回成功响应后
    // 系统不再主动切走；代价是不再自动弹出 captive portal
    // 页面，用户手动打开 192.168.0.1（写字机固定地址）。
    // 响应必须小：HTTP 单线程，绝不能发整页堵住真人请求。
    void Web_Server::handle_captive_probe() {
        String uri = _webserver->uri();
        _webserver->sendHeader("Cache-Control", "no-store");
        if (uri == "/ncsi.txt") {
            _webserver->send(200, "text/plain", "Microsoft NCSI");
        } else if (uri == "/connecttest.txt") {
            _webserver->send(200, "text/plain", "Microsoft Connect Test");
        } else if (uri == "/generate_204" || uri == "/gen_204") {
            _webserver->send(204, "text/plain", "");
        } else if (uri == "/hotspot-detect.html") {
            _webserver->send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
        } else {
            String loc = "http://" + WiFi.softAPIP().toString() + "/";
            _webserver->sendHeader("Location", loc);
            _webserver->send(302, "text/html", "<a href=\"" + loc + "\">open</a>");
        }
    }

    //Handle not registred path on SPIFFS neither SD ///////////////////////
    void Web_Server::handle_not_found() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->sendContent_P("HTTP/1.1 301 OK\r\nLocation: /\r\nCache-Control: no-cache\r\n\r\n");
            //_webserver->client().stop();
            return;
        }

        bool   page_not_found = false;
        String path           = _webserver->urlDecode(_webserver->uri());
        String contentType    = getContentType(path);
        String pathWithGz     = path + ".gz";

#    ifdef ENABLE_SD_CARD
        // 写字机：/fontdata/*、/fonts/<字体名>/*（字体分片）和 /webui/*
        // 直接映射 SD 卡同名路径；旧 ESP3D 的 /SD/* 前缀保留兼容
        // （去掉 /SD 后即 SD 卡路径）。path 已 urlDecode，中文/空格
        // 字体名的 %-编码到这里已还原。
        if (path.startsWith("/fontdata/") || path.startsWith("/fonts/") || path.startsWith("/webui/") ||
            path.startsWith("/SD/")) {
            String sdPath = path.startsWith("/SD/") ? path.substring(3) : path;
            // 防路径穿越：含 ".." 段（如 /fonts/../webui/x）直接 404，
            // 不碰 SD。只拦独立的 ".." 段，名字里带 .. 的文件不受影响。
            if (has_bad_path_chars(sdPath) || has_dot_segment(sdPath)) {
                _webserver->send(404, "text/plain", "cannot find " + sdPath + " on SD card (or SD busy)");
                return;
            }
            spiffsLock.unlock();  // SD 发送不持 spiffs 锁（顺序反转停滞）
            int errCode = 404;
            if (send_sd_file(sdPath, false, &errCode)) {
                return;
            }
            _webserver->send(errCode, "text/plain",
                             errCode == 503 ? "SD busy or not present"
                                            : "cannot find " + sdPath + " on SD card");
            return;
        } else
#    endif
        {
            // 直接试开 .gz 再试原文件（gz 优先不变），省 exists 扫描；
            // .gz 由 streamFile() 自动带 gzip 头，不要手动再加。
            // 空 .gz 回退未压缩：旧写法只判存在，空 .gz 照发
            // 200 空体+gzip 头；直请求 .gz 且为空时剥后缀回退。
            File file = SPIFFS.open(pathWithGz, FILE_READ);
            if (!file || file.isDirectory() || file.size() == 0) {
                if (file) {
                    file.close();
                }
                file = SPIFFS.open(path, FILE_READ);
                if ((!file || file.isDirectory() || file.size() == 0) &&
                    path.endsWith(".gz")) {
                    if (file) {
                        file.close();
                    }
                    String plain = path.substring(0, path.length() - 3);
                    file         = SPIFFS.open(plain, FILE_READ);
                    if (file && !file.isDirectory() && file.size() > 0) {
                        contentType = getContentType(plain);
                    }
                }
            }
            if (!file || file.isDirectory() || file.size() == 0) {
                if (file) {
                    file.close();
                }
                page_not_found = true;
            } else {
                spiffsLock.unlock();
                _webserver->streamFile(file, contentType);
                file.close();
                return;
            }
        }

        if (page_not_found) {
#    ifdef ENABLE_CAPTIVE_PORTAL
            if (WiFi.getMode() == WIFI_AP) {
                String contentType = PAGE_CAPTIVE;
                String stmp        = WiFi.softAPIP().toString();
                //Web address = ip + port
                String KEY_IP    = "$WEB_ADDRESS$";
                String KEY_QUERY = "$QUERY$";
                if (_port != 80) {
                    stmp += ":";
                    stmp += String(_port);
                }
                contentType.replace(KEY_IP, stmp);
                contentType.replace(KEY_IP, stmp);
                contentType.replace(KEY_QUERY, _webserver->uri());
                _webserver->send(200, "text/html", contentType);
                //_webserver->sendContent_P(NOT_AUTH_NF);
                //_webserver->client().stop();
                return;
            }
#    endif
            path        = "/404.htm";
            contentType = getContentType(path);
            pathWithGz  = path + ".gz";
            // 空 .gz 回退未压缩 404.htm，两者都空/缺失才用内嵌模板
            // （旧写法 exists(.gz) 就选它，空文件发 200 空体）。
            File file404 = SPIFFS.open(pathWithGz, FILE_READ);
            if (!file404 || file404.isDirectory() || file404.size() == 0) {
                if (file404) {
                    file404.close();
                }
                file404 = SPIFFS.open(path, FILE_READ);
            }
            if (file404 && !file404.isDirectory() && file404.size() > 0) {
                _webserver->streamFile(file404, contentType);
                file404.close();
            } else {
                if (file404) {
                    file404.close();
                }
                //if not template use default page
                contentType = PAGE_404;
                String stmp;
                if (WiFi.getMode() == WIFI_STA) {
                    stmp = WiFi.localIP().toString();
                } else {
                    stmp = WiFi.softAPIP().toString();
                }
                //Web address = ip + port
                String KEY_IP    = "$WEB_ADDRESS$";
                String KEY_QUERY = "$QUERY$";
                if (_port != 80) {
                    stmp += ":";
                    stmp += String(_port);
                }
                contentType.replace(KEY_IP, stmp);
                contentType.replace(KEY_QUERY, _webserver->uri());
                _webserver->send(200, "text/html", contentType);
            }
        }
    }

#    ifdef ENABLE_SSDP
    //http SSDP xml presentation
    void Web_Server::handle_SSDP() {
        StreamString sschema;
        if (sschema.reserve(1024)) {
            String templ = "<?xml version=\"1.0\"?>"
                           "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                           "<specVersion>"
                           "<major>1</major>"
                           "<minor>0</minor>"
                           "</specVersion>"
                           "<URLBase>http://%s:%u/</URLBase>"
                           "<device>"
                           "<deviceType>upnp:rootdevice</deviceType>"
                           "<friendlyName>%s</friendlyName>"
                           "<presentationURL>/</presentationURL>"
                           "<serialNumber>%s</serialNumber>"
                           "<modelName>ESP32</modelName>"
                           "<modelNumber>Marlin</modelNumber>"
                           "<modelURL>http://espressif.com/en/products/hardware/esp-wroom-32/overview</modelURL>"
                           "<manufacturer>Espressif Systems</manufacturer>"
                           "<manufacturerURL>http://espressif.com</manufacturerURL>"
                           "<UDN>uuid:%s</UDN>"
                           "</device>"
                           "</root>\r\n"
                           "\r\n";
            char     uuid[37];
            String   sip    = WiFi.localIP().toString();
            uint32_t chipId = (uint16_t)(ESP.getEfuseMac() >> 32);
            sprintf(uuid,
                    "38323636-4558-4dda-9188-cda0e6%02x%02x%02x",
                    (uint16_t)((chipId >> 16) & 0xff),
                    (uint16_t)((chipId >> 8) & 0xff),
                    (uint16_t)chipId & 0xff);
            String serialNumber = String(chipId);
            sschema.printf(templ.c_str(), sip.c_str(), _port, wifi_config.Hostname().c_str(), serialNumber.c_str(), uuid);
            _webserver->send(200, "text/xml", (String)sschema);
        } else {
            _webserver->send(500);
        }
    }
#    endif

    void Web_Server::_handle_web_command(bool silent) {
        //to save time if already disconnected
        //if (_webserver->hasArg ("PAGEID") ) {
        //    if (_webserver->arg ("PAGEID").length() > 0 ) {
        //       if (_webserver->arg ("PAGEID").toInt() != _id_connection) {
        //       _webserver->send (200, "text/plain", "Invalid command");
        //       return;
        //       }
        //    }
        //}
        AuthenticationLevel auth_level = is_authenticated();
        String              cmd        = "";
        if (_webserver->hasArg("plain")) {
            cmd = _webserver->arg("plain");
        } else if (_webserver->hasArg("commandText")) {
            cmd = _webserver->arg("commandText");
        } else {
            _webserver->send(200, "text/plain", "Invalid command");
            return;
        }
        // 写字机：单字符实时指令（? 查询状态、! 暂停、~ 继续、0x18 软复位）
        // 必须在 trim 之前处理——String::trim 会把 0x18 当空白删掉，
        // 急停就 silently 失效了。实时指令直接进串口缓冲，不加换行。
        if (cmd.length() == 1 && is_realtime_command((uint8_t)cmd[0])) {
            if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
                _webserver->send(401, "text/plain", "Authentication failed!\n");
                return;
            }
            bool ok = Serial2Socket.push(cmd.c_str());
            _webserver->send(200, "text/plain", ok ? "" : "Error");
            return;
        }
        //if it is internal command [ESPXXX]<parameter>
        cmd.trim();
        int ESPpos = cmd.indexOf("[ESP");
        if (ESPpos > -1) {
            if (cmd.length() > 255) {
                // 超长内部命令以前静默截断后执行（改密码/SSID
                // 被截成另一个值还报成功），明确拒绝。
                _webserver->send(413, "text/plain", "Error: command too large");
                return;
            }
            char line[256];
            strncpy(line, cmd.c_str(), 255);
            line[255] = '\0';  // strncpy 填满时不补结尾，必须手动封口
            ESPResponseStream* espresponse = silent ? NULL : new (std::nothrow) ESPResponseStream(_webserver);
            Error              err         = system_execute_line(line, espresponse, auth_level);
            String             answer;
            if (err == Error::Ok) {
                answer = "ok";
            } else {
                const char* msg = errorString(err);
                answer          = "Error: ";
                if (msg) {
                    answer += msg;
                } else {
                    answer += static_cast<int>(err);
                }
            }
            if (silent || !espresponse || !espresponse->anyOutput()) {
                _webserver->send(err != Error::Ok ? 500 : 200, "text/plain", answer);
            } else {
                espresponse->flush();
            }
            if(espresponse) delete(espresponse);
        } else {  //execute GCODE
            if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
                _webserver->send(401, "text/plain", "Authentication failed!\n");
                return;
            }
            //Instead of send several commands one by one by web  / send full set and split here
            // 限行数与总长（旧代码 sindex 是 uint8_t，超 255 行
            // 回绕成死循环/重复发送）；空行跳过不终止（旧代码遇
            // 空行即停，后面的指令全丢）。手动逐行切分 O(n)，
            // 不再用 get_Splited_Value 的 O(n^2) 重扫。
            bool hasError = false;
            if (cmd.length() > 65536) {
                _webserver->send(413, "text/plain", "Error: command too large");
                return;
            }
            int lineCount = 0;
            int pos       = 0;
            while (pos <= (int)cmd.length()) {
                int    nl   = cmd.indexOf('\n', pos);
                String scmd = nl < 0 ? cmd.substring(pos) : cmd.substring(pos, nl);
                pos         = nl < 0 ? (int)cmd.length() + 1 : nl + 1;
                if (scmd.endsWith("\r")) {
                    scmd = scmd.substring(0, scmd.length() - 1);
                }
                if (scmd.length() == 0) {
                    continue;  // 空行跳过，后面的指令照常发
                }
                if (++lineCount > 512) {
                    hasError = true;  // 超行数上限：截断并报错，不静默全发
                    break;
                }
                // 0xC2 is an HTML encoding prefix that, in UTF-8 mode,
                // precede 0x90 and 0xa0-0bf, which are GRBL realtime commands.
                if (!silent && (scmd.length() == 2) && (uint8_t)scmd[0] == 0xC2) {
                    scmd[0] = scmd[1];
                    scmd.remove(1, 1);
                }
                if (scmd.length() > 1) {
                    scmd += "\n";
                } else if (!is_realtime_command((uint8_t)scmd[0])) {
                    scmd += "\n";
                }
                if (!Serial2Socket.push(scmd.c_str())) {
                    // RX 环形缓冲 256B：推不进去说明前面的行还没
                    // 被内核消费。继续推后面的行会丢行+乱序执行
                    // 半个任务，立即停并报错，由网页重试/改脱机。
                    hasError = true;
                    break;
                }
            }
            _webserver->send(200, "text/plain", hasError?"Error":"");
        }
    }

    //login status check
    void Web_Server::handle_login() {
#    ifdef ENABLE_AUTHENTICATION
        String smsg;
        String sUser, sPassword;
        String auths;
        int    code            = 200;
        bool   msg_alert_error = false;
        //disconnect can be done anytime no need to check credential
        if (_webserver->hasArg("DISCONNECT")) {
            String cookie = _webserver->header("Cookie");
            int    pos    = cookie.indexOf("ESPSESSIONID=");
            String sessionID;
            if (pos != -1) {
                int pos2  = cookie.indexOf(";", pos);
                sessionID = cookie.substring(pos + strlen("ESPSESSIONID="), pos2);
            }
            ClearAuthIP(_webserver->client().remoteIP(), sessionID.c_str());
            _webserver->sendHeader("Set-Cookie", "ESPSESSIONID=0");
            _webserver->sendHeader("Cache-Control", "no-cache");
            String buffer2send = "{\"status\":\"Ok\",\"authentication_lvl\":\"guest\"}";
            web_send_reliable(_webserver, code, "application/json", buffer2send);
            //_webserver->client().stop();
            return;
        }

        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            auths = "guest";
        } else if (auth_level == AuthenticationLevel::LEVEL_USER) {
            auths = "user";
        } else if (auth_level == AuthenticationLevel::LEVEL_ADMIN) {
            auths = "admin";
        } else {
            auths = "???";
        }

        //check is it is a submission or a query
        if (_webserver->hasArg("SUBMIT")) {
            //is there a correct list of query?
            if (_webserver->hasArg("PASSWORD") && _webserver->hasArg("USER")) {
                //USER
                sUser = _webserver->arg("USER");
                if (!((sUser == DEFAULT_ADMIN_LOGIN) || (sUser == DEFAULT_USER_LOGIN))) {
                    msg_alert_error = true;
                    smsg            = "Error : Incorrect User";
                    code            = 401;
                }

                if (msg_alert_error == false) {
                    //Password
                    sPassword             = _webserver->arg("PASSWORD");
                    String sadminPassword = admin_password->get();
                    String suserPassword  = user_password->get();

                    // 旧表达式 !(admin正确) || (user正确)：user
                    // 密码正确时第二项为真反而报错，普通用户永远
                    // 登不上，只有 admin 能登。改成两者都不匹配才错。
                    if (!((sUser == DEFAULT_ADMIN_LOGIN && sPassword == sadminPassword) ||
                          (sUser == DEFAULT_USER_LOGIN && sPassword == suserPassword))) {
                        msg_alert_error = true;
                        smsg            = "Error: Incorrect password";
                        code            = 401;
                    }
                }
            } else {
                msg_alert_error = true;
                smsg            = "Error: Missing data";
                code            = 500;
            }
            //change password
            if (_webserver->hasArg("PASSWORD") && _webserver->hasArg("USER") && _webserver->hasArg("NEWPASSWORD") &&
                (msg_alert_error == false)) {
                String newpassword = _webserver->arg("NEWPASSWORD");
                if (newpassword.length() > MAX_LOCAL_PASSWORD_LENGTH) {
                    // toCharArray 会静默截断，用户以为设了长密码、
                    // 实际存的是截断值，下次登录不上。
                    msg_alert_error = true;
                    smsg            = "Error: Incorrect password";
                    code            = 500;
                }
                char pwdbuf[MAX_LOCAL_PASSWORD_LENGTH + 1];
                newpassword.toCharArray(pwdbuf, MAX_LOCAL_PASSWORD_LENGTH + 1);

                if (!msg_alert_error && COMMANDS::isLocalPasswordValid(pwdbuf)) {
                    Error err;

                    if (sUser == DEFAULT_ADMIN_LOGIN) {
                        err = admin_password->setStringValue(pwdbuf);
                    } else {
                        err = user_password->setStringValue(pwdbuf);
                    }
                    if (err != Error::Ok) {
                        msg_alert_error = true;
                        smsg            = "Error: Cannot apply changes";
                        code            = 500;
                    }
                } else {
                    msg_alert_error = true;
                    smsg            = "Error: Incorrect password";
                    code            = 500;
                }
            }
            // 只有校验通过（code==200）才建会话：旧代码 code==500
            // （缺字段/改密失败）也建 guest 会话占 MAX_AUTH_IP
            // 名额，刷几次就把正常登录挤掉。
            if (code == 200) {
                AuthenticationLevel current_auth_level;
                if (sUser == DEFAULT_ADMIN_LOGIN) {
                    current_auth_level = AuthenticationLevel::LEVEL_ADMIN;
                } else if (sUser == DEFAULT_USER_LOGIN) {
                    current_auth_level = AuthenticationLevel::LEVEL_USER;
                } else {
                    current_auth_level = AuthenticationLevel::LEVEL_GUEST;
                }
                //create Session
                if ((current_auth_level != auth_level) || (auth_level == AuthenticationLevel::LEVEL_GUEST)) {
                    AuthenticationIP* current_auth = new (std::nothrow) AuthenticationIP;
                    if (!current_auth) { _webserver->send(500, "text/plain", "Error: out of memory"); return; }
                    current_auth->level            = current_auth_level;
                    current_auth->ip               = _webserver->client().remoteIP();
                    strncpy(current_auth->sessionID, create_session_ID(), sizeof(current_auth->sessionID) - 1);
                    current_auth->sessionID[sizeof(current_auth->sessionID) - 1] = '\0';
                    strncpy(current_auth->userID, sUser.c_str(), sizeof(current_auth->userID) - 1);
                    current_auth->userID[sizeof(current_auth->userID) - 1] = '\0';
                    current_auth->last_time = millis();
                    if (AddAuthIP(current_auth)) {
                        String tmps = "ESPSESSIONID=";
                        tmps += current_auth->sessionID;
                        _webserver->sendHeader("Set-Cookie", tmps);
                        _webserver->sendHeader("Cache-Control", "no-cache");
                        switch (current_auth->level) {
                            case AuthenticationLevel::LEVEL_ADMIN:
                                auths = "admin";
                                break;
                            case AuthenticationLevel::LEVEL_USER:
                                auths = "user";
                                break;
                            default:
                                auths = "guest";
                                break;
                        }
                    } else {
                        delete current_auth;
                        msg_alert_error = true;
                        code            = 500;
                        smsg            = "Error: Too many connections";
                    }
                }
            }
            if (code == 200) {
                smsg = "Ok";
            }

            //build  JSON
            String buffer2send = "{\"status\":\"" + smsg + "\",\"authentication_lvl\":\"";
            buffer2send += auths;
            buffer2send += "\"}";
            web_send_reliable(_webserver, code, "application/json", buffer2send);
        } else {
            if (auth_level != AuthenticationLevel::LEVEL_GUEST) {
                String cookie = _webserver->header("Cookie");
                int    pos    = cookie.indexOf("ESPSESSIONID=");
                String sessionID;
                if (pos != -1) {
                    int pos2                            = cookie.indexOf(";", pos);
                    sessionID                           = cookie.substring(pos + strlen("ESPSESSIONID="), pos2);
                    AuthenticationIP* current_auth_info = GetAuth(_webserver->client().remoteIP(), sessionID.c_str());
                    if (current_auth_info != NULL) {
                        sUser = current_auth_info->userID;
                    }
                }
            }
            String buffer2send = "{\"status\":\"200\",\"authentication_lvl\":\"";
            buffer2send += auths;
            buffer2send += "\",\"user\":\"";
            buffer2send += sUser;
            buffer2send += "\"}";
            web_send_reliable(_webserver, code, "application/json", buffer2send);
        }
#    else
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"Ok\",\"authentication_lvl\":\"admin\"}");
#    endif
    }

    //SPIFFS
    //SPIFFS files list and file commands
    // 写字机修复：path/filename 路径穿越校验（禁 .. 段/反斜杠/
    // 控制字符）、删除/建目录成功 status 统一 "Ok"（网页按
    // status!=="Ok" 判失败，旧代码回 "x deleted" 会误报失败）、
    // JSON 字段转义、occupation 除零保护、列表上限。
    void Web_Server::handleFileList() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status        = UploadStatusType::NONE;
            spiffs_upload_seen     = false;
            spiffs_upload_rejected = false;
            _webserver->send(401, "text/plain", "Authentication failed!\n");
            return;
        }

        String status = "Ok";
        // 只认本次请求的上传结果（seen 由上传回调置位），无文件
        // 字段的请求不回陈旧的 Upload failed。
        if (spiffs_upload_seen && _upload_status == UploadStatusType::FAILED) {
            status = "Upload failed";
        }
        spiffs_upload_seen     = false;
        spiffs_upload_rejected = false;
        _upload_status         = UploadStatusType::NONE;

        //be sure root is correct according authentication
        String base = auth_level == AuthenticationLevel::LEVEL_ADMIN ? "/" : "/user";
        String path = base;
        if (_webserver->hasArg("path")) {
            String rel;
            if (!normalize_dir_path(_webserver->arg("path"), rel)) {
                _webserver->send(400, "application/json", "{\"status\":\"bad path\"}");
                return;
            }
            // rel 带首尾 /；拼到 base 下（admin base="/" 时即 rel）
            path = base == "/" ? rel : base + rel;
        } else if (base != "/") {
            path = base + "/";
        }

        //check if query need some action
        if (_webserver->hasArg("action") && _webserver->hasArg("filename")) {
            String action   = _webserver->arg("action");
            String filename = _webserver->arg("filename");
            if (action == "delete" || action == "deletedir" || action == "createdir") {
                String fullLower = path + filename;
                fullLower.toLowerCase();
                bool prot = fullLower == "/fonts" || fullLower.startsWith("/fonts/") ||
                            fullLower == "/fontdata" || fullLower.startsWith("/fontdata/");
                if (_webserver->method() != HTTP_POST) {
                    status = "POST required";
                } else if (prot) {
                    status = "protected";
                } else if (!valid_rel_name(filename)) {
                    status = "bad file name";
                } else if (action == "delete") {
                    String full = path + filename;
                    if (!SPIFFS.exists(full)) {
                        status = filename + " does not exist!";
                    } else if (SPIFFS.remove(full)) {
                        status = "Ok";
                        snap_invalidate_spiffs_file(full);
                        // 删完目录空了就放一个 /. 占位保持目录存在
                        String ptmp = path.length() > 1 ? path.substring(0, path.length() - 1) : path;
                        File   dir  = SPIFFS.open(ptmp);
                        bool   empty = true;
                        if (dir) {
                            File dircontent = dir.openNextFile();
                            empty           = !dircontent;
                            if (dircontent) {
                                dircontent.close();
                            }
                            dir.close();
                        }
                        if (empty && path != "/") {
                            File r = SPIFFS.open(path + ".", FILE_WRITE);
                            if (r) {
                                r.close();
                            }
                        }
                    } else {
                        status = "Cannot delete " + filename;
                    }
                } else if (action == "deletedir") {
                    String full = path + filename;  // 无尾 /
                    if (full == "/" || full == "/user") {
                        status = "Cannot delete root";  // 根目录递归删拒绝
                    } else {
                        // SPIFFS 扁平：删该前缀下全部条目（含子层）。
                        // 先收集再删（迭代中删除干扰 openNextFile），
                        // 每批 64 个循环到删完，防条目多时删一半报错。
                        String prefix = full + "/";
                        bool   found  = false;
                        bool   failed = false;
                        for (int round = 0; round < 32 && !failed; round++) {
                            String names[64];
                            int    nameCount = 0;
                            File   dir       = SPIFFS.open("/");
                            if (dir) {
                                File entry = dir.openNextFile();
                                while (entry) {
                                    String name = entry.name();
                                    if (name == full || name.startsWith(prefix)) {
                                        found = true;
                                        if (nameCount < 64) {
                                            names[nameCount++] = name;
                                        }
                                    }
                                    entry.close();
                                    entry = dir.openNextFile();
                                    COMMANDS::wait(0);  // 只喂狗；wait(1) 是忙等 1ms
                                }
                                dir.close();
                            }
                            if (nameCount == 0) {
                                break;
                            }
                            for (int i = 0; i < nameCount; i++) {
                                if (!SPIFFS.remove(names[i])) {
                                    failed = true;
                                }
                            }
                            if (nameCount < 64) {
                                break;
                            }
                        }
                        status = !found ? filename + " does not exist!" : failed ? "Cannot delete " + filename : "Ok";
                        if (found) {
                            snap_invalidate_spiffs_file(full);
                        }
                    }
                } else {  // createdir
                    String full = path + filename + "/.";
                    if (SPIFFS.exists(full)) {
                        status = filename + " already exists!";
                    } else {
                        File r = SPIFFS.open(full, FILE_WRITE);
                        if (!r) {
                            status = "Cannot create " + filename;
                        } else {
                            r.close();
                            status = "Ok";
                            snap_invalidate_flash();
                        }
                    }
                }
            }
        }

        String jsonfile;  // 局部串，发送后释放容量（旧 static 两份各预留 4KB 常驻）
        jsonfile.reserve(1024);
        jsonfile += "{";
        String ptmp = path.length() > 1 ? path.substring(0, path.length() - 1) : path;
        File   dir  = SPIFFS.open(ptmp);
        jsonfile += "\"files\":[";
        bool   firstentry = true;
        bool   truncated  = false;
        int    entryCount = 0;
        int    scanned    = 0;
        String subdirlist = "";
        if (dir) {
            File fileparsed = dir.openNextFile();
            while (fileparsed) {
                if (++scanned > LIST_SCAN_MAX) {
                    truncated = true;
                    fileparsed.close();
                    break;
                }
                String filename  = fileparsed.name();
                String size      = "";
                bool   addtolist = true;
                //remove path from name；不在当前目录下的条目不列
                if (filename.startsWith(path)) {
                    filename = filename.substring(path.length());
                } else {
                    addtolist = false;
                }
                //check if file or subfile
                if (filename.indexOf("/") > -1) {
                    filename   = filename.substring(0, filename.indexOf("/"));
                    String tag = "*";
                    tag += filename + "*";
                    if (subdirlist.indexOf(tag) > -1 || filename.length() == 0) {
                        addtolist = false;
                    } else {
                        size = "-1";  // directory marker
                        if (subdirlist.length() == 0) {
                            subdirlist += "*";
                        }
                        subdirlist += filename + "*";
                    }
                } else {
                    if (!((filename == ".") || (filename == ""))) {
                        size = ESPResponseStream::formatBytes(fileparsed.size());
                    } else {
                        addtolist = false;
                    }
                }
                if (addtolist) {
                    if (entryCount >= 512) {
                        truncated = true;
                        fileparsed.close();
                        break;
                    }
                    entryCount++;
                    if (!firstentry) {
                        jsonfile += ",";
                    } else {
                        firstentry = false;
                    }
                    jsonfile += "{\"name\":\"" + json_escape(filename) + "\",\"size\":\"" + size + "\"}";
                }
                fileparsed.close();
                fileparsed = dir.openNextFile();
                COMMANDS::wait(0);  // 只喂狗；wait(1) 是忙等 1ms
            }
            dir.close();
        }
        size_t totalBytes = 0, usedBytes = 0;
        spiffs_space(totalBytes, usedBytes);
        jsonfile += "],\"path\":\"" + json_escape(path) + "\",";
        jsonfile += "\"status\":\"" + json_escape(status) + "\",";
        jsonfile += "\"truncated\":";
        jsonfile += truncated ? "true," : "false,";
        jsonfile += "\"total\":\"" + ESPResponseStream::formatBytes(totalBytes) + "\",";
        jsonfile += "\"used\":\"" + ESPResponseStream::formatBytes(usedBytes) + "\",";
        jsonfile += "\"occupation\":\"";
        jsonfile += totalBytes ? String(100 * usedBytes / totalBytes) : String(0);  // 除零保护
        jsonfile += "\"}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", jsonfile);
    }

    //push error code and message to websocket
    void Web_Server::pushError(int code, const char* st, int web_error, uint16_t timeout) {
        (void)web_error;
        // 只推 WebSocket，不在这里发 HTTP 响应：所有调用点都在
        // multipart 上传回调里，主 handler 随后会发正式响应，
        // 这里再 send 就是同一连接两个响应、协议错乱。旧签名
        // web_error 是 bool，传 401/500 全变成 true=1，
        // send(1,...) 发出畸形状态行，客户端直接断开。
        if (_socket_server && st) {
            String s = "ERROR:" + String(code) + ":";
            s += st;
            _socket_server->sendTXT(_id_connection, s);
            uint32_t t = millis();
            // 等 WS 发出即可：旧默认等满 1 秒，上传每次报错主
            // handler 的正式响应都晚 1 秒。150ms 足够 loop 刷出。
            uint32_t waitMs = timeout < 150 ? timeout : 150;
            while (millis() - t < waitMs) {
                _socket_server->loop();
                delay(10);
            }
        }
    }

    //abort reception of packages
    void Web_Server::cancelUpload() {
        if (_webserver && _webserver->client().available() > 0) {
            HTTPUpload& upload = _webserver->upload();
            upload.status      = UPLOAD_FILE_ABORTED;
            errno              = ECONNABORTED;
            _webserver->client().stop();
            delay(100);
        }
    }

    //SPIFFS files uploader handle
    // 写字机修复：本次请求标志（seen/rejected，主 handler 消费
    // 后清零）、多文件字段拒绝且不踩第一个文件的句柄/文件名、
    // 上传文件名穿越校验、upOwned 半成品所有权（同 SD/字体
    // 上传）：END/ABORTED 清理只删本次真打开过的半成品，旧
    // 代码无条件按静态 filename/useTmp 删，START 校验被拒
    // （坏名/空间不足，filename/useTmp 还是上次残留）、第二
    // 文件字段在第一个已提交后 END/ABORTED、提交后断开触发
    // ABORTED 时，都会把已提交文件误删（直写模式尤甚）。
    void Web_Server::SPIFFSFileupload() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        static String         filename;
        static String         tmpName;
        static File           fsUploadFile = (File)0;
        static bool           upOpen       = false;  // 本次文件句柄开着
        static bool           upOwned      = false;  // 本次已打开半成品，清理只删它
        static bool           useTmp       = true;
        static size_t         uploadBytes  = 0;
        static uint32_t       freeAtStart  = 0;
        static uint32_t       capBytes     = 0;  // 本次最多可写（防无 size 参数时写满 SPIFFS）
        static uint32_t       lastMs       = 0;
        static UploadBufWriter writer;

        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            spiffs_upload_seen = true;
            _upload_status     = UploadStatusType::FAILED;
            grbl_send(CLIENT_ALL, "[MSG:Upload rejected]\r\n");
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", 401);
            return;
        }
        HTTPUpload& upload = _webserver->upload();
        uint32_t    prevMs = lastMs;
        lastMs             = millis();
        if (upload.status == UPLOAD_FILE_START) {
            if (spiffs_upload_seen && !upOpen && (uint32_t)(millis() - prevMs) > 2000) {
                // 上次中断、主 handler 没消费 seen 时自愈（同 SD/字体上传）
                spiffs_upload_seen     = false;
                spiffs_upload_rejected = false;
            }
            if (spiffs_upload_seen) {
                // 第二个文件字段：报错拒绝，不重置 filename/句柄，
                // 第一个文件在 END/ABORTED 时正常收尾清理。
                spiffs_upload_rejected = true;
                _upload_status         = UploadStatusType::FAILED;
                return;
            }
            spiffs_upload_seen = true;
            uploadBytes        = 0;
            upOwned            = false;  // 校验通过且真打开文件后才置位
            writer.reset();
            String rel = upload.filename;
            while (rel.startsWith("/")) {
                rel = rel.substring(1);
            }
            if (!valid_rel_name(rel)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                pushError(ESP_ERROR_FILE_CREATION, "Bad file name");
                return;
            }
            filename = auth_level != AuthenticationLevel::LEVEL_ADMIN ? "/user/" + rel : "/" + rel;
            tmpName  = filename + ".tmp";
            uint32_t freespace = (uint32_t)spiffs_free();
            uint32_t oldSize   = 0;
            if (SPIFFS.exists(filename)) {
                File old = SPIFFS.open(filename, FILE_READ);
                if (old) {
                    oldSize = old.size();
                    old.close();
                }
            }
            freeAtStart        = freespace;
            capBytes           = freespace + oldSize;
            String sizeargname = upload.filename + "S";
            long   knownSize   = _webserver->hasArg(sizeargname)
                                     ? _webserver->arg(sizeargname).toInt()
                                     : -1;
            if (knownSize == 0 || knownSize < -1 ||
                (knownSize > 0 && (uint32_t)knownSize > freespace + oldSize)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                return;
            }
            // 先写 .tmp、成功再备份改名替换（同 SD 上传）：旧写法
            // START 就删旧文件，上传中断/失败时 index.html 之类
            // 关键文件直接没了。只有空间装不下 tmp+旧文件并存、
            // 必须靠回收旧文件空间时才直写目标。
            useTmp = !(knownSize > 0 && (uint32_t)knownSize > freespace);
            if (useTmp && SPIFFS.exists(tmpName)) {
                SPIFFS.remove(tmpName);
            }
            if (!useTmp && SPIFFS.exists(filename)) {
                SPIFFS.remove(filename);
            }
            fsUploadFile = SPIFFS.open(useTmp ? tmpName : filename, FILE_WRITE);
            if (!fsUploadFile) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
                return;
            }
            upOpen         = true;
            upOwned        = true;
            _upload_status = UploadStatusType::ONGOING;
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (spiffs_upload_rejected || _upload_status != UploadStatusType::ONGOING) {
                return;  // 已拒绝/已失败：吞掉后续数据，不重复报错
            }
            if (uploadBytes + upload.currentSize > capBytes) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error: no space]\r\n");
                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                return;
            }
            // 聚合 16KB 再落盘（见 UploadBufWriter）；旧代码每
            // 1436 字节块还 vTaskDelay(1)，上传速度被延时封顶。
            if (!upOpen || !fsUploadFile || !writer.write(fsUploadFile, upload.buf, upload.currentSize)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                return;
            }
            uploadBytes += upload.currentSize;
            if ((uploadBytes & 0xFFFF) < upload.currentSize) {
                vTaskDelay(1);  // 每约 64KB 让一次 CPU
            }
        } else if (upload.status == UPLOAD_FILE_END) {
            if (upOpen && fsUploadFile) {
                if (!spiffs_upload_rejected && _upload_status == UploadStatusType::ONGOING &&
                    !writer.flush(fsUploadFile)) {
                    _upload_status = UploadStatusType::FAILED;
                }
                writer.reset();
                fsUploadFile.close();
                upOpen = false;
                if (!spiffs_upload_rejected && _upload_status == UploadStatusType::ONGOING) {
                    String sizeargname = upload.filename + "S";
                    if (uploadBytes == 0 ||
                        (_webserver->hasArg(sizeargname) &&
                         _webserver->arg(sizeargname) != String(uploadBytes))) {
                        _upload_status = UploadStatusType::FAILED;
                    } else if (useTmp) {
                        // 备份改名替换，失败恢复旧文件（同 sd_commit_tmp）
                        String bak    = filename + ".bak";
                        bool   hadOld = SPIFFS.exists(filename);
                        if (SPIFFS.exists(bak)) {
                            SPIFFS.remove(bak);
                        }
                        if (hadOld && !SPIFFS.rename(filename, bak)) {
                            _upload_status = UploadStatusType::FAILED;
                        } else if (!SPIFFS.rename(tmpName, filename)) {
                            if (hadOld) {
                                SPIFFS.rename(bak, filename);
                            }
                            _upload_status = UploadStatusType::FAILED;
                        } else {
                            if (hadOld) {
                                SPIFFS.remove(bak);
                            }
                            _upload_status = UploadStatusType::SUCCESSFUL;
                            upOwned        = false;  // 已提交，后续 END/ABORTED 不许再删
                        }
                    } else {
                        _upload_status = UploadStatusType::SUCCESSFUL;
                        upOwned        = false;  // 直写已提交，同上
                    }
                }
            } else if (!spiffs_upload_rejected) {
                _upload_status = UploadStatusType::FAILED;
            }
            snap_invalidate_spiffs_file(filename);
            if (_upload_status == UploadStatusType::FAILED) {
                // 半成品 tmp 不留，旧文件原样保留（直写模式下
                // 目标本身就是半成品，一并删）。只删本次真打开
                // 过的（upOwned）：START 被拒/第二文件字段/已
                // 提交时 filename 是残留或已提交文件，删了就是
                // 误删。
                if (upOwned) {
                    String partial = useTmp ? tmpName : filename;
                    if (partial.length() && SPIFFS.exists(partial)) {
                        SPIFFS.remove(partial);
                    }
                    upOwned = false;
                }
                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
            }
        } else {  // UPLOAD_FILE_ABORTED
            writer.reset();
            if (upOpen && fsUploadFile) {
                fsUploadFile.close();
            }
            upOpen         = false;
            _upload_status = UploadStatusType::FAILED;
            if (upOwned) {  // 同 END：没打开过半成品就不删任何文件
                String partial = useTmp ? tmpName : filename;
                if (partial.length() && SPIFFS.exists(partial)) {
                    SPIFFS.remove(partial);
                }
                upOwned = false;
            }
            snap_invalidate_flash();
            return;
        }
        COMMANDS::wait(0);
    }

#    ifdef ENABLE_OTA
    //Web Update handler
    void Web_Server::handleUpdate() {
        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level != AuthenticationLevel::LEVEL_ADMIN) {
            _upload_status = UploadStatusType::NONE;
            _webserver->send(403, "text/plain", "Not allowed, log in first!\n");
            return;
        }

        String jsonfile = "{\"status\":\"";
        jsonfile += String(int32_t(uint8_t(_upload_status)));
        jsonfile += "\"}";

        //send status
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", jsonfile);

        //if success restart
        if (_upload_status == UploadStatusType::SUCCESSFUL) {
            delay(1000);  // COMMANDS::wait 是忙等不让 CPU，网页任务白转 1 秒
            COMMANDS::restart_ESP();
        } else {
            _upload_status = UploadStatusType::NONE;
        }
    }

    //File upload for Web update
    void Web_Server::WebUpdateUpload() {
        static size_t   last_upload_update;
        static uint32_t maxSketchSpace = 0;

        //only admin can update FW
        if (is_authenticated() != AuthenticationLevel::LEVEL_ADMIN) {
            _upload_status = UploadStatusType::FAILED;
            grbl_send(CLIENT_ALL, "[MSG:Upload rejected]\r\n");
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", 401);
        } else {
            //get current file ID
            HTTPUpload& upload = _webserver->upload();
            if ((_upload_status != UploadStatusType::FAILED) || (upload.status == UPLOAD_FILE_START)) {
                //Upload start
                //**************
                if (upload.status == UPLOAD_FILE_START) {
                    grbl_send(CLIENT_ALL, "[MSG:Update Firmware]\r\n");
                    _upload_status     = UploadStatusType::ONGOING;
                    maxSketchSpace     = 0;  // 不沿用上次上传的残留值
                    String sizeargname = upload.filename + "S";
                    if (_webserver->hasArg(sizeargname)) {
                        long sz = _webserver->arg(sizeargname).toInt();
                        maxSketchSpace = sz > 0 ? (uint32_t)sz : 0;
                    }
                    //check space
                    size_t flashsize = 0;
                    if (esp_ota_get_running_partition()) {
                        const esp_partition_t* partition = esp_ota_get_next_update_partition(NULL);
                        if (partition) {
                            flashsize = partition->size;
                        }
                    }
                    if (flashsize < maxSketchSpace) {
                        pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Update cancelled]\r\n");
                    }
                    if (_upload_status != UploadStatusType::FAILED) {
                        last_upload_update = 0;
                        // 传已知大小只擦需要的扇区；无大小才擦满分区
                        if (!Update.begin(maxSketchSpace ? maxSketchSpace : UPDATE_SIZE_UNKNOWN)) {
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Update cancelled]\r\n");
                            pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                        } else {
                            grbl_send(CLIENT_ALL, "\n[MSG:Update 0%]\r\n");
                        }
                    }
                    //Upload write
                    //**************
                } else if (upload.status == UPLOAD_FILE_WRITE) {
                    //check if no error
                    if (_upload_status == UploadStatusType::ONGOING) {
                        // 先判 maxSketchSpace>0 再除：旧写法先算
                        // (100*total)/maxSketchSpace 再判零，无大小
                        // 参数时除零崩溃（整数除零在 ESP32 上 panic）。
                        // 无大小参数时不打百分比日志：旧写法拿
                        // totalSize 当进度，每 1436B 刷一行日志。
                        size_t progress = maxSketchSpace > 0
                                              ? (size_t)((100ULL * upload.totalSize) / maxSketchSpace)
                                              : last_upload_update;
                        if (progress > 100) {
                            progress = 100;
                        }
                        if (progress != last_upload_update) {
                            last_upload_update = progress;

                            String s = "Update ";
                            s += String(last_upload_update);
                            s += "%";
                            grbl_sendf(CLIENT_ALL, "[MSG:%s]\r\n", s.c_str());
                        }
                        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Update write failed]\r\n");
                            pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                        }
                    }
                    //Upload end
                    //**************
                } else if (upload.status == UPLOAD_FILE_END) {
                    if (Update.end(true)) {  //true to set the size to the current progress
                        //Now Reboot
                        grbl_send(CLIENT_ALL, "[MSG:Update 100%]\r\n");
                        _upload_status = UploadStatusType::SUCCESSFUL;
                    } else {
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Update failed]\r\n");
                        pushError(ESP_ERROR_UPLOAD, "Update upload failed");
                    }
                } else if (upload.status == UPLOAD_FILE_ABORTED) {
                    grbl_send(CLIENT_ALL, "[MSG:Update failed]\r\n");
                    _upload_status = UploadStatusType::FAILED;
                    // 不 return：落到下面 FAILED 收尾调 Update.end()
                    // 中止本次更新，否则 Update 停留在 running
                    // 状态，下一次 OTA 的 begin 直接失败。
                }
            }
        }

        if (_upload_status == UploadStatusType::FAILED) {
            cancelUpload();
            Update.end();
        }

        COMMANDS::wait(0);
    }
#    endif  // ENABLE_OTA

#    ifdef ENABLE_SD_CARD

    //Function to delete not empty directory on SD card
    // 写字机修复：根目录/空路径/穿越段一律拒绝（防 deletedir
    // 传 "/" 把整卡递归删掉），递归深度上限防深目录爆栈。
    static bool deleteRecursiveDepth(String path, int depth) {
        if (depth > 10 || path.length() == 0 || path == "/" || has_bad_path_chars(path) ||
            has_dot_segment(path)) {
            return false;
        }
        bool result = true;
        File file   = SD.open(path);
        if (!file) {
            return false;
        }
        if (!file.isDirectory()) {
            file.close();
            return SD.remove(path);
        }
        // 先收集一批名字、关目录再删：边迭代边删会改动 FatFs
        // 目录项，readdir 位置失效后可能跳过条目，表现为删库
        // 报失败/残留文件。一批 16 个删完重扫，直到目录空或
        // 一批全删失败（防死循环）。
        file.close();
        while (true) {
            String names[16];
            bool   isDir[16];
            int    n = 0;
            File   dir = SD.open(path);
            if (!dir || !dir.isDirectory()) {
                if (dir) {
                    dir.close();
                }
                return false;
            }
            File entry = dir.openNextFile();
            while (entry && n < 16) {
                names[n] = entry.name();
                isDir[n] = entry.isDirectory();
                n++;
                entry.close();
                entry = dir.openNextFile();
            }
            if (entry) {
                entry.close();
            }
            dir.close();
            if (n == 0) {
                break;
            }
            int progressed = 0;
            for (int i = 0; i < n; i++) {
                bool ok = isDir[i] ? deleteRecursiveDepth(names[i], depth + 1)
                                   : SD.remove(names[i]);
                if (ok) {
                    progressed++;
                } else {
                    result = false;
                }
            }
            COMMANDS::wait(0);  //wdtFeed
            Web_Server::ws_pump();  // 大树删除不饿死 WS 状态通道
            if (progressed == 0) {
                break;  // 全删不动，别无限重扫
            }
        }
        return result ? SD.rmdir(path) : false;
    }

    bool Web_Server::deleteRecursive(String path) {
        while (path.length() > 1 && path.endsWith("/")) {
            path = path.substring(0, path.length() - 1);
        }
        return deleteRecursiveDepth(path, 0);
    }


    // 写字机：SD 卡字体库状态。网页启动时先查这个接口，缺哪个
    // 分片就明确报缺哪个。返回 JSON：
    // {"mounted":true,"busy":false,
    //  "latin":{"exists":true,"size":123},
    //  "medians":{"2":{"exists":true,"size":123},...,"9":{...}},
    //  "libraries":[{"id":"sd:/fontdata","name":"SD·fontdata",
    //    "path":"/fontdata","complete":true,"missing":[]},
    //   {"id":"sd:/fonts/楷体","name":"SD·楷体","path":"/fonts/楷体",
    //    "complete":false,"missing":["medians/3.json"]}]}
    // libraries：/fontdata 本身是一个库（不存在就不列，latin/medians
    // 照常返回）；/fonts/<字体名>/ 每个子目录是一个库（上限 16 个，
    // 跳过隐藏目录和非目录项）。每库应含 latin.json + medians/2~9.json，
    // complete=9 个文件都存在且非空，missing 列缺失的相对路径。
    // SD 忙（书写中）/未挂载时 busy 或 error 照旧，libraries 为空数组，
    // 且不逐个查文件，免得抢 SD。

    void Web_Server::handle_fontdata_status() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        bool force = _webserver->hasArg("force") && _webserver->arg("force") == "1";
        // 快照快读：fresh 判断+拷贝同一持锁，不等 core 0 扫描
        String& cachedSnap = http_scratch;
        if (!force && !font_rescan_pending() &&
            snap_fresh_copy(snap_fontdata, true, false, cachedSnap)) {
            SDState live0 = get_sd_state(false);
            if (live0 != SDState::BusyPrinting &&
                live0 != SDState::BusyUploading) {
                _webserver->sendHeader("Cache-Control", "no-cache");
                web_send_reliable(_webserver, 200, "application/json",
                                  cachedSnap);
                return;
            }
        }
        MuxLock scanLock(scan_mux, force ? 4000 : 500);  // 非 force 不堵 HTTP，回旧快照
        if (!scanLock.locked) {
            if (!snap_stale_copy(snap_fontdata, cachedSnap)) {
                cachedSnap = "{\"mounted\":true,\"busy\":true,\"libraries\":[]}";
            }
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json", cachedSnap);
            return;
        }
        if (!force && font_rescan_pending()) {
            font_apply_pending_rescan(true, 800);  // 只扫待扫的那个库
        }
        // 快照无 TTL，但忙/拔卡状态要实时：书写/上传中回 busy
        // （网页保留已知库列表），不拿旧快照冒充空闲。
        SDState live = get_sd_state(false);
        if (!force && (live == SDState::BusyPrinting ||
                       live == SDState::BusyUploading)) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              "{\"mounted\":true,\"busy\":true,\"libraries\":[]}");
            return;
        }
        // 未挂载快照（5 秒 TTL）也直接回：插卡由热插拔探测
        // 发现并失效快照，网页 5 秒轮询不必每次都触发挂载阶梯
        if (!force &&
            snap_fresh_copy(snap_fontdata, true, false, cachedSnap)) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              cachedSnap);
            return;
        }
        String&   json = build_scratch;
        SnapBuild build = build_fontdata_json(json, force, true);
        snap_store(snap_fontdata, json, build);
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
        scratch_trim(json);
    }

    static SnapBuild build_fontdata_json(String& out, bool force, bool waitClaim) {
        SnapBuild cap; snap_capture(cap, snap_epoch_fonts);
        // handler 等待式 claim（撞上开机挂载/别的解析等它完成，
        // 不回 busy+空库让网页缓存成"字体未检测到"）；后台只试
        // 一次，忙就本阶段稍后重试。
        bool    claimed = false;
        SDState state   = claim_sd_for_build(waitClaim, claimed);
        // claim 可能等了挂载/换卡：card/gen/builtMs 必须在
        // claim 后重捕获，claim 前那份是旧卡的，snap_store
        // 会把新卡结果误拒或把旧卡身份记到新结果上（epoch
        // 保留 claim 前的，扫描途中失效仍能拦住存入）
        snap_capture(cap, cap.epoch);
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        String& json = out;  // 调用方 scratch，容量常驻复用
        json.reserve(1024);
        json = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"card\":"; append_u32(json, sd_card_id());
        json += ",\"gen\":"; append_u32(json, sd_card_generation());
        json += ",\"truncated\":"; json += font_discover_truncated ? "true" : "false";
        // incomplete 在 claimed 后才知道，先占位 false，尾部
        // 再补同名字段（JSON 后值覆盖前值）——见函数尾。
        json += ",\"incomplete\":false";
        if (!mounted) {
            char errCopy[96]; sd_last_mount_error_copy(errCopy, sizeof(errCopy));
            json += ",\"error\":\""; json_escape_into(json, errCopy); json += "\"";
        }
        if (claimed) {
            // 一次发现+扫描拿全部库（含嵌套/根目录/大小写变体，
            // 见 discover_font_libs），latin/medians 顶层字段取
            // fontdata 库的扫描结果，不再逐文件 open 重复查。
            FontLibInfo* libs     = font_libs_buf;
            int          libCount = discover_font_libs_cached(force);
            FontLibScan fontdataScan;
            for (int i = 0; i < libCount; i++) {
                if (libs[i].lib == "fontdata") {
                    fontdataScan = libs[i].scan;
                    break;
                }
            }
            auto shardJson = [&json](const FontLibScan& scan, int idx) {
                json += "{\"exists\":";
                json += scan.present[idx] ? "true" : "false";
                json += ",\"size\":";
                append_u32(json, scan.present[idx] ? scan.size[idx] : 0);
                json += "}";
            };
            json += ",\"latin\":";
            shardJson(fontdataScan, 0);
            json += ",\"medians\":{";
            for (int idx = 1; idx < 9; idx++) {
                if (idx > 1) {
                    json += ",";
                }
                json += "\"";
                json += (char)('1' + idx);  // idx1 -> '2'
                json += "\":";
                shardJson(fontdataScan, idx);
            }
            json += "},\"libraries\":[";
            for (int i = 0; i < libCount; i++) {
                if (i) {
                    json += ",";
                }
                static String missing; missing = "";
                uint64_t libBytes = 0;
                for (int idx = 0; idx < 9; idx++) {
                    if (libs[i].scan.present[idx]) {
                        libBytes += libs[i].scan.size[idx];
                    } else {
                        if (missing.length()) {
                            missing += ",";
                        }
                        missing += "\"";
                        missing += font_rel_canonical(idx);
                        missing += "\"";
                    }
                }
                // id/path 用实际路径（嵌套时是 /fontdata/fontdata
                // 之类），网页按 path 拼分片 URL 才能真读到。
                json += "{\"id\":\"sd:"; json_escape_into(json, libs[i].path);
                json += "\",\"name\":\"SD·"; json_escape_into(json, libs[i].lib);
                json += "\",\"path\":\""; json_escape_into(json, libs[i].path);
                json += "\",\"complete\":";
                json += libs[i].scan.complete() ? "true" : "false";
                // bytes 供网页认库表变化（预览缓冲/分片缓存签名）
                json += ",\"sig\":"; append_u32(json, font_preview_sig(libs[i].scan));
                json += ",\"bytes\":"; append_u32(json, (uint32_t)libBytes);
                json += ",\"missing\":["; json += missing; json += "]}";
            }
            json += "]";
            sd_release_claim(SDState::BusyParsing);
        } else {
            json += ",\"libraries\":[]";
        }
        json += ",\"incomplete\":";
        json += (claimed && font_discover_incomplete) ? "true" : "false";
        json += "}";
        SnapBuild build;
        build.busy    = busy;
        build.mounted = mounted;
        // busy 不缓存；发现不完整（可能漏库漏片）也不缓存，
        // 下次请求/预扫描重扫，不把半截库表当真。
        build.cacheable = !busy && (!claimed || !font_discover_incomplete);
        build.epoch=cap.epoch; build.gen=cap.gen; build.card=cap.card; build.builtMs=cap.builtMs; build.captured=true;
        if (force && claimed && build.cacheable) {
            // 刚全量发现过，待扫队列的目录扫描已被覆盖，
            // 只剩字数续数（若有）不用重扫目录
            for (int i = 0; i < font_rescan_count; i++) {
                font_rescan_queue[i].scanned = true;
            }
        }
        return build;
    }

    // 写字机：校验 SD 卡根目录 G-code 文件名（防路径穿越）。
    // 只允许基名（无 / 与 ..），扩展名 .gcode/.nc（大小写不敏感）。
    static bool valid_gcode_name(const String& name) {
        if (name.length() == 0 || name.length() > 64) {
            return false;
        }
        if (name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 ||
            name.indexOf("..") >= 0 || name.indexOf('"') >= 0) {
            return false;  // 引号会破坏 list 接口拼的 JSON
        }
        for (size_t i = 0; i < name.length(); i++) {
            if ((uint8_t)name[i] < 0x20) {
                return false;
            }
        }
        String lower = name;
        lower.toLowerCase();
        return lower.endsWith(".gcode") || lower.endsWith(".nc");
    }

    // 写字机：约定目录检查/创建。GET /sd/dir?name=fonts|gcode
    // 回 {mounted,busy,exists}；POST 同址创建（已存在也 Ok）。
    // 网页上传前先查，缺失弹窗确认后 POST 创建再上传。
    void Web_Server::handle_sd_dir() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String name = _webserver->arg("name");
        name.toLowerCase();
        if (name != "fonts" && name != "gcode") {
            _webserver->send(400, "application/json", "{\"status\":\"bad dir name\"}");
            return;
        }
        bool    claimed = false;
        SDState state   = claim_sd_wait(SDState::BusyParsing, claimed);
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        bool    exists  = false;
        bool    ok      = true;
        if (claimed) {
            String path = "/" + name;
            File   f    = SD.open(path);
            exists      = f && f.isDirectory();
            if (f) {
                f.close();
            }
            if (_webserver->method() == HTTP_POST && !exists) {
                ok     = SD.mkdir(path);
                exists = ok;
                if (ok) {
                    snap_sd_invalidate_all();
                    sd_space_invalidate();
                }
            }
            sd_release_claim(SDState::BusyParsing);
        }
        String json = "{\"status\":\"";
        json += ok ? "Ok" : "mkdir failed";
        json += "\",\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"card\":" + String(sd_card_id()) + ",\"gen\":" + String(sd_card_generation()) + ",\"truncated\":" + (font_discover_truncated ? "true" : "false");
        json += ",\"exists\":";
        json += exists ? "true}" : "false}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, ok ? 200 : 500, "application/json", json);
    }

    // 写字机：列 SD 卡根目录 .gcode/.nc 文件（原始字节数）。
    // {"mounted":true,"busy":false,"files":[{"name":"a.gcode","size":123}]}
    void Web_Server::handle_sd_gcode_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        bool    claimed = false;
        SDState state   = claim_sd_wait(SDState::BusyParsing, claimed);
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        String& json = http_scratch;
        json.reserve(1024);
        json = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"files\":[";
        bool truncated = false;
        if (claimed) {
          bool first = true;
          int count = 0;
          for (int pass = 0; pass < 2 && !truncated; pass++) {
            // 约定目录 gcode/ 优先，其次根目录旧文件兼容
            File dir = SD.open(pass == 0 ? "/gcode" : "/");
            if (dir && dir.isDirectory()) {
                int  scanned = 0;
                File entry   = dir.openNextFile();
                while (entry) {
                    if (++scanned > LIST_SCAN_MAX) {
                        truncated = true;
                        entry.close();
                        break;
                    }
                    if ((scanned & 63) == 0) {
                        COMMANDS::wait(0);
                    }
                    if (!entry.isDirectory()) {
                        String name = entry.name();
                        int    pos  = name.lastIndexOf('/');
                        if (pos >= 0) {
                            name = name.substring(pos + 1);
                        }
                        if (valid_gcode_name(name)) {
                            if (pass == 0) {
                                name = "gcode/" + name;
                            }
                            if (count >= 512) {
                                truncated = true;
                                entry.close();
                                break;
                            }
                            count++;
                            if (!first) {
                                json += ",";
                            }
                            first = false;
                            json += "{\"name\":\"" + json_escape(name) + "\",\"size\":" +
                                    String(entry.size()) + "}";
                        }
                    }
                    entry.close();
                    entry = dir.openNextFile();
                }
            }
            if (dir) {
                dir.close();
            }
          }
            sd_release_claim(SDState::BusyParsing);
        }
        json += "],\"truncated\":";
        json += truncated ? "true}" : "false}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
    }

    // 写字机：查看 SD 卡 G-code 内容。GET /sd/gcode/view?file=名&max=65536
    // 流式发送前 max 字节（默认 64KB、上限 256KB），不全载入内存；
    // 响应头 X-File-Size 总大小、X-Truncated 是否截断。
    void Web_Server::handle_sd_gcode_view() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "text/plain", "Authentication failed!");
            return;
        }
        String name = _webserver->arg("file");
        String dirPrefix;
        if (name.startsWith("gcode/")) {  // 约定目录 gcode/
            dirPrefix = "/gcode";
            name = name.substring(6);
        }
        if (!valid_gcode_name(name)) {
            _webserver->send(400, "text/plain", "bad file name");
            return;
        }
        bool claimed = false;
        claim_sd_wait(SDState::BusyReading, claimed);
        if (!claimed) {
            _webserver->send(503, "text/plain", "SD busy or not present");
            return;
        }
        String path = dirPrefix + "/" + name;
        long maxBytes = _webserver->hasArg("max") ? _webserver->arg("max").toInt() : 65536;
        if (maxBytes <= 0) {
            maxBytes = 65536;
        }
        if (maxBytes > 262144) {
            maxBytes = 262144;
        }
        File file = SD.open(path, FILE_READ);
        if (!file || file.isDirectory()) {
            if (file) {
                file.close();
            }
            sd_release_claim(SDState::BusyReading);
            _webserver->send(404, "text/plain", "cannot find " + path + " on SD card");
            return;
        }
        size_t total    = file.size();
        size_t toSend   = total > (size_t)maxBytes ? (size_t)maxBytes : total;
        _webserver->setContentLength(toSend);
        _webserver->sendHeader("X-File-Size", String(total));
        _webserver->sendHeader("X-Truncated", total > toSend ? "1" : "0");
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "text/plain; charset=utf-8", "");
        // 16KB 共用缓冲（旧 1KB 栈缓冲+每块延时，256KB 查看
        // 光延时 256ms）；write 返回值要查，断开即停并断连接
        // 表明截断（同 send_sd_file）。
        size_t sent   = 0;
        int    chunks = 0;
        bool   ioError = false;
        while (sent < toSend) {
            size_t want = toSend - sent;
            if (want > sizeof(web_io_buf)) {
                want = sizeof(web_io_buf);
            }
            int v = file.read(web_io_buf, want);
            if (v <= 0) {
                ioError = true;
                break;
            }
            if (!web_write_all(_webserver, web_io_buf, (size_t)v)) {
                ioError = true;
                break;
            }
            sent += (size_t)v;
            if (++chunks >= 8) {
                chunks = 0;
                vTaskDelay(1);
            }
        }
        file.close();
        if (ioError) {
            _webserver->client().stop();
        }
        sd_release_claim(SDState::BusyReading);
    }

    // 写字机：删除 SD 卡文件。POST /sd/gcode/delete?file=路径
    // 原只许根目录 .gcode/.nc，网页文件管理删子目录/其他类型
    // 全被拒。放宽为通用普通文件：相对或绝对路径均可，仍禁
    // 穿越段/反斜杠/控制字符、禁删目录、禁删字体系统目录
    // （/fonts、/fontdata 内文件走 /fonts/delete 整库删）。
    // 返回 {"status":"Ok"} 或错误说明。书写中 SD 忙直接拒绝。
    void Web_Server::handle_sd_gcode_delete() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String name = _webserver->arg("file");
        name.trim();
        while (name.startsWith("/")) {
            name = name.substring(1);
        }
        if (!valid_rel_name(name)) {
            _webserver->send(400, "application/json", "{\"status\":\"bad file name\"}");
            return;
        }
        String path  = "/" + name;
        String lower = path;
        lower.toLowerCase();
        if (lower == "/fonts" || lower.startsWith("/fonts/") || lower == "/fontdata" ||
            lower.startsWith("/fontdata/")) {
            _webserver->send(403, "application/json",
                             "{\"status\":\"font library files: use /fonts/delete\"}");
            return;
        }
        bool claimed = false;
        claim_sd_wait(SDState::BusyParsing, claimed);
        if (!claimed) {
            _webserver->send(503, "application/json", "{\"status\":\"SD busy or not present\"}");
            return;
        }
        bool ok = false;
        File f  = SD.open(path, FILE_READ);
        if (f && !f.isDirectory()) {
            f.close();
            ok = SD.remove(path);
        } else if (f) {
            f.close();  // 目录不删（递归删走 legacy deletedir 且禁根）
        }
        if (ok) {
            glyph_cache_invalidate(path);  // 根目录字体库文件也走这里删
            sd_space_invalidate();
        }
        sd_release_claim(SDState::BusyParsing);
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(ok ? 200 : 404, "application/json",
                         ok ? "{\"status\":\"Ok\"}" : "{\"status\":\"delete failed\"}");
    }

    // 写字机：Flash(SPIFFS) 文件列表。GET /flash/list
    // {"files":[{"name":"index.html","size":123}],"total":2097152,"used":12345}
    // total/used 是原始字节数。SPIFFS 是扁平文件系统（没有真目录，
    // 名字里的 / 只是名字的一部分），这里列全部条目，name 去掉开头 /。
    void Web_Server::handle_flash_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        bool force = _webserver->hasArg("force") && _webserver->arg("force") == "1";
        String& cachedSnap = http_scratch;
        if (!force && snap_fresh_copy(snap_flash, false, false, cachedSnap)) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              cachedSnap);
            return;
        }
        String&   json = build_scratch;
        // 发送须在 scan 锁内：锁外发 build_scratch 时 core0
        // 预扫描会同时改写同一 String，堆损坏 abort core1
        MuxLock scanLock(scan_mux, force ? 4000 : 500);
        if (!scanLock.locked) {
            String& stale = http_scratch;
            if (!snap_stale_copy(snap_flash, stale)) stale = "{\"files\":[]}";
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json", stale);
            return;
        }
        SnapBuild build = build_flash_json(json);
        snap_store(snap_flash, json, build);
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
        scratch_trim(json);
    }

    static SnapBuild build_flash_json(String& out) {
        SnapBuild cap; snap_capture(cap, snap_epoch_flash);
        String& json = out;
        json.reserve(1024);
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 落缓存/首页发送串行
        json         = "{\"files\":[";
        bool   first = true;
        bool   truncated = false;
        int    count = 0;
        int    scanned = 0;
        File   dir   = SPIFFS.open("/");
        if (dir) {
            File entry = dir.openNextFile();
            while (entry) {
                if (++scanned > LIST_SCAN_MAX) {
                    truncated = true;
                    entry.close();
                    break;
                }
                if (!entry.isDirectory()) {
                    String name = entry.name();
                    if (name.startsWith("/")) {
                        name = name.substring(1);
                    }
                    if (name.length() > 0) {
                        if (count >= 512) {
                            truncated = true;
                            entry.close();
                            break;
                        }
                        count++;
                        if (!first) {
                            json += ",";
                        }
                        first = false;
                        json += "{\"name\":\""; json_escape_into(json, name);
                        json += "\",\"size\":"; append_u32(json, entry.size()); json += "}";
                    }
                }
                entry.close();
                entry = dir.openNextFile();
                if ((scanned & 63) == 0) {
                    COMMANDS::wait(0);
                    Web_Server::ws_pump();
                    vTaskDelay(1);  // 每 64 条让一次 CPU
                }
            }
            dir.close();
        }
        size_t flashTotal = 0, flashUsed = 0;
        spiffs_space(flashTotal, flashUsed);
        json += "],\"truncated\":";
        json += truncated ? "true" : "false";
        json += ",\"total\":"; append_u32(json, flashTotal);
        json += ",\"used\":"; append_u32(json, flashUsed);
        json += ",\"free\":"; append_u32(json, flashTotal > flashUsed ? flashTotal - flashUsed : 0);
        json += "}";
        snap_capture(cap, cap.epoch);  // builtMs 以扫完时刻计
        SnapBuild build;
        build.cacheable = true;
        build.mounted   = true;
        build.sdBound   = false;  // Flash 列表与 SD 卡身份无关
        build.epoch=cap.epoch; build.gen=cap.gen; build.card=cap.card; build.builtMs=cap.builtMs; build.captured=true;
        return build;
    }

    // 写字机：SD 卡目录全量列表（文件+文件夹）。GET /sd/list?path=/
    // path 可选，默认根目录，只允许绝对路径且不含 ..（防穿越）。
    // {"mounted":true,"busy":false,"path":"/","truncated":false,
    //  "files":[{"name":"a.gcode","size":123,"dir":false},
    //           {"name":"fonts","size":0,"dir":true}]}
    // 未挂载/忙时与 /sd/gcode/list 一致：200 + mounted/busy 标记 + 空列表。
    void Web_Server::handle_sd_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        // path 接受绝对或相对（网页文件管理传相对子目录），
        // 规范化后仍禁穿越段/反斜杠/控制字符。
        String dirPath;
        if (!normalize_dir_path(_webserver->hasArg("path") ? _webserver->arg("path") : String("/"), dirPath)) {
            _webserver->send(400, "application/json", "{\"status\":\"bad path\"}");
            return;
        }
        String path = dirPath.length() > 1 ? dirPath.substring(0, dirPath.length() - 1) : dirPath;
        bool force = _webserver->hasArg("force") && _webserver->arg("force") == "1";
        if (!force && get_sd_state(false) == SDState::NotPresent) {
            // 拔卡直接回未挂载，不回旧目录快照、不触发挂载
            // 阶梯（插卡由热插拔探测发现）；旧快照留作对比
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              "{\"mounted\":false,\"busy\":false,\"total\":0,"
                              "\"used\":0,\"free\":0,\"path\":\"" +
                                  json_escape(path) +
                                  "\",\"files\":[],\"truncated\":false}");
            return;
        }
        // 非 force 先回整树快照里该目录那份（预扫描/上次刷新
        // 已递归扫过全部子目录）；force 或快照缺失/过期则整树
        // 重扫，子文件夹文件一并刷新。
        if (!force) {
            String& cached = http_scratch; cached = "";
            {
                MuxLock    snapLock(snap_mux);
                SdDirSnap* hit = snap_sd_find(path);
                if (hit && snap_fresh_locked(hit->snap)) {
                    snap_cached_json_locked(hit->snap, cached);
                }
            }
            if (cached.length()) {
                _webserver->sendHeader("Cache-Control", "no-cache");
                web_send_reliable(_webserver, 200, "application/json",
                                  cached);
                return;
            }
        }
        String&   json = build_scratch;
        bool      notDir = false;
        MuxLock scanLock(scan_mux, force ? 4000 : 500);  // 发送也在锁内，防 core0 改写 build_scratch
        if (!scanLock.locked) {
            // 预扫描/重挂占锁超 4s：回该目录旧快照（当前卡），
            // 没有就回 busy，绝不堵到网页 30s aborted
            String& stale = http_scratch; stale = "";
            {
                MuxLock snapLock(snap_mux);
                SdDirSnap* hit = snap_sd_find(path);
                if (hit && hit->snap.valid && hit->snap.json.length() &&
                    hit->snap.gen == sd_card_generation()) {
                    snap_cached_json_locked(hit->snap, stale);
                }
            }
            if (!stale.length()) {
                stale = "{\"mounted\":true,\"busy\":true,\"total\":0,\"used\":0,"
                        "\"free\":0,\"path\":\"" + json_escape(path) +
                        "\",\"files\":[],\"truncated\":false}";
            }
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json", stale);
            return;
        }
        build_sd_tree(path, json, true, notDir);
        if (notDir) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            _webserver->send(404, "application/json", "{\"status\":\"not a directory\"}");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
        scratch_trim(json);
    }

    // 递归扫整棵 SD 目录树：迭代队列（不递归、不嵌套持 File
    // 句柄），每目录生成与旧单目录接口同格式 JSON 存快照。
    // 上限：96 目录、总扫描 LIST_SCAN_MAX 条、单目录 512 项、
    // 深度 8、路径 160 字符；超限该目录 truncated=true 且不
    // 再向下扫，缺快照的目录下次访问时以它为队首重扫整树。
    static SnapBuild build_sd_tree(const String& wantPath, String& out,
                                   bool waitClaim, bool& notDir,
                                   bool dirOnly) {
        notDir          = false;
        out             = "";
        snap_sd_ensure();
        bool    claimed = false;
        SDState state   = claim_sd_for_build(waitClaim, claimed);
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        // 容量数值字段（字节）：claimed 时实测并缓存，忙/未挂载
        // 回上次缓存（无缓存为 0），网页容量条靠这三个字段。
        static uint64_t cachedTotal = 0;
        static uint64_t cachedUsed  = 0;
        if (claimed) {
            cachedTotal = SD.totalBytes();
            cachedUsed  = SD.usedBytes();
        } else if (!mounted) {
            cachedTotal = 0;  // 拔卡/换卡后不报上一张卡的容量
            cachedUsed  = 0;
        }
        auto json_head = [&](String& json, const String& path) {
            json.reserve(1024);
            json = "{\"mounted\":";
            json += mounted ? "true" : "false";
            json += ",\"busy\":";
            json += busy ? "true" : "false";
            json += ",\"total\":" + u64_str(cachedTotal) +
                    ",\"used\":" + u64_str(cachedUsed) + ",\"free\":" +
                    u64_str(cachedTotal > cachedUsed ? cachedTotal - cachedUsed : 0);
            json += ",\"path\":\""; json_escape_into(json, path);
            json += "\",\"files\":[";
        };
        SnapBuild build;
        build.busy    = busy;
        build.mounted = mounted;
        if (!claimed) {
            json_head(out, wantPath);
            out += "],\"truncated\":false}";
            build.cacheable = !busy;  // 未挂载结果缓存 5s（见 snap_fresh_locked）
            if (!mounted && snap_sd_dirs) {
                // 旧目录快照保留作插回对比基线，只标失效
                // 不对外回；未挂载结果由 handler 直接回
                MuxLock snapLock(snap_mux);
                snap_epoch_sd++;
                for (int i = 0; i < snap_sd_dir_count; i++) {
                    snap_sd_dirs[i].snap.valid = false;
                }
            }
            return build;
        }
        // 队首放 wantPath（手动刷新/进子目录时保证它先有快照），
        // 其次根目录，再 BFS 向下；入队去重防重复扫。
        static String queue[SD_SNAP_DIR_MAX];
        static int    depths[SD_SNAP_DIR_MAX];
        int    qHead = 0, qTail = 0;
        auto   enqueue = [&](const String& path, int depth) {
            if (qTail >= SD_SNAP_DIR_MAX) {
                return false;
            }
            for (int i = 0; i < qTail; i++) {
                if (queue[i] == path) {
                    return true;  // 已排队/扫过
                }
            }
            queue[qTail]  = path;
            depths[qTail] = depth;
            qTail++;
            return true;
        };
        int wantDepth = 0;
        for (size_t i = 0; i < wantPath.length(); i++) {
            if (wantPath[i] == '/') {
                wantDepth++;
            }
        }
        enqueue(wantPath, wantPath == "/" ? 0 : wantDepth);
        if (!dirOnly) {
            enqueue("/", 0);
        }
        // dirOnly（默认）：只扫当前这一个目录的条目列表，
        // 不递归子目录。开机预扫描只扫根目录，进子目录时
        // handler 再扫那一层；旧整树递归一阶段占 claim+
        // scan 锁数秒，慢卡上网页/笔画请求全排队超时。
        // 增量对比直接查当前快照（snap 锁内短暂比对），不再
        // 整份拷出 oldDirs：三份整树 JSON（当前+旧拷贝+stage）
        // 常驻是 largest 只剩 3KB 的主因之一。
        uint32_t sdEpoch = snap_epoch_sd;
        static SdDirSnap* stageDirs = nullptr;
        if (!stageDirs) stageDirs = new (std::nothrow) SdDirSnap[SD_SNAP_DIR_MAX];
        int stageCount = 0;
        int totalScanned  = 0;
        // 预扫描整树上限 4s（handler 手动刷新 8s）：旧 8s
        // 一阶段占 claim+scan 锁，网页打开先等它扫完。
        const uint32_t treeDeadline =
            millis() + (dirOnly ? 2000 : (waitClaim ? 8000 : 4000));
        int dirsChanged   = 0, dirsSame = 0;
        static String json;   // 函数作用域声明，扫完在尾部真释放
        static String child;
        bool treeTruncated = false;  // 任一目录截断：整树结果不完整
        bool rootFailed    = false;  // 根目录打不开：结果不可信
        while (qHead < qTail) {
            const String& path = queue[qHead];
            int    depth = depths[qHead];
            qHead++;
            File dir = SD.open(path);
            if (!dir || !dir.isDirectory()) {
                if (dir) {
                    dir.close();
                }
                if (path == "/") {
                    rootFailed = true;
                }
                if (path == wantPath) {
                    notDir = true;  // handler 回 404；后台 want="/" 不该走到这
                }
                continue;
            }
            json_head(json, path);
            bool   first     = true;
            int    count     = 0;
            bool   truncated = false;
            File   entry     = dir.openNextFile();
            while (entry) {
                if (scan_should_abort() || scan_yield_to_web() ||
                    (int32_t)(millis() - treeDeadline) >= 0) {
                    truncated = true;
                    entry.close();
                    break;
                }
                if (++totalScanned > LIST_SCAN_MAX) {
                    truncated = true;
                    entry.close();
                    break;
                }
                const char* namePtr = entry_basename_ptr(entry.name());
                size_t nameLen = strlen(namePtr);
                while (nameLen > 1 && namePtr[nameLen - 1] == '/') nameLen--;
                // System Volume Information 是 Windows 系统目录：
                // 不显示、不入队扫描
                if (nameLen > 0 &&
                    !(nameLen == 1 && namePtr[0] == '.') &&
                    !(nameLen == 2 && memcmp(namePtr, "..", 2) == 0) &&
                    !(nameLen == 25 &&
                      strncasecmp(namePtr, "System Volume Information", 25) == 0)) {
                    if (count >= 512) {
                        truncated = true;
                        entry.close();
                        break;
                    }
                    if (!first) {
                        json += ",";
                    }
                    first = false;
                    count++;
                    bool isDir = entry.isDirectory();
                    json += "{\"name\":\""; json_escape_into(json, namePtr, nameLen);
                    json += "\",\"size\":"; append_u32(json, entry.size());
                    json += ",\"dir\":";
                    json += isDir ? "true" : "false";
                    json += "}";
                    if (isDir && !dirOnly) {
                        child = path;
                        if (path != "/") child += "/";
                        // append name segment without temp String
                        { char seg[192]; size_t cl = nameLen < 191 ? nameLen : 191;
                          memcpy(seg, namePtr, cl); seg[cl] = 0; child += seg; }
                        if (depth + 1 > 8 || child.length() > 160 ||
                            !enqueue(child, depth + 1)) {
                            truncated = true;  // 超上限的子目录不进快照
                        }
                    }
                }
                entry.close();
                entry = dir.openNextFile();
                if ((totalScanned & 63) == 0) {
                    COMMANDS::wait(0);
                    Web_Server::ws_pump();  // 后台预扫描时不堵 WS
                    scan_wait_http();       // 与网页错峰
                    vTaskDelay(1);          // 每 64 条让一次 CPU
                }
            }
            dir.close();
            json += "],\"truncated\":";
            json += truncated ? "true" : "false";
            json += "}";
            treeTruncated = treeTruncated || truncated;
            if (stageDirs && stageCount < SD_SNAP_DIR_MAX) {
                // 与旧快照对比：JSON 里容量字段会变，只比
                // files 段；未变保留旧 JSON 只刷新时刻/代次
                int filesAt = json.indexOf("\"files\"");
                bool same = false;
                {
                    MuxLock snapLock(snap_mux);
                    SdDirSnap* old = snap_sd_find(path);
                    if (old) {
                        int oldAt = old->snap.json.indexOf("\"files\"");
                        same = filesAt >= 0 && oldAt >= 0 &&
                            json.length() - filesAt ==
                                old->snap.json.length() - oldAt &&
                            memcmp(json.c_str() + filesAt,
                                   old->snap.json.c_str() + oldAt,
                                   json.length() - filesAt) == 0;
                    }
                }
                if (same) {
                    dirsSame++;
                } else {
                    dirsChanged++;
                }
                SdDirSnap& slot      = stageDirs[stageCount];
                slot.path            = path;
                slot.snap.json       = json;
                slot.snap.ms         = millis();
                slot.snap.gen        = sd_card_generation();
                slot.snap.card       = sd_card_id();
                slot.snap.mounted    = true;
                slot.snap.glyphsPending = false;
                slot.snap.sdBound    = true;
                slot.snap.valid      = true;
                stageCount++;
            }
            if (path == wantPath) {
                out = json;
            }
        }
        int dirsRemoved = 0;
        {
            MuxLock snapLock(snap_mux);
            // 整树截断/根目录失败/一份快照都没扫出来时不
            // 换入缓存：旧写法无条件 swap，截断后的半截
            // 目录表（甚至 stageCount=0 的空表）会盖掉上一
            // 份完整快照，网页 11 分钟内一直看空/残缺列表。
            // 本次 out 照常回给 handler，只是不进快照。
            if (dirOnly && stageDirs && snap_sd_dirs &&
                sdEpoch == snap_epoch_sd && !treeTruncated &&
                !rootFailed && stageCount > 0) {
                // 只更新本次扫的这一个目录快照，其余目录旧
                // 快照保留（进子目录时再单独刷新那一层），
                // 不整表换入把子目录缓存全清掉。
                for (int k = 0; k < stageCount; k++) {
                    SdDirSnap* slot = snap_sd_find(stageDirs[k].path);
                    if (!slot && snap_sd_dir_count < SD_SNAP_DIR_MAX) {
                        slot = &snap_sd_dirs[snap_sd_dir_count++];
                    }
                    if (!slot) {
                        for (int i = 0; i < snap_sd_dir_count; i++) {
                            if (!snap_sd_dirs[i].snap.valid) {
                                slot = &snap_sd_dirs[i];
                                break;
                            }
                        }
                        if (!slot && snap_sd_dir_count > 0) {
                            slot = &snap_sd_dirs[snap_sd_dir_count - 1];
                        }
                    }
                    if (slot) {
                        slot->path = stageDirs[k].path;
                        slot->snap = stageDirs[k].snap;
                    }
                }
            } else if (stageDirs && sdEpoch == snap_epoch_sd &&
                !treeTruncated && !rootFailed && stageCount > 0) {
                for (int i = 0; snap_sd_dirs && i < snap_sd_dir_count; i++) {
                    bool found = false;
                    for (int k = 0; k < stageCount; k++) {
                        found = found || stageDirs[k].path == snap_sd_dirs[i].path;
                    }
                    if (!found) dirsRemoved++;
                }
                SdDirSnap* tmp = snap_sd_dirs;
                snap_sd_dirs = stageDirs;
                stageDirs = tmp;
                snap_sd_dir_count = stageCount;
            }
        }
        sd_release_claim(SDState::BusyParsing);
        if (sd_insert_compare) {
            sd_insert_compare = false;
            grbl_sendf(CLIENT_SERIAL,
                       "[MSG:SD dirs compare ~%d -%d =%d]\r\n",
                       dirsChanged, dirsRemoved, dirsSame);
        }
        // 截断/根失败未进快照时 cacheable=false，预扫描
        // 据此知道本轮 SD 阶段没建好（不误报完成）
        build.cacheable = !treeTruncated && !rootFailed && stageCount > 0;
        // stageDirs 此时是备用数组（换入成功时装旧快照、未换
        // 入时装本次结果），整份 JSON 容量真释放，只留当前
        // 快照一份；下轮整树扫描再分配（10 分钟一轮，可接受）。
        if (stageDirs) {
            for (int i = 0; i < SD_SNAP_DIR_MAX; i++) {
                string_release(stageDirs[i].path);
                string_release(stageDirs[i].snap.json);
                stageDirs[i].snap.valid = false;
            }
            delete[] stageDirs;  // 备用数组本身也不常驻，下轮重分配
            stageDirs = nullptr;
        }
        for (int i = 0; i < SD_SNAP_DIR_MAX; i++) {
            string_release(queue[i]);  // 整树队列路径容量用完释放
        }
        string_release(json);   // 整树单目录 JSON 临时串
        string_release(child);
        return build;
    }

    // 写字机：配置文件 /config.yaml（存 SPIFFS，FluidNC 风格键值）。
    // GET /config        读取；不存在返回默认模板（数值填当前 $$ 设置）
    // POST /config       保存原始文本（前端须 text/plain 发送，限 8KB）
    // POST /config/apply 解析 key: value 并应用为 Grbl 设置（见下）
    // 路径写死 /config.yaml，不接受文件名参数，天然防路径穿越。
    static const char*  CONFIG_PATH     = "/config.yaml";
    static const size_t CONFIG_MAX_SIZE = 8192;

    // 抬/落笔高度没有对应 $$ 设置（舵机 Z 行程内的两个位置，网页
    // 生成 G-code 时用），单独存 NVS：与 Grbl 设置同一 namespace
    // "Grbl_ESP32"（Setting::_handle），键 pen_up_z/pen_down_z，
    // float 按 i32 位模式存，与 FloatSetting 同法。
    static bool pen_z_set(const char* key, float value) {
        union {
            int32_t i;
            float   f;
        } u;
        if (nvs_get_i32(Setting::_handle, key, &u.i) == ESP_OK && u.f == value) {
            return true;  // 值未变不写不 commit（开机自动应用每次都走这里）
        }
        u.f = value;
        // 必须 commit：只 set 不 commit 掉电/重启可能丢（其他
        // Setting 写入路径都靠后续统一 commit，这里单独补）。
        return nvs_set_i32(Setting::_handle, key, u.i) == ESP_OK &&
               nvs_commit(Setting::_handle) == ESP_OK;
    }
    static float pen_z_get(const char* key, float def) {
        union {
            int32_t i;
            float   f;
        } u;
        if (nvs_get_i32(Setting::_handle, key, &u.i) != ESP_OK) {
            return def;
        }
        // NVS 损坏存进 NaN/天文数字时回落默认，别让模板和
        // 网页生成的 G-code 带 nan。
        return (u.f >= -50.0f && u.f <= 50.0f) ? u.f : def;
    }

    static String config_default_template() {
        auto v = [](FloatSetting* s) { return String(s->getStringValue()); };
        char penUp[16], penDown[16];
        snprintf(penUp, sizeof(penUp), "%.3f", pen_z_get("pen_up_z", 8.0f));
        snprintf(penDown, sizeof(penDown), "%.3f", pen_z_get("pen_down_z", 0.0f));
        String t;
        t += "# 写字机配置文件 config.yaml（存 Flash SPIFFS）\n";
        t += "# 开机自动读取并应用为默认参数；网页改完保存后点应用立即生效。\n";
        t += "# 格式：key: value，一行一个扁平键，# 开头是注释。\n";
        t += "# 未知键会被忽略并在应用结果里列出；也可用 $110: 8000 这种写法。\n\n";
        t += "# X/Y 最大速度 mm/min（$110/$111）\n";
        t += "x_max_rate: " + v(axis_settings[X_AXIS]->max_rate) + "\n";
        t += "y_max_rate: " + v(axis_settings[Y_AXIS]->max_rate) + "\n";
        t += "# Z（舵机抬笔）最大速度 mm/min（$112）\n";
        t += "z_max_rate: " + v(axis_settings[Z_AXIS]->max_rate) + "\n\n";
        t += "# X/Y 加速度 mm/s^2（$120/$121）\n";
        t += "x_acceleration: " + v(axis_settings[X_AXIS]->acceleration) + "\n";
        t += "y_acceleration: " + v(axis_settings[Y_AXIS]->acceleration) + "\n";
        t += "# Z 加速度 mm/s^2（$122）\n";
        t += "z_acceleration: " + v(axis_settings[Z_AXIS]->acceleration) + "\n\n";
        t += "# 步数/mm（$100/$101/$102）\n";
        t += "x_steps_per_mm: " + v(axis_settings[X_AXIS]->steps_per_mm) + "\n";
        t += "y_steps_per_mm: " + v(axis_settings[Y_AXIS]->steps_per_mm) + "\n";
        t += "z_steps_per_mm: " + v(axis_settings[Z_AXIS]->steps_per_mm) + "\n\n";
        t += "# 行程 mm（$130/$131/$132）\n";
        t += "x_max_travel: " + v(axis_settings[X_AXIS]->max_travel) + "\n";
        t += "y_max_travel: " + v(axis_settings[Y_AXIS]->max_travel) + "\n";
        t += "z_max_travel: " + v(axis_settings[Z_AXIS]->max_travel) + "\n\n";
        t += "# 拐角偏差 mm（$11，越小拐角越慢越准）\n";
        t += "junction_deviation: " + v(junction_deviation) + "\n";
        t += "# 圆弧容差 mm（$12）\n";
        t += "arc_tolerance: " + v(arc_tolerance) + "\n\n";
        t += "# 抬笔高度 Z（舵机行程内，默认 8；存 NVS，网页生成 G-code 用）\n";
        t += "pen_up_z: ";
        t += penUp;
        t += "\n";
        t += "# 落笔高度 Z（默认 0）\n";
        t += "pen_down_z: ";
        t += penDown;
        t += "\n";
        return t;
    }

    // 首次不存在时自动生成默认 config.yaml 落盘 Flash(SPIFFS)，
    // 内容为当前机器参数。已存在不覆盖。返回文件是否可用。
    static bool config_ensure_file() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        File existing = SPIFFS.open(CONFIG_PATH, FILE_READ);
        if (existing && !existing.isDirectory() && existing.size() > 0) {
            existing.close();
            return true;
        }
        if (existing) {
            existing.close();
            SPIFFS.remove(CONFIG_PATH);  // 0 字节残留（生成时断电）重新生成
        }
        String text = config_default_template();
        File   f    = SPIFFS.open(CONFIG_PATH, FILE_WRITE);
        if (!f) {
            return false;
        }
        size_t written = f.print(text);
        f.close();
        if (written != text.length()) {
            SPIFFS.remove(CONFIG_PATH);
            return false;
        }
        snap_invalidate_flash();
        grbl_send(CLIENT_ALL, "[MSG:config.yaml created with defaults]\r\n");
        return true;
    }

    void Web_Server::handle_config_get() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "text/plain", "Authentication failed!");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        File f = SPIFFS.open(CONFIG_PATH, FILE_READ);
        if (f && !f.isDirectory() && f.size() > 0) {
            _webserver->streamFile(f, "text/plain; charset=utf-8");
            f.close();
            return;
        }
        if (f) {
            f.close();
        }
        config_ensure_file();  // 不存在/空文件时生成默认再回模板
        _webserver->send(200, "text/plain; charset=utf-8", config_default_template());
    }

    void Web_Server::handle_config_post() {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        // 原始文本走 arg("plain")（非 form 的 POST body，框架自动放这）；
        // 前端若用 form-urlencoded 发送会被框架拆成参数，兜底收 config 字段。
        String body;
        if (_webserver->hasArg("plain")) {
            body = _webserver->arg("plain");
        } else if (_webserver->hasArg("config")) {
            body = _webserver->arg("config");
        } else {
            _webserver->send(400, "application/json", "{\"status\":\"no body, send raw text/plain\"}");
            return;
        }
        String trimmedBody = body;
        trimmedBody.trim();
        if (trimmedBody.length() == 0) {
            _webserver->send(400, "application/json", "{\"status\":\"empty config rejected\"}");
            return;
        }
        if (body.length() > CONFIG_MAX_SIZE) {
            _webserver->send(413, "application/json", "{\"status\":\"config too large, max 8192 bytes\"}");
            return;
        }
        size_t spiffsFree = spiffs_free();
        // 替换已有配置时旧文件空间可回收，计入可用量；否则
        // SPIFFS 接近满时连改个小配置都被拒。
        File   oldCfg     = SPIFFS.open(CONFIG_PATH, FILE_READ);
        size_t oldCfgSize = (oldCfg && !oldCfg.isDirectory()) ? oldCfg.size() : 0;
        if (oldCfg) {
            oldCfg.close();
        }
        if (spiffsFree + oldCfgSize < body.length() + 1024) {
            _webserver->send(507, "application/json", "{\"status\":\"not enough SPIFFS space\"}");
            return;
        }
        // 先写临时文件再改名，写失败不毁旧配置。
        const char* tmpPath = "/config.yaml.tmp";
        File        f       = SPIFFS.open(tmpPath, FILE_WRITE);
        if (!f) {
            _webserver->send(500, "application/json", "{\"status\":\"cannot open config for write\"}");
            return;
        }
        size_t written = f.print(body);
        f.close();
        if (written != body.length()) {
            SPIFFS.remove(tmpPath);
            _webserver->send(500, "application/json", "{\"status\":\"config write failed\"}");
            return;
        }
        // 备份改名策略：旧配置先改名 .bak，tmp 到位后删 .bak；
        // tmp 改名失败把 .bak 改回。旧写法先删旧再改名，改名
        // 失败就把配置丢了（开机只能生成默认模板）。
        const char* bakPath = "/config.yaml.bak";
        bool        hadOld  = SPIFFS.exists(CONFIG_PATH);
        if (SPIFFS.exists(bakPath)) {
            SPIFFS.remove(bakPath);
        }
        if (hadOld && !SPIFFS.rename(CONFIG_PATH, bakPath)) {
            SPIFFS.remove(tmpPath);
            _webserver->send(500, "application/json", "{\"status\":\"config backup failed\"}");
            return;
        }
        if (!SPIFFS.rename(tmpPath, CONFIG_PATH)) {
            if (hadOld) {
                SPIFFS.rename(bakPath, CONFIG_PATH);  // 恢复旧配置
            }
            SPIFFS.remove(tmpPath);
            _webserver->send(500, "application/json", "{\"status\":\"config rename failed\"}");
            return;
        }
        if (hadOld) {
            SPIFFS.remove(bakPath);
        }
        snap_invalidate_flash();  // config.yaml 大小已变
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"Ok\",\"size\":" + String(body.length()) + "}");
    }

    // 应用配置：逐行解析 key: value，映射到现有 FloatSetting 并调
    // setStringValue——它自带数值格式/范围校验且直接写 NVS 持久化，
    // 等价于发 $110=值，不用自己拼 $$ 命令。抬/落笔高度无 $$ 对应，
    // 存 NVS（pen_z_set）。返回 JSON：
    // {"status":"Ok"|"partial","applied":[{"key":"x_max_rate",
    //   "grbl":"$110","value":10000.000}],"unknown":["foo"],
    //  "errors":["x_max_rate: rejected"]}
    // 有 errors 时 status=partial（其余键已应用），HTTP 仍 200；
    // 配置文件不存在 404。
    // 解析并应用配置文本，jsonOut 回结果 JSON；无 errors 返回 true。
    static bool config_apply_text(const String& text, String& jsonOut) {

        struct ConfigKey {
            const char*   key;
            const char*   grbl;  // 如 "110"，pen_* 为 NULL
            FloatSetting* setting;
        };
        const ConfigKey keys[] = {
            { "x_steps_per_mm", "100", axis_settings[X_AXIS]->steps_per_mm },
            { "y_steps_per_mm", "101", axis_settings[Y_AXIS]->steps_per_mm },
            { "z_steps_per_mm", "102", axis_settings[Z_AXIS]->steps_per_mm },
            { "x_max_rate", "110", axis_settings[X_AXIS]->max_rate },
            { "y_max_rate", "111", axis_settings[Y_AXIS]->max_rate },
            { "z_max_rate", "112", axis_settings[Z_AXIS]->max_rate },
            { "x_acceleration", "120", axis_settings[X_AXIS]->acceleration },
            { "y_acceleration", "121", axis_settings[Y_AXIS]->acceleration },
            { "z_acceleration", "122", axis_settings[Z_AXIS]->acceleration },
            { "x_max_travel", "130", axis_settings[X_AXIS]->max_travel },
            { "y_max_travel", "131", axis_settings[Y_AXIS]->max_travel },
            { "z_max_travel", "132", axis_settings[Z_AXIS]->max_travel },
            { "junction_deviation", "11", junction_deviation },
            { "arc_tolerance", "12", arc_tolerance },
            { "pen_up_z", NULL, NULL },
            { "pen_down_z", NULL, NULL },
        };

        String applied, unknown, errors;
        auto   addItem = [](String& list, const String& item) {
            if (list.length() > 0) {
                list += ",";
            }
            list += item;
        };

        int start = 0;
        while (start <= (int)text.length()) {
            int    nl   = text.indexOf('\n', start);
            String line = nl < 0 ? text.substring(start) : text.substring(start, nl);
            start       = nl < 0 ? (int)text.length() + 1 : nl + 1;
            line.trim();
            if (line.length() == 0 || line[0] == '#') {
                continue;
            }
            int colon = line.indexOf(':');
            if (colon <= 0) {
                addItem(errors, "\"" + json_escape(line) + ": no colon\"");
                continue;
            }
            String key   = line.substring(0, colon);
            String value = line.substring(colon + 1);
            key.trim();
            key.toLowerCase();
            if (key.startsWith("$")) {
                key = key.substring(1);
            }
            value.trim();
            int hash = value.indexOf('#');  // 行内注释
            if (hash >= 0) {
                value = value.substring(0, hash);
                value.trim();
            }
            if (value.length() >= 2 &&
                ((value[0] == '"' && value[value.length() - 1] == '"') ||
                 (value[0] == '\'' && value[value.length() - 1] == '\''))) {
                value = value.substring(1, value.length() - 1);
                value.trim();
            }
            const ConfigKey* match = NULL;
            for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
                if (key == keys[i].key || (keys[i].grbl && key == keys[i].grbl)) {
                    match = &keys[i];
                    break;
                }
            }
            if (!match) {
                addItem(unknown, "\"" + json_escape(key) + "\"");
                continue;
            }
            if (match->setting) {
                // setStringValue 自带格式/范围校验（超范围返回错误不写入）；
                // 基类 String 重载被派生类同名函数隐藏，只能传 char*。
                char vbuf[64];
                value.toCharArray(vbuf, sizeof(vbuf));
                if (value.length() >= sizeof(vbuf) || match->setting->setStringValue(vbuf) != Error::Ok) {
                    addItem(errors, "\"" + String(match->key) + ": rejected value " + json_escape(value) + "\"");
                    continue;
                }
                addItem(applied, "{\"key\":\"" + String(match->key) + "\",\"grbl\":\"$" + match->grbl +
                                     "\",\"value\":" + String(match->setting->getStringValue()) + "}");
            } else {
                // pen_up_z / pen_down_z：无 $$ 对应，校验后存 NVS
                char* endp = NULL;
                float v    = strtof(value.c_str(), &endp);
                // !(v>=-50) 同时挡 NaN（strtof("nan") 的比较全为假，
                // 旧写法 NaN 能存进 NVS，网页生成 G-code 全乱）
                if (!endp || *endp != '\0' || !(v >= -50.0f) || v > 50.0f) {
                    addItem(errors, "\"" + String(match->key) + ": rejected value " + json_escape(value) + "\"");
                    continue;
                }
                if (!pen_z_set(match->key, v)) {
                    addItem(errors, "\"" + String(match->key) + ": NVS write failed\"");
                    continue;
                }
                char buf[16];
                snprintf(buf, sizeof(buf), "%.3f", v);
                addItem(applied, "{\"key\":\"" + String(match->key) + "\",\"grbl\":null,\"value\":" + buf + "}");
            }
        }

        jsonOut = "{\"status\":\"";
        jsonOut += errors.length() > 0 ? "partial" : "Ok";
        jsonOut += "\",\"applied\":[" + applied + "],\"unknown\":[" + unknown + "],\"errors\":[" + errors + "]}";
        return errors.length() == 0;
    }

    // 读 config.yaml 并应用（不存在先自动生成默认）。boot=true 为开机
    // 自动应用：只打串口日志，不回 HTTP。
    static bool config_load_and_apply(String* jsonOut) {
        MuxLock spiffsLock(spiffs_mux);  // 与 core0 预扫描 SPIFFS 串行
        if (!config_ensure_file()) {
            if (jsonOut) {
                *jsonOut = "{\"status\":\"cannot create config\"}";
            }
            return false;
        }
        File f = SPIFFS.open(CONFIG_PATH, FILE_READ);
        if (!f || f.isDirectory() || f.size() > CONFIG_MAX_SIZE) {
            if (f) {
                f.close();
            }
            if (jsonOut) {
                *jsonOut = "{\"status\":\"cannot open config or too large\"}";
            }
            return false;
        }
        String text = f.readString();
        f.close();
        String json;
        bool   ok = config_apply_text(text, json);
        if (jsonOut) {
            *jsonOut = json;
        }
        return ok;
    }

    void Web_Server::handle_config_apply() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String json;
        config_load_and_apply(&json);
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
    }

    // 开机自动应用：Web_Server::begin 时调用（SPIFFS 已挂载、设置已
    // 从 NVS 加载）。config.yaml 不存在先生成默认再应用，存在则以
    // 文件为准覆盖为默认参数。只执行一次，防 WiFi 重连重复应用。
    void Web_Server::config_boot_apply() {
        static bool done = false;
        if (done) {
            return;
        }
        done    = true;
        bool ok = config_load_and_apply(NULL);
        grbl_sendf(CLIENT_ALL, "[MSG:config.yaml %s]\r\n", ok ? "applied" : "applied with errors, check values");
    }

    // 写字机：字体库管理（第二页）。库 = /fontdata 或 /fonts/<库名>/，
    // 内含 latin.json + medians/2~9.json。
    // GET  /fonts/list                 库列表：完整性/缺片/总字节/字数，
    //      每库 files:[{rel,size,exists}] 逐片明细（exists=文件
    //      存在且非空，与 missing 口径一致），顶层
    //      flash:{exists,size,name} 为 Flash 内置 font.bin.gz
    //      （无则 font.bin），供网页字体文件框全量列出。
    // POST /fonts/upload?lib=名&rel=latin.json|medians/N.json
    //      multipart 单文件流式写 SD（逐文件传，RAM 只占上传缓冲）
    // POST /fonts/delete?lib=名        删除整库（fontdata 或 fonts/<名>）
    // lib=fontdata 表示根目录库；其余为 /fonts/<lib>。库名与 rel 都
    // 走白名单校验，防路径穿越；单文件上限 8MB。
    static const size_t FONT_FILE_MAX = 8 * 1024 * 1024;

    // valid_font_lib_name/font_lib_path 定义在文件前部字体库发现段。
    static bool valid_font_rel(const String& rel) {
        if (rel == "latin.json" || rel == "latin.json.gz") {
            return true;
        }
        if (rel.length() == 14 && rel.startsWith("medians/") && rel[8] >= '2' && rel[8] <= '9' &&
            rel.substring(9) == ".json") {
            return true;
        }
        return rel.length() == 17 && rel.startsWith("medians/") && rel[8] >= '2' && rel[8] <= '9' &&
               rel.substring(9) == ".json.gz";
    }
    // 流式数字数：medians 分片里每个字形是 "字":[[[..]]]，数 ":[[ 出现
    // 次数（值里只有数字/逗号/括号，不会误报）；latin 是 "字":{"o":..}，
    // 数 ":{"o" 。分块读、跨块边界靠保留尾部字节拼接匹配。
    // 限时切片续数：固件 HTTP 单线程，首次统计 9 片几 MB 若在
    // 一个 /fonts/list 请求里扫完，全部接口堵几十秒到分钟级
    // （网页超时 aborted、WS 连不上）。现在每请求只数到
    // deadline 为止，进度（偏移/已数/跨块尾巴）存静态 job，
    // 回 glyphsPending，网页隔一会儿再问续数；数完才写缓存，
    // 半截计数绝不缓存。一次只数一个文件，其余排队等下轮。
    struct GlyphCountJob {
        String   path;
        uint32_t card     = 0;  // 开始数时那张卡，换卡进度作废
        uint32_t size     = 0;
        uint32_t mtime    = 0;  // 同大小换内容（拷卡覆盖）进度作废
        uint32_t offset   = 0;  // 已读字节数（不含 carry 重叠）
        uint32_t count    = 0;
        char     carry[8] = {};
        uint8_t  carryLen = 0;
        bool     active   = false;
    };
    static GlyphCountJob glyph_job;
    // 部分进度持久化：大分片（1MB+）在慢卡上要数很多轮，进度
    // 只放 RAM 时重启/重烧固件就从头数，永远数不完、字数缓存
    // 也永远不命中（只有整片数完才 put）。每轮续数后把
    // card/path/size/offset/count/carry 落 SPIFFS，重启后从
    // offset 续。文件小、只在统计未完成期间写，数完即删。
    static void glyph_job_persist(bool force = false) {
        // 节流：续数轮每轮写 SPIFFS（tmp+rename）既磨 Flash
        // 又与 core1 首页发送抢 SPIFFS/堆。进度落盘只为重启
        // 续数，5 秒/256KB 一次足够。
        static uint32_t lastPersistMs = 0;
        static uint32_t lastOffset = 0;
        if (glyph_job.active && !force &&
            (uint32_t)(millis() - lastPersistMs) < 5000 &&
            glyph_job.offset - lastOffset < 262144) {
            return;
        }
        lastPersistMs = millis();
        lastOffset = glyph_job.offset;
        MuxLock spiffsLock(spiffs_mux);
        if (!glyph_job.active) {
            SPIFFS.remove("/glyphjob.txt");
            return;
        }
        File f = SPIFFS.open("/glyphjob.tmp", FILE_WRITE);
        if (!f) {
            return;  // SPIFFS 满：降级为仅 RAM 进度
        }
        char carryHex[17] = {};
        for (int i = 0; i < glyph_job.carryLen && i < 8; i++) {
            snprintf(carryHex + i * 2, 3, "%02x",
                     (uint8_t)glyph_job.carry[i]);
        }
        bool ok = f.printf("%lu %lu %lu %lu %lu %s %s\n",
                           (unsigned long)glyph_job.card,
                           (unsigned long)glyph_job.size,
                           (unsigned long)glyph_job.mtime,
                           (unsigned long)glyph_job.offset,
                           (unsigned long)glyph_job.count,
                           carryHex[0] ? carryHex : "-",
                           glyph_job.path.c_str()) > 0;
        f.close();
        if (!ok) {
            SPIFFS.remove("/glyphjob.tmp");
            return;
        }
        SPIFFS.remove("/glyphjob.txt");
        SPIFFS.rename("/glyphjob.tmp", "/glyphjob.txt");
    }
    static void glyph_job_clear_persist() {
        MuxLock spiffsLock(spiffs_mux);
        SPIFFS.remove("/glyphjob.txt");
        SPIFFS.remove("/glyphjob.tmp");
    }
    // 读回上次未数完的进度（不校验是否还对应当前库表，由
    // build_fonts_json 的 jobAlive 核对把关，失效就清）。
    static void glyph_job_load_persist() {
        if (glyph_job.active) {
            return;
        }
        MuxLock spiffsLock(spiffs_mux);
        File f = SPIFFS.open("/glyphjob.txt", FILE_READ);
        if (!f) {
            return;
        }
        String line = f.readStringUntil('\n');
        f.close();
        line.trim();
        // "card size mtime offset count carryHex path"（path
        // 可含空格；旧格式无 mtime，解析后 jobAlive 核对
        // 不上会被清掉重数，不会吃错进度）
        int sp[6];
        sp[0] = line.indexOf(' ');
        for (int i = 1; i < 6; i++) {
            sp[i] = sp[i - 1] < 0 ? -1 : line.indexOf(' ', sp[i - 1] + 1);
        }
        if (sp[5] < 0 || sp[5] + 1 >= (int)line.length()) {
            glyph_job_clear_persist();
            return;
        }
        GlyphCountJob job;
        job.card   = (uint32_t)line.substring(0, sp[0]).toInt();
        job.size   = (uint32_t)line.substring(sp[0] + 1, sp[1]).toInt();
        job.mtime  = (uint32_t)line.substring(sp[1] + 1, sp[2]).toInt();
        job.offset = (uint32_t)line.substring(sp[2] + 1, sp[3]).toInt();
        job.count  = (uint32_t)line.substring(sp[3] + 1, sp[4]).toInt();
        String hex = line.substring(sp[4] + 1, sp[5]);
        job.path   = line.substring(sp[5] + 1);
        if (!job.card || !job.size || job.offset > job.size ||
            job.path[0] != '/' || hex.length() % 2 != 0 ||
            hex.length() > 16) {
            glyph_job_clear_persist();
            return;
        }
        if (hex != "-") {
            for (size_t i = 0; i + 1 < hex.length(); i += 2) {
                auto hv = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                int hi = hv(hex[i]), lo = hv(hex[i + 1]);
                if (hi < 0 || lo < 0) {
                    glyph_job_clear_persist();
                    return;
                }
                job.carry[job.carryLen++] = (char)(hi * 16 + lo);
            }
        }
        job.active = true;
        glyph_job  = job;
    }
    // 返回 1=数完（outCount 有效） 0=未数完下轮续 -1=读错放弃
    static int count_glyphs_slice(File& f, bool latin, const String& path,
                                  uint32_t mtime, uint32_t deadlineMs,
                                  uint32_t& outCount) {
        const char* pat    = latin ? "\":{\"o\"" : "\":[[";
        size_t      patLen = strlen(pat);
        char*       buf    = (char*)io_buf_for_task();
        size_t      bufSize = io_buf_size_for_task();
        if (!buf || bufSize <= 16) return 0;  // 无独立缓冲不回退互踩，下轮续
        uint32_t    fileSize = f.size();
        if (!glyph_job.active || glyph_job.path != path ||
            glyph_job.size != fileSize ||
            glyph_job.card != sd_card_id()) {
            // mtime 不一致不重置进度：慢卡目录项 mtime 偶发
            // 读成 0/旧值时旧写法整片重数（offset 反复回退
            // 到首切片）；同路径同大小同卡续数，上传换文件
            // 由 glyph_cache_invalidate 清 job 把关。
            glyph_job          = GlyphCountJob();
            glyph_job.path     = path;
            glyph_job.card     = sd_card_id();
            glyph_job.size     = fileSize;
            glyph_job.mtime    = mtime;
            glyph_job.active   = true;
        }
        glyph_job.mtime = mtime;
        if (!f.seek(glyph_job.offset)) {
            return -1;  // seek 毛刺保留进度，下轮续，不整片重数
        }
        size_t carry = glyph_job.carryLen;
        memcpy(buf, glyph_job.carry, carry);
        int chunks = 0;
        while (glyph_job.offset < fileSize) {
            if (scan_should_abort() || scan_yield_to_web()) {
                memcpy(glyph_job.carry, buf, carry);
                glyph_job.carryLen = (uint8_t)carry;
                outCount = glyph_job.count;
                return 0;  // 运动/网页客户端在场，释放 claim 下轮续数
            }
            Web_Server::ws_pump();
            // 不再每块 scan_wait_http：预扫描时网页在场上面
            // scan_yield_to_web 已整片让出，handler 计数时它
            // 是 no-op，纯属每块多一次判断/节流开销。
            if (++chunks >= 32) {  // 每 256KB 让一次 CPU（8KB 块）
                chunks = 0;
                COMMANDS::wait(0);
                vTaskDelay(1);
            }
            int v = f.read((uint8_t*)buf + carry, bufSize - carry);
            if (v <= 0) {
                // 读错（400kHz 下 CRC 毛刺）保留 offset/carry
                // 下轮续数：旧写法清 job+持久进度，1MB 分片
                // 数到一半一个毛刺就从头重数，永远数不完。
                // 半截计数仍不缓存（只有 r==1 才 put）。
                memcpy(glyph_job.carry, buf, carry);
                glyph_job.carryLen = (uint8_t)carry;
                outCount = glyph_job.count;
                return -1;
            }
            glyph_job.offset += (uint32_t)v;
            size_t total = carry + (size_t)v;
            // 以 ':'（pat[1]）为锚点搜：每字形引号有 2~4 个、
            // 冒号只有 1~2 个，memchr 命中次数减半，慢卡上
            // CPU 扫描不再拖读卡。模式起点 = 锚点-1，跨块靠
            // carry 保留尾部，起点不会落到 buf 之前。
            size_t i     = 1;
            while (i + patLen - 1 <= total) {
                const char* hit = (const char*)memchr(buf + i, pat[1],
                                                      total - patLen + 2 - i);
                if (!hit) {
                    break;
                }
                i = (size_t)(hit - buf);
                if (memcmp(buf + i - 1, pat, patLen) == 0) {
                    glyph_job.count++;
                    i += patLen - 1;
                } else {
                    i++;
                }
            }
            carry = total > patLen - 1 ? patLen - 1 : total;
            memmove(buf, buf + total - carry, carry);
            if (glyph_job.offset < fileSize &&
                (int32_t)(millis() - deadlineMs) >= 0) {
                memcpy(glyph_job.carry, buf, carry);
                glyph_job.carryLen = (uint8_t)carry;
                // 部分计数也回给调用方显示进度（不缓存）：旧
                // 写法大分片数完前整片不计入，字数长时间停在
                // 小分片之和（如 448），看起来像统计卡死。
                outCount = glyph_job.count;
                return 0;  // 本轮预算用完，下轮从 offset 续
            }
        }
        outCount         = glyph_job.count;
        glyph_job.active = false;
        return 1;
    }

    // 字数缓存：按卡身份+路径+大小+mtime 缓存，同大小换
    // 内容（拷卡覆盖、FAT 时间变了）不吃旧数；大小/mtime
    // 都没变不重扫整片
    // （9 片最大约几 MB）。旧缓存只在 RAM，每次重启后首次
    // /fonts/list 都要全量重扫几 MB；现在持久化到 SPIFFS
    // /glyphcache.txt，重启后直接命中。上传提交/删库时按路径
    // 失效并同步落盘（同大小换内容也不吃旧数）；换卡后卡身份
    // 对不上，另一张卡同路径同大小也不会吃旧数，换回原卡仍命中。
    struct GlyphCacheEntry {
        String   path;
        uint32_t card   = 0;  // sd_card_id()，0 = 不明/旧格式不用
        uint32_t size   = 0;
        uint32_t mtime  = 0;
        uint32_t glyphs = 0;
        bool     valid  = false;
    };
    static GlyphCacheEntry glyph_cache[72];  // 8 库x9 片，160 条 BSS 白占约 3KB
    static int             glyph_cache_next   = 0;
    static bool            glyph_cache_loaded = false;
    static bool            glyph_cache_dirty  = false;

    static void glyph_cache_save() {
        if (!glyph_cache_loaded || !glyph_cache_dirty) {
            return;
        }
        MuxLock spiffsLock(spiffs_mux);
        // 写 tmp 再改名：旧写法直接截断原文件写，断电/写满时
        // 缓存文件半截损坏且 dirty 被清掉不再重试。写失败保留
        // dirty，下次有机会再落盘。
        File f = SPIFFS.open("/glyphcache.tmp", FILE_WRITE);
        if (!f) {
            return;  // SPIFFS 满/未挂载：缓存降级为仅 RAM，不报错
        }
        bool ok = true;
        for (auto& e : glyph_cache) {
            if (e.valid && e.card &&
                f.printf("%lu %lu %lu %lu %s\n", (unsigned long)e.card,
                         (unsigned long)e.size, (unsigned long)e.mtime,
                         (unsigned long)e.glyphs,
                         e.path.c_str()) <= 0) {
                ok = false;
                break;
            }
        }
        f.close();
        if (!ok) {
            SPIFFS.remove("/glyphcache.tmp");
            return;
        }
        if (SPIFFS.exists("/glyphcache.txt")) {
            SPIFFS.remove("/glyphcache.txt");
        }
        if (SPIFFS.rename("/glyphcache.tmp", "/glyphcache.txt")) {
            glyph_cache_dirty = false;
            snap_invalidate_flash();  // glyphcache.txt 大小已变
        }
    }
    static void glyph_cache_ensure_loaded() {
        if (glyph_cache_loaded) {
            return;
        }
        glyph_cache_loaded = true;  // 先置位，防 save 里重入
        MuxLock spiffsLock(spiffs_mux);
        File f = SPIFFS.open("/glyphcache.txt", FILE_READ);
        if (!f) {
            return;
        }
        int lines = 0;
        while (f.available() && lines < 144) {  // 条目上限 72，坏文件不无限读
            lines++;
            String line = f.readStringUntil('\n');
            if (line.length() > 256) {
                continue;  // 正常行远短于此，超长是损坏数据
            }
            line.trim();
            // 新格式 "card size mtime glyphs path"（path 可含
            // 空格，只切前四个空格）。旧格式无 mtime、不知道
            // 文件换没换过，一律不用、重数一次（path 以 '/'
            // 开头，旧格式第四段是 path 不是数字，靠它区分）。
            int sp1 = line.indexOf(' ');
            int sp2 = sp1 < 0 ? -1 : line.indexOf(' ', sp1 + 1);
            int sp3 = sp2 < 0 ? -1 : line.indexOf(' ', sp2 + 1);
            int sp4 = sp3 < 0 ? -1 : line.indexOf(' ', sp3 + 1);
            if (sp1 <= 0 || sp2 <= sp1 || sp3 <= sp2 || sp4 <= sp3 ||
                sp4 + 1 >= (int)line.length() ||
                line[sp3 + 1] < '0' || line[sp3 + 1] > '9' ||
                line[sp4 + 1] != '/') {
                continue;  // 坏行/旧格式跳过（断电写一半等）
            }
            uint32_t card   = (uint32_t)line.substring(0, sp1).toInt();
            uint32_t size   = (uint32_t)line.substring(sp1 + 1, sp2).toInt();
            uint32_t mtime  = (uint32_t)line.substring(sp2 + 1, sp3).toInt();
            uint32_t glyphs = (uint32_t)line.substring(sp3 + 1, sp4).toInt();
            String   path   = line.substring(sp4 + 1);
            if (card == 0 || size == 0 || path[0] != '/') {
                continue;
            }
            GlyphCacheEntry& e = glyph_cache[glyph_cache_next];
            glyph_cache_next   = (glyph_cache_next + 1) % 72;
            e.path             = path;
            e.card             = card;
            e.size             = size;
            e.mtime            = mtime;
            e.glyphs           = glyphs;
            e.valid            = true;
        }
        f.close();
    }

    static bool glyph_cache_get(const String& path, uint32_t size,
                                uint32_t mtime, uint32_t& glyphs) {
        glyph_cache_ensure_loaded();
        uint32_t card = sd_card_id();
        if (!card) {
            return false;  // 不知道是哪张卡，不吃缓存
        }
        for (auto& e : glyph_cache) {
            if (e.valid && e.card == card && e.size == size &&
                e.mtime == mtime && e.path.equalsIgnoreCase(path)) {
                glyphs = e.glyphs;
                return true;
            }
        }
        return false;
    }
    static void glyph_cache_put(const String& path, uint32_t size,
                                uint32_t mtime, uint32_t glyphs) {
        glyph_cache_ensure_loaded();
        uint32_t card = sd_card_id();
        if (!card) {
            return;  // 卡身份不明不缓存，免得记到别的卡头上
        }
        for (auto& e : glyph_cache) {
            if (e.valid && e.card == card && e.path.equalsIgnoreCase(path)) {
                if (e.size != size || e.mtime != mtime || e.glyphs != glyphs) {
                    e.size             = size;
                    e.mtime            = mtime;
                    e.glyphs           = glyphs;
                    glyph_cache_dirty  = true;
                }
                return;
            }
        }
        GlyphCacheEntry& e = glyph_cache[glyph_cache_next];
        glyph_cache_next   = (glyph_cache_next + 1) % 72;
        e.path             = path;
        e.card             = card;
        e.size             = size;
        e.mtime            = mtime;
        e.glyphs           = glyphs;
        e.valid            = true;
        glyph_cache_dirty  = true;
    }
    // 路径前缀失效匹配：大小写不敏感（FAT 同一文件可经
    // /FONTS/... 删改，旧写法大小写敏感漏失效吃旧数），且
    // 必须落在段边界（删 /fonts/楷 不能连带失效 /fonts/楷体
    // 的缓存；前缀本身以 '/' 结尾或与全路径相等也算边界）
    static bool path_prefix_match_ci(const String& path,
                                     const String& prefix) {
        String p = prefix;
        while (p.length() > 1 && p.endsWith("/")) {
            p = p.substring(0, p.length() - 1);
        }
        if (p.length() == 0 || path.length() < p.length()) return false;
        if (!path.substring(0, p.length()).equalsIgnoreCase(p)) return false;
        return path.length() == p.length() || path[p.length()] == '/' ||
               p.endsWith("/");
    }
    static volatile bool glyph_invalidate_pending = false;
    static void glyph_cache_invalidate(const String& pathPrefix) {
        // 字数缓存/job 与 core 0 预扫描共用，scan 锁串行化；
        // 调用方多占着 SD claim，扫描撞忙会退避释放 scan 锁，
        // 不会死等。
        MuxLock scanLock(scan_mux, 2000);
        if (!scanLock.locked) {
            // 超时不能静默放弃失效：登记待失效，prescan
            // 下一 tick 持 scan 锁时全量清字数缓存/job
            glyph_invalidate_pending = true;
            font_libs_cache_valid = false;
            font_boot_done        = false;
            snap_invalidate_fonts();
            snap_sd_invalidate_all();
            return;
        }
        glyph_cache_ensure_loaded();
        if (glyph_job.active &&
            path_prefix_match_ci(glyph_job.path, pathPrefix)) {
            glyph_job.active = false;  // 正在数的文件被换掉，进度作废
            glyph_job_clear_persist();
        }
        bool hit = false;
        for (auto& e : glyph_cache) {
            if (e.valid && path_prefix_match_ci(e.path, pathPrefix)) {
                e.valid           = false;
                glyph_cache_dirty = true;
                hit               = true;
            }
        }
        // SD 文件增删后整树列表/容量已变，快照恒失效。
        snap_sd_invalidate_all();
        // 动了字体只登记那一个库待扫（扫它一个更新缓冲），
        // 不全量失效：脱机每传一次 writing.gcode 都清的话，
        // 下次查字体状态要全量重扫目录。路径解析不出库名
        // 又确实像字体时才退回全量失效+上电式重扫一次。
        String lower = pathPrefix;
        lower.toLowerCase();
        bool fontish = hit || lower.indexOf("font") >= 0 ||
                       lower.endsWith(".json") ||
                       lower.endsWith(".json.gz");
        if (fontish) {
            String path = pathPrefix;
            if (!path.startsWith("/")) {
                path = "/" + path;
            }
            int    s1    = path.indexOf('/', 1);
            String first = s1 > 0 ? path.substring(1, s1)
                                  : path.substring(1);
            String rest  = s1 > 0 ? path.substring(s1 + 1) : String("");
            String firstLower = first;
            firstLower.toLowerCase();
            if (firstLower == "fontdata") {
                font_request_rescan("fontdata", "/fontdata");
            } else if (firstLower == "fonts" && !rest.length()) {
                // 整个 /fonts 目录被删/建，单库更新覆盖不了
                font_libs_cache_valid = false;
                font_boot_done        = false;
                snap_invalidate_fonts();
            } else if (firstLower == "fonts" && rest.length()) {
                int    s2  = rest.indexOf('/');
                String lib = s2 > 0 ? rest.substring(0, s2) : rest;
                if (valid_font_lib_name(lib)) {
                    font_request_rescan(lib, "/fonts/" + lib);
                } else {
                    font_libs_cache_valid = false;
                    font_boot_done        = false;
                    snap_invalidate_fonts();
                }
            } else if (hit || rest.startsWith("medians/") ||
                       rest == "latin.json" || rest == "latin.json.gz") {
                // 根目录位置的库（/<库名>/...）
                if (valid_font_lib_name(first)) {
                    font_request_rescan(first, "/" + first);
                }
            } else if (lower.indexOf("font") >= 0) {
                font_libs_cache_valid = false;
                font_boot_done        = false;
                snap_invalidate_fonts();
            }
            // 其余 .json（如配置）与字体无关，不动字体缓冲
        }
        glyph_cache_save();  // 立刻落盘，重启后不吃旧数
    }

    // 流式抽字核心（/fonts/glyphs 与字体预览缓冲共用）：
    // 调用方须已 claim SD。glyphsJson 回 {"字":[[...]]|null,...}，
    // 分片只有 .gz 无法流式扫时 fallback=true、该字回 null。
    // readError=true 表示分片读到一半出错/打开失败（该字
    // null 不是真缺字）：预览缓冲据此不置 valid 下轮重试，
    // 抽字接口据此回 fallback 让网页走整片。
    struct GlyphReq {
        // ch/pat 定长数组不走堆：旧版每条 3 个 String，128 条
        // 光 ch/pat 就 256 次小分配常驻打碎堆。字最多 4 字节
        // UTF-8，pat = 引用号+字+引用号+冒号 <= 7 字节。
        char   ch[5]  = {};
        char   pat[9] = {};
        String value;  // 截取的 [[...]] 原文，用完真释放容量
        int    shard = 0;
        bool   found = false;
    };
    static GlyphReq* extract_reqs_by_task[2] = { nullptr, nullptr };
    // core 0 只抽预览 6 字，32 条足够；core 1 网页抽字一批
    // 最多 128 字。两核都按 128 预分配白占约 4KB 堆，SD
    // 挂载重试时正是这几 KB 让 esp_vfs_fat_sdmmc_mount
    // 回 ESP_ERR_NO_MEM（0x101）。
    static const int extract_req_cap[2] = { 16, 128 };
    // 预览抽字续抽状态（仅预览 6 字用，body 必须每轮相同，
    // found/value 按 req 顺序对应）：预览字散在 4 个分片，
    // 从头扫到最后一个字约 2.4MB，慢卡/低频下单轮 2.5s
    // 预算必然扫不完。旧写法超时整条作废+60s 退避后从头
    // 再扫，永远扫不完、预览永远「未加载」。现在超时/让行
    // 时记下分片号+文件偏移+已找到的字形，下一轮 seek 续
    // 扫，几轮内必然抽完。value 只在抽取期间暂存（每字几
    // 百字节），抽完即释放，不增常驻。
    struct GlyphExtractResume {
        bool     active = false;
        int      shard  = 2;   // 下一轮从哪个分片续
        uint32_t offset = 0;   // 该分片内的续扫偏移
        bool     found[6] = {};
        String   value[6];
        void reset() {
            active = false;
            shard  = 2;
            offset = 0;
            for (int i = 0; i < 6; i++) {
                found[i] = false;
                string_release(value[i]);
            }
        }
        int foundCount() const {
            int n = 0;
            for (int i = 0; i < 6; i++) n += found[i] ? 1 : 0;
            return n;
        }
    };
    static void extract_glyphs(const String& path, const String& body,
                               String& glyphsJson, bool& fallback,
                               bool& readError, uint32_t budgetMs = 12000,
                               GlyphExtractResume* resume = nullptr) {
    readError = false;
    // 时间预算：旧写法无上限扫完整片，慢卡/低频下预览预抽
    // 持 scan 锁+SD claim 数十秒，网页接口全堵到 aborted。
    // 超时按读错处理：预览不置 valid 下轮重试，抽字接口回
    // fallback 走整片，不把半截结果当缺字。
    const uint32_t extractDeadline = millis() + budgetMs;
    // reqs 按核预分配常驻（heap_prealloc 开机分配）：旧写法
    // 每次 new GlyphReq[256] 约 11KB + 每字 3 个 String 分配
    // 释放，预览预抽与网页并发时堆碎片主源。core0/core1
    // 各一份不并发共用；条目 String 容量跨调用保留。
    int slot = in_prescan_task() ? 0 : 1;  // 0=预扫描预览 1=网页抽字
    if (!extract_reqs_by_task[slot]) {
        extract_reqs_by_task[slot] =
            new (std::nothrow) GlyphReq[extract_req_cap[slot]];
    }
    GlyphReq* reqs = extract_reqs_by_task[slot];
    int reqCap = extract_req_cap[slot];
    if (!reqs) {
        glyphsJson = "{}";
        fallback   = true;
        readError  = true;
        return;
    }
    int reqCount = 0;
    // 解 UTF-8、按分片号 (cp>>12) 分组、去重
    for (size_t i = 0; i < body.length() && reqCount < reqCap;) {
        uint8_t  c  = (uint8_t)body[i];
        uint32_t cp = 0;
        size_t   len = 0;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { i++; continue; }
        if (i + len > body.length()) break;
        bool ok = true;
        for (size_t k = 1; k < len; k++) {
            uint8_t cc = (uint8_t)body[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { i++; continue; }
        char chBuf[5] = {};
        memcpy(chBuf, body.c_str() + i, len);
        const char* ch = chBuf;
        i += len;
        int shard = (int)(cp >> 12);
        if (shard < 2 || shard > 9) continue;
        bool dup = false;
        for (int k = 0; k < reqCount; k++) {
            if (strcmp(reqs[k].ch, ch) == 0) { dup = true; break; }
        }
        if (dup) continue;
        reqs[reqCount].found = false;
        string_release(reqs[reqCount].value);
        snprintf(reqs[reqCount].ch, sizeof(reqs[reqCount].ch), "%s", ch);
        snprintf(reqs[reqCount].pat, sizeof(reqs[reqCount].pat),
                 "\"%s\":", ch);
        reqs[reqCount].shard = shard;
        reqCount++;
    }
    // 续抽种子：上一轮已找到的字直接置 found，不重扫
    bool useResume = resume && reqCount <= 6;
    if (useResume && resume->active) {
        for (int k = 0; k < reqCount; k++) {
            if (resume->found[k]) {
                reqs[k].found = true;
                reqs[k].value = resume->value[k];
            }
        }
    }
    fallback = false;
    bool stopExtract = false;  // 续抽模式读错即停，保住续扫点
    int startShard = (useResume && resume->active) ? resume->shard : 2;
    for (int shard = startShard; shard <= 9 && !stopExtract; shard++) {
        int pending = 0;
        size_t maxPat = 0;
        for (int k = 0; k < reqCount; k++) {
            if (reqs[k].shard == shard && !reqs[k].found) {
                pending++;
                size_t pl = strlen(reqs[k].pat);
                if (pl > maxPat) maxPat = pl;
            }
        }
        if (!pending) {
            if (useResume) { resume->shard = shard + 1; resume->offset = 0; }
            continue;
        }
        size_t resumeOff = (useResume && resume->active &&
                            resume->shard == shard) ? resume->offset : 0;
        String filePath = path + "/medians/" + String(shard) + ".json";
        File   f        = SD.open(filePath, FILE_READ);
        if (!f || f.isDirectory() || f.size() == 0) {
            bool plainExists = f && !f.isDirectory();
            if (f) f.close();
            File gz = SD.open(filePath + ".gz", FILE_READ);
            if (gz && !gz.isDirectory() && gz.size() > 0) fallback = true;
            if (gz) gz.close();
            // plain 分片明明存在却打不开/为空：读错不是缺字
            if (!fallback && (plainExists || SD.exists(filePath))) {
                readError = true;
            }
            if (useResume) {
                if (readError) {
                    // 停在该分片，下一轮从原续扫点重试
                    resume->active = true;
                    resume->shard  = shard;
                    resume->offset = (uint32_t)resumeOff;
                    stopExtract    = true;
                } else {
                    // .gz 分片抽不了/分片缺失：该片算完，不重试
                    resume->shard  = shard + 1;
                    resume->offset = 0;
                }
            }
            continue;
        }
        size_t shardSize  = f.size();
        size_t shardRead  = 0;
        if (resumeOff > 0) {
            if (resumeOff >= shardSize) {
                // 上一轮已读到片尾（缺字）：该片算完
                f.close();
                if (useResume) { resume->shard = shard + 1; resume->offset = 0; }
                continue;
            }
            if (!f.seek((uint32_t)resumeOff)) {
                readError = true;
                fallback  = true;
                f.close();
                if (useResume) {
                    resume->active = true;
                    resume->shard  = shard;
                    resume->offset = (uint32_t)resumeOff;
                    stopExtract    = true;
                }
                continue;
            }
            shardRead = resumeOff;
        }
        // 原地扫 IO 缓冲，不再每块拼 String：旧写法每 4KB 块
        // carry+String(iobuf) 两次分配拷贝、捕获逐字 += 反复
        // realloc，prescan 与网页并发时堆碎片化，free 55KB
        // 也 abort。carry 只留模式尾巴（<16B）放缓冲头部。
        char   carryBuf[16] = {};
        size_t carryLen     = 0;
        int    captureIdx   = -1;
        size_t captureStart = 0;  // 捕获中字形的模式文件偏移（续扫回退点）
        int    depth        = 0;
        bool   started      = false;
        int    chunkCount   = 0;
        // 中途停下时记续扫点：捕获中回退到模式起点重捕，
        // 否则回退 carry 长度免得漏掉跨块模式
        auto saveResumePoint = [&]() {
            if (!useResume) return;
            resume->active = true;
            resume->shard  = shard;
            resume->offset = (uint32_t)(captureIdx >= 0
                                            ? captureStart
                                            : shardRead - carryLen);
            stopExtract    = true;
        };
        while (pending > 0) {
            if (scan_should_abort() || scan_yield_to_web() ||
                (int32_t)(millis() - extractDeadline) >= 0) {
                readError = true;
                fallback  = true;
                saveResumePoint();
                break;
            }
            Web_Server::ws_pump();
            scan_wait_http();
            // 每 4 块（16KB）让行一次：旧写法每 4KB delay 1ms，
            // 2.4MB 预览光 delay 就 0.6s；网页任务优先级更高
            // 本就会抢占，不必每块睡
            if (in_prescan_task() && (++chunkCount & 3) == 0) vTaskDelay(1);
            uint8_t* iobuf = io_buf_for_task();
            size_t   iosz  = io_buf_size_for_task();
            if (!iobuf || iosz < 64) {
                fallback = true; readError = true;
                saveResumePoint();
                break;
            }
            memcpy(iobuf, carryBuf, carryLen);
            int v = f.read(iobuf + carryLen, iosz - 1 - carryLen);
            if (v <= 0) {
                if (shardRead < shardSize) {
                    readError = true;
                    saveResumePoint();
                }
                break;
            }
            shardRead += (size_t)v;
            size_t total  = carryLen + (size_t)v;
            size_t chunkBase = shardRead - total;  // iobuf[0] 的文件偏移
            iobuf[total]  = 0;
            carryLen      = 0;
            size_t pos    = 0;
            while (pos < total && pending > 0) {
                if (captureIdx >= 0) {
                    size_t segStart = pos;
                    size_t i        = pos;
                    for (; i < total; i++) {
                        char c = (char)iobuf[i];
                        if (c == '[') { depth++; started = true; }
                        else if (c == ']') depth--;
                        if (started && depth == 0) { i++; break; }
                    }
                    String& val = reqs[captureIdx].value;
                    if (val.length() + (i - segStart) > 65536) {
                        val = ""; captureIdx = -1; pending--;
                        // 续抽模式下超长值按缺字算完该字，不置
                        // readError（置了会整条重试同一坏值）
                        if (!useResume) readError = true;
                        pos = i; continue;
                    }
                    if (!val.length()) val.reserve(256);
                    string_append_range(val, (const char*)iobuf + segStart, i - segStart);
                    pos = i;
                    if (started && depth == 0) {
                        reqs[captureIdx].found = true;
                        pending--; captureIdx = -1;
                    }
                    continue;
                }
                int    hitIdx = -1;
                size_t hitPos = total;
                for (int k = 0; k < reqCount; k++) {
                    if (reqs[k].shard != shard || reqs[k].found) continue;
                    const char* pat    = reqs[k].pat;
                    size_t      patLen = strlen(pat);
                    if (patLen == 0 || pos + patLen > total) continue;
                    for (size_t at = pos; at + patLen <= total; at++) {
                        const char* q = (const char*)memchr(
                            iobuf + at, '"', total - patLen + 1 - at);
                        if (!q) break;
                        at = (size_t)(q - (const char*)iobuf);
                        if (memcmp(iobuf + at, pat, patLen) == 0) {
                            if (at < hitPos) { hitPos = at; hitIdx = k; }
                            break;
                        }
                    }
                }
                if (hitIdx < 0) {
                    size_t keep = maxPat > 0 ? maxPat - 1 : 0;
                    if (keep > sizeof(carryBuf)) keep = sizeof(carryBuf);
                    size_t avail = total - pos;
                    carryLen = avail < keep ? avail : keep;
                    memcpy(carryBuf, iobuf + total - carryLen, carryLen);
                    pos = total;
                    break;
                }
                captureIdx             = hitIdx;
                captureStart           = chunkBase + hitPos;
                reqs[captureIdx].value = "";
                depth                  = 0;
                started                = false;
                pos = hitPos + strlen(reqs[hitIdx].pat);
            }
        }
        f.close();
        if (useResume && !stopExtract) {
            // 该片扫完（找齐或到片尾缺字）：续扫点进下一片
            resume->shard  = shard + 1;
            resume->offset = 0;
        }
    }
    if (useResume) {
        // 已找到字形写回续抽状态；成功抽完由调用方 reset
        for (int k = 0; k < 6; k++) {
            if (k < reqCount && reqs[k].found) {
                resume->found[k] = true;
                resume->value[k] = reqs[k].value;
            } else {
                resume->found[k] = false;
                string_release(resume->value[k]);
            }
        }
        resume->active = readError;
    }
    glyphsJson.reserve(2048);
    glyphsJson = "{";
    for (int k = 0; k < reqCount; k++) {
        if (k) glyphsJson += ",";
        glyphsJson += "\""; json_escape_into(glyphsJson, reqs[k].ch, strlen(reqs[k].ch));
        glyphsJson += "\":";
        glyphsJson += reqs[k].found ? reqs[k].value : "null";
    }
    glyphsJson += "}";
    // 用完真释放：128 条 value 容量（每条预留 256B 起）常驻
    // 可达数十 KB，是 WS 连上 abort 的头号常驻。整表一起删，
    // 下次抽字重新分配（分配失败走 fallback，不 abort）。
    for (int k = 0; k < reqCount; k++) {
        string_release(reqs[k].value);
    }
    delete[] extract_reqs_by_task[slot];
    extract_reqs_by_task[slot] = nullptr;
}

    // ---- 字体样式预览字笔画缓冲区 ----
    // 预览字固定 6 个（田英章行书永）。旧网页预览走 noFetch
    // 只用已缓存分片，SD 库分片没加载过就永远显示「未加载」。
    // 现在上电预扫描字体阶段（build_fonts_json）顺带把每个
    // 库的 6 个预览字笔画抽进 RAM 缓冲，网页打开读
    // /fonts/preview 直接渲染，不拉整片。按库路径+卡身份+
    // 分片大小签名认缓存：上传/删库后签名变/库消失，只重抽
    // 那一个库；手动 force 全量重抽。分片只有 .gz 的库抽不
    // 了（fallback），预览回 null，网页维持未加载标注。
    static const char* FONT_PREVIEW_CHARS = "田英章行书永";
    struct FontPreviewEntry {
        String   path;
        String   glyphs;  // {"田":[[...]]|null,...}
        uint32_t sig      = 0;
        uint32_t card     = 0;
        uint32_t gen      = 0;
        bool     valid    = false;
        bool     fallback = false;
        uint32_t failMs   = 0;  // 上次无进展失败时刻，退避期内不重试
        GlyphExtractResume resume;  // 抽取中途的续扫状态，抽完 reset
    };
    // 堆分配不用静态数组：17 份带 String 的条目放 BSS 会溢出 dram
    static FontPreviewEntry* font_preview_cache = nullptr;
    static int               font_preview_count = 0;
    static bool font_preview_ensure_buf() {
        if (!font_preview_cache) {
            font_preview_cache = new (std::nothrow) FontPreviewEntry[FONT_LIB_MAX];
        }
        return font_preview_cache != nullptr;
    }
    // 开机堆还整时预分配常驻缓冲：快照/scratch/预览/抽字
    // reqs/SD 整树数组都在 prescan 启动前一次分配，之后
    // 全部复用容量，不再分配-释放循环打碎堆。失败降级为
    // 用时再分配（原路径），不 abort。
    // 减量版（SD 未挂载 NO_MEM 修复）：首版预分配约 45KB，
    // 开机首挂失败后热插拔/预扫描重试挂载时堆已被预分配
    // +网页占满，esp_vfs_fat_sdmmc_mount 回 0x101 永远挂
    // 不回来。scratch/快照只预留小容量，真拼大 JSON 时
    // builder 自己 reserve 扩容（那时卡已挂上）；抽字
    // value 不再预热 512x16。挂载本身另有 SDCard.cpp 的
    // 预留块保底，这里只把常驻量压到约 24KB。
    static void heap_prealloc() {
        // 砍常驻：只预分配扫描缓冲；抽字表/scratch/快照/整树/
        // 预览全部用时再分配、用完释放（nothrow 降级），
        // 开机堆留给 SD 挂载与网页首屏。
        scan_io_buf_init();
    }
    static uint32_t font_preview_sig(const FontLibScan& scan) {
        uint32_t sig = 2166136261u;
        for (int idx = 0; idx < 9; idx++) {
            sig = (sig ^ (scan.size[idx] + (scan.present[idx] ? 1 : 0))) *
                  16777619u;
            sig = (sig ^ scan.mtime[idx]) * 16777619u;
            sig = (sig ^ (scan.gz[idx] ? 0x677au : 0u)) * 16777619u;
        }
        return sig;
    }
    static void font_preview_invalidate_lib(const String& lib, const String& path) {
        MuxLock lock(preview_mux);
        for (int k = 0; font_preview_cache && k < font_preview_count; k++) {
            // 以 path 为键：按库名匹配会误伤同名不同位置的
            // 另一个库（/楷体 与 /fonts/楷体）；嵌套实际
            // 路径 path/lib 也算同一库
            const String& pp = font_preview_cache[k].path;
            if (pp.equalsIgnoreCase(path) ||
                pp.equalsIgnoreCase(path + "/" + lib)) {
                font_preview_cache[k].valid  = false;
                font_preview_cache[k].failMs = 0;
                font_preview_cache[k].resume.reset();
            }
        }
    }
    // 调用方须已 claim SD，libs 为当前发现结果。
    static void ensure_font_preview(FontLibInfo* libs, int libCount,
                                    bool force,
                                    const FontRescanReq* onlyQueue = nullptr,
                                    int onlyCount = 0,
                                    uint32_t budgetMs = 3000) {
        // preview 锁只护条目读写（短暂），抽字在锁外跑，网页
        // 读预览缓冲不等 core 0 抽字。调用方持 scan 锁，条目
        // 槽位不会被另一路 ensure 抢。
        {
            MuxLock lock(preview_mux);
            if (!font_preview_ensure_buf()) {
                return;
            }
        }
        uint32_t card = sd_card_id();
        uint32_t gen = sd_card_generation();
        // 剪枝（调用方持 preview_mux）：identityOnly 时只剪
        // 卡身份/代次对不上的（发现不完整时 libs 名单可能
        // 漏库，按名单剪会把还活着的库预览误删，下轮又要
        // 重抽；身份对不上则肯定是旧卡的，剪掉没风险）
        auto pruneStale = [&](bool identityOnly) {
            int w = 0;
            for (int k = 0; k < font_preview_count; k++) {
                bool alive = font_preview_cache[k].card == card &&
                             font_preview_cache[k].gen == gen;
                if (alive && !identityOnly) {
                    alive = false;
                    for (int i = 0; i < libCount; i++) {
                        if (font_preview_cache[k].path == libs[i].path) {
                            alive = true;
                            break;
                        }
                    }
                }
                if (alive) {
                    if (w != k) font_preview_cache[w] = font_preview_cache[k];
                    w++;
                }
            }
            // 尾部条目真释放容量，防旧库笔画串常驻锚住碎片
            for (int k = w; k < font_preview_count; k++) {
                string_release(font_preview_cache[k].path);
                string_release(font_preview_cache[k].glyphs);
                font_preview_cache[k].valid = false;
                font_preview_cache[k].resume.reset();
            }
            font_preview_count = w;
        };
        const uint32_t previewDeadline = millis() + budgetMs;
        for (int i = 0; i < libCount; i++) {
            if (onlyQueue) {  // 单库模式只抽待扫库，其余吃缓冲
                bool inOnly = false;
                for (int q = 0; q < onlyCount && !inOnly; q++) {
                    inOnly = libs[i].path.equalsIgnoreCase(onlyQueue[q].path) ||
                             libs[i].path.equalsIgnoreCase(
                                 onlyQueue[q].path + "/" + onlyQueue[q].lib);
                }
                if (!inOnly) continue;
            }
            if ((int32_t)(millis() - previewDeadline) >= 0) {
                break;  // 其余库下轮预扫描再抽，不一次堵几十秒
            }
            uint32_t sig = font_preview_sig(libs[i].scan);
            int      at  = -1;
            {
                MuxLock lock(preview_mux);
                for (int k = 0; k < font_preview_count; k++) {
                    if (font_preview_cache[k].path == libs[i].path) {
                        at = k;
                        break;
                    }
                }
                if (at >= 0 && !force && font_preview_cache[at].valid &&
                    font_preview_cache[at].card == card &&
                    font_preview_cache[at].gen == gen &&
                    font_preview_cache[at].sig == sig) {
                    continue;  // 缓冲命中，不重扫分片
                }
                // 无进展失败退避：续抽有进展的轮次不置 failMs，
                // 下一轮立刻续扫；一字节没推进（网页在场让行/
                // 分片打不开）才退避，续抽中退 1s、没续抽状态
                // 退 60s，免得每轮计数前白吃预览预算。旧写法
                // 超时整条作废+60s 退避从头扫，2.4MB 扫描量
                // 在 2.5s 预算内永远扫不完，预览永未加载。
                if (at >= 0 && !force && !font_preview_cache[at].valid &&
                    font_preview_cache[at].failMs &&
                    font_preview_cache[at].card == card &&
                    font_preview_cache[at].gen == gen &&
                    font_preview_cache[at].sig == sig &&
                    (uint32_t)(millis() - font_preview_cache[at].failMs) <
                        (font_preview_cache[at].resume.active ? 1000u : 60000u)) {
                    continue;
                }
                if (at < 0) {
                    // 缓冲只分配 FONT_LIB_MAX(8) 条，上限必须
                    // 同常量：旧写死 17（17 库时代残留）会在
                    // 8 条旧条目+新库时越界写堆、随机 abort。
                    if (font_preview_count >= FONT_LIB_MAX) {
                        pruneStale(font_discover_incomplete);
                    }
                    if (font_preview_count >= FONT_LIB_MAX) {
                        continue;
                    }
                    at = font_preview_count++;
                }
                FontPreviewEntry& e = font_preview_cache[at];
                // 库内容/卡变了或 force：旧续扫点作废从头抽
                if (force || e.card != card || e.gen != gen ||
                    e.sig != sig || e.path != libs[i].path) {
                    e.resume.reset();
                    e.failMs = 0;
                }
                e.path              = libs[i].path;
                e.sig               = sig;
                e.card              = card;
                e.gen               = gen;
                e.valid             = false;  // 抽完再置位，读方不拿半截
            }
            // 本轮起点（判进展用）：分片/偏移/已找到字数
            int      prevShard  = font_preview_cache[at].resume.shard;
            uint32_t prevOffset = font_preview_cache[at].resume.offset;
            int      prevFound  = font_preview_cache[at].resume.foundCount();
            String glyphs;  // 局部串，拷进预览缓存后即释放
            bool   fallback  = false;
            bool   readError = false;
            uint32_t remain = (uint32_t)(previewDeadline - millis());
            // handler 上下文切片短些（堵单线程 HTTP），预扫描
            // 给满 2.5s；没抽完靠续抽下一轮接着扫
            uint32_t slice = budgetMs;  // 与总预算同口径，续抽下轮续
            extract_glyphs(libs[i].path, FONT_PREVIEW_CHARS, glyphs,
                           fallback, readError,
                           remain < slice ? remain : slice,
                           &font_preview_cache[at].resume);
            MuxLock lock(preview_mux);
            FontPreviewEntry& e = font_preview_cache[at];
            e.fallback = fallback;
            if (!readError) {
                e.glyphs  = glyphs;
                e.valid   = true;
                e.failMs  = 0;
                e.resume.reset();  // 暂存字形释放，只留 glyphs
            } else {
                // 没抽完不置 valid（半截 null 不是缺字）；
                // 有进展不退避，下一轮/下次请求立刻续扫
                e.valid = false;
                bool progressed = e.resume.shard != prevShard ||
                                  e.resume.offset != prevOffset ||
                                  e.resume.foundCount() != prevFound;
                e.failMs = progressed ? 0 : millis();
            }
        }
        // 剪掉已删除/换卡后不存在的库条目；发现不完整时
        // 名单不可信，只剪身份对不上的（见 pruneStale）
        MuxLock pruneLock(preview_mux);
        pruneStale(font_discover_incomplete);
    }
    // 快路有效性：发现到的库全部 valid 才算建好。只看有
    // 任一 valid 时，多库里没抽完的那个永远不补抽、网页
    // 按不完整丢弃整份预览。发现缓冲不是当前卡时退回
    // 任一 valid（名单不可信，不强行补抽）。
    static bool font_preview_has_valid_current() {
        MuxLock  lock(preview_mux);
        uint32_t card = sd_card_id();
        if (!card || !font_preview_cache) return false;
        uint32_t gen = sd_card_generation();
        int valid = 0;
        for (int k = 0; k < font_preview_count; k++) {
            if (font_preview_cache[k].valid &&
                font_preview_cache[k].card == card &&
                font_preview_cache[k].gen == gen) {
                valid++;
            }
        }
        if (font_libs_cache_valid && font_libs_cache_card == card) {
            return valid >= font_libs_cache_count;
        }
        return valid > 0;
    }
    static String font_preview_json(bool mounted, bool busy) {
        MuxLock  lock(preview_mux);
        uint32_t card = sd_card_id();
        String json;  // 局部串返回移动语义，旧 static 与返回值双份常驻
        json.reserve(1024);  // 用时扩容，勿预占 8KB 挤 SD 挂载
        json = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"card\":"; append_u32(json, card);
        json += ",\"gen\":"; append_u32(json, sd_card_generation());
        json += ",\"chars\":\""; json += FONT_PREVIEW_CHARS;
        json += "\",\"libraries\":[";
        bool first = true;
        for (int k = 0; k < font_preview_count; k++) {
            const FontPreviewEntry& e = font_preview_cache[k];
            if (!mounted || !card || !e.valid || e.card != card) {
                continue;
            }
            if (!first) {
                json += ",";
            }
            first = false;
            json += "{\"path\":\""; json_escape_into(json, e.path);
            json += "\",\"fallback\":"; json += e.fallback ? "true" : "false";
            json += ",\"glyphs\":"; json += e.glyphs; json += "}";
        }
        json += "]}";
        return json;
    }
    // GET /fonts/preview：回上电预扫描好的预览字笔画缓冲；
    // 缓冲未建（刚开机/刚上传）时本请求内补抽，之后读缓冲。
    void Web_Server::handle_fonts_preview() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        // 缓冲已有当前卡的 valid 条目且无待扫：直接读缓冲
        // 回，不等 core 0 扫描；未挂载也直接回（不触发挂载
        // 阶梯，插卡由热插拔探测发现）
        {
            SDState live = get_sd_state(false);
            if (!font_rescan_pending() &&
                (live == SDState::NotPresent ||
                 font_preview_has_valid_current())) {
                bool mounted = live != SDState::NotPresent;
                bool busy    = live == SDState::BusyPrinting ||
                               live == SDState::BusyUploading;
                _webserver->sendHeader("Cache-Control", "no-cache");
                web_send_reliable(_webserver, 200, "application/json",
                                  font_preview_json(mounted, busy));
                return;
            }
        }
        MuxLock scanLock(scan_mux, 500);
        if (!scanLock.locked) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              font_preview_json(true, true));
            return;
        }
        if (font_rescan_pending()) {
            font_apply_pending_rescan(true, 800);  // 单库更新含预览重抽
        }
        bool    claimed = false;
        SDState state   = claim_sd_for_build(true, claimed);
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        if (claimed) {
            int libCount = discover_font_libs_cached(false);
            ensure_font_preview(font_libs_buf, libCount, false);
            sd_release_claim(SDState::BusyParsing);
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json",
                          font_preview_json(mounted, busy));
    }

    void Web_Server::handle_fonts_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        bool force = _webserver->hasArg("force") && _webserver->arg("force") == "1";
        if (!force && !font_rescan_pending()) {
            String& cached = http_scratch; cached = "";
            // fresh+拷贝+glyphsPending 判断同一持锁（requireDone）
            snap_fresh_copy(snap_fonts, true, true, cached);
            SDState live0 = get_sd_state(false);
            if (cached.length() &&
                live0 != SDState::BusyPrinting &&
                live0 != SDState::BusyUploading) {
                _webserver->sendHeader("Cache-Control", "no-cache");
                web_send_reliable(_webserver, 200, "application/json",
                                  cached);
                return;
            }
        }
        MuxLock scanLock(scan_mux, force ? 4000 : 500);
        if (!scanLock.locked) {
            String& stale = http_scratch;
            if (!snap_stale_copy(snap_fonts, stale)) {
                stale = "{\"mounted\":true,\"busy\":true,\"libraries\":[],"
                        "\"glyphsPending\":true,\"flash\":{\"exists\":false,"
                        "\"size\":0,\"name\":\"\"}}";
            }
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json", stale);
            return;
        }
        if (!force && font_rescan_pending()) {
            font_apply_pending_rescan(true, 800);  // 只扫待扫的那个库
        }
        SDState live = get_sd_state(false);
        if (!force && (live == SDState::BusyPrinting ||
                       live == SDState::BusyUploading)) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              "{\"mounted\":true,\"busy\":true,\"libraries\":[],"
                              "\"glyphsPending\":false,\"flash\":{\"exists\":false,"
                              "\"size\":0,\"name\":\"\"}}");
            return;
        }
        // glyphsPending 的快照绝不回：网页靠轮询本接口续数，
        // 回缓存字数永远不推进。须续数（发现走常驻缓冲、只
        // 数未缓存分片）并更新快照。字体快照无 TTL，按卡认。
        String& cachedSnap = http_scratch;
        if (!force &&
            snap_fresh_copy(snap_fonts, true, true, cachedSnap)) {
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json",
                              cachedSnap);
            return;
        }
        String&   json = build_scratch;
        SnapBuild build = build_fonts_json(json, force, true, 600);  // handler 只短数一截，其余后台慢扫续
        snap_store(snap_fonts, json, build);
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
        scratch_trim(json);
    }

    static SnapBuild build_fonts_json(String& out, bool force, bool waitClaim,
                                      uint32_t countBudgetMs,
                                      const FontRescanReq* onlyQueue,
                                      int onlyCount) {
        // 单库模式（上传/删库后）：只数/只抽待扫队列里那几个
        // 库，其余库字数/预览吃缓存，列表照常全量拼（不碰卡）。
        // 删库时队列库已不在缓冲，等于只更新列表不扫其他库。
        auto libInOnly = [&](const String& path) {
            if (!onlyQueue) return true;
            for (int q = 0; q < onlyCount; q++) {
                if (path.equalsIgnoreCase(onlyQueue[q].path) ||
                    path.equalsIgnoreCase(onlyQueue[q].path + "/" +
                                          onlyQueue[q].lib)) {
                    return true;
                }
            }
            return false;
        };
        SnapBuild cap; snap_capture(cap, snap_epoch_fonts);
        // Flash 内置字体与 SD 无关，忙/未挂载也照常返回
        String   flashName;
        uint32_t flashSize = 0;
        { MuxLock spiffsLock(spiffs_mux);
        for (const char* cand : { "/font.bin.gz", "/font.bin" }) {
            File f = SPIFFS.open(cand, FILE_READ);
            if (f && !f.isDirectory() && f.size() > 0) {
                flashName = cand + 1;  // 去掉开头 /
                flashSize = f.size();
                f.close();
                break;
            }
            if (f) {
                f.close();
            }
        } }
        bool    claimed = false;
        SDState state   = claim_sd_for_build(waitClaim, claimed);
        snap_capture(cap, cap.epoch);  // claim 后重捕获，见 fontdata builder
        bool    mounted = state != SDState::NotPresent;
        bool    busy    = mounted && !claimed;
        String& json = out;
        json.reserve(2048);
        json = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        if (!mounted) {
            char errCopy[96]; sd_last_mount_error_copy(errCopy, sizeof(errCopy));
            json += ",\"error\":\""; json_escape_into(json, errCopy); json += "\"";
        }
        bool glyphsPending = false;
        bool onlyPending   = false;
        json += ",\"libraries\":[";
        if (claimed) {
            // 发现+目录扫描一次拿全库与分片大小（见
            // discover_font_libs），只有字数缓存未命中的分片
            // 才打开读内容；缓存持久化在 SPIFFS，重启后通常
            // 全部命中，本接口不再扫几 MB 数据。
            FontLibInfo* libs     = font_libs_buf;
            int          libCount = discover_font_libs_cached(force);
            // 预览字笔画缓冲：上电字体阶段先抽好 6 个预览字，
            // 网页打开直接渲染；已缓存的库签名命中跳过，
            // 上传/删库只重抽签名变的那个库。
            // largest <8KB 时不抽预览：抽字要分配 value/JSON，
            // 碎片堆上只会读错重试并堵 scan 锁；预览下轮补。
            if ((force || heap_largest() >= 8192) &&
                !(in_prescan_task() && stroke_waiting > 0)) {
                // 预览预算：网页在场只给 700ms（续抽下轮续），
                // 无客户端上电给 2.5s 尽快抽完。旧写法每轮
                // 预览 3s+计数 6s+发现 2.5s 一阶段占卡十余
                // 秒，网页请求全超时/404。
                uint32_t pvBudget = in_prescan_task()
                    ? (ws_connected_count > 0 ? 500u : 1200u) : 1000u;
                ensure_font_preview(libs, libCount, force,
                                    onlyQueue, onlyCount, pvBudget);
            }
            glyph_job_load_persist();  // 重启后先续上次未数完的大分片
            // job 路径失效自愈：正在数的文件被删/改名、库不再
            // 被发现、换卡、大小变了或已有缓存时，旧 job 永远
            // 轮不到被续数，下面的循环又因"正数着别的文件"把
            // 所有未缓存分片永久标 pending。开数前先核对 job
            // 还对应当前卡上一个存在、未缓存的非 gz 分片，
            // 对不上就重置，本轮从头数别的分片。
            if (glyph_job.active) {
                bool jobAlive = false;
                if (glyph_job.card == sd_card_id()) {
                    for (int i = 0; i < libCount && !jobAlive; i++) {
                        for (int idx = 0; idx < 9; idx++) {
                            const FontLibScan& scan = libs[i].scan;
                            if (!scan.present[idx] || scan.gz[idx] ||
                                scan.size[idx] != glyph_job.size) {
                                continue;
                            }
                            {
                                String full = libs[i].path; full += "/";
                                font_rel_append(full, idx, false);
                                if (full != glyph_job.path) continue;
                            }
                            uint32_t cached = 0;
                            jobAlive = !glyph_cache_get(glyph_job.path,
                                                         glyph_job.size,
                                                         glyph_job.mtime,
                                                         cached);
                            break;
                        }
                    }
                }
                if (!jobAlive && !font_discover_incomplete) {
                    // 发现不完整（被网页让行截断、漏片）时名单
                    // 不可信，不能据此判 job 失效清进度——旧
                    // 写法截断一轮就整片重数。完整发现仍对不
                    // 上才清（文件真被删/换）。
                    glyph_job = GlyphCountJob();
                    glyph_job_clear_persist();
                }
            }
            // 字数统计时间预算：handler 每请求约 2.5s（远低于
            // 网页 30s 超时）；后台预扫描无客户端时给 10s，
            // 上电后尽快数完进缓存，打开网页直接显示最终字数。
            // 计数与拼 JSON 分开：预算内先数（正在数的分片续
            // 数；没在数的挑最小的未缓存分片先数，小库/小片
            // 先完成进缓存，不被 fontdata 的 1MB+ 大片堵在
            // 后面显示 0），数完一片预算还有余就接着数下一片。
            uint32_t effBudget = countBudgetMs;
            if (in_prescan_task()) {
                // 字数后台慢扫：小切片+长间隔（间隔见
                // prescan_tick），占空比压到两成上下，不抢
                // CPU/SD 让网页与笔画请求超时。进度持久化
                // 续数，慢扫不丢进度；急用笔画走抽字优先。
                uint32_t cap = ws_connected_count > 0 ? 400u : 800u;
                if (effBudget > cap) effBudget = cap;
                if (stroke_waiting > 0) effBudget = 0;
            }
            if (!force && heap_largest() < 8192 && effBudget > 500) {
                effBudget = 500;  // 低堆短切片，尽快放 scan 锁给网页
            }
            uint32_t countDeadline = millis() + effBudget;
            // 本轮读错的分片：跳过推进到下一片，不饿死调度。
            // 旧写法读错就 break，下一轮又挑同一片（最小的
            // 未缓存片）再读错，其余分片永远轮不到、字数
            // 永远 pending。失败片下轮再试（可能是瞬时毛刺）。
            static String failedPaths[16];
            int failedCount = 0;
            while ((int32_t)(millis() - countDeadline) < 0) {
                String target;  // 局部串不常驻
                uint32_t targetSize = 0;
                uint32_t targetMtime = 0;
                bool     targetLatin = false;
                if (glyph_job.active && onlyQueue) {
                    bool jobInOnly = false;
                    for (int q = 0; q < onlyCount && !jobInOnly; q++) {
                        jobInOnly = path_prefix_match_ci(
                            glyph_job.path, onlyQueue[q].path);
                    }
                    if (!jobInOnly) break;  // 别库续数不在单库模式数
                }
                if (glyph_job.active) {
                    target      = glyph_job.path;
                    targetSize  = glyph_job.size;
                    targetMtime = glyph_job.mtime;
                    targetLatin = target.endsWith("latin.json");
                } else {
                    for (int i = 0; i < libCount; i++) {
                        if (!libInOnly(libs[i].path)) continue;
                        for (int idx = 0; idx < 9; idx++) {
                            const FontLibScan& scan = libs[i].scan;
                            if (!scan.present[idx] || scan.gz[idx]) {
                                continue;
                            }
                            String full = libs[i].path; full += "/";
                            font_rel_append(full, idx, false);
                            bool failed = false;
                            for (int fi = 0; fi < failedCount; fi++)
                                failed = failed || failedPaths[fi] == full;
                            if (failed) {
                                continue;  // 本轮已读错，跳过推进
                            }
                            uint32_t cached = 0;
                            if (glyph_cache_get(full, scan.size[idx],
                                                scan.mtime[idx], cached)) {
                                continue;
                            }
                            if (!target.length() ||
                                scan.size[idx] < targetSize) {
                                target      = full;
                                targetSize  = scan.size[idx];
                                targetMtime = scan.mtime[idx];
                                targetLatin = idx == 0;
                            }
                        }
                    }
                }
                if (!target.length()) {
                    break;  // 全部数完
                }
                File     f = SD.open(target, FILE_READ);
                uint32_t n = 0;
                int      r = (f && !f.isDirectory())
                                 ? count_glyphs_slice(f, targetLatin, target,
                                                      targetMtime,
                                                      countDeadline, n)
                                 : -1;
                if (f) {
                    f.close();
                }
                if (r == 1) {
                    glyph_cache_put(target, targetSize, targetMtime, n);
                    glyph_job_clear_persist();
                    continue;  // 预算还有余，接着数下一片
                }
                if (r == -1) {
                    if (glyph_job.active) {
                        break;  // 读错保留进度，本轮停，下轮续同一片
                    }
                    // 打开失败且无 job：本轮跳过这一片数别的，
                    // 不饿死调度；本片下轮再试
                    if (failedCount < 16) failedPaths[failedCount++] = target;
                    continue;
                }
                break;  // 未数完（r==0，预算用完）：本轮到此
            }
            glyph_job_persist();  // 未数完的进度落盘，重启续数
            if (glyph_job.active) {
                // 诊断：字数慢先看挂载频率（400kHz 原始上限
                // 50KB/s，6MB 分片要 2 分钟+；10MHz 应十几秒）
                grbl_sendf(CLIENT_SERIAL,
                           "[MSG:Glyph count %lu/%lu %s at %lu kHz]\r\n",
                           (unsigned long)glyph_job.offset,
                           (unsigned long)glyph_job.size,
                           glyph_job.path.c_str(),
                           (unsigned long)SD.mountedFreqKhz());
            }
            for (int i = 0; i < 16; i++) string_release(failedPaths[i]);
            bool anyPending = false;
            for (int i = 0; i < libCount; i++) {
                String missing;    // 局部串，拼完即释放（旧 static 双份常驻）
                String filesJson;
                filesJson.reserve(1024);
                uint64_t bytes  = 0;
                uint32_t glyphs = 0;
                bool     libPending = false;
                for (int idx = 0; idx < 9; idx++) {
                    const FontLibScan& scan   = libs[i].scan;
                    String             rel    = font_rel_canonical(idx);
                    bool               exists = scan.present[idx];
                    if (filesJson.length()) {
                        filesJson += ",";
                    }
                    filesJson += "{\"rel\":\""; filesJson += rel;
                    filesJson += "\",\"size\":"; append_u32(filesJson, exists ? scan.size[idx] : 0);
                    filesJson += ",\"exists\":"; filesJson += exists ? "true" : "false";
                    filesJson += "}";
                    if (!exists) {
                        if (missing.length()) {
                            missing += ",";
                        }
                        missing += "\"" + rel + "\"";
                        continue;
                    }
                    bytes += scan.size[idx];
                    String full = libs[i].path; full += "/";
                    font_rel_append(full, idx, scan.gz[idx]);
                    if (scan.gz[idx]) {
                        continue;  // gz 分片不数字数（解压计数不划算）
                    }
                    uint32_t cached = 0;
                    if (glyph_cache_get(full, scan.size[idx],
                                        scan.mtime[idx], cached)) {
                        glyphs += cached;
                    } else {
                        // 未数完：正在数的那片把已数部分计入显示
                        // 进度（不缓存），其余标 pending 等续数
                        if (glyph_job.active && glyph_job.path == full) {
                            glyphs += glyph_job.count;
                        }
                        libPending = true;
                        anyPending = true;
                    }
                }
                if (i) {
                    json += ",";
                }
                json += "{\"id\":\"sd:"; json_escape_into(json, libs[i].path);
                json += "\",\"lib\":\""; json_escape_into(json, libs[i].lib);
                json += "\",\"name\":\"SD·"; json_escape_into(json, libs[i].lib);
                json += "\",\"path\":\""; json_escape_into(json, libs[i].path);
                json += "\",\"complete\":";
                json += missing.length() ? "false" : "true";
                json += ",\"missing\":["; json += missing;
                json += "],\"sig\":"; append_u32(json, font_preview_sig(libs[i].scan));
                json += ",\"bytes\":"; append_u32(json, (uint32_t)bytes);
                json += ",\"glyphs\":"; append_u32(json, glyphs);
                json += ",\"glyphsPending\":"; json += libPending ? "true" : "false";
                json += ",\"files\":["; json += filesJson; json += "]}";
                if (libPending && libInOnly(libs[i].path)) {
                    onlyPending = true;
                }
            }
            glyphsPending = anyPending;
            sd_release_claim(SDState::BusyParsing);
            glyph_cache_save();  // 新数字数落盘，重启免重扫
        }
        json += "],\"glyphsPending\":"; json += glyphsPending ? "true" : "false";
        json += ",\"incomplete\":";
        json += (claimed && font_discover_incomplete) ? "true" : "false";
        json += ",\"flash\":{\"exists\":";
        json += flashSize > 0 ? "true" : "false";
        json += ",\"size\":"; append_u32(json, flashSize);
        json += ",\"name\":\""; json_escape_into(json, flashName); json += "\"}}";
        SnapBuild build;
        build.busy          = busy;
        build.mounted       = mounted;
        build.glyphsPending = glyphsPending;
        build.onlyPending   = onlyQueue ? onlyPending : glyphsPending;
        // busy/发现不完整不缓存；glyphsPending 的半截字数进
        // 快照（带标记），handler 不回它、重扫续数，后台也
        // 继续数到完——快照里最终是完整字数，打开网页直接选。
        build.cacheable = !busy && (!claimed || !font_discover_incomplete);
        build.epoch=cap.epoch; build.gen=cap.gen; build.card=cap.card; build.builtMs=cap.builtMs; build.captured=true;
        // 发现完整+字数全数完 = 上电全扫完成，之后预扫描不
        // 再周期扫字体库（单库上传/删除走待扫队列）。
        if (claimed && build.cacheable && !font_discover_truncated && !glyphsPending &&
            sd_card_id() != 0) {
            font_boot_done = true;
            font_boot_card = sd_card_id();
        }
        if (force && claimed && build.cacheable) {
            if (!glyphsPending) {
                font_rescan_count = 0;  // 全量扫完，待扫队列作废
            } else {
                for (int i = 0; i < font_rescan_count; i++) {
                    font_rescan_queue[i].scanned = true;
                }
            }
        }
        return build;
    }

    // 执行单库待扫：只扫队列里那几个库的目录、更新发现
    // 缓冲，再用缓冲重拼两份字体快照（字数只数未缓存分片，
    // 即刚上传的那个库；其余库字数吃持久缓存）。发现缓冲
    // 还没建立（上电全扫未完）时不做单库更新，builder 会
    // 全量发现，本来就在上电扫描里。忙（书写/上传）不执行、
    // 队列保留；未挂载清队列（插卡后上电全扫会覆盖）。
    static bool font_apply_pending_rescan(bool waitClaim, uint32_t countBudgetMs) {
        if (font_rescan_count == 0) {
            return true;
        }
        if (font_libs_cache_current()) {
            bool    claimed = false;
            SDState state   = claim_sd_for_build(waitClaim, claimed);
            if (state == SDState::NotPresent) {
                font_rescan_count = 0;
                return true;
            }
            if (!claimed) {
                return false;  // 忙，队列保留下轮再扫
            }
            font_discover_incomplete = false;
            FontLibInfo* libsBackup = new (std::nothrow) FontLibInfo[FONT_LIB_MAX];
            struct LibsBackupGuard { FontLibInfo* p; ~LibsBackupGuard() { delete[] p; } } libsGuard{libsBackup};
            int libsBackupCount = libsBackup ? font_libs_cache_count : 0;
            for (int i = 0; i < libsBackupCount; i++) libsBackup[i] = font_libs_buf[i];
            const uint32_t deadline  = millis() + 2500;
            for (int q = 0; q < font_rescan_count; q++) {
                if (font_rescan_queue[q].scanned) {
                    continue;  // 只剩字数续数，目录不重扫
                }
                const String& lib  = font_rescan_queue[q].lib;
                const String& path = font_rescan_queue[q].path;
                // 与发现流程 pickBest 同口径：规范位置不完整时
                // 看嵌套一层（解压多套一层），取更完整的。
                FontLibScan scan     = scan_font_lib(path, deadline);
                String      bestPath = path;
                if (!scan.complete()) {
                    String      nestedPath = path + "/" + lib;
                    FontLibScan nested     = scan_font_lib(nestedPath, deadline);
                    if (nested.presentCount > scan.presentCount) {
                        scan     = nested;
                        bestPath = nestedPath;
                    }
                }
                // 是否算库与发现口径一致：fontdata/fonts 下的
                // 目录存在即算，根目录库须有 latin 或 >=4 分片；
                // 目录已删（删库）则从缓冲移除。
                bool canonical = lib == "fontdata" ||
                                 path.startsWith("/fonts/");
                bool isLib = scan.dirExists &&
                             (canonical || scan.present[0] ||
                              scan.presentCount >= 4);
                int found = -1;
                for (int i = 0; i < font_libs_cache_count; i++) {
                    // 以 path 为键（同名库在不同位置是两个库）；
                    // 缓冲里存的可能是嵌套实际路径 path/lib，
                    // 与排队时的规范 path 差一层，也算同一库
                    const String& bp = font_libs_buf[i].path;
                    if (bp.equalsIgnoreCase(path) ||
                        bp.equalsIgnoreCase(path + "/" + lib)) {
                        found = i;
                        break;
                    }
                }
                if (!isLib) {
                    if (found >= 0) {
                        for (int i = found; i + 1 < font_libs_cache_count; i++) {
                            font_libs_buf[i] = font_libs_buf[i + 1];
                        }
                        font_libs_cache_count--;
                    }
                } else if (found >= 0) {
                    font_libs_buf[found].path = bestPath;
                    font_libs_buf[found].scan = scan;
                } else if (font_libs_cache_count < FONT_LIB_MAX) {
                    FontLibInfo& e = font_libs_buf[font_libs_cache_count++];
                    e.lib          = lib;
                    e.path         = bestPath;
                    e.scan         = scan;
                } else {
                    // 缓冲满装不下新库：退回全量发现（极少）
                    font_libs_cache_valid = false;
                    font_boot_done        = false;
                }
                font_rescan_queue[q].scanned = true;
            }
            bool incomplete = font_discover_incomplete;
            sd_release_claim(SDState::BusyParsing);
            if (incomplete) {
                if (libsBackup) {
                    font_libs_cache_count = libsBackupCount;
                    for (int i = 0; i < libsBackupCount; i++) font_libs_buf[i] = libsBackup[i];
                } else {
                    font_libs_cache_valid = false;
                }
                // 单库扫描被 deadline 截断，结果可能漏片：
                // 不更新快照假装完整，队列保留下轮重扫该库。
                for (int q = 0; q < font_rescan_count; q++) {
                    font_rescan_queue[q].scanned = false;
                }
                return false;
            }
            for (int q = 0; q < font_rescan_count; q++)
                font_preview_invalidate_lib(font_rescan_queue[q].lib, font_rescan_queue[q].path);
            font_libs_cache_ms   = millis();
            font_libs_cache_gen  = sd_card_generation();
            font_libs_cache_card = sd_card_id();
        }
        // 用更新后的缓冲重拼快照；字数未数完时队列保留，
        // 下轮只续数（目录已扫过、缓冲已更新，不重扫目录
        // ——builder 发现走常驻缓冲，只数未缓存分片）。
        String&   json = build_scratch;
        SnapBuild build = build_fontdata_json(json, false, waitClaim);
        if (build.busy) {
            return false;
        }
        snap_store(snap_fontdata, json, build);
        build = build_fonts_json(json, false, waitClaim, countBudgetMs,
                                 font_rescan_queue, font_rescan_count);
        if (build.busy) {
            return false;
        }
        snap_store(snap_fonts, json, build);
        if (build.cacheable) {
            for (int i = 0; i < font_rescan_count; i++) {
                font_rescan_queue[i].scanned = true;
            }
        }
        if (!build.mounted) {
            font_rescan_count = 0;
            return true;
        }
        if (build.onlyPending || !build.cacheable) {
            return false;  // 待扫库字数续数/发现未完整，下轮继续
        }
        font_rescan_count = 0;
        return true;
    }

    // POST /fonts/glyphs?path=/fontdata  body=要查的汉字串（UTF-8）
    // 只抽需要的字形回传：旧路径整片 medians/6.json 有 1.14MB，
    // SD 慢速读+WiFi 传+浏览器解析整片，只为用其中几个字。
    // 固件流式扫分片找 "字":[[...]] 并截取数组，响应只有几 KB。
    // 分片只有 .gz 时无法流式扫，回 fallback=true，网页改走
    // 整片 gzip 传输（浏览器自动解压，仍比 plain 快几倍）。
    void Web_Server::handle_fonts_glyphs() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String path = _webserver->arg("path");
        String body = _webserver->hasArg("plain") ? _webserver->arg("plain") : "";
        if (path.length() < 2 || path.length() > 128 || path[0] != '/' ||
            path.endsWith("/") || has_bad_path_chars(path) || has_dot_segment(path) ||
            body.length() == 0 || body.length() > 4096) {
            _webserver->send(400, "application/json", "{\"status\":\"bad path or body\"}");
            return;
        }
        bool claimed = false;
        stroke_waiting++;  // 笔画优先：后台扫描立刻让出 SD
        claim_sd_wait(SDState::BusyReading, claimed, 5000);
        stroke_waiting--;
        if (!claimed) {
            _webserver->send(503, "application/json", "{\"status\":\"SD busy or not present\"}");
            return;
        }
        String glyphsJson;  // 局部串，响应拼完即释放，不与 http_scratch 双份常驻
        bool   fallback  = false;
        bool   readError = false;
        extract_glyphs(path, body, glyphsJson, fallback, readError);
        // 读错回 fallback 让网页走整片，不把读错的 null 当缺字
        fallback = fallback || readError;
        String& json = http_scratch;
        json = "{\"fallback\":";
        json += fallback ? "true" : "false";
        json += ",\"glyphs\":"; json += glyphsJson; json += "}";
        sd_release_claim(SDState::BusyReading);
        _webserver->sendHeader("Cache-Control", "no-store");
        web_send_reliable(_webserver, 200, "application/json", json);
        string_release(json);  // 抽字响应可达数十 KB，容量不常驻
    }

    // 上传结果由 handle_fonts_upload 在 multipart 解析完后回 JSON；
    // 文件内容在 handle_fonts_upload_file 里随到随写，不整文件进 RAM。
    // 写字机修复（H4/M11/L4）：
    // - 第二个文件字段 START 时若已 owned，不重置 owned/句柄/
    //   target，只记 rejected+报错，END/ABORTED 时关句柄、删
    //   半成品、释放 claim（旧代码重置 owned 后 claim 泄漏，
    //   SD 永久 BusyUploading）。
    // - 先写 target+".tmp"，END 成功才备份改名替换旧分片，
    //   失败/空文件删 tmp、旧分片原样保留。
    // - 空间预检：START 查剩余空间，WRITE 中累计超剩余即报错。
    // - seen 本次标志：无文件字段不回陈旧结果。
    void Web_Server::handle_fonts_upload() {
        bool guest = is_authenticated() == AuthenticationLevel::LEVEL_GUEST;
        _webserver->sendHeader("Cache-Control", "no-cache");
        if (guest) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
        } else if (!font_upload_seen) {
            _webserver->send(400, "application/json", "{\"status\":\"no file uploaded\"}");
        } else if (font_upload_error.length()) {
            // 未插 SD 卡单独回 503，网页据此明确提示并禁用上传入口
            _webserver->send(font_upload_no_sd ? 503 : 400, "application/json",
                             "{\"status\":\"" + json_escape(font_upload_error) + "\"}");
        } else {
            _webserver->send(200, "application/json",
                             "{\"status\":\"Ok\",\"size\":" + String(font_upload_bytes) + "}");
        }
        // 消费本次结果，清零防下一次无文件请求回陈旧结果
        font_upload_seen     = false;
        font_upload_rejected = false;
        font_upload_no_sd    = false;
        font_upload_error    = "";
        font_upload_bytes    = 0;
    }

    void Web_Server::handle_fonts_upload_file() {
        static File     upFile;
        static bool     owned = false;  // 本次已 claim SD 且句柄开着
        static String         target;
        static String         tmpPath;
        static uint64_t       freeAtStart = 0;
        static UploadBufWriter writer;
        HTTPUpload&     upload      = _webserver->upload();
        uint32_t        prevMs      = font_upload_last_ms;
        font_upload_last_ms         = millis();
        if (upload.status == UPLOAD_FILE_START) {
            // 上次请求中断、主 handler 没机会消费 seen 时自愈：
            // 距上次上传活动超 2 秒且没占着 SD，按新请求处理。
            if (font_upload_seen && !owned && (uint32_t)(millis() - prevMs) > 2000) {
                font_upload_seen     = false;
                font_upload_rejected = false;
                font_upload_no_sd    = false;
                font_upload_error    = "";
                font_upload_bytes    = 0;
            }
            if (owned || font_upload_seen) {
                // 第二个文件字段：不碰 owned/句柄/target，整次报错，
                // 收尾在 END/ABORTED 统一释放（见下）。
                font_upload_rejected = true;
                font_upload_error    = "multiple files not allowed";
                return;
            }
            font_upload_seen  = true;
            font_upload_no_sd = false;
            font_upload_error = "";
            font_upload_bytes = 0;
            if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
                font_upload_error = "Authentication failed!";
                return;
            }
            String lib = _webserver->arg("lib");
            String rel = _webserver->arg("rel");
            rel.replace("\\", "/");
            if (!valid_font_lib_name(lib)) {
                font_upload_error = "bad library name";
                return;
            }
            if (!valid_font_rel(rel)) {
                font_upload_error = "only latin.json or medians/2-9.json allowed";
                return;
            }
            // 字体库只能传 SD 卡（不进 Flash）：未插卡明确报错，
            // 与 SD 忙区分开，网页据此提示「未插 SD 卡」。
            // 挂载/解析中则等它完成，不误报 busy。
            bool    claimed = false;
            // 等预扫描让卡最长 15s（它见 sd_upload_claim_waiting
            // 会中止切片放 claim），旧 4s 撞上数大分片就报 busy
            SDState sdState = claim_sd_wait(SDState::BusyUploading, claimed,
                                            15000);
            if (sdState == SDState::NotPresent) {
                font_upload_no_sd = true;
                font_upload_error = "未插 SD 卡：字体库只能上传到 SD 卡";
                return;
            }
            if (!claimed) {
                font_upload_error = "SD busy";
                return;
            }
            owned   = true;
            writer.reset();
            target  = font_lib_path(lib) + "/" + rel;
            tmpPath = target + ".tmp";
            // 逐级建目录（claim 之后才碰 SD）
            String partial;
            for (int i = 1; i < (int)target.length(); i++) {
                if (target[i] == '/') {
                    partial = target.substring(0, i);
                    if (partial.length() && !SD.exists(partial) && !SD.mkdir(partial)) {
                        font_upload_error = "mkdir failed: " + partial;
                        sd_release_claim(SDState::BusyUploading);
                        owned = false;
                        return;
                    }
                }
            }
            freeAtStart = sd_free_bytes();
            if (freeAtStart < 4096) {
                font_upload_error = "not enough SD space";
                sd_release_claim(SDState::BusyUploading);
                owned = false;
                return;
            }
            SD.remove(tmpPath);  // 上次中断的半成品；不存在忽略
            upFile = SD.open(tmpPath, FILE_WRITE);
            if (!upFile) {
                font_upload_error = "cannot create " + tmpPath;
                sd_release_claim(SDState::BusyUploading);
                owned = false;
            }
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (!owned || !upFile || font_upload_rejected || font_upload_error.length()) {
                return;
            }
            if (font_upload_bytes + upload.currentSize > FONT_FILE_MAX) {
                font_upload_error = "file too large, max 8MB";
                return;
            }
            if (font_upload_bytes + upload.currentSize > freeAtStart) {
                font_upload_error = "not enough SD space";
                return;
            }
            if (font_upload_bytes == 0) {
                // 分片必须是 JSON 对象：传错文件（图片/压缩包）
                // 在第一块就拦下，免得整片传完才发现库不可用。
                size_t i = 0;
                if (upload.currentSize >= 3 && upload.buf[0] == 0xEF &&
                    upload.buf[1] == 0xBB && upload.buf[2] == 0xBF) {
                    i = 3;  // UTF-8 BOM
                }
                while (i < upload.currentSize &&
                       (upload.buf[i] == ' ' || upload.buf[i] == '\n' ||
                        upload.buf[i] == '\r' || upload.buf[i] == '\t')) {
                    i++;
                }
                bool gzTarget = target.endsWith(".gz");
                bool headOk = gzTarget
                    ? (upload.currentSize >= 2 && upload.buf[0] == 0x1f && upload.buf[1] == 0x8b)
                    : (i < upload.currentSize && upload.buf[i] == '{');
                if (!headOk) {
                    font_upload_error = "not a font json file";
                    return;
                }
            }
            // 聚合 16KB 落盘（见 UploadBufWriter），字体分片
            // 1.4MB 的写调用从约 1000 次降到约 175 次。
            if (!writer.write(upFile, upload.buf, upload.currentSize)) {
                font_upload_error = "write failed (SD full?)";
                return;
            }
            font_upload_bytes += upload.currentSize;
            if ((font_upload_bytes & 0xFFFF) < upload.currentSize) {
                vTaskDelay(1);
            }
        } else if (upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED) {
            bool aborted = upload.status == UPLOAD_FILE_ABORTED;
            if (owned && upFile && !aborted && !font_upload_rejected &&
                !font_upload_error.length() && !writer.flush(upFile)) {
                font_upload_error = "write failed (SD full?)";
            }
            writer.reset();
            if (upFile) {
                upFile.close();
            }
            if (owned) {
                if (!aborted && !font_upload_rejected && !font_upload_error.length() &&
                    font_upload_bytes == 0) {
                    font_upload_error = "empty file";
                }
                if (aborted && !font_upload_error.length()) {
                    font_upload_error = "upload aborted";
                }
                if (font_upload_error.length()) {
                    SD.remove(tmpPath);  // 半成品不留，旧分片保留；不存在时 remove 直接回 false

                } else {
                    String err;
                    if (sd_commit_tmp(tmpPath, target, font_upload_bytes, err)) {
                        // plain/gz 只留一份：发送优先 gz、批量抽字扫
                        // plain，两份并存且内容不同会读到旧字形。
                        SD.remove(target.endsWith(".gz")
                            ? target.substring(0, target.length() - 3)
                            : target + ".gz");
                        glyph_cache_invalidate(target);
                        // 多文件上传静默期：预扫描别在文件间隔
                        // 抢卡扫未传完的库（下一片 SD busy 元凶）
                        font_upload_quiet_until = millis() + 5000;
                    } else {
                        font_upload_error = err;
                        SD.remove(tmpPath);
                    }
                }
                snap_sd_invalidate_all();  // 整树列表已变；字体只扫上传的那个库（已登记待扫）
                sd_release_claim(SDState::BusyUploading);
                owned = false;
            } else if (aborted && !font_upload_error.length()) {
                font_upload_error = "upload aborted";
            }
        }
    }

    void Web_Server::handle_fonts_delete() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String lib = _webserver->arg("lib");
        if (!valid_font_lib_name(lib)) {
            _webserver->send(400, "application/json", "{\"status\":\"bad library name\"}");
            return;
        }
        bool claimed = false;
        claim_sd_wait(SDState::BusyParsing, claimed);
        if (!claimed) {
            _webserver->send(503, "application/json", "{\"status\":\"SD busy or not present\"}");
            return;
        }
        String path = font_lib_path(lib);
        if (!SD.exists(path) && lib == "fontdata" && SD.exists("/fontdata")) {
            path = "/fontdata";  // 旧约定根目录库兼容删除
        } else if (!SD.exists(path) && lib != "fontdata") {
            // 根目录位置的库（discover 认的那种）才回落到 /<lib>，
            // 且必须真的是字体库：旧写法 lib=fonts 时 /fonts/fonts
            // 不存在就回落 /fonts，把全部字体库递归删光；lib=webui
            // /writing 同理能删任意根目录。
            String lower = lib;
            lower.toLowerCase();
            if (lower != "fonts" && lower != "fontdata" && SD.exists("/" + lib)) {
                FontLibScan scan = scan_font_lib("/" + lib);
                if (scan.dirExists && (scan.present[0] || scan.presentCount >= 4)) {
                    path = "/" + lib;
                }
            }
        }
        bool existed = SD.exists(path);
        bool ok      = existed && deleteRecursive(path);
        if (existed) {
            // 只登记被删的这一个库待扫（扫到目录没了就从
            // 缓冲移除），其余库不扫；部分删除失败也更新。
            glyph_cache_invalidate(path + "/");
            font_request_rescan(lib, path);
            snap_sd_invalidate_all();
            sd_space_invalidate();
        }
        sd_release_claim(SDState::BusyParsing);
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(ok ? 200 : 404, "application/json",
                         ok ? "{\"status\":\"Ok\"}" : "{\"status\":\"delete failed\"}");
    }

    //direct SD files list//////////////////////////////////////////////////
    // 写字机修复（H1/L4）：path/filename 穿越校验（禁 .. 段/
    // 反斜杠/控制字符），deletedir 根目录拒绝，成功 status
    // 统一 "Ok"，JSON 转义，列表上限；上传结果只认本次 seen。
    void Web_Server::handle_direct_SDFileList() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status     = UploadStatusType::NONE;
            sd_upload_seen     = false;
            sd_upload_rejected = false;
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }

        String sstatus = "Ok";
        if (sd_upload_seen && _upload_status == UploadStatusType::FAILED) {
            sstatus = "Upload failed";
        }
        sd_upload_seen     = false;
        sd_upload_rejected = false;
        _upload_status     = UploadStatusType::NONE;

        String path;
        if (!normalize_dir_path(_webserver->hasArg("path") ? _webserver->arg("path") : String("/"), path)) {
            _webserver->send(400, "application/json", "{\"status\":\"bad path\"}");
            return;
        }
        bool     list_files = true;
        uint64_t totalspace = 0;
        uint64_t usedspace  = 0;
        bool     claimed    = false;
        SDState  state      = claim_sd_wait(SDState::BusyParsing, claimed);
        if (!claimed) {
            String status = "{\"status\":\"";
            status += state == SDState::NotPresent ? "No SD Card\"}" : "Busy\"}";
            _webserver->sendHeader("Cache-Control", "no-cache");
            web_send_reliable(_webserver, 200, "application/json", status);
            return;
        }

        if (_webserver->hasArg("action") && _webserver->hasArg("filename")) {
            String action   = _webserver->arg("action");
            String filename = _webserver->arg("filename");
            if (action == "delete" || action == "deletedir" || action == "createdir") {
                String fullLower = path + filename;
                fullLower.toLowerCase();
                bool prot = fullLower == "/fonts" || fullLower.startsWith("/fonts/") ||
                            fullLower == "/fontdata" || fullLower.startsWith("/fontdata/");
                if (_webserver->method() != HTTP_POST) {
                    sstatus = "POST required";
                } else if (prot) {
                    sstatus = "font library files: use /fonts/delete";
                } else if (!valid_rel_name(filename)) {
                    sstatus = "bad file name";
                } else if (action == "delete") {
                    String full = path + filename;
                    File   f    = SD.open(full, FILE_READ);
                    bool   isDir = f && f.isDirectory();
                    if (f) {
                        f.close();
                    }
                    if (isDir) {
                        sstatus = "Cannot delete directory with delete";
                    } else if (!f) {
                        sstatus = filename + " does not exist!";
                    } else {
                        sstatus = SD.remove(full) ? "Ok" : "Cannot delete " + filename;
                        if (sstatus == "Ok") {
                            glyph_cache_invalidate(full);
                            sd_space_invalidate();
                        }
                    }
                } else if (action == "deletedir") {
                    String full = path + filename;
                    if (full == "/") {
                        sstatus = "Cannot delete root";  // 根目录递归删拒绝
                    } else if (!SD.exists(full)) {
                        sstatus = filename + " does not exist!";
                    } else {
                        sstatus = deleteRecursive(full) ? "Ok" : "Error deleting: " + filename;
                        if (sstatus == "Ok") {
                            glyph_cache_invalidate(full + "/");
                            sd_space_invalidate();
                        }
                    }
                } else {  // createdir
                    String full = path + filename;
                    if (SD.exists(full)) {
                        sstatus = filename + " already exists!";
                    } else {
                        sstatus = SD.mkdir(full) ? "Ok" : "Cannot create " + filename;
                        if (sstatus == "Ok") {
                            // 新目录可能是新字体库：只登记它待扫
                            glyph_cache_invalidate(full + "/");
                        }
                    }
                }
            }
        }
        if (_webserver->hasArg("dontlist") && _webserver->arg("dontlist") == "yes") {
            list_files = false;
        }

        String jsonfile;  // 局部串，发送后释放容量（旧 static 两份各预留 4KB 常驻）
        jsonfile.reserve(1024);
        jsonfile += "{\"files\":[";
        String dirPath = path.length() > 1 ? path.substring(0, path.length() - 1) : path;
        if (dirPath != "/" && !SD.exists(dirPath)) {
            String resp = "{\"status\":\"" + json_escape(dirPath) + " does not exist on SD Card\"}";
            sd_release_claim(SDState::BusyParsing);  // 先释放再发响应，发送阻塞期间不占 SD
            web_send_reliable(_webserver, 200, "application/json", resp);
            return;
        }
        bool truncated = false;
        if (list_files) {
            File dir = SD.open(dirPath);
            if (!dir || !dir.isDirectory()) {
                if (dir) {
                    dir.close();
                }
                String resp = "{\"status\":\"" + json_escape(dirPath) + " is not a directory\"}";
                sd_release_claim(SDState::BusyParsing);
                web_send_reliable(_webserver, 200, "application/json", resp);
                return;
            }
            dir.rewindDirectory();
            File entry   = dir.openNextFile();
            int  count   = 0;
            int  scanned = 0;
            while (entry) {
                if (++scanned > LIST_SCAN_MAX) {
                    truncated = true;
                    entry.close();
                    break;
                }
                if ((scanned & 63) == 0) {
                    COMMANDS::wait(0);
                }
                if (count >= 512) {
                    truncated = true;
                    entry.close();
                    break;
                }
                String tmpname = entry.name();
                int    pos     = tmpname.lastIndexOf("/");
                tmpname        = tmpname.substring(pos + 1);
                if (tmpname.length() > 0 && tmpname != "." && tmpname != "..") {
                    if (count > 0) {
                        jsonfile += ",";
                    }
                    count++;
                    jsonfile += "{\"name\":\"" + json_escape(tmpname) + "\",\"shortname\":\"" +
                                json_escape(tmpname) + "\",\"size\":\"";
                    jsonfile += entry.isDirectory() ? "-1" : ESPResponseStream::formatBytes(entry.size());
                    jsonfile += "\",\"datetime\":\"\"}";
                }
                entry.close();
                entry = dir.openNextFile();
            }
            dir.close();
        }
        totalspace = SD.totalBytes();
        usedspace  = SD.usedBytes();
        uint32_t occupedspace = 1;
        uint32_t usedspace2   = usedspace / (1024 * 1024);
        uint32_t totalspace2  = totalspace / (1024 * 1024);
        occupedspace          = totalspace2 ? (usedspace2 * 100) / totalspace2 : 1;  // 除零保护
        if (occupedspace <= 1) {
            occupedspace = 1;
        }
        jsonfile += "],\"path\":\"" + json_escape(dirPath) + "\",";
        jsonfile += "\"truncated\":";
        jsonfile += truncated ? "true," : "false,";
        jsonfile += "\"total\":\"";
        jsonfile += totalspace ? ESPResponseStream::formatBytes(totalspace) : "-1";
        jsonfile += "\",\"used\":\"" + ESPResponseStream::formatBytes(usedspace + 1) + "\",";
        jsonfile += "\"occupation\":\"";
        jsonfile += totalspace ? String(occupedspace) : "-1";
        jsonfile += "\",\"mode\":\"direct\",\"status\":\"" + json_escape(sstatus) + "\"}";
        sd_release_claim(SDState::BusyParsing);  // 先释放再发，见上；保持挂载免重挂
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", jsonfile);
    }

    //SD File upload with direct access to SD///////////////////////////////
    // 写字机修复（H4/M4/M11/L4）：
    // - 建目录移到 claim 之后（旧代码 claim 前就 mkdir，书写中
    //   也会并发碰卡）。
    // - 第二个文件字段不重置 uploadOwned/句柄，报错后在
    //   END/ABORTED 关句柄、删半成品、释放 claim。
    // - 先写 .tmp，成功备份改名替换；空间预检、空文件报错。
    // - path/filename 穿越校验，非法直接失败不落根目录兜底。
    void Web_Server::SDFile_direct_upload() {
        static String   filename;
        static String   tmpPath;
        static File     sdUploadFile;
        static bool           uploadOwned = false;  // 本次已 claim SD 且句柄开着
        static size_t         uploadBytes = 0;
        static uint64_t       freeAtStart = 0;
        static bool           directWrite = false;  // 卡近满、tmp 与旧文件无法并存时直写目标
        static UploadBufWriter writer;
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            sd_upload_seen = true;
            _upload_status = UploadStatusType::FAILED;
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", 401);
            return;
        }
        HTTPUpload& upload = _webserver->upload();
        uint32_t    prevMs = sd_upload_last_ms;
        sd_upload_last_ms  = millis();
        if (upload.status == UPLOAD_FILE_START) {
            if (sd_upload_seen && !uploadOwned && (uint32_t)(millis() - prevMs) > 2000) {
                // 上次中断未消费的 seen 自愈，见字体上传同款逻辑
                sd_upload_seen     = false;
                sd_upload_rejected = false;
            }
            if (uploadOwned || sd_upload_seen) {
                sd_upload_rejected = true;
                _upload_status     = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload cancelled: multiple files]\r\n");
                return;
            }
            sd_upload_seen = true;
            uploadBytes    = 0;
            String dir;
            if (!normalize_dir_path(_webserver->hasArg("path") ? _webserver->arg("path") : String("/"), dir)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload cancelled: bad path]\r\n");
                pushError(ESP_ERROR_UPLOAD_CANCELLED, "Upload cancelled: bad path");
                return;
            }
            String base  = upload.filename;
            int    slash = base.lastIndexOf('/');
            if (slash >= 0) {
                base = base.substring(slash + 1);
            }
            if (!valid_rel_name(base) || base.indexOf('/') >= 0) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload cancelled: bad file name]\r\n");
                pushError(ESP_ERROR_UPLOAD_CANCELLED, "Upload cancelled: bad file name");
                return;
            }
            filename = dir + base;
            tmpPath  = filename + ".tmp";
            // 字体目录保护（与 delete/deletedir 同口径）：直传
            // 不能绕过 /fonts/upload 的分片校验直接覆盖字体
            // 库文件。段尾点/空格别名已由 normalize_dir_path/
            // valid_rel_name 的段尾检查拒绝，这里比对即可。
            {
                String lower = filename;
                lower.toLowerCase();
                if (lower == "/fonts" || lower.startsWith("/fonts/") ||
                    lower == "/fontdata" || lower.startsWith("/fontdata/")) {
                    _upload_status = UploadStatusType::FAILED;
                    grbl_send(CLIENT_ALL, "[MSG:Upload cancelled: font library protected]\r\n");
                    pushError(ESP_ERROR_UPLOAD_CANCELLED,
                              "Upload cancelled: font library files use /fonts/upload");
                    return;
                }
            }
            // 先原子占用，之后才建目录/查空间/开文件。挂载/
            // 解析中等待完成再占用（同字体上传），不直接报
            // cancelled 让离线上传撞上开机挂载就失败。
            bool claimed = false;
            claim_sd_wait(SDState::BusyUploading, claimed);
            if (!claimed) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload cancelled]\r\n");
                pushError(ESP_ERROR_UPLOAD_CANCELLED, "Upload cancelled");
                return;
            }
            uploadOwned = true;
            writer.reset();
            String partial;
            for (int i = 1; i < (int)dir.length(); i++) {
                if (dir[i] == '/') {
                    partial = dir.substring(0, i);
                    if (partial.length() > 0 && !SD.exists(partial) && !SD.mkdir(partial)) {
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload failed: mkdir]\r\n");
                        sd_release_claim(SDState::BusyUploading);
                        uploadOwned = false;
                        return;
                    }
                }
            }
            freeAtStart = sd_free_bytes();
            directWrite = false;
            String sizeargname = upload.filename + "S";
            if (_webserver->hasArg(sizeargname)) {
                long     filesize = _webserver->arg(sizeargname).toInt();
                uint64_t oldSize  = 0;
                File     old      = SD.open(filename, FILE_READ);
                if (old && !old.isDirectory()) {
                    oldSize = old.size();
                }
                if (old) {
                    old.close();
                }
                if (filesize <= 0 || (uint64_t)filesize > freeAtStart + oldSize) {
                    _upload_status = UploadStatusType::FAILED;
                    grbl_send(CLIENT_ALL, "[MSG:Upload error: no space or empty]\r\n");
                    pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                    sd_release_claim(SDState::BusyUploading);
                    uploadOwned = false;
                    return;
                }
                // 已知大小装不下 tmp+旧文件并存、但删旧后装得下：
                // 直写目标（同 SPIFFS 上传策略），否则近满卡上
                // 替换 writing.gcode 永远失败。失败时删半成品。
                directWrite = (uint64_t)filesize > freeAtStart;
                if (directWrite) {
                    freeAtStart += oldSize;
                    tmpPath = filename;
                }
            } else if (freeAtStart < 4096) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload error: no space]\r\n");
                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                sd_release_claim(SDState::BusyUploading);
                uploadOwned = false;
                return;
            }
            SD.remove(tmpPath);  // tmp 模式删半成品；直写模式删旧文件腾空间
            sdUploadFile = SD.open(tmpPath, FILE_WRITE);
            if (!sdUploadFile) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
                if (directWrite) {
                    // 旧文件已删、目标不存在：字数/列表缓存
                    // 还记着旧文件，必须失效
                    glyph_cache_invalidate(filename);
                    snap_sd_invalidate_all();
                }
                sd_release_claim(SDState::BusyUploading);
                uploadOwned = false;
                return;
            }
            _upload_status = UploadStatusType::ONGOING;
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (!uploadOwned || sd_upload_rejected || _upload_status != UploadStatusType::ONGOING) {
                return;
            }
            if (uploadBytes + upload.currentSize > freeAtStart) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload failed: no space]\r\n");
                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                return;
            }
            // 聚合 16KB 落盘；旧代码每 1436 字节块还延时 1ms，
            // 离线 G-code 上传速度被延时封在约 1.4MB/s 以下，
            // SD 本身 4MHz 能跑更快。
            if (!sdUploadFile || !writer.write(sdUploadFile, upload.buf, upload.currentSize)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                return;
            }
            uploadBytes += upload.currentSize;
            if ((uploadBytes & 0xFFFF) < upload.currentSize) {
                vTaskDelay(1);
            }
        } else if (upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED) {
            bool aborted = upload.status == UPLOAD_FILE_ABORTED;
            if (uploadOwned && sdUploadFile && !aborted && !sd_upload_rejected &&
                _upload_status == UploadStatusType::ONGOING && !writer.flush(sdUploadFile)) {
                _upload_status = UploadStatusType::FAILED;
                grbl_send(CLIENT_ALL, "[MSG:Upload failed: write]\r\n");
            }
            writer.reset();
            if (sdUploadFile) {
                sdUploadFile.close();
            }
            if (!uploadOwned) {
                if (_upload_status == UploadStatusType::ONGOING) {
                    _upload_status = UploadStatusType::FAILED;
                }
                return;
            }
            if (!aborted && !sd_upload_rejected && _upload_status == UploadStatusType::ONGOING) {
                if (uploadBytes == 0) {
                    _upload_status = UploadStatusType::FAILED;
                    grbl_send(CLIENT_ALL, "[MSG:Upload failed: empty file]\r\n");
                } else {
                    String sizeargname = upload.filename + "S";
                    if (_webserver->hasArg(sizeargname) &&
                        _webserver->arg(sizeargname) != String(uploadBytes)) {
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload failed: size mismatch]\r\n");
                    }
                }
            }
            if (!aborted && !sd_upload_rejected && _upload_status == UploadStatusType::ONGOING) {
                String err;
                if (directWrite) {
                    glyph_cache_invalidate(filename);
                    _upload_status = UploadStatusType::SUCCESSFUL;
                } else if (sd_commit_tmp(tmpPath, filename, uploadBytes, err)) {
                    glyph_cache_invalidate(filename);
                    _upload_status = UploadStatusType::SUCCESSFUL;
                } else {
                    _upload_status = UploadStatusType::FAILED;
                    grbl_send(CLIENT_ALL, "[MSG:Upload failed: commit]\r\n");
                    SD.remove(tmpPath);
                    glyph_cache_invalidate(filename);  // 目标可能已改名/恢复，缓存作废
                }
            } else {
                // 失败/中断/多文件拒绝：删半成品 tmp，旧文件保留
                // （directWrite 时 tmpPath 就是目标、旧文件已
                // 被半成品覆盖，删掉后目标不存在，缓存失效）
                _upload_status = UploadStatusType::FAILED;
                SD.remove(tmpPath);
                if (directWrite) {
                    glyph_cache_invalidate(filename);
                }
            }
            snap_sd_invalidate_all();
            sd_release_claim(SDState::BusyUploading);
            uploadOwned = false;
            // 中断也不卸载：文件已关、状态已释放，保持挂载；
            // 若中断源于卡故障，下次 get_sd_state 探活会发现
            // 并真卸载重挂。
        }
        COMMANDS::wait(0);
    }
#    endif

    // 写字机：WiFi 配置页（第二页）。设置走现有 WebSettings/NVS：
    // Sta/SSID、Sta/Password、Radio/Mode(STA/AP)。开机 WiFiConfig::begin
    // 在 STA 连不上时自动回 AP（GRBL_ESP），兜底不另写。
    // GET  /wifi/status  当前模式/IP/已存 SSID（密码永不回显）
    // POST /wifi/config  form: mode=sta|ap, ssid, password(空=不改/开放)
    // POST /wifi/apply   重启使新设置生效（回完响应再重启）
    void Web_Server::handle_wifi_status() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        wifi_mode_t mode = WiFi.getMode();
        String      json = "{\"mode\":\"";
        json += mode == WIFI_MODE_APSTA ? "APSTA" : mode == WIFI_MODE_STA ? "STA" : mode == WIFI_MODE_AP ? "AP" : "OFF";
        json += "\",\"connected\":";
        json += WiFi.status() == WL_CONNECTED ? "true" : "false";
        json += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
        json += ",\"ssid\":\"" + json_escape(String(wifi_sta_ssid->get())) + "\"";
        json += ",\"connectedSsid\":\"" + json_escape(WiFi.SSID()) + "\"";
        json += ",\"apSsid\":\"" + json_escape(String(wifi_ap_ssid->get())) + "\"";
        json += ",\"apIp\":\"" + WiFi.softAPIP().toString() + "\"";
        json += ",\"hostname\":\"" + json_escape(String(wifi_hostname->get())) + "\"";
        json += ",\"radioMode\":\"";
#ifdef WIFI_OR_BLUETOOTH
        json += wifi_radio_mode->get() == ESP_WIFI_STA ? "STA" : "AP";
#else
        json += "AP";
#endif
        json += "\",\"hasPassword\":";
        json += strlen(wifi_sta_password->get()) > 0 ? "true" : "false";
        json += ",\"apHasPassword\":";
        json += strlen(wifi_ap_password->get()) > 0 ? "true" : "false";
        json += "}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        web_send_reliable(_webserver, 200, "application/json", json);
    }

    // WiFi 保存校验（M9）：全部字段校验通过才开始保存，旧代码
    // 先存 SSID 再验密码，密码非法时 SSID 已落盘、半套配置。
    // 密码约定：留空=不改，"-"=清空（开放网络），其余 8-63 位。
    // StringSetting 密码最小长度 8，setStringValue("") 被拒，
    // 清空只能直写 NVS 空串（键名即 WebSettings 里的
    // "Sta/Password"/"AP/Password"，均 ≤15 字符不走哈希名）；
    // RAM 里旧值重启后才刷新，保存响应本来就要求重启应用。
    static bool wifi_ssid_valid(const String& ssid) {
        if (ssid.length() == 0 || ssid.length() > 32) {
            return false;
        }
        for (size_t i = 0; i < ssid.length(); i++) {
            uint8_t c = (uint8_t)ssid[i];
            // 中文 SSID 是 UTF-8 多字节（每字 3 字节），旧校验
            // c>0x7e 全拒，中文路由器/热点名存不进去。只拒
            // 控制字符/DEL；32 是字节上限（802.11），中文名
            // 最多约 10 个字，与 isSSIDValid 口径一致。
            if (c < 0x20 || c == 0x7f) {
                return false;
            }
        }
        return true;
    }
    // 返回 0=不改 1=设置新密码 2=清空 -1=非法
    static int wifi_password_action(const String& pw) {
        if (pw.length() == 0) {
            return 0;
        }
        if (pw == "-") {
            return 2;
        }
        if (pw.length() < 8 || pw.length() > 64) {  // 64 位十六进制 PSK 也是合法 WPA 密码
            return -1;
        }
        for (size_t i = 0; i < pw.length(); i++) {
            uint8_t c = (uint8_t)pw[i];
            if (c < 0x20 || c == 0x7f) {
                return -1;
            }
        }
        return 1;
    }
    static bool wifi_password_save(StringSetting* setting, const char* nvsKey, const String& pw, int action) {
        if (action == 0) {
            return true;
        }
        if (action == 2) {
            return nvs_set_str(Setting::_handle, nvsKey, "") == ESP_OK &&
                   nvs_commit(Setting::_handle) == ESP_OK;
        }
        char buf[96];
        pw.toCharArray(buf, sizeof(buf));
        if (setting->setStringValue(buf) != Error::Ok) {
            return false;
        }
        // 强制直写 NVS 再由调用方 commit：清空密码是直写 NVS
        // 空串，Setting 的 _storedValue 还记着旧密码，之后设回
        // 同一密码时 setStringValue 误判"已存储"跳过写入，
        // 重启读到空串变开放网络。直写保证这次一定落盘。
        return nvs_set_str(Setting::_handle, nvsKey, pw.c_str()) == ESP_OK;
    }
    static bool wifi_radio_save(const char* mode) {
#ifdef WIFI_OR_BLUETOOTH
        char buf[8];
        String(mode).toCharArray(buf, sizeof(buf));
        return wifi_radio_mode->setStringValue(buf) == Error::Ok;
#else
        (void)mode;
        return true;
#endif
    }
    // Setting::check 在非 Idle/Alarm 时拒绝一切写入，提前查，
    // 免得存一半才失败。
    static bool wifi_settings_writable() {
        return sys.state == State::Idle || sys.state == State::Alarm;
    }
    // 根因修复：StringSetting/EnumSetting::setStringValue 只
    // nvs_set_* 暂存、从不 nvs_commit（Settings.cpp 全文件无
    // commit），ESP-IDF 明确未 commit 的写入重启后不保证落
    // Flash。旧代码保存后直接 /wifi/apply 重启，热点名
    // AP/SSID 就此丢失、开机 load() 读不到键回落默认
    // GRBL_ESP（密码偶尔被 config.yaml 的 pen_z_set 等
    // 无关 commit 顺带刷盘，才显得能存）。WiFi 保存后必须
    // 显式 commit，并回读 NVS 校验，不再假报 Ok。
    static bool wifi_nvs_commit() {
        return nvs_commit(Setting::_handle) == ESP_OK;
    }
    // 回读 NVS 里的字符串键；键不存在（值等于默认值时
    // setStringValue 是 erase 键）返回空串且 found=false。
    static String wifi_nvs_read_str(const char* key, bool& found) {
        char   buf[80];  // 64 位密码 + 结尾 \0，旧 64 字节缓冲读不回、误报校验失败
        size_t len = sizeof(buf);
        found      = nvs_get_str(Setting::_handle, key, buf, &len) == ESP_OK;
        return found ? String(buf) : String("");
    }

    void Web_Server::handle_wifi_config() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String mode = _webserver->arg("mode");
        mode.toLowerCase();
        if (mode != "sta" && mode != "ap") {
            _webserver->send(400, "application/json", "{\"status\":\"mode must be sta or ap\"}");
            return;
        }
        // ---- 先全部校验，不落盘 ----
        String ssid = _webserver->arg("ssid");
        ssid.trim();
        String pw     = _webserver->hasArg("password") ? _webserver->arg("password") : String("");
        int    pwAct  = wifi_password_action(pw);
        if (mode == "sta") {
            if (!wifi_ssid_valid(ssid)) {
                _webserver->send(400, "application/json", "{\"status\":\"SSID 1-32 printable chars\"}");
                return;
            }
            if (pwAct < 0) {
                _webserver->send(400, "application/json",
                                 "{\"status\":\"password 8-63 chars, empty=keep, -=clear\"}");
                return;
            }
        }
        if (!wifi_settings_writable()) {
            _webserver->send(409, "application/json", "{\"status\":\"machine busy, settings locked\"}");
            return;
        }
        // ---- 校验全过才保存；第一次写入前整套快照，
        // 中途任一步失败整套回滚（WifiConfig.cpp）----
        if (!wifi_settings_snapshot()) {
            _webserver->send(500, "application/json",
                             "{\"status\":\"WiFi 设置快照失败，未保存\"}");
            return;
        }
        if (mode == "sta") {
            char buf[96];
            ssid.toCharArray(buf, sizeof(buf));
            if (wifi_sta_ssid->setStringValue(buf) != Error::Ok) {
                wifi_settings_rollback();
                _webserver->send(500, "application/json", "{\"status\":\"SSID 保存失败\"}");
                return;
            }
            if (!wifi_password_save(wifi_sta_password, "Sta/Password", pw, pwAct)) {
                wifi_settings_rollback();
                _webserver->send(500, "application/json", "{\"status\":\"password save failed\"}");
                return;
            }
        }
        if (!wifi_radio_save(mode == "sta" ? "STA" : "AP") || !wifi_nvs_commit()) {
            wifi_settings_rollback();
            _webserver->send(500, "application/json", "{\"status\":\"WiFi 设置保存失败\"}");
            return;
        }
        // 回读校验（同热点设置）：NVS 里存的必须就是刚设的值，
        // 设成默认值时键被 erase、回读无键按默认值算通过。
        if (mode == "sta") {
            bool   found  = false;
            String stored = wifi_nvs_read_str("Sta/SSID", found);
            if ((!found && ssid != wifi_sta_ssid->getDefaultString()) ||
                (found && stored != ssid)) {
                wifi_settings_rollback();
                _webserver->send(500, "application/json",
                                 "{\"status\":\"SSID 保存校验失败，请重试\"}");
                return;
            }
            if (pwAct == 1 || pwAct == 2) {
                String storedPw = wifi_nvs_read_str("Sta/Password", found);
                if (!found || storedPw != (pwAct == 2 ? String("") : pw)) {
                    wifi_settings_rollback();
                    _webserver->send(500, "application/json",
                                     "{\"status\":\"密码保存校验失败，请重试\"}");
                    return;
                }
            }
        }
        {
            int8_t storedMode = -1;
            bool   modeFound  = nvs_get_i8(Setting::_handle, "Radio/Mode", &storedMode) == ESP_OK;
            int8_t wantMode   = mode == "sta" ? ESP_WIFI_STA : ESP_WIFI_AP;
            // 设成默认模式时键被 erase，回读无键按默认算通过
            String defMode       = wifi_radio_mode->getDefaultString();
            bool   wantIsDefault = (mode == "sta" && defMode == "STA") ||
                                   (mode == "ap" && defMode == "AP");
            if ((modeFound && storedMode != wantMode) || (!modeFound && !wantIsDefault)) {
                wifi_settings_rollback();
                _webserver->send(500, "application/json",
                                 "{\"status\":\"模式保存校验失败，请重试\"}");
                return;
            }
        }
        wifi_settings_snapshot_clear();
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json",
                         "{\"status\":\"Ok\",\"mode\":\"" + mode + "\",\"restartRequired\":true}");
    }

    void Web_Server::handle_wifi_apply() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        if (sys.state == State::Cycle || sys.state == State::Hold ||
            sys.state == State::Jog || sys.state == State::Homing) {
            _webserver->send(409, "application/json",
                             "{\"status\":\"运动中不能重启\"}");
            return;
        }
        if (!wifi_nvs_commit()) {
            // 刷盘失败还重启等于把刚保存的设置丢掉且假报成功
            _webserver->send(500, "application/json",
                             "{\"status\":\"设置写入 Flash 失败，未重启\"}");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"restarting\"}");
        _webserver->client().flush();
        delay(300);  // 让响应发完再重启；STA 连不上开机自动回 AP
        ESP.restart();
    }

    // 写字机：热点设置（机器自己发 AP 时的名称/密码）。
    // 管理员密码固定，不可修改；密码永不回显。
    // POST /wifi/ap    form: apSsid, apPassword(空=不改), adminPassword
    // 保存后重启生效（/wifi/apply）。
    static bool admin_password_check(const String& input) {
        // 定长比较，避免逐字短路泄露匹配长度
        const String stored = "00000000";
        if (input.length() != stored.length()) {
            return false;
        }
        uint8_t diff = 0;
        for (size_t i = 0; i < stored.length(); i++) {
            diff |= (uint8_t)(input[i] ^ stored[i]);
        }
        return diff == 0;
    }

    void Web_Server::handle_wifi_ap_config() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        // 管理员密码尝试限速：固定 8 位数字、无限次尝试可在线
        // 枚举。连续错 5 次锁定 60 秒（成功清零）。
        static uint8_t  adminFailCount = 0;
        static uint32_t adminLockUntil = 0;
        if (adminLockUntil && (int32_t)(millis() - adminLockUntil) < 0) {
            _webserver->send(429, "application/json",
                             "{\"status\":\"尝试次数过多，请稍后再试\"}");
            return;
        }
        if (!admin_password_check(_webserver->arg("adminPassword"))) {
            if (++adminFailCount >= 5) {
                adminFailCount = 0;
                adminLockUntil = millis() + 60000;
            }
            _webserver->send(403, "application/json", "{\"status\":\"管理员密码错误\"}");
            return;
        }
        adminFailCount = 0;
        adminLockUntil = 0;
        // ---- 先全部校验，不落盘 ----
        String ssid = _webserver->arg("apSsid");
        ssid.trim();
        if (!wifi_ssid_valid(ssid)) {
            _webserver->send(400, "application/json", "{\"status\":\"热点名称 1-32 位可打印字符\"}");
            return;
        }
        String pw    = _webserver->arg("apPassword");
        int    pwAct = wifi_password_action(pw);
        if (pwAct < 0) {
            _webserver->send(400, "application/json",
                             "{\"status\":\"热点密码须 8-63 位（留空不改，- 清空）\"}");
            return;
        }
        if (!wifi_settings_writable()) {
            _webserver->send(409, "application/json", "{\"status\":\"machine busy, settings locked\"}");
            return;
        }
        // ---- 保存热点名/密码，并同时切 AP 模式（旧代码只存
        // 名称密码不切模式，重启后仍是 STA，热点不生效）。
        // 第一次写入前整套快照，中途失败整套回滚 ----
        if (!wifi_settings_snapshot()) {
            _webserver->send(500, "application/json",
                             "{\"status\":\"热点设置快照失败，未保存\"}");
            return;
        }
        char buf[96];
        ssid.toCharArray(buf, sizeof(buf));
        if (wifi_ap_ssid->setStringValue(buf) != Error::Ok) {
            wifi_settings_rollback();
            _webserver->send(500, "application/json", "{\"status\":\"热点名称保存失败\"}");
            return;
        }
        if (!wifi_password_save(wifi_ap_password, "AP/Password", pw, pwAct)) {
            wifi_settings_rollback();
            _webserver->send(500, "application/json", "{\"status\":\"热点密码保存失败\"}");
            return;
        }
        if (!wifi_radio_save("AP") || !wifi_nvs_commit()) {
            wifi_settings_rollback();
            _webserver->send(500, "application/json", "{\"status\":\"热点设置保存失败\"}");
            return;
        }
        // 回读校验：NVS 里存的必须就是刚设的名字。设成默认
        // GRBL_ESP 时键被 erase、回读无键，按默认值算通过；
        // 其余情况对不上就是没落盘，明确报错不假报 Ok。
        bool   found  = false;
        String stored = wifi_nvs_read_str("AP/SSID", found);
        if ((!found && ssid != wifi_ap_ssid->getDefaultString()) || (found && stored != ssid)) {
            wifi_settings_rollback();
            _webserver->send(500, "application/json", "{\"status\":\"热点名称保存校验失败，请重试\"}");
            return;
        }
        wifi_settings_snapshot_clear();
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json",
                         "{\"status\":\"Ok\",\"mode\":\"ap\",\"apSsid\":\"" +
                             json_escape(found ? stored : ssid) + "\",\"restartRequired\":true}");
    }


#    ifdef ENABLE_SD_CARD
    // 后台预扫描调度（handle() 每轮调用，老老鼠定版策略）：
    // 字体库只上电（或换卡）全扫一次——fontdata -> fonts
    // 两阶段发现全部库并把字数全数完进缓冲，完成后周期轮
    // 不再扫字体库；上传/删除一个库只扫那一个库（待扫队列，
    // 见 font_apply_pending_rescan，登记后尽快执行不 等周期）。
    // SD 整树/Flash 上电扫一次、之后每 10 分钟一轮。一次
    // tick 只跑一个阶段，阶段间回 handle() 正常
    // 循环服务 WS/HTTP，所以有 HTTP 客户端连着也不暂停——旧
    // 写法一连上网页就停扫，字数只剩网页轮询每轮 2.5s 慢慢
    // 数，永远显示统计中；现在阶段粒度即新请求最长等待
    // （fonts 无客户端 10s 预算、有客户端降到 2.5s，阶段间
    // handleClient 先服务排队请求）。仅 SD 正在书写/上传
    // （BusyPrinting/BusyUploading）时暂停，不抢卡。阶段撞上
    // 挂载/解析（busy）不推进、500ms 后重试本阶段——开机首
    // 扫常撞后台挂载，跳过整轮要等 10 分钟才有快照。fonts 字
    // 数未数完（glyphsPending）时本轮立即结束、只重跑 fonts
    // 阶段续数（不等 SD 整树/Flash 阶段、不等 10 分钟）直到数完
    // 为止，整树/Flash 快照在数完后的下一整轮补。
    // 注：待接入的 HTTP 连接在 handleClient 接受前不可见，阶
    // 段粒度（发现上限 4s/字数 2.5s）即新请求的最长等待，与
    // 现扫 handler 同量级；阶段一结束 handle() 先服务它。
    // 预扫描任务：固定 core 0、优先级 1（WiFi 栈在 core 0
    // 高优先级，扫描不抢它；运动/步进 ISR 在 core 1 不受影
    // 响）。tick 内部按阶段/退避节奏自调度，这里 50ms 醒一
    // 次看有没有活，没活立刻睡，不空转占 CPU。栈 8KB：
    // 实测水位最低余约 7.7KB（实际用量约 4.3KB），12KB
    // 白占 4KB 连续堆正是 abort 时 largest 的缺口。
    // GET /prescan/status：扫描进度，网页角落角标轮询 +
    // 互斥操作弹窗等待用。不拿 scan 锁，扫描中也秒回。
    void Web_Server::handle_prescan_status() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        static const char* labels[] = { "字体状态", "字体库", "SD 文件",
                                        "Flash 文件", "字体库更新" };
        uint32_t prog = prescan_progress;
        int stage = ((prog >> 8) & 0xFF) == 7 ? -1 : (int)((prog >> 8) & 0xFF);
        String json = "{\"scanning\":";
        json += (prog & (1u << 16)) ? "true" : "false";
        json += ",\"pct\":" + String(prog & 0xFF);
        json += ",\"stage\":" + String(stage);
        json += ",\"label\":\"";
        json += (stage >= 0 && stage < 5) ? labels[stage] : "";
        json += "\"}";
        _webserver->sendHeader("Cache-Control", "no-store");
        web_send_reliable(_webserver, 200, "application/json", json);
    }
    void Web_Server::prescan_task(void* arg) {
        (void)arg;
        for (;;) {
            prescan_tick();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    void Web_Server::prescan_task_start() {
        static bool started = false;
        if (started) {
            return;
        }
        if (!scan_locks_init()) {
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "Prescan locks failed");
            return;
        }
        heap_prealloc();  // 堆整时预分配常驻缓冲
        if (xTaskCreatePinnedToCore(prescan_task, "prescan", 8192,
                                    NULL, 1, &prescan_task_handle,
                                    0) == pdPASS) {
            started = true;
            grbl_send(CLIENT_ALL,
                      "[MSG:Prescan task on core 0]\r\n");
        } else {
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error,
                           "Prescan task create failed");
        }
    }
    void Web_Server::prescan_tick() {
        static uint32_t nextRoundMs       = 500;   // 开机 0.5s 首扫，先建缓存再等网页来读
        static uint32_t nextStageMs       = 0;     // busy 重试退避
        static uint32_t roundStartMs      = 0;
        static int      stage             = 0;     // 0..3，见下
        static int      roundEndStage     = 3;
        static bool     roundActive       = false;
        static bool     fontsOnly         = false;  // 字数续数轮
        static bool     roundFontsPending = false;
        static bool     roundFontsIncomplete = false;
        static bool     roundMounted      = true;
        static uint32_t nextFontRescanMs  = 0;  // 单库待扫重试退避
        // SD 热插拔（无 CD 引脚，靠周期探活/试挂载发现）：
        // 已挂载每 2 秒直读扇区探活，拔卡后探活失败走卸载+
        // 阶梯，阶梯失败即确认拔卡；未挂载每 5 秒试挂载，
        // 插卡后挂上。插入（或换卡）同上电：字体发现/字数/
        // 预览缓冲全部失效并立即全扫一轮；拔出：SD 字体库
        // 快照/发现/预览全部清掉，网页轮询拿到未挂载结果后
        // 删除 SD 库选项。书写/上传中不探（不抢卡），拔卡在
        // 书写中由书写本身报错，结束后探活再确认。同一张卡
        // 毛刺重挂（代次变、卡身份不变且中间没确认拔卡）不
        // 重扫字体，沿用常驻缓冲。
        static uint32_t nextHotplugMs = 3000;
        static bool     hotplugSeen   = false;  // 首次观察只记基线（上电首扫覆盖）
        static bool     hotplugMounted = false;
        static uint32_t hotplugCard   = 0;
        if (!_setupdone || !_webserver) {
            return;
        }
        // 运动优先：Cycle/Hold/Jog/Homing 期间整轮暂停扫描
        // （含热插拔探活），步进 ISR 在 core 1、扫描在 core 0
        // 本来不抢 CPU，但 SD SPI/总线活动也一并避开运动期。
        if (sys.state == State::Cycle || sys.state == State::Hold ||
            sys.state == State::Jog || sys.state == State::Homing) {
            prescan_pause_clear();  // 暂停清 scanning，见 helper
            return;
        }
        if (stroke_waiting > 0 || scan_handler_waiting > 0 ||
            sd_claim_waiting > 0) {
            return;  // 笔画/handler 在等 SD，预扫描不开新阶段插队
        }
        MuxLock  scanLock(scan_mux);
        if (glyph_invalidate_pending) {
            glyph_invalidate_pending = false;
            glyph_cache_ensure_loaded();
            for (auto& e : glyph_cache) e.valid = false;
            glyph_cache_dirty = true;
            if (glyph_job.active) { glyph_job.active = false; glyph_job_clear_persist(); }
        }
        uint32_t now = millis();
        if (!roundActive && (int32_t)(now - nextHotplugMs) >= 0) {
            SDState live = get_sd_state(false);
            if (live != SDState::BusyPrinting &&
                live != SDState::BusyUploading &&
                live != SDState::BusyParsing &&
                live != SDState::BusyReading) {
                SDState state   = get_sd_state(true);
                bool    mounted = state == SDState::Idle;
                uint32_t card   = mounted ? sd_card_id() : 0;
                nextHotplugMs   = millis() + (mounted ? 5000 : 5000);  // 探活降频：每 2s 探一次毛刺就触发重挂阶梯
                if (!hotplugSeen) {
                    hotplugSeen    = true;
                    hotplugMounted = mounted;
                    hotplugCard    = card;
                } else if (mounted && (!hotplugMounted ||
                                       (card && hotplugCard &&
                                        card != hotplugCard))) {
                    // 插入/换卡：增量对比，不全量重扫。旧库
                    // 清单/预览/字数缓存/SD 目录快照保留作基
                    // 线，只重新发现清单对比增删改，未变项
                    // 不重抽预览、不重数字数；变化项由签名/
                    // 字数缓存未命中自动只更新那一项。
                    font_insert_compare = true;
                    sd_insert_compare   = true;
                    font_boot_done      = false;
                    font_rescan_count   = 0;
                    snap_invalidate_fonts();
                    fontsOnly   = false;
                    nextRoundMs = millis();
                    grbl_sendf(CLIENT_SERIAL,
                               "[MSG:SD inserted, comparing fonts]\r\n");
                    hotplugMounted = true;
                    hotplugCard    = card;
                } else if (!mounted && hotplugMounted &&
                           state == SDState::NotPresent) {
                    // 拔卡：只清对外快照（列表移除 SD 库，
                    // 不删卡上文件）；旧清单/预览/目录快照
                    // 保留作插回对比基线，不对外回旧数据
                    font_boot_done    = false;
                    font_rescan_count = 0;
                    snap_invalidate_fonts();
                    {
                        MuxLock snapLock(snap_mux);
                        snap_epoch_sd++;
                        for (int i = 0; snap_sd_dirs &&
                                        i < snap_sd_dir_count; i++) {
                            snap_sd_dirs[i].snap.valid = false;
                        }
                    }
                    fontsOnly   = false;
                    nextRoundMs = millis();  // 立刻跑一轮发布未挂载快照
                    grbl_sendf(CLIENT_SERIAL,
                               "[MSG:SD removed, font libs cleared]\r\n");
                    hotplugMounted = false;
                    hotplugCard    = 0;
                } else if (mounted) {
                    hotplugCard = card;  // 同卡毛刺重挂只更新身份记录
                }
            } else {
                nextHotplugMs = now + 1000;  // 忙，稍后再探
            }
        }
        // 单库待扫优先于周期轮：上传/删库后尽快只扫那一个
        // 库更新缓冲，不等 10 分钟周期。字数未完 100ms 续数，
        // 忙/发现不完整退避重试，不空转占网页任务。
        if (!roundActive && font_rescan_count > 0 &&
            (int32_t)(now - (int32_t)font_upload_quiet_until) < 0) {
            nextFontRescanMs = font_upload_quiet_until;
            prescan_pause_clear();
            return;  // 字体上传进行中，传完静默期过后只扫新库
        }
        if (!roundActive && font_rescan_count > 0 &&
            (int32_t)(now - nextFontRescanMs) >= 0) {
            SDState state = get_sd_state(false);
            if (state == SDState::BusyPrinting ||
                state == SDState::BusyUploading) {
                nextFontRescanMs = now + 500;
                prescan_pause_clear();
                return;
            }
            // 计数几乎不分配（scan_buf 预分配），16KB 堆门槛
            // 会让网页开着时字数无限推迟；降到 8KB，网页在场
            // 靠计数中途 scan_yield 让行，不整轮停扫。
            if (heap_largest() < 8192) {
                nextFontRescanMs = now + 2000;
                prescan_pause_clear();
                return;
            }
            prescan_set(true, 4, 50);
            // 单库待扫给 6s 预算：旧 1.5s 数+歇 1s 占空比
            // 只有六成，大库字数拖几分钟。网页在场时上面已
            // 让行、计数中途 scan_yield 也会整片让出，长预算
            // 不堵网页。
            bool done = font_apply_pending_rescan(
                false, ws_connected_count > 0 ? 400 : 800);
            if (done) {
                prescan_set(false, -1, 100);
            }
            if (done) {
                grbl_sendf(CLIENT_SERIAL,
                           "[MSG:Font lib rescan done]\r\n");
            } else {
                nextFontRescanMs =
                    millis() + (snap_glyphs_pending() ? 1500 : 2000);
            }
            return;
        }
        if (!roundActive) {
            if ((int32_t)(now - nextRoundMs) < 0) {
                return;
            }
            SDState state = get_sd_state(false);
            if (state == SDState::BusyPrinting || state == SDState::BusyUploading) {
                prescan_pause_clear();
                return;
            }
            roundActive       = true;
            prescan_set(true, -1, 5);
            // 顺序：SD 整树→Flash→字体发现→字数。文件缓存
            // 先建好，数字数再久也不挡网页读列表。字体上电
            // 全扫已完成（同卡）时周期轮只扫 SD/Flash 两阶段。
            stage             = fontsOnly ? 3 : 0;
            // 字数数完但预览没抽完（旧写法之后周期轮只扫
            // SD/Flash，预览永远补不上、次要字体未加载）：
            // 预览不完整时继续跑字体阶段直到抽完
            roundEndStage     = fontsOnly ? 3
                                : (font_boot_current() &&
                                   font_preview_has_valid_current()) ? 1 : 3;
            roundStartMs      = now;
            roundFontsPending = false;
            roundFontsIncomplete = false;
            roundMounted      = true;
        }
        if ((int32_t)(now - nextStageMs) < 0) {
            return;  // busy 退避中：stage 不动，下轮 tick 续
        }
        // 不再因网页在场停扫描：同核网页优先级更高，
        // 请求间隙扫描推进，上电缓存必须能建完。
        SDState state = get_sd_state(false);
        if (state == SDState::BusyPrinting || state == SDState::BusyUploading) {
            prescan_pause_clear();
            return;
        }
        // 堆紧让行：largest <16KB 时阶段无限推迟。实测
        // largest 15KB 时网页连接仍 abort，旧 6/12KB 阈值
        // 太低。快照旧数据照常服务网页，堆恢复后自动续扫；
        // 无客户端时 largest 通常 30KB+，不影响上电预扫描。
        // 字体计数阶段（stage3/fontsOnly）堆门槛降到 8KB：
        // 计数不分配大块，16KB 门槛下网页开着 largest 常
        // 在 15KB 上下，字数被无限推迟、缓存永远建不完。
        // 整树/发现阶段仍 16KB，防碎片堆 abort。
        if (heap_largest() < ((stage == 3 || fontsOnly) ? 8192u : 16384u)) {
            prescan_pause_clear();
            nextStageMs = now + 2000;
            return;
        }
        String&   json = build_scratch;
        SnapBuild build;
        bool      notDir = false;
        grbl_sendf(CLIENT_SERIAL, "[MSG:Prescan stage %d heap %u min %u largest %u stack %u]\r\n", stage, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)uxTaskGetStackHighWaterMark(NULL));
        prescan_set(true, stage, stage == 0 ? 20 : stage == 1 ? 40
                        : stage == 2 ? 55 : 70);
        switch (stage) {
            case 0:
                // 只扫根目录一层，不递归整树（子目录进时再扫）
                build = build_sd_tree("/", json, false, notDir, true);
                break;
            case 1:
                build = build_flash_json(json);
                snap_store(snap_flash, json, build);
                break;
            case 2:
                build = build_fontdata_json(json, false, false);
                if (!build.busy) {
                    snap_store(snap_fontdata, json, build);
                }
                break;
            default:
                // 预扫描计数预算 6s（旧 1.5s）：无网页时尽快
                // 数完进持久缓存；网页连上计数中途让出续数，
                // 不堵请求。handler 轮询仍 2.5s/请求。
                build = build_fonts_json(
                    json, false, false,
                    ws_connected_count > 0 ? 400 : 800);
                if (!build.busy) {
                    snap_store(snap_fonts, json, build);
                    if (build.glyphsPending && glyph_job.active &&
                        glyph_job.size > 0) {
                        prescan_set(true, 3, 70 + (int)(25ULL * glyph_job.offset /
                                                 glyph_job.size));
                    } else if (!build.glyphsPending) {
                        prescan_set(true, 3, 95);
                    }
                    roundFontsPending = build.glyphsPending;
                    roundFontsIncomplete =
                        build.mounted && !build.cacheable;
                }
                break;
        }
        scratch_trim(json);  // 阶段末释放大 JSON 容量，保 largest
        if (build.busy) {
            nextStageMs = millis() + 500;  // 挂载/解析中，稍后重试本阶段
            return;
        }
        if (stage != 1) {  // Flash 阶段 mounted 恒 true，不算 SD 挂载状态
            roundMounted = roundMounted && build.mounted;
        }
        // 字数未数完/发现不完整优先续：跳过整树/Flash 阶段
        // 本轮结束，下一轮 fontsOnly 只跑 fonts（见轮末）
        stage = (fontsOnly || roundFontsPending ||
                 roundFontsIncomplete || stage >= roundEndStage)
                    ? 4
                    : stage + 1;
        if (stage < 4) {
            // 阶段间歇 200ms：回 handle() 正常循环服务
            // HTTP/WS 并让出 CPU，阶段不背靠背连跑
            nextStageMs = millis() + 200;  // 阶段间歇错峰（提速：800->200）
            return;
        }
        roundActive = false;
        // 每轮一行串口日志便于实测确认（续数轮只在数完那轮打，
        // 免得大库数十轮刷屏）。
        bool wasFontsOnly = fontsOnly;
        if (!fontsOnly || (!roundFontsPending && !roundFontsIncomplete)) {
            grbl_sendf(CLIENT_SERIAL,
                       "[MSG:Prescan done %lums mounted=%d glyphsPending=%d fontBoot=%d]\r\n",
                       (unsigned long)(millis() - roundStartMs),
                       roundMounted ? 1 : 0, roundFontsPending ? 1 : 0,
                       font_boot_current() ? 1 : 0);
        }
        fontsOnly = roundFontsPending || roundFontsIncomplete ||
                    (roundMounted && font_boot_current() &&
                     !font_preview_has_valid_current());
        if (!fontsOnly) {
            prescan_set(false, -1, 100);
        }
        // 字数未完 100ms 快速续数；发现不完整 2s 后重试；
        // 续数轮刚数完立刻补一轮 SD 整树/Flash（上电那轮
        // 被续数跳过了）；完整周期轮隔 10 分钟且只扫 SD
        // 整树/Flash；未挂载 60s 后重试认卡（只试挂载）。
        nextRoundMs = millis() + (roundFontsPending
                                      ? (ws_connected_count > 0 ? 2000 : 1000)
                                  : fontsOnly && !roundFontsPending ? 2000
                                  : roundFontsIncomplete ? 2000
                                  : wasFontsOnly && roundMounted ? 100
                                  : roundMounted       ? 600000  // SD/Flash 后台 10 分钟一轮换快照，网页只读缓存不现扫
                                                       : 60000);
    }
#    endif

    void Web_Server::handle() {
        static uint32_t timeout = millis();
        COMMANDS::wait(0);
#    ifdef ENABLE_CAPTIVE_PORTAL
        if (WiFi.getMode() == WIFI_AP) {
            dnsServer.processNextRequest();
        }
#    endif
        // WS 先于 HTTP：handleClient 一旦进入长处理（大文件
        // 发送/扫卡）就堵住本任务，先把 WS 握手/状态查询
        // 处理掉，机器状态不被下一个 HTTP 请求拖住
        if (_socket_server && _setupdone) {
            _socket_server->loop();
        }
        if (_webserver) {
            bool hadClient = _webserver->client().connected() &&
                             _webserver->client().available() > 0;
            // http_active 只在真处理请求时置位：旧写法 idle
            // 循环也置真，core0 让行几乎每块等满。last_http
            // 在请求开始就更新，长 handler 期间预扫描不开
            // 新阶段（prescan/status 轮询也算，让行已封顶）。
            http_active = hadClient;
            if (hadClient) {
                last_http_ms = millis();
            }
            _webserver->handleClient();
            http_active = false;
            // 空闲连接回收：Arduino WebServer 一次只服务一个
            // 客户端，浏览器预连接/手机探针连上后不发请求时，
            // 它要等满 HTTP_MAX_DATA_WAIT(5s) 才肯接下一个，
            // 几个空闲连接排队就能让网页几十秒打不开。请求
            // 真发来了 available()>0 且解析在 handleClient
            // 内部阻塞完成，所以这里看到"连着但没数据"持续
            // 超过 1 秒，只可能是预连接或响应后不关的连接，
            // 直接断开让出服务。上传流式传输期间 handle()
            // 不被调用，不会误杀。
            static uint32_t idleSince    = 0;
            static bool     idleTracking = false;
            static int      idleFd       = -1;
            WiFiClient      client       = _webserver->client();
            if (client.connected() && client.available() == 0) {
                if (!idleTracking || client.fd() != idleFd) {
                    idleTracking = true;
                    idleFd       = client.fd();
                    idleSince    = millis();
                } else if ((uint32_t)(millis() - idleSince) > 1000) {
                    client.stop();
                    idleTracking = false;
                }
            } else {
                idleTracking = false;
            }
        }
        // 预扫描已挪 core 0 独立任务，handle() 只服务 WS/HTTP
        if ((millis() - timeout) > 10000 && _socket_server) {
            char ping[24];
            snprintf(ping, sizeof(ping), "PING:%ld", _id_connection);
            _socket_server->broadcastTXT(ping);
            timeout = millis();
        }
    }

    void Web_Server::handle_Websocket_Event(uint8_t num, uint8_t type, uint8_t* payload, size_t length) {
        switch (type) {
            case WStype_DISCONNECTED:
                if (ws_connected_count > 0) ws_connected_count--;
                last_http_ms = millis();  // 断开后 5 秒内扫描仍让行
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                               "WS client %u disconnected", num);
                break;
            case WStype_CONNECTED: {
                ws_connected_count++;
                last_http_ms = millis();
                IPAddress ip = _socket_server->remoteIP(num);
                //USE_SERIAL.printf("[%u] Connected from %d.%d.%d.%d url: %s\n", num, ip[0], ip[1], ip[2], ip[3], payload);
                grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info,
                               "WS client %u connected from %s", num,
                               ip.toString().c_str());
                char idBuf[32];
                snprintf(idBuf, sizeof(idBuf), "CURRENT_ID:%u", num);
                _id_connection = num;
                _socket_server->sendTXT(_id_connection, idBuf);
                snprintf(idBuf, sizeof(idBuf), "ACTIVE_ID:%ld", _id_connection);
                _socket_server->broadcastTXT(idBuf);
            } break;
            case WStype_TEXT:
            case WStype_BIN:
#    ifdef ENABLE_AUTHENTICATION
                {
                    // WS 通道没有 Cookie 可查，旧代码完全不鉴权：
                    // guest 连上 WS 就能发 G-code/实时指令，绕过
                    // HTTP 的登录校验。至少要求来源 IP 有未过期
                    // 的已登录会话才转发。
                    IPAddress   ip     = _socket_server->remoteIP(num);
                    bool        authed = false;
                    for (AuthenticationIP* cur = _head; cur; cur = cur->_next) {
                        if (cur->ip == ip && (millis() - cur->last_time) <= 360000) {
                            authed = true;
                            break;
                        }
                    }
                    if (!authed) {
                        break;
                    }
                }
#    endif
                // 写字机：把浏览器发来的内容转发给 Grbl 内核。
                // 原代码这里是空的，网页每 2 秒发的 "?" 状态查询
                // 到不了内核，坐标/进度永远不更新。实时字符（? ! ~ 0x18）
                // 由串口读取侧逐字识别，普通指令需自带换行结尾。
                if (payload && length > 0 && length < 512 &&
                    !memchr(payload, '\0', length)) {
                    char buf[512];
                    memcpy(buf, payload, length);
                    buf[length] = '\0';
                    if (!Serial2Socket.push(buf)) {
                        // RX 缓冲满/单行超 256B：明确回错，别静默丢指令
                        _socket_server->sendTXT(num, "Error: command buffer full");
                    }
                } else if (payload && length >= 512) {
                    _socket_server->sendTXT(num, "Error: command too long");
                }
                break;
            default:
                break;
        }
    }

    // The separator that is passed in to this function is always '\n'
    // The string that is returned does not contain the separator
    // The calling code adds back the separator, unless the string is
    // a one-character realtime command.
    String Web_Server::get_Splited_Value(String data, char separator, int index) {
        int found      = 0;
        int strIndex[] = { 0, -1 };
        int maxIndex   = data.length() - 1;

        for (int i = 0; i <= maxIndex && found <= index; i++) {
            if (data.charAt(i) == separator || i == maxIndex) {
                found++;
                strIndex[0] = strIndex[1] + 1;
                strIndex[1] = (i == maxIndex) ? i + 1 : i;
            }
        }

        return found > index ? data.substring(strIndex[0], strIndex[1]) : "";
    }

    //helper to extract content type from file extension
    //Check what is the content tye according extension file
    String Web_Server::getContentType(String filename) {
        String file_name = filename;
        file_name.toLowerCase();
        if (file_name.endsWith(".htm")) {  // 大小写不敏感（旧代码用未转小写的 filename）
            return "text/html";
        } else if (file_name.endsWith(".html")) {
            return "text/html";
        } else if (file_name.endsWith(".css")) {
            return "text/css";
        } else if (file_name.endsWith(".js")) {
            return "application/javascript";
        } else if (file_name.endsWith(".png")) {
            return "image/png";
        } else if (file_name.endsWith(".gif")) {
            return "image/gif";
        } else if (file_name.endsWith(".jpeg")) {
            return "image/jpeg";
        } else if (file_name.endsWith(".jpg")) {
            return "image/jpeg";
        } else if (file_name.endsWith(".ico")) {
            return "image/x-icon";
        } else if (file_name.endsWith(".json")) {
            return "application/json";  // 写字机字体分片
        } else if (file_name.endsWith(".xml")) {
            return "text/xml";
        } else if (file_name.endsWith(".pdf")) {
            return "application/x-pdf";
        } else if (file_name.endsWith(".zip")) {
            return "application/x-zip";
        } else if (file_name.endsWith(".gz")) {
            return "application/x-gzip";
        } else if (file_name.endsWith(".txt")) {
            return "text/plain";
        }
        return "application/octet-stream";
    }

    //check authentification
    AuthenticationLevel Web_Server::is_authenticated() {
#    ifdef ENABLE_AUTHENTICATION
        if (_webserver->hasHeader("Cookie")) {
            String cookie = _webserver->header("Cookie");
            int    pos    = cookie.indexOf("ESPSESSIONID=");
            if (pos != -1) {
                int       pos2      = cookie.indexOf(";", pos);
                String    sessionID = cookie.substring(pos + strlen("ESPSESSIONID="), pos2);
                IPAddress ip        = _webserver->client().remoteIP();
                //check if cookie can be reset and clean table in same time
                return ResetAuthIP(ip, sessionID.c_str());
            }
        }
        return AuthenticationLevel::LEVEL_GUEST;
#    else
        return AuthenticationLevel::LEVEL_ADMIN;
#    endif
    }

#    ifdef ENABLE_AUTHENTICATION

    //add the information in the linked list if possible
    bool Web_Server::AddAuthIP(AuthenticationIP* item) {
        if (_nb_ip >= MAX_AUTH_IP) {  // 旧 > 实际放行 MAX+1 个
            return false;
        }
        item->_next = _head;
        _head       = item;
        _nb_ip++;
        return true;
    }

    //Session ID based on IP and time using 16 char
    char* Web_Server::create_session_ID() {
        static char sessionID[17];
        //reset SESSIONID
        for (int i = 0; i < 17; i++) {
            sessionID[i] = '\0';
        }
        // 会话 ID 用硬件随机数：旧写法 IP+millis 拼接，局域网
        // 内可预测（知道 IP 和大致登录时刻就能枚举），冒充
        // admin 会话。esp_random 是真随机源。
        uint32_t r1 = esp_random();
        uint32_t r2 = esp_random();
        if (0 > sprintf(sessionID, "%08X%08X", (unsigned)r1, (unsigned)r2)) {
            strcpy(sessionID, "NONE");
        }
        return sessionID;
    }

    bool Web_Server::ClearAuthIP(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current  = _head;
        AuthenticationIP* previous = NULL;
        bool              done     = false;
        while (current) {
            if ((ip == current->ip) && (strcmp(sessionID, current->sessionID) == 0)) {
                //remove
                done = true;
                if (current == _head) {
                    _head = current->_next;
                    _nb_ip--;
                    delete current;
                    current = _head;
                } else {
                    previous->_next = current->_next;
                    _nb_ip--;
                    delete current;
                    current = previous->_next;
                }
            } else {
                previous = current;
                current  = current->_next;
            }
        }
        return done;
    }

    //Get info
    AuthenticationIP* Web_Server::GetAuth(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current = _head;
        //AuthenticationIP * previous = NULL;
        //get time
        //uint32_t now = millis();
        while (current) {
            if (ip == current->ip) {
                if (strcmp(sessionID, current->sessionID) == 0) {
                    //found
                    return current;
                }
            }
            //previous = current;
            current = current->_next;
        }
        return NULL;
    }

    //Review all IP to reset timers
    AuthenticationLevel Web_Server::ResetAuthIP(IPAddress ip, const char* sessionID) {
        AuthenticationIP* current  = _head;
        AuthenticationIP* previous = NULL;
        //get time
        //uint32_t now = millis();
        while (current) {
            if ((millis() - current->last_time) > 360000) {
                //remove
                if (current == _head) {
                    _head = current->_next;
                    _nb_ip--;
                    delete current;
                    current = _head;
                } else {
                    previous->_next = current->_next;
                    _nb_ip--;
                    delete current;
                    current = previous->_next;
                }
            } else {
                if (ip == current->ip && strcmp(sessionID, current->sessionID) == 0) {
                    //reset time
                    current->last_time = millis();
                    return (AuthenticationLevel)current->level;
                }
                previous = current;
                current  = current->_next;
            }
        }
        return AuthenticationLevel::LEVEL_GUEST;
    }
#    endif
}
#endif  // Enable HTTP && ENABLE_WIFI
