/*
  System.cpp - Header for system level commands and real-time processes
  Part of Grbl
  Copyright (c) 2014-2016 Sungeun K. Jeon for Gnea Research LLC

	2018 -	Bart Dring This file was modified for use on the ESP32
					CPU. Do not use this with Grbl for atMega328P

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

#include "Grbl.h"
#include "Config.h"

// Declare system global variable structure
system_t               sys;
int32_t                sys_position[MAX_N_AXIS];        // Real-time machine (aka home) position vector in steps.
int32_t                sys_probe_position[MAX_N_AXIS];  // Last probe position in machine coordinates and steps.
volatile Probe         sys_probe_state;                 // Probing state value.  Used to coordinate the probing cycle with stepper ISR.
volatile ExecState     sys_rt_exec_state;  // Global realtime executor bitflag variable for state management. See EXEC bitmasks.
volatile bool          sys_rt_reset_req;   // 单字节 store 原子，不被其它标志的清位覆盖
volatile ExecAlarm     sys_rt_exec_alarm;  // Global realtime executor bitflag variable for setting various alarms.
volatile ExecAccessory sys_rt_exec_accessory_override;  // Global realtime executor bitflag variable for spindle/coolant overrides.
volatile bool          cycle_stop;                      // For state transitions, instead of bitflag
volatile void*         sys_pl_data_inflight;  // holds a plan_line_data_t while cartesian_to_motors has taken ownership of a line motion
#ifdef DEBUG
volatile bool sys_rt_exec_debug;
#endif
volatile Percent sys_rt_f_override;  // Global realtime executor feedrate override percentage
volatile Percent sys_rt_r_override;  // Global realtime executor rapid override percentage
volatile Percent sys_rt_s_override;  // Global realtime executor spindle override percentage

UserOutput::AnalogOutput*  myAnalogOutputs[MaxUserDigitalPin];
UserOutput::DigitalOutput* myDigitalOutputs[MaxUserDigitalPin];

xQueueHandle control_sw_queue;    // used by control switch debouncing
bool         debouncing = false;  // debouncing in process

void system_ini() {  // Renamed from system_init() due to conflict with esp32 files
    // setup control inputs

#ifdef CONTROL_SAFETY_DOOR_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Door switch on pin %s", pinName(CONTROL_SAFETY_DOOR_PIN).c_str());
    pinMode(CONTROL_SAFETY_DOOR_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(CONTROL_SAFETY_DOOR_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef CONTROL_RESET_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Reset switch on pin %s", pinName(CONTROL_RESET_PIN).c_str());
    pinMode(CONTROL_RESET_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(CONTROL_RESET_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef CONTROL_FEED_HOLD_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Hold switch on pin %s", pinName(CONTROL_FEED_HOLD_PIN).c_str());
    pinMode(CONTROL_FEED_HOLD_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(CONTROL_FEED_HOLD_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef CONTROL_CYCLE_START_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Start switch on pin %s", pinName(CONTROL_CYCLE_START_PIN).c_str());
    pinMode(CONTROL_CYCLE_START_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(CONTROL_CYCLE_START_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef MACRO_BUTTON_0_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro Pin 0 %s", pinName(MACRO_BUTTON_0_PIN).c_str());
    pinMode(MACRO_BUTTON_0_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(MACRO_BUTTON_0_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef MACRO_BUTTON_1_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro Pin 1 %s", pinName(MACRO_BUTTON_1_PIN).c_str());
    pinMode(MACRO_BUTTON_1_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(MACRO_BUTTON_1_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef MACRO_BUTTON_2_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro Pin 2 %s", pinName(MACRO_BUTTON_2_PIN).c_str());
    pinMode(MACRO_BUTTON_2_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(MACRO_BUTTON_2_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef MACRO_BUTTON_3_PIN
    grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro Pin 3 %s", pinName(MACRO_BUTTON_3_PIN).c_str());
    pinMode(MACRO_BUTTON_3_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(MACRO_BUTTON_3_PIN), isr_control_inputs, CHANGE);
#endif
#ifdef ENABLE_CONTROL_SW_DEBOUNCE
    // setup task used for debouncing
    control_sw_queue = xQueueCreate(10, sizeof(int));
    xTaskCreate(controlCheckTask,
                "controlCheckTask",
                3096,
                NULL,
                5,  // priority
                NULL);
#endif

    // SD 卡改走 IDF sdmmc 驱动（SDCard.cpp），挂载时自己初始化
    // HSPI 总线和引脚矩阵；这里不再用 Arduino 全局 SPI(VSPI) 占
    // 同样四个脚，避免两个 SPI host 抢引脚矩阵。

    // Setup M62,M63,M64,M65 pins
    myDigitalOutputs[0] = new UserOutput::DigitalOutput(0, USER_DIGITAL_PIN_0);
    myDigitalOutputs[1] = new UserOutput::DigitalOutput(1, USER_DIGITAL_PIN_1);
    myDigitalOutputs[2] = new UserOutput::DigitalOutput(2, USER_DIGITAL_PIN_2);
    myDigitalOutputs[3] = new UserOutput::DigitalOutput(3, USER_DIGITAL_PIN_3);

#ifdef USER_OUTPUTS_START_HIGH
    // Machine config asks for user outputs high at startup
    // (mirrors the FluidNC startup_line M62 P0..P5 behaviour;
    // these pins may gate driver/peripheral power or enables).
    for (int i = 0; i < MaxUserDigitalPin; i++) {
        myDigitalOutputs[i]->set_level(true);
    }
#    ifdef USER_EXTRA_OUTPUT_PIN_0
    pinMode(USER_EXTRA_OUTPUT_PIN_0, OUTPUT);
    digitalWrite(USER_EXTRA_OUTPUT_PIN_0, HIGH);
#    endif
#    ifdef USER_EXTRA_OUTPUT_PIN_1
    pinMode(USER_EXTRA_OUTPUT_PIN_1, OUTPUT);
    digitalWrite(USER_EXTRA_OUTPUT_PIN_1, HIGH);
#    endif
#endif

#ifdef ENABLE_SD_CARD
    // SD 开机后台挂载：必须在 user_outputs 置高之后（其中可能
    // 有 SD 模块的供电/使能）。任务内部延时等电源稳定再挂，
    // 用户打开网页时卡通常已挂好，不用在请求里现挂现等。
    sd_start_boot_mount();
#endif

    // Setup M67 Pins
    myAnalogOutputs[0] = new UserOutput::AnalogOutput(0, USER_ANALOG_PIN_0, USER_ANALOG_PIN_0_FREQ);
    myAnalogOutputs[1] = new UserOutput::AnalogOutput(1, USER_ANALOG_PIN_1, USER_ANALOG_PIN_1_FREQ);
    myAnalogOutputs[2] = new UserOutput::AnalogOutput(2, USER_ANALOG_PIN_2, USER_ANALOG_PIN_2_FREQ);
    myAnalogOutputs[3] = new UserOutput::AnalogOutput(3, USER_ANALOG_PIN_3, USER_ANALOG_PIN_3_FREQ);
}

#ifdef ENABLE_CONTROL_SW_DEBOUNCE
// this is the debounce task
void controlCheckTask(void* pvParameters) {
    while (true) {
        int evt;
        xQueueReceive(control_sw_queue, &evt, portMAX_DELAY);  // block until receive queue
        vTaskDelay(CONTROL_SW_DEBOUNCE_PERIOD);                // delay a while
        ControlPins pins = system_control_get_state();
        if (pins.value) {
            system_exec_control_pin(pins);
        }
        debouncing = false;

        static UBaseType_t uxHighWaterMark = 0;
#    ifdef DEBUG_TASK_STACK
        reportTaskStackSize(uxHighWaterMark);
#    endif
    }
}
#endif

void IRAM_ATTR isr_control_inputs() {
#ifdef ENABLE_CONTROL_SW_DEBOUNCE
    // we will start a task that will recheck the switches after a small delay
    int evt = 0;  // 旧代码未初始化就入队（值本身不用，但读未初始化内存是 UB）
    if (!debouncing) {  // prevent resending until debounce is done
        debouncing = true;
        xQueueSendFromISR(control_sw_queue, &evt, NULL);
    }
#else
    ControlPins pins = system_control_get_state();
    system_exec_control_pin(pins);
#endif
}

// Returns if safety door is ajar(T) or closed(F), based on pin state.
uint8_t system_check_safety_door_ajar() {
#ifdef ENABLE_SAFETY_DOOR_INPUT_PIN
    return system_control_get_state().bit.safetyDoor;
#else
    return false;  // Input pin not enabled, so just return that it's closed.
#endif
}

void system_flag_wco_change() {
#ifdef FORCE_BUFFER_SYNC_DURING_WCO_CHANGE
    protocol_buffer_synchronize();
#endif
    sys.report_wco_counter = 0;
}

float system_convert_axis_steps_to_mpos(int32_t* steps, uint8_t idx) {
    if (!steps || idx >= MAX_N_AXIS || !axis_settings[idx]) {
        return 0.0f;
    }
    float steps_per_mm = axis_settings[idx]->steps_per_mm->get();
    if (!(steps_per_mm > 0.0f)) {
        return 0.0f;  // 步数/mm 为 0/NaN 时不返回 inf 坐标
    }
    return steps[idx] / steps_per_mm;
}

// Returns machine position of axis 'idx'. Must be sent a 'step' array.
// NOTE: If motor steps and machine position are not in the same coordinate frame, this function
//   serves as a central place to compute the transformation.
void system_convert_array_steps_to_mpos(float* position, int32_t* steps) {
    auto n_axis = number_axis->get();
    if (n_axis > MAX_N_AXIS) {
        n_axis = MAX_N_AXIS;  // VLA 长度钳制，防设置异常时栈溢出
    }
    if (n_axis < 1) {
        n_axis = 1;
    }
    float motors[n_axis];
    for (int idx = 0; idx < n_axis; idx++) {
        float spm    = axis_settings[idx] ? axis_settings[idx]->steps_per_mm->get() : 0.0f;
        motors[idx]  = (spm > 0.0f) ? (float)steps[idx] / spm : 0.0f;
    }
    motors_to_cartesian(position, motors, n_axis);
}
float* system_get_mpos() {
    static float position[MAX_N_AXIS];
    system_convert_array_steps_to_mpos(position, sys_position);
    return position;
};

// Returns control pin state as a uint8 bitfield. Each bit indicates the input pin state, where
// triggered is 1 and not triggered is 0. Invert mask is applied. Bitfield organization is
// defined by the ControlPin in System.h.
ControlPins system_control_get_state() {
    ControlPins defined_pins;
    defined_pins.value = 0;

    ControlPins pin_states;
    pin_states.value = 0;

#ifdef CONTROL_SAFETY_DOOR_PIN
    defined_pins.bit.safetyDoor = true;
    if (digitalRead(CONTROL_SAFETY_DOOR_PIN)) {
        pin_states.bit.safetyDoor = true;
    }
#endif
#ifdef CONTROL_RESET_PIN
    defined_pins.bit.reset = true;
    if (digitalRead(CONTROL_RESET_PIN)) {
        pin_states.bit.reset = true;
    }
#endif
#ifdef CONTROL_FEED_HOLD_PIN
    defined_pins.bit.feedHold = true;
    if (digitalRead(CONTROL_FEED_HOLD_PIN)) {
        pin_states.bit.feedHold = true;
    }
#endif
#ifdef CONTROL_CYCLE_START_PIN
    defined_pins.bit.cycleStart = true;
    if (digitalRead(CONTROL_CYCLE_START_PIN)) {
        pin_states.bit.cycleStart = true;
    }
#endif
#ifdef MACRO_BUTTON_0_PIN
    defined_pins.bit.macro0 = true;
    if (digitalRead(MACRO_BUTTON_0_PIN)) {
        pin_states.bit.macro0 = true;
    }
#endif
#ifdef MACRO_BUTTON_1_PIN
    defined_pins.bit.macro1 = true;
    if (digitalRead(MACRO_BUTTON_1_PIN)) {
        pin_states.bit.macro1 = true;
    }
#endif
#ifdef MACRO_BUTTON_2_PIN
    defined_pins.bit.macro2 = true;
    if (digitalRead(MACRO_BUTTON_2_PIN)) {
        pin_states.bit.macro2 = true;
    }
#endif
#ifdef MACRO_BUTTON_3_PIN
    defined_pins.bit.macro3 = true;
    if (digitalRead(MACRO_BUTTON_3_PIN)) {
        pin_states.bit.macro3 = true;
    }
#endif
#ifdef INVERT_CONTROL_PIN_MASK
    pin_states.value ^= (INVERT_CONTROL_PIN_MASK & defined_pins.value);
#endif
    return pin_states;
}

// execute the function of the control pin
void system_exec_control_pin(ControlPins pins) {
    if (pins.bit.reset) {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Reset via control pin");
        mc_reset();
    } else if (pins.bit.cycleStart) {
        sys_rt_exec_state.bit.cycleStart = true;
    } else if (pins.bit.feedHold) {
        sys_rt_exec_state.bit.feedHold = true;
    } else if (pins.bit.safetyDoor) {
        sys_rt_exec_state.bit.safetyDoor = true;
    } else if (pins.bit.macro0) {
        user_defined_macro(0);  // function must be implemented by user
    } else if (pins.bit.macro1) {
        user_defined_macro(1);  // function must be implemented by user
    } else if (pins.bit.macro2) {
        user_defined_macro(2);  // function must be implemented by user
    } else if (pins.bit.macro3) {
        user_defined_macro(3);  // function must be implemented by user
    }
}

void sys_digital_all_off() {
    // mc_reset() 调用本函数。定义了 USER_OUTPUTS_START_HIGH 的机器
    // （写字机：6 个 user_outputs 可能给驱动/外设供电或使能，启动
    // 全置高），reset 时不能把前 4 个拉低又不恢复，否则软复位/
    // 报警后驱动可能断电、且与后 2 个 extra 引脚行为不一致。
    // 这类机器 reset 后恢复启动电平（全高）；其他机器保持全低。
#ifdef USER_OUTPUTS_START_HIGH
    for (uint8_t io_num = 0; io_num < MaxUserDigitalPin; io_num++) {
        if (myDigitalOutputs[io_num]) {  // system_ini 前被 reset 调用时为空指针
            myDigitalOutputs[io_num]->set_level(HIGH);
        }
    }
#    ifdef USER_EXTRA_OUTPUT_PIN_0
    digitalWrite(USER_EXTRA_OUTPUT_PIN_0, HIGH);
#    endif
#    ifdef USER_EXTRA_OUTPUT_PIN_1
    digitalWrite(USER_EXTRA_OUTPUT_PIN_1, HIGH);
#    endif
#else
    for (uint8_t io_num = 0; io_num < MaxUserDigitalPin; io_num++) {
        if (myDigitalOutputs[io_num]) {
            myDigitalOutputs[io_num]->set_level(LOW);
        }
    }
#endif
}

// io_num is the virtual digital pin#
bool sys_set_digital(uint8_t io_num, bool turnOn) {
    if (io_num >= MaxUserDigitalPin || !myDigitalOutputs[io_num]) {
        return false;  // 越界 io_num 不能索引数组外指针
    }
    return myDigitalOutputs[io_num]->set_level(turnOn);
}

// Turn off all analog outputs
void sys_analog_all_off() {
    for (uint8_t io_num = 0; io_num < MaxUserDigitalPin; io_num++) {
        if (myAnalogOutputs[io_num]) {
            myAnalogOutputs[io_num]->set_level(0);
        }
    }
}

// io_num is the virtual analog pin#
bool sys_set_analog(uint8_t io_num, float percent) {
    if (io_num >= MaxUserDigitalPin || !myAnalogOutputs[io_num]) {
        return false;  // 越界 io_num 不能索引数组外指针
    }
    if (!(percent >= 0.0f)) {
        percent = 0.0f;  // 负数/NaN 钳到 0，防转 uint32 回绕成满量程
    } else if (percent > 100.0f) {
        percent = 100.0f;
    }
    auto     analog    = myAnalogOutputs[io_num];
    if (analog->denominator() == 0) {
        return false;
    }
    uint32_t numerator = percent / 100.0 * analog->denominator();
    return analog->set_level(numerator);
}

/*
    This returns an unused pwm channel.
    The 8 channels share 4 timers, so pairs 0,1 & 2,3 , etc
    have to be the same frequency. The spindle always uses channel 0
    so we start counting from 2.

    There are still possible issues if requested channels use different frequencies
    TODO: Make this more robust.
*/
int8_t sys_get_next_PWM_chan_num() {
    static uint8_t       next_PWM_chan_num = 2;  // start at 2 to avoid spindle
    static portMUX_TYPE  pwm_mux           = portMUX_INITIALIZER_UNLOCKED;
    int8_t               chan              = -1;
    portENTER_CRITICAL(&pwm_mux);  // 双核同时申请不能拿到同一通道
    if (next_PWM_chan_num < 8) {   // 7 is the max PWM channel number
        chan = next_PWM_chan_num++;
    }
    portEXIT_CRITICAL(&pwm_mux);
    if (chan >= 0) {
        return chan;
    } else {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "Error: out of PWM channels");
        return -1;
    }
}

