#include "gamepad_ohos.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <hilog/log.h>
#include <mutex>

#if __has_include(<GameControllerKit/game_pad.h>) && __has_include(<GameControllerKit/game_device.h>)
#include <GameControllerKit/game_device.h>
#include <GameControllerKit/game_pad.h>
#define RF_HAVE_GAMECONTROLLER_KIT 1
#else
#define RF_HAVE_GAMECONTROLLER_KIT 0
#endif

#define GP_LOGI(fmt, ...) do { char _b[512]; std::snprintf(_b, sizeof(_b), fmt, ##__VA_ARGS__); OH_LOG_Print(LOG_APP, LOG_INFO, 0x5246, "RF1", "[GP] %{public}s", _b); } while (0)

namespace rf::shims {

#if RF_HAVE_GAMECONTROLLER_KIT
namespace {

typedef GameController_ErrorCode (*fn_reg_btn_t)(GamePad_ButtonInputMonitorCallback);
typedef GameController_ErrorCode (*fn_reg_axis_t)(GamePad_AxisInputMonitorCallback);

struct GcApi {
    void* lib = nullptr;
    GameController_ErrorCode (*get_all_devices)(GameDevice_AllDeviceInfos**) = nullptr;
    GameController_ErrorCode (*reg_device)(GameDevice_DeviceMonitorCallback) = nullptr;
    GameController_ErrorCode (*destroy_all_devices)(GameDevice_AllDeviceInfos**) = nullptr;
    GameController_ErrorCode (*all_devices_count)(const struct GameDevice_AllDeviceInfos*, int32_t*) = nullptr;
    GameController_ErrorCode (*all_devices_info)(const struct GameDevice_AllDeviceInfos*, int32_t, GameDevice_DeviceInfo**) = nullptr;
    GameController_ErrorCode (*dev_ev_type)(const struct GameDevice_DeviceEvent*, GameDevice_StatusChangedType*) = nullptr;
    GameController_ErrorCode (*dev_ev_info)(const struct GameDevice_DeviceEvent*, GameDevice_DeviceInfo**) = nullptr;
    GameController_ErrorCode (*destroy_dev_info)(GameDevice_DeviceInfo**) = nullptr;
    GameController_ErrorCode (*dev_info_id)(const struct GameDevice_DeviceInfo*, char**) = nullptr;
    GameController_ErrorCode (*dev_info_name)(const struct GameDevice_DeviceInfo*, char**) = nullptr;
    GameController_ErrorCode (*dev_info_type)(const struct GameDevice_DeviceInfo*, GameDevice_DeviceType*) = nullptr;

    GameController_ErrorCode (*btn_action)(const struct GamePad_ButtonEvent*, GamePad_Button_ActionType*) = nullptr;
    GameController_ErrorCode (*btn_code)(const struct GamePad_ButtonEvent*, int32_t*) = nullptr;
    GameController_ErrorCode (*axis_x)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_y)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_z)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_rz)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_hatx)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_haty)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_brake)(const struct GamePad_AxisEvent*, double*) = nullptr;
    GameController_ErrorCode (*axis_gas)(const struct GamePad_AxisEvent*, double*) = nullptr;
};

GcApi g_gc;
std::mutex g_mu;
PadCallback g_cb;
uint32_t g_btn_bits = 0;
uint32_t g_trig_bits = 0;
uint32_t g_hat_bits = 0;
float g_lx = 0.0f, g_ly = 0.0f, g_rx = 0.0f, g_ry = 0.0f;
std::atomic<int> g_ready{0};
std::atomic<int> g_online{0};
unsigned g_btn_logs = 0;

float apply_axis(float v) {
    if (!std::isfinite(v)) return 0.0f;
    if (v > 1.0f) return 1.0f;
    if (v < -1.0f) return -1.0f;
    return v;
}

void publish_locked() {
    if (!g_cb) return;
    g_cb(g_btn_bits | g_trig_bits | g_hat_bits,
         apply_axis(g_lx), apply_axis(g_ly),
         apply_axis(g_rx), apply_axis(g_ry));
}

