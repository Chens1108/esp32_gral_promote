#include "Grbl.h"
#include "WebUI/JSONEncoder.h"
#include <map>
#include <nvs.h>
#include <errno.h>

bool anyState() {
    return false;
}
bool idleOrJog() {
    return sys.state != State::Idle && sys.state != State::Jog;
}
bool idleOrAlarm() {
    return sys.state != State::Idle && sys.state != State::Alarm;
}
bool notCycleOrHold() {
    return sys.state == State::Cycle || sys.state == State::Hold;  // 原 && 恒假，Cycle/Hold 中也能列设置刷屏
}

Word::Word(type_t type, permissions_t permissions, const char* description, const char* grblName, const char* fullName) :
    _description(description), _grblName(grblName), _fullName(fullName), _type(type), _permissions(permissions) {}

Command* Command::List = NULL;

Command::Command(
    const char* description, type_t type, permissions_t permissions, const char* grblName, const char* fullName, bool (*cmdChecker)()) :
    Word(type, permissions, description, grblName, fullName),
    _cmdChecker(cmdChecker) {
    link = List;
    List = this;
}

Setting* Setting::List = NULL;

Setting::Setting(
    const char* description, type_t type, permissions_t permissions, const char* grblName, const char* fullName, bool (*checker)(char*)) :
    Word(type, permissions, description, grblName, fullName),
    _checker(checker) {
    link = List;
    List = this;

    // NVS keys are limited to 15 characters, so if the setting name is longer
    // than that, we derive a 15-character name from a hash function
    size_t len = strlen(fullName);
    if (len <= 15) {
        _keyName = _fullName;
    } else {
        // This is Donald Knuth's hash function from Vol 3, chapter 6.4
        char*    hashName = (char*)malloc(16);
        if (!hashName) {  // 分配失败不能 sprintf 空指针；退回全名（NVS 可能拒，至少不崩）
            _keyName = _fullName;
            return;
        }
        uint32_t hash     = len;
        for (const char* s = fullName; *s; s++) {
            hash = ((hash << 5) ^ (hash >> 27)) ^ (*s);
        }
        sprintf(hashName, "%.7s%08x", fullName, hash);
        _keyName = hashName;
    }
}

Error Setting::check(char* s) {
    if (sys.state != State::Idle && sys.state != State::Alarm) {
        return Error::IdleError;
    }
    if (!_checker) {
        return Error::Ok;
    }
    return _checker(s) ? Error::Ok : Error::InvalidValue;
}

nvs_handle Setting::_handle = 0;

// 所有 Setting 写入必须 commit：旧代码全文件只有 nvs_set_*/
// nvs_erase_key 暂存、从不 nvs_commit，ESP-IDF 不保证未 commit
// 的写入在重启/掉电后落 Flash。表现为 WiFi 模式/SSID、$$ 参数
// 改完重启丢失（偶尔被无关的 commit 顺带刷盘才显得能存）。
// 现在每个 setter/setDefault 写完立即 commit，失败报
// Error::NvsSetFailed 而不是假报成功。值未变时不写不 commit，
// 开机 config.yaml 重复应用不会反复刷 Flash。
static bool setting_commit_ok() {
    return nvs_commit(Setting::_handle) == ESP_OK;
}

void Setting::init() {
    if (!_handle) {
        if (esp_err_t err = nvs_open("Grbl_ESP32", NVS_READWRITE, &_handle)) {
            grbl_sendf(CLIENT_SERIAL, "nvs_open failed with error %d\r\n", err);
        }
    }
}

IntSetting::IntSetting(const char*   description,
                       type_t        type,
                       permissions_t permissions,
                       const char*   grblName,
                       const char*   name,
                       int32_t       defVal,
                       int32_t       minVal,
                       int32_t       maxVal,
                       bool (*checker)(char*) = NULL,
                       bool currentIsNvm) :
    Setting(description, type, permissions, grblName, name, checker),
    _defaultValue(defVal), _currentValue(defVal), _minValue(minVal), _maxValue(maxVal), _currentIsNvm(currentIsNvm) {
    _storedValue = std::numeric_limits<int32_t>::min();
}

void IntSetting::load() {
    esp_err_t err = nvs_get_i32(_handle, _keyName, &_storedValue);
    if (err || _storedValue < _minValue || _storedValue > _maxValue) {
        // NVS 里是越界值（损坏/旧版本遗留）时回落默认，
        // 不能把越界端口/通道之类直接用起来。
        _storedValue  = std::numeric_limits<int32_t>::min();
        _currentValue = _defaultValue;
    } else {
        _currentValue = _storedValue;
    }
}

