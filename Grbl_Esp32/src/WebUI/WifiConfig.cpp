/*
  WifiConfig.cpp -  wifi functions class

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

#ifdef ENABLE_WIFI

#    include <WiFi.h>
#    include <esp_wifi.h>
#    include <ESPmDNS.h>
#    include <FS.h>
#    include <SPIFFS.h>
#    include <cstring>
#    include "WifiServices.h"

namespace WebUI {
    WiFiConfig wifi_config;

    String WiFiConfig::_hostname          = "";
    bool   WiFiConfig::_events_registered = false;

    WiFiConfig::WiFiConfig() {}

    //just simple helper to convert mac address to string
    char* WiFiConfig::mac2str(uint8_t mac[8]) {
        static char macstr[18];
        if (0 > sprintf(macstr, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5])) {
            strcpy(macstr, "00:00:00:00:00:00");
        }
        return macstr;
    }

    const char* WiFiConfig::info() {
        static String result;
        String        tmp;
        result = "[MSG:";

        if ((WiFi.getMode() == WIFI_MODE_STA) || (WiFi.getMode() == WIFI_MODE_APSTA)) {
            result += "Mode=STA:SSID=";
            result += WiFi.SSID();
            result += ":Status=";
            result += (WiFi.status() == WL_CONNECTED) ? "Connected" : "Not connected";
            result += ":IP=";
            result += WiFi.localIP().toString();
            result += ":MAC=";
            tmp = WiFi.macAddress();
            tmp.replace(":", "-");
            result += tmp;
        }

        if ((WiFi.getMode() == WIFI_MODE_AP) || (WiFi.getMode() == WIFI_MODE_APSTA)) {
            if (WiFi.getMode() == WIFI_MODE_APSTA) {
                result += "]\r\n[MSG:";
            }
            result += "Mode=AP:SSID=";
            wifi_config_t conf;
            esp_wifi_get_config(WIFI_IF_AP, &conf);
            // ssid 是定长 33 字节数组，32 字节满长时不保证有
            // 结尾 \0，按 ssid_len 有界构造，旧写法当 C 字符串
            // 读会越界读到相邻字段。
            char ssidBuf[33];
            uint8_t ssidLen = conf.ap.ssid_len > 32 ? 32 : conf.ap.ssid_len;
            memcpy(ssidBuf, conf.ap.ssid, ssidLen);
            ssidBuf[ssidLen] = '\0';
            result += ssidBuf;
            result += ":IP=";
            result += WiFi.softAPIP().toString();
            result += ":MAC=";
            tmp = WiFi.softAPmacAddress();
            tmp.replace(":", "-");
            result += tmp;
        }
        if (WiFi.getMode() == WIFI_MODE_NULL) {
            result += "No Wifi";
        }
        result += "]\r\n";
        return result.c_str();
    }

    /**
     * Helper to convert  IP string to int
     */

    uint32_t WiFiConfig::IP_int_from_string(String& s) {
        uint32_t  ip_int = 0;
        IPAddress ipaddr;
        if (ipaddr.fromString(s)) {
            ip_int = ipaddr;
        }
        return ip_int;
    }

    /**
     * Helper to convert int to IP string
     */

    String WiFiConfig::IP_string_from_int(uint32_t ip_int) {
        IPAddress ipaddr(ip_int);
        return ipaddr.toString();
    }

    /**
     * Check if Hostname string is valid
     */

    bool WiFiConfig::isHostnameValid(const char* hostname) {
        //limited size
        if (!hostname) {
            return true;
        }
        // length is checked automatically by string setting
        //only letter and digit；(unsigned char) 防 UTF-8 字节
        //以负数传给 isdigit/isalpha（未定义行为）
        for (const char* p = hostname; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (!(isdigit(c) || isalpha(c) || c == '-')) {
                return false;
            }
        }
        return true;
    }

    /**
     * Check if SSID string is valid
     */

    bool WiFiConfig::isSSIDValid(const char* ssid) {
        //limited size
        //char c;
        // length is checked automatically by string setting
        //only printable
        if (!ssid) {
            return true;
        }
        for (size_t i = 0, n = strlen(ssid); i < n; i++) {
            uint8_t c = (uint8_t)ssid[i];
            // SSID 是字节串（最长 32 字节），中文路由器/热点名
            // 是 UTF-8 多字节。旧 isPrintable 对 >=0x80 全拒，
            // 中文 SSID 根本存不进去。只拒控制字符和 DEL，
            // >=0x80 的 UTF-8 字节放行（长度由 StringSetting
            // 按字节数校验，32 字节上限与 802.11 一致）。
            if (c < 0x20 || c == 0x7f) {
                return false;
            }
        }
        return true;
    }

    /**
     * Check if password string is valid
     */

    bool WiFiConfig::isPasswordValid(const char* password) {
        if (!password) {
            return true;
        }
        if (strlen(password) == 0) {
            return true;  //open network
        }
        // 长度由 StringSetting(8..64) 校验；控制字符存进去
        // 只会让 STA/AP 永远连不上/起不来，提前拒。
        for (const char* p = password; *p; p++) {
            uint8_t c = (uint8_t)*p;
            if (c < 0x20 || c == 0x7f) {
                return false;
            }
        }

        // Limited size. Length is checked automatically by string setting

        return true;
    }

    /**
     * Check if IP string is valid
     */
    bool WiFiConfig::isValidIP(const char* string) {
        IPAddress ip;
        return ip.fromString(string);
    }

    /**
     * WiFi events
     * SYSTEM_EVENT_WIFI_READY               < ESP32 WiFi ready
     * SYSTEM_EVENT_SCAN_DONE                < ESP32 finish scanning AP
     * SYSTEM_EVENT_STA_START                < ESP32 station start
     * SYSTEM_EVENT_STA_STOP                 < ESP32 station stop
     * SYSTEM_EVENT_STA_CONNECTED            < ESP32 station connected to AP
     * SYSTEM_EVENT_STA_DISCONNECTED         < ESP32 station disconnected from AP
     * SYSTEM_EVENT_STA_AUTHMODE_CHANGE      < the auth mode of AP connected by ESP32 station changed
     * SYSTEM_EVENT_STA_GOT_IP               < ESP32 station got IP from connected AP
     * SYSTEM_EVENT_STA_LOST_IP              < ESP32 station lost IP and the IP is reset to 0
     * SYSTEM_EVENT_STA_WPS_ER_SUCCESS       < ESP32 station wps succeeds in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_FAILED        < ESP32 station wps fails in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_TIMEOUT       < ESP32 station wps timeout in enrollee mode
     * SYSTEM_EVENT_STA_WPS_ER_PIN           < ESP32 station wps pin code in enrollee mode
     * SYSTEM_EVENT_AP_START                 < ESP32 soft-AP start
     * SYSTEM_EVENT_AP_STOP                  < ESP32 soft-AP stop
     * SYSTEM_EVENT_AP_STACONNECTED          < a station connected to ESP32 soft-AP
     * SYSTEM_EVENT_AP_STADISCONNECTED       < a station disconnected from ESP32 soft-AP
     * SYSTEM_EVENT_AP_PROBEREQRECVED        < Receive probe request packet in soft-AP interface
     * SYSTEM_EVENT_GOT_IP6                  < ESP32 station or ap or ethernet interface v6IP addr is preferred
     * SYSTEM_EVENT_ETH_START                < ESP32 ethernet start
     * SYSTEM_EVENT_ETH_STOP                 < ESP32 ethernet stop
     * SYSTEM_EVENT_ETH_CONNECTED            < ESP32 ethernet phy link up
     * SYSTEM_EVENT_ETH_DISCONNECTED         < ESP32 ethernet phy link down
     * SYSTEM_EVENT_ETH_GOT_IP               < ESP32 ethernet got IP from connected AP
     * SYSTEM_EVENT_MAX
     */

    void WiFiConfig::WiFiEvent(WiFiEvent_t event) {
        switch (event) {
            case SYSTEM_EVENT_STA_GOT_IP:
                grbl_sendf(CLIENT_ALL, "[MSG:Connected with %s]\r\n", WiFi.localIP().toString().c_str());
                break;
            case SYSTEM_EVENT_STA_DISCONNECTED:
                grbl_send(CLIENT_ALL, "[MSG:Disconnected]\r\n");
                break;
            case SYSTEM_EVENT_AP_STACONNECTED:
                grbl_send(CLIENT_ALL, "[MSG:AP client connected]\r\n");
                break;
            case SYSTEM_EVENT_AP_STADISCONNECTED:
                // 串口留痕：热点掉线时能区分是客户端主动断开
                // 还是固件重启（重启会有完整启动日志）。
                grbl_send(CLIENT_ALL, "[MSG:AP client disconnected]\r\n");
                break;
            default:
                break;
        }
    }

    /*
     * Get WiFi signal strength
     */
    int32_t WiFiConfig::getSignal(int32_t RSSI) {
        if (RSSI <= -100) {
            return 0;
        }
        if (RSSI >= -50) {
            return 100;
        }
        return 2 * (RSSI + 100);
    }

    /*
     * Connect client to AP
     */

    bool WiFiConfig::ConnectSTA2AP() {
        String      msg, msg_out;
        uint8_t     count  = 0;
        uint8_t     dot    = 0;
        uint8_t     failStreak = 0;
        wl_status_t status = WiFi.status();
        while (status != WL_CONNECTED && count < 40) {
            // 明确失败（找不到 SSID/连接被拒）连续约 5 秒就放弃
            // 回 AP 兜底：旧代码不管什么状态都等满 40*500ms=20s，
            // 路由器改名/密码错误时每次开机热点晚 20 秒才出现，
            // 用户以为机器死了。刚开机路由器未就绪时 5 秒也足够
            // 让它广播，之后回 AP 仍可改配置再重启重试。
            if (status == WL_NO_SSID_AVAIL || status == WL_CONNECT_FAILED) {
                if (++failStreak >= 10) {
                    break;
                }
            } else {
                failStreak = 0;
            }
            switch (status) {
                case WL_NO_SSID_AVAIL:
                    msg = "No SSID";
                    break;
                case WL_CONNECT_FAILED:
                    msg = "Connection failed";
                    break;
                case WL_CONNECTED:
                    break;
                default:
                    if ((dot > 3) || (dot == 0)) {
                        dot     = 0;
                        msg_out = "Connecting";
                    }
                    msg_out += ".";
                    msg = msg_out;
                    dot++;
                    break;
            }
            grbl_sendf(CLIENT_ALL, "[MSG:%s]\r\n", msg.c_str());
            COMMANDS::wait(500);
            count++;
            status = WiFi.status();
        }
        return status == WL_CONNECTED;
    }

    /*
     * Start client mode (Station)
     */

    bool WiFiConfig::StartSTA() {
        //stop active service
        wifi_services.end();
        //Sanity check
        if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.disconnect();
        }
        if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.softAPdisconnect();
        }
        WiFi.enableAP(false);
        WiFi.mode(WIFI_STA);
        //Get parameters for STA
        String h = wifi_hostname->get();
        WiFi.setHostname(h.c_str());
        //SSID
        String SSID = wifi_sta_ssid->get();
        if (SSID.length() == 0) {
            SSID = DEFAULT_STA_SSID;
        }
        //password
        String  password = wifi_sta_password->get();
        int8_t  IP_mode  = wifi_sta_mode->get();
        int32_t IP       = wifi_sta_ip->get();
        int32_t GW       = wifi_sta_gateway->get();
        int32_t MK       = wifi_sta_netmask->get();
        //if not DHCP
        if (IP_mode != DHCP_MODE) {
            IPAddress ip(IP), mask(MK), gateway(GW);
            if ((uint32_t)ip == 0 || (uint32_t)mask == 0) {
                // 静态 IP 没填（0.0.0.0）时 WiFi.config 会把接口
                // 配成不可用且不报错，表现为连上路由器却没 IP。
                // 回落 DHCP 至少能拿到地址。
                grbl_send(CLIENT_ALL, "[MSG:STA static IP invalid, using DHCP]\r\n");
                WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
            } else {
                WiFi.config(ip, gateway, mask);
            }
        }
        if (WiFi.begin(SSID.c_str(), (password.length() > 0) ? password.c_str() : NULL)) {
            grbl_send(CLIENT_ALL, "\n[MSG:Client Started]\r\n");
            grbl_sendf(CLIENT_ALL, "[MSG:Connecting %s]\r\n", SSID.c_str());
            return ConnectSTA2AP();
        } else {
            grbl_send(CLIENT_ALL, "[MSG:Starting client failed]\r\n");
            return false;
        }
    }

    /**
     * Setup and start Access point
     */

    bool WiFiConfig::StartAP() {
        //stop active services
        wifi_services.end();
        //Sanity check
        if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.disconnect();
        }
        if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.softAPdisconnect();
        }
        // 信道自动选择：默认信道 1 在宿舍/教学楼通常最挤，
        // 同频干扰表现为电脑连热点频繁掉线。配置为默认值 1
        // 时先扫一遍周边 AP，在 1/6/11 三个互不重叠信道里
        // 选干扰最小的；用户用 ESP108 明确设了其他信道则
        // 尊重设置不扫描。扫描约 2 秒，只在开机/重启时发生。
        int8_t configuredChannel = wifi_ap_channel->get();
        int8_t channel           = configuredChannel;
        if (channel == 0 || channel == DEFAULT_AP_CHANNEL) {
            WiFi.mode(WIFI_STA);
            int16_t found = WiFi.scanNetworks(false, false, false, 150);
            if (found > 0) {
                const int8_t candidates[3] = { 1, 6, 11 };
                int32_t      bestScore     = INT32_MAX;
                for (int c = 0; c < 3; c++) {
                    int32_t score = 0;
                    for (int i = 0; i < found; i++) {
                        int dist = abs((int)WiFi.channel(i) - (int)candidates[c]);
                        if (dist < 5) {
                            // RSSI -100..-30 映射强度 0..70，
                            // 距离越近权重越大（重叠信道干扰）
                            int32_t strength = WiFi.RSSI(i) + 100;
                            if (strength > 0) {
                                score += strength * (5 - dist);
                            }
                        }
                    }
                    if (score < bestScore) {
                        bestScore = score;
                        channel   = candidates[c];
                    }
                }
                grbl_sendf(CLIENT_ALL, "[MSG:AP channel auto-selected %d]\r\n", (int)channel);
            } else {
                channel = DEFAULT_AP_CHANNEL;
            }
            WiFi.scanDelete();
        }
        WiFi.enableSTA(false);
        WiFi.mode(WIFI_AP);
        //Get parameters for AP
        //SSID
        String SSID = wifi_ap_ssid->get();
        if (SSID.length() == 0) {
            SSID = DEFAULT_AP_SSID;
        }

        String password = wifi_ap_password->get();

        int32_t   IP = wifi_ap_ip->get();
        IPAddress ip(IP);
        if ((uint32_t)ip == 0) {
            ip.fromString(DEFAULT_AP_IP);  // 0.0.0.0 配 AP 会让热点无地址
        }
        IPAddress mask;
        mask.fromString(DEFAULT_AP_MK);
        //Set static IP
        if (!WiFi.softAPConfig(ip, ip, mask)) {
            grbl_send(CLIENT_ALL, "[MSG:AP IP config failed, using default]\r\n");
            ip.fromString(DEFAULT_AP_IP);
            WiFi.softAPConfig(ip, ip, mask);
        }
        if (password.length() > 0 && password.length() < 8) {
            // WPA 密码至少 8 位，1-7 位 softAP 直接失败、热点
            // 起不来且无兜底（旧数据/直写 NVS 可能造成）。降级
            // 为开放热点保证能连上改配置，并明确打日志。
            grbl_send(CLIENT_ALL, "[MSG:AP password too short, starting open AP]\r\n");
            password = "";
        }
        //Start AP（最大连接数 IDF3.2 上限就是 4，显式传满）
        if (WiFi.softAP(SSID.c_str(), (password.length() > 0) ? password.c_str() : NULL, channel, 0, 4)) {
            // 回读后明确设 WPA2（IDF3.2 的 AP 配置无
            // pairwise_cipher 字段，WPA2 即 AES/CCMP）、
            // beacon 100ms、最大连接 4 再写回，确保不是
            // WPA/WPA2 混合模式（Windows 对混合模式易掉线）。
            // 此时还没有客户端连入，AP 内部重启无影响。
            wifi_config_t conf;
            if (esp_wifi_get_config(WIFI_IF_AP, &conf) == ESP_OK) {
                conf.ap.max_connection  = 4;
                conf.ap.beacon_interval = 100;
                if (password.length() > 0) {
                    conf.ap.authmode = WIFI_AUTH_WPA2_PSK;
                }
                esp_wifi_set_config(WIFI_IF_AP, &conf);
            }
            // 关 WiFi 休眠：AP 不省电，beacon/响应不迟到；
            // 带宽锁 HT20，避免 HT40 占两个信道加重干扰；
            // 功率 17dBm（默认 19.5）：近距离足够，减小发射
            // 电流尖峰对 5V 供电的冲击和发热，掉线更少。
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
            WiFi.setTxPower(WIFI_POWER_17dBm);
            // DHCP 租期默认约 2 小时，续租失败/冲突时电脑会
            // 掉线重连。延长到 24 小时（单位分钟），一次
            // 书写任务内不会触发续租。须停 dhcps 改选项再启。
            tcpip_adapter_dhcps_stop(TCPIP_ADAPTER_IF_AP);
            uint32_t leaseMinutes = 24 * 60;
            tcpip_adapter_dhcps_option(TCPIP_ADAPTER_OP_SET, TCPIP_ADAPTER_IP_ADDRESS_LEASE_TIME, &leaseMinutes, sizeof(leaseMinutes));
            tcpip_adapter_dhcps_start(TCPIP_ADAPTER_IF_AP);
            grbl_sendf(CLIENT_ALL,
                       "\n[MSG:Local access point %s started, %s, channel %d]\r\n",
                       SSID.c_str(),
                       WiFi.softAPIP().toString().c_str(),
                       (int)channel);
            return true;
        } else {
            grbl_send(CLIENT_ALL, "[MSG:Starting AP failed]\r\n");
            return false;
        }
    }

    /**
     * Stop WiFi
     */

    void WiFiConfig::StopWiFi() {
        //Sanity check
        if ((WiFi.getMode() == WIFI_STA) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.disconnect(true);
        }
        if ((WiFi.getMode() == WIFI_AP) || (WiFi.getMode() == WIFI_AP_STA)) {
            WiFi.softAPdisconnect(true);
        }
        wifi_services.end();
        WiFi.enableSTA(false);
        WiFi.enableAP(false);
        WiFi.mode(WIFI_OFF);
        grbl_send(CLIENT_ALL, "\n[MSG:WiFi Off]\r\n");
    }

    /**
     * begin WiFi setup
     */
    void WiFiConfig::begin() {
        //stop active services
        wifi_services.end();
        //setup events
        if (!_events_registered) {
            //cumulative function and no remove so only do once
            WiFi.onEvent(WiFiConfig::WiFiEvent);
            _events_registered = true;
        }
        //Get hostname
        _hostname       = wifi_hostname->get();
        int8_t wifiMode = wifi_radio_mode->get();
        if (wifiMode == ESP_WIFI_AP) {
            StartAP();
            //start services
            wifi_services.begin();
        } else if (wifiMode == ESP_WIFI_STA) {
            if (!StartSTA()) {
                grbl_sendf(CLIENT_ALL, "[MSG:Cannot connect to %s]\r\n", wifi_sta_ssid->get());
                StartAP();
            }
            //start services
            wifi_services.begin();
        } else {
            WiFi.mode(WIFI_OFF);
        }
    }

    /**
     * End WiFi
     */
    void WiFiConfig::end() { StopWiFi(); }

    /**
     * Reset ESP
     */
    void WiFiConfig::reset_settings() {
        // 只重置带描述的 Web 设置（WiFi/HTTP/主机名等），不动
        // 机器运动参数。setDefault 现在内部 commit 落盘
        // （见 Settings.cpp），重启后不会恢复旧值。
        for (Setting* s = Setting::List; s; s = s->next()) {
            if (s->getDescription()) {
                s->setDefault();
            }
        }
        grbl_send(CLIENT_ALL, "[MSG:WiFi reset done]\r\n");
    }
    bool WiFiConfig::Is_WiFi_on() { return !(WiFi.getMode() == WIFI_MODE_NULL); }

    /**
     * Handle not critical actions that must be done in sync environement
     */
    void WiFiConfig::handle() {
        //Services
        COMMANDS::wait(0);
        wifi_services.handle();
    }

    WiFiConfig::~WiFiConfig() { end(); }
}
#endif  // ENABLE_WIFI