void handle_button(const struct GamePad_ButtonEvent* ev, uint32_t bit, const char* name) {
    if (!ev || !g_gc.btn_action) return;
    GamePad_Button_ActionType act = UP;
    if (g_gc.btn_action(ev, &act) != GAME_CONTROLLER_SUCCESS) return;
    bool down = (act == DOWN);
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0) {
        g_online.store(1, std::memory_order_relaxed);
    }
    if (down) g_btn_bits |= bit;
    else g_btn_bits &= ~bit;
    if (down && g_btn_logs < 24) {
        int32_t code = -1;
        if (g_gc.btn_code) g_gc.btn_code(ev, &code);
        GP_LOGI("btn %s (code=%d) DOWN -> mask=0x%X", name, code, g_btn_bits);
        ++g_btn_logs;
    }
    publish_locked();
}

void cb_btn_a(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadA, "A"); }
void cb_btn_b(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadB, "B"); }
void cb_btn_x(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadX, "X"); }
void cb_btn_y(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadY, "Y"); }
void cb_btn_l(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadL, "L"); }
void cb_btn_r(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadR, "R"); }
void cb_btn_zl(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadZL, "ZL"); }
void cb_btn_zr(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadZR, "ZR"); }
void cb_btn_ls(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadLS, "LS"); }
void cb_btn_rs(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadRS, "RS"); }
void cb_btn_menu(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadMenu, "Menu"); }
void cb_btn_home(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadBack, "Home"); }
void cb_btn_c(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadBack, "C"); }
void cb_dpad_l(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadLeft, "DpadL"); }
void cb_dpad_r(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadRight, "DpadR"); }
void cb_dpad_u(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadUp, "DpadU"); }
void cb_dpad_d(const struct GamePad_ButtonEvent* e) { handle_button(e, kPadDown, "DpadD"); }

void cb_axis_left_stick(const struct GamePad_AxisEvent* ev) {
    if (!ev || !g_gc.axis_x || !g_gc.axis_y) return;
    double x = 0.0, y = 0.0;
    if (g_gc.axis_x(ev, &x) != GAME_CONTROLLER_SUCCESS) return;
    if (g_gc.axis_y(ev, &y) != GAME_CONTROLLER_SUCCESS) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0 && (std::fabs(x) > 0.15 || std::fabs(y) > 0.15)) {
        g_online.store(1, std::memory_order_relaxed);
    }
    g_lx = static_cast<float>(x);
    g_ly = static_cast<float>(y);
    publish_locked();
}

void cb_axis_right_stick(const struct GamePad_AxisEvent* ev) {
    if (!ev || !g_gc.axis_z || !g_gc.axis_rz) return;
    double z = 0.0, rz = 0.0;
    if (g_gc.axis_z(ev, &z) != GAME_CONTROLLER_SUCCESS) return;
    if (g_gc.axis_rz(ev, &rz) != GAME_CONTROLLER_SUCCESS) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0 && (std::fabs(z) > 0.15 || std::fabs(rz) > 0.15)) {
        g_online.store(1, std::memory_order_relaxed);
    }
    g_rx = static_cast<float>(z);
    g_ry = static_cast<float>(rz);
    publish_locked();
}

void cb_axis_left_trigger(const struct GamePad_AxisEvent* ev) {
    if (!ev || !g_gc.axis_brake) return;
    double v = 0.0;
    if (g_gc.axis_brake(ev, &v) != GAME_CONTROLLER_SUCCESS) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0 && v > 0.25) {
        g_online.store(1, std::memory_order_relaxed);
    }
    if (v > 0.35) g_trig_bits |= kPadZL;
    else if (v < 0.25) g_trig_bits &= ~kPadZL;
    publish_locked();
}

