/*
  Serial2Socket.cpp -  serial 2 socket functions class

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

#    include "Serial2Socket.h"
#    include "WebServer.h"
#    include <WebSocketsServer.h>
#    include <WiFi.h>

namespace WebUI {
    Serial_2_Socket Serial2Socket;

    // TX 缓冲双核多写者：core0 网页/预扫描 MSG 与 core1 协议
    // ok/status 同时 write，旧写法无锁，A 算完 space 后 B 先
    // 累加 _TXbufferSize，A 的 memcpy 偏移越过 1200 写穿缓冲
    // （其后紧挨长度字段和 RX 缓冲）。递归锁：write 内调
    // flush/handle_flush。锁在首次使用时建（构造期堆未就绪）；
    // 建锁失败则退回无锁旧行为，不比现在更差。
    static SemaphoreHandle_t tx_mux = nullptr;
    struct TxLock {
        bool locked = false;
        TxLock() {
            // 锁由 attachWS（core0 网页启动、发布 _web_socket 前）
            // 先建好；write 见 _web_socket 非空时锁必已存在，
            // 不存在双核同时首建各拿一把的问题。
            if (!tx_mux) {
                SemaphoreHandle_t cand = xSemaphoreCreateRecursiveMutex();
                static portMUX_TYPE init_mux = portMUX_INITIALIZER_UNLOCKED;
                portENTER_CRITICAL(&init_mux);
                bool won = !tx_mux;
                if (won) tx_mux = cand;
                portEXIT_CRITICAL(&init_mux);
                if (!won && cand) vSemaphoreDelete(cand);
            }
            locked = tx_mux && xSemaphoreTakeRecursive(tx_mux, portMAX_DELAY) == pdTRUE;
        }
        ~TxLock() { if (locked) xSemaphoreGiveRecursive(tx_mux); }
    };

    Serial_2_Socket::Serial_2_Socket() {
        _web_socket   = NULL;
        _TXbufferSize = 0;
        _RXbufferSize = 0;
        _RXbufferpos  = 0;
    }

    void Serial_2_Socket::begin(long speed) {
        _TXbufferSize = 0;
        _RXbufferSize = 0;
        _RXbufferpos  = 0;
    }

    void Serial_2_Socket::end() {
        _TXbufferSize = 0;
        _RXbufferSize = 0;
        _RXbufferpos  = 0;
    }

    long Serial_2_Socket::baudRate() { return 0; }

    bool Serial_2_Socket::attachWS(WebSocketsServer* web_socket) {
        TxLock lock;
        if (web_socket) {
            _web_socket   = web_socket;
            _TXbufferSize = 0;
            return true;
        }
        return false;
    }

    bool Serial_2_Socket::detachWS() {
        TxLock lock;
        _web_socket   = NULL;
        _TXbufferSize = 0;  // 残留文本别等下次 attach 才清
        return true;
    }

    Serial_2_Socket::operator bool() const { return true; }

    // RX 环形缓冲：push 在 core0（网页/WS）、read/available 在
    // core1（协议循环），_RXbufferSize 读-改-写无锁会丢更新，
    // 协议多读一个陈旧字节进指令流。临界区只包 ≤256B 拷贝。
    static portMUX_TYPE rx_mux = portMUX_INITIALIZER_UNLOCKED;

    int Serial_2_Socket::available() {
        portENTER_CRITICAL(&rx_mux);
        int n = _RXbufferSize;
        portEXIT_CRITICAL(&rx_mux);
        return n;
    }

    size_t Serial_2_Socket::write(uint8_t c) {
        if (!_web_socket) {
            return 0;
        }
        write(&c, 1);
        return 1;
    }

    size_t Serial_2_Socket::write(const uint8_t* buffer, size_t size) {
        size_t total = size;
        if ((buffer == NULL) || (!_web_socket)) {
            if (buffer == NULL) {
                log_i("[SOCKET]No buffer");
            }
            if (!_web_socket) {
                log_i("[SOCKET]No socket");
            }
            return 0;
        }
        TxLock lock;
        if (!_web_socket) return 0;  // 等锁期间被 detach
        if (_TXbufferSize > TXBUFFERSIZE) _TXbufferSize = TXBUFFERSIZE;  // 防 space 下溢

#    if defined(ENABLE_SERIAL2SOCKET_OUT)
        if (_TXbufferSize == 0) {
            _lastflush = millis();
        }

        // 分片填：单条文本可超过 TXBUFFERSIZE（grbl_sendf
        // 长 MSG/设置行），旧写法 flush 后整段 memcpy 式
        // 逐字节写入 1200 字节缓冲，超长部分直接写穿
        // _TXbufferSize/_RXbuffer，静态区损坏。
        while (size > 0) {
            size_t space = TXBUFFERSIZE - _TXbufferSize;
            size_t chunk = size < space ? size : space;
            memcpy(_TXbuffer + _TXbufferSize, buffer, chunk);
            _TXbufferSize += chunk;
            buffer += chunk;
            size -= chunk;
            if (_TXbufferSize >= TXBUFFERSIZE) {
                flush();
                if (_TXbufferSize >= TXBUFFERSIZE) {
                    // socket 已 detach、flush 排不掉：丢弃
                    // 余下文本，不能原地自旋堵死调用任务。
                    _TXbufferSize = 0;
                    break;
                }
            }
        }
        log_i("[SOCKET]buffer size %d", _TXbufferSize);
        handle_flush();
#    endif
        return total;  // 旧写法 size 已被循环耗到 0，恒返回 0
    }

    int Serial_2_Socket::peek(void) {
        portENTER_CRITICAL(&rx_mux);
        int v = _RXbufferSize > 0 ? _RXbuffer[_RXbufferpos] : -1;
        portEXIT_CRITICAL(&rx_mux);
        return v;
    }

    bool Serial_2_Socket::push(const char* data) {
#    if defined(ENABLE_SERIAL2SOCKET_IN)
        int data_size = strlen(data);
        portENTER_CRITICAL(&rx_mux);
        if ((data_size + _RXbufferSize) <= RXBUFFERSIZE) {
            int current = _RXbufferpos + _RXbufferSize;
            if (current > RXBUFFERSIZE) {
                current = current - RXBUFFERSIZE;
            }

            for (int i = 0; i < data_size; i++) {
                if (current > (RXBUFFERSIZE - 1)) {
                    current = 0;
                }
                _RXbuffer[current] = data[i];
                current++;
            }

            _RXbufferSize += data_size;
            portEXIT_CRITICAL(&rx_mux);
            return true;
        }
        portEXIT_CRITICAL(&rx_mux);
        return false;
#    else
        return true;
#    endif
    }

    int Serial_2_Socket::read(void) {
        portENTER_CRITICAL(&rx_mux);
        int v = -1;
        if (_RXbufferSize > 0) {
            v = _RXbuffer[_RXbufferpos];
            _RXbufferpos++;
            if (_RXbufferpos > (RXBUFFERSIZE - 1)) {
                _RXbufferpos = 0;
            }
            _RXbufferSize--;
        }
        portEXIT_CRITICAL(&rx_mux);
        return v;
    }

    void Serial_2_Socket::handle_flush() {
        TxLock lock;
        if (_TXbufferSize > 0 && ((_TXbufferSize >= TXBUFFERSIZE) || ((millis() - _lastflush) > FLUSHTIMEOUT))) {
            log_i("[SOCKET]need flush, buffer size %d", _TXbufferSize);
            flush();
        }
    }
    void Serial_2_Socket::flush(void) {
        TxLock lock;
        if (_TXbufferSize > TXBUFFERSIZE) _TXbufferSize = TXBUFFERSIZE;  // 兜底钳制，防越界读
        // detachWS 后 handle_flush 仍可能被周期调用，
        // _web_socket 为空时 broadcastBIN 是空指针解引用。
        if (_TXbufferSize > 0 && _web_socket) {
            log_i("[SOCKET]flush data, buffer size %d", _TXbufferSize);
            _web_socket->broadcastBIN(_TXbuffer, _TXbufferSize);

            //refresh timout
            _lastflush = millis();

            //reset buffer
            _TXbufferSize = 0;
        }
    }

    Serial_2_Socket::~Serial_2_Socket() {
        if (_web_socket) {
            detachWS();
        }
        _TXbufferSize = 0;
        _RXbufferSize = 0;
        _RXbufferpos  = 0;
    }
}
#endif  // ENABLE_WIFI
