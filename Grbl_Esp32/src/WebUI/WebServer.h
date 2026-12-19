#pragma once

/*
  WebServer.h -  wifi services functions class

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

#include "../Config.h"
#include "Commands.h"

class WebSocketsServer;
class WebServer;

namespace WebUI {
#ifdef ENABLE_AUTHENTICATION
    struct AuthenticationIP {
        IPAddress           ip;
        AuthenticationLevel level;
        char                userID[17];
        char                sessionID[17];
        uint32_t            last_time;
        AuthenticationIP*   _next;
    };
#endif

    //Upload status
    enum class UploadStatusType : uint8_t { NONE = 0, FAILED = 1, CANCELLED = 2, SUCCESSFUL = 3, ONGOING = 4 };

    class Web_Server {
    public:
        Web_Server();

        bool begin();
        void end();
        void handle();

        static long     get_client_ID();
        // WebSettings 的 ESP215/ESP710 改了 SD/SPIFFS 内容后失效
        // 网页快照，否则文件/字体列表一直显示已删条目（快照
        // 函数是 WebServer.cpp 内的 static，只能经这里暴露）。
        static void     snapshot_invalidate_sd();
        static void     snapshot_invalidate_flash_all();
        // SPIFFS 递归锁（与预扫描/网页 handler 共用同一把）：
        // ESP710 格式化、ESP701 查看、LocalFS 列表以前裸碰
        // SPIFFS，可与 core0 预扫描落缓存/发首页并发。返回
        // false=锁建不出来（OOM），调用方按旧行为继续。
        static bool     spiffs_lock();
        static void     spiffs_unlock();
        static void     ws_pump();  // 长 HTTP 处理中周期性泵 WS，防状态通道被堵断
        static uint16_t port() { return _port; }

        ~Web_Server();

    private:
        static bool                _setupdone;
        static WebServer*          _webserver;
        static long                _id_connection;
        static WebSocketsServer*   _socket_server;
        static uint16_t            _port;
        static UploadStatusType    _upload_status;
        static String              getContentType(String filename);
        static String              get_Splited_Value(String data, char separator, int index);
        static AuthenticationLevel is_authenticated();
#ifdef ENABLE_AUTHENTICATION
        static AuthenticationIP*   _head;
        static uint8_t             _nb_ip;
        static bool                AddAuthIP(AuthenticationIP* item);
        static char*               create_session_ID();
        static bool                ClearAuthIP(IPAddress ip, const char* sessionID);
        static AuthenticationIP*   GetAuth(IPAddress ip, const char* sessionID);
        static AuthenticationLevel ResetAuthIP(IPAddress ip, const char* sessionID);
#endif
#ifdef ENABLE_SSDP
        static void handle_SSDP();
#endif
        static void handle_root();
        static void handle_captive_probe();
        static void handle_login();
        static void handle_not_found();
        static void _handle_web_command(bool);
        static void handle_web_command() { _handle_web_command(false); }
        static void handle_web_command_silent() { _handle_web_command(true); }
        static void handle_Websocket_Event(uint8_t num, uint8_t type, uint8_t* payload, size_t length);
        static void SPIFFSFileupload();
        static void handleFileList();
        static void handleUpdate();
        static void WebUpdateUpload();
        static void pushError(int code, const char* st, int web_error = 0, uint16_t timeout = 1000);
        static void cancelUpload();
#ifdef ENABLE_SD_CARD
        // 写字机：从 SD 卡流式发送静态文件（网页/字体分片），成功返回 true
        static bool send_sd_file(const String& path, bool noEtag = false,
                                 int* errCode = nullptr);
        // 写字机：SD 卡字体库状态 / G-code 文件管理接口
        static void handle_fontdata_status();
        static void handle_sd_dir();
        static void handle_sd_gcode_list();
        static void handle_sd_gcode_view();
        static void handle_sd_gcode_delete();
        // 写字机：文件管理（Flash/SD 全量列表）+ 配置文件 /config.yaml
        static void handle_flash_list();
        static void handle_sd_list();
        static void handle_config_get();
        static void handle_config_post();
        static void handle_config_apply();
        static void config_boot_apply();  // 开机自动生成/应用 config.yaml
        static void handle_direct_SDFileList();
        static void SDFile_direct_upload();
        static bool deleteRecursive(String path);
        // 写字机：字体库管理（列表含字数 / 上传 / 删除）
        static void handle_fonts_list();
        static void handle_fonts_glyphs();
        static void handle_fonts_preview();
        static void handle_fonts_upload();
        static void handle_fonts_upload_file();
        static void handle_fonts_delete();
        static void handle_prescan_status();
        static void prescan_tick();  // 后台预扫描快照调度（core 0 任务调用）
        static void prescan_task(void* arg);
        static void prescan_task_start();
#endif
        // 写字机：WiFi 配置页（状态 / 保存 / 重启应用）
        static void handle_wifi_status();
        static void handle_wifi_config();
        static void handle_wifi_apply();
        static void handle_wifi_ap_config();   // 热点名称/密码（管理员密码校验）
    };

    extern Web_Server web_server;
}
