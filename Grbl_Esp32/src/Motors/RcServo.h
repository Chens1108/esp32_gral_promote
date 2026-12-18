#pragma once

/*
    RcServo.h

    Part of Grbl_ESP32

    2020 -	Bart Dring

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

#include "Motor.h"

#include "Servo.h"
#include "RcServoSettings.h"

namespace Motors {
    class RcServo : public Servo {
    public:
        RcServo(uint8_t axis_index, uint8_t pwm_pin);

        // Overrides for inherited methods
        void init() override;
        void read_settings() override;
        bool set_homing_mode(bool isHoming) override;
        void set_disable(bool disable) override;
        void update() override;

        void _write_pwm(uint32_t duty);
        

    protected:
        void config_message() override;

        void set_location();

        uint8_t  _pwm_pin;
        // 类内初始值：init() 里 malloc 失败早退时这些成员
        // 否则是堆垃圾，set_disable/_write_pwm 的守卫读垃圾
        // 指针/通道号，可能 ledcWrite 到别人的通道。
        uint8_t  _channel_num      = 0xFF;
        uint32_t _current_pwm_duty = 0;

        float _homing_position = 0;

        float _pwm_pulse_min = 0;
        float _pwm_pulse_max = 0;

        bool _disabled = true;

        FloatSetting* rc_servo_cal_min = nullptr;
        FloatSetting* rc_servo_cal_max = nullptr;
        };
}
