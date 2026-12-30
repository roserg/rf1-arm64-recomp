#include <ace/xcomponent/native_interface_xcomponent.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <native_window/external_window.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>

#include "recomp/rf_recomp_rt.h"
#include "shims/audio_ohos.h"
#include "shims/gamepad_ohos.h"
#include "shims/gr_gles3.h"
#include "shims/input_shim.h"
#include "shims/win32_shims.h"
#include "vm/pe_loader.h"
#include "vm/rf_vm.h"
#include "vm/vpp_reader.h"

#define RF_LOG_TAG "RF1"
#define RF_LOGI(fmt, ...) do { char _b[1024]; std::snprintf(_b, sizeof(_b), fmt, ##__VA_ARGS__); OH_LOG_Print(LOG_APP, LOG_INFO, 0x5246, RF_LOG_TAG, "%{public}s", _b); } while (0)
#define RF_LOGW(fmt, ...) do { char _b[1024]; std::snprintf(_b, sizeof(_b), fmt, ##__VA_ARGS__); OH_LOG_Print(LOG_APP, LOG_WARN, 0x5246, RF_LOG_TAG, "%{public}s", _b); } while (0)
#define RF_LOGE(fmt, ...) do { char _b[1024]; std::snprintf(_b, sizeof(_b), fmt, ##__VA_ARGS__); OH_LOG_Print(LOG_APP, LOG_ERROR, 0x5246, RF_LOG_TAG, "%{public}s", _b); } while (0)

