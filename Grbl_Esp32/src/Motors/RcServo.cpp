/*
    RcServo.cpp

    This allows an RcServo to be used like any other motor. Servos
    do have limitation in travel and speed, so you do need to respect that.

    Part of Grbl_ESP32

    2020 -	Bart Dring

    The servo's travel will be mapped against the axis with $X/MaxTravel

    The rotation can be inverted with by $Stepper/DirInvert

    Homing simply sets the axis Mpos to the endpoint as determined by $Homing/DirInvert

    Calibration is part of the setting (TBD) fixed at 1.00 now

    Grbl_ESP32 is free software: you can redistribute it and/or modify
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

#include "RcServo.h"

namespace Motors {
    RcServo::RcServo(uint8_t axis_index, uint8_t pwm_pin) : Servo(axis_index), _pwm_pin(pwm_pin) {}

    void RcServo::init() {
        // 校准默认值可由机器头文件覆盖（写字机 writing_machine.h
        // 定义 1.5/1.5：Z 方向取反时 Z0=1000us 落笔、Z8=500us
        // 抬笔）。旧写法写死 1.0，机器头里的宏是死代码，舵机
        // 实际走 1000~2000us 与 FluidNC 配置对不上。
#ifndef RC_SERVO_CAL_MIN_DEFAULT
#    define RC_SERVO_CAL_MIN_DEFAULT 1.0
#endif
#ifndef RC_SERVO_CAL_MAX_DEFAULT
#    define RC_SERVO_CAL_MAX_DEFAULT 1.0
#endif
        char* setting_cal_min = (char*)malloc(20);
        char* setting_cal_max = (char*)malloc(20);
        if (!setting_cal_min || !setting_cal_max) {
            // OOM: sprintf into NULL would crash; disable this servo instead.
            free(setting_cal_min);
            free(setting_cal_max);
            _disabled = true;
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "RcServo: out of memory, servo disabled");
            return;
        }
        snprintf(setting_cal_min, 20, "%c/RcServo/Cal/Min", report_get_axis_letter(_axis_index));
        rc_servo_cal_min =
            new (std::nothrow) FloatSetting(EXTENDED, WG, NULL, setting_cal_min, RC_SERVO_CAL_MIN_DEFAULT, 0.5, 2.0);
        snprintf(setting_cal_max, 20, "%c/RcServo/Cal/Max", report_get_axis_letter(_axis_index));
        rc_servo_cal_max =
            new (std::nothrow) FloatSetting(EXTENDED, WG, NULL, setting_cal_max, RC_SERVO_CAL_MAX_DEFAULT, 0.5, 2.0);
        if (!rc_servo_cal_min || !rc_servo_cal_max) {
            _disabled = true;
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "RcServo: out of memory, servo disabled");
            return;
        }

        rc_servo_cal_min->load();
        rc_servo_cal_max->load();

        read_settings();
        _channel_num = sys_get_next_PWM_chan_num();
        if ((int)_channel_num < 0 || (int)_channel_num > 7) {
            // -1 = out of PWM channels; ledcSetup(-1) would corrupt another
            // channel. Disable: no attach, no update task.
            _disabled = true;
            grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "RcServo: no PWM channel, servo disabled");
            return;
        }
        ledcSetup(_channel_num, SERVO_PULSE_FREQ, SERVO_PULSE_RES_BITS);
        ledcAttachPin(_pwm_pin, _channel_num);
        _current_pwm_duty = 0;
        _disabled         = true;
        config_message();
        startUpdateTask();
    }

    void RcServo::config_message() {
        grbl_msg_sendf(CLIENT_SERIAL,
                       MsgLevel::Info,
                       "%s RC Servo Pin:%d Pulse Len(%.0f,%.0f) %s",
                       reportAxisNameMsg(_axis_index, _dual_axis_index),
                       _pwm_pin,
                       _pwm_pulse_min,
                       _pwm_pulse_max,
                       reportAxisLimitsMsg(_axis_index));
    }

    void RcServo::_write_pwm(uint32_t duty) {
        if ((int)_channel_num < 0 || (int)_channel_num > 7) {
            return;  // disabled in init(); set_disable(false) must not revive a bad channel
        }
        // to prevent excessive calls to ledcWrite, make sure duty has changed
        if (duty == _current_pwm_duty) {
            return;
        }

        _current_pwm_duty = duty;
        ledcWrite(_channel_num, duty);
    }

    // sets the PWM to zero. This allows most servos to be manually moved
    void RcServo::set_disable(bool disable) {
        // motors_set_disable 传来的是已按 $4 取反的禁用脚电平，
        // 舵机要的是逻辑值：$4=1 时不还原，书写全程 PWM 被关、
        // 抬落笔失效，idle 时反而上电跳位
        if (step_enable_invert && step_enable_invert->get()) {
            disable = !disable;
        }
        if (!rc_servo_cal_min || !rc_servo_cal_max) {
            _disabled = true;  // init OOM: never revive into read_settings() null deref
            return;
        }
        _disabled = disable;
        if (_disabled) {
            _write_pwm(0);
        }
    }

    // Homing justs sets the new system position and the servo will move there
    bool RcServo::set_homing_mode(bool isHoming) {
        sys_position[_axis_index] =
            axis_settings[_axis_index]->home_mpos->get() * axis_settings[_axis_index]->steps_per_mm->get();  // convert to steps

        set_location();   // force the PWM to update now
        vTaskDelay(pdMS_TO_TICKS(750));  // give time to move (was 750 ticks, tick-rate dependent)
        return false;     // Cannot be homed in the conventional way
    }

    void RcServo::update() { set_location(); }

    void RcServo::set_location() {
        uint32_t servo_pulse_len;
        float    servo_pos, mpos, offset;

        if (_disabled || !rc_servo_cal_min || !rc_servo_cal_max)
            return;

        read_settings();

        mpos = system_convert_axis_steps_to_mpos(sys_position, _axis_index);  // get the axis machine position in mm
        // TBD working in MPos
        offset    = 0;  // gc_state.coord_system[axis_index] + gc_state.coord_offset[axis_index];  // get the current axis work offset
        servo_pos = mpos - offset;  // determine the current work position

        // Map over 0..max_travel directly: limitsMin/MaxPosition depend on
        // the homing-dir mask bit, so clearing $23 Z would flip the range
        // to -8..0 and pin the pen at one endpoint with no warning.
        float travel = axis_settings[_axis_index]->max_travel->get();
        if (!(travel > 0.0f)) {
            travel = 8.0f;
        }
        servo_pulse_len = (uint32_t)mapConstrain(servo_pos, 0.0f, travel, _pwm_pulse_min, _pwm_pulse_max);

        // Final clamp in timer counts, NOT microseconds: SERVO_MIN_PULSE
        // is 1000us in counts (~3276 at 50Hz/16bit), SERVO_MAX_PULSE is
        // 2000us. Clamping to 500..2500 counts capped pen-down at ~763us.
        // Allow 500us..2500us: counts = MIN/2 .. MAX+MIN/2.
        const uint32_t pulse_lo = SERVO_MIN_PULSE / 2;
        const uint32_t pulse_hi = SERVO_MAX_PULSE + SERVO_MIN_PULSE / 2;
        if (servo_pulse_len < pulse_lo) {
            servo_pulse_len = pulse_lo;
        } else if (servo_pulse_len > pulse_hi) {
            servo_pulse_len = pulse_hi;
        }
        _write_pwm(servo_pulse_len);
    }

    void RcServo::read_settings() {
        if (bitnum_istrue(dir_invert_mask->get(), _axis_index)) {
            // swap the pwm values
            _pwm_pulse_min = SERVO_MAX_PULSE * (1.0 + (1.0 - rc_servo_cal_min->get()));
            _pwm_pulse_max = SERVO_MIN_PULSE * (1.0 + (1.0 - rc_servo_cal_max->get()));

        } else {
            _pwm_pulse_min = SERVO_MIN_PULSE * rc_servo_cal_min->get();
            _pwm_pulse_max = SERVO_MAX_PULSE * rc_servo_cal_max->get();
        }
    }
}