/*
		Calculate the highest precision of a PWM based on the frequency in bits

		80,000,000 / freq = period
		determine the highest precision where (1 << precision) < period
	*/
uint8_t sys_calc_pwm_precision(uint32_t freq) {
    if (freq == 0) {
        return 0;  // 除零保护
    }
    uint8_t precision = 0;

    // increase the precision (bits) until it exceeds allow by frequency the max or is 16
    while (precision < 16 && (1 << precision) < (uint32_t)(80000000 / freq)) {  // TODO is there a named value for the 80MHz?
        precision++;
    }

    return precision ? precision - 1 : 0;
}
void __attribute__((weak)) user_defined_macro(uint8_t index) {
    // must be in Idle
    if (sys.state != State::Idle) {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro button only permitted in idle");
        return;
    }

    String user_macro;
    char   line[255];
    switch (index) {
        case 0:
            user_macro = user_macro0->get();
            break;
        case 1:
            user_macro = user_macro1->get();
            break;
        case 2:
            user_macro = user_macro2->get();
            break;
        case 3:
            user_macro = user_macro3->get();
            break;
        default:
            return;
    }

    if (user_macro == "") {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Info, "Macro User/Macro%d empty", index);
        return;
    }

    user_macro.replace('&', '\n');
    // 预留 1 字节给结尾 \r：旧写法 toCharArray(255) 填满时
    // strcat 会写到 line[255] 越界一字节。
    user_macro.toCharArray(line, 254, 0);
    strcat(line, "\r");
    WebUI::inputBuffer.push(line);
}
