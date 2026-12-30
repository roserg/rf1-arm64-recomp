#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include "recomp/rf_recomp_rt.h"
#include "shims/audio_android.h"
#include "shims/gr_gles3.h"
#include "shims/input_shim.h"
#include "shims/win32_shims.h"
#include "vm/pe_loader.h"
#include "vm/rf_vm.h"
#include "vm/vpp_reader.h"

#define RF_LOG_TAG "RF1"
#define RF_LOGI(fmt, ...) __android_log_print(ANDROID_LOG_INFO,  RF_LOG_TAG, fmt, ##__VA_ARGS__)
#define RF_LOGW(fmt, ...) __android_log_print(ANDROID_LOG_WARN,  RF_LOG_TAG, fmt, ##__VA_ARGS__)
#define RF_LOGE(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, RF_LOG_TAG, fmt, ##__VA_ARGS__)

namespace {

std::mutex g_mu;
std::condition_variable g_surf_cv;
ANativeWindow* g_window = nullptr;
bool g_egl_has_window = false;
int g_surf_w = 0;
int g_surf_h = 0;
std::atomic<bool> g_running{false};
std::atomic<bool> g_vm_running{false};
std::atomic<bool> g_game_exited{false};
std::atomic<bool> g_surface_dirty{false};
std::atomic<float> g_render_fps{0.0f};
std::atomic<int> g_target_w{1280};
std::atomic<int> g_target_h{800};
rf::vm::RfVm* g_active_vm = nullptr;
std::thread g_render_thread;
std::thread g_vm_thread;
rf::shims::GrGles3Renderer g_renderer;
rf::shims::AudioAndroid g_audio;
rf::shims::RfInputBridge g_input;

std::string g_files_dir;
std::string g_game_dir;
std::string g_mod_name;
std::string g_launch_level;
std::string g_gpu_info = "GLES3 initializing...";
std::string g_status_text = "Waiting for RF.exe game folder...";

static std::string jstr_to_std(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* c = env->GetStringUTFChars(js, nullptr);
    if (!c) return {};
    std::string out(c);
    env->ReleaseStringUTFChars(js, c);
    return out;
}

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

    // Standard compatibility patches (no optical CD drive on Android)
    vm.write_u8(0x004B31B6u, 0xEBu);     // No-CD drive check
    vm.write_u8(0x004B208Au, 0xEBu);     // Skip intro bik
    vm.write_u8(0x004B24FDu, 0xEBu);     // Skip intro bik
    vm.write_u32(0x0056A28Cu + 1u, 0u);  // Dash Faction heap crash fix

    rf::shims::Win32Environment win32(vm);
    win32.install();

    vm.hook_guest_address(0x0050BA90u, "rf::debug_error", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t a0 = v.stack_arg(0);
        uint32_t a1 = v.stack_arg(1);
        uint32_t a2 = v.stack_arg(2);
        std::string file = v.read_cstr(a0, 256);
        std::string text = v.read_cstr(a2, 256);
        v.logf("RF DEBUG ERROR caller=0x%08X [%s:%u]: %s", v.return_addr(), file.c_str(), a1, text.c_str());
        v.request_stop(-10);
        v.ret_cdecl(0);
    });

    g_renderer.init_assets(game_dir, active_mod);
    g_renderer.install_hooks(vm);
    g_audio.init(game_dir, active_mod);
    g_audio.install_hooks(vm);
    g_input.install_hooks(vm);
    rf::recomp::register_hot_native_functions(vm);
    rf::recomp::register_aot_recompiled_functions(vm);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_active_vm = &vm;
    }

    set_status("Running RF.exe (Android ARM64 AOT + GLES3)...");
    RF_LOGI("Starting RF.exe ARM64 AOT at %dx%d (%u VPPs, %u assets)",
            g_target_w.load(), g_target_h.load(), vpp.pack_count, vpp.total_entries);

    bool ok = rf::recomp::run_aot_from_winmain(vm, g_running);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_active_vm = nullptr;
    }
    g_audio.shutdown();
    if (g_input.cursor_locked()) {
        g_input.set_cursor_locked(false);
    }
    if (g_running.load()) {
        g_game_exited.store(true);
    }

    RF_LOGI("VM thread finished: ok=%d stopped=%d exit=%d flips=%llu sounds=%llu",
            ok ? 1 : 0, vm.stopped() ? 1 : 0, vm.exit_code(),
            static_cast<unsigned long long>(g_renderer.flip_count()),
            static_cast<unsigned long long>(g_audio.sounds_played()));
    g_renderer.reset_state();
}