namespace {

std::mutex g_mu;
OHNativeWindow* g_window = nullptr;
int g_surf_w = 0;
int g_surf_h = 0;
int g_disp_w = 0;
int g_disp_h = 0;
float g_refresh_hz = 60.0f;
std::atomic<bool> g_running{false};
std::atomic<bool> g_vm_running{false};
std::atomic<bool> g_game_exited{false};
std::atomic<bool> g_surface_dirty{false};
std::atomic<float> g_render_fps{0.0f};
std::atomic<int> g_target_w{1280};
std::atomic<int> g_target_h{800};
std::atomic<int32_t> g_main_win_id{-1};
rf::vm::RfVm* g_active_vm = nullptr;
std::thread g_render_thread;
std::thread g_vm_thread;
rf::shims::GrGles3Renderer g_renderer;
rf::shims::AudioOhos g_audio;
rf::shims::RfInputBridge g_input;

static std::atomic<bool> g_cursor_locked_os{false};
static std::atomic<bool> g_cursor_follow_os{false};

static int32_t do_lock_cursor(int32_t win_id, bool lock, bool follow_movement = false) {
    if (win_id < 0) return -1;
    typedef int32_t (*fn_lock_t)(int32_t, bool);
    typedef int32_t (*fn_unlock_t)(int32_t);
    static int resolved = 0;
    static fn_lock_t p_lock = nullptr;
    static fn_unlock_t p_unlock = nullptr;
    if (!resolved) {
        resolved = 1;
        void* h = dlopen("libnative_window_manager.so", RTLD_LAZY);
        if (h) {
            p_lock = reinterpret_cast<fn_lock_t>(dlsym(h, "OH_WindowManager_LockCursor"));
            p_unlock = reinterpret_cast<fn_unlock_t>(dlsym(h, "OH_WindowManager_UnlockCursor"));
        }
        RF_LOGI("Cursor lock API %s (lock=%p unlock=%p)",
                (p_lock && p_unlock) ? "available" : "unavailable",
                reinterpret_cast<void*>(p_lock), reinterpret_cast<void*>(p_unlock));
    }
    int32_t rc = -1;
    if (lock && p_lock) {
        rc = p_lock(win_id, follow_movement);
        if (rc != 0 && g_cursor_locked_os.load() && p_unlock) {
            p_unlock(win_id);
            rc = p_lock(win_id, follow_movement);
        }
        if (rc == 0) {
            g_cursor_locked_os.store(true);
            g_cursor_follow_os.store(follow_movement);
        }
    } else if (!lock && p_unlock) {
        rc = p_unlock(win_id);
        g_cursor_locked_os.store(false);
        g_cursor_follow_os.store(false);
    }
    static int logs = 0;
    if (logs++ < 12) RF_LOGI("Cursor %s(follow=%d) win=%d rc=%d", lock ? "LOCK" : "UNLOCK", follow_movement ? 1 : 0, win_id, rc);
    return rc;
}

// WindowManager-level mouse event filter (API 15+): intercepts raw Input_MouseEvent before ArkUI
// converts LMB press+drag into TouchEvent. Dynamically switches LockCursor between
// follow=false (LMB up: keeps hidden cursor parked in window while rawDeltaX/Y gives infinite 360° aim)
// and follow=true (button held: allows live cursor delta for turret/auto-weapon rotation while firing).
struct Input_MouseEvent;
static int32_t (*g_mi_get_action)(const Input_MouseEvent*) = nullptr;
static int32_t (*g_mi_get_button)(const Input_MouseEvent*) = nullptr;
static int32_t (*g_mi_get_disp_x)(const Input_MouseEvent*) = nullptr;
static int32_t (*g_mi_get_disp_y)(const Input_MouseEvent*) = nullptr;
static std::atomic<int32_t> g_mouse_filter_win{-1};
static std::atomic<uint32_t> g_win_mouse_btns{0};
static int32_t g_win_last_x = -1;
static int32_t g_win_last_y = -1;
static uint64_t g_win_last_move_ns = 0;
static int g_win_edge_dir_x = 0;
static float g_win_edge_vel_x = 1500.0f; // px/sec (dt-normalized for consistent turn speed)

static uint64_t mono_now_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static bool on_win_mouse_filter(Input_MouseEvent* ev) {
    if (!ev || !g_mi_get_action) return false;
    int32_t act = g_mi_get_action(ev);
    int32_t btn = g_mi_get_button ? g_mi_get_button(ev) : -1;
    int32_t dx = g_mi_get_disp_x ? g_mi_get_disp_x(ev) : -1;
    int32_t dy = g_mi_get_disp_y ? g_mi_get_disp_y(ev) : -1;
    int32_t wid = g_main_win_id.load();
    uint64_t now = mono_now_ns();

    // Input_MouseEventAction: 0=CANCEL, 1=MOVE, 2=BUTTON_DOWN, 3=BUTTON_UP
    if (act == 2) { // BUTTON_DOWN
        uint32_t bit = (btn >= 0 && btn < 8) ? (1u << static_cast<uint32_t>(btn)) : 1u;
        uint32_t mask = g_win_mouse_btns.fetch_or(bit) | bit;
        g_win_last_x = dx;
        g_win_last_y = dy;
        g_win_last_move_ns = now;
        g_win_edge_dir_x = 0;
        g_win_edge_vel_x = 1500.0f;
        if (g_input.cursor_locked() && !g_cursor_follow_os.load() && mask != 0) {
            do_lock_cursor(wid, true, true);
        }
    } else if (act == 3 || act == 0) { // BUTTON_UP / CANCEL
        uint32_t mask = 0;
        if (act == 0) {
            g_win_mouse_btns.store(0);
        } else {
            uint32_t bit = (btn >= 0 && btn < 8) ? (1u << static_cast<uint32_t>(btn)) : 0xFFu;
            mask = g_win_mouse_btns.fetch_and(~bit) & ~bit;
        }
        g_win_last_x = dx;
        g_win_last_y = dy;
        g_win_edge_dir_x = 0;
        if (mask == 0) {
            g_input.end_win_drag();
            if (g_input.cursor_locked() && g_cursor_follow_os.load()) {
                do_lock_cursor(wid, true, false);
            }
        }
    } else if (act == 1) { // MOVE
        uint32_t mask = g_win_mouse_btns.load();
        if (mask != 0 && g_input.cursor_locked() && dx >= 0 && dy >= 0) {
            int32_t sw = (g_surf_w > 0) ? g_surf_w : 2560;
            float dt = (g_win_last_move_ns != 0 && now > g_win_last_move_ns)
                ? static_cast<float>(now - g_win_last_move_ns) * 1e-9f : 0.008f;
            dt = std::clamp(dt, 0.002f, 0.04f);

            float ddx = (g_win_last_x >= 0) ? static_cast<float>(dx - g_win_last_x) : 0.0f;
            float ddy = (g_win_last_y >= 0) ? static_cast<float>(dy - g_win_last_y) : 0.0f;
            if (std::fabs(ddx) > 450.0f) ddx = 0.0f;
            if (std::fabs(ddy) > 450.0f) ddy = 0.0f;

            const bool at_left = (dx <= 3);
            const bool at_right = (dx >= sw - 4);
            if (ddx < -0.5f) {
                float inst_vel = std::clamp((-ddx) / dt, 900.0f, 2600.0f);
                g_win_edge_vel_x = g_win_edge_vel_x * 0.65f + inst_vel * 0.35f;
                g_win_edge_dir_x = at_left ? -1 : 0;
            } else if (ddx > 0.5f) {
                float inst_vel = std::clamp(ddx / dt, 900.0f, 2600.0f);
                g_win_edge_vel_x = g_win_edge_vel_x * 0.65f + inst_vel * 0.35f;
                g_win_edge_dir_x = at_right ? 1 : 0;
            } else if (at_left && (g_win_edge_dir_x < 0 || std::fabs(ddy) <= 2.5f)) {
                // Active mouse movement pushing against left window edge -> seamless infinite turn
                g_win_edge_dir_x = -1;
                ddx = -g_win_edge_vel_x * dt;
            } else if (at_right && (g_win_edge_dir_x > 0 || std::fabs(ddy) <= 2.5f)) {
                // Active mouse movement pushing against right window edge -> seamless infinite turn
                g_win_edge_dir_x = 1;
                ddx = g_win_edge_vel_x * dt;
            } else if (!at_left && !at_right) {
                g_win_edge_dir_x = 0;
            }

            if (ddx != 0.0f || ddy != 0.0f) {
                g_input.on_win_drag_delta(ddx, ddy);
            }
            g_win_last_move_ns = now;
        }
        g_win_last_x = dx;
        g_win_last_y = dy;
    }
    return false;
}

static void ensure_win_mouse_filter(int32_t win_id) {
    if (win_id < 0 || g_mouse_filter_win.load() == win_id) return;
    typedef bool (*mouse_filter_fn_t)(Input_MouseEvent*);
    typedef int32_t (*reg_filter_fn_t)(int32_t, mouse_filter_fn_t);
    static int resolved = 0;
    static reg_filter_fn_t p_reg = nullptr;
    if (!resolved) {
        resolved = 1;
        void* hw = dlopen("libnative_window_manager.so", RTLD_LAZY);
        if (hw) {
            p_reg = reinterpret_cast<reg_filter_fn_t>(dlsym(hw, "OH_NativeWindowManager_RegisterMouseEventFilter"));
        }
        void* hi = dlopen("libohinput.so", RTLD_LAZY);
        if (hi) {
            g_mi_get_action = reinterpret_cast<int32_t(*)(const Input_MouseEvent*)>(dlsym(hi, "OH_Input_GetMouseEventAction"));
            g_mi_get_button = reinterpret_cast<int32_t(*)(const Input_MouseEvent*)>(dlsym(hi, "OH_Input_GetMouseEventButton"));
            g_mi_get_disp_x = reinterpret_cast<int32_t(*)(const Input_MouseEvent*)>(dlsym(hi, "OH_Input_GetMouseEventDisplayX"));
            g_mi_get_disp_y = reinterpret_cast<int32_t(*)(const Input_MouseEvent*)>(dlsym(hi, "OH_Input_GetMouseEventDisplayY"));
        }
    }
    if (p_reg && g_mi_get_action) {
        int32_t rc = p_reg(win_id, on_win_mouse_filter);
        RF_LOGI("RegisterMouseEventFilter win=%d rc=%d", win_id, rc);
        if (rc == 0) g_mouse_filter_win.store(win_id);
    }
}

std::string g_files_dir;
std::string g_game_dir;
std::string g_mod_name;
std::string g_launch_level;
std::string g_gpu_info = "GLES3 initializing...";
std::string g_status_text = "Waiting for RF.exe game folder...";

static std::string read_small_cfg(const std::string& filename) {
    if (g_files_dir.empty()) return {};
    std::string p = g_files_dir + "/" + filename;
    FILE* f = std::fopen(p.c_str(), "r");
    if (!f) return {};
    char buf[256] = {};
    if (std::fgets(buf, sizeof(buf), f)) {
        size_t n = std::strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }
    }
    std::fclose(f);
    return std::string(buf);
}

