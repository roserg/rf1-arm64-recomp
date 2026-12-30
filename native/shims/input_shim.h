#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <vector>

#include "shims/gamepad_ohos.h"
#include "vm/rf_vm.h"

namespace rf::shims {

// Unified HarmonyOS touch / virtual stick / physical gamepad (GameControllerKit) /
// physical keyboard & mouse (with raw delta & cursor lock) bridge into Red Faction v1.20.
class RfInputBridge {
public:
    void set_surface_size(int w, int h) {
        std::lock_guard<std::mutex> lk(mu_);
        surf_w_ = (w > 0) ? w : 1;
        surf_h_ = (h > 0) ? h : 1;
    }

    void set_mouse_sens(float s) {
        std::lock_guard<std::mutex> lk(mu_);
        mouse_sens_ = std::clamp(s, 0.2f, 4.0f);
    }

    void set_look_sens(float s) {
        std::lock_guard<std::mutex> lk(mu_);
        look_sens_ = std::clamp(s, 0.2f, 4.0f);
    }

    bool in_gameplay() const {
        return in_gameplay_atomic_.load(std::memory_order_relaxed);
    }

    bool cursor_locked() const {
        return cursor_locked_atomic_.load(std::memory_order_relaxed);
    }

    void set_cursor_locked(bool lock) {
        std::lock_guard<std::mutex> lk(mu_);
        cursor_locked_ = lock;
        cursor_locked_atomic_.store(lock, std::memory_order_relaxed);
        last_mouse_vp_valid_ = false;
        if (lock) {
            lock_time_ns_ = now_ns();
        }
    }

    // Returns desired state transitions for ArkTS cursor lock & system pointer visibility
    // Bit 0: cursor_locked, Bit 1: in_gameplay, Bit 2: mouse_active
    uint32_t poll_mouse_state(bool& out_lock_changed, bool& out_new_lock) {
        std::lock_guard<std::mutex> lk(mu_);
        out_lock_changed = false;
        out_new_lock = cursor_locked_;
        if (cursor_locked_ && !in_gameplay_) {
            // Left gameplay -> RF menu: unlock cursor automatically
            cursor_locked_ = false;
            cursor_locked_atomic_.store(false, std::memory_order_relaxed);
            last_mouse_vp_valid_ = false;
            out_lock_changed = true;
            out_new_lock = false;
        } else if (!cursor_locked_ && in_gameplay_ && mouse_active_ && !manual_unlock_) {
            // Entered gameplay while using physical mouse -> auto-lock cursor for FPS aiming!
            cursor_locked_ = true;
            cursor_locked_atomic_.store(true, std::memory_order_relaxed);
            lock_time_ns_ = now_ns();
            last_mouse_vp_valid_ = false;
            out_lock_changed = true;
            out_new_lock = true;
        }
        return (cursor_locked_ ? 1u : 0u) | (in_gameplay_ ? 2u : 0u) | (mouse_active_ ? 4u : 0u);
    }

    void set_manual_unlock(bool u) {
        std::lock_guard<std::mutex> lk(mu_);
        manual_unlock_ = u;
    }

    void exit_mouse_mode() {
        std::lock_guard<std::mutex> lk(mu_);
        mouse_active_ = false;
        manual_unlock_ = false;
        if (cursor_locked_) {
            cursor_locked_ = false;
            cursor_locked_atomic_.store(false, std::memory_order_relaxed);
        }
        last_mouse_vp_valid_ = false;
    }

    void clear_all_inputs() {
        std::lock_guard<std::mutex> lk(mu_);
        has_last_touch_ = false;
        look_touch_id_ = -1;
        last_mouse_vp_valid_ = false;
        pending_dx_ = 0;
        pending_dy_ = 0;
        pending_dz_ = 0;
        dx_rem_ = 0.0f;
        dy_rem_ = 0.0f;
        phys_btns_ = 0;
        phys_lx_ = phys_ly_ = phys_rx_ = phys_ry_ = 0.0f;
        virt_btns_ = 0;
        virt_lx_ = virt_ly_ = virt_rx_ = virt_ry_ = 0.0f;
        for (int i = 0; i < 5; ++i) {
            if (btn_down_[i]) {
                btn_down_[i] = false;
                btn_up_count_[i]++;
            }
        }
        // Release any currently held keys
        for (int sc = 1; sc < 256; ++sc) {
            if (key_held_[sc]) {
                key_held_[sc] = false;
                key_events_.push_back({ static_cast<uint8_t>(sc), false });
            }
        }
        prev_pad_btns_ = 0;
        for (int i = 0; i < 4; ++i) pad_dir_held_[i] = false;
    }