void cb_axis_right_trigger(const struct GamePad_AxisEvent* ev) {
    if (!ev || !g_gc.axis_gas) return;
    double v = 0.0;
    if (g_gc.axis_gas(ev, &v) != GAME_CONTROLLER_SUCCESS) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0 && v > 0.25) {
        g_online.store(1, std::memory_order_relaxed);
    }
    if (v > 0.35) g_trig_bits |= kPadZR;
    else if (v < 0.25) g_trig_bits &= ~kPadZR;
    publish_locked();
}

void cb_axis_dpad(const struct GamePad_AxisEvent* ev) {
    if (!ev || !g_gc.axis_hatx || !g_gc.axis_haty) return;
    double hx = 0.0, hy = 0.0;
    if (g_gc.axis_hatx(ev, &hx) != GAME_CONTROLLER_SUCCESS) return;
    if (g_gc.axis_haty(ev, &hy) != GAME_CONTROLLER_SUCCESS) return;
    uint32_t hb = 0;
    if (hx < -0.5) hb |= kPadLeft;
    else if (hx > 0.5) hb |= kPadRight;
    if (hy < -0.5) hb |= kPadUp;
    else if (hy > 0.5) hb |= kPadDown;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_online.load(std::memory_order_relaxed) <= 0 && hb) {
        g_online.store(1, std::memory_order_relaxed);
    }
    g_hat_bits = hb;
    publish_locked();
}

void log_dev_info(const char* verb, const struct GameDevice_DeviceInfo* info) {
    if (!info) return;
    char* id = nullptr;
    char* name = nullptr;
    GameDevice_DeviceType dtype = UNKNOWN;
    if (g_gc.dev_info_id) g_gc.dev_info_id(info, &id);
    if (g_gc.dev_info_name) g_gc.dev_info_name(info, &name);
    if (g_gc.dev_info_type) g_gc.dev_info_type(info, &dtype);
    GP_LOGI("%s: name='%s' id='%s' type=%d", verb, name ? name : "?", id ? id : "?", static_cast<int>(dtype));
    std::free(id);
    std::free(name);
}

int refresh_online_count(bool log_devs) {
    if (!g_gc.get_all_devices || !g_gc.all_devices_count || !g_gc.destroy_all_devices) return 0;
    GameDevice_AllDeviceInfos* all = nullptr;
    if (g_gc.get_all_devices(&all) != GAME_CONTROLLER_SUCCESS || !all) return 0;
    int32_t count = 0, pads = 0;
    if (g_gc.all_devices_count(all, &count) != GAME_CONTROLLER_SUCCESS) count = 0;
    if (g_gc.all_devices_info && g_gc.destroy_dev_info) {
        for (int32_t i = 0; i < count; ++i) {
            GameDevice_DeviceInfo* info = nullptr;
            if (g_gc.all_devices_info(all, i, &info) == GAME_CONTROLLER_SUCCESS && info) {
                GameDevice_DeviceType dtype = UNKNOWN;
                if (g_gc.dev_info_type) g_gc.dev_info_type(info, &dtype);
                if (dtype == GAME_PAD) ++pads;
                if (log_devs) log_dev_info("online", info);
                g_gc.destroy_dev_info(&info);
            }
        }
    }
    g_gc.destroy_all_devices(&all);
    g_online.store(pads, std::memory_order_relaxed);
    return pads;
}

void cb_device_monitor(const struct GameDevice_DeviceEvent* ev) {
    if (!ev || !g_gc.dev_ev_type) return;
    GameDevice_StatusChangedType st = OFFLINE;
    if (g_gc.dev_ev_type(ev, &st) != GAME_CONTROLLER_SUCCESS) return;
    GameDevice_DeviceType dtype = UNKNOWN;
    GameDevice_DeviceInfo* info = nullptr;
    if (g_gc.dev_ev_info && g_gc.dev_ev_info(ev, &info) == GAME_CONTROLLER_SUCCESS && info) {
        if (g_gc.dev_info_type) g_gc.dev_info_type(info, &dtype);
        log_dev_info(st == ONLINE ? "connected" : "disconnected", info);
        if (g_gc.destroy_dev_info) g_gc.destroy_dev_info(&info);
    }
    int pads = refresh_online_count(false);
    if (st == ONLINE && dtype == GAME_PAD && pads <= 0) {
        g_online.store(1, std::memory_order_relaxed);
    }
    if (st == OFFLINE && dtype == GAME_PAD) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_btn_bits = g_trig_bits = g_hat_bits = 0;
        g_lx = g_ly = g_rx = g_ry = 0.0f;
        publish_locked();
    }
}

} // namespace

