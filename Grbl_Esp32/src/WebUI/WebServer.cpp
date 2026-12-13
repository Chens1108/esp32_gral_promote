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

#if defined(ENABLE_WIFI) && defined(ENABLE_HTTP)

#    include "WifiServices.h"

#    include "ESPResponse.h"
#    include "Serial2Socket.h"
#    include "WebServer.h"
#    include <WebSocketsServer.h>
#    include <WiFi.h>
#    include <FS.h>
#    include <SPIFFS.h>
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
        _setupdone    = false;
        if (http_enable->get() == 0) {
            return false;
        }
        _port = http_port->get();

        //create instance
        _webserver = new WebServer(_port);
#    ifdef ENABLE_AUTHENTICATION
        //here the list of headers to be recorded
        const char* headerkeys[]   = { "Cookie" };
        size_t      headerkeyssize = sizeof(headerkeys) / sizeof(char*);
        //ask server to track these headers
        _webserver->collectHeaders(headerkeys, headerkeyssize);
#    endif
        _socket_server = new WebSocketsServer(_port + 1);
        _socket_server->begin();
        _socket_server->onEvent(handle_Websocket_Event);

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
        _webserver->on("/fonts/upload", HTTP_POST, handle_fonts_upload, handle_fonts_upload_file);
        _webserver->on("/fonts/delete", HTTP_POST, handle_fonts_delete);
        //_webserver->on("/SD", HTTP_ANY, handle_SDCARD);
#    endif
        // 写字机：WiFi 配置页
        _webserver->on("/wifi/status", HTTP_GET, handle_wifi_status);
        _webserver->on("/wifi/config", HTTP_POST, handle_wifi_config);
        _webserver->on("/wifi/apply", HTTP_POST, handle_wifi_apply);
        _webserver->on("/wifi/ap", HTTP_POST, handle_wifi_ap_config);
        _webserver->on("/wifi/admin", HTTP_POST, handle_wifi_admin);