    // Multi-touch safe XComponent touch handler (screen drag look in gameplay, menu tap in menus).
    // Strictly tracks a single pointer ID (look_touch_id_) so simultaneous virtual-stick/button
    // touches or two-finger gestures NEVER cross-contaminate deltas or teleport the camera.
    void on_touch_point(int32_t id, float x, float y, int type) {
        // OH_NATIVEXCOMPONENT_DOWN=0, UP=1, MOVE=2, CANCEL=3
        std::lock_guard<std::mutex> lk(mu_);
        // Ignore mirrored touch events produced by a physical mouse click/drag
        if (cursor_locked_ || (now_ns() - last_mouse_ev_ns_ < 120000000ull)) {
            return;
        }
        int gx = static_cast<int>(x * static_cast<float>(game_w_) / static_cast<float>(surf_w_));
        int gy = static_cast<int>(y * static_cast<float>(game_h_) / static_cast<float>(surf_h_));
        gx = std::clamp(gx, 0, game_w_ - 1);
        gy = std::clamp(gy, 0, game_h_ - 1);

        if (type == 0) { // DOWN
            if (look_touch_id_ >= 0 && look_touch_id_ != id) {
                return; // Another finger already owns look/tap; ignore secondary finger!
            }
            look_touch_id_ = id;
            touch_down_ns_ = now_ns();
            int prev_x = mouse_x_;
            int prev_y = mouse_y_;
            touch_down_gx_ = gx;
            touch_down_gy_ = gy;
            last_gx_ = gx;
            last_gy_ = gy;
            has_last_touch_ = true;
            dragged_ = false;
            mouse_x_ = gx;
            mouse_y_ = gy;
            mouse_moved_ = true;
            if (!in_gameplay_) {
                // Feed non-zero delta so RF's menu UI immediately updates hover before click!
                int ddx = gx - prev_x;
                int ddy = gy - prev_y;
                if (ddx == 0 && ddy == 0) ddx = 1;
                pending_dx_ += ddx;
                pending_dy_ += ddy;
                set_mouse_btn_locked(0, true);
            }
        } else if (type == 2) { // MOVE
            if (look_touch_id_ < 0 || id != look_touch_id_) {
                return; // Only follow the active look pointer!
            }
            if (has_last_touch_) {
                int dx = gx - last_gx_;
                int dy = gy - last_gy_;
                if (std::abs(gx - touch_down_gx_) > 6 || std::abs(gy - touch_down_gy_) > 6) {
                    dragged_ = true;
                }
                if (in_gameplay_) {
                    // Guard against any spurious OS coordinate jump
                    dx = std::clamp(dx, -200, 200);
                    dy = std::clamp(dy, -200, 200);
                    dx_rem_ += static_cast<float>(dx) * 2.0f * look_sens_;
                    dy_rem_ += static_cast<float>(dy) * 2.0f * look_sens_;
                    flush_rem_locked();
                }
            }
            last_gx_ = gx;
            last_gy_ = gy;
            mouse_x_ = gx;
            mouse_y_ = gy;
            mouse_moved_ = true;
        } else if (type == 1 || type == 3) { // UP / CANCEL
            if (type == 1 && look_touch_id_ >= 0 && id != look_touch_id_) {
                return; // Secondary finger lifted; keep tracking primary look finger!
            }
            look_touch_id_ = -1;
            has_last_touch_ = false;
            if (in_gameplay_) {
                if (!dragged_ && type == 1 && (now_ns() - touch_down_ns_) < 200000000ull) {
                    // Quick tap in gameplay = single fire pulse
                    btn_down_count_[0]++;
                    btn_up_count_[0]++;
                }
            } else {
                set_mouse_btn_locked(0, false);
            }
        }
    }