static void write_small_cfg(const std::string& filename, const std::string& val) {
    if (g_files_dir.empty()) return;
    std::string p = g_files_dir + "/" + filename;
    FILE* f = std::fopen(p.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "%s\n", val.c_str());
    std::fclose(f);
}

static std::string to_lower_str(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static std::string find_dir_ci(const std::string& parent, const std::string& target) {
    DIR* d = opendir(parent.c_str());
    if (!d) return {};
    std::string want = to_lower_str(target);
    std::string out;
    while (struct dirent* ent = readdir(d)) {
        if (to_lower_str(ent->d_name) == want) {
            std::string full = parent + "/" + ent->d_name;
            struct stat st {};
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                out = full;
                break;
            }
        }
    }
    closedir(d);
    return out;
}

static void collect_rfl_names_in_dir(const std::string& dir, std::set<std::string>& out) {
    if (dir.empty()) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        std::string low = to_lower_str(name);
        if (low.size() > 4 && low.compare(low.size() - 4, 4, ".rfl") == 0) {
            out.insert(name);
        } else if (low.size() > 4 && low.compare(low.size() - 4, 4, ".vpp") == 0) {
            std::string vp = dir + "/" + name;
            FILE* f = std::fopen(vp.c_str(), "rb");
            if (!f) continue;
            uint32_t hdr[4] = {};
            if (std::fread(hdr, sizeof(uint32_t), 4, f) == 4 && hdr[0] == 0x51890ACEu && hdr[1] == 1u &&
                hdr[2] > 0 && hdr[2] <= 100000) {
                std::fseek(f, 0x800, SEEK_SET);
                std::vector<uint8_t> dbuf(hdr[2] * 64u);
                if (std::fread(dbuf.data(), 1, dbuf.size(), f) == dbuf.size()) {
                    for (uint32_t i = 0; i < hdr[2]; ++i) {
                        char nbuf[61] = {};
                        std::memcpy(nbuf, dbuf.data() + i * 64u, 60);
                        std::string en(nbuf);
                        std::string el = to_lower_str(en);
                        if (el.size() > 4 && el.compare(el.size() - 4, 4, ".rfl") == 0) {
                            out.insert(en);
                        }
                    }
                }
            }
            std::fclose(f);
        }
    }
    closedir(d);
}

static void load_saved_resolution() {
    if (g_files_dir.empty()) return;
    std::string p = g_files_dir + "/rf_res.txt";
    FILE* f = std::fopen(p.c_str(), "r");
    if (!f) return;
    int w = 0, h = 0;
    if (std::fscanf(f, "%dx%d", &w, &h) == 2 && w >= 640 && w <= 4096 && h >= 480 && h <= 4096) {
        g_target_w.store(w);
        g_target_h.store(h);
        g_renderer.set_target_resolution(w, h);
        RF_LOGI("Loaded saved resolution: %dx%d", w, h);
    }
    std::fclose(f);
}

static void save_resolution(int w, int h) {
    if (g_files_dir.empty()) return;
    std::string p = g_files_dir + "/rf_res.txt";
    FILE* f = std::fopen(p.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "%dx%d\n", w, h);
    std::fclose(f);
}

static double now_sec() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

void set_status(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_status_text = s;
}

