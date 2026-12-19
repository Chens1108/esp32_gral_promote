/*
  WebSettings.cpp - Settings and Commands for Grbl_ESP32's interface
  to ESP3D_WebUI.  Code snippets extracted from commands.cpp in the
  old WebUI interface code are presented via the Settings class.

  Copyright (c) 2020 Mitch Bradley
  Copyright (c) 2014 Luc Lebosse. All rights reserved.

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

#include "../Grbl.h"

#include <WiFi.h>
#include <FS.h>
#include <SPIFFS.h>
#include <esp_wifi.h>
#include <esp_ota_ops.h>

#include "ESPResponse.h"
#include "WebServer.h"
#include <string.h>

namespace WebUI {

#ifdef ENABLE_WIFI
    StringSetting* wifi_sta_ssid;
    StringSetting* wifi_sta_password;

    EnumSetting*   wifi_sta_mode;
    IPaddrSetting* wifi_sta_ip;
    IPaddrSetting* wifi_sta_gateway;
    IPaddrSetting* wifi_sta_netmask;

    StringSetting* wifi_ap_ssid;
    StringSetting* wifi_ap_password;

    IPaddrSetting* wifi_ap_ip;

    IntSetting* wifi_ap_channel;

    StringSetting* wifi_hostname;
    EnumSetting*   http_enable;
    IntSetting*    http_port;
    EnumSetting*   telnet_enable;
    IntSetting*    telnet_port;

    typedef std::map<const char*, int8_t, cmp_str> enum_opt_t;

    enum_opt_t staModeOptions = {
        { "DHCP", DHCP_MODE },
        { "Static", STATIC_MODE },
    };
#endif

#ifdef WIFI_OR_BLUETOOTH
    EnumSetting* wifi_radio_mode;
    enum_opt_t   radioOptions = {
        { "None", ESP_RADIO_OFF },
        { "STA", ESP_WIFI_STA },
        { "AP", ESP_WIFI_AP },
        { "BT", ESP_BT },
    };
    enum_opt_t radioEnabledOptions = {
        { "NONE", ESP_RADIO_OFF },
#    ifdef ENABLE_WIFI
        { "STA", ESP_WIFI_STA },
        { "AP", ESP_WIFI_AP },
#    endif
#    ifdef ENABLE_BLUETOOTH
        { "BT", ESP_BT },
#    endif
    };
#endif

#ifdef ENABLE_BLUETOOTH
    StringSetting* bt_name;
#endif

#ifdef ENABLE_NOTIFICATIONS
    enum_opt_t notificationOptions = {
        { "NONE", 0 },
        { "LINE", 3 },
        { "PUSHOVER", 1 },
        { "EMAIL", 2 },
    };
    EnumSetting*   notification_type;
    StringSetting* notification_t1;
    StringSetting* notification_t2;
    StringSetting* notification_ts;
#endif

    enum_opt_t onoffOptions = { { "OFF", 0 }, { "ON", 1 } };

    static ESPResponseStream* espresponse;

    typedef struct {
        char* key;
        char* value;
    } keyval_t;

    static keyval_t params[10];
    bool            split_params(char* parameter) {
        if (!parameter) {
            return false;
        }
        int i = 0;
        bool inValue = false;  // value may contain '=' (passwords/tokens)
        for (char* s = parameter; *s; s++) {
            if (*s == ' ' && inValue) {
                // next segment only if it looks like key= ; peek ahead
                char* eq = strchr(s + 1, '=');
                char* sp = strchr(s + 1, ' ');
                if (eq && (!sp || eq < sp)) inValue = false;
            }
            if (*s == '=' && !inValue) {
                inValue = true;
                if (i >= 9) {
                    return false;  // params[10] 还要留一格给结尾 NULL，超了以前直接越界写
                }
                params[i].value = s + 1;
                *s              = '\0';
                // Search backward looking for the start of the key,
                // either just after a space or at the beginning of the strin
                if (s == parameter) {
                    return false;
                }
                for (char* k = s - 1; k >= parameter; --k) {
                    if (*k == '\0') {
                        // If we find a NUL - i.e. the end of the previous key -
                        // before finding a space, the string is malformed.
                        return false;
                    }
                    if (*k == ' ') {
                        *k              = '\0';
                        params[i++].key = k + 1;
                        break;
                    }
                    if (k == parameter) {
                        params[i++].key = k;
                    }
                }
            }
        }
        params[i].key = NULL;
        return true;
    }

    char  nullstr[1] = { '\0' };
    bool  has_param(const char* key) {
        for (keyval_t* p = params; p->key; p++) {
            if (!strcasecmp(key, p->key)) return true;
        }
        return false;
    }
    char* get_param(const char* key, bool allowSpaces) {
        for (keyval_t* p = params; p->key; p++) {
            if (!strcasecmp(key, p->key)) {
                if (!allowSpaces) {
                    for (char* s = p->value; *s; s++) {
                        if (*s == ' ') {
                            *s = '\0';
                            break;
                        }
                    }
                }
                return p->value;
            }
        }
        return nullstr;
    }
}

Error WebCommand::action(char* value, WebUI::AuthenticationLevel auth_level, WebUI::ESPResponseStream* out) {
    if (_cmdChecker && _cmdChecker()) {
        return Error::AnotherInterfaceBusy;
    }
    // espresponse/params/webColumn 是全局共享：HTTP [ESP] 在
    // core0 直调、串口/WS $ESP 在 core1 协议循环执行，旧写法
    // 无互斥，两边同时进 action 会把对方的响应流指针换掉，
    // 对方返回栈帧销毁后这边还在写即 UAF，params 也会串参
    // 写错设置。递归锁（runLocalFile 同任务嵌套 action）；
    // 等锁封顶 2 秒回 Busy：长命令（跑文件/列 SD）占锁时
    // 另一接口的 ESP 命令明确报错，不堵死协议循环拖住
    // 实时停止（实时指令不走这里）。
    static SemaphoreHandle_t action_mux = nullptr;
    if (!action_mux) {
        // 双核同时首用不能各建一把：候选锁临界区内发布，
        // 输家在临界区外删（建/删锁要 malloc，不能在临界区内）
        SemaphoreHandle_t cand = xSemaphoreCreateRecursiveMutex();
        static portMUX_TYPE init_mux = portMUX_INITIALIZER_UNLOCKED;
        portENTER_CRITICAL(&init_mux);
        bool won = !action_mux;
        if (won) action_mux = cand;
        portEXIT_CRITICAL(&init_mux);
        if (!won && cand) vSemaphoreDelete(cand);
    }
    bool locked = action_mux &&
                  xSemaphoreTakeRecursive(action_mux, pdMS_TO_TICKS(2000)) == pdTRUE;
    if (action_mux && !locked) {
        return Error::AnotherInterfaceBusy;
    }
    char empty = '\0';
    if (!value) {
        value = &empty;
    }
    // 保存/恢复：runLocalFile 里 execute_line 可能嵌套触发另一个
    // WebCommand，旧写法把全局 espresponse 覆盖掉，外层后续输出
    // 打到内层（可能已销毁）的响应流上。
    WebUI::ESPResponseStream* prevResponse = WebUI::espresponse;
    WebUI::espresponse      = out;
    Error              err  = _action(value, auth_level);
    WebUI::espresponse      = prevResponse;
    if (locked) xSemaphoreGiveRecursive(action_mux);
    return err;
};

namespace WebUI {
    static int webColumn = 0;
    // We create a variety of print functions to make the rest
    // of the code more compact and readable.
    static void webPrint(const char* s) {
        if (espresponse) {
            espresponse->print(s);
            webColumn += strlen(s);
        }
    }
    static void webPrintSetColumn(int column) {
        while (webColumn < column) {
            webPrint(" ");
        }
    }
    static void webPrint(String s) { webPrint(s.c_str()); }
    static void webPrint(const char* s1, const char* s2) {
        webPrint(s1);
        webPrint(s2);
    }
    static void webPrint(const char* s1, String s2) {
        webPrint(s1);
        webPrint(s2.c_str());
    }
    static void webPrint(const char* s1, const char* s2, const char* s3) {
        webPrint(s1);
        webPrint(s2);
        webPrint(s3);
    }
    static void webPrintln(const char* s) {
        webPrint(s);
        webPrint("\r\n");
        webColumn = 0;
    }
    static void webPrintln(String s) { webPrintln(s.c_str()); }
    static void webPrintln(const char* s1, const char* s2) {
        webPrint(s1);
        webPrintln(s2);
    }
    static void webPrintln(const char* s, IPAddress ip) {
        webPrint(s);
        webPrintln(ip.toString().c_str());
    }
    static void webPrintln(const char* s, String s2) { webPrintln(s, s2.c_str()); }

    static void print_mac(const char* s, String mac) {
        webPrint(s);
        webPrint(" (");
        webPrint(mac);
        webPrintln(")");
    }

    static Error showFwInfo(char* parameter, AuthenticationLevel auth_level) {  // ESP800
        webPrint("FW version:");
        webPrint(GRBL_VERSION);
        webPrint(" (");
        webPrint(GRBL_VERSION_BUILD);
        webPrint(")"
                 " # FW target:grbl-embedded  # FW HW:");
#ifdef ENABLE_SD_CARD
        webPrint("Direct SD");
#else
        webPrint("No SD");
#endif
        webPrint("  # primary sd:/sd # secondary sd:none # authentication:");
#ifdef ENABLE_AUTHENTICATION
        webPrint("yes");
#else
        webPrint("no");
#endif
#if defined(ENABLE_WIFI)
#    if defined(ENABLE_HTTP)
        webPrint(" # webcommunication: Sync: ", String(web_server.port() + 1));
        webPrint(":");
        switch (WiFi.getMode()) {
            case WIFI_MODE_AP:
                webPrint(WiFi.softAPIP().toString());
                break;
            case WIFI_MODE_STA:
                webPrint(WiFi.localIP().toString());
                break;
            case WIFI_MODE_APSTA:
                webPrint(WiFi.softAPIP().toString());
                break;
            default:
                webPrint("0.0.0.0");
                break;
        }
#    endif
        webPrint(" # hostname:", wifi_config.Hostname());
        if (WiFi.getMode() == WIFI_AP) {
            webPrint("(AP mode)");
        }
#endif
        //to save time in decoding `?`
        webPrintln(" # axis:", String(number_axis->get()));
        return Error::Ok;
    }

    // SPIFFS 操作守卫：与预扫描/网页 handler 共用 spiffs_mux，
    // 格式化/查看/列表不再裸碰 SPIFFS 与 core0 并发。
    struct SpiffsGuard {
        bool locked = Web_Server::spiffs_lock();
        ~SpiffsGuard() {
            if (locked) {
                Web_Server::spiffs_unlock();
            }
        }
    };

    static Error SPIFFSSize(char* parameter, AuthenticationLevel auth_level) {  // ESP720
        SpiffsGuard spiffsGuard;
        webPrint(parameter);
        webPrint("SPIFFS  Total:", ESPResponseStream::formatBytes(SPIFFS.totalBytes()));
        webPrintln(" Used:", ESPResponseStream::formatBytes(SPIFFS.usedBytes()));
        return Error::Ok;
    }

    static Error formatSpiffs(char* parameter, AuthenticationLevel auth_level) {  // ESP710
        if (!parameter || strcmp(parameter, "FORMAT") != 0) {
            webPrintln("Parameter must be FORMAT");
            return Error::InvalidValue;
        }
        if (sys.state != State::Idle) {
            // Formatting wipes the web page/font; never while a job runs.
            webPrintln("Busy");
            return Error::IdleError;
        }
        webPrint("Formatting");
        bool formatted;
        {
            // 格式化期间独占 SPIFFS：预扫描落缓存/网页发首页
            // 正读着文件时格式化会让句柄指向已回收的块。
            SpiffsGuard spiffsGuard;
            formatted = SPIFFS.format();
        }
        if (!formatted) {
            webPrintln("...Failed");
            return Error::FsFailedMount;
        }
        // 网页/内置字体/config.yaml 全没了：Flash+字体快照
        // 失效，否则列表继续显示已不存在的文件和 Flash 字体库。
        Web_Server::snapshot_invalidate_flash_all();
        webPrintln("...Done");
        return Error::Ok;
    }

    static Error runLocalFile(char* parameter, AuthenticationLevel auth_level) {  // ESP700
#ifdef ENABLE_SD_CARD
        // SD 脱机书写有 Idle 间隙（非运动行/dwell），只查
        // sys.state 会让整文件执行插进 SD 任务并发碰 gc 状态。
        if (get_sd_state(false) == SDState::BusyPrinting) {
            webPrintln("Busy");
            return Error::IdleError;
        }
#endif
        if (sys.state != State::Idle) {
            webPrintln("Busy");
            return Error::IdleError;
        }
        String path = trim(parameter);
        if (path.length() == 0) {
            return Error::InvalidValue;
        }
        if (path[0] != '/') {
            path = "/" + path;
        }
        File currentfile = SPIFFS.open(path, FILE_READ);
        if (!currentfile || currentfile.isDirectory()) {
            if (currentfile) {
                currentfile.close();
            }
            webPrintln("Error: No such file!");
            return Error::FsFileNotFound;
        }
        // 分块拼行：readStringUntil 对无换行的二进制文件会把整文件
        // 读进 String 爆堆；超 254 字节的行以前静默截断后执行，
        // 半条指令可能做出错误动作，现在明确报错停。
        Error   accumErr = Error::Ok;
        uint8_t client   = (espresponse) ? espresponse->client() : CLIENT_ALL;
        char    line[256];
        int     len = 0;
        uint8_t buf[512];
        bool    stop = false;
        while (!stop) {
            int v = currentfile.read(buf, sizeof(buf));
            if (v < 0) {
                accumErr = Error::FsFailedRead;
                break;
            }
            if (v == 0) {
                break;  // EOF
            }
            for (int i = 0; i < v && !stop; i++) {
                char c = (char)buf[i];
                if (c == '\n' || c == '\r') {
                    if (len > 0) {
                        line[len] = '\0';
                        Error err = execute_line(line, client, auth_level);
                        if (err != Error::Ok) {
                            accumErr = err;
                        }
                        len = 0;
                        COMMANDS::wait(1);
                    }
                } else if (len >= 254) {
                    accumErr = Error::FsFailedRead;
                    stop     = true;
                } else {
                    line[len++] = c;
                }
            }
        }
        if (!stop && len > 0) {
            line[len] = '\0';
            Error err = execute_line(line, client, auth_level);
            if (err != Error::Ok) {
                accumErr = err;
            }
        }
        currentfile.close();
        return accumErr;
    }

    static Error showLocalFile(char* parameter, AuthenticationLevel auth_level) {  // ESP701
        if (sys.state != State::Idle && sys.state != State::Alarm) {
            return Error::IdleError;
        }
        SpiffsGuard spiffsGuard;  // 读期间防 ESP710 格式化抽走文件
        String path = trim(parameter);
        if (path.length() == 0) {
            return Error::InvalidValue;
        }
        if (path[0] != '/') {
            path = "/" + path;
        }
        File currentfile = SPIFFS.open(path, FILE_READ);
        if (!currentfile || currentfile.isDirectory()) {
            if (currentfile) {
                currentfile.close();
            }
            webPrintln("Error: No such file!");
            return Error::FsFileNotFound;
        }
        // 512B 分块输出：旧 readStringUntil 对无换行文件整文件进
        // String（font.bin.gz 之类直接爆堆），且每行多加一个换行。
        char buf[513];
        int  v;
        while ((v = currentfile.read((uint8_t*)buf, 512)) > 0) {
            buf[v] = '\0';
            webPrint(buf);
        }
        webPrintln("");
        currentfile.close();
        return Error::Ok;
    }

#ifdef ENABLE_NOTIFICATIONS
    static Error showSetNotification(char* parameter, AuthenticationLevel auth_level) {  // ESP610
        if (*parameter == '\0') {
            webPrint("", notification_type->getStringValue());
            webPrintln(" ", notification_ts->getStringValue());
            return Error::Ok;
        }
        if (!split_params(parameter)) {
            return Error::InvalidValue;
        }
        // Only set provided keys: missing used to clear T1/T2/TS.
        Error err = Error::Ok;
        if (has_param("type")) err = notification_type->setStringValue(get_param("type", false));
        if (err == Error::Ok && has_param("T1")) err = notification_t1->setStringValue(get_param("T1", false));
        if (err == Error::Ok && has_param("T2")) err = notification_t2->setStringValue(get_param("T2", false));
        if (err == Error::Ok && has_param("TS")) err = notification_ts->setStringValue(get_param("TS", false));
        return err;
    }

    static Error sendMessage(char* parameter, AuthenticationLevel auth_level) {  // ESP600
        if (*parameter == '\0') {
            webPrintln("Invalid message!");
            return Error::InvalidValue;
        }
        if (!notificationsservice.sendMSG("GRBL Notification", parameter)) {
            webPrintln("Cannot send message!");
            return Error::MessageFailed;
        }
        return Error::Ok;
    }
#endif

#ifdef ENABLE_AUTHENTICATION
    static Error setUserPassword(char* parameter, AuthenticationLevel auth_level) {  // ESP555
        if (*parameter == '\0') {
            user_password->setDefault();
            return Error::Ok;
        }
        if (user_password->setStringValue(parameter) != Error::Ok) {
            webPrintln("Invalid Password");
            return Error::InvalidValue;
        }
        return Error::Ok;
    }
#endif

    static Error setSystemMode(char* parameter, AuthenticationLevel auth_level) {  // ESP444
        if (!parameter) {
            return Error::InvalidValue;
        }
        parameter = trim(parameter);
        if (strcasecmp(parameter, "RESTART") != 0) {
            webPrintln("Incorrect command");
            return Error::InvalidValue;
        }
        if (sys.state != State::Idle && sys.state != State::Alarm) {
            // No restart mid-job (Alarm allowed: machine already stopped,
            // restart is a legitimate way out). restart_ESP() is void,
            // so there is no return value to check.
            webPrintln("Busy");
            return Error::IdleError;
        }
        grbl_send(CLIENT_ALL, "[MSG:Restart ongoing]\r\n");
        COMMANDS::restart_ESP();
        return Error::Ok;
    }

    static Error showSysStats(char* parameter, AuthenticationLevel auth_level) {  // ESP420
        webPrintln("Chip ID: ", String((uint16_t)(ESP.getEfuseMac() >> 32)));
        webPrintln("CPU Frequency: ", String(ESP.getCpuFreqMHz()) + "Mhz");
        webPrintln("CPU Temperature: ", String(temperatureRead(), 1) + "C");
        webPrintln("Free memory: ", ESPResponseStream::formatBytes(ESP.getFreeHeap()));
        webPrintln("SDK: ", ESP.getSdkVersion());
        webPrintln("Flash Size: ", ESPResponseStream::formatBytes(ESP.getFlashChipSize()));

        // Round baudRate to nearest 100 because ESP32 can say e.g. 115201
        webPrintln("Baud rate: ", String((Serial.baudRate() / 100) * 100));
        webPrintln("Sleep mode: ", WiFi.getSleep() ? "Modem" : "None");

#ifdef ENABLE_WIFI
        int mode = WiFi.getMode();
        if (mode != WIFI_MODE_NULL) {
            //Is OTA available ?
            size_t flashsize = 0;
            if (esp_ota_get_running_partition()) {
                const esp_partition_t* partition = esp_ota_get_next_update_partition(NULL);
                if (partition) {
                    flashsize = partition->size;
                }
            }
            webPrintln("Available Size for update: ", ESPResponseStream::formatBytes(flashsize));
            webPrintln("Available Size for SPIFFS: ", ESPResponseStream::formatBytes(SPIFFS.totalBytes()));

#    if defined(ENABLE_HTTP)
            webPrintln("Web port: ", String(web_server.port()));
#    endif
#    if defined(ENABLE_TELNET)
            webPrintln("Data port: ", String(telnet_server.port()));
#    endif
            webPrintln("Hostname: ", wifi_config.Hostname());
        }

        webPrint("Current WiFi Mode: ");
        switch (mode) {
            case WIFI_STA:
                print_mac("STA", WiFi.macAddress());

                webPrint("Connected to: ");
                if (WiFi.isConnected()) {  //in theory no need but ...
                    webPrintln(WiFi.SSID());
                    webPrintln("Signal: ", String(wifi_config.getSignal(WiFi.RSSI())) + "%");

                    uint8_t PhyMode;
                    esp_wifi_get_protocol(WIFI_IF_STA, &PhyMode);
                    const char* modeName;
                    switch (PhyMode) {
                        case WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N:
                            modeName = "11n";
                            break;
                        case WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G:
                            modeName = "11g";
                            break;
                        case WIFI_PROTOCOL_11B:
                            modeName = "11b";
                            break;
                        default:
                            modeName = "???";
                    }
                    webPrintln("Phy Mode: ", modeName);

                    webPrintln("Channel: ", String(WiFi.channel()));

                    tcpip_adapter_dhcp_status_t dhcp_status;
                    tcpip_adapter_dhcpc_get_status(TCPIP_ADAPTER_IF_STA, &dhcp_status);
                    webPrintln("IP Mode: ", dhcp_status == TCPIP_ADAPTER_DHCP_STARTED ? "DHCP" : "Static");
                    webPrintln("IP: ", WiFi.localIP());
                    webPrintln("Gateway: ", WiFi.gatewayIP());
                    webPrintln("Mask: ", WiFi.subnetMask());
                    webPrintln("DNS: ", WiFi.dnsIP());

                }  //this is web command so connection => no command
                webPrint("Disabled Mode: ");
                print_mac("AP", WiFi.softAPmacAddress());
                break;
            case WIFI_AP:
                print_mac("AP", WiFi.softAPmacAddress());

                wifi_config_t conf;
                esp_wifi_get_config(WIFI_IF_AP, &conf);
                {  // ssid 定长数组满 32 字节时无结尾 \0，按 ssid_len 有界构造
                    char    ssidBuf[33];
                    uint8_t ssidLen = conf.ap.ssid_len > 32 ? 32 : conf.ap.ssid_len;
                    memcpy(ssidBuf, conf.ap.ssid, ssidLen);
                    ssidBuf[ssidLen] = '\0';
                    webPrintln("SSID: ", ssidBuf);
                }
                webPrintln("Visible: ", (conf.ap.ssid_hidden == 0) ? "Yes" : "No");

                const char* mode;
                switch (conf.ap.authmode) {
                    case WIFI_AUTH_OPEN:
                        mode = "None";
                        break;
                    case WIFI_AUTH_WEP:
                        mode = "WEP";
                        break;
                    case WIFI_AUTH_WPA_PSK:
                        mode = "WPA";
                        break;
                    case WIFI_AUTH_WPA2_PSK:
                        mode = "WPA2";
                        break;
                    default:
                        mode = "WPA/WPA2";
                }

                webPrintln("Authentication: ", mode);
                webPrintln("Max Connections: ", String(conf.ap.max_connection));

                tcpip_adapter_dhcp_status_t dhcp_status;
                tcpip_adapter_dhcps_get_status(TCPIP_ADAPTER_IF_AP, &dhcp_status);
                webPrintln("DHCP Server: ", dhcp_status == TCPIP_ADAPTER_DHCP_STARTED ? "Started" : "Stopped");

                webPrintln("IP: ", WiFi.softAPIP());

                tcpip_adapter_ip_info_t ip_AP;
                tcpip_adapter_get_ip_info(TCPIP_ADAPTER_IF_AP, &ip_AP);
                webPrintln("Gateway: ", IPAddress(ip_AP.gw.addr));
                webPrintln("Mask: ", IPAddress(ip_AP.netmask.addr));

                wifi_sta_list_t          station;
                tcpip_adapter_sta_list_t tcpip_sta_list;
                esp_wifi_ap_get_sta_list(&station);
                tcpip_adapter_get_sta_list(&station, &tcpip_sta_list);
                webPrintln("Connected clients: ", String(station.num));

                {  // 两次查询之间客户端可能增减，取小者防越界读 sta 数组
                    int staCount = station.num < tcpip_sta_list.num ? station.num : tcpip_sta_list.num;
                    for (int i = 0; i < staCount; i++) {
                        webPrint(wifi_config.mac2str(tcpip_sta_list.sta[i].mac));
                        webPrintln(" ", IPAddress(tcpip_sta_list.sta[i].ip.addr));
                    }
                }
                webPrint("Disabled Mode: ");
                print_mac("STA", WiFi.macAddress());
                break;
            case WIFI_AP_STA:  //we should not be in this state but just in case ....
                webPrintln("Mixed");

                print_mac("STA", WiFi.macAddress());
                print_mac("AP", WiFi.softAPmacAddress());
                break;
            default:  //we should not be there if no wifi ....
                webPrintln("Off");
                break;
        }
#endif  // ENABLE_WIFI
#ifdef ENABLE_BLUETOOTH
        webPrint("Current BT Mode: ");
        if (bt_config.Is_BT_on()) {
            webPrintln("On");

            webPrint("BT Name: ");
            webPrint(bt_config.BTname());
            webPrint("(");
            webPrint(bt_config.device_address());
            webPrintln(")");

            webPrint("Status: ");
            if (SerialBT.hasClient()) {
                webPrintln("Connected with ", bt_config._btclient);
            } else {
                webPrintln("Not connected");
            }
        } else {
            webPrintln("Off");
        }
#endif
#ifdef ENABLE_NOTIFICATIONS
        webPrint("Notifications: ");
        webPrint(notificationsservice.started() ? "Enabled" : "Disabled");
        if (notificationsservice.started()) {
            webPrint("(");
            webPrint(notificationsservice.getTypeString());
            webPrint(")");
        }
        webPrintln("");
#endif
        webPrint("FW version: ");
        webPrint(GRBL_VERSION);
        webPrint(" (");
        webPrint(GRBL_VERSION_BUILD);
        webPrint(") (ESP32)");
        webPrintln("");
        return Error::Ok;
    }

#ifdef ENABLE_WIFI
    static Error listAPs(char* parameter, AuthenticationLevel auth_level) {  // ESP410
        JSONencoder j(!espresponse || espresponse->client() != CLIENT_WEBUI);
        j.begin();
        j.begin_array("AP_LIST");
        // An initial async scanNetworks was issued at startup, so there
        // is a good chance that scan information is already available.
        int n = WiFi.scanComplete();
        switch (n) {
            case -2:                      // Scan not triggered
                WiFi.scanNetworks(true);  // Begin async scan
                break;
            case -1:  // Scan in progress
                break;
            default:
                for (int i = 0; i < n; ++i) {
                    j.begin_object();
                    j.member("SSID", WiFi.SSID(i));
                    j.member("SIGNAL", wifi_config.getSignal(WiFi.RSSI(i)));
                    j.member("IS_PROTECTED", WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
                    //            j->member("IS_PROTECTED", WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "0" : "1");
                    j.end_object();
                }
                WiFi.scanDelete();
                // Restart the scan in async mode so new data will be available
                // when we ask again.
                n = WiFi.scanComplete();
                if (n == -2) {
                    WiFi.scanNetworks(true);
                }
                break;
        }
        j.end_array();
        webPrint(j.end());
        if (espresponse && espresponse->client() != CLIENT_WEBUI) {
            espresponse->println("");
        }
        return Error::Ok;
    }
#endif

    static Error setWebSetting(char* parameter, AuthenticationLevel auth_level) {  // ESP401
        // We do not need the "T=" (type) parameter because the
        // Setting objects know their own type
        if (!split_params(parameter)) {
            return Error::InvalidValue;
        }
        if (!has_param("V")) {
            webPrintln("Missing parameter");
            return Error::InvalidValue;  // missing V used to write empty string
        }
        char*       sval = get_param("V", true);
        const char* spos = get_param("P", false);
        if (*spos == '\0') {
            webPrintln("Missing parameter");
            return Error::InvalidValue;
        }
        Error ret = do_command_or_setting(spos, sval, auth_level, espresponse);
        return ret;
    }

    static Error listSettings(char* parameter, AuthenticationLevel auth_level) {  // ESP400
        JSONencoder j(!espresponse || espresponse->client() != CLIENT_WEBUI);
        j.begin();
        j.begin_array("EEPROM");
        for (Setting* js = Setting::List; js; js = js->next()) {
            if (js->getType() == WEBSET) {
                js->addWebui(&j);
            }
        }
        j.end_array();
        webPrint(j.end());
        return Error::Ok;
    }

#ifdef ENABLE_SD_CARD
    static Error openSDFile(char* parameter) {
        if (*parameter == '\0') {
            webPrintln("Missing file name!");
            return Error::InvalidValue;
        }
        String path = trim(parameter);
        if (path.length() == 0) {
            webPrintln("Missing file name!");
            return Error::InvalidValue;
        }
        if (path[0] != '/') {
            path = "/" + path;
        }
        SDState state = get_sd_state(true);
        if (state != SDState::Idle) {
            if (state == SDState::NotPresent) {
                webPrintln("No SD Card");
                return Error::FsFailedMount;
            } else {
                webPrintln("SD Card Busy");
                return Error::FsFailedBusy;
            }
        }
        if (!openFile(SD, path.c_str())) {
            report_status_message(Error::FsFailedRead, (espresponse) ? espresponse->client() : CLIENT_ALL);
            webPrintln("");
            return Error::FsFailedOpenFile;
        }
        return Error::Ok;
    }
    static Error showSDFile(char* parameter, AuthenticationLevel auth_level) {  // ESP221
        if (sys.state != State::Idle && sys.state != State::Alarm) {
            return Error::IdleError;
        }
        Error err;
        if ((err = openSDFile(parameter)) != Error::Ok) {
            return err;
        }
        sd_show_mode = true;  // concurrent ok must not execute viewed lines
        SD_client = (espresponse) ? espresponse->client() : CLIENT_ALL;
        char fileLine[255];
        int  shown = 0;
        while (readFileLine(fileLine, 255)) {
            webPrintln(fileLine);
            if (++shown >= 2000) { webPrintln("[MSG:truncated]"); break; }
            if ((shown & 63) == 0) COMMANDS::wait(1);
        }
        bool readFailed = sd_read_failed();  // closeFile 会清标志，先记下
        webPrintln("");
        closeFile();
        return readFailed ? Error::FsFailedRead : Error::Ok;
    }

    static Error runSDFile(char* parameter, AuthenticationLevel auth_level) {  // ESP220
        Error err;
        if (sys.state == State::Alarm) {
            webPrintln("Alarm");
            return Error::IdleError;
        }
        if (sys.state != State::Idle) {
            webPrintln("Busy");
            return Error::IdleError;
        }
        if ((err = openSDFile(parameter)) != Error::Ok) {
            return err;
        }
        SD_client     = (espresponse) ? espresponse->client() : CLIENT_ALL;
        SD_auth_level = auth_level;
        // 首行也不在这里同步执行：HTTP [ESP220] 在 core0 的
        // clientCheckTask 里直调本函数，首行是 M0/长 G4 时
        // suspend 循环堵死唯一输入任务，~ 和 0x18 全进不来
        // 只能断电；首行是运动行则与 core1 并发碰 gc/planner。
        // 统一置 SD_ready_next 交 core1 Protocol 从首行喂起，
        // 空文件/读错误/首行错误由 Protocol+Report 异步报。
        SD_ready_next = true;
        webPrintln("");
        return Error::Ok;
    }

    static Error deleteSDObject(char* parameter, AuthenticationLevel auth_level) {  // ESP215
        parameter = trim(parameter);
        if (*parameter == '\0') {
            webPrintln("Missing file name!");
            return Error::InvalidValue;
        }
        // 原子 claim 后再碰卡：旧写法只查 Idle 就 open/remove，
        // 查完到删之间网页任务可 claim 上传/解析，两边并发碰卡；
        // 且文件还开着就 remove，FatFs 对打开中的文件删除行为
        // 未定义（常失败或留下损坏目录项）。
        SDState state = get_sd_state(true);
        if (state != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            webPrintln((state == SDState::NotPresent) ? "No SD card" : "Busy");
            return (state == SDState::NotPresent) ? Error::FsFailedMount : Error::FsFailedBusy;
        }
        String path = parameter;
        if (parameter[0] != '/') {
            path = "/" + path;
        }
        // FAT 大小写不敏感，保护判断必须先转小写，
        // 否则 /FONTS/... 能绕过直删字体分片。
        String lower = path;
        lower.toLowerCase();
        if (sd_path_bad(path.c_str()) || lower == "/fonts" || lower == "/gcode" ||
            lower.startsWith("/fonts/") || lower.startsWith("/fontdata")) {
            sd_release_claim(SDState::BusyParsing);
            webPrintln("Protected path");
            return Error::InvalidValue;
        }
        Error  result   = Error::Ok;
        File   file2del = SD.open(path);
        if (!file2del) {
            webPrintln("Cannot stat file!");
            result = Error::FsFileNotFound;
        } else {
            bool isDir = file2del.isDirectory();
            file2del.close();  // 先关再删
            if (path == "/") {
                webPrintln("Cannot delete root");
                result = Error::FsFailedDelDir;
            } else if (isDir) {
                if (!SD.rmdir(path)) {
                    webPrintln("Cannot delete directory! Is directory empty?");
                    result = Error::FsFailedDelDir;
                } else {
                    webPrintln("Directory deleted.");
                }
            } else {
                if (!SD.remove(path)) {
                    webPrintln("Cannot delete file!");
                    result = Error::FsFailedDelFile;
                } else {
                    webPrintln("File deleted.");
                }
            }
        }
        if (result == Error::Ok) {
            sd_space_invalidate();
            // 网页 SD 整树快照失效：旧写法只失效容量，文件
            // 管理列表一直显示已删文件，点运行/查看才报错。
            Web_Server::snapshot_invalidate_sd();
        }
        sd_release_claim(SDState::BusyParsing);
        return result;
    }

    static Error listSDFiles(char* parameter, AuthenticationLevel auth_level) {  // ESP210
        // 同 deleteSDObject：claim 后再列目录/算容量，防与网页
        // 上传/书写并发碰卡（旧写法查完 Idle 就裸用）。
        SDState state = get_sd_state(true);
        if (state != SDState::Idle || !sd_try_claim(SDState::BusyParsing)) {
            if (state == SDState::NotPresent) {
                webPrintln("No SD Card");
                return Error::FsFailedMount;
            } else {
                webPrintln("SD Card Busy");
                return Error::FsFailedBusy;
            }
        }
        webPrintln("");
        listDir(SD, "/", 10, espresponse ? espresponse->client() : CLIENT_ALL);
        uint64_t total = SD.totalBytes();
        uint64_t used  = SD.usedBytes();
        String   ssd   = "[SD Free:" + ESPResponseStream::formatBytes(total > used ? total - used : 0);
        ssd += " Used:" + ESPResponseStream::formatBytes(used);
        ssd += " Total:" + ESPResponseStream::formatBytes(total);
        ssd += "]";
        webPrintln(ssd);
        sd_release_claim(SDState::BusyParsing);  // 保持挂载，不卸载
        return Error::Ok;
    }
#endif

    void listDirLocalFS(fs::FS& fs, const char* dirname, uint8_t levels, uint8_t client) {
        if (levels > 6) {
            levels = 6;  // 每层占目录句柄，深递归会耗尽打开文件数
        }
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
            if (file.isDirectory()) {
                if (levels) {
                    String subdir = file.name();  // 先拷名再关句柄再递归
                    file.close();
                    listDirLocalFS(fs, subdir.c_str(), levels - 1, client);
                } else {
                    file.close();
                }
            } else {
                grbl_sendf(CLIENT_ALL, "[FILE:%s|SIZE:%lu]\r\n", file.name(),
                           (unsigned long)file.size());
                file.close();
            }
            file = root.openNextFile();
        }
        root.close();
    }

    static Error listLocalFiles(char* parameter, AuthenticationLevel auth_level) {  // No ESP command
        SpiffsGuard spiffsGuard;
        webPrintln("");
        listDirLocalFS(SPIFFS, "/", 10, espresponse ? espresponse->client() : CLIENT_ALL);
        size_t totalB = SPIFFS.totalBytes();  // total/used 各扫一遍 SPIFFS，只各查一次
        size_t usedB  = SPIFFS.usedBytes();
        String ssd = "[Local FS Free:" + ESPResponseStream::formatBytes(totalB > usedB ? totalB - usedB : 0);
        ssd += " Used:" + ESPResponseStream::formatBytes(usedB);
        ssd += " Total:" + ESPResponseStream::formatBytes(totalB);
        ssd += "]";
        webPrintln(ssd);
        return Error::Ok;
    }

    static void listDirJSON(fs::FS& fs, const char* dirname, uint8_t levels, JSONencoder* j) {
        File root = fs.open(dirname);
        if (!root || !root.isDirectory()) {
            if (root) {
                root.close();
            }
            return;
        }
        File file = root.openNextFile();
        while (file) {
            String      full     = file.name() ? file.name() : "";
            int         slash    = full.lastIndexOf('/');  // 基名取最后一个 /，旧 strchr 取第一个
            String      tailName = slash >= 0 ? full.substring(slash + 1) : full;
            bool        isDir    = file.isDirectory();
            size_t      fsize    = file.size();
            file.close();  // 递归前关句柄，防深目录耗尽打开文件数
            if (isDir && levels) {
                j->begin_array(tailName.c_str());
                listDirJSON(fs, full.c_str(), levels - 1, j);
                j->end_array();
            } else {
                j->begin_object();
                j->member("name", tailName.c_str());
                j->member("size", fsize);
                j->end_object();
            }
            file = root.openNextFile();
        }
        root.close();
    }

    static Error listLocalFilesJSON(char* parameter, AuthenticationLevel auth_level) {  // No ESP command
        SpiffsGuard spiffsGuard;
        JSONencoder j(!espresponse || espresponse->client() != CLIENT_WEBUI);
        j.begin();
        j.begin_array("files");
        listDirJSON(SPIFFS, "/", 4, &j);
        j.end_array();
        size_t totalB = SPIFFS.totalBytes();
        size_t usedB  = SPIFFS.usedBytes();
        j.member("total", totalB);
        j.member("used", usedB);
        j.member("occupation", String(totalB ? 100 * usedB / totalB : 0));  // SPIFFS 未挂载时除零崩溃
        webPrint(j.end());
        if (espresponse && espresponse->client() != CLIENT_WEBUI) {
            webPrintln("");
        }
        return Error::Ok;
    }

    static Error showSDStatus(char* parameter, AuthenticationLevel auth_level) {  // ESP200
        const char* resp = "No SD card";
#ifdef ENABLE_SD_CARD
        switch (get_sd_state(true)) {
            case SDState::Idle:
                resp = "SD card detected";
                break;
            case SDState::NotPresent:
                resp = "No SD card";
                break;
            default:
                resp = "Busy";
        }
#else
        resp = "SD card not enabled";
#endif
        webPrintln(resp);
        return Error::Ok;
    }

    static Error setRadioState(char* parameter, AuthenticationLevel auth_level) {  // ESP115
        parameter = trim(parameter);
        if (*parameter == '\0') {
            // Display the radio state
            bool on = false;
#if defined(ENABLE_WIFI)
            if (WiFi.getMode() != WIFI_MODE_NULL) {
                on = true;
            }
#endif
#if defined(ENABLE_BLUETOOTH)
            if (bt_config.Is_BT_on()) {
                on = true;
            }
#endif
            webPrintln(on ? "ON" : "OFF");
            return Error::Ok;
        }
        int8_t on = -1;
        if (strcasecmp(parameter, "ON") == 0) {
            on = 1;
        } else if (strcasecmp(parameter, "OFF") == 0) {
            on = 0;
        }
        if (on == -1) {
            webPrintln("only ON or OFF mode supported!");
            return Error::InvalidValue;
        }

#if defined(ENABLE_WIFI)
        // 无线开关延迟到网页任务循环执行（WiFiConfig::handle）：
        // StopWiFi/begin 会 delete 并可能重建 _webserver，在
        // HTTP 处理栈内执行，handler 返回后 WebServer 库继续
        // 用已删对象即 UAF；串口发 ESP115 时则与 core0 正在
        // handleClient 的任务跨核拆台。延迟后本响应能正常
        // 发出，下一轮循环才真切换。BT 模式不走这里。
        if (!on || wifi_radio_mode->get() == ESP_WIFI_AP ||
            wifi_radio_mode->get() == ESP_WIFI_STA) {
            wifi_config.requestRadioState(on == 1);
            webPrintln(on ? "[MSG: Radio restarting]" : "[MSG: Radio is Off]");
            return Error::Ok;
        }
#endif
        //Stop everything
#if defined(ENABLE_WIFI)
        if (WiFi.getMode() != WIFI_MODE_NULL) {
            wifi_config.StopWiFi();
        }
#endif
#if defined(ENABLE_BLUETOOTH)
        if (bt_config.Is_BT_on()) {
            bt_config.end();
        }
#endif
        //if On start proper service
        if (!on) {
            webPrintln("[MSG: Radio is Off]");
            return Error::Ok;
        }
        //On
#ifdef WIFI_OR_BLUETOOTH
        switch (wifi_radio_mode->get()) {
            case ESP_WIFI_AP:
            case ESP_WIFI_STA:
#    if !defined(ENABLE_WIFI)
                webPrintln("WiFi is not enabled!");
                return Error::WifiFailBegin;

#    else
                return wifi_config.begin() ? Error::Ok : Error::WifiFailBegin;
#    endif
            case ESP_BT:
#    if !defined(ENABLE_BLUETOOTH)
                webPrintln("Bluetooth is not enabled!");
                return Error::BtFailBegin;
#    else
                bt_config.begin();
                return Error::Ok;
#    endif
            default:
                webPrintln("[MSG: Radio is Off]");
                return Error::Ok;
        }
#endif
        return Error::Ok;
    }

#ifdef ENABLE_WIFI
    static Error showIP(char* parameter, AuthenticationLevel auth_level) {  // ESP111
        webPrintln(parameter, WiFi.getMode() == WIFI_STA ? WiFi.localIP() : WiFi.softAPIP());
        return Error::Ok;
    }

    static Error showSetStaParams(char* parameter, AuthenticationLevel auth_level) {  // ESP103
        if (*parameter == '\0') {
            webPrint("IP:", wifi_sta_ip->getStringValue());
            webPrint(" GW:", wifi_sta_gateway->getStringValue());
            webPrintln(" MSK:", wifi_sta_netmask->getStringValue());
            return Error::Ok;
        }
        if (!split_params(parameter)) {
            return Error::InvalidValue;
        }
        char* gateway = get_param("GW", false);
        char* netmask = get_param("MSK", false);
        char* ip      = get_param("IP", false);
        if (!*ip || !*netmask || !*gateway) {
            return Error::InvalidValue;  // 缺参先拒，免得 IP 已落盘、MSK 失败成半套配置
        }
        // 三个都先验格式再逐个落盘
        IPAddress probe;
        if (!probe.fromString(ip) || !probe.fromString(netmask) || !probe.fromString(gateway)) {
            return Error::InvalidValue;
        }
        // getStringValue 返回共享静态缓冲，逐个拷出来再取下一个
        String oldIp      = wifi_sta_ip->getStringValue();
        String oldNetmask = wifi_sta_netmask->getStringValue();
        String oldGateway = wifi_sta_gateway->getStringValue();
        Error  err        = wifi_sta_ip->setStringValue(ip);
        if (err == Error::Ok) {
            err = wifi_sta_netmask->setStringValue(netmask);
        }
        if (err == Error::Ok) {
            err = wifi_sta_gateway->setStringValue(gateway);
        }
        if (err != Error::Ok) {
            // 中途 NVS 失败不能留半套静态 IP（新 IP+旧掩码/
            // 网关重启后连不上且无从判断），整套恢复旧值；
            // 恢复本身失败也返回原始错误，不假报成功。
            char buf[16];
            oldGateway.toCharArray(buf, sizeof(buf));
            wifi_sta_gateway->setStringValue(buf);
            oldNetmask.toCharArray(buf, sizeof(buf));
            wifi_sta_netmask->setStringValue(buf);
            oldIp.toCharArray(buf, sizeof(buf));
            wifi_sta_ip->setStringValue(buf);
        }
        return err;
    }
#endif

    static Error showWebHelp(char* parameter, AuthenticationLevel auth_level) {  // ESP0
        webPrintln("Persistent web settings - $name to show, $name=value to set");
        webPrintln("ESPname FullName         Description");
        webPrintln("------- --------         -----------");
        for (Setting* s = Setting::List; s; s = s->next()) {
            if (s->getType() == WEBSET) {
                if (s->getGrblName()) {
                    webPrint(" ", s->getGrblName());
                }
                webPrintSetColumn(8);
                webPrint(s->getName());
                webPrintSetColumn(25);
                webPrintln(s->getDescription());
            }
        }
        webPrintln("");
        webPrintln("Other web commands: $name to show, $name=value to set");
        webPrintln("ESPname FullName         Values");
        webPrintln("------- --------         ------");
        for (Command* cp = Command::List; cp; cp = cp->next()) {
            if (cp->getType() == WEBCMD) {
                if (cp->getGrblName()) {
                    webPrint(" ", cp->getGrblName());
                }
                webPrintSetColumn(8);
                webPrint(cp->getName());
                if (cp->getDescription()) {
                    webPrintSetColumn(25);
                    webPrintln(cp->getDescription());
                } else {
                    webPrintln("");
                }
            }
        }
        return Error::Ok;
    }

    // WEB_COMMON should always be defined.  It is a trick to make the definitions
    // line up while allowing VSCode code folding to work correction.
#define WEB_COMMON

    void make_web_settings() {
        // If authentication enabled, display_settings skips or displays <Authentication Required>
        // RU - need user or admin password to read
        // WU - need user or admin password to set
        // WA - need admin password to set
#ifdef WEB_COMMON
        new WebCommand(NULL, WEBCMD, WG, "ESP800", "Firmware/Info", showFwInfo, anyState);
        new WebCommand(NULL, WEBCMD, WU, "ESP720", "LocalFS/Size", SPIFFSSize);
        new WebCommand("FORMAT", WEBCMD, WA, "ESP710", "LocalFS/Format", formatSpiffs);
        new WebCommand("path", WEBCMD, WU, "ESP701", "LocalFS/Show", showLocalFile);
        new WebCommand("path", WEBCMD, WU, "ESP700", "LocalFS/Run", runLocalFile);
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/List", listLocalFiles);
        new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/ListJSON", listLocalFilesJSON);
#endif
#ifdef ENABLE_NOTIFICATIONS
        new WebCommand(
            "TYPE=NONE|PUSHOVER|EMAIL|LINE T1=token1 T2=token2 TS=settings", WEBCMD, WA, "ESP610", "Notification/Setup", showSetNotification);
        new WebCommand("message", WEBCMD, WU, "ESP600", "Notification/Send", sendMessage);
#endif
#ifdef ENABLE_AUTHENTICATION
        new WebCommand("password", WEBCMD, WA, "ESP555", "WebUI/SetUserPassword", setUserPassword);
#endif
#ifdef WEB_COMMON
        new WebCommand("RESTART", WEBCMD, WA, "ESP444", "System/Control", setSystemMode);
        new WebCommand(NULL, WEBCMD, WU, "ESP420", "System/Stats", showSysStats, anyState);
#endif
#ifdef ENABLE_WIFI
        new WebCommand(NULL, WEBCMD, WU, "ESP410", "WiFi/ListAPs", listAPs);
#endif
#ifdef WEB_COMMON
        new WebCommand("P=position T=type V=value", WEBCMD, WA, "ESP401", "WebUI/Set", setWebSetting);
        new WebCommand(NULL, WEBCMD, WU, "ESP400", "WebUI/List", listSettings, anyState);
#endif
#ifdef ENABLE_SD_CARD
        new WebCommand("path", WEBCMD, WU, "ESP221", "SD/Show", showSDFile);
        new WebCommand("path", WEBCMD, WU, "ESP220", "SD/Run", runSDFile);
        new WebCommand("file_or_directory_path", WEBCMD, WU, "ESP215", "SD/Delete", deleteSDObject);
        new WebCommand(NULL, WEBCMD, WU, "ESP210", "SD/List", listSDFiles);
#endif
#ifdef WEB_COMMON
        new WebCommand(NULL, WEBCMD, WU, "ESP200", "SD/Status", showSDStatus);
        new WebCommand("STA|AP|BT|OFF", WEBCMD, WA, "ESP115", "Radio/State", setRadioState);
#endif
#ifdef ENABLE_WIFI
        new WebCommand(NULL, WEBCMD, WG, "ESP111", "System/IP", showIP);
        new WebCommand("IP=ipaddress MSK=netmask GW=gateway", WEBCMD, WA, "ESP103", "Sta/Setup", showSetStaParams);
#endif
#ifdef WEB_COMMON
        new WebCommand(NULL, WEBCMD, WG, "ESP0", "WebUI/Help", showWebHelp, anyState);
        new WebCommand(NULL, WEBCMD, WG, "ESP", "WebUI/Help", showWebHelp, anyState);
#endif
        // WebUI Settings
        // Standard WEBUI authentication is user+ to get, admin to set unless otherwise specified
#ifdef ENABLE_NOTIFICATIONS
        notification_ts = new StringSetting(
            "Notification Settings", WEBSET, WA, NULL, "Notification/TS", DEFAULT_TOKEN, 0, MAX_NOTIFICATION_SETTING_LENGTH, NULL);
        notification_t2   = new StringSetting("Notification Token 2",
                                            WEBSET,
                                            WA,
                                            NULL,
                                            "Notification/T2",
                                            DEFAULT_TOKEN,
                                            MIN_NOTIFICATION_TOKEN_LENGTH,
                                            MAX_NOTIFICATION_TOKEN_LENGTH,
                                            NULL);
        notification_t1   = new StringSetting("Notification Token 1",
                                            WEBSET,
                                            WA,
                                            NULL,
                                            "Notification/T1",
                                            DEFAULT_TOKEN,
                                            MIN_NOTIFICATION_TOKEN_LENGTH,
                                            MAX_NOTIFICATION_TOKEN_LENGTH,
                                            NULL);
        notification_type = new EnumSetting(
            "Notification type", WEBSET, WA, NULL, "Notification/Type", DEFAULT_NOTIFICATION_TYPE, &notificationOptions, NULL);
#endif
#ifdef ENABLE_AUTHENTICATION
        user_password  = new StringSetting("User password",
                                          WEBSET,
                                          WA,
                                          NULL,
                                          "WebUI/UserPassword",
                                          DEFAULT_USER_PWD,
                                          MIN_LOCAL_PASSWORD_LENGTH,
                                          MAX_LOCAL_PASSWORD_LENGTH,
                                          &COMMANDS::isLocalPasswordValid);
        admin_password = new StringSetting("Admin password",
                                           WEBSET,
                                           WA,
                                           NULL,
                                           "WebUI/AdminPassword",
                                           DEFAULT_ADMIN_PWD,
                                           MIN_LOCAL_PASSWORD_LENGTH,
                                           MAX_LOCAL_PASSWORD_LENGTH,
                                           &COMMANDS::isLocalPasswordValid);
#endif
#ifdef ENABLE_BLUETOOTH
        bt_name = new StringSetting("Bluetooth name",
                                    WEBSET,
                                    WA,
                                    "ESP140",
                                    "Bluetooth/Name",
                                    DEFAULT_BT_NAME,
                                    WebUI::BTConfig::MIN_BTNAME_LENGTH,
                                    WebUI::BTConfig::MAX_BTNAME_LENGTH,
                                    (bool (*)(char*))BTConfig::isBTnameValid);
#endif

#ifdef WIFI_OR_BLUETOOTH
        // user+ to get, admin to set
        wifi_radio_mode = new EnumSetting("Radio mode", WEBSET, WA, "ESP110", "Radio/Mode", DEFAULT_RADIO_MODE, &radioEnabledOptions, NULL);
#endif

#ifdef ENABLE_WIFI
        telnet_port = new IntSetting(
            "Telnet Port", WEBSET, WA, "ESP131", "Telnet/Port", DEFAULT_TELNETSERVER_PORT, MIN_TELNET_PORT, MAX_TELNET_PORT, NULL);
        telnet_enable = new EnumSetting("Telnet Enable", WEBSET, WA, "ESP130", "Telnet/Enable", DEFAULT_TELNET_STATE, &onoffOptions, NULL);
        http_port =
            new IntSetting("HTTP Port", WEBSET, WA, "ESP121", "Http/Port", DEFAULT_WEBSERVER_PORT, MIN_HTTP_PORT, MAX_HTTP_PORT, NULL);
        http_enable   = new EnumSetting("HTTP Enable", WEBSET, WA, "ESP120", "Http/Enable", DEFAULT_HTTP_STATE, &onoffOptions, NULL);
        wifi_hostname = new StringSetting("Hostname",
                                          WEBSET,
                                          WA,
                                          "ESP112",
                                          "System/Hostname",
                                          DEFAULT_HOSTNAME,
                                          MIN_HOSTNAME_LENGTH,
                                          MAX_HOSTNAME_LENGTH,
                                          (bool (*)(char*))WiFiConfig::isHostnameValid);
        wifi_ap_channel =
            new IntSetting("AP Channel", WEBSET, WA, "ESP108", "AP/Channel", DEFAULT_AP_CHANNEL, MIN_CHANNEL, MAX_CHANNEL, NULL);
        wifi_ap_ip = new IPaddrSetting("AP Static IP", WEBSET, WA, "ESP107", "AP/IP", DEFAULT_AP_IP, NULL);
        // no get, admin to set
        wifi_ap_password = new StringSetting("AP Password",
                                             WEBSET,
                                             WA,
                                             "ESP106",
                                             "AP/Password",
                                             DEFAULT_AP_PWD,
                                             MIN_PASSWORD_LENGTH,
                                             MAX_PASSWORD_LENGTH,
                                             (bool (*)(char*))WiFiConfig::isPasswordValid);
        wifi_ap_ssid     = new StringSetting(
            "AP SSID", WEBSET, WA, "ESP105", "AP/SSID", DEFAULT_AP_SSID, MIN_SSID_LENGTH, MAX_SSID_LENGTH, (bool (*)(char*))WiFiConfig::isSSIDValid);
        wifi_sta_netmask = new IPaddrSetting("Station Static Mask", WEBSET, WA, NULL, "Sta/Netmask", DEFAULT_STA_MK, NULL);
        wifi_sta_gateway = new IPaddrSetting("Station Static Gateway", WEBSET, WA, NULL, "Sta/Gateway", DEFAULT_STA_GW, NULL);
        wifi_sta_ip      = new IPaddrSetting("Station Static IP", WEBSET, WA, NULL, "Sta/IP", DEFAULT_STA_IP, NULL);
        wifi_sta_mode = new EnumSetting("Station IP Mode", WEBSET, WA, "ESP102", "Sta/IPMode", DEFAULT_STA_IP_MODE, &staModeOptions, NULL);
        // no get, admin to set
        wifi_sta_password = new StringSetting("Station Password",
                                              WEBSET,
                                              WA,
                                              "ESP101",
                                              "Sta/Password",
                                              DEFAULT_STA_PWD,
                                              MIN_PASSWORD_LENGTH,
                                              MAX_PASSWORD_LENGTH,
                                              (bool (*)(char*))WiFiConfig::isPasswordValid);
        wifi_sta_ssid     = new StringSetting("Station SSID",
                                          WEBSET,
                                          WA,
                                          "ESP100",
                                          "Sta/SSID",
                                          DEFAULT_STA_SSID,
                                          MIN_SSID_LENGTH,
                                          MAX_SSID_LENGTH,
                                          (bool (*)(char*))WiFiConfig::isSSIDValid);
#endif
    }
}