void IntSetting::setDefault() {
    if (_currentIsNvm) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = std::numeric_limits<int32_t>::min();
        setting_commit_ok();
    } else {
        _currentValue = _defaultValue;
        if (_storedValue != _currentValue) {
            nvs_erase_key(_handle, _keyName);
            // 擦键后必须同步 _storedValue：旧代码不同步，之后
            // 再设回擦键前的值时误判"已存储"跳过写入，重启丢失。
            _storedValue = _currentValue;
            setting_commit_ok();
        }
    }
}

Error IntSetting::setStringValue(char* s) {
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    char* endptr;
    errno                = 0;
    long parsed          = strtol(s, &endptr, 10);
    if (errno == ERANGE || endptr == s || *endptr != '\0') {
        return Error::BadNumberFormat;
    }
    if (parsed < _minValue || parsed > _maxValue) {
        return Error::NumberRange;
    }
    int32_t convertedValue = (int32_t)parsed;
    int32_t prevCurrent    = _currentValue;
    int32_t prevStored     = _storedValue;

    // If we don't see the NVM state, we have to make this the live value:
    if (!_currentIsNvm) {
        _currentValue = convertedValue;
    }

    if (_storedValue != convertedValue) {
        if (convertedValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _currentIsNvm ? std::numeric_limits<int32_t>::min() : convertedValue;
        } else {
            if (nvs_set_i32(_handle, _keyName, convertedValue)) {
                _currentValue = prevCurrent;  // 写失败不假装已生效，重试同值也不能被"已存储"跳过
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = convertedValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

const char* IntSetting::getDefaultString() {
    static char strval[32];
    sprintf(strval, "%d", _defaultValue);
    return strval;
}

const char* IntSetting::getStringValue() {
    static char strval[32];

    int currentSettingValue;
    if (_currentIsNvm) {
        if (std::numeric_limits<int32_t>::min() == _storedValue) {
            currentSettingValue = _defaultValue;
        } else {
            currentSettingValue = _storedValue;
        }
    } else {
        currentSettingValue = get();
    }

    sprintf(strval, "%d", currentSettingValue);
    return strval;
}

void IntSetting::addWebui(WebUI::JSONencoder* j) {
    if (getDescription()) {
        j->begin_webui(getName(), getDescription(), "I", getStringValue(), _minValue, _maxValue);
        j->end_object();
    }
}

AxisMaskSetting::AxisMaskSetting(const char*   description,
                                 type_t        type,
                                 permissions_t permissions,
                                 const char*   grblName,
                                 const char*   name,
                                 int32_t       defVal,
                                 bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker),
    _defaultValue(defVal), _currentValue(defVal), _storedValue(-1) {}

void AxisMaskSetting::load() {
    esp_err_t err = nvs_get_i32(_handle, _keyName, &_storedValue);
    if (err || _storedValue < 0 || _storedValue >= (1 << MAX_N_AXIS)) {
        _storedValue  = -1;  // 越界掩码（NVS 损坏）回落默认，防方向/回零掩码乱位
        _currentValue = _defaultValue;
    } else {
        _currentValue = _storedValue;
    }
}

void AxisMaskSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

Error AxisMaskSetting::setStringValue(char* s) {
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    int32_t convertedValue;
    char*   endptr;
    if (*s == '\0') {
        convertedValue = 0;
    } else {
        errno          = 0;
        long parsed    = strtol(s, &endptr, 10);
        if (errno == ERANGE) {
            return Error::BadNumberFormat;
        }
        convertedValue = (int32_t)parsed;
        if (endptr == s || *endptr != '\0') {
            // Try to convert as an axis list
            convertedValue = 0;
            auto axisNames = String("XYZABC");
            while (*s) {
                int index = axisNames.indexOf(toupper(*s++));
                if (index < 0) {
                    return Error::BadNumberFormat;
                }
                convertedValue |= bit(index);
            }
        }
    }
    if (convertedValue < 0 || convertedValue >= (1 << MAX_N_AXIS)) {
        return Error::NumberRange;  // 负数/超轴数掩码以前直接落盘
    }
    int32_t prevCurrent = _currentValue;
    int32_t prevStored  = _storedValue;
    _currentValue       = convertedValue;
    if (_storedValue != _currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _currentValue;
        } else {
            if (nvs_set_i32(_handle, _keyName, _currentValue)) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

const char* AxisMaskSetting::getCompatibleValue() {
    static char strval[32];
    sprintf(strval, "%d", get());
    return strval;
}

static char* maskToString(uint32_t mask, char* strval) {
    char* s = strval;
    for (int i = 0; i < MAX_N_AXIS; i++) {
        if (mask & bit(i)) {
            *s++ = "XYZABC"[i];
        }
    }
    *s = '\0';
    return strval;
}

const char* AxisMaskSetting::getDefaultString() {
    static char strval[32];
    return maskToString(_defaultValue, strval);
}

const char* AxisMaskSetting::getStringValue() {
    static char strval[32];
    return maskToString(get(), strval);
}

void AxisMaskSetting::addWebui(WebUI::JSONencoder* j) {
    if (getDescription()) {
        j->begin_webui(getName(), getDescription(), "I", getStringValue(), 0, (1 << MAX_N_AXIS) - 1);
        j->end_object();
    }
}

FloatSetting::FloatSetting(const char*   description,
                           type_t        type,
                           permissions_t permissions,
                           const char*   grblName,
                           const char*   name,
                           float         defVal,
                           float         minVal,
                           float         maxVal,
                           bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker),
    _defaultValue(defVal), _currentValue(defVal), _storedValue(defVal), _minValue(minVal), _maxValue(maxVal) {}

void FloatSetting::load() {
    union {
        int32_t ival;
        float   fval;
    } v;
    if (nvs_get_i32(_handle, _keyName, &v.ival) || !(v.fval >= _minValue) || v.fval > _maxValue) {
        // 旧代码 load 不给 _storedValue 赋值（未初始化内存），
        // 之后 setter 拿它比较决定是否写 NVS，运气不好就跳过
        // 写入。NaN/越界（NVS 损坏）也回落默认。
        _currentValue = _defaultValue;
        _storedValue  = _defaultValue;
    } else {
        _currentValue = v.fval;
        _storedValue  = v.fval;
    }
}

void FloatSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

Error FloatSetting::setStringValue(char* s) {
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }

    float   convertedValue;
    size_t  len    = strlen(s);  // uint8_t 时 >255 字符长度回绕，可能误判格式正确
    uint8_t retlen = 0;
    if (!read_float(s, &retlen, &convertedValue) || retlen != len) {
        return Error::BadNumberFormat;
    }
    if (!(convertedValue >= _minValue) || convertedValue > _maxValue) {
        return Error::NumberRange;  // !(>=) 同时挡 NaN
    }
    float prevCurrent = _currentValue;
    float prevStored  = _storedValue;
    _currentValue     = convertedValue;
    if (_storedValue != _currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _currentValue;
        } else {
            union {
                int32_t ival;
                float   fval;
            } v;
            v.fval = _currentValue;
            if (nvs_set_i32(_handle, _keyName, v.ival)) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

const char* FloatSetting::getDefaultString() {
    static char strval[32];
    (void)sprintf(strval, "%.3f", _defaultValue);
    return strval;
}

const char* FloatSetting::getStringValue() {
    static char strval[32];
    (void)sprintf(strval, "%.3f", get());
#if 0
    // With the goal of representing both large and small floating point
    // numbers compactly while showing clearly that the are floating point,
    // remove trailing zeros leaving at least one post-decimal digit.
    // The loop is guaranteed to terminate because the string contains
    // a decimal point which is not a '0'.
    for (char *p = strval + strlen(strval) - 1; *p == '0'; --p) {
        if (*(p-1) != '.' && *(p-1) != ',') {
            *p = '\0';
        }
    }
#endif
    return strval;
}

StringSetting::StringSetting(const char*   description,
                             type_t        type,
                             permissions_t permissions,
                             const char*   grblName,
                             const char*   name,
                             const char*   defVal,
                             int           min,
                             int           max,
                             bool (*checker)(char*)) :
    Setting(description, type, permissions, grblName, name, checker) {
    _defaultValue = defVal;
    _currentValue = defVal;
    _minLength    = min;
    _maxLength    = max;
};

void StringSetting::load() {
    size_t    len = 0;
    esp_err_t err = nvs_get_str(_handle, _keyName, NULL, &len);
    if (err) {
        _storedValue  = _defaultValue;
        _currentValue = _defaultValue;
        return;
    }
    if (len == 0 || len > 256 || (_maxLength > 0 && len - 1 > (size_t)_maxLength)) {
        // 长度异常（NVS 损坏）不能拿去开 VLA 栈缓冲
        _storedValue  = _defaultValue;
        _currentValue = _defaultValue;
        return;
    }
    char buf[len];
    err = nvs_get_str(_handle, _keyName, buf, &len);
    if (err) {
        _storedValue  = _defaultValue;
        _currentValue = _defaultValue;
        return;
    }
    _storedValue  = String(buf);
    _currentValue = _storedValue;
}

void StringSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

Error StringSetting::setStringValue(char* s) {
    if (!s) {
        return Error::InvalidValue;  // strlen(NULL) below would crash
    }
    // min/max 独立生效：旧写法任一为 0 就全不查，超长 SSID/密码能落盘
    if ((_minLength > 0 && (int)strlen(s) < _minLength) ||
        (_maxLength > 0 && (int)strlen(s) > _maxLength)) {
        return Error::BadNumberFormat;
    }
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    String prevCurrent = _currentValue;
    String prevStored  = _storedValue;
    _currentValue      = s;
    if (_storedValue != _currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _defaultValue;
        } else {
            if (nvs_set_str(_handle, _keyName, _currentValue.c_str())) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

static bool isPassword(bool (*_checker)(char*)) {
#ifdef ENABLE_WIFI
    if (_checker == (bool (*)(char*))WebUI::WiFiConfig::isPasswordValid) {
        return true;
    }
#endif
    return _checker == (bool (*)(char*))WebUI::COMMANDS::isLocalPasswordValid;
}

const char* StringSetting::getDefaultString() {
    // If the string is a password do not display it
    return (_checker && isPassword(_checker)) ? "******" : _defaultValue.c_str();
}
const char* StringSetting::getStringValue() {
    return (_checker && isPassword(_checker)) ? "******" : get();
}

void StringSetting::addWebui(WebUI::JSONencoder* j) {
    if (!getDescription()) {
        return;
    }
    j->begin_webui(getName(), getDescription(), "S", getStringValue(), _minLength, _maxLength);
    j->end_object();
}

typedef std::map<const char*, int8_t, cmp_str> enum_opt_t;

EnumSetting::EnumSetting(const char*   description,
                         type_t        type,
                         permissions_t permissions,
                         const char*   grblName,
                         const char*   name,
                         int8_t        defVal,
                         enum_opt_t*   opts,
                         bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker),
    _defaultValue(defVal), _storedValue(-1), _currentValue(defVal), _options(opts) {}

void EnumSetting::load() {
    esp_err_t err = nvs_get_i8(_handle, _keyName, &_storedValue);
    bool      known = false;
    if (!err) {
        for (auto& opt : *_options) {
            if (opt.second == _storedValue) {
                known = true;
                break;
            }
        }
    }
    if (err || !known) {
        // 未知枚举值（NVS 损坏/版本变更）回落默认：Radio/Mode
        // 若读出未知值，开机 WiFi 直接 OFF 且无从下手。
        _storedValue  = -1;
        _currentValue = _defaultValue;
    } else {
        _currentValue = _storedValue;
    }
}

void EnumSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

// For enumerations, we allow the value to be set
// either with the string name or the numeric value.
// This is necessary for WebUI, which uses the number
// for setting.
Error EnumSetting::setStringValue(char* s) {
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    enum_opt_t::iterator it = _options->find(s);
    if (it == _options->end()) {
        // If we don't find the value in keys, look for it in the numeric values

        // Disallow empty string
        if (!s || !*s) {
            return Error::BadNumberFormat;
        }
        char* endptr;
        errno    = 0;
        long num = strtol(s, &endptr, 10);  // 不能截 uint8_t："256" 会回绕成选项 0 落盘
        if (errno == ERANGE || endptr == s || *endptr) {
            return Error::BadNumberFormat;
        }
        for (it = _options->begin(); it != _options->end(); it++) {
            if (it->second == num) {
                break;
            }
        }
        if (it == _options->end()) {
            return Error::BadNumberFormat;
        }
    }
    int8_t prevCurrent = _currentValue;
    int8_t prevStored  = _storedValue;
    _currentValue      = it->second;
    if (_storedValue != _currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            // 模式切换不落盘的根因：默认 Radio/Mode=AP，STA->AP
            // 走擦键分支旧代码不同步 _storedValue（仍是 STA），
            // 接着 AP->STA 时误判已存储跳过 nvs_set，commit 的
            // 是空的，重启读不到键回落 AP。
            _storedValue = _currentValue;
        } else {
            if (nvs_set_i8(_handle, _keyName, _currentValue)) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

const char* EnumSetting::enumToString(int8_t value) {
    for (enum_opt_t::iterator it = _options->begin(); it != _options->end(); it++) {
        if (it->second == value) {
            return it->first;
        }
    }
    return "???";
}
const char* EnumSetting::getDefaultString() {
    return enumToString(_defaultValue);
}
const char* EnumSetting::getStringValue() {
    return enumToString(get());
}

void EnumSetting::addWebui(WebUI::JSONencoder* j) {
    if (!getDescription()) {
        return;
    }
    j->begin_webui(getName(), getDescription(), "B", String(get()).c_str());
    j->begin_array("O");
    for (enum_opt_t::iterator it = _options->begin(); it != _options->end(); it++) {
        j->begin_object();
        j->member(it->first, it->second);
        j->end_object();
    }
    j->end_array();
    j->end_object();
}

FlagSetting::FlagSetting(const char*   description,
                         type_t        type,
                         permissions_t permissions,
                         const char*   grblName,
                         const char*   name,
                         bool          defVal,
                         bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker),
    _defaultValue(defVal), _storedValue(-1), _currentValue(defVal) {}

void FlagSetting::load() {
    esp_err_t err = nvs_get_i8(_handle, _keyName, &_storedValue);
    if (err || (_storedValue != 0 && _storedValue != 1)) {
        _storedValue  = -1;  // Neither well-formed false (0) nor true (1)
        _currentValue = _defaultValue;
    } else {
        _currentValue = !!_storedValue;
    }
}
void FlagSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

Error FlagSetting::setStringValue(char* s) {
    if (!s) {
        return Error::InvalidValue;
    }
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    // Explicit vocabulary only: any unrecognized string used to silently
    // become false (a typo in $22=onn disabled homing with an "ok").
    bool newValue;
    if ((strcasecmp(s, "on") == 0) || (strcasecmp(s, "true") == 0) || (strcasecmp(s, "enabled") == 0) ||
        (strcasecmp(s, "yes") == 0) || (strcasecmp(s, "1") == 0)) {
        newValue = true;
    } else if ((strcasecmp(s, "off") == 0) || (strcasecmp(s, "false") == 0) || (strcasecmp(s, "disabled") == 0) ||
               (strcasecmp(s, "no") == 0) || (strcasecmp(s, "0") == 0)) {
        newValue = false;
    } else {
        return Error::InvalidValue;
    }
    bool   prevCurrent = _currentValue;
    int8_t prevStored  = _storedValue;
    _currentValue      = newValue;
    // _storedValue is -1, 0, or 1
    // _currentValue is 0 or 1
    if (_storedValue != (int8_t)_currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _currentValue;
        } else {
            if (nvs_set_i8(_handle, _keyName, _currentValue)) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}
const char* FlagSetting::getDefaultString() {
    return _defaultValue ? "On" : "Off";
}
const char* FlagSetting::getStringValue() {
    return get() ? "On" : "Off";
}
const char* FlagSetting::getCompatibleValue() {
    return get() ? "1" : "0";
}

#include <WiFi.h>

IPaddrSetting::IPaddrSetting(const char*   description,
                             type_t        type,
                             permissions_t permissions,
                             const char*   grblName,
                             const char*   name,
                             uint32_t      defVal,
                             bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker)  // There are no GRBL IP settings.
    ,
    _defaultValue(defVal), _currentValue(defVal), _storedValue(0x000000ff) {}

IPaddrSetting::IPaddrSetting(const char*   description,
                             type_t        type,
                             permissions_t permissions,
                             const char*   grblName,
                             const char*   name,
                             const char*   defVal,
                             bool (*checker)(char*) = NULL) :
    Setting(description, type, permissions, grblName, name, checker) {
    IPAddress ipaddr;
    _storedValue = 0x000000ff;
    if (ipaddr.fromString(defVal)) {
        _defaultValue = ipaddr;
        _currentValue = _defaultValue;
    } else {
        throw std::runtime_error("Bad IPaddr default");
    }
}

void IPaddrSetting::load() {
    esp_err_t err = nvs_get_i32(_handle, _keyName, (int32_t*)&_storedValue);
    if (err) {
        _storedValue  = 0x000000ff;  // Unreasonable value for any IP thing
        _currentValue = _defaultValue;
    } else {
        _currentValue = _storedValue;
    }
}

void IPaddrSetting::setDefault() {
    _currentValue = _defaultValue;
    if (_storedValue != _currentValue) {
        nvs_erase_key(_handle, _keyName);
        _storedValue = _currentValue;
        setting_commit_ok();
    }
}

Error IPaddrSetting::setStringValue(char* s) {
    s         = trim(s);
    Error err = check(s);
    if (err != Error::Ok) {
        return err;
    }
    IPAddress ipaddr;
    if (!ipaddr.fromString(s)) {
        return Error::InvalidValue;
    }
    uint32_t prevCurrent = _currentValue;
    uint32_t prevStored  = _storedValue;
    _currentValue        = ipaddr;
    if (_storedValue != _currentValue) {
        if (_currentValue == _defaultValue) {
            nvs_erase_key(_handle, _keyName);
            _storedValue = _currentValue;
        } else {
            if (nvs_set_i32(_handle, _keyName, (int32_t)_currentValue)) {
                _currentValue = prevCurrent;
                _storedValue  = prevStored;
                return Error::NvsSetFailed;
            }
            _storedValue = _currentValue;
        }
        if (!setting_commit_ok()) {
            _currentValue = prevCurrent;
            _storedValue  = prevStored;
            return Error::NvsSetFailed;
        }
    }
    postSet();
    return Error::Ok;
}

const char* IPaddrSetting::getDefaultString() {
    static String s;
    s = IPAddress(_defaultValue).toString();
    return s.c_str();
}
const char* IPaddrSetting::getStringValue() {
    static String s;
    s = IPAddress(get()).toString();
    return s.c_str();
}

void IPaddrSetting::addWebui(WebUI::JSONencoder* j) {
    if (getDescription()) {
        j->begin_webui(getName(), getDescription(), "A", getStringValue());
        j->end_object();
    }
}

AxisSettings::AxisSettings(const char* axisName) : name(axisName) {}

Error GrblCommand::action(char* value, WebUI::AuthenticationLevel auth_level, WebUI::ESPResponseStream* out) {
    if (_cmdChecker && _cmdChecker()) {
        return Error::IdleError;
    }
    return _action((const char*)value, auth_level, out);
};
Coordinates* coords[CoordIndex::End];

bool Coordinates::load() {
    // nvs_get_blob 的 len 是入参（缓冲大小）：旧代码传未初始化值，
    // 偶然偏小时读不到坐标却返回 true，偏移变成未初始化内存。
    size_t len = sizeof(_currentValue);
    memset(_currentValue, 0, sizeof(_currentValue));
    switch (nvs_get_blob(Setting::_handle, _name, _currentValue, &len)) {
        case ESP_OK:
            for (int a = 0; a < MAX_N_AXIS; a++) {
                if (!std::isfinite(_currentValue[a])) {
                    memset(_currentValue, 0, sizeof(_currentValue));  // NaN offset poisons planner
                    break;
                }
            }
            return true;
        case ESP_ERR_NVS_INVALID_LENGTH:
            // This could happen if the stored value is longer than the buffer.
            // That is highly unlikely since we always store MAX_N_AXIS coordinates.
            // It would indicate that we have decreased MAX_N_AXIS since the
            // value was stored.  We don't flag it as an error, but rather
            // accept the initial coordinates and ignore the residue.
            memset(_currentValue, 0, sizeof(_currentValue));  // 长度不符时不留半截数据
            // We could issue a warning message if we were so inclined.
            return true;
        case ESP_ERR_NVS_INVALID_NAME:
        case ESP_ERR_NVS_INVALID_HANDLE:
        default:
            return false;
    }
};

void Coordinates::set(float value[MAX_N_AXIS]) {
    for (int a = 0; a < MAX_N_AXIS; a++) {
        _currentValue[a] = std::isfinite(value[a]) ? value[a] : 0.0f;
    }
#ifdef FORCE_BUFFER_SYNC_DURING_NVS_WRITE
    protocol_buffer_synchronize();
#endif
    esp_err_t err = nvs_set_blob(Setting::_handle, _name, _currentValue, sizeof(_currentValue));
    if (err != ESP_OK || !setting_commit_ok()) {
        grbl_msg_sendf(CLIENT_SERIAL, MsgLevel::Error, "Coordinates save failed");
    }
}