void vm_thread_main(std::string game_dir) {
    struct VmRunGuard {
        ~VmRunGuard() { g_vm_running.store(false); }
    } run_guard;
    RF_LOGI("VM thread starting with game_dir=%s", game_dir.c_str());
    g_renderer.reset_state();
    g_input.clear_all_inputs();

    std::string exe_path = game_dir + "/RF.exe";
    auto pe = rf::vm::inspect_pe32(exe_path);
    if (!pe.valid) {
        exe_path = game_dir + "/rf.exe";
        pe = rf::vm::inspect_pe32(exe_path);
    }
    auto vpp = rf::vm::scan_vpp_directory(game_dir);

    if (!pe.valid) {
        char buf[384];
        std::snprintf(buf, sizeof(buf), "RF.exe not found (%s) | %u VPPs (%u assets)",
                      pe.error.c_str(), vpp.pack_count, vpp.total_entries);
        set_status(buf);
        RF_LOGW("%s", buf);
        return;
    }

    rf::vm::RfVm vm;
    vm.set_resolution(g_target_w.load(), g_target_h.load());
    std::string active_mod = g_mod_name;
    std::string active_level = g_launch_level;
    if (!active_level.empty()) {
        // Consume one-shot custom level launch so next normal launch goes to main menu
        g_launch_level.clear();
        write_small_cfg("rf_level.txt", "");
    }
    vm.set_mod_name(active_mod);
    vm.set_launch_level(active_level);
    g_renderer.set_target_resolution(g_target_w.load(), g_target_h.load());
    vm.set_logger([](const char* msg) {
        RF_LOGI("[VM] %s", msg);
    });

    if (!vm.init(game_dir)) {
        set_status("RfVm init failed");
        return;
    }

    if (!vm.load_rf_exe(exe_path)) {
        set_status("Failed to load RF.exe into 32-bit guest memory");
        return;
    }
    if (!g_running.load()) return;

    // Standard Dash Faction tablet/modern compatibility patches (no optical CD drive on HarmonyOS tablet)
    vm.write_u8(0x004B31B6u, 0xEBu);     // No-CD drive check
    vm.write_u8(0x004B208Au, 0xEBu);     // Fast-start (skip intro bik)
    vm.write_u8(0x004B24FDu, 0xEBu);     // Fast-start (skip intro bik)
    vm.write_u32(0x0056A28Cu + 1u, 0u);  // Dash Faction heap crash fix

    rf::shims::Win32Environment win32(vm);
    win32.install();

    // Red Faction v1.20 internal engine hooks (from Dash Faction)
    vm.hook_guest_address(0x0050BA90u, "rf::debug_error", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t a0 = v.stack_arg(0);
        uint32_t a1 = v.stack_arg(1);
        uint32_t a2 = v.stack_arg(2);
        std::string file = v.read_cstr(a0, 256);
        std::string text = v.read_cstr(a2, 256);
        v.logf("RF DEBUG ERROR caller=0x%08X esp=0x%08X a0=0x%08X a1=%u a2=0x%08X [%s:%u]: %s",
               v.return_addr(), v.reg32(rf::vm::X86_REG_ESP), a0, a1, a2, file.c_str(), a1, text.c_str());
        v.request_stop(-10);
        v.ret_cdecl(0);
    });

    g_renderer.init_assets(game_dir, active_mod);
    g_renderer.install_hooks(vm);
    g_audio.init(game_dir, active_mod);
    g_audio.install_hooks(vm);
    g_input.install_hooks(vm);
    rf::shims::gamepad_ohos_start([](uint32_t buttons, float lx, float ly, float rx, float ry) {
        g_input.set_physical_pad(buttons, lx, ly, rx, ry);
    });
    rf::recomp::register_hot_native_functions(vm);
    rf::recomp::register_aot_recompiled_functions(vm);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_active_vm = &vm;
    }

    set_status("Running RF.exe (Native ARM64 AOT v3 + GLES3)...");
    RF_LOGI("Starting RF.exe Depth-0 ARM64 AOT v3 at %dx%d (%u VPPs, %u assets)",
            g_target_w.load(), g_target_h.load(), vpp.pack_count, vpp.total_entries);

    bool ok = rf::recomp::run_aot_from_winmain(vm, g_running);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_active_vm = nullptr;
    }
    g_audio.shutdown();
    rf::shims::gamepad_ohos_reset();
    if (g_input.cursor_locked()) {
        g_input.set_cursor_locked(false);
        do_lock_cursor(g_main_win_id.load(), false);
    }
    if (g_running.load()) {
        // RF.exe exited cleanly (e.g. user selected Quit in Main Menu) -> signal ArkTS to terminate ability!
        g_game_exited.store(true);
    }

    RF_LOGI("VM thread finished: ok=%d stopped=%d exit=%d game_exited=%d flips=%llu sounds=%llu",
            ok ? 1 : 0,
            vm.stopped() ? 1 : 0,
            vm.exit_code(),
            g_game_exited.load() ? 1 : 0,
            static_cast<unsigned long long>(g_renderer.flip_count()),
            static_cast<unsigned long long>(g_audio.sounds_played()));
    g_renderer.reset_state();
}

void render_loop() {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = nullptr;

    auto cleanup_egl = [&]() {
        if (dpy != EGL_NO_DISPLAY) {
            g_renderer.gl_shutdown();
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
            if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
            eglTerminate(dpy);
        }
        dpy = EGL_NO_DISPLAY;
        ctx = EGL_NO_CONTEXT;
        surf = EGL_NO_SURFACE;
        cfg = nullptr;
    };

    auto init_egl = [&](OHNativeWindow* win) -> bool {
        cleanup_egl();
        if (!win) return false;
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY) return false;
        EGLint maj = 0, min = 0;
        if (!eglInitialize(dpy, &maj, &min)) return false;

        const EGLint cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_STENCIL_SIZE, 8,
            EGL_NONE
        };
        EGLint num_cfg = 0;
        if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &num_cfg) || num_cfg < 1) {
            cleanup_egl();
            return false;
        }
        const EGLint ctx_attrs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 3,
            EGL_NONE
        };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx == EGL_NO_CONTEXT) {
            cleanup_egl();
            return false;
        }
        surf = eglCreateWindowSurface(dpy, cfg, reinterpret_cast<EGLNativeWindowType>(win), nullptr);
        if (surf == EGL_NO_SURFACE) {
            cleanup_egl();
            return false;
        }
        if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
            cleanup_egl();
            return false;
        }
        eglSwapInterval(dpy, 1);
        g_renderer.gl_init();

        const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        std::string info = std::string(renderer ? renderer : "Unknown GPU") + " (" +
                           std::string(version ? version : "GLES3") + ")";
        RF_LOGI("EGL/GLES3 ready: %s", info.c_str());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_gpu_info = info;
        }
        return true;
    };

    double t0 = now_sec();
    double fps_t = t0;
    int frames = 0;

    while (g_running.load()) {
        if (g_surface_dirty.exchange(false)) {
            OHNativeWindow* win = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                win = g_window;
            }
            if (win) {
                init_egl(win);
            } else {
                cleanup_egl();
            }
        }

        if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) {
            struct timespec ts { 0, 16000000 };
            nanosleep(&ts, nullptr);
            continue;
        }

        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            w = g_surf_w;
            h = g_surf_h;
        }
        if (w > 0 && h > 0) {
            g_renderer.gl_render_latest_frame(w, h);
        }
        eglSwapBuffers(dpy, surf);

        frames++;
        double now = now_sec();
        if (now - fps_t >= 0.5) {
            g_render_fps.store(static_cast<float>(frames / (now - fps_t)));
            frames = 0;
            fps_t = now;
        }
    }

    cleanup_egl();
}