void gamepad_ohos_reset() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_btn_bits = g_trig_bits = g_hat_bits = 0;
    g_lx = g_ly = g_rx = g_ry = 0.0f;
    publish_locked();
}

int gamepad_ohos_state() {
    if (!g_ready.load(std::memory_order_relaxed)) return 0;
    return g_online.load(std::memory_order_relaxed) > 0 ? 2 : 1;
}

void gamepad_ohos_start(PadCallback cb) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_cb = std::move(cb);
    }
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;

    g_gc.lib = dlopen("libohgame_controller.z.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_gc.lib) {
        GP_LOGI("GameControllerKit dlopen failed (%s), using ArkUI key fallback", dlerror());
        return;
    }

#define LOAD_SYM(field, sym) (*reinterpret_cast<void**>(&g_gc.field) = dlsym(g_gc.lib, sym))
    LOAD_SYM(get_all_devices, "OH_GameDevice_GetAllDeviceInfos");
    LOAD_SYM(reg_device, "OH_GameDevice_RegisterDeviceMonitor");
    LOAD_SYM(destroy_all_devices, "OH_GameDevice_DestroyAllDeviceInfos");
    LOAD_SYM(all_devices_count, "OH_GameDevice_AllDeviceInfos_GetCount");
    LOAD_SYM(all_devices_info, "OH_GameDevice_AllDeviceInfos_GetDeviceInfo");
    LOAD_SYM(dev_ev_type, "OH_GameDevice_DeviceEvent_GetChangedType");
    LOAD_SYM(dev_ev_info, "OH_GameDevice_DeviceEvent_GetDeviceInfo");
    LOAD_SYM(destroy_dev_info, "OH_GameDevice_DestroyDeviceInfo");
    LOAD_SYM(dev_info_id, "OH_GameDevice_DeviceInfo_GetDeviceId");
    LOAD_SYM(dev_info_name, "OH_GameDevice_DeviceInfo_GetName");
    LOAD_SYM(dev_info_type, "OH_GameDevice_DeviceInfo_GetDeviceType");
    LOAD_SYM(btn_action, "OH_GamePad_ButtonEvent_GetButtonAction");
    LOAD_SYM(btn_code, "OH_GamePad_ButtonEvent_GetButtonCode");
    LOAD_SYM(axis_x, "OH_GamePad_AxisEvent_GetXAxisValue");
    LOAD_SYM(axis_y, "OH_GamePad_AxisEvent_GetYAxisValue");
    LOAD_SYM(axis_z, "OH_GamePad_AxisEvent_GetZAxisValue");
    LOAD_SYM(axis_rz, "OH_GamePad_AxisEvent_GetRZAxisValue");
    LOAD_SYM(axis_hatx, "OH_GamePad_AxisEvent_GetHatXAxisValue");
    LOAD_SYM(axis_haty, "OH_GamePad_AxisEvent_GetHatYAxisValue");
    LOAD_SYM(axis_brake, "OH_GamePad_AxisEvent_GetBrakeAxisValue");
    LOAD_SYM(axis_gas, "OH_GamePad_AxisEvent_GetGasAxisValue");
