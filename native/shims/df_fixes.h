#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace rf::shims {

inline uint32_t df_f32_to_u32(float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    return u;
}

inline float df_u32_to_f32(uint32_t u) {
    float v;
    std::memcpy(&v, &u, 4);
    return v;
}

// Dash Faction Hor+ widescreen FOV scaling (assumes base FOV is designed for 4:3)
inline float df_scale_fov_hor_plus(float fov_deg, int scr_w, int scr_h) {
    if (scr_w <= 0 || scr_h <= 0 || !std::isfinite(fov_deg) || fov_deg <= 1.0f) return fov_deg;
    float s = (static_cast<float>(scr_w) / static_cast<float>(scr_h)) * 0.75f;
    if (std::fabs(s - 1.0f) < 0.001f) return fov_deg;
    constexpr float kPi = 3.14159265358979323846f;
    float half_rad = (fov_deg * 0.5f) * (kPi / 180.0f);
    float scaled = 2.0f * std::atan(std::tan(half_rad) * s) * (180.0f / kPi);
    return std::clamp(scaled, 10.0f, 160.0f);
}

// Dash Faction FtolAccuracyFix: preserves sub-integer fractional remainders across high-FPS frames
// Fixes L5S3 exploding submarine (site 0: master timer), hit flash (1), decal fade (2), console (3), vmesh (4).
struct DfFtolState {
    double remainder = 0.0;
    int age = 0;
};

inline std::unordered_map<uint64_t, DfFtolState>& df_ftol_map() {
    static thread_local std::unordered_map<uint64_t, DfFtolState> map;
    return map;
}

inline uint32_t df_ftol_accurate(int site_id, uint32_t key, double value) {
    if (!std::isfinite(value)) return 0u;
    uint64_t full_key = (static_cast<uint64_t>(static_cast<uint32_t>(site_id)) << 32) | key;
    auto& st = df_ftol_map()[full_key];
    double v = value + st.remainder;
    int32_t res = static_cast<int32_t>(v);
    st.remainder = v - static_cast<double>(res);
    st.age = 0;
    return static_cast<uint32_t>(res);
}

inline void df_high_fps_next_frame() {
    auto& m = df_ftol_map();
    if (m.empty()) return;
    static thread_local std::vector<uint64_t> stale;
    stale.clear();
    for (auto& kv : m) {
        if (++kv.second.age >= 120) stale.push_back(kv.first);
    }
    for (uint64_t k : stale) m.erase(k);
}

// Dash Faction high-FPS jump & jump-pad grace period (64 ms) to prevent sticking to ground
inline uint32_t& df_jump_grace_until_ms() {
    static thread_local uint32_t until_ms = 0u;
    return until_ms;
}

inline void df_mark_player_jump(uint32_t now_ms) {
    df_jump_grace_until_ms() = now_ms + 64u;
}

inline bool df_in_player_jump_grace(uint32_t now_ms) {
    uint32_t until = df_jump_grace_until_ms();
    if (until == 0u) return false;
    int32_t rem = static_cast<int32_t>(until - now_ms);
    if (rem <= 0 || rem > 500) {
        df_jump_grace_until_ms() = 0u;
        return false;
    }
    return true;
}

} // namespace rf::shims