void on_surface_created(OH_NativeXComponent* comp, void* window) {
    uint64_t w = 0, h = 0;
    if (window) {
        OH_NativeXComponent_GetXComponentSize(comp, window, &w, &h);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_window = static_cast<OHNativeWindow*>(window);
        g_surf_w = static_cast<int>(w);
        g_surf_h = static_cast<int>(h);
    }
    g_input.set_surface_size(static_cast<int>(w), static_cast<int>(h));
    g_surface_dirty.store(true);
    RF_LOGI("XComponent surface created: %dx%d", static_cast<int>(w), static_cast<int>(h));
}

void on_surface_changed(OH_NativeXComponent* comp, void* window) {
    uint64_t w = 0, h = 0;
    if (window) {
        OH_NativeXComponent_GetXComponentSize(comp, window, &w, &h);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_window = static_cast<OHNativeWindow*>(window);
        g_surf_w = static_cast<int>(w);
        g_surf_h = static_cast<int>(h);
    }
    g_input.set_surface_size(static_cast<int>(w), static_cast<int>(h));
    g_surface_dirty.store(true);
}

void on_surface_destroyed(OH_NativeXComponent* comp, void* window) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_window = nullptr;
        g_surf_w = 0;
        g_surf_h = 0;
    }
    g_surface_dirty.store(true);
}

void on_dispatch_touch(OH_NativeXComponent* comp, void* window) {
    OH_NativeXComponent_TouchEvent ev {};
    if (OH_NativeXComponent_GetTouchEvent(comp, window, &ev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    OH_NativeXComponent_EventSourceType src = OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
    int32_t src_rc = OH_NativeXComponent_GetTouchEventSourceType(comp, ev.id, &src);
    OH_NativeXComponent_TouchPointToolType tool = OH_NATIVEXCOMPONENT_TOOL_TYPE_UNKNOWN;
    OH_NativeXComponent_GetTouchPointToolType(comp, 0, &tool);
    if ((src_rc == OH_NATIVEXCOMPONENT_RESULT_SUCCESS && src == OH_NATIVEXCOMPONENT_SOURCE_TYPE_MOUSE) ||
        tool == OH_NATIVEXCOMPONENT_TOOL_TYPE_MOUSE) {
        return; // Physical mouse clicks go through the KBM mouse pipeline, never touch
    }
    if (ev.type == OH_NATIVEXCOMPONENT_DOWN || ev.type == OH_NATIVEXCOMPONENT_UP) {
        RF_LOGI("TOUCH id=%d type=%d x=%.1f y=%.1f pts=%u (surf=%dx%d)",
                ev.id, static_cast<int>(ev.type), ev.x, ev.y, ev.numPoints, g_surf_w, g_surf_h);
    }
    if (ev.type == OH_NATIVEXCOMPONENT_MOVE && ev.numPoints > 0) {
        uint32_t n = (ev.numPoints <= OH_MAX_TOUCH_POINTS_NUMBER) ? ev.numPoints : OH_MAX_TOUCH_POINTS_NUMBER;
        for (uint32_t i = 0; i < n; ++i) {
            const auto& tp = ev.touchPoints[i];
            if (tp.type == OH_NATIVEXCOMPONENT_MOVE) {
                g_input.on_touch_point(tp.id, tp.x, tp.y, static_cast<int>(OH_NATIVEXCOMPONENT_MOVE));
            }
        }
    } else {
        g_input.on_touch_point(ev.id, ev.x, ev.y, static_cast<int>(ev.type));
    }
}

void on_dispatch_mouse(OH_NativeXComponent* comp, void* window) {
    OH_NativeXComponent_MouseEvent ev {};
    if (OH_NativeXComponent_GetMouseEvent(comp, window, &ev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    int act = 0;
    if (ev.action == OH_NATIVEXCOMPONENT_MOUSE_PRESS) act = 1;
    else if (ev.action == OH_NATIVEXCOMPONENT_MOUSE_RELEASE) act = 2;
    else if (ev.action == OH_NATIVEXCOMPONENT_MOUSE_MOVE) act = 3;
    else return;
    int btn = 0;
    if (ev.button == OH_NATIVEXCOMPONENT_LEFT_BUTTON) btn = 1;
    else if (ev.button == OH_NATIVEXCOMPONENT_RIGHT_BUTTON) btn = 2;
    else if (ev.button == OH_NATIVEXCOMPONENT_MIDDLE_BUTTON) btn = 3;
    else if (ev.button == OH_NATIVEXCOMPONENT_BACK_BUTTON) btn = 4;
    else if (ev.button == OH_NATIVEXCOMPONENT_FORWARD_BUTTON) btn = 5;

    static int mlog = 0;
    if (mlog++ < 5) {
        RF_LOGI("XC_MOUSE #%d act=%d btn=%d pos=%.1f,%.1f surf=%dx%d lock=%d",
                mlog, act, btn, ev.x, ev.y, g_surf_w, g_surf_h, g_input.cursor_locked() ? 1 : 0);
    }
    bool was_locked = g_input.cursor_locked();
    bool locked_now = g_input.on_mouse_event(act, btn, ev.x, ev.y, 0.0f, 0.0f, false,
                                             static_cast<float>(g_surf_w), static_cast<float>(g_surf_h), true);
    if (locked_now != was_locked) {
        do_lock_cursor(g_main_win_id.load(), locked_now);
    }
}

void on_dispatch_hover(OH_NativeXComponent* /*comp*/, bool /*is_hover*/) {}

OH_NativeXComponent_Callback g_xc_cb = {
    on_surface_created,
    on_surface_changed,
    on_surface_destroyed,
    on_dispatch_touch
};

OH_NativeXComponent_MouseEvent_Callback g_xc_mouse_cb = {
    on_dispatch_mouse,
    on_dispatch_hover
};

std::string get_napi_string(napi_env env, napi_value val) {
    size_t len = 0;
    napi_get_value_string_utf8(env, val, nullptr, 0, &len);
    std::string out(len, '\0');
    if (len > 0) {
        napi_get_value_string_utf8(env, val, out.data(), len + 1, &len);
    }
    return out;
}

napi_value js_start(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) g_files_dir = get_napi_string(env, args[0]);
    if (argc >= 2) g_game_dir = get_napi_string(env, args[1]);
    {
        int dw = 0, dh = 0;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            dw = std::max(g_disp_w, g_disp_h);
            dh = std::min(g_disp_w, g_disp_h);
        }
        if (dw >= 640 && dh >= 480) {
            int hw = std::max(640, (dw / 2) & ~1);
            int hh = std::max(480, (dh / 2) & ~1);
            g_target_w.store(hw);
            g_target_h.store(hh);
            g_renderer.set_target_resolution(hw, hh);
        }
    }
    load_saved_resolution();
    g_mod_name = read_small_cfg("rf_mod.txt");
    g_launch_level = read_small_cfg("rf_level.txt");

    g_game_exited.store(false);
    if (!g_running.exchange(true)) {
        g_surface_dirty.store(true);
        g_render_thread = std::thread(render_loop);
    }

    if (!g_game_dir.empty()) {
        if (g_vm_thread.joinable() && !g_vm_running.load()) {
            g_vm_thread.join();
        }
        if (!g_vm_thread.joinable()) {
            g_vm_running.store(true);
            g_vm_thread = std::thread(vm_thread_main, g_game_dir);
        }
    }

    napi_value ret;
    napi_create_int32(env, 1, &ret);
    return ret;
}

napi_value js_stop(napi_env env, napi_callback_info info) {
    if (g_running.exchange(false)) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_active_vm) g_active_vm->request_stop(0);
        }
        if (g_vm_thread.joinable()) g_vm_thread.join();
        if (g_render_thread.joinable()) g_render_thread.join();
    }
    return nullptr;
}