#undef LOAD_SYM

    if (!g_gc.btn_action || !g_gc.axis_x || !g_gc.axis_y) {
        GP_LOGI("GameControllerKit missing core symbols");
        return;
    }

    static const struct { const char* sym; GamePad_ButtonInputMonitorCallback cb; } btn_regs[] = {
        {"OH_GamePad_ButtonA_RegisterButtonInputMonitor", cb_btn_a},
        {"OH_GamePad_ButtonB_RegisterButtonInputMonitor", cb_btn_b},
        {"OH_GamePad_ButtonX_RegisterButtonInputMonitor", cb_btn_x},
        {"OH_GamePad_ButtonY_RegisterButtonInputMonitor", cb_btn_y},
        {"OH_GamePad_LeftShoulder_RegisterButtonInputMonitor", cb_btn_l},
        {"OH_GamePad_RightShoulder_RegisterButtonInputMonitor", cb_btn_r},
        {"OH_GamePad_LeftTrigger_RegisterButtonInputMonitor", cb_btn_zl},
        {"OH_GamePad_RightTrigger_RegisterButtonInputMonitor", cb_btn_zr},
        {"OH_GamePad_LeftThumbstick_RegisterButtonInputMonitor", cb_btn_ls},
        {"OH_GamePad_RightThumbstick_RegisterButtonInputMonitor", cb_btn_rs},
        {"OH_GamePad_ButtonMenu_RegisterButtonInputMonitor", cb_btn_menu},
        {"OH_GamePad_ButtonHome_RegisterButtonInputMonitor", cb_btn_home},
        {"OH_GamePad_ButtonC_RegisterButtonInputMonitor", cb_btn_c},
        {"OH_GamePad_Dpad_LeftButton_RegisterButtonInputMonitor", cb_dpad_l},
        {"OH_GamePad_Dpad_RightButton_RegisterButtonInputMonitor", cb_dpad_r},
        {"OH_GamePad_Dpad_UpButton_RegisterButtonInputMonitor", cb_dpad_u},
        {"OH_GamePad_Dpad_DownButton_RegisterButtonInputMonitor", cb_dpad_d},
    };
    static const struct { const char* sym; GamePad_AxisInputMonitorCallback cb; } axis_regs[] = {
        {"OH_GamePad_LeftThumbstick_RegisterAxisInputMonitor", cb_axis_left_stick},
        {"OH_GamePad_RightThumbstick_RegisterAxisInputMonitor", cb_axis_right_stick},
        {"OH_GamePad_LeftTrigger_RegisterAxisInputMonitor", cb_axis_left_trigger},
        {"OH_GamePad_RightTrigger_RegisterAxisInputMonitor", cb_axis_right_trigger},
        {"OH_GamePad_Dpad_RegisterAxisInputMonitor", cb_axis_dpad},
    };

    int btn_ok = 0, axis_ok = 0, dev_rc = -1;
    for (const auto& r : btn_regs) {
        auto fn = reinterpret_cast<fn_reg_btn_t>(dlsym(g_gc.lib, r.sym));
        if (fn && fn(r.cb) == GAME_CONTROLLER_SUCCESS) ++btn_ok;
    }
    for (const auto& r : axis_regs) {
        auto fn = reinterpret_cast<fn_reg_axis_t>(dlsym(g_gc.lib, r.sym));
        if (fn && fn(r.cb) == GAME_CONTROLLER_SUCCESS) ++axis_ok;
    }
    if (g_gc.reg_device) dev_rc = static_cast<int>(g_gc.reg_device(cb_device_monitor));
    int online = refresh_online_count(true);
    if (btn_ok > 0 || axis_ok > 0) g_ready.store(1, std::memory_order_release);
    GP_LOGI("GameControllerKit ready=%d btn=%d/17 axis=%d/5 dev_mon=%d online=%d",
            g_ready.load(), btn_ok, axis_ok, dev_rc, online);
}

#else
void gamepad_ohos_start(PadCallback) { GP_LOGI("built without GameControllerKit SDK headers"); }
void gamepad_ohos_reset() {}
int gamepad_ohos_state() { return 0; }
#endif

} // namespace rf::shims