    // Direct high-resolution physical-pixel mouse delta from WindowManager MouseEventFilter
    // while a mouse button is held in locked gameplay (1:1 scale with rawDeltaX/Y + zero borders).
    void on_win_drag_delta(float dx_px, float dy_px) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!cursor_locked_ || !in_gameplay_) return;
        uint64_t now = now_ns();
        last_mouse_ev_ns_ = now;
        last_win_drag_ns_ = now;
        mouse_active_ = true;
        if (dx_px != 0.0f || dy_px != 0.0f) {
            dx_rem_ += dx_px * 2.2f * mouse_sens_;
            dy_rem_ += dy_px * 2.2f * mouse_sens_;
            flush_rem_locked();
        }
    }

    void end_win_drag() {
        std::lock_guard<std::mutex> lk(mu_);
        last_win_drag_ns_ = 0;
    }

    // Physical Mouse handler from ArkUI .onMouse(...) or XComponent mouse callback
    // act: 1=Press, 2=Release, 3=Move; btn: 1=Left, 2=Right, 3=Middle, 4=Back, 5=Forward
    // Returns true if cursor should now be locked.
    bool on_mouse_event(int act, int btn, float x_vp, float y_vp,
                        float raw_dx, float raw_dy, bool has_raw,
                        float area_w, float area_h, bool from_xc = false) {
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t now = now_ns();
        // Deduplicate XComponent native mouse callback:
        // - Buttons (Press/Release) dedup against any recent ArkUI mouse event (250ms) to avoid double-clicks.
        // - Move dedups ONLY against recent non-zero ArkUI moves (25ms), so if ArkUI stops sending
        //   MouseAction.Move while LMB is held, XComponent native mouse moves still pass through!
        if (from_xc) {
            if (act == 3) {
                if (last_arkui_mouse_ns_ != 0 && (now - last_arkui_mouse_ns_) < 25000000ull) {
                    return cursor_locked_;
                }
            } else {
                if (last_arkui_btn_ns_ != 0 && (now - last_arkui_btn_ns_) < 250000000ull) {
                    return cursor_locked_;
                }
            }
        } else {
            if (act == 3) {
                bool moved_now = has_raw ? (raw_dx != 0.0f || raw_dy != 0.0f)
                                         : (!last_mouse_vp_valid_ || x_vp != last_mx_vp_ || y_vp != last_my_vp_);
                if (moved_now) {
                    last_arkui_mouse_ns_ = now;
                }
            } else {
                last_arkui_btn_ns_ = now;
            }
        }
        last_mouse_ev_ns_ = now;
        mouse_active_ = true;
        float aw = (area_w > 1.0f) ? area_w : static_cast<float>(surf_w_);
        float ah = (area_h > 1.0f) ? area_h : static_cast<float>(surf_h_);

        int gx = std::clamp(static_cast<int>(x_vp * static_cast<float>(game_w_) / aw), 0, game_w_ - 1);
        int gy = std::clamp(static_cast<int>(y_vp * static_cast<float>(game_h_) / ah), 0, game_h_ - 1);

        if (!in_gameplay_) {
            // Menu mode: always unlocked, direct absolute cursor + REAL mouse_dx/mouse_dy so RF highlights menu items on hover!
            if (cursor_locked_) {
                cursor_locked_ = false;
                cursor_locked_atomic_.store(false, std::memory_order_relaxed);
            }
            manual_unlock_ = false;
            int prev_x = mouse_x_;
            int prev_y = mouse_y_;
            mouse_x_ = gx;
            mouse_y_ = gy;
            mouse_moved_ = true;
            pending_dx_ += (gx - prev_x);
            pending_dy_ += (gy - prev_y);
            last_mx_vp_ = x_vp;
            last_my_vp_ = y_vp;
            last_mouse_vp_valid_ = true;

            if (act == 1 || act == 2) {
                bool down = (act == 1);
                if (btn == 1) set_mouse_btn_locked(0, down);
                else if (btn == 2) set_mouse_btn_locked(1, down);
                else if (btn == 3) set_mouse_btn_locked(2, down);
            }
            return false;
        }

        // Gameplay mode
        if (act == 1) { // Press
            if (!cursor_locked_) {
                // Click inside gameplay viewport locks the cursor for FPS aiming
                manual_unlock_ = false;
                cursor_locked_ = true;
                cursor_locked_atomic_.store(true, std::memory_order_relaxed);
                lock_time_ns_ = now;
                last_mx_vp_ = x_vp;
                last_my_vp_ = y_vp;
                last_mouse_vp_valid_ = true;
                return true;
            }
            if (lock_time_ns_ && (now - lock_time_ns_) < 80000000ull) {
                return true; // Swallow duplicate press from the click that locked the cursor
            }
            last_mx_vp_ = x_vp;
            last_my_vp_ = y_vp;
            last_mouse_vp_valid_ = true;
            apply_gameplay_mouse_btn_locked(btn, true);
        } else if (act == 2) { // Release
            apply_gameplay_mouse_btn_locked(btn, false);
        } else if (act == 3) { // Move
            if (!cursor_locked_ && !manual_unlock_) {
                // Auto-lock on first mouse move inside gameplay!
                cursor_locked_ = true;
                cursor_locked_atomic_.store(true, std::memory_order_relaxed);
                lock_time_ns_ = now;
                last_mx_vp_ = x_vp;
                last_my_vp_ = y_vp;
                last_mouse_vp_valid_ = true;
                return true;
            }
            if (cursor_locked_) {
                // If WindowManager MouseEventFilter already delivered full-resolution drag deltas
                // within the last 40ms, skip redundant lower-res TouchType.Move deltas!
                if (!from_xc && !has_raw && last_win_drag_ns_ != 0 && (now - last_win_drag_ns_) < 40000000ull) {
                    last_mx_vp_ = x_vp;
                    last_my_vp_ = y_vp;
                    last_mouse_vp_valid_ = true;
                    return cursor_locked_;
                }
                // Also skip TouchType.Move (which passes vp delta with has_raw=true from Index.ets)
                // when WindowManager drag delta is actively driving LMB-held rotation.
                if (!from_xc && last_win_drag_ns_ != 0 && (now - last_win_drag_ns_) < 40000000ull) {
                    last_mx_vp_ = x_vp;
                    last_my_vp_ = y_vp;
                    last_mouse_vp_valid_ = true;
                    return cursor_locked_;
                }
                float dx = 0.0f, dy = 0.0f;
                if (has_raw && (raw_dx != 0.0f || raw_dy != 0.0f)) {
                    dx = raw_dx;
                    dy = raw_dy;
                } else if (last_mouse_vp_valid_) {
                    float fx = x_vp - last_mx_vp_;
                    float fy = y_vp - last_my_vp_;
                    if (std::fabs(fx) < 350.0f && std::fabs(fy) < 350.0f) {
                        dx = fx;
                        dy = fy;
                    }
                }
                last_mx_vp_ = x_vp;
                last_my_vp_ = y_vp;
                last_mouse_vp_valid_ = true;
                if (dx != 0.0f || dy != 0.0f) {
                    dx_rem_ += dx * 2.2f * mouse_sens_;
                    dy_rem_ += dy * 2.2f * mouse_sens_;
                    flush_rem_locked();
                }
            } else {
                last_mx_vp_ = x_vp;
                last_my_vp_ = y_vp;
                last_mouse_vp_valid_ = true;
            }
        }
        return cursor_locked_;
    }

    // Mouse scroll wheel (v > 0 = scroll down, v < 0 = scroll up)
    // Uses accumulator + 160ms detent cooldown so 1 physical wheel notch = exactly 1 weapon step.
    void on_wheel(float v, float /*h*/) {
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t now = now_ns();
        last_mouse_ev_ns_ = now;
        if (std::fabs(v) < 0.01f) return;
        // Reset accumulator if direction reversed or scroll paused >300ms
        if ((wheel_acc_ > 0.0f && v < 0.0f) || (wheel_acc_ < 0.0f && v > 0.0f) ||
            (last_wheel_ev_ns_ != 0 && (now - last_wheel_ev_ns_) > 300000000ull)) {
            wheel_acc_ = 0.0f;
        }
        last_wheel_ev_ns_ = now;
        wheel_acc_ += v;
        if (std::fabs(wheel_acc_) >= 14.0f) {
            if (last_wheel_fire_ns_ == 0 || (now - last_wheel_fire_ns_) >= 160000000ull) {
                pending_dz_ = (wheel_acc_ > 0.0f) ? 120 : -120;
                last_wheel_fire_ns_ = now;
            }
            wheel_acc_ = 0.0f;
        }
    }

    void on_mouse_delta(int dx, int dy, uint32_t buttons_mask) {
        std::lock_guard<std::mutex> lk(mu_);
        pending_dx_ += dx;
        pending_dy_ += dy;
        mouse_x_ = std::clamp(mouse_x_ + dx, 0, game_w_ - 1);
        mouse_y_ = std::clamp(mouse_y_ + dy, 0, game_h_ - 1);
        mouse_moved_ = true;
        for (int b = 0; b < 5; ++b) {
            bool down = (buttons_mask & (1u << b)) != 0;
            set_mouse_btn_locked(b, down);
        }
    }

    // Gyroscope aiming delta (applied only in 3D gameplay, never interferes with menus or buttons)
    void on_gyro_delta(float dx, float dy, bool ads_only = false) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!in_gameplay_) return;
        if (ads_only) {
            constexpr uint32_t kAdsFirePadMask = (1u << 6) | (1u << 8) | (1u << 9); // L | ZL | ZR
            bool active = btn_down_[0] || btn_down_[1] || ((phys_btns_ & kAdsFirePadMask) != 0);
            if (!active) return;
        }
        if (dx != 0.0f || dy != 0.0f) {
            dx_rem_ += std::clamp(dx, -250.0f, 250.0f);
            dy_rem_ += std::clamp(dy, -250.0f, 250.0f);
            flush_rem_locked();
        }
    }

    // Physical Bluetooth/USB Gamepad state (GameControllerKit)
    void set_physical_pad(uint32_t buttons, float lx, float ly, float rx, float ry) {
        std::lock_guard<std::mutex> lk(mu_);
        phys_btns_ = buttons;
        phys_lx_ = std::clamp(lx, -1.0f, 1.0f);
        phys_ly_ = std::clamp(ly, -1.0f, 1.0f);
        phys_rx_ = std::clamp(rx, -1.0f, 1.0f);
        phys_ry_ = std::clamp(ry, -1.0f, 1.0f);
    }

    // On-screen virtual thumbstick / pad buttons state (ArkTS)
    void set_virtual_pad(uint32_t buttons, float lx, float ly, float rx, float ry) {
        std::lock_guard<std::mutex> lk(mu_);
        virt_btns_ = buttons;
        virt_lx_ = std::clamp(lx, -1.0f, 1.0f);
        virt_ly_ = std::clamp(ly, -1.0f, 1.0f);
        virt_rx_ = std::clamp(rx, -1.0f, 1.0f);
        virt_ry_ = std::clamp(ry, -1.0f, 1.0f);
    }

    // Map HarmonyOS KeyCode -> Red Faction PC AT scancode (complete US PC layout)
    static uint8_t ohos_keycode_to_rf_scancode(int32_t kc) {
        if (kc >= 2017 && kc <= 2042) { // A..Z
            static constexpr uint8_t kAZ[26] = {
                0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
                0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14,
                0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
            };
            return kAZ[kc - 2017];
        }
        if (kc >= 2000 && kc <= 2009) { // 0..9
            return (kc == 2000) ? 0x0Bu : static_cast<uint8_t>(0x02 + (kc - 2001));
        }
        if (kc >= 2090 && kc <= 2099) { // F1..F10
            return static_cast<uint8_t>(0x3B + (kc - 2090));
        }
        switch (kc) {
            case 2100: return 0x57; // F11
            case 2101: return 0x58; // F12
            case 2070: return 0x01; // ESC
            case 2054: return 0x1C; // ENTER
            case 2050: return 0x39; // SPACE
            case 2049: return 0x0F; // TAB
            case 2055: return 0x0E; // BACKSPACE
            case 2012: return 0xC8; // UP
            case 2013: return 0xD0; // DOWN
            case 2014: return 0xCB; // LEFT
            case 2015: return 0xCD; // RIGHT
            case 2047: return 0x2A; // LSHIFT
            case 2048: return 0x36; // RSHIFT
            case 2072: return 0x1D; // LCTRL
            case 2073: return 0x9D; // RCTRL
            case 2045: return 0x38; // LALT
            case 2046: return 0xB8; // RALT
            case 2056: return 0x29; // GRAVE (` / ~) -> RF console!
            case 2057: return 0x0C; // MINUS (-)
            case 2058: return 0x0D; // EQUALS (=)
            case 2059: return 0x1A; // LEFT_BRACKET ([)
            case 2060: return 0x1B; // RIGHT_BRACKET (])
            case 2061: return 0x2B; // BACKSLASH (\)
            case 2062: return 0x27; // SEMICOLON (;)
            case 2063: return 0x28; // APOSTROPHE (')
            case 2064: return 0x33; // COMMA (,)
            case 2065: return 0x34; // PERIOD (.)
            case 2066: return 0x35; // SLASH (/)
            case 2068: return 0xC9; // PAGE_UP
            case 2069: return 0xD1; // PAGE_DOWN
            case 2071: return 0xD3; // FORWARD_DEL
            case 2079: return 0xD2; // INSERT
            case 2080: return 0xC7; // HOME
            case 2081: return 0xCF; // END
            // Numpad
            case 2110: return 0x52; // NUMPAD_0
            case 2111: return 0x4F; // NUMPAD_1
            case 2112: return 0x50; // NUMPAD_2
            case 2113: return 0x51; // NUMPAD_3
            case 2114: return 0x4B; // NUMPAD_4
            case 2115: return 0x4C; // NUMPAD_5
            case 2116: return 0x4D; // NUMPAD_6
            case 2117: return 0x47; // NUMPAD_7
            case 2118: return 0x48; // NUMPAD_8
            case 2119: return 0x49; // NUMPAD_9
            case 2120: return 0xB5; // NUMPAD_DIVIDE
            case 2121: return 0x37; // NUMPAD_MULTIPLY
            case 2122: return 0x4A; // NUMPAD_SUBTRACT
            case 2123: return 0x4E; // NUMPAD_ADD
            case 2124: return 0x53; // NUMPAD_DOT
            case 2126: return 0x9C; // NUMPAD_ENTER
            default: return 0;
        }
    }

    // Returns true if key was handled (and sets out_toggle_lock if Alt/F1 requested lock toggle)
    bool on_key(int32_t ohos_keycode, bool down, bool* out_toggle_lock = nullptr) {
        if (out_toggle_lock) *out_toggle_lock = false;

        // Alt or F1 toggles mouse cursor lock while in gameplay
        if ((ohos_keycode == 2045 || ohos_keycode == 2046 || ohos_keycode == 2090) && down) {
            if (in_gameplay_atomic_.load(std::memory_order_relaxed)) {
                if (out_toggle_lock) *out_toggle_lock = true;
                return true;
            }
        }

        // ArkUI Gamepad KeyEvent fallback (2301..2316)
        uint32_t gp_bit = map_arkui_gamepad_key(ohos_keycode);
        if (gp_bit) {
            std::lock_guard<std::mutex> lk(mu_);
            if (down) key_gp_btns_ |= gp_bit;
            else key_gp_btns_ &= ~gp_bit;
            return true;
        }

        uint8_t sc = ohos_keycode_to_rf_scancode(ohos_keycode);
        if (!sc) return false;
        return on_scancode(sc, down);
    }

    // Map Android KeyEvent.KEYCODE_* -> Red Faction PC AT scancode (complete US PC layout)
    static uint8_t android_keycode_to_rf_scancode(int32_t kc) {
        if (kc >= 29 && kc <= 54) { // A..Z
            static constexpr uint8_t kAZ[26] = {
                0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
                0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14,
                0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
            };
            return kAZ[kc - 29];
        }
        if (kc >= 7 && kc <= 16) { // 0..9
            return (kc == 7) ? 0x0Bu : static_cast<uint8_t>(0x02 + (kc - 8));
        }
        if (kc >= 131 && kc <= 140) { // F1..F10
            return static_cast<uint8_t>(0x3B + (kc - 131));
        }
        switch (kc) {
            case 141: return 0x57; // F11
            case 142: return 0x58; // F12
            case 111: return 0x01; // ESCAPE
            case 66:  return 0x1C; // ENTER
            case 62:  return 0x39; // SPACE
            case 61:  return 0x0F; // TAB
            case 67:  return 0x0E; // DEL (Backspace)
            case 19:  return 0xC8; // DPAD_UP
            case 20:  return 0xD0; // DPAD_DOWN
            case 21:  return 0xCB; // DPAD_LEFT
            case 22:  return 0xCD; // DPAD_RIGHT
            case 59:  return 0x2A; // SHIFT_LEFT
            case 60:  return 0x36; // SHIFT_RIGHT
            case 113: return 0x1D; // CTRL_LEFT
            case 114: return 0x9D; // CTRL_RIGHT
            case 57:  return 0x38; // ALT_LEFT
            case 58:  return 0xB8; // ALT_RIGHT
            case 68:  return 0x29; // GRAVE (` / ~) -> RF console
            case 69:  return 0x0C; // MINUS
            case 70:  return 0x0D; // EQUALS
            case 71:  return 0x1A; // LEFT_BRACKET
            case 72:  return 0x1B; // RIGHT_BRACKET
            case 73:  return 0x2B; // BACKSLASH
            case 74:  return 0x27; // SEMICOLON
            case 75:  return 0x28; // APOSTROPHE
            case 55:  return 0x33; // COMMA
            case 56:  return 0x34; // PERIOD
            case 76:  return 0x35; // SLASH
            case 92:  return 0xC9; // PAGE_UP
            case 93:  return 0xD1; // PAGE_DOWN
            case 112: return 0xD3; // FORWARD_DEL
            case 124: return 0xD2; // INSERT
            case 122: return 0xC7; // MOVE_HOME
            case 123: return 0xCF; // MOVE_END
            // Numpad
            case 144: return 0x52; // NUMPAD_0
            case 145: return 0x4F; // NUMPAD_1
            case 146: return 0x50; // NUMPAD_2
            case 147: return 0x51; // NUMPAD_3
            case 148: return 0x4B; // NUMPAD_4
            case 149: return 0x4C; // NUMPAD_5
            case 150: return 0x4D; // NUMPAD_6
            case 151: return 0x47; // NUMPAD_7
            case 152: return 0x48; // NUMPAD_8
            case 153: return 0x49; // NUMPAD_9
            case 154: return 0xB5; // NUMPAD_DIVIDE
            case 155: return 0x37; // NUMPAD_MULTIPLY
            case 156: return 0x4A; // NUMPAD_SUBTRACT
            case 157: return 0x4E; // NUMPAD_ADD
            case 158: return 0x53; // NUMPAD_DOT
            case 160: return 0x9C; // NUMPAD_ENTER
            default: return 0;
        }
    }

    bool on_android_key(int32_t android_keycode, bool down, bool* out_toggle_lock = nullptr) {
        if (out_toggle_lock) *out_toggle_lock = false;
        // Alt or F1 toggles mouse pointer capture while in gameplay
        if ((android_keycode == 57 || android_keycode == 58 || android_keycode == 131) && down) {
            if (in_gameplay_atomic_.load(std::memory_order_relaxed)) {
                if (out_toggle_lock) *out_toggle_lock = true;
                return true;
            }
        }
        uint8_t sc = android_keycode_to_rf_scancode(android_keycode);
        if (!sc) return false;
        return on_scancode(sc, down);
    }

    bool on_scancode(uint8_t sc, bool down) {
        if (!sc) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (down && key_held_[sc]) {
            if (!in_gameplay_) {
                key_events_.push_back({ sc, true });
            }
            return true;
        }
        key_held_[sc] = down;
        key_events_.push_back({ sc, down });
        return true;
    }

    void install_hooks(rf::vm::RfVm& vm) {
        // Hook rf::mouse_eval_deltas (0x0051DC70) — called EVERY frame by RF's main loop!
        vm.hook_guest_address(0x0051DC70u, "rf::mouse_eval_deltas", [this](rf::vm::RfVm& v, uint32_t) {
            sync_to_vm(v);
            v.ret_cdecl(0);
        });
    }

    void sync_to_vm(rf::vm::RfVm& vm) {
        // Read screen size & gameplay mouse-lock state from RF.
        // RF leaves mouse_keep_within_window (0x01885471) = 1 when a modal popup (e.g. Game Over
        // after player death) opens over gameplay, while setting mouse_hidden (0x01885470) = 0
        // and popup_is_active (0x00642D74) = 1. Only lock/relative-aim when all 3 indicate gameplay!
        int sw = static_cast<int>(vm.read_u32(0x017C7BC4u));
        int sh = static_cast<int>(vm.read_u32(0x017C7BC8u));
        bool keep_in_win = (vm.read_u8(0x01885471u) != 0);
        bool mouse_hidden = (vm.read_u8(0x01885470u) != 0);
        bool popup_active = (vm.read_u8(0x00642D74u) != 0);
        bool centered = keep_in_win && mouse_hidden && !popup_active;
        in_gameplay_atomic_.store(centered, std::memory_order_relaxed);

        uint64_t now = now_ns();
        float dt = 0.016f;
        if (last_sync_ns_ > 0 && now > last_sync_ns_) {
            dt = static_cast<float>(now - last_sync_ns_) * 1e-9f;
            dt = std::clamp(dt, 0.001f, 0.05f);
        }
        last_sync_ns_ = now;

        int mx = 0, my = 0, dx = 0, dy = 0, dz = 0;
        bool moved = false;
        bool bdown[5] = {};
        uint32_t bdcount[5] = {};
        uint32_t bucount[5] = {};
        std::vector<KeyEv> keys;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (sw > 0 && sh > 0) { game_w_ = sw; game_h_ = sh; }
            if (in_gameplay_ && !centered) {
                // Transitioned from gameplay into a menu or modal popup (e.g. Game Over):
                // release any held fire/alt-fire mouse buttons so they don't stick or auto-click.
                for (int i = 0; i < 3; ++i) {
                    if (btn_down_[i]) {
                        btn_down_[i] = false;
                        btn_up_count_[i]++;
                    }
                }
            }
            in_gameplay_ = centered;

            // Process merged physical + virtual gamepad sticks & buttons every frame
            process_gamepad_locked(dt);

            mx = mouse_x_;
            my = mouse_y_;
            dx = pending_dx_;
            dy = pending_dy_;
            dz = pending_dz_;
            moved = mouse_moved_;
            pending_dx_ = 0;
            pending_dy_ = 0;
            pending_dz_ = 0;
            mouse_moved_ = false;
            for (int i = 0; i < 5; ++i) {
                bdcount[i] = btn_down_count_[i];
                if (bdcount[i] > 0 && btn_up_count_[i] > 0) {
                    // Split same-frame tap into press on frame N and release on frame N+1
                    bdown[i] = true;
                    bucount[i] = 0;
                    btn_down_count_[i] = 0;
                } else {
                    bdown[i] = btn_down_[i];
                    bucount[i] = btn_up_count_[i];
                    btn_down_count_[i] = 0;
                    btn_up_count_[i] = 0;
                }
            }
            keys.swap(key_events_);
        }

        // Keep mouse initialized & update prev_mouse_x/y so RF UI hover works reliably!
        vm.write_u8(0x01885461u, 1u);
        if (moved) {
            vm.write_u32(0x01885420u, static_cast<uint32_t>(mx));
            vm.write_u32(0x0188541Cu, static_cast<uint32_t>(my));
            vm.write_u32(0x01885478u, static_cast<uint32_t>(mx));
            vm.write_u32(0x0188547Cu, static_cast<uint32_t>(my));
        }
        vm.write_u32(0x01885464u, static_cast<uint32_t>(dx));
        vm.write_u32(0x01885468u, static_cast<uint32_t>(dy));
        vm.write_u32(0x0188546Cu, static_cast<uint32_t>(dz));
        if (dz != 0) {
            int32_t cur_z = static_cast<int32_t>(vm.read_u32(0x01885418u));
            vm.write_u32(0x01885418u, static_cast<uint32_t>(cur_z + dz));
        }

        // RF 1.20 only has 3 mouse button slots (0x018853D0..0x018853FF; 0x01885400 is mouse_cs!)
        // Slot layout: +0x00 is_down (u8), +0x01 double_clicked (u8), +0x04 down_count (u32), +0x08 up_count (u32)
        for (uint32_t b = 0; b < 3; ++b) {
            uint32_t base = 0x018853D0u + b * 16u;
            bool dbl = false;
            if (bdcount[b] > 0) {
                if (last_btn_down_ns_[b] != 0 && (now - last_btn_down_ns_[b]) < 400000000ull) {
                    dbl = true;
                    last_btn_down_ns_[b] = 0;
                } else {
                    last_btn_down_ns_[b] = now;
                }
            }
            vm.write_u8(base + 0x00, bdown[b] ? 1u : 0u);
            vm.write_u8(base + 0x01, dbl ? 1u : 0u);
            vm.write_u32(base + 0x04, bdcount[b]);
            vm.write_u32(base + 0x08, bucount[b]);
        }

        // Flush keyboard events into RF's key arrays & FIFO queue
        if (!keys.empty() && vm.read_u8(0x01886A1Cu) != 0) {
            uint32_t now_ms = vm.read_u32(0x01754610u);
            for (const auto& ev : keys) {
                uint32_t sc = ev.scancode;
                if (ev.down) {
                    vm.write_u8(0x018868F4u + sc, 1u);
                    vm.write_u32(0x018860E8u + sc * 4u, vm.read_u32(0x018860E8u + sc * 4u) + 1u);
                    vm.write_u32(0x018854E8u + sc * 4u, now_ms);
                    vm.write_u32(0x018869F4u, sc);
                    vm.write_u32(0x01886A18u, now_ms);
                    uint32_t head = vm.read_u32(0x018868ECu);
                    uint32_t next = (head + 1u) % 16u;
                    uint32_t tail = vm.read_u32(0x018868E8u);
                    if (next != tail) {
                        vm.write_u16(0x01885488u + head * 2u, static_cast<uint16_t>(sc));
                        vm.write_u32(0x018854A8u + head * 4u, now_ms);
                        vm.write_u32(0x018868ECu, next);
                    }
                } else {
                    vm.write_u8(0x018868F4u + sc, 0u);
                    vm.write_u32(0x018864E8u + sc * 4u, vm.read_u32(0x018864E8u + sc * 4u) + 1u);
                    vm.write_u32(0x018868F0u, sc);
                }
            }
        }
    }