napi_value js_focus(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        int32_t ev = 0;
        napi_get_value_int32(env, args[0], &ev);
        if (ev == 0 || ev == 1) { // INACTIVE / HIDDEN
            g_win_mouse_btns.store(0);
            g_win_last_x = -1;
            g_win_last_y = -1;
            g_win_edge_dir_x = 0;
            g_input.end_win_drag();
            g_input.clear_all_inputs();
            rf::shims::gamepad_ohos_reset();
            if (g_input.cursor_locked()) {
                g_input.set_cursor_locked(false);
                do_lock_cursor(g_main_win_id.load(), false);
            }
        }
    }
    return nullptr;
}

napi_value js_display_size(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        int32_t w = 0, h = 0;
        napi_get_value_int32(env, args[0], &w);
        napi_get_value_int32(env, args[1], &h);
        std::lock_guard<std::mutex> lk(g_mu);
        g_disp_w = w;
        g_disp_h = h;
    }
    return nullptr;
}

napi_value js_refresh(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double hz = 60.0;
        napi_get_value_double(env, args[0], &hz);
        std::lock_guard<std::mutex> lk(g_mu);
        g_refresh_hz = static_cast<float>(hz);
    }
    return nullptr;
}

napi_value js_status_text(napi_env env, napi_callback_info info) {
    std::string s;
    if (g_renderer.flip_count() > 0) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "AOT v4 (9348 fns) | %dx%d | Game: %.1f FPS | Display: %.0f Hz | Flips: %llu",
                      g_target_w.load(), g_target_h.load(),
                      g_renderer.game_fps(), g_render_fps.load(),
                      static_cast<unsigned long long>(g_renderer.flip_count()));
        s = buf;
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        s = g_status_text;
    }
    napi_value ret;
    napi_create_string_utf8(env, s.c_str(), s.size(), &ret);
    return ret;
}

napi_value js_gpu_info(napi_env env, napi_callback_info info) {
    std::string s;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = g_gpu_info;
    }
    napi_value ret;
    napi_create_string_utf8(env, s.c_str(), s.size(), &ret);
    return ret;
}

napi_value js_is_exited(napi_env env, napi_callback_info info) {
    napi_value ret;
    napi_get_boolean(env, g_game_exited.load(), &ret);
    return ret;
}

napi_value js_fps(napi_env env, napi_callback_info info) {
    napi_value ret;
    // Return REAL RF.exe game FPS (gr_d3d_flip rate), NOT display vsync rate!
    napi_create_double(env, static_cast<double>(g_renderer.game_fps()), &ret);
    return ret;
}

napi_value js_set_resolution(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        int32_t w = 1280, h = 800;
        napi_get_value_int32(env, args[0], &w);
        napi_get_value_int32(env, args[1], &h);
        if (w >= 640 && w <= 4096 && h >= 480 && h <= 4096) {
            g_target_w.store(w);
            g_target_h.store(h);
            g_renderer.set_target_resolution(w, h);
            save_resolution(w, h);
            RF_LOGI("Target resolution updated to %dx%d", w, h);
        }
    }
    return nullptr;
}

napi_value js_get_resolution(napi_env env, napi_callback_info info) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%dx%d", g_target_w.load(), g_target_h.load());
    napi_value ret;
    napi_create_string_utf8(env, buf, std::strlen(buf), &ret);
    return ret;
}