void render_loop() {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = nullptr;
    ANativeWindow* bound_win = nullptr;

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
        if (bound_win) {
            ANativeWindow_release(bound_win);
            bound_win = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_egl_has_window = false;
        }
        g_surf_cv.notify_all();
    };

    auto init_egl = [&](ANativeWindow* win) -> bool {
        cleanup_egl();
        if (!win) return false;
        ANativeWindow_acquire(win);
        bound_win = win;

        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY) { cleanup_egl(); return false; }
        EGLint maj = 0, min = 0;
        if (!eglInitialize(dpy, &maj, &min)) { cleanup_egl(); return false; }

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
        EGLint fmt = 0;
        eglGetConfigAttrib(dpy, cfg, EGL_NATIVE_VISUAL_ID, &fmt);
        if (fmt != 0) {
            ANativeWindow_setBuffersGeometry(bound_win, 0, 0, fmt);
        }
        const EGLint ctx_attrs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 3,
            EGL_NONE
        };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx == EGL_NO_CONTEXT) { cleanup_egl(); return false; }
        surf = eglCreateWindowSurface(dpy, cfg, bound_win, nullptr);
        if (surf == EGL_NO_SURFACE) { cleanup_egl(); return false; }
        if (!eglMakeCurrent(dpy, surf, surf, ctx)) { cleanup_egl(); return false; }

        eglSwapInterval(dpy, 1);
        g_renderer.gl_init();

        const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        std::string info = std::string(renderer ? renderer : "Unknown GPU") + " (" +
                           std::string(version ? version : "GLES3") + ")";
        RF_LOGI("Android EGL/GLES3 ready: %s", info.c_str());
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_gpu_info = info;
            g_egl_has_window = true;
        }
        g_surf_cv.notify_all();
        return true;
    };

    double fps_t = now_sec();
    int frames = 0;

    while (g_running.load()) {
        if (g_surface_dirty.exchange(false)) {
            ANativeWindow* win = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                win = g_window;
                if (win) ANativeWindow_acquire(win);
            }
            if (win) {
                init_egl(win);
                ANativeWindow_release(win);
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

} // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_com_rf1_mobile_RfNative_start(
    JNIEnv* env, jclass, jstring jFilesDir, jstring jGameDir, jint defaultW, jint defaultH) {
    g_files_dir = jstr_to_std(env, jFilesDir);
    g_game_dir = jstr_to_std(env, jGameDir);
    if (defaultW >= 640 && defaultW <= 4096 && defaultH >= 480 && defaultH <= 4096) {
        g_target_w.store(defaultW);
        g_target_h.store(defaultH);
        g_renderer.set_target_resolution(defaultW, defaultH);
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
    return 1;
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_stop(JNIEnv*, jclass) {
    if (g_running.exchange(false)) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_active_vm) g_active_vm->request_stop(0);
        }
        if (g_vm_thread.joinable()) g_vm_thread.join();
        if (g_render_thread.joinable()) g_render_thread.join();
    }
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_surfaceCreated(
    JNIEnv* env, jclass, jobject surface, jint w, jint h) {
    ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_window) ANativeWindow_release(g_window);
        g_window = win;
        g_surf_w = (w > 0) ? w : (win ? ANativeWindow_getWidth(win) : 0);
        g_surf_h = (h > 0) ? h : (win ? ANativeWindow_getHeight(win) : 0);
    }
    g_input.set_surface_size(g_surf_w, g_surf_h);
    g_surface_dirty.store(true);
    RF_LOGI("Android Surface created: %dx%d", g_surf_w, g_surf_h);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_surfaceChanged(
    JNIEnv*, jclass, jint w, jint h) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_surf_w = w;
        g_surf_h = h;
    }
    g_input.set_surface_size(w, h);
    RF_LOGI("Android Surface changed: %dx%d", w, h);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_surfaceDestroyed(JNIEnv*, jclass) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_window) {
            ANativeWindow_release(g_window);
            g_window = nullptr;
        }
        g_surf_w = 0;
        g_surf_h = 0;
    }
    g_surface_dirty.store(true);
    if (g_running.load()) {
        std::unique_lock<std::mutex> lk(g_mu);
        g_surf_cv.wait_for(lk, std::chrono::milliseconds(500), []() {
            return !g_egl_has_window || !g_running.load();
        });
    }
    RF_LOGI("Android Surface destroyed");
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setFocus(JNIEnv*, jclass, jboolean focused) {
    if (!focused) {
        g_input.clear_all_inputs();
        if (g_input.cursor_locked()) {
            g_input.set_cursor_locked(false);
        }
    }
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_statusText(JNIEnv* env, jclass) {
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
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_gpuInfo(JNIEnv* env, jclass) {
    std::string s;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = g_gpu_info;
    }
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT jboolean JNICALL Java_com_rf1_mobile_RfNative_isExited(JNIEnv*, jclass) {
    return g_game_exited.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jdouble JNICALL Java_com_rf1_mobile_RfNative_fps(JNIEnv*, jclass) {
    return static_cast<jdouble>(g_renderer.game_fps());
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setResolution(JNIEnv*, jclass, jint w, jint h) {
    if (w >= 640 && w <= 4096 && h >= 480 && h <= 4096) {
        g_target_w.store(w);
        g_target_h.store(h);
        g_renderer.set_target_resolution(w, h);
        save_resolution(w, h);
        RF_LOGI("Target resolution updated to %dx%d", w, h);
    }
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_getResolution(JNIEnv* env, jclass) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%dx%d", g_target_w.load(), g_target_h.load());
    return env->NewStringUTF(buf);
}

JNIEXPORT jint JNICALL Java_com_rf1_mobile_RfNative_keyEvent(
    JNIEnv*, jclass, jint androidKeyCode, jboolean down) {
    bool toggle_lock = false;
    bool handled = g_input.on_android_key(androidKeyCode, down == JNI_TRUE, &toggle_lock);
    if (toggle_lock) {
        bool next_lock = !g_input.cursor_locked();
        g_input.set_manual_unlock(!next_lock);
        g_input.set_cursor_locked(next_lock);
        return 2; // Signal Kotlin to toggle Android pointer capture
    }
    return handled ? 1 : 0;
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_touchPoint(
    JNIEnv*, jclass, jint id, jfloat x, jfloat y, jint action) {
    // action: 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL
    g_input.on_touch_point(id, x, y, action);
}

JNIEXPORT jboolean JNICALL Java_com_rf1_mobile_RfNative_mouseEvent(
    JNIEnv*, jclass, jint act, jint btn, jfloat x, jfloat y,
    jfloat rdx, jfloat rdy, jboolean hasRaw, jfloat areaW, jfloat areaH) {
    bool locked = g_input.on_mouse_event(
        act, btn, x, y, rdx, rdy, hasRaw == JNI_TRUE, areaW, areaH, false);
    return locked ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_wheelEvent(
    JNIEnv*, jclass, jfloat v, jfloat h) {
    g_input.on_wheel(v, h);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setCursorLocked(
    JNIEnv*, jclass, jboolean lock) {
    g_input.set_cursor_locked(lock == JNI_TRUE);
}

JNIEXPORT jint JNICALL Java_com_rf1_mobile_RfNative_pollMouseState(JNIEnv*, jclass) {
    bool changed = false;
    bool new_lock = false;
    uint32_t st = g_input.poll_mouse_state(changed, new_lock);
    return static_cast<jint>(st);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_exitMouseMode(JNIEnv*, jclass) {
    g_input.exit_mouse_mode();
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setSens(
    JNIEnv*, jclass, jfloat mouseSens, jfloat lookSens) {
    g_input.set_mouse_sens(mouseSens);
    g_input.set_look_sens(lookSens);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_mouseDelta(
    JNIEnv*, jclass, jint dx, jint dy, jint buttonsMask) {
    g_input.on_mouse_delta(dx, dy, static_cast<uint32_t>(buttonsMask));
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_gyroDelta(
    JNIEnv*, jclass, jfloat dx, jfloat dy) {
    g_input.on_gyro_delta(dx, dy);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_virtualPadState(
    JNIEnv*, jclass, jint buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry) {
    g_input.set_virtual_pad(static_cast<uint32_t>(buttons), lx, ly, rx, ry);
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_physicalPadState(
    JNIEnv*, jclass, jint buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry) {
    g_input.set_physical_pad(static_cast<uint32_t>(buttons), lx, ly, rx, ry);
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_listMods(JNIEnv* env, jclass) {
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
    return env->NewStringUTF(joined.c_str());
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_getMod(JNIEnv* env, jclass) {
    return env->NewStringUTF(g_mod_name.c_str());
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setMod(JNIEnv* env, jclass, jstring jMod) {
    g_mod_name = jstr_to_std(env, jMod);
    write_small_cfg("rf_mod.txt", g_mod_name);
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_listCustomLevels(JNIEnv* env, jclass) {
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
    return env->NewStringUTF(joined.c_str());
}

JNIEXPORT void JNICALL Java_com_rf1_mobile_RfNative_setLaunchLevel(JNIEnv* env, jclass, jstring jLvl) {
    g_launch_level = jstr_to_std(env, jLvl);
    write_small_cfg("rf_level.txt", g_launch_level);
}

JNIEXPORT jstring JNICALL Java_com_rf1_mobile_RfNative_getLanIp(JNIEnv* env, jclass) {
    std::string ip = rf::shims::get_local_lan_ip();
    return env->NewStringUTF(ip.c_str());
}

} // extern "C"