#    ifdef ENABLE_CAPTIVE_PORTAL
        if (WiFi.getMode() == WIFI_AP) {
            // if DNSServer is started with "*" for domain name, it will reply with
            // provided IP to all DNS request
            dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
            grbl_send(CLIENT_ALL, "[MSG:Captive Portal Started]\r\n");
            _webserver->on("/generate_204", HTTP_ANY, handle_root);
            _webserver->on("/gconnectivitycheck.gstatic.com", HTTP_ANY, handle_root);
            //do not forget the / at the end
            _webserver->on("/fwlink/", HTTP_ANY, handle_root);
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

    //Root of Webserver/////////////////////////////////////////////////////

#    ifdef ENABLE_SD_CARD
    // 写字机：从 SD 卡流式发送一个静态文件。
    // 字体分片最大约 1.4MB，整文件读进内存会爆，所以 1KB 一块边读边发。
    // path 是 SD 卡上的绝对路径，如 /webui/index.html、/fontdata/medians/4.json。
    // 同名 .gz 存在时优先发压缩版并带 Content-Encoding: gzip 头。
    // 文件不存在或 SD 忙（正在书写/上传）时返回 false，由调用方决定回退或报错。
    bool Web_Server::send_sd_file(const String& path) {
        if (get_sd_state(true) != SDState::Idle) {
            return false;  // SD 忙或没卡：不抢，免得打断书写任务
        }
        // 原子占用后再碰文件：查 Idle 与占用之间主任务可能刚开始
        // 书写（$SD/Run），旧写法会把 BusyPrinting 踩成 BusyUploading
        // 并与书写并发读卡。
        if (!sd_try_claim(SDState::BusyUploading)) {
            return false;
        }
        String realPath    = path;
        bool   gzipped     = false;
        if (SD.exists(path + ".gz")) {
            realPath = path + ".gz";
            gzipped  = true;
        } else if (!SD.exists(path)) {
            set_sd_state(SDState::Idle);
            return false;
        }
        File file = SD.open(realPath, FILE_READ);
        if (!file || file.isDirectory()) {
            if (file) {
                file.close();
            }
            set_sd_state(SDState::Idle);
            return false;
        }
        _webserver->setContentLength(file.size());
        if (gzipped) {
            _webserver->sendHeader("Content-Encoding", "gzip");
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, getContentType(path), "");
        uint8_t buf[1024];
        while (file.available()) {
            int v = file.read(buf, sizeof(buf));
            if (v <= 0) {
                break;
            }
            _webserver->client().write(buf, v);  // 按实际读到的字节数发，别补零
            vTaskDelay(1 / portTICK_RATE_MS);    // 让出 CPU，别饿死运动控制任务
        }
        file.close();
        set_sd_state(SDState::Idle);
        return true;
    }
#    endif

    void Web_Server::handle_root() {
        String path        = "/index.html";
        String contentType = getContentType(path);
        String pathWithGz  = path + ".gz";
        bool   forceFallback = _webserver->hasArg("forcefallback") &&
                             _webserver->arg("forcefallback") == "yes";
        // 写字机：瘦身后的页面本体放 ESP32 Flash（SPIFFS /index.html，
        // uploadfs 烧入），优先从 SPIFFS 提供；原始文件优先于 .gz，
        // 免得旧 ESP3D 的 index.html.gz 残留时盖掉新页面。
        // SPIFFS 没有时回退 SD 卡 /webui/index.html、/index.html
        // （旧部署方式），再没有显示内置提示页。
        if (!forceFallback && (SPIFFS.exists(path) || SPIFFS.exists(pathWithGz))) {
            String realPath = SPIFFS.exists(path) ? path : pathWithGz;
            File   file     = SPIFFS.open(realPath, FILE_READ);
            if (file) {
                // 注意：不要手动加 Content-Encoding: gzip 头！
                // Arduino core 的 streamFile() 对 .gz 文件会自动加，
                // 手动再加一次会变成重复头，浏览器以为双重压缩、
                // 解两次失败（ERR_CONTENT_DECODING_FAILED，整页空白）。
                _webserver->sendHeader("Cache-Control", "no-cache");
                _webserver->streamFile(file, contentType);
                file.close();
                return;
            }
        }
#    ifdef ENABLE_SD_CARD
        if (!forceFallback) {
            if (send_sd_file("/webui/index.html") || send_sd_file("/index.html")) {
                return;
            }
        }
#    endif

        //if no lets launch the default content
        _webserver->sendHeader("Content-Encoding", "gzip");
        _webserver->send_P(200, "text/html", PAGE_NOFILES, PAGE_NOFILES_SIZE);
    }

    //Handle not registred path on SPIFFS neither SD ///////////////////////
    void Web_Server::handle_not_found() {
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
            if (sdPath.indexOf("/../") >= 0 || sdPath.endsWith("/..") || sdPath.indexOf("\\..\\") >= 0 ||
                sdPath.endsWith("\\..")) {
                _webserver->send(404, "text/plain", "cannot find " + sdPath + " on SD card (or SD busy)");
                return;
            }
            if (send_sd_file(sdPath)) {
                return;
            }
            _webserver->send(404, "text/plain", "cannot find " + sdPath + " on SD card (or SD busy)");
            return;
        } else
#    endif
            if (SPIFFS.exists(pathWithGz) || SPIFFS.exists(path)) {
            bool gzipped = SPIFFS.exists(pathWithGz);
            if (gzipped) {
                path = pathWithGz;
                // 写字机：.gz 文件由 streamFile() 自动带 gzip 头，
                // 浏览器自动解压（内置字体 /font.bin 靠它）。
                // 不要手动再加头，重复头会导致解码失败，见 handle_root。
            }
            File file = SPIFFS.open(path, FILE_READ);
            _webserver->streamFile(file, contentType);
            file.close();
            return;
        } else {
            page_not_found = true;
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
            if (SPIFFS.exists(pathWithGz) || SPIFFS.exists(path)) {
                if (SPIFFS.exists(pathWithGz)) {
                    path = pathWithGz;
                }
                File file = SPIFFS.open(path, FILE_READ);
                _webserver->streamFile(file, contentType);
                file.close();

            } else {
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
            char line[256];
            strncpy(line, cmd.c_str(), 255);
            ESPResponseStream* espresponse = silent ? NULL : new ESPResponseStream(_webserver);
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
            if (silent || !espresponse->anyOutput()) {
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
            String      scmd;
            bool hasError =false;
            uint8_t     sindex = 0;
            // TODO Settings - this is very inefficient.  get_Splited_Value() is O(n^2)
            // when it could easily be O(n).  Also, it would be just as easy to push
            // the entire string into Serial2Socket and pull off lines from there.
            for (uint8_t sindex = 0; (scmd = get_Splited_Value(cmd, '\n', sindex)) != ""; sindex++) {
                // 0xC2 is an HTML encoding prefix that, in UTF-8 mode,
                // precede 0x90 and 0xa0-0bf, which are GRBL realtime commands.
                // There are other encodings for 0x91-0x9f, so I am not sure
                // how - or whether - those commands work.
                // Ref: https://www.w3schools.com/tags/ref_urlencode.ASP
                if (!silent && (scmd.length() == 2) && (scmd[0] == 0xC2)) {
                    scmd[0] = scmd[1];
                    scmd.remove(1, 1);
                }
                if (scmd.length() > 1) {
                    scmd += "\n";
                } else if (!is_realtime_command(scmd[0])) {
                    scmd += "\n";
                }
                if (!Serial2Socket.push(scmd.c_str())) {
                    hasError = true;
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
            _webserver->send(code, "application/json", buffer2send);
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

                    if (!(sUser == DEFAULT_ADMIN_LOGIN && sPassword == sadminPassword) ||
                        (sUser == DEFAULT_USER_LOGIN && sPassword == suserPassword)) {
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

                char pwdbuf[MAX_LOCAL_PASSWORD_LENGTH + 1];
                newpassword.toCharArray(pwdbuf, MAX_LOCAL_PASSWORD_LENGTH + 1);

                if (COMMANDS::isLocalPasswordValid(pwdbuf)) {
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
            if ((code == 200) || (code == 500)) {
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
                    AuthenticationIP* current_auth = new AuthenticationIP;
                    current_auth->level            = current_auth_level;
                    current_auth->ip               = _webserver->client().remoteIP();
                    strcpy(current_auth->sessionID, create_session_ID());
                    strcpy(current_auth->userID, sUser.c_str());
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
            _webserver->send(code, "application/json", buffer2send);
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
            _webserver->send(code, "application/json", buffer2send);
        }
#    else
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"Ok\",\"authentication_lvl\":\"admin\"}");
#    endif
    }
    //SPIFFS
    //SPIFFS files list and file commands
    void Web_Server::handleFileList() {
        AuthenticationLevel auth_level = is_authenticated();
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatusType::NONE;
            _webserver->send(401, "text/plain", "Authentication failed!\n");
            return;
        }

        String path;
        String status = "Ok";
        if (_upload_status == UploadStatusType::FAILED) {
            status         = "Upload failed";
            _upload_status = UploadStatusType::NONE;
        }
        _upload_status = UploadStatusType::NONE;

        //be sure root is correct according authentication
        if (auth_level == AuthenticationLevel::LEVEL_ADMIN) {
            path = "/";
        } else {
            path = "/user";
        }

        //get current path
        if (_webserver->hasArg("path")) {
            path += _webserver->arg("path");
        }

        //to have a clean path
        path.trim();
        path.replace("//", "/");
        if (path[path.length() - 1] != '/') {
            path += "/";
        }

        //check if query need some action
        if (_webserver->hasArg("action")) {
            //delete a file
            if (_webserver->arg("action") == "delete" && _webserver->hasArg("filename")) {
                String filename;
                String shortname = _webserver->arg("filename");
                shortname.replace("/", "");
                filename = path + _webserver->arg("filename");
                filename.replace("//", "/");
                if (!SPIFFS.exists(filename)) {
                    status = shortname + " does not exists!";
                } else {
                    if (SPIFFS.remove(filename)) {
                        status = shortname + " deleted";
                        //what happen if no "/." and no other subfiles ?
                        String ptmp = path;
                        if ((path != "/") && (path[path.length() - 1] = '/')) {
                            ptmp = path.substring(0, path.length() - 1);
                        }

                        File dir        = SPIFFS.open(ptmp);
                        File dircontent = dir.openNextFile();
                        if (!dircontent) {
                            //keep directory alive even empty
                            File r = SPIFFS.open(path + "/.", FILE_WRITE);
                            if (r) {
                                r.close();
                            }
                        }
                    } else {
                        status = "Cannot deleted ";
                        status += shortname;
                    }
                }
            }
            //delete a directory
            if (_webserver->arg("action") == "deletedir" && _webserver->hasArg("filename")) {
                String filename;
                String shortname = _webserver->arg("filename");
                shortname.replace("/", "");
                filename = path + _webserver->arg("filename");
                filename += "/";
                filename.replace("//", "/");
                if (filename != "/") {
                    bool delete_error = false;
                    File dir          = SPIFFS.open(path + shortname);
                    {
                        File file2deleted = dir.openNextFile();
                        while (file2deleted) {
                            String fullpath = file2deleted.name();
                            if (!SPIFFS.remove(fullpath)) {
                                delete_error = true;
                                status       = "Cannot deleted ";
                                status += fullpath;
                            }
                            file2deleted = dir.openNextFile();
                        }
                    }
                    if (!delete_error) {
                        status = shortname;
                        status += " deleted";
                    }
                }
            }

            //create a directory
            if (_webserver->arg("action") == "createdir" && _webserver->hasArg("filename")) {
                String filename;
                filename         = path + _webserver->arg("filename") + "/.";
                String shortname = _webserver->arg("filename");
                shortname.replace("/", "");
                filename.replace("//", "/");
                if (SPIFFS.exists(filename)) {
                    status = shortname + " already exists!";
                } else {
                    File r = SPIFFS.open(filename, FILE_WRITE);
                    if (!r) {
                        status = "Cannot create ";
                        status += shortname;
                    } else {
                        r.close();
                        status = shortname + " created";
                    }
                }
            }
        }

        String jsonfile = "{";
        String ptmp     = path;
        if ((path != "/") && (path[path.length() - 1] = '/')) {
            ptmp = path.substring(0, path.length() - 1);
        }

        File dir = SPIFFS.open(ptmp);
        jsonfile += "\"files\":[";
        bool   firstentry = true;
        String subdirlist = "";
        File   fileparsed = dir.openNextFile();
        while (fileparsed) {
            String filename  = fileparsed.name();
            String size      = "";
            bool   addtolist = true;
            //remove path from name
            filename = filename.substring(path.length(), filename.length());
            //check if file or subfile
            if (filename.indexOf("/") > -1) {
                //Do not rely on "/." to define directory as SPIFFS upload won't create it but directly files
                //and no need to overload SPIFFS if not necessary to create "/." if no need
                //it will reduce SPIFFS available space so limit it to creation
                filename   = filename.substring(0, filename.indexOf("/"));
                String tag = "*";
                tag += filename + "*";
                if (subdirlist.indexOf(tag) > -1 || filename.length() == 0) {  //already in list
                    addtolist = false;                                         //no need to add
                } else {
                    size = "-1";  //it is subfile so display only directory, size will be -1 to describe it is directory
                    if (subdirlist.length() == 0) {
                        subdirlist += "*";
                    }
                    subdirlist += filename + "*";  //add to list
                }
            } else {
                //do not add "." file
                if (!((filename == ".") || (filename == ""))) {
                    size = ESPResponseStream::formatBytes(fileparsed.size());
                } else {
                    addtolist = false;
                }
            }
            if (addtolist) {
                if (!firstentry) {
                    jsonfile += ",";
                } else {
                    firstentry = false;
                }
                jsonfile += "{";
                jsonfile += "\"name\":\"";
                jsonfile += filename;
                jsonfile += "\",\"size\":\"";
                jsonfile += size;
                jsonfile += "\"";
                jsonfile += "}";
            }
            fileparsed = dir.openNextFile();
        }
        jsonfile += "],";
        jsonfile += "\"path\":\"" + path + "\",";
        jsonfile += "\"status\":\"" + status + "\",";
        size_t totalBytes;
        size_t usedBytes;
        totalBytes = SPIFFS.totalBytes();
        usedBytes  = SPIFFS.usedBytes();
        jsonfile += "\"total\":\"" + ESPResponseStream::formatBytes(totalBytes) + "\",";
        jsonfile += "\"used\":\"" + ESPResponseStream::formatBytes(usedBytes) + "\",";
        jsonfile.concat(F("\"occupation\":\""));
        jsonfile += String(100 * usedBytes / totalBytes);
        jsonfile += "\"";
        jsonfile += "}";
        path = "";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", jsonfile);
    }

    //push error code and message to websocket
    void Web_Server::pushError(int code, const char* st, bool web_error, uint16_t timeout) {
        if (_socket_server && st) {
            String s = "ERROR:" + String(code) + ":";
            s += st;
            _socket_server->sendTXT(_id_connection, s);
            if (web_error != 0 && _webserver && _webserver->client().available() > 0) {
                _webserver->send(web_error, "text/xml", st);
            }

            uint32_t t = millis();
            while (millis() - t < timeout) {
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
    void Web_Server::SPIFFSFileupload() {
        static String filename;
        static File   fsUploadFile = (File)0;

        //get authentication status
        AuthenticationLevel auth_level = is_authenticated();
        //Guest cannot upload - only admin
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatusType::FAILED;
            grbl_send(CLIENT_ALL, "[MSG:Upload rejected]\r\n");
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", 401);
        } else {
            HTTPUpload& upload = _webserver->upload();
            if ((_upload_status != UploadStatusType::FAILED) || (upload.status == UPLOAD_FILE_START)) {
                //Upload start
                //**************
                if (upload.status == UPLOAD_FILE_START) {
                    _upload_status         = UploadStatusType::ONGOING;
                    String upload_filename = upload.filename;
                    if (upload_filename[0] != '/') {
                        filename = "/" + upload_filename;
                    } else {
                        filename = upload.filename;
                    }

                    //according User or Admin the root is different as user is isolate to /user when admin has full access
                    if (auth_level != AuthenticationLevel::LEVEL_ADMIN) {
                        upload_filename = filename;
                        filename        = "/user" + upload_filename;
                    }

                    if (SPIFFS.exists(filename)) {
                        SPIFFS.remove(filename);
                    }
                    if (fsUploadFile) {
                        fsUploadFile.close();
                    }
                    String sizeargname = upload.filename + "S";
                    if (_webserver->hasArg(sizeargname)) {
                        uint32_t filesize  = _webserver->arg(sizeargname).toInt();
                        uint32_t freespace = SPIFFS.totalBytes() - SPIFFS.usedBytes();
                        if (filesize > freespace) {
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                            pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                        }
                    }

                    if (_upload_status != UploadStatusType::FAILED) {
                        //create file
                        fsUploadFile = SPIFFS.open(filename, FILE_WRITE);
                        //check If creation succeed
                        if (fsUploadFile) {
                            //if yes upload is started
                            _upload_status = UploadStatusType::ONGOING;
                        } else {
                            //if no set cancel flag
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                            pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
                        }
                    }
                    //Upload write
                    //**************
                } else if (upload.status == UPLOAD_FILE_WRITE) {
                    vTaskDelay(1 / portTICK_RATE_MS);
                    //check if file is available and no error
                    if (fsUploadFile && _upload_status == UploadStatusType::ONGOING) {
                        //no error so write post date
                        if (upload.currentSize != fsUploadFile.write(upload.buf, upload.currentSize)) {
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                            pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                        }
                    } else {
                        //we have a problem set flag UploadStatusType::FAILED
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                        pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                    }
                    //Upload end
                    //**************
                } else if (upload.status == UPLOAD_FILE_END) {
                    //check if file is still open
                    if (fsUploadFile) {
                        //close it
                        fsUploadFile.close();
                        //check size
                        String sizeargname = upload.filename + "S";
                        fsUploadFile       = SPIFFS.open(filename, FILE_READ);
                        uint32_t filesize  = fsUploadFile.size();
                        fsUploadFile.close();

                        if (_webserver->hasArg(sizeargname) && _webserver->arg(sizeargname) != String(filesize)) {
                            _upload_status = UploadStatusType::FAILED;
                        }

                        if (_upload_status == UploadStatusType::ONGOING) {
                            _upload_status = UploadStatusType::SUCCESSFUL;
                        } else {
                            grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                            pushError(ESP_ERROR_UPLOAD, "File upload failed");
                        }
                    } else {
                        //we have a problem set flag UploadStatusType::FAILED
                        _upload_status = UploadStatusType::FAILED;
                        pushError(ESP_ERROR_FILE_CLOSE, "File close failed");
                        grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                    }
                    //Upload cancelled
                    //**************
                } else {
                    _upload_status = UploadStatusType::FAILED;
                    //pushError(ESP_ERROR_UPLOAD, "File upload failed");
                    return;
                }
            }
        }

        if (_upload_status == UploadStatusType::FAILED) {
            cancelUpload();
            if (SPIFFS.exists(filename)) {
                SPIFFS.remove(filename);
            }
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
        _webserver->send(200, "application/json", jsonfile);

        //if success restart
        if (_upload_status == UploadStatusType::SUCCESSFUL) {
            COMMANDS::wait(1000);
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
                    String sizeargname = upload.filename + "S";
                    if (_webserver->hasArg(sizeargname)) {
                        maxSketchSpace = _webserver->arg(sizeargname).toInt();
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
                        if (!Update.begin()) {  //start with max available size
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
                    vTaskDelay(1 / portTICK_RATE_MS);
                    //check if no error
                    if (_upload_status == UploadStatusType::ONGOING) {
                        if (((100 * upload.totalSize) / maxSketchSpace) != last_upload_update) {
                            if (maxSketchSpace > 0) {
                                last_upload_update = (100 * upload.totalSize) / maxSketchSpace;
                            } else {
                                last_upload_update = upload.totalSize;
                            }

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
                    return;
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
    bool Web_Server::deleteRecursive(String path) {
        bool result = true;
        File file   = SD.open(path);
        //failed
        if (!file) {
            return false;
        }
        if (!file.isDirectory()) {
            file.close();
            //return if success or not
            return SD.remove(path);
        }
        file.rewindDirectory();
        while (true) {
            File entry = file.openNextFile();
            if (!entry) {
                break;
            }
            String entryPath = entry.name();
            if (entry.isDirectory()) {
                entry.close();
                if (!deleteRecursive(entryPath)) {
                    result = false;
                }
            } else {
                entry.close();
                if (!SD.remove(entryPath)) {
                    result = false;
                    break;
                }
            }
            COMMANDS::wait(0);  //wdtFeed
        }
        file.close();
        return result ? SD.rmdir(path) : false;
    }


    // 写字机：JSON 字符串转义。字体名可能含中文/空格/引号，
    // 只转义引号、反斜杠和控制字符，UTF-8 字节原样输出。
    static String json_escape(const String& s) {
        String out;
        out.reserve(s.length() + 8);
        for (size_t i = 0; i < s.length(); i++) {
            uint8_t c = (uint8_t)s[i];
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
        return out;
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
        SDState state   = get_sd_state(true);
        bool    mounted = state != SDState::NotPresent;
        // 先原子占用再组 JSON，占用失败（刚被书写/上传抢走）按忙报，
        // 不能查完 Idle 就直接读文件。
        bool    claimed = state == SDState::Idle && sd_try_claim(SDState::BusyParsing);
        bool    busy    = mounted && !claimed;
        String  json    = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        if (!mounted) {
            json += ",\"error\":\"";
            json += sd_last_mount_error();
            json += "\"";
        }
        auto fileJson = [](const String& path) {
            String out = "{\"exists\":";
            if (SD.exists(path)) {
                File f = SD.open(path, FILE_READ);
                out += "true,\"size\":";
                out += f ? String(f.size()) : String(0);
                if (f) {
                    f.close();
                }
            } else {
                out += "false,\"size\":0";
            }
            out += "}";
            return out;
        };
        // 单个分片是否可用：存在、是文件且非空（空文件按缺失算）。
        auto fileOk = [](const String& path) {
            File f  = SD.open(path, FILE_READ);
            bool ok = f && !f.isDirectory() && f.size() > 0;
            if (f) {
                f.close();
            }
            return ok;
        };
        auto isDir = [](const String& path) {
            File d  = SD.open(path);
            bool ok = d && d.isDirectory();
            if (d) {
                d.close();
            }
            return ok;
        };
        // 一个字体库的 JSON：path 下应有 latin.json + medians/2~9.json。
        auto libraryJson = [&fileOk](const String& id, const String& name, const String& path) {
            String missing;
            bool   firstMissing = true;
            auto   check        = [&](const String& rel) {
                if (!fileOk(path + "/" + rel)) {
                    if (!firstMissing) {
                        missing += ",";
                    }
                    firstMissing = false;
                    missing += "\"" + rel + "\"";  // rel 是固定名，无需转义
                }
            };
            check("latin.json");
            for (char n = '2'; n <= '9'; n++) {
                check(String("medians/") + n + ".json");
            }
            String out = "{\"id\":\"" + json_escape(id) + "\",\"name\":\"" + json_escape(name) + "\",\"path\":\"" +
                         json_escape(path) + "\",\"complete\":";
            out += firstMissing ? "true" : "false";
            out += ",\"missing\":[" + missing + "]}";
            return out;
        };
        if (claimed) {
            json += ",\"latin\":";
            json += fileJson("/fontdata/latin.json");
            json += ",\"medians\":{";
            for (char n = '2'; n <= '9'; n++) {
                if (n > '2') {
                    json += ",";
                }
                json += "\"";
                json += n;
                json += "\":";
                json += fileJson(String("/fontdata/medians/") + n + ".json");
            }
            json += "},\"libraries\":[";
            bool firstLib   = true;
            auto addLibrary = [&](const String& id, const String& name, const String& path) {
                if (!firstLib) {
                    json += ",";
                }
                firstLib = false;
                json += libraryJson(id, name, path);
            };
            // /fontdata 本身是一个库，不存在（或不是目录）就不列。
            if (isDir("/fontdata")) {
                addLibrary("sd:/fontdata", "SD·fontdata", "/fontdata");
            }
            // /fonts/<字体名>/ 每个子目录是一个库，上限 16 个。
            // 先收集名字、关掉目录迭代再逐个查分片，免得迭代中
            // 打开子目录里的文件干扰 openNextFile。
            String fontNames[16];
            int    fontCount = 0;
            File   fontsDir  = SD.open("/fonts");
            if (fontsDir && fontsDir.isDirectory()) {
                File entry = fontsDir.openNextFile();
                while (entry && fontCount < 16) {
                    if (entry.isDirectory()) {
                        String name = entry.name();
                        while (name.length() > 1 && name.endsWith("/")) {
                            name = name.substring(0, name.length() - 1);
                        }
                        int pos = name.lastIndexOf('/');
                        if (pos >= 0) {
                            name = name.substring(pos + 1);
                        }
                        // 跳过隐藏目录（. 开头，含 . 和 ..）。
                        if (name.length() > 0 && name[0] != '.') {
                            fontNames[fontCount++] = name;
                        }
                    }
                    entry.close();
                    entry = fontsDir.openNextFile();
                    COMMANDS::wait(1);
                }
                if (entry) {
                    entry.close();  // 满 16 个时多打开的那个
                }
            }
            if (fontsDir) {
                fontsDir.close();
            }
            for (int i = 0; i < fontCount; i++) {
                addLibrary("sd:/fonts/" + fontNames[i], "SD·" + fontNames[i], "/fonts/" + fontNames[i]);
                COMMANDS::wait(1);  // 每库查 9 个文件，让出 CPU 喂狗
            }
            json += "]";
            set_sd_state(SDState::Idle);
        } else {
            json += ",\"libraries\":[]";
        }
        json += "}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", json);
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

    // 写字机：列 SD 卡根目录 .gcode/.nc 文件（原始字节数）。
    // {"mounted":true,"busy":false,"files":[{"name":"a.gcode","size":123}]}
    void Web_Server::handle_sd_gcode_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        SDState state   = get_sd_state(true);
        bool    mounted = state != SDState::NotPresent;
        bool    claimed = state == SDState::Idle && sd_try_claim(SDState::BusyParsing);
        bool    busy    = mounted && !claimed;
        String  json    = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"files\":[";
        if (claimed) {
            File dir = SD.open("/");
            if (dir && dir.isDirectory()) {
                bool first = true;
                File entry = dir.openNextFile();
                while (entry) {
                    if (!entry.isDirectory()) {
                        String name = entry.name();
                        int    pos  = name.lastIndexOf('/');
                        if (pos >= 0) {
                            name = name.substring(pos + 1);
                        }
                        if (valid_gcode_name(name)) {
                            if (!first) {
                                json += ",";
                            }
                            first = false;
                            json += "{\"name\":\"";
                            json += name;
                            json += "\",\"size\":";
                            json += String(entry.size());
                            json += "}";
                        }
                    }
                    entry.close();
                    entry = dir.openNextFile();
                    COMMANDS::wait(1);
                }
            }
            if (dir) {
                dir.close();
            }
            set_sd_state(SDState::Idle);
        }
        json += "]}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", json);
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
        if (!valid_gcode_name(name)) {
            _webserver->send(400, "text/plain", "bad file name");
            return;
        }
        if (get_sd_state(true) != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            _webserver->send(503, "text/plain", "SD busy or not present");
            return;
        }
        String path = "/" + name;
        if (!SD.exists(path)) {
            set_sd_state(SDState::Idle);
            _webserver->send(404, "text/plain", "cannot find " + path + " on SD card");
            return;
        }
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
            set_sd_state(SDState::Idle);
            _webserver->send(404, "text/plain", "cannot open " + path);
            return;
        }
        size_t total    = file.size();
        size_t toSend   = total > (size_t)maxBytes ? (size_t)maxBytes : total;
        _webserver->setContentLength(toSend);
        _webserver->sendHeader("X-File-Size", String(total));
        _webserver->sendHeader("X-Truncated", total > toSend ? "1" : "0");
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "text/plain; charset=utf-8", "");
        uint8_t buf[1024];
        size_t  sent = 0;
        while (sent < toSend && file.available()) {
            size_t want = toSend - sent;
            if (want > sizeof(buf)) {
                want = sizeof(buf);
            }
            int v = file.read(buf, want);
            if (v <= 0) {
                break;
            }
            _webserver->client().write(buf, v);
            sent += v;
            vTaskDelay(1 / portTICK_RATE_MS);
        }
        file.close();
        set_sd_state(SDState::Idle);
    }

    // 写字机：删除 SD 卡 G-code。POST /sd/gcode/delete?file=名
    // 返回 {"status":"Ok"} 或错误说明。书写中 SD 忙直接拒绝。
    void Web_Server::handle_sd_gcode_delete() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        String name = _webserver->arg("file");
        if (!valid_gcode_name(name)) {
            _webserver->send(400, "application/json", "{\"status\":\"bad file name\"}");
            return;
        }
        if (get_sd_state(true) != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            _webserver->send(503, "application/json", "{\"status\":\"SD busy or not present\"}");
            return;
        }
        String path = "/" + name;
        bool ok = SD.exists(path) && SD.remove(path);
        set_sd_state(SDState::Idle);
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
        String json  = "{\"files\":[";
        bool   first = true;
        File   dir   = SPIFFS.open("/");
        if (dir) {
            File entry = dir.openNextFile();
            while (entry) {
                if (!entry.isDirectory()) {
                    String name = entry.name();
                    if (name.startsWith("/")) {
                        name = name.substring(1);
                    }
                    if (name.length() > 0) {
                        if (!first) {
                            json += ",";
                        }
                        first = false;
                        json += "{\"name\":\"" + json_escape(name) + "\",\"size\":" + String(entry.size()) + "}";
                    }
                }
                entry.close();
                entry = dir.openNextFile();
                COMMANDS::wait(1);
            }
            dir.close();
        }
        json += "],\"total\":" + String(SPIFFS.totalBytes()) + ",\"used\":" + String(SPIFFS.usedBytes()) + "}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", json);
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
        String path = _webserver->hasArg("path") ? _webserver->arg("path") : String("/");
        path.trim();
        if (path.length() == 0) {
            path = "/";
        }
        bool badPath = path[0] != '/' || path.length() > 128 || path.indexOf("..") >= 0 || path.indexOf('\\') >= 0;
        for (size_t i = 0; !badPath && i < path.length(); i++) {
            if ((uint8_t)path[i] < 0x20) {
                badPath = true;
            }
        }
        if (badPath) {
            _webserver->send(400, "application/json", "{\"status\":\"bad path\"}");
            return;
        }
        while (path.length() > 1 && path.endsWith("/")) {
            path = path.substring(0, path.length() - 1);
        }
        SDState state   = get_sd_state(true);
        bool    mounted = state != SDState::NotPresent;
        bool    claimed = state == SDState::Idle && sd_try_claim(SDState::BusyParsing);
        bool    busy    = mounted && !claimed;
        String  json    = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        json += ",\"path\":\"" + json_escape(path) + "\",\"files\":[";
        bool truncated = false;
        if (claimed) {
            File dir = SD.open(path);
            if (!dir || !dir.isDirectory()) {
                if (dir) {
                    dir.close();
                }
                set_sd_state(SDState::Idle);
                _webserver->sendHeader("Cache-Control", "no-cache");
                _webserver->send(404, "application/json", "{\"status\":\"not a directory\"}");
                return;
            }
            bool first = true;
            int  count = 0;
            File entry = dir.openNextFile();
            while (entry) {
                String name = entry.name();
                while (name.length() > 1 && name.endsWith("/")) {
                    name = name.substring(0, name.length() - 1);
                }
                int pos = name.lastIndexOf('/');
                if (pos >= 0) {
                    name = name.substring(pos + 1);
                }
                if (name.length() > 0 && name != "." && name != "..") {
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
                    json += "{\"name\":\"" + json_escape(name) + "\",\"size\":" + String(entry.size()) + ",\"dir\":";
                    json += entry.isDirectory() ? "true" : "false";
                    json += "}";
                }
                entry.close();
                entry = dir.openNextFile();
                COMMANDS::wait(1);
            }
            dir.close();
            set_sd_state(SDState::Idle);
        }
        json += "],\"truncated\":";
        json += truncated ? "true" : "false";
        json += "}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", json);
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
        u.f = value;
        return nvs_set_i32(Setting::_handle, key, u.i) == ESP_OK;
    }
    static float pen_z_get(const char* key, float def) {
        union {
            int32_t i;
            float   f;
        } u;
        if (nvs_get_i32(Setting::_handle, key, &u.i) != ESP_OK) {
            return def;
        }
        return u.f;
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
        if (SPIFFS.exists(CONFIG_PATH)) {
            return true;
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
        grbl_send(CLIENT_ALL, "[MSG:config.yaml created with defaults]\r\n");
        return true;
    }

    void Web_Server::handle_config_get() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "text/plain", "Authentication failed!");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        config_ensure_file();
        if (SPIFFS.exists(CONFIG_PATH)) {
            File f = SPIFFS.open(CONFIG_PATH, FILE_READ);
            if (f && !f.isDirectory()) {
                _webserver->streamFile(f, "text/plain; charset=utf-8");
                f.close();
                return;
            }
            if (f) {
                f.close();
            }
        }
        _webserver->send(200, "text/plain; charset=utf-8", config_default_template());
    }

    void Web_Server::handle_config_post() {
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
        if (body.length() > CONFIG_MAX_SIZE) {
            _webserver->send(413, "application/json", "{\"status\":\"config too large, max 8192 bytes\"}");
            return;
        }
        if (SPIFFS.totalBytes() - SPIFFS.usedBytes() < body.length() + 1024) {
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
        if (SPIFFS.exists(CONFIG_PATH)) {
            SPIFFS.remove(CONFIG_PATH);
        }
        if (!SPIFFS.rename(tmpPath, CONFIG_PATH)) {
            SPIFFS.remove(tmpPath);
            _webserver->send(500, "application/json", "{\"status\":\"config rename failed\"}");
            return;
        }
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
                if (!endp || *endp != '\0' || v < -50.0f || v > 50.0f) {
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
        _webserver->send(200, "application/json", json);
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
    // GET  /fonts/list                 库列表：完整性/缺片/总字节/字数
    // POST /fonts/upload?lib=名&rel=latin.json|medians/N.json
    //      multipart 单文件流式写 SD（逐文件传，RAM 只占上传缓冲）
    // POST /fonts/delete?lib=名        删除整库（fontdata 或 fonts/<名>）
    // lib=fontdata 表示根目录库；其余为 /fonts/<lib>。库名与 rel 都
    // 走白名单校验，防路径穿越；单文件上限 8MB。
    static const size_t FONT_FILE_MAX = 8 * 1024 * 1024;

    static bool valid_font_lib_name(const String& name) {
        if (name.length() == 0 || name.length() > 48 || name[0] == '.') {
            return false;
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
        return lib == "fontdata" ? String("/fontdata") : "/fonts/" + lib;
    }
    static bool valid_font_rel(const String& rel) {
        if (rel == "latin.json") {
            return true;
        }
        return rel.length() == 14 && rel.startsWith("medians/") && rel[8] >= '2' && rel[8] <= '9' &&
               rel.substring(9) == ".json";
    }
    // 流式数字数：medians 分片里每个字形是 "字":[[[..]]]，数 ":[[ 出现
    // 次数（值里只有数字/逗号/括号，不会误报）；latin 是 "字":{"o":..}，
    // 数 ":{"o" 。分块读、跨块边界靠保留尾部 4 字节拼接匹配。
    static uint32_t count_glyphs_in_file(const String& path, bool latin) {
        File f = SD.open(path, FILE_READ);
        if (!f || f.isDirectory()) {
            if (f) {
                f.close();
            }
            return 0;
        }
        const char* pat    = latin ? "\":{\"o\"" : "\":[[";
        size_t      patLen = strlen(pat);
        uint32_t    count  = 0;
        char        buf[1024 + 8];
        size_t      carry = 0;
        while (f.available()) {
            int v = f.read((uint8_t*)buf + carry, 1024);
            if (v <= 0) {
                break;
            }
            size_t total = carry + (size_t)v;
            for (size_t i = 0; i + patLen <= total; i++) {
                if (memcmp(buf + i, pat, patLen) == 0) {
                    count++;
                    i += patLen - 1;
                }
            }
            carry = total > patLen - 1 ? patLen - 1 : total;
            memmove(buf, buf + total - carry, carry);
            COMMANDS::wait(0);  // 大分片让出 CPU 喂狗
        }
        f.close();
        return count;
    }

    void Web_Server::handle_fonts_list() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        SDState state   = get_sd_state(true);
        bool    mounted = state != SDState::NotPresent;
        bool    claimed = state == SDState::Idle && sd_try_claim(SDState::BusyParsing);
        bool    busy    = mounted && !claimed;
        String  json    = "{\"mounted\":";
        json += mounted ? "true" : "false";
        json += ",\"busy\":";
        json += busy ? "true" : "false";
        if (!mounted) {
            json += ",\"error\":\"" + json_escape(sd_last_mount_error()) + "\"";
        }
        json += ",\"libraries\":[";
        if (claimed) {
            // 先收集库名再逐库统计，免得目录迭代中开子文件干扰
            String libs[17];
            int    libCount = 0;
            auto   isDir    = [](const String& p) {
                File d  = SD.open(p);
                bool ok = d && d.isDirectory();
                if (d) {
                    d.close();
                }
                return ok;
            };
            if (isDir("/fontdata")) {
                libs[libCount++] = "fontdata";
            }
            File fontsDir = SD.open("/fonts");
            if (fontsDir && fontsDir.isDirectory()) {
                File entry = fontsDir.openNextFile();
                while (entry && libCount < 17) {
                    if (entry.isDirectory()) {
                        String name = entry.name();
                        while (name.length() > 1 && name.endsWith("/")) {
                            name = name.substring(0, name.length() - 1);
                        }
                        int pos = name.lastIndexOf('/');
                        if (pos >= 0) {
                            name = name.substring(pos + 1);
                        }
                        if (valid_font_lib_name(name)) {
                            libs[libCount++] = name;
                        }
                    }
                    entry.close();
                    entry = fontsDir.openNextFile();
                    COMMANDS::wait(1);
                }
                if (entry) {
                    entry.close();
                }
            }
            if (fontsDir) {
                fontsDir.close();
            }
            for (int i = 0; i < libCount; i++) {
                String   path  = font_lib_path(libs[i]);
                String   missing;
                uint64_t bytes = 0;
                uint32_t glyphs = 0;
                auto     check  = [&](const String& rel, bool latin) {
                    File f = SD.open(path + "/" + rel, FILE_READ);
                    if (!f || f.isDirectory() || f.size() == 0) {
                        if (missing.length()) {
                            missing += ",";
                        }
                        missing += "\"" + rel + "\"";
                    } else {
                        bytes += f.size();
                    }
                    if (f) {
                        f.close();
                    }
                    glyphs += count_glyphs_in_file(path + "/" + rel, latin);
                };
                check("latin.json", true);
                for (char n = '2'; n <= '9'; n++) {
                    check(String("medians/") + n + ".json", false);
                }
                if (i) {
                    json += ",";
                }
                json += "{\"id\":\"sd:" + json_escape(path) + "\",\"lib\":\"" + json_escape(libs[i]) +
                        "\",\"name\":\"SD·" + json_escape(libs[i]) + "\",\"path\":\"" + json_escape(path) +
                        "\",\"complete\":";
                json += missing.length() ? "false" : "true";
                json += ",\"missing\":[" + missing + "],\"bytes\":" + String((uint32_t)bytes) +
                        ",\"glyphs\":" + String(glyphs) + "}";
                COMMANDS::wait(1);
            }
            set_sd_state(SDState::Idle);
        }
        json += "]}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", json);
    }

    // 上传结果由 handle_fonts_upload 在 multipart 解析完后回 JSON；
    // 文件内容在 handle_fonts_upload_file 里随到随写，不整文件进 RAM。
    static String font_upload_error;
    static size_t font_upload_bytes = 0;

    void Web_Server::handle_fonts_upload() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        if (font_upload_error.length()) {
            _webserver->send(400, "application/json",
                             "{\"status\":\"" + json_escape(font_upload_error) + "\"}");
        } else {
            _webserver->send(200, "application/json",
                             "{\"status\":\"Ok\",\"size\":" + String(font_upload_bytes) + "}");
        }
    }

    void Web_Server::handle_fonts_upload_file() {
        static File   upFile;
        static bool   owned = false;
        static String target;
        HTTPUpload&   upload = _webserver->upload();
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            font_upload_error = "Authentication failed!";
            return;
        }
        if (upload.status == UPLOAD_FILE_START) {
            font_upload_error = "";
            font_upload_bytes = 0;
            owned             = false;
            String lib        = _webserver->arg("lib");
            String rel        = _webserver->arg("rel");
            rel.replace("\\", "/");
            if (!valid_font_lib_name(lib)) {
                font_upload_error = "bad library name";
                return;
            }
            if (!valid_font_rel(rel)) {
                font_upload_error = "only latin.json or medians/2-9.json allowed";
                return;
            }
            if (get_sd_state(true) != SDState::Idle || !sd_try_claim(SDState::BusyUploading)) {
                font_upload_error = "SD busy or not present";
                return;
            }
            owned  = true;
            target = font_lib_path(lib) + "/" + rel;
            // 逐级建目录（/fonts、/fonts/<名>、.../medians）
            String partial;
            for (int i = 1; i < (int)target.length(); i++) {
                if (target[i] == '/') {
                    partial = target.substring(0, i);
                    if (partial.length() && !SD.exists(partial) && !SD.mkdir(partial)) {
                        font_upload_error = "mkdir failed: " + partial;
                        set_sd_state(SDState::Idle);
                        owned = false;
                        return;
                    }
                }
            }
            if (SD.exists(target)) {
                SD.remove(target);
            }
            upFile = SD.open(target, FILE_WRITE);
            if (!upFile) {
                font_upload_error = "cannot create " + target;
                set_sd_state(SDState::Idle);
                owned = false;
            }
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (!owned || !upFile || font_upload_error.length()) {
                return;
            }
            if (font_upload_bytes + upload.currentSize > FONT_FILE_MAX) {
                font_upload_error = "file too large, max 8MB";
                return;
            }
            if (upload.currentSize != upFile.write(upload.buf, upload.currentSize)) {
                font_upload_error = "write failed (SD full?)";
                return;
            }
            font_upload_bytes += upload.currentSize;
            COMMANDS::wait(0);
        } else if (upload.status == UPLOAD_FILE_END) {
            if (upFile) {
                upFile.close();
            }
            if (owned) {
                if (font_upload_error.length() && SD.exists(target)) {
                    SD.remove(target);  // 半成品不留
                }
                set_sd_state(SDState::Idle);
                owned = false;
            }
        } else {  // UPLOAD_FILE_ABORTED
            if (upFile) {
                upFile.close();
            }
            if (owned) {
                if (SD.exists(target)) {
                    SD.remove(target);
                }
                set_sd_state(SDState::Idle);
                owned = false;
            }
            if (!font_upload_error.length()) {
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
        if (get_sd_state(true) != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            _webserver->send(503, "application/json", "{\"status\":\"SD busy or not present\"}");
            return;
        }
        String path = font_lib_path(lib);
        bool   ok   = SD.exists(path) && deleteRecursive(path);
        set_sd_state(SDState::Idle);
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(ok ? 200 : 404, "application/json",
                         ok ? "{\"status\":\"Ok\"}" : "{\"status\":\"delete failed\"}");
    }

    //direct SD files list//////////////////////////////////////////////////
    void Web_Server::handle_direct_SDFileList() {
        //this is only for admin and user
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatusType::NONE;
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }

        String path    = "/";
        String sstatus = "Ok";
        if ((_upload_status == UploadStatusType::FAILED) || (_upload_status == UploadStatusType::FAILED)) {
            sstatus        = "Upload failed";
        }
        _upload_status = UploadStatusType::NONE;
        bool     list_files = true;
        uint64_t totalspace = 0;
        uint64_t usedspace  = 0;
        SDState  state      = get_sd_state(true);
        if (state != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            String status = "{\"status\":\"";
            status += state == SDState::NotPresent ? "No SD Card\"}" : "Busy\"}";
            _webserver->sendHeader("Cache-Control", "no-cache");
            _webserver->send(200, "application/json", status);
            return;
        }

        //get current path
        if (_webserver->hasArg("path")) {
            path += _webserver->arg("path");
        }

        //to have a clean path
        path.trim();
        path.replace("//", "/");
        if (path[path.length() - 1] != '/') {
            path += "/";
        }
        //check if query need some action
        if (_webserver->hasArg("action")) {
            //delete a file
            if (_webserver->arg("action") == "delete" && _webserver->hasArg("filename")) {
                String filename;
                String shortname = _webserver->arg("filename");
                filename         = path + shortname;
                shortname.replace("/", "");
                filename.replace("//", "/");
                if (!SD.exists(filename)) {
                    sstatus = shortname + " does not exist!";
                } else {
                    if (SD.remove(filename)) {
                        sstatus = shortname + " deleted";
                    } else {
                        sstatus = "Cannot deleted ";
                        sstatus += shortname;
                    }
                }
            }
            //delete a directory
            if (_webserver->arg("action") == "deletedir" && _webserver->hasArg("filename")) {
                String filename;
                String shortname = _webserver->arg("filename");
                shortname.replace("/", "");
                filename = path + "/" + shortname;
                filename.replace("//", "/");
                if (filename != "/") {
                    if (!SD.exists(filename)) {
                        sstatus = shortname + " does not exist!";
                    } else {
                        if (!deleteRecursive(filename)) {
                            sstatus = "Error deleting: ";
                            sstatus += shortname;
                        } else {
                            sstatus = shortname;
                            sstatus += " deleted";
                        }
                    }
                } else {
                    sstatus = "Cannot delete root";
                }
            }
            //create a directory
            if (_webserver->arg("action") == "createdir" && _webserver->hasArg("filename")) {
                String filename;
                String shortname = _webserver->arg("filename");
                filename         = path + shortname;
                shortname.replace("/", "");
                filename.replace("//", "/");
                if (SD.exists(filename)) {
                    sstatus = shortname + " already exists!";
                } else {
                    if (!SD.mkdir(filename)) {
                        sstatus = "Cannot create ";
                        sstatus += shortname;
                    } else {
                        sstatus = shortname + " created";
                    }
                }
            }
        }
        //check if no need build file list
        if (_webserver->hasArg("dontlist") && _webserver->arg("dontlist") == "yes") {
            list_files = false;
        }

        // TODO Settings - consider using the JSONEncoder class
        String jsonfile = "{";
        jsonfile += "\"files\":[";

        if (path != "/") {
            path = path.substring(0, path.length() - 1);
        }
        if (path != "/" && !SD.exists(path)) {
            String s = "{\"status\":\" ";
            s += path;
            s += " does not exist on SD Card\"}";
            _webserver->send(200, "application/json", s);
            set_sd_state(SDState::Idle);  // 先释放占用再卸载，顺序反了 end() 会拒绝
            SD.end();
            return;
        }
        if (list_files) {
            File dir = SD.open(path);
            if (!dir.isDirectory()) {
                dir.close();
            }
            dir.rewindDirectory();
            File entry = dir.openNextFile();
            int  i     = 0;
            while (entry) {
                COMMANDS::wait(1);
                if (i > 0) {
                    jsonfile += ",";
                }
                jsonfile += "{\"name\":\"";
                String tmpname = entry.name();
                int    pos     = tmpname.lastIndexOf("/");
                tmpname        = tmpname.substring(pos + 1);
                jsonfile += tmpname;
                jsonfile += "\",\"shortname\":\"";  //No need here
                jsonfile += tmpname;
                jsonfile += "\",\"size\":\"";
                if (entry.isDirectory()) {
                    jsonfile += "-1";
                } else {
                    // files have sizes, directories do not
                    jsonfile += ESPResponseStream::formatBytes(entry.size());
                }
                jsonfile += "\",\"datetime\":\"";
                //TODO - can be done later
                jsonfile += "\"}";
                i++;
                entry.close();
                entry = dir.openNextFile();
            }
            dir.close();
        }
        jsonfile += "],\"path\":\"";
        jsonfile += path + "\",";
        jsonfile += "\"total\":\"";
        String stotalspace, susedspace;
        //SDCard are in GB or MB but no less
        totalspace  = SD.totalBytes();
        usedspace   = SD.usedBytes();
        stotalspace = ESPResponseStream::formatBytes(totalspace);
        susedspace  = ESPResponseStream::formatBytes(usedspace + 1);

        uint32_t occupedspace = 1;
        uint32_t usedspace2   = usedspace / (1024 * 1024);
        uint32_t totalspace2  = totalspace / (1024 * 1024);
        // totalBytes() 失败回 0（或卡小于 1MB）时这里会整数除零崩机，
        // 必须先判，后面的 if (totalspace) 救不了已经除完的。
        occupedspace          = totalspace2 ? (usedspace2 * 100) / totalspace2 : 1;
        //minimum if even one byte is used is 1%
        if (occupedspace <= 1) {
            occupedspace = 1;
        }
        if (totalspace) {
            jsonfile += stotalspace;
        } else {
            jsonfile += "-1";
        }
        jsonfile += "\",\"used\":\"";
        jsonfile += susedspace;
        jsonfile += "\",\"occupation\":\"";
        if (totalspace) {
            jsonfile += String(occupedspace);
        } else {
            jsonfile += "-1";
        }
        jsonfile += "\",";
        jsonfile += "\"mode\":\"direct\",";
        jsonfile += "\"status\":\"";
        jsonfile += sstatus + "\"";
        jsonfile += "}";
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", jsonfile);
        set_sd_state(SDState::Idle);
        SD.end();
    }

    //SD File upload with direct access to SD///////////////////////////////
    void Web_Server::SDFile_direct_upload() {
        static String filename;
        static File   sdUploadFile;
        static bool   uploadOwned = false;  // 本次上传确实进入 BusyUploading
        //this is only for admin and user
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _upload_status = UploadStatusType::FAILED;
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            pushError(ESP_ERROR_AUTHENTICATION, "Upload rejected", 401);
        } else {
            //retrieve current file id
            HTTPUpload& upload = _webserver->upload();
            if ((_upload_status != UploadStatusType::FAILED) || (upload.status == UPLOAD_FILE_START)) {
                //Upload start
                //**************
                if (upload.status == UPLOAD_FILE_START) {
                    uploadOwned = false;
                    _upload_status = UploadStatusType::ONGOING;
                    // 写字机：尊重 path 参数（网页用 /upload?path=/ 上传，
                    // 以后传 /webui/、/fontdata/ 也靠它）。原代码忽略 path，
                    // 文件一律落 SD 根目录。path 只取目录部分，文件名只取
                    // 最后一截，防止 ../ 之类路径穿越。
                    String dir = _webserver->hasArg("path") ? _webserver->arg("path") : String("/");
                    dir.trim();
                    dir.replace("\\", "/");
                    if (dir.indexOf("..") >= 0) {
                        dir = "/";
                    }
                    if (dir.length() == 0 || dir[0] != '/') {
                        dir = "/" + dir;
                    }
                    if (!dir.endsWith("/")) {
                        dir += "/";
                    }
                    String base = upload.filename;
                    int    slash = base.lastIndexOf('/');
                    if (slash >= 0) {
                        base = base.substring(slash + 1);
                    }
                    filename = dir + base;
                    // 目标目录不存在就逐级建（SD.open 不会自动建目录）
                    if (get_sd_state(true) == SDState::Idle) {
                        String partial = "";
                        for (int i = 1; i < (int)dir.length(); i++) {
                            if (dir[i] == '/') {
                                partial = dir.substring(0, i);
                                if (partial.length() > 0 && !SD.exists(partial)) {
                                    SD.mkdir(partial);
                                }
                            }
                        }
                    }
                    //check if SD Card is available（原子占用，防与书写并发）
                    if (get_sd_state(true) != SDState::Idle || !sd_try_claim(SDState::BusyUploading)) {
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload cancelled]\r\n");
                        pushError(ESP_ERROR_UPLOAD_CANCELLED, "Upload cancelled");

                    } else {
                        uploadOwned = true;
                        //delete file on SD Card if already present
                        if (SD.exists(filename)) {
                            SD.remove(filename);
                        }
                        String sizeargname = upload.filename + "S";
                        if (_webserver->hasArg(sizeargname)) {
                            uint32_t filesize  = _webserver->arg(sizeargname).toInt();
                            uint64_t freespace = SD.totalBytes() - SD.usedBytes();
                            if (filesize > freespace) {
                                _upload_status = UploadStatusType::FAILED;
                                grbl_send(CLIENT_ALL, "[MSG:Upload error]\r\n");
                                pushError(ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
                            }
                        }
                        if (_upload_status != UploadStatusType::FAILED) {
                            //Create file for writing
                            sdUploadFile = SD.open(filename, FILE_WRITE);
                            //check if creation succeed
                            if (!sdUploadFile) {
                                //if creation failed
                                _upload_status = UploadStatusType::FAILED;
                                grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                                pushError(ESP_ERROR_FILE_CREATION, "File creation failed");
                            }
                            //if creation succeed set flag UploadStatusType::ONGOING
                            else {
                                _upload_status = UploadStatusType::ONGOING;
                            }
                        }
                    }
                    //Upload write
                    //**************
                } else if (upload.status == UPLOAD_FILE_WRITE) {
                    vTaskDelay(1 / portTICK_RATE_MS);
                    if (sdUploadFile && (_upload_status == UploadStatusType::ONGOING) && (get_sd_state(false) == SDState::BusyUploading)) {
                        //no error write post data
                        if (upload.currentSize != sdUploadFile.write(upload.buf, upload.currentSize)) {
                            _upload_status = UploadStatusType::FAILED;
                            grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                            pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                        }
                    } else {  //if error set flag UploadStatusType::FAILED
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                        pushError(ESP_ERROR_FILE_WRITE, "File write failed");
                    }
                    //Upload end
                    //**************
                } else if (upload.status == UPLOAD_FILE_END) {
                    //if file is open close it
                    if (sdUploadFile) {
                        sdUploadFile.close();
                        //TODO Check size
                        String sizeargname = upload.filename + "S";
                        if (_webserver->hasArg(sizeargname)) {
                            uint32_t filesize = 0;
                            sdUploadFile      = SD.open(filename, FILE_READ);
                            filesize          = sdUploadFile.size();
                            sdUploadFile.close();
                            if (_webserver->arg(sizeargname) != String(filesize)) {
                                _upload_status = UploadStatusType::FAILED;
                                pushError(ESP_ERROR_UPLOAD, "File upload mismatch");
                                grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                            }
                        }
                    } else {
                        _upload_status = UploadStatusType::FAILED;
                        grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                        pushError(ESP_ERROR_FILE_CLOSE, "File close failed");
                    }
                    if (_upload_status == UploadStatusType::ONGOING) {
                        _upload_status = UploadStatusType::SUCCESSFUL;
                        if (uploadOwned) {
                            set_sd_state(SDState::Idle);
                            uploadOwned = false;
                        }
                    } else {
                        _upload_status = UploadStatusType::FAILED;
                        pushError(ESP_ERROR_UPLOAD, "Upload error");
                    }

                } else {  //Upload cancelled
                    _upload_status = UploadStatusType::FAILED;
                    grbl_send(CLIENT_ALL, "[MSG:Upload failed]\r\n");
                    // 只有本次上传真占用了 SD 才动状态/卸载：书写中被
                    // 拒绝的上传走到这里，旧代码会把 BusyPrinting 踩成
                    // Idle 并 SD.end() 卸掉正在写的卡。
                    if (uploadOwned) {
                        if (sdUploadFile) {
                            sdUploadFile.close();
                        }
                        set_sd_state(SDState::Idle);
                        SD.end();
                        uploadOwned = false;
                    }
                    return;
                }
            }
        }
        if (_upload_status == UploadStatusType::FAILED) {
            cancelUpload();
            // 只清理本次上传自己占用的文件/状态：书写中(BusyPrinting)
            // 被拒绝的上传不能删正在写的文件、不能改 SD 状态
            if (uploadOwned) {
                if (sdUploadFile) {
                    sdUploadFile.close();
                }
                if (SD.exists(filename)) {
                    SD.remove(filename);
                }
                set_sd_state(SDState::Idle);
                uploadOwned = false;
            }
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
        _webserver->send(200, "application/json", json);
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
        if (mode == "sta") {
            String ssid = _webserver->arg("ssid");
            ssid.trim();
            if (ssid.length() == 0 || ssid.length() > 32) {
                _webserver->send(400, "application/json", "{\"status\":\"SSID 1-32 chars\"}");
                return;
            }
            char buf[96];
            ssid.toCharArray(buf, sizeof(buf));
            if (wifi_sta_ssid->setStringValue(buf) != Error::Ok) {
                _webserver->send(400, "application/json", "{\"status\":\"SSID rejected\"}");
                return;
            }
            // 密码留空 = 不改已存密码
            if (_webserver->hasArg("password") && _webserver->arg("password").length() > 0) {
                String pw = _webserver->arg("password");
                if (pw.length() < 8 || pw.length() > 63) {
                    _webserver->send(400, "application/json", "{\"status\":\"password 8-63 chars\"}");
                    return;
                }
                pw.toCharArray(buf, sizeof(buf));
                if (wifi_sta_password->setStringValue(buf) != Error::Ok) {
                    _webserver->send(400, "application/json", "{\"status\":\"password rejected\"}");
                    return;
                }
            }
        }
#ifdef WIFI_OR_BLUETOOTH
        {
            char mbuf[8];
            String(mode == "sta" ? "STA" : "AP").toCharArray(mbuf, sizeof(mbuf));
            if (wifi_radio_mode->setStringValue(mbuf) != Error::Ok) {
                _webserver->send(500, "application/json", "{\"status\":\"radio mode save failed\"}");
                return;
            }
        }
#endif
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json",
                         "{\"status\":\"Ok\",\"mode\":\"" + mode + "\",\"restartRequired\":true}");
    }

    void Web_Server::handle_wifi_apply() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"restarting\"}");
        _webserver->client().flush();
        delay(300);  // 让响应发完再重启；STA 连不上开机自动回 AP
        ESP.restart();
    }

    // 写字机：热点设置（机器自己发 AP 时的名称/密码）。
    // 管理员密码存 NVS（与 Grbl 设置同一 namespace，键 admin_pw），
    // 首次未设置时默认 8 个 0；密码永不回显。
    // POST /wifi/ap    form: apSsid, apPassword(空=不改), adminPassword
    // POST /wifi/admin form: oldAdmin, newAdmin(4-63 位)
    // 保存后重启生效（/wifi/apply）。
    static String admin_password_get() {
        char   buf[80];
        size_t len = sizeof(buf);
        if (nvs_get_str(Setting::_handle, "admin_pw", buf, &len) != ESP_OK || buf[0] == '\0') {
            return "00000000";
        }
        return String(buf);
    }
    static bool admin_password_check(const String& input) {
        // 定长比较，避免逐字短路泄露匹配长度
        String stored = admin_password_get();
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
        if (!admin_password_check(_webserver->arg("adminPassword"))) {
            _webserver->send(403, "application/json", "{\"status\":\"管理员密码错误\"}");
            return;
        }
        String ssid = _webserver->arg("apSsid");
        ssid.trim();
        if (ssid.length() == 0 || ssid.length() > 32) {
            _webserver->send(400, "application/json", "{\"status\":\"热点名称 1-32 位\"}");
            return;
        }
        String pw = _webserver->arg("apPassword");
        if (pw.length() > 0 && (pw.length() < 8 || pw.length() > 63)) {
            _webserver->send(400, "application/json", "{\"status\":\"热点密码须 8-63 位（留空不改）\"}");
            return;
        }
        char buf[96];
        ssid.toCharArray(buf, sizeof(buf));
        if (wifi_ap_ssid->setStringValue(buf) != Error::Ok) {
            _webserver->send(400, "application/json", "{\"status\":\"热点名称被拒绝\"}");
            return;
        }
        if (pw.length() > 0) {
            pw.toCharArray(buf, sizeof(buf));
            if (wifi_ap_password->setStringValue(buf) != Error::Ok) {
                _webserver->send(400, "application/json", "{\"status\":\"热点密码被拒绝\"}");
                return;
            }
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json",
                         "{\"status\":\"Ok\",\"apSsid\":\"" + json_escape(ssid) + "\",\"restartRequired\":true}");
    }

    void Web_Server::handle_wifi_admin() {
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            _webserver->send(401, "application/json", "{\"status\":\"Authentication failed!\"}");
            return;
        }
        if (!admin_password_check(_webserver->arg("oldAdmin"))) {
            _webserver->send(403, "application/json", "{\"status\":\"原管理员密码错误\"}");
            return;
        }
        String nw = _webserver->arg("newAdmin");
        if (nw.length() < 4 || nw.length() > 63) {
            _webserver->send(400, "application/json", "{\"status\":\"新管理员密码须 4-63 位\"}");
            return;
        }
        if (nvs_set_str(Setting::_handle, "admin_pw", nw.c_str()) != ESP_OK ||
            nvs_commit(Setting::_handle) != ESP_OK) {
            _webserver->send(500, "application/json", "{\"status\":\"管理员密码保存失败\"}");
            return;
        }
        _webserver->sendHeader("Cache-Control", "no-cache");
        _webserver->send(200, "application/json", "{\"status\":\"Ok\"}");
    }

    void Web_Server::handle() {
        static uint32_t timeout = millis();
        COMMANDS::wait(0);
#    ifdef ENABLE_CAPTIVE_PORTAL
        if (WiFi.getMode() == WIFI_AP) {
            dnsServer.processNextRequest();
        }
#    endif
        if (_webserver) {
            _webserver->handleClient();
        }
        if (_socket_server && _setupdone) {
            _socket_server->loop();
        }
        if ((millis() - timeout) > 10000 && _socket_server) {
            String s = "PING:";
            s += String(_id_connection);
            _socket_server->broadcastTXT(s);
            timeout = millis();
        }
    }

    void Web_Server::handle_Websocket_Event(uint8_t num, uint8_t type, uint8_t* payload, size_t length) {
        switch (type) {
            case WStype_DISCONNECTED:
                //USE_SERIAL.printf("[%u] Disconnected!\n", num);
                break;
            case WStype_CONNECTED: {
                IPAddress ip = _socket_server->remoteIP(num);
                //USE_SERIAL.printf("[%u] Connected from %d.%d.%d.%d url: %s\n", num, ip[0], ip[1], ip[2], ip[3], payload);
                String s = "CURRENT_ID:" + String(num);
                // send message to client
                _id_connection = num;
                _socket_server->sendTXT(_id_connection, s);
                s = "ACTIVE_ID:" + String(_id_connection);
                _socket_server->broadcastTXT(s);
            } break;
            case WStype_TEXT:
            case WStype_BIN:
                // 写字机：把浏览器发来的内容转发给 Grbl 内核。
                // 原代码这里是空的，网页每 2 秒发的 "?" 状态查询
                // 到不了内核，坐标/进度永远不更新。实时字符（? ! ~ 0x18）
                // 由串口读取侧逐字识别，普通指令需自带换行结尾。
                if (payload && length > 0 && length < 512) {
                    char buf[512];
                    memcpy(buf, payload, length);
                    buf[length] = '\0';
                    Serial2Socket.push(buf);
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
        if (filename.endsWith(".htm")) {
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
        if (_nb_ip > MAX_AUTH_IP) {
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
        //get time
        uint32_t now = millis();
        //get remote IP
        IPAddress remoteIP = _webserver->client().remoteIP();
        //generate SESSIONID
        if (0 > sprintf(sessionID,
                        "%02X%02X%02X%02X%02X%02X%02X%02X",
                        remoteIP[0],
                        remoteIP[1],
                        remoteIP[2],
                        remoteIP[3],
                        (uint8_t)((now >> 0) & 0xff),
                        (uint8_t)((now >> 8) & 0xff),
                        (uint8_t)((now >> 16) & 0xff),
                        (uint8_t)((now >> 24) & 0xff))) {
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