napi_value js_key_event(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool handled = false;
    if (argc >= 2) {
        int32_t kc = 0;
        bool down = false;
        napi_get_value_int32(env, args[0], &kc);
        napi_get_value_bool(env, args[1], &down);
        if (argc >= 3) {
            int32_t wid = -1;
            napi_get_value_int32(env, args[2], &wid);
            if (wid >= 0) { g_main_win_id.store(wid); ensure_win_mouse_filter(wid); }
        }
        bool toggle_lock = false;
        handled = g_input.on_key(kc, down, &toggle_lock);
        if (toggle_lock) {
            bool next_lock = !g_input.cursor_locked();
            g_input.set_manual_unlock(!next_lock);
            g_input.set_cursor_locked(next_lock);
            do_lock_cursor(g_main_win_id.load(), next_lock);
        }
    }
    napi_value ret;
    napi_create_int32(env, handled ? 1 : 0, &ret);
    return ret;
}

napi_value js_mouse_event(napi_env env, napi_callback_info info) {
    size_t argc = 10;
    napi_value args[10] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool locked_now = g_input.cursor_locked();
    if (argc >= 10) {
        int32_t act = 0, btn = 0, wid = -1;
        double x = 0.0, y = 0.0, rdx = 0.0, rdy = 0.0, aw = 0.0, ah = 0.0;
        bool has_raw = false;
        napi_get_value_int32(env, args[0], &act);
        napi_get_value_int32(env, args[1], &btn);
        napi_get_value_double(env, args[2], &x);
        napi_get_value_double(env, args[3], &y);
        napi_get_value_double(env, args[4], &rdx);
        napi_get_value_double(env, args[5], &rdy);
        napi_get_value_bool(env, args[6], &has_raw);
        napi_get_value_int32(env, args[7], &wid);
        napi_get_value_double(env, args[8], &aw);
        napi_get_value_double(env, args[9], &ah);
        if (wid >= 0) { g_main_win_id.store(wid); ensure_win_mouse_filter(wid); }
        bool was_locked = g_input.cursor_locked();
        locked_now = g_input.on_mouse_event(act, btn,
                                            static_cast<float>(x), static_cast<float>(y),
                                            static_cast<float>(rdx), static_cast<float>(rdy),
                                            has_raw, static_cast<float>(aw), static_cast<float>(ah));
        static int mlog = 0;
        if (mlog++ < 8) {
            RF_LOGI("ARKUI_MOUSE #%d act=%d btn=%d pos=%.1f,%.1f raw=%.1f,%.1f(%d) area=%.0fx%.0f lock=%d->%d inGame=%d",
                    mlog, act, btn, x, y, rdx, rdy, has_raw ? 1 : 0, aw, ah,
                    was_locked ? 1 : 0, locked_now ? 1 : 0, g_input.in_gameplay() ? 1 : 0);
        }
        if (locked_now != was_locked) {
            bool want_follow = locked_now && (g_win_mouse_btns.load() != 0);
            do_lock_cursor(g_main_win_id.load(), locked_now, want_follow);
        }
    }
    napi_value ret;
    napi_create_int32(env, locked_now ? 1 : 0, &ret);
    return ret;
}

napi_value js_wheel_event(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        double v = 0.0, h = 0.0;
        napi_get_value_double(env, args[0], &v);
        napi_get_value_double(env, args[1], &h);
        g_input.on_wheel(static_cast<float>(v), static_cast<float>(h));
    }
    return nullptr;
}

napi_value js_lock_cursor(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t rc = -1;
    if (argc >= 2) {
        int32_t wid = -1;
        bool lock = false;
        napi_get_value_int32(env, args[0], &wid);
        napi_get_value_bool(env, args[1], &lock);
        if (wid >= 0) { g_main_win_id.store(wid); ensure_win_mouse_filter(wid); }
        g_input.set_cursor_locked(lock);
        rc = do_lock_cursor(g_main_win_id.load(), lock);
    }
    napi_value ret;
    napi_create_int32(env, rc, &ret);
    return ret;
}

napi_value js_poll_cursor_locked(napi_env env, napi_callback_info info) {
    bool lock_changed = false;
    bool new_lock = false;
    uint32_t state = g_input.poll_mouse_state(lock_changed, new_lock);
    if (lock_changed) {
        bool want_follow = new_lock && (g_win_mouse_btns.load() != 0);
        do_lock_cursor(g_main_win_id.load(), new_lock, want_follow);
    }
    napi_value ret;
    napi_create_uint32(env, state, &ret);
    return ret;
}

napi_value js_exit_mouse_mode(napi_env env, napi_callback_info info) {
    bool was = g_input.cursor_locked();
    g_win_mouse_btns.store(0);
    g_win_last_x = -1;
    g_win_last_y = -1;
    g_input.exit_mouse_mode();
    if (was) do_lock_cursor(g_main_win_id.load(), false);
    return nullptr;
}

napi_value js_gamepad_state(napi_env env, napi_callback_info info) {
    napi_value ret;
    napi_create_int32(env, rf::shims::gamepad_ohos_state(), &ret);
    return ret;
}

napi_value js_set_sens(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        double ms = 1.0, ls = 1.0;
        napi_get_value_double(env, args[0], &ms);
        napi_get_value_double(env, args[1], &ls);
        g_input.set_mouse_sens(static_cast<float>(ms));
        g_input.set_look_sens(static_cast<float>(ls));
    }
    return nullptr;
}

napi_value js_mouse_delta(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        int32_t dx = 0, dy = 0;
        uint32_t mask = 0;
        napi_get_value_int32(env, args[0], &dx);
        napi_get_value_int32(env, args[1], &dy);
        napi_get_value_uint32(env, args[2], &mask);
        g_input.on_mouse_delta(dx, dy, mask);
    }
    return nullptr;
}