private:
    struct KeyEv {
        uint8_t scancode;
        bool down;
    };

    static uint64_t now_ns() {
        struct timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    }

    static uint32_t map_arkui_gamepad_key(int32_t kc) {
        switch (kc) {
            case 2301: return kPadA;
            case 2302: return kPadB;
            case 2304: return kPadX;
            case 2305: return kPadY;
            case 2307: return kPadL;
            case 2308: return kPadR;
            case 2309: return kPadZL;
            case 2310: return kPadZR;
            case 2311: return kPadLS;
            case 2312: return kPadRS;
            case 2313: return kPadMenu;
            case 2314: return kPadBack;
            default: return 0;
        }
    }

    void set_mouse_btn_locked(int b, bool down) {
        if (b < 0 || b >= 5) return;
        if (down && !btn_down_[b]) btn_down_count_[b]++;
        if (!down && btn_down_[b]) btn_up_count_[b]++;
        btn_down_[b] = down;
    }

    void push_key_locked(uint8_t sc, bool down) {
        key_events_.push_back({ sc, down });
    }

    void flush_rem_locked() {
        int ix = static_cast<int>(std::trunc(dx_rem_));
        int iy = static_cast<int>(std::trunc(dy_rem_));
        if (ix != 0) { pending_dx_ += ix; dx_rem_ -= static_cast<float>(ix); }
        if (iy != 0) { pending_dy_ += iy; dy_rem_ -= static_cast<float>(iy); }
    }

    void apply_gameplay_mouse_btn_locked(int btn, bool down) {
        switch (btn) {
            case 1: set_mouse_btn_locked(0, down); break; // Left -> Fire
            case 2: set_mouse_btn_locked(1, down); break; // Right -> Alt Fire / Zoom
            case 3: push_key_locked(0x12, down); break;   // Middle -> Use (E)
            case 4: push_key_locked(0x2E, down); break;   // Back -> Crouch (C)
            case 5: push_key_locked(0x13, down); break;   // Forward -> Reload (R)
            default: break;
        }
    }

    static void radial_deadzone(float ix, float iy, float dz, float& ox, float& oy) {
        float m = std::hypot(ix, iy);
        if (m <= dz || m < 1e-5f) {
            ox = 0.0f; oy = 0.0f;
            return;
        }
        float s = std::min(1.0f, (m - dz) / (1.0f - dz));
        ox = (ix / m) * s;
        oy = (iy / m) * s;
    }

    void process_gamepad_locked(float dt) {
        float raw_lx = std::clamp(phys_lx_ + virt_lx_, -1.0f, 1.0f);
        float raw_ly = std::clamp(phys_ly_ + virt_ly_, -1.0f, 1.0f);
        float raw_rx = std::clamp(phys_rx_ + virt_rx_, -1.0f, 1.0f);
        float raw_ry = std::clamp(phys_ry_ + virt_ry_, -1.0f, 1.0f);
        uint32_t btns = phys_btns_ | virt_btns_ | key_gp_btns_;

        float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
        radial_deadzone(raw_lx, raw_ly, 0.16f, lx, ly);
        radial_deadzone(raw_rx, raw_ry, 0.12f, rx, ry);

        if (in_gameplay_) {
            // Left stick -> WASD (ly < 0 is forward/up, ly > 0 is backward/down)
            bool want_dir[4] = {
                (ly < -0.22f), // W
                (ly >  0.22f), // S
                (lx < -0.22f), // A
                (lx >  0.22f), // D
            };
            static constexpr uint8_t kDirSc[4] = { 0x11, 0x1F, 0x1E, 0x20 };
            for (int i = 0; i < 4; ++i) {
                if (want_dir[i] != pad_dir_held_[i]) {
                    pad_dir_held_[i] = want_dir[i];
                    if (!key_held_[kDirSc[i]]) {
                        push_key_locked(kDirSc[i], want_dir[i]);
                    }
                }
            }

            // Right stick -> smooth framerate-independent quadratic FPS look
            float rmag = std::hypot(rx, ry);
            if (rmag > 0.001f) {
                float curve = std::pow(rmag, 1.55f);
                float speed = 950.0f * look_sens_; // px/s at full deflection
                dx_rem_ += (rx / rmag) * curve * speed * dt;
                dy_rem_ += (ry / rmag) * curve * speed * dt;
                flush_rem_locked();
            }
        } else {
            // Release gameplay WASD if we transitioned into menu
            static constexpr uint8_t kDirSc[4] = { 0x11, 0x1F, 0x1E, 0x20 };
            for (int i = 0; i < 4; ++i) {
                if (pad_dir_held_[i]) {
                    pad_dir_held_[i] = false;
                    if (!key_held_[kDirSc[i]]) push_key_locked(kDirSc[i], false);
                }
            }
            // In menus, either stick moves the RF menu cursor smoothly!
            float cx = std::clamp(lx + rx, -1.0f, 1.0f);
            float cy = std::clamp(ly + ry, -1.0f, 1.0f);
            if (std::fabs(cx) > 0.01f || std::fabs(cy) > 0.01f) {
                menu_fx_ += cx * 620.0f * dt;
                menu_fy_ += cy * 620.0f * dt;
                int ix = static_cast<int>(std::trunc(menu_fx_));
                int iy = static_cast<int>(std::trunc(menu_fy_));
                if (ix != 0 || iy != 0) {
                    menu_fx_ -= static_cast<float>(ix);
                    menu_fy_ -= static_cast<float>(iy);
                    int prev_x = mouse_x_;
                    int prev_y = mouse_y_;
                    mouse_x_ = std::clamp(mouse_x_ + ix, 0, game_w_ - 1);
                    mouse_y_ = std::clamp(mouse_y_ + iy, 0, game_h_ - 1);
                    pending_dx_ += (mouse_x_ - prev_x);
                    pending_dy_ += (mouse_y_ - prev_y);
                    mouse_moved_ = true;
                }
            }
        }

        // Edge-triggered button dispatch (never conflicts with keyboard/mouse)
        uint32_t changed = btns ^ prev_pad_btns_;
        if (changed) {
            auto edge = [&](uint32_t bit, auto fn) {
                if (changed & bit) fn((btns & bit) != 0);
            };
            edge(kPadZR,   [&](bool d) { set_mouse_btn_locked(0, d); }); // RT -> Fire / Menu Click
            edge(kPadZL,   [&](bool d) { set_mouse_btn_locked(1, d); }); // LT -> Alt Fire / Zoom
            edge(kPadA,    [&](bool d) {
                if (in_gameplay_) push_key_locked(0x39, d);              // A -> Jump (SPACE)
                else set_mouse_btn_locked(0, d);                         // Menu confirm click
            });
            edge(kPadB,    [&](bool d) {
                if (in_gameplay_) push_key_locked(0x2E, d);              // B -> Crouch (C)
                else push_key_locked(0x01, d);                           // Menu Back (ESC)
            });
            edge(kPadX,    [&](bool d) { push_key_locked(0x13, d); });   // X -> Reload (R)
            edge(kPadY,    [&](bool d) { push_key_locked(0x12, d); });   // Y -> Use (E)
            edge(kPadR,    [&](bool d) { if (d) pending_dz_ = -120; }); // RB -> Next Weapon
            edge(kPadL,    [&](bool d) { if (d) pending_dz_ =  120; }); // LB -> Prev Weapon
            edge(kPadLS,   [&](bool d) { push_key_locked(0x23, d); });   // L3 -> Holster (H)
            edge(kPadRS,   [&](bool d) { push_key_locked(0x40, d); });   // R3 -> QuickSave (F6)
            edge(kPadMenu, [&](bool d) { push_key_locked(0x01, d); });   // Start/Menu -> ESC
            edge(kPadBack, [&](bool d) { push_key_locked(0x32, d); });   // Back/Home -> Msg Log (M)
            edge(kPadUp,   [&](bool d) { push_key_locked(in_gameplay_ ? 0x02 : 0xC8, d); }); // 1 / Up
            edge(kPadRight,[&](bool d) { push_key_locked(in_gameplay_ ? 0x03 : 0xCD, d); }); // 2 / Right
            edge(kPadDown, [&](bool d) { push_key_locked(in_gameplay_ ? 0x04 : 0xD0, d); }); // 3 / Down
            edge(kPadLeft, [&](bool d) { push_key_locked(in_gameplay_ ? 0x05 : 0xCB, d); }); // 4 / Left
            prev_pad_btns_ = btns;
        }
    }

    std::mutex mu_;
    int surf_w_ = 2560;
    int surf_h_ = 1600;
    int game_w_ = 1280;
    int game_h_ = 800;
    int mouse_x_ = 640;
    int mouse_y_ = 400;
    int last_gx_ = 640;
    int last_gy_ = 400;
    int touch_down_gx_ = 640;
    int touch_down_gy_ = 400;
    int32_t look_touch_id_ = -1;
    uint64_t touch_down_ns_ = 0;
    float last_mx_vp_ = 0.0f;
    float last_my_vp_ = 0.0f;
    bool last_mouse_vp_valid_ = false;
    bool has_last_touch_ = false;
    bool dragged_ = false;
    bool in_gameplay_ = false;
    bool cursor_locked_ = false;
    bool mouse_active_ = false;
    bool manual_unlock_ = false;
    bool mouse_moved_ = false;
    std::atomic<bool> in_gameplay_atomic_{false};
    std::atomic<bool> cursor_locked_atomic_{false};
    uint64_t lock_time_ns_ = 0;
    uint64_t last_mouse_ev_ns_ = 0;
    uint64_t last_win_drag_ns_ = 0;
    uint64_t last_arkui_mouse_ns_ = 0;
    uint64_t last_arkui_btn_ns_ = 0;
    uint64_t last_wheel_ev_ns_ = 0;
    uint64_t last_wheel_fire_ns_ = 0;
    uint64_t last_sync_ns_ = 0;
    float wheel_acc_ = 0.0f;
    float mouse_sens_ = 1.0f;
    float look_sens_ = 1.0f;
    float dx_rem_ = 0.0f;
    float dy_rem_ = 0.0f;
    float menu_fx_ = 0.0f;
    float menu_fy_ = 0.0f;
    int pending_dx_ = 0;
    int pending_dy_ = 0;
    int pending_dz_ = 0;
    bool btn_down_[5] = {};
    uint32_t btn_down_count_[5] = {};
    uint32_t btn_up_count_[5] = {};
    uint64_t last_btn_down_ns_[5] = {};
    bool key_held_[256] = {};
    uint32_t phys_btns_ = 0;
    float phys_lx_ = 0.0f, phys_ly_ = 0.0f, phys_rx_ = 0.0f, phys_ry_ = 0.0f;
    uint32_t virt_btns_ = 0;
    float virt_lx_ = 0.0f, virt_ly_ = 0.0f, virt_rx_ = 0.0f, virt_ry_ = 0.0f;
    uint32_t key_gp_btns_ = 0;
    uint32_t prev_pad_btns_ = 0;
    bool pad_dir_held_[4] = {};
    std::vector<KeyEv> key_events_;
};

} // namespace rf::shims