napi_value js_gyro_delta(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        double dx = 0.0, dy = 0.0;
        bool ads_only = false;
        napi_get_value_double(env, args[0], &dx);
        napi_get_value_double(env, args[1], &dy);
        if (argc >= 3) {
            napi_get_value_bool(env, args[2], &ads_only);
        }
        g_input.on_gyro_delta(static_cast<float>(dx), static_cast<float>(dy), ads_only);
    }
    return nullptr;
}

napi_value js_pad_state(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 5) {
        uint32_t btns = 0;
        double lx = 0.0, ly = 0.0, rx = 0.0, ry = 0.0;
        napi_get_value_uint32(env, args[0], &btns);
        napi_get_value_double(env, args[1], &lx);
        napi_get_value_double(env, args[2], &ly);
        napi_get_value_double(env, args[3], &rx);
        napi_get_value_double(env, args[4], &ry);
        g_input.set_virtual_pad(btns, static_cast<float>(lx), static_cast<float>(ly),
                                static_cast<float>(rx), static_cast<float>(ry));
    }
    return nullptr;
}

napi_value js_list_mods(napi_env env, napi_callback_info info) {
    std::vector<std::string> mods;
    if (!g_game_dir.empty()) {
        std::string mdir = find_dir_ci(g_game_dir, "mods");
        if (!mdir.empty()) {
            if (DIR* d = opendir(mdir.c_str())) {
                while (struct dirent* ent = readdir(d)) {
                    if (ent->d_name[0] == '.') continue;
                    std::string full = mdir + "/" + ent->d_name;
                    struct stat st {};
                    if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                        mods.emplace_back(ent->d_name);
                    }
                }
                closedir(d);
            }
        }
    }
    std::sort(mods.begin(), mods.end());
    std::string joined;
    for (size_t i = 0; i < mods.size(); ++i) {
        if (i > 0) joined += "\n";
        joined += mods[i];
    }
    napi_value ret;
    napi_create_string_utf8(env, joined.c_str(), joined.size(), &ret);
    return ret;
}

napi_value js_get_mod(napi_env env, napi_callback_info info) {
    napi_value ret;
    napi_create_string_utf8(env, g_mod_name.c_str(), g_mod_name.size(), &ret);
    return ret;
}

napi_value js_set_mod(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        g_mod_name = get_napi_string(env, args[0]);
        write_small_cfg("rf_mod.txt", g_mod_name);
        RF_LOGI("Active mod set to '%s' (takes effect on next launch)", g_mod_name.c_str());
    }
    return nullptr;
}

napi_value js_list_custom_levels(napi_env env, napi_callback_info info) {
    std::set<std::string> levels;
    if (!g_game_dir.empty()) {
        std::string um = find_dir_ci(g_game_dir, "user_maps");
        if (!um.empty()) {
            collect_rfl_names_in_dir(find_dir_ci(um, "single"), levels);
            collect_rfl_names_in_dir(find_dir_ci(um, "multi"), levels);
        }
    }
    std::string joined;
    bool first = true;
    for (const auto& l : levels) {
        if (!first) joined += "\n";
        first = false;
        joined += l;
    }
    napi_value ret;
    napi_create_string_utf8(env, joined.c_str(), joined.size(), &ret);
    return ret;
}

napi_value js_set_launch_level(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        g_launch_level = get_napi_string(env, args[0]);
        write_small_cfg("rf_level.txt", g_launch_level);
        RF_LOGI("Queued custom level '%s' for next launch", g_launch_level.c_str());
    }
    return nullptr;
}

napi_value js_get_lan_ip(napi_env env, napi_callback_info info) {
    std::string ip = rf::shims::get_local_lan_ip();
    napi_value ret;
    napi_create_string_utf8(env, ip.c_str(), ip.size(), &ret);
    return ret;
}

napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        { "start", nullptr, js_start, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stop", nullptr, js_stop, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "focus", nullptr, js_focus, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "displaySize", nullptr, js_display_size, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "refresh", nullptr, js_refresh, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "statusText", nullptr, js_status_text, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "gpuInfo", nullptr, js_gpu_info, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isExited", nullptr, js_is_exited, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "fps", nullptr, js_fps, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setResolution", nullptr, js_set_resolution, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getResolution", nullptr, js_get_resolution, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "keyEvent", nullptr, js_key_event, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "mouseEvent", nullptr, js_mouse_event, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "wheelEvent", nullptr, js_wheel_event, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "lockCursor", nullptr, js_lock_cursor, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "pollCursorLocked", nullptr, js_poll_cursor_locked, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "exitMouseMode", nullptr, js_exit_mouse_mode, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "gamepadState", nullptr, js_gamepad_state, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setSens", nullptr, js_set_sens, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "mouseDelta", nullptr, js_mouse_delta, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "gyroDelta", nullptr, js_gyro_delta, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "padState", nullptr, js_pad_state, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listMods", nullptr, js_list_mods, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getMod", nullptr, js_get_mod, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setMod", nullptr, js_set_mod, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listCustomLevels", nullptr, js_list_custom_levels, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setLaunchLevel", nullptr, js_set_launch_level, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getLanIp", nullptr, js_get_lan_ip, nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    napi_value xobj = nullptr;
    OH_NativeXComponent* xc = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xobj) == napi_ok &&
        napi_unwrap(env, xobj, reinterpret_cast<void**>(&xc)) == napi_ok && xc) {
        OH_NativeXComponent_RegisterCallback(xc, &g_xc_cb);
        OH_NativeXComponent_RegisterMouseEventCallback(xc, &g_xc_mouse_cb);
        RF_LOGI("Registered XComponent surface + touch + native mouse callbacks");
    }
    return exports;
}

napi_module g_rf_module = {
    1,
    0,
    nullptr,
    Init,
    "rf1",
    nullptr,
    { 0 }
};

} // namespace

extern "C" __attribute__((constructor)) void register_rf1_module(void) {
    napi_module_register(&g_rf_module);
}
