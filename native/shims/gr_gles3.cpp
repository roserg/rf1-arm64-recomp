#include "gr_gles3.h"
#include "hud_scale.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <time.h>
#include <unistd.h>

namespace rf::shims {

namespace {

thread_local Hud2DTransform g_hud_2d_xform{};

inline float hud_tx(float px) {
    return g_hud_2d_xform.ox + (px - g_hud_2d_xform.ox) * g_hud_2d_xform.sx + g_hud_2d_xform.dx;
}
inline float hud_ty(float py) {
    return g_hud_2d_xform.oy + (py - g_hud_2d_xform.oy) * g_hud_2d_xform.sy + g_hud_2d_xform.dy;
}
inline void hud_transform_clip(int scr_w, int scr_h, int& cx, int& cy, int& cw, int& ch) {
    int x0 = std::clamp(static_cast<int>(std::floor(hud_tx(static_cast<float>(cx)))), 0, scr_w);
    int y0 = std::clamp(static_cast<int>(std::floor(hud_ty(static_cast<float>(cy)))), 0, scr_h);
    int x1 = std::clamp(static_cast<int>(std::ceil(hud_tx(static_cast<float>(cx + cw)))), 0, scr_w);
    int y1 = std::clamp(static_cast<int>(std::ceil(hud_ty(static_cast<float>(cy + ch)))), 0, scr_h);
    cx = x0;
    cy = y0;
    cw = std::max(1, x1 - x0);
    ch = std::max(1, y1 - y0);
}

// Red Faction v1.20 global addresses (from Dash Faction)
constexpr uint32_t kAddrGrScreen         = 0x017C7BC0u; // rf::gr::Screen (0x90 bytes)
constexpr uint32_t kAddrGrSoftClip       = 0x005A445Au; // bool gr_needs_software_clipping
constexpr uint32_t kAddrBmBitmapsPtr     = 0x017C80C4u; // rf::bm::BitmapEntry*
constexpr uint32_t kAddrBmAnimTable      = 0x017C81B0u; // animated bitmap table (stride 0x24, max 3000)
constexpr uint32_t kAddrBmMaxBitmaps     = 0x005A4554u; // uint32_t max_bitmaps
constexpr uint32_t kAddrEyePos           = 0x01818680u; // rf::gr::eye_pos (Vector3)
constexpr uint32_t kAddrEyeMatrix        = 0x01818A00u; // rf::gr::eye_matrix (Matrix3: rvec, uvec, fvec)
constexpr uint32_t kAddrMatrixScale      = 0x01818B48u; // rf::gr::matrix_scale (Vector3)
constexpr uint32_t kAddrSkyRoomCenter    = 0x0088FB10u; // rf::Vector3
constexpr uint32_t kAddrSkyRoomOffset    = 0x0087BB00u; // rf::Vector3
constexpr uint32_t kAddrGrSolidMode      = 0x01808328u;
constexpr uint32_t kAddrGrSolidAlphaMode = 0x0180832Cu;
constexpr uint32_t kAddrGrLiquidMode     = 0x01818330u;
constexpr uint32_t kBitmapEntrySize      = 0x6Cu;

// Offsets inside rf::gr::Screen (exact MSVC 6.0 layout, sizeof = 0x90)
constexpr uint32_t kOffScreenMaxW        = 0x04;
constexpr uint32_t kOffScreenMaxH        = 0x08;
constexpr uint32_t kOffScreenAspect      = 0x18;
constexpr uint32_t kOffScreenFarZ        = 0x28;
constexpr uint32_t kOffScreenOffsetX     = 0x2C;
constexpr uint32_t kOffScreenOffsetY     = 0x30;
constexpr uint32_t kOffScreenClipW       = 0x34;
constexpr uint32_t kOffScreenClipH       = 0x38;
constexpr uint32_t kOffScreenMaxBmW      = 0x3C;
constexpr uint32_t kOffScreenMaxBmH      = 0x40;
constexpr uint32_t kOffScreenCurColor    = 0x54; // r,g,b,a
constexpr uint32_t kOffScreenCurTex1     = 0x58;
constexpr uint32_t kOffScreenCurTex2     = 0x5C;
constexpr uint32_t kOffScreenFogMode     = 0x60; // bool
constexpr uint32_t kOffScreenFogColor    = 0x61; // r,g,b,a
constexpr uint32_t kOffScreenFogNear     = 0x68; // float
constexpr uint32_t kOffScreenFogFar      = 0x6C; // float
constexpr uint32_t kOffScreenDepthType   = 0x8C;

// Offsets inside rf::bm::BitmapEntry (stock RF 1.20)
constexpr uint32_t kOffBmName            = 0x00; // char[32]
constexpr uint32_t kOffBmOrigW           = 0x28; // uint16
constexpr uint32_t kOffBmOrigH           = 0x2A; // uint16
constexpr uint32_t kOffBmW               = 0x2C; // uint16
constexpr uint32_t kOffBmH               = 0x2E; // uint16
constexpr uint32_t kOffBmFormat          = 0x3C; // int
constexpr uint32_t kOffBmType            = 0x34; // Type (3 = TYPE_USER, 5 = TYPE_VBM)
constexpr uint32_t kOffBmNumFrames       = 0x43; // uint8
constexpr uint32_t kOffBmLockedData      = 0x48; // void*
constexpr uint32_t kOffBmFramesPerMs     = 0x4C; // float
constexpr uint32_t kOffBmLockedPal       = 0x50; // void*
constexpr uint32_t kAddrFrametimeMs      = 0x01754610u; // rf::frametime_total_milliseconds
constexpr uint32_t kAddrFrametimeMin     = 0x005A4024u; // rf::frametime_min

static double mono_sec() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

inline uint32_t ptr_u32(const uint8_t* base, uint32_t off) {
    uint32_t v; std::memcpy(&v, base + off, 4); return v;
}
inline uint16_t ptr_u16(const uint8_t* base, uint32_t off) {
    uint16_t v; std::memcpy(&v, base + off, 2); return v;
}
inline float ptr_f32(const uint8_t* base, uint32_t off) {
    float v; std::memcpy(&v, base + off, 4); return v;
}

constexpr const char* kVertSrc = R"(#version 300 es
precision highp float;
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec2 aUv2;
layout(location = 3) in vec4 aCol;
out vec2 vUv;
out vec2 vUv2;
out vec4 vCol;
out float vEyeZ;
void main() {
    gl_Position = aPos;
    vUv = aUv;
    vUv2 = aUv2;
    vCol = aCol;
    vEyeZ = aPos.w;
}
)";

constexpr const char* kFragSrc = R"(#version 300 es
precision mediump float;
in vec2 vUv;
in vec2 vUv2;
in vec4 vCol;
in float vEyeZ;
uniform sampler2D uTex;
uniform sampler2D uTex2;
uniform int uUseTex;
uniform int uUseTex2;
uniform int uColorSrc;
uniform int uAlphaSrc;
uniform int uAlphaTest;
uniform int uFogEnable;
uniform vec3 uFogColor;
uniform vec2 uFogRange;
out vec4 oColor;
void main() {
    vec4 t = (uUseTex != 0) ? texture(uTex, vUv) : vec4(1.0);
    vec3 rgb;
    if (uUseTex == 0 || uColorSrc == 0) {
        rgb = vCol.rgb;
    } else if (uColorSrc == 1) {
        rgb = t.rgb;
    } else if (uColorSrc == 3) {
        rgb = clamp(vCol.rgb + t.rgb, 0.0, 1.0);
    } else if (uColorSrc == 4) {
        rgb = clamp(vCol.rgb * t.rgb * 2.0, 0.0, 1.0);
    } else {
        rgb = vCol.rgb * t.rgb;
    }
    if (uUseTex2 != 0) {
        vec4 lm = texture(uTex2, vUv2);
        rgb = clamp(rgb * lm.rgb * 2.0, 0.0, 1.0);
    }
    if (uFogEnable != 0) {
        float ff = clamp((vEyeZ - uFogRange.x) / max(uFogRange.y - uFogRange.x, 0.001), 0.0, 1.0);
        rgb = mix(rgb, uFogColor, ff);
    }
    float a;
    if (uUseTex == 0 || uAlphaSrc == 0 || uAlphaSrc == 1) {
        a = vCol.a;
    } else if (uAlphaSrc == 2) {
        a = t.a;
    } else {
        a = vCol.a * t.a;
    }
    if (uAlphaTest != 0 && a < 0.05) {
        discard;
    }
    oColor = vec4(rgb, a);
}
)";

GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(s);
        return 0;
    }
    return s;
}

float u32_as_f32(uint32_t u) {
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

uint32_t f32_as_u32(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    return u;
}

float read_f32(rf::vm::RfVm& vm, uint32_t va) {
    return u32_as_f32(vm.read_u32(va));
}

int bm_slot_from_handle(rf::vm::RfVm& vm, int bm_handle) {
    if (bm_handle < 0) return -1;
    uint32_t u = static_cast<uint32_t>(bm_handle);
    if (u & 0x40000000u) {
        uint32_t anim_idx = (u & 0xBFFFFFFFu) % 3000u;
        uint32_t anim_va = kAddrBmAnimTable + anim_idx * 0x24u;
        int base_slot = static_cast<int>(vm.read_u32(anim_va + 0x00));
        if (base_slot < 0 || base_slot >= 16384) return -1;
        return base_slot;
    }
    uint32_t max_bm = vm.read_u32(kAddrBmMaxBitmaps);
    if (max_bm == 0 || max_bm > 65536u) max_bm = 3000u;
    return static_cast<int>(u % max_bm);
}

void convert_guest_pixels_to_rgba(const uint8_t* src, const uint8_t* pal, int fmt, int w, int h,
                                  std::vector<uint8_t>& out_rgba) {
    size_t n = static_cast<size_t>(w) * h;
    out_rgba.resize(n * 4u);
    for (size_t i = 0; i < n; ++i) {
        uint8_t* d = out_rgba.data() + i * 4u;
        switch (fmt) {
            case 1: { // FORMAT_8_PALETTED
                uint8_t idx = src[i];
                if (pal) {
                    d[0] = pal[idx * 3 + 0];
                    d[1] = pal[idx * 3 + 1];
                    d[2] = pal[idx * 3 + 2];
                    d[3] = (d[0] == 255 && d[1] == 0 && d[2] == 255) ? 0 : 255;
                } else {
                    d[0] = d[1] = d[2] = idx; d[3] = 255;
                }
                break;
            }
            case 2: // FORMAT_8_ALPHA
                d[0] = 255; d[1] = 255; d[2] = 255; d[3] = src[i];
                break;
            case 3: { // FORMAT_565_RGB
                uint16_t v = static_cast<uint16_t>(src[i * 2]) | (static_cast<uint16_t>(src[i * 2 + 1]) << 8);
                d[0] = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
                d[1] = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
                d[2] = static_cast<uint8_t>((v & 31) * 255 / 31);
                d[3] = 255;
                break;
            }
            case 4: { // FORMAT_4444_ARGB
                uint16_t v = static_cast<uint16_t>(src[i * 2]) | (static_cast<uint16_t>(src[i * 2 + 1]) << 8);
                d[0] = static_cast<uint8_t>(((v >> 8) & 15) * 17);
                d[1] = static_cast<uint8_t>(((v >> 4) & 15) * 17);
                d[2] = static_cast<uint8_t>((v & 15) * 17);
                d[3] = static_cast<uint8_t>(((v >> 12) & 15) * 17);
                break;
            }
            case 5: { // FORMAT_1555_ARGB
                uint16_t v = static_cast<uint16_t>(src[i * 2]) | (static_cast<uint16_t>(src[i * 2 + 1]) << 8);
                d[0] = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
                d[1] = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31);
                d[2] = static_cast<uint8_t>((v & 31) * 255 / 31);
                d[3] = (v & 0x8000u) ? 255 : 0;
                break;
            }
            case 6: // FORMAT_888_RGB (BGR in D3D)
                d[0] = src[i * 3 + 2]; d[1] = src[i * 3 + 1]; d[2] = src[i * 3 + 0]; d[3] = 255;
                break;
            case 7: // FORMAT_8888_ARGB (BGRA in D3D)
            default:
                d[0] = src[i * 4 + 2]; d[1] = src[i * 4 + 1]; d[2] = src[i * 4 + 0]; d[3] = src[i * 4 + 3];
                break;
        }
    }
}

void convert_rgba_to_guest_pixels(const uint8_t* rgba, int fmt, int w, int h, uint8_t* dst) {
    size_t n = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < n; ++i) {
        uint8_t r = rgba[i * 4 + 0];
        uint8_t g = rgba[i * 4 + 1];
        uint8_t b = rgba[i * 4 + 2];
        uint8_t a = rgba[i * 4 + 3];
        switch (fmt) {
            case 3: { // FORMAT_565_RGB
                uint16_t v = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                dst[i * 2 + 0] = static_cast<uint8_t>(v & 0xFFu);
                dst[i * 2 + 1] = static_cast<uint8_t>(v >> 8);
                break;
            }
            case 4: { // FORMAT_4444_ARGB
                uint16_t v = static_cast<uint16_t>(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
                dst[i * 2 + 0] = static_cast<uint8_t>(v & 0xFFu);
                dst[i * 2 + 1] = static_cast<uint8_t>(v >> 8);
                break;
            }
            case 5: { // FORMAT_1555_ARGB
                uint16_t v = static_cast<uint16_t>(((a >= 128 ? 1u : 0u) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
                dst[i * 2 + 0] = static_cast<uint8_t>(v & 0xFFu);
                dst[i * 2 + 1] = static_cast<uint8_t>(v >> 8);
                break;
            }
            case 6: // FORMAT_888_RGB (BGR in D3D)
                dst[i * 3 + 0] = b; dst[i * 3 + 1] = g; dst[i * 3 + 2] = r;
                break;
            case 7: // FORMAT_8888_ARGB (BGRA in D3D)
            default:
                dst[i * 4 + 0] = b; dst[i * 4 + 1] = g; dst[i * 4 + 2] = r; dst[i * 4 + 3] = a;
                break;
        }
    }
}

} // namespace

ScopedHud2DTransform::ScopedHud2DTransform(bool active, float ox, float oy, float sx, float sy,
                                           float dx, float dy, bool transform_clip)
    : prev_(g_hud_2d_xform) {
    g_hud_2d_xform = { active, ox, oy, sx, sy, dx, dy, transform_clip };
}

ScopedHud2DTransform::~ScopedHud2DTransform() {
    g_hud_2d_xform = prev_;
}

GrGles3Renderer::GrGles3Renderer() = default;
GrGles3Renderer::~GrGles3Renderer() = default;

void GrGles3Renderer::init_assets(const std::string& game_dir, const std::string& mod_name) {
    assets_.index_directory(game_dir, mod_name);
}

void GrGles3Renderer::reset_state() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        cpu_textures_.clear();
        pending_gl_deletes_.clear();
        present_frame_.verts.clear();
        present_frame_.cmds.clear();
        has_frame_ = false;
        present_frame_id_ = 0;
        gl_clear_all_textures_ = true;
    }
    g_hud_2d_xform = {};
    build_frame_.verts.clear();
    build_frame_.cmds.clear();
    flip_count_ = 0;
    bitmap_count_ = 0;
    solid_draws_ = 0;
    mesh_draws_ = 0;
    game_fps_.store(0.0f);
    fps_window_start_ = 0.0;
    fps_window_flips_ = 0;
}

void GrGles3Renderer::install_hooks(rf::vm::RfVm& vm) {
    vm.logf("GrGles3Renderer: indexed %zu VPP assets, installing 2D+3D gr_d3d hooks", assets_.indexed_count());

    vm.hook_guest_address(0x00546A00u, "gr_d3d_is_mode_supported", [](rf::vm::RfVm& v, uint32_t) {
        v.ret_cdecl(1);
    });
    vm.hook_guest_address(0x00545960u, "gr_d3d_init", [this](rf::vm::RfVm& v, uint32_t) {
        uint32_t w = v.read_u32(kAddrGrScreen + kOffScreenMaxW);
        uint32_t h = v.read_u32(kAddrGrScreen + kOffScreenMaxH);
        constexpr uint32_t kMaxTexDim = 4096u;
        v.write_u32(kAddrGrScreen + kOffScreenMaxBmW, kMaxTexDim);
        v.write_u32(kAddrGrScreen + kOffScreenMaxBmH, kMaxTexDim);
        v.write_u32(0x01CFCC04u, 16u);
        v.write_u32(0x01CFCC0Cu, 16u);
        v.write_u32(0x01CFCC08u, kMaxTexDim);
        v.write_u32(0x01CFCC10u, kMaxTexDim);
        v.write_u32(kAddrGrScreen + kOffScreenDepthType, 0); // DEPTHBUFFER_Z
        v.write_u32(kAddrGrScreen + kOffScreenAspect, f32_as_u32(1.0f)); // Square pixels for Hor+ widescreen FOV
        v.write_u8(kAddrGrSoftClip, 0);
        build_frame_.screen_w = static_cast<int>(w > 0 ? w : 1280);
        build_frame_.screen_h = static_cast<int>(h > 0 ? h : 800);
        v.logf("GR_GLES3 init: %dx%d (max_bm=%ux%u)", build_frame_.screen_w, build_frame_.screen_h, kMaxTexDim, kMaxTexDim);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00545230u, "gr_d3d_close", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x00544FC0u, "gr_d3d_flip", [this](rf::vm::RfVm& v, uint32_t) {
        handle_flip(v);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x005508C0u, "gr_d3d_clear", [this](rf::vm::RfVm& v, uint32_t) {
        emit_clear(v);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00550980u, "gr_d3d_zbuffer_clear", [this](rf::vm::RfVm& v, uint32_t) {
        emit_zclear(v);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00550A30u, "gr_d3d_set_clip", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x005468C0u, "gr_d3d_fog_set", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x00546730u, "gr_d3d_read_backbuffer", [](rf::vm::RfVm& v, uint32_t) {
        // Return FORMAT_8888_ARGB (7) so bm_create(fmt, w, h) succeeds for monitors & scanners
        v.ret_cdecl(7u);
    });
    vm.hook_guest_address(0x0050E4F0u, "gr_copy_backbuffer_to_bitmap", [this](rf::vm::RfVm& v, uint32_t) {
        int x = static_cast<int>(v.stack_arg(0));
        int y = static_cast<int>(v.stack_arg(1));
        int w = static_cast<int>(v.stack_arg(2));
        int h = static_cast<int>(v.stack_arg(3));
        int dst_bm = static_cast<int>(v.stack_arg(4));
        emit_copy_backbuffer(v, x, y, w, h, dst_bm);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x004377C0u, "hud_set_coords", [](rf::vm::RfVm& v, uint32_t) {
        // RF's hud_set_coords (0x004377C0) only matches exact widths 640/800/1024/1280
        // and copies 4:3/5:4 tables (1280x1024 puts lower hints at y=850 and subtitles
        // at y=904 — completely off-screen on 1280x800!). Adapt all 48 HUD coords to
        // actual (gr_screen.max_w, gr_screen.max_h) for any resolution & aspect ratio.
        int scr_w = static_cast<int>(v.read_u32(kAddrGrScreen + kOffScreenMaxW));
        int scr_h = static_cast<int>(v.read_u32(kAddrGrScreen + kOffScreenMaxH));
        if (scr_w <= 0) scr_w = static_cast<int>(v.stack_arg(0));
        if (scr_w <= 0) scr_w = 1280;
        if (scr_h <= 0) scr_h = 800;

        uint32_t src_va = 6518112u; // #1280x1024
        int base_w = 1280;
        if (scr_w < 720) {
            src_va = 6518888u; // #640x480
            base_w = 640;
        } else if (scr_w < 900) {
            src_va = 6517712u; // #800x600
            base_w = 800;
        } else if (scr_w < 1152) {
            src_va = 6517296u; // #1024x768
            base_w = 1024;
        }

        constexpr uint32_t kDstVa = 6518504u; // Hud_coords[48] (0x00637568)
        for (uint32_t i = 0; i < 96u; ++i) {
            v.write_u32(kDstVa + i * 4u, v.read_u32(src_va + i * 4u));
        }

        auto write_xy = [&](int idx, int x, int y) {
            v.write_u32(kDstVa + static_cast<uint32_t>(idx) * 8u + 0u, static_cast<uint32_t>(x));
            v.write_u32(kDstVa + static_cast<uint32_t>(idx) * 8u + 4u, static_cast<uint32_t>(y));
        };
        auto read_x = [&](int idx) -> int {
            return static_cast<int>(v.read_u32(kDstVa + static_cast<uint32_t>(idx) * 8u + 0u));
        };
        auto read_y = [&](int idx) -> int {
            return static_cast<int>(v.read_u32(kDstVa + static_cast<uint32_t>(idx) * 8u + 4u));
        };

        int dx_right = scr_w - base_w;
        if (dx_right != 0) {
            // Right-edge anchored ammo HUD elements
            static const int kRightIdx[] = { 6, 7, 8, 9, 11, 14, 15, 16, 17, 24 };
            for (int idx : kRightIdx) {
                write_xy(idx, read_x(idx) + dx_right, read_y(idx));
            }
            // Horizontally centered top persona dialog box (Orion/Hendrix/etc.)
            int dx_center = dx_right / 2;
            static const int kCenterIdx[] = { 30, 32, 34, 35 };
            for (int idx : kCenterIdx) {
                write_xy(idx, read_x(idx) + dx_center, read_y(idx));
            }
        }

        // Screen-relative damage indicators (front/left/back/right)
        write_xy(20, scr_w / 2, 16);
        write_xy(21, 16, scr_h / 2);
        write_xy(22, scr_w / 2, std::max(32, scr_h - 16));
        write_xy(23, std::max(32, scr_w - 16), scr_h / 2);

        // Persona dialog green text wrap width (Hud_coords[33].x, scaled 2.0x in fn_00439610).
        // Shift box inward on wide screens so 1.5x Health (left), 1.5x Ammo (right), and top-right Pad pill never overlap it.
        int box_dx = (scr_w >= 1000) ? 76 : 0;
        int right_pad = (scr_w >= 1000) ? 78 : 14;
        int persona_avail_w = (scr_w - 158 - box_dx) - (235 + box_dx) - right_pad;
        write_xy(33, std::max(160, persona_avail_w / 2), read_y(33));

        // Persona subtitle Y (hud.tbl uses H - 120 across all 4 tables)
        write_xy(36, 0, std::max(60, scr_h - 120));

        // Lower-screen green hint messages (scaled 2.0x in fn_004382D0, so halve wrap width)
        int msg_w = std::clamp((scr_w - 280) / 2, 240, 420);
        int msg_y = std::max(60, scr_h - 205);
        write_xy(37, msg_w, msg_y);

        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x005477A0u, "gr_d3d_project_vertex", [this](rf::vm::RfVm& v, uint32_t) {
        uint32_t vp = v.stack_arg(0);
        handle_project_vertex(v, vp);
        uint8_t flags = vp ? v.read_u8(vp + 0x19) : 0u;
        v.ret_cdecl(flags);
    });
    vm.hook_guest_address(0x00547A60u, "gr_d3d_update_gamma_ramp", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x00547AC0u, "gr_d3d_set_texture_mip_filter", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x00551450u, "gr_d3d_flush_after_color_change", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x004F0B20u, "g_render_cache_init", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x004F0B90u, "g_render_cache_clear", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });

    vm.hook_guest_address(0x00550AA0u, "gr_d3d_bitmap", [this](rf::vm::RfVm& v, uint32_t) {
        int bm = static_cast<int>(v.stack_arg(0));
        int x  = static_cast<int>(v.stack_arg(1));
        int y  = static_cast<int>(v.stack_arg(2));
        int w  = static_cast<int>(v.stack_arg(3));
        int h  = static_cast<int>(v.stack_arg(4));
        int sx = static_cast<int>(v.stack_arg(5));
        int sy = static_cast<int>(v.stack_arg(6));
        int sw = static_cast<int>(v.stack_arg(7));
        int sh = static_cast<int>(v.stack_arg(8));
        bool fx = (v.stack_arg(9) & 0xFFu) != 0;
        bool fy = (v.stack_arg(10) & 0xFFu) != 0;
        uint32_t mode = v.stack_arg(11);
        emit_bitmap(v, bm, static_cast<float>(x), static_cast<float>(y),
                    static_cast<float>(w), static_cast<float>(h),
                    static_cast<float>(sx), static_cast<float>(sy),
                    static_cast<float>(sw), static_cast<float>(sh), fx, fy, mode);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00551900u, "gr_d3d_tmapper", [this](rf::vm::RfVm& v, uint32_t) {
        emit_poly(v, static_cast<int>(v.stack_arg(0)), v.stack_arg(1),
                  static_cast<int>(v.stack_arg(2)), v.stack_arg(3), false);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x005587C0u, "gr_d3d_poly", [this](rf::vm::RfVm& v, uint32_t) {
        bool constant_sw = (v.stack_arg(4) & 0xFFu) != 0;
        float sw_val = u32_as_f32(v.stack_arg(5));
        emit_poly(v, static_cast<int>(v.stack_arg(0)), v.stack_arg(1),
                  static_cast<int>(v.stack_arg(2)), v.stack_arg(3), true, constant_sw, sw_val);
        v.ret_cdecl(1);
    });
    vm.hook_guest_address(0x00551460u, "gr_d3d_line", [this](rf::vm::RfVm& v, uint32_t) {
        emit_line_2d(v, u32_as_f32(v.stack_arg(0)), u32_as_f32(v.stack_arg(1)),
                     u32_as_f32(v.stack_arg(2)), u32_as_f32(v.stack_arg(3)), v.stack_arg(4));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x005516E0u, "gr_d3d_line_3d", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });

    vm.hook_guest_address(0x00550820u, "gr_d3d_page_in", [this](rf::vm::RfVm& v, uint32_t) {
        int w = 0, h = 0;
        ensure_texture_loaded(v, static_cast<int>(v.stack_arg(0)), w, h);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x0055CE00u, "gr_d3d_lock", [this](rf::vm::RfVm& v, uint32_t) {
        bool ok = handle_lock(v, static_cast<int>(v.stack_arg(0)),
                              static_cast<int>(v.stack_arg(1)), v.stack_arg(2));
        v.ret_cdecl(ok ? 1u : 0u);
    });
    vm.hook_guest_address(0x0055CF60u, "gr_d3d_unlock", [this](rf::vm::RfVm& v, uint32_t) {
        handle_unlock(v, v.stack_arg(0));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x0055CDC0u, "gr_d3d_texture_mark_dirty", [this](rf::vm::RfVm& v, uint32_t) {
        int bm = static_cast<int>(v.stack_arg(0));
        int slot = bm_slot_from_handle(v, bm);
        std::lock_guard<std::mutex> lk(mu_);
        cpu_textures_.erase(bm);
        pending_gl_deletes_.push_back(bm);
        if (slot >= 0) {
            int anim_prefix = 0x20000000 | ((slot & 0xFFFF) << 8);
            for (auto it = cpu_textures_.begin(); it != cpu_textures_.end(); ) {
                if ((it->first & ~0xFF) == anim_prefix) {
                    pending_gl_deletes_.push_back(it->first);
                    it = cpu_textures_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x0055B520u, "gr_d3d_texture_save_cache", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x0055B550u, "gr_d3d_texture_flush_cache", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x0055D160u, "gr_d3d_texture_add_ref", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x0055D190u, "gr_d3d_texture_remove_ref", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x0055CFA0u, "gr_d3d_get_texel", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });

    // 3D Level Geometry & Skybox hooks (Geo-Mod GSolid + GRoom)
    vm.hook_guest_address(0x0055F5E0u, "gr_d3d_render_static_solid", [this](rf::vm::RfVm& v, uint32_t) {
        emit_static_solid(v, v.stack_arg(0), v.stack_arg(1), static_cast<int>(v.stack_arg(2)));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00553C60u, "gr_d3d_render_movable_solid", [this](rf::vm::RfVm& v, uint32_t) {
        emit_movable_solid(v, v.stack_arg(0), v.stack_arg(1), v.stack_arg(2));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x005536C0u, "render_sky_room", [this](rf::vm::RfVm& v, uint32_t) {
        emit_sky_room(v, v.stack_arg(0));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x004D34D0u, "room_render_alpha_detail", [this](rf::vm::RfVm& v, uint32_t) {
        emit_alpha_detail_room(v, v.stack_arg(0), v.stack_arg(1));
        v.ret_cdecl(0);
    });

    // 3D V3D Prop / Weapon & Skinned Character Mesh hooks
    // Actual RF 1.20 signatures:
    //   gr_d3d_render_v3d_vif(lod_mesh, mesh, pos, orient, lod_index, params)
    //   gr_d3d_render_character_vif(lod_mesh, mesh, pos, orient, ci, lod_index, params)
    vm.hook_guest_address(0x0052DE10u, "gr_d3d_render_v3d_vif", [this](rf::vm::RfVm& v, uint32_t) {
        emit_vif_mesh(v, v.stack_arg(0), v.stack_arg(1), static_cast<int>(v.stack_arg(4)),
                      v.stack_arg(2), v.stack_arg(3), 0u, v.stack_arg(5));
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x0052E9E0u, "gr_d3d_render_character_vif", [this](rf::vm::RfVm& v, uint32_t) {
        emit_vif_mesh(v, v.stack_arg(0), v.stack_arg(1), static_cast<int>(v.stack_arg(5)),
                      v.stack_arg(2), v.stack_arg(3), v.stack_arg(4), v.stack_arg(6));
        v.ret_cdecl(0);
    });

    vm.hook_guest_address(0x00558550u, "gr_d3d_render_face_wireframe", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x00558920u, "gr_d3d_render_geometry_wireframe", [](rf::vm::RfVm& v, uint32_t) { v.ret_cdecl(0); });
    vm.hook_guest_address(0x005596C0u, "gr_d3d_render_face_list_colored", [this](rf::vm::RfVm& v, uint32_t) {
        emit_face_ptr_array(v, v.stack_arg(0), static_cast<int>(v.stack_arg(2)), v.stack_arg(3),
                            (v.stack_arg(4) & 0xFFu) != 0, (v.stack_arg(5) & 0xFFu) != 0, true);
        v.ret_cdecl(0);
    });
    vm.hook_guest_address(0x00561650u, "gr_d3d_render_face_list", [this](rf::vm::RfVm& v, uint32_t) {
        emit_face_ptr_array(v, v.stack_arg(0), static_cast<int>(v.stack_arg(2)), v.stack_arg(3),
                            (v.stack_arg(4) & 0xFFu) != 0, (v.stack_arg(5) & 0xFFu) != 0, false);
        v.ret_cdecl(0);
    });
}

GrGles3Renderer::Cam3D GrGles3Renderer::read_camera(rf::vm::RfVm& vm) const {
    Cam3D c{};
    c.ex = read_f32(vm, kAddrEyePos + 0);
    c.ey = read_f32(vm, kAddrEyePos + 4);
    c.ez = read_f32(vm, kAddrEyePos + 8);
    c.rx = read_f32(vm, kAddrEyeMatrix + 0);
    c.ry = read_f32(vm, kAddrEyeMatrix + 4);
    c.rz = read_f32(vm, kAddrEyeMatrix + 8);
    c.ux = read_f32(vm, kAddrEyeMatrix + 12);
    c.uy = read_f32(vm, kAddrEyeMatrix + 16);
    c.uz = read_f32(vm, kAddrEyeMatrix + 20);
    c.fx = read_f32(vm, kAddrEyeMatrix + 24);
    c.fy = read_f32(vm, kAddrEyeMatrix + 28);
    c.fz = read_f32(vm, kAddrEyeMatrix + 32);

    float msx = read_f32(vm, kAddrMatrixScale + 0);
    float msy = read_f32(vm, kAddrMatrixScale + 4);
    float msz = read_f32(vm, kAddrMatrixScale + 8);
    if (std::fabs(msz) < 1e-6f) msz = 1.0f;
    c.sx = (std::fabs(msx) > 1e-6f) ? (msx / msz) : 1.0f;
    c.sy = (std::fabs(msy) > 1e-6f) ? (msy / msz) : 1.333f;
    c.zn = 0.1f;
    float farz = read_f32(vm, kAddrGrScreen + kOffScreenFarZ);
    c.zf = (farz > 10.0f && farz < 100000.0f) ? farz : 1700.0f;
    return c;
}

void GrGles3Renderer::project_world_to_clip(const Cam3D& cam, float wx, float wy, float wz,
                                            float& cx, float& cy, float& cz, float& cw) const {
    float dx = wx - cam.ex;
    float dy = wy - cam.ey;
    float dz = wz - cam.ez;
    float vx = dx * cam.rx + dy * cam.ry + dz * cam.rz;
    float vy = dx * cam.ux + dy * cam.uy + dz * cam.uz;
    float vz = dx * cam.fx + dy * cam.fy + dz * cam.fz;
    cx = vx * cam.sx;
    cy = vy * cam.sy;
    float a = (cam.zf + cam.zn) / (cam.zf - cam.zn);
    float b = (-2.0f * cam.zf * cam.zn) / (cam.zf - cam.zn);
    cz = vz * a + b;
    cw = vz;
}

void GrGles3Renderer::handle_project_vertex(rf::vm::RfVm& vm, uint32_t vp) {
    if (!vp) return;
    uint8_t flags = vm.read_u8(vp + 0x19);
    if (flags & 1u) return;

    // Match RF's gr_d3d_project_vertex: never project behind-camera vertices (CC_BEHIND = 0x80)
    // or vertices at/behind the near plane. Leaving PF_PROJECTED (bit 0) clear tells callers
    // like gr_3d_bitmap_angle (0x00555AC0/0x00555B20) to skip behind-camera billboards.
    uint8_t codes = vm.read_u8(vp + 0x18);
    if (codes & 0x80u) return;

    float wx = read_f32(vm, vp + 0x00);
    float wy = read_f32(vm, vp + 0x04);
    float wz = read_f32(vm, vp + 0x08);
    float msx = read_f32(vm, kAddrMatrixScale + 0);
    float msy = read_f32(vm, kAddrMatrixScale + 4);
    float msz = read_f32(vm, kAddrMatrixScale + 8);
    if (std::fabs(msx) < 1e-6f) msx = 1.0f;
    if (std::fabs(msy) < 1e-6f) msy = 1.0f;
    if (std::fabs(msz) < 1e-6f) msz = 1.0f;

    float ux = wx / msx;
    float uy = wy / msy;
    float uz = wz / msz;
    if (uz <= 0.01f) return;

    float px = (ux * (msx / msz)) / uz;
    float py = (uy * (msy / msz)) / uz;
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (clip_w <= 0) clip_w = 1280;
    if (clip_h <= 0) clip_h = 800;

    float sx = clip_w * 0.5f * (px + 1.0f) + off_x;
    float sy = clip_h * 0.5f * (1.0f - py) + off_y;
    float zn = 0.1f, zf = 1700.0f;
    float sw = (uz * ((zf + zn) / (zf - zn)) - (2.0f * zf * zn / (zf - zn))) / uz;

    vm.write_u32(vp + 0x0C, f32_as_u32(sx));
    vm.write_u32(vp + 0x10, f32_as_u32(sy));
    vm.write_u32(vp + 0x14, f32_as_u32(sw));
    vm.write_u8(vp + 0x19, static_cast<uint8_t>(flags | 1u));
}

int GrGles3Renderer::ensure_texture_loaded(rf::vm::RfVm& vm, int bm_handle, int& out_w, int& out_h) {
    out_w = 0;
    out_h = 0;
    if (bm_handle < 0) return -1;

    uint32_t u = static_cast<uint32_t>(bm_handle);
    bool is_anim_handle = (u & 0x40000000u) != 0;

    if (!is_anim_handle) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cpu_textures_.find(bm_handle);
        if (it != cpu_textures_.end() && it->second.width > 0 && it->second.height > 0 && !it->second.is_anim) {
            out_w = it->second.width;
            out_h = it->second.height;
            return bm_handle;
        }
    }

    uint32_t bitmaps_va = vm.read_u32(kAddrBmBitmapsPtr);
    int slot = bm_slot_from_handle(vm, bm_handle);
    if (!bitmaps_va || slot < 0 || slot >= 16384) return bm_handle;

    uint32_t entry_va = bitmaps_va + static_cast<uint32_t>(slot) * kBitmapEntrySize;
    std::string name = vm.read_cstr(entry_va + kOffBmName, 32);
    int bm_type = static_cast<int>(vm.read_u32(entry_va + kOffBmType));
    int anim_entry_type = static_cast<int>(vm.read_u32(entry_va + 0x38u)); // 1=first frame, 2=sub-frame
    uint8_t num_frames = vm.read_u8(entry_va + kOffBmNumFrames);
    int frame_idx = 0;
    int tex_key = bm_handle;
    bool is_subframe = false;

    // Exact RF 1.20 logic (0x00511735 & 0x0050F545):
    // base_slot (animated_entry_type == 1) is the header entry with filename and total num_frames.
    // Actual frames 0..N-1 occupy [base_slot + 1 .. base_slot + N] with animated_entry_type == 2
    // and entry->num_frames (+0x43) holding the 1-based sub-index (1..N).
    if (anim_entry_type == 2) {
        int sub_idx = static_cast<int>(num_frames);
        if (sub_idx > 0 && slot >= sub_idx) {
            uint32_t base_va = bitmaps_va + static_cast<uint32_t>(slot - sub_idx) * kBitmapEntrySize;
            std::string base_name = vm.read_cstr(base_va + kOffBmName, 32);
            if (!base_name.empty()) {
                name = base_name;
                frame_idx = sub_idx - 1;
                is_subframe = true;
            }
        }
    }
    // Fallback scan for any unnamed VBM sub-frame
    if (name.empty() && bm_type == 5) {
        for (int back = 1; back <= 128 && (slot - back) >= 0; ++back) {
            uint32_t prev_va = bitmaps_va + static_cast<uint32_t>(slot - back) * kBitmapEntrySize;
            int prev_aet = static_cast<int>(vm.read_u32(prev_va + 0x38u));
            uint8_t prev_nf = vm.read_u8(prev_va + kOffBmNumFrames);
            if (prev_aet != 2 && prev_nf >= back) {
                std::string prev_name = vm.read_cstr(prev_va + kOffBmName, 32);
                if (!prev_name.empty()) {
                    name = prev_name;
                    frame_idx = back - 1;
                    is_subframe = true;
                    break;
                }
            }
        }
    }

    if (!is_subframe && (is_anim_handle || anim_entry_type == 1 || num_frames > 1)) {
        uint32_t now_ms = vm.read_u32(kAddrFrametimeMs);
        int nframes = num_frames > 0 ? static_cast<int>(num_frames) : 1;
        if (is_anim_handle) {
            uint32_t anim_idx = (u & 0xBFFFFFFFu) % 3000u;
            uint32_t anim_va = kAddrBmAnimTable + anim_idx * 0x24u;
            float fpm = read_f32(vm, anim_va + 0x10);
            int loop = static_cast<int>(vm.read_u32(anim_va + 0x14));
            uint8_t start_frame = vm.read_u8(anim_va + 0x18);
            int anim_state = static_cast<int>(vm.read_u32(anim_va + 0x1C));
            if (anim_state == 2) {
                return -1; // One-shot animation already finished (0x0050F49D)
            }
            uint32_t start_ms = vm.read_u32(anim_va + 0x20);
            if (fpm <= 0.0f || fpm > 1.0f) fpm = read_f32(vm, entry_va + kOffBmFramesPerMs);
            if (fpm <= 0.0f || fpm > 1.0f) fpm = 0.015f;
            // Exact RF 1.20 logic (0x0050F4A2): initialize start_ms on first render!
            if (anim_state == 0) {
                uint32_t start_off = static_cast<uint32_t>(static_cast<float>(start_frame) / fpm);
                start_ms = (now_ms >= start_off) ? (now_ms - start_off) : 0u;
                vm.write_u32(anim_va + 0x1C, 1u);
                vm.write_u32(anim_va + 0x20, start_ms);
            }
            uint32_t elapsed = (now_ms >= start_ms) ? (now_ms - start_ms) : 0u;
            int f = static_cast<int>(elapsed * fpm);
            if (nframes > 1) {
                if (loop == 0 && f >= nframes) {
                    vm.write_u32(anim_va + 0x1C, 2u);
                    return -1; // One-shot animation finished (0x0050F558)
                }
                frame_idx = (loop != 0) ? (f % nframes) : std::min(f, nframes - 1);
            }
        } else {
            float fpm = read_f32(vm, entry_va + kOffBmFramesPerMs);
            if (fpm <= 0.0f || fpm > 1.0f) fpm = 0.015f;
            frame_idx = static_cast<int>(now_ms * fpm) % nframes;
        }
        tex_key = 0x20000000 | ((slot & 0xFFFF) << 8) | (frame_idx & 0xFF);
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = cpu_textures_.find(tex_key);
            if (it != cpu_textures_.end() && it->second.width > 0 && it->second.height > 0) {
                out_w = it->second.width;
                out_h = it->second.height;
                return tex_key;
            }
        }
    }

    int w = vm.read_u16(entry_va + kOffBmW);
    int h = vm.read_u16(entry_va + kOffBmH);
    if (w == 0) w = vm.read_u16(entry_va + kOffBmOrigW);
    if (h == 0) h = vm.read_u16(entry_va + kOffBmOrigH);
    int fmt = static_cast<int>(vm.read_u32(entry_va + kOffBmFormat));
    uint32_t locked_data = vm.read_u32(entry_va + kOffBmLockedData);
    uint32_t locked_pal = vm.read_u32(entry_va + kOffBmLockedPal);

    CpuTexture tex;
    tex.is_anim = (!is_subframe && (is_anim_handle || num_frames > 1));
    if (!name.empty()) {
        DecodedImage img = assets_.load_image(name, frame_idx);
        if (img.valid()) {
            tex.width = img.width;
            tex.height = img.height;
            tex.rgba = std::move(img.rgba);
            static int load_logs = 0;
            if (load_logs++ < 40) {
                vm.logf("GR_GLES3 loaded texture bm=%d key=0x%X '%s' f=%d (%dx%d)",
                        bm_handle, tex_key, name.c_str(), frame_idx, tex.width, tex.height);
            }
        }
    }
    if (tex.rgba.empty() && locked_data != 0 && w > 0 && h > 0) {
        if (const uint8_t* src = vm.translate_ptr(locked_data, 1)) {
            const uint8_t* pal = locked_pal ? vm.translate_ptr(locked_pal, 768) : nullptr;
            convert_guest_pixels_to_rgba(src, pal, fmt, w, h, tex.rgba);
            tex.width = w;
            tex.height = h;
        }
    }
    if (tex.rgba.empty() && w > 0 && h > 0) {
        static int miss_logs = 0;
        if (miss_logs++ < 30) {
            vm.logf("GR_GLES3 FALLBACK TEX bm=%d slot=%d type=%d aet=%d nf=%u f=%d fmt=%d '%s' (%dx%d)",
                    bm_handle, slot, bm_type, anim_entry_type, static_cast<unsigned>(num_frames),
                    frame_idx, fmt, name.c_str(), w, h);
        }
        tex.width = w;
        tex.height = h;
        tex.rgba.resize(static_cast<size_t>(w) * h * 4u);
        uint8_t pr = (bm_type == 3) ? 8 : 200;
        uint8_t pg = (bm_type == 3) ? 14 : 200;
        uint8_t pb = (bm_type == 3) ? 10 : 200;
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            tex.rgba[i * 4 + 0] = pr;
            tex.rgba[i * 4 + 1] = pg;
            tex.rgba[i * 4 + 2] = pb;
            tex.rgba[i * 4 + 3] = 255;
        }
    }

    if (tex.width > 0 && tex.height > 0) {
        out_w = tex.width;
        out_h = tex.height;
        std::lock_guard<std::mutex> lk(mu_);
        auto& dst = cpu_textures_[tex_key];
        if (dst.rgba.empty()) {
            tex.revision = ++next_tex_rev_;
            dst = std::move(tex);
        }
    }
    return tex_key;
}

bool GrGles3Renderer::ensure_lightmap_loaded(rf::vm::RfVm& vm, uint32_t lm_va, int lm_bm) {
    if (!lm_va || lm_bm < 0) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cpu_textures_.find(lm_bm);
        if (it != cpu_textures_.end() && it->second.is_lightmap && !it->second.lm_dirty && it->second.width > 0) {
            return true;
        }
    }
    int w = static_cast<int>(vm.read_u32(lm_va + 0x04));
    int h = static_cast<int>(vm.read_u32(lm_va + 0x08));
    uint32_t buf_va = vm.read_u32(lm_va + 0x0C);
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || !buf_va) return false;

    size_t n = static_cast<size_t>(w) * h;
    const uint8_t* src = vm.translate_ptr(buf_va, static_cast<uint32_t>(n * 3u));
    if (!src) return false;

    std::vector<uint8_t> rgba(n * 4u);
    for (size_t i = 0; i < n; ++i) {
        // GLightmap::buf is FORMAT_888_BGR in D3D naming = R, G, B bytes in memory
        rgba[i * 4 + 0] = std::max<uint8_t>(src[i * 3 + 0], 32);
        rgba[i * 4 + 1] = std::max<uint8_t>(src[i * 3 + 1], 32);
        rgba[i * 4 + 2] = std::max<uint8_t>(src[i * 3 + 2], 32);
        rgba[i * 4 + 3] = 255;
    }
    std::lock_guard<std::mutex> lk(mu_);
    auto& tex = cpu_textures_[lm_bm];
    tex.width = w;
    tex.height = h;
    tex.is_lightmap = true;
    tex.lm_dirty = false;
    tex.rgba = std::move(rgba);
    tex.revision = ++next_tex_rev_;
    return true;
}

bool GrGles3Renderer::handle_lock(rf::vm::RfVm& vm, int bm_handle, int section, uint32_t lock_info_va) {
    if (section != 0 || !lock_info_va) return false;
    uint32_t bitmaps_va = vm.read_u32(kAddrBmBitmapsPtr);
    int slot = bm_slot_from_handle(vm, bm_handle);
    if (!bitmaps_va || slot < 0 || slot >= 16384) return false;

    uint32_t entry_va = bitmaps_va + static_cast<uint32_t>(slot) * kBitmapEntrySize;
    int w = vm.read_u16(entry_va + kOffBmW);
    int h = vm.read_u16(entry_va + kOffBmH);
    if (w == 0) w = vm.read_u16(entry_va + kOffBmOrigW);
    if (h == 0) h = vm.read_u16(entry_va + kOffBmOrigH);
    if (w <= 0 || h <= 0) return false;

    int bm_fmt = static_cast<int>(vm.read_u32(entry_va + kOffBmFormat));
    int bm_type = static_cast<int>(vm.read_u32(entry_va + kOffBmType));
    int lock_fmt = 7;
    int bpp = 4;
    if (bm_fmt == 3 || bm_fmt == 4 || bm_fmt == 5) {
        lock_fmt = bm_fmt;
        bpp = 2;
    }

    // If this is a file-backed texture (e.g. greenwater01.vbm locked for reading by RF's
    // procedural water ripple generator 0x004E6780), ensure its real VPP pixels are loaded first!
    int src_tex_key = bm_handle;
    bool need_preseed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cpu_textures_.find(bm_handle);
        if (it == cpu_textures_.end() || it->second.guest_lock_buf == 0 ||
            it->second.width != w || it->second.height != h || it->second.lock_fmt != lock_fmt) {
            need_preseed = (bm_type != 3); // non-USER bitmap (VBM/TGA/etc.)
        }
    }
    if (need_preseed) {
        int tw = 0, th = 0;
        src_tex_key = ensure_texture_loaded(vm, bm_handle, tw, th);
    }

    uint32_t guest_buf = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<uint8_t> seed_rgba;
        if (need_preseed) {
            auto sit = cpu_textures_.find(src_tex_key);
            if (sit != cpu_textures_.end() && sit->second.width == w && sit->second.height == h &&
                sit->second.rgba.size() == static_cast<size_t>(w) * h * 4u) {
                seed_rgba = sit->second.rgba;
            }
        }
        auto& tex = cpu_textures_[bm_handle];
        if (tex.width != w || tex.height != h || tex.guest_lock_buf == 0 || tex.lock_fmt != lock_fmt) {
            tex.width = w;
            tex.height = h;
            tex.lock_fmt = lock_fmt;
            if (!tex.is_lightmap) {
                if (!seed_rgba.empty()) {
                    tex.rgba = seed_rgba;
                } else {
                    tex.rgba.resize(static_cast<size_t>(w) * h * 4u, 0);
                }
                tex.revision = ++next_tex_rev_;
            }
            tex.guest_lock_buf = vm.heap_alloc(static_cast<uint32_t>(w * h * bpp), true);
            if (tex.guest_lock_buf && !seed_rgba.empty()) {
                if (uint8_t* dst = vm.translate_ptr(tex.guest_lock_buf, static_cast<uint32_t>(w * h * bpp))) {
                    convert_rgba_to_guest_pixels(seed_rgba.data(), lock_fmt, w, h, dst);
                    static int seed_logs = 0;
                    if (seed_logs++ < 12) {
                        std::string bname = vm.read_cstr(entry_va + kOffBmName, 32);
                        vm.logf("GR_GLES3 lock seeded '%s' bm=%d fmt=%d (%dx%d) px0=(%u,%u,%u,%u)",
                                bname.c_str(), bm_handle, lock_fmt, w, h,
                                seed_rgba[0], seed_rgba[1], seed_rgba[2], seed_rgba[3]);
                    }
                }
            }
        }
        guest_buf = tex.guest_lock_buf;
    }
    if (!guest_buf) return false;

    vm.write_u32(lock_info_va + 0x00, static_cast<uint32_t>(bm_handle));
    vm.write_u32(lock_info_va + 0x04, static_cast<uint32_t>(section));
    vm.write_u32(lock_info_va + 0x08, static_cast<uint32_t>(lock_fmt));
    vm.write_u32(lock_info_va + 0x0C, guest_buf);
    vm.write_u32(lock_info_va + 0x10, static_cast<uint32_t>(w));
    vm.write_u32(lock_info_va + 0x14, static_cast<uint32_t>(h));
    vm.write_u32(lock_info_va + 0x18, static_cast<uint32_t>(w * bpp));
    return true;
}

void GrGles3Renderer::handle_unlock(rf::vm::RfVm& vm, uint32_t lock_info_va) {
    if (!lock_info_va) return;
    int bm_handle = static_cast<int>(vm.read_u32(lock_info_va + 0x00));
    int lock_fmt = static_cast<int>(vm.read_u32(lock_info_va + 0x08));
    uint32_t guest_buf = vm.read_u32(lock_info_va + 0x0C);
    int w = static_cast<int>(vm.read_u32(lock_info_va + 0x10));
    int h = static_cast<int>(vm.read_u32(lock_info_va + 0x14));
    if (!guest_buf || w <= 0 || h <= 0) return;

    int bpp = (lock_fmt == 3 || lock_fmt == 4 || lock_fmt == 5) ? 2 : 4;
    const uint8_t* src = vm.translate_ptr(guest_buf, static_cast<uint32_t>(w * h * bpp));
    if (!src) return;

    std::lock_guard<std::mutex> lk(mu_);
    auto& tex = cpu_textures_[bm_handle];
    if (tex.is_lightmap) {
        // Lightmaps are read in true 24-bit RGB directly from GLightmap::buf on next draw
        tex.lm_dirty = true;
        return;
    }
    tex.width = w;
    tex.height = h;
    convert_guest_pixels_to_rgba(src, nullptr, lock_fmt, w, h, tex.rgba);
    tex.revision = ++next_tex_rev_;
}

void GrGles3Renderer::emit_clear(rf::vm::RfVm& vm) {
    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;

    uint8_t r = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 0);
    uint8_t g = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 1);
    uint8_t b = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 2);
    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kClear;
    cmd.clear_r = r / 255.0f;
    cmd.clear_g = g / 255.0f;
    cmd.clear_b = b / 255.0f;
    cmd.clear_a = 1.0f;
    cmd.use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);
    cmd.clip_x = off_x;
    cmd.clip_y = off_y;
    cmd.clip_w = clip_w;
    cmd.clip_h = clip_h;
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_zclear(rf::vm::RfVm& vm) {
    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;

    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kClearZ;
    cmd.use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);
    cmd.clip_x = off_x;
    cmd.clip_y = off_y;
    cmd.clip_w = clip_w;
    cmd.clip_h = clip_h;
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_copy_backbuffer(rf::vm::RfVm& vm, int x, int y, int w, int h, int dst_bm) {
    if (dst_bm < 0 || w <= 0 || h <= 0) return;

    int bm_w = w;
    int bm_h = h;
    uint32_t bitmaps_va = vm.read_u32(kAddrBmBitmapsPtr);
    int slot = bm_slot_from_handle(vm, dst_bm);
    if (bitmaps_va && slot >= 0 && slot < 16384) {
        uint32_t entry_va = bitmaps_va + static_cast<uint32_t>(slot) * kBitmapEntrySize;
        int ew = vm.read_u16(entry_va + kOffBmW);
        int eh = vm.read_u16(entry_va + kOffBmH);
        if (ew == 0) ew = vm.read_u16(entry_va + kOffBmOrigW);
        if (eh == 0) eh = vm.read_u16(entry_va + kOffBmOrigH);
        if (ew > 0 && eh > 0) {
            bm_w = ew;
            bm_h = eh;
        }
    }
    int tex_w = std::max(bm_w, w);
    int tex_h = std::max(bm_h, h);

    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& tex = cpu_textures_[dst_bm];
        tex.width = tex_w;
        tex.height = tex_h;
        tex.is_rtt = true;
        tex.revision = ++next_tex_rev_;
    }

    static int s_rtt_logs = 0;
    if (s_rtt_logs++ < 12) {
        vm.logf("GR_GLES3 copy_backbuffer #%d: rect=(%d,%d %dx%d) -> bm=%d (tex=%dx%d)",
                s_rtt_logs, x, y, w, h, dst_bm, tex_w, tex_h);
    }

    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kCopyBackbuffer;
    cmd.bm_handle = dst_bm;
    cmd.clip_x = x;
    cmd.clip_y = y;
    cmd.clip_w = w;
    cmd.clip_h = h;
    cmd.rtt_tex_w = tex_w;
    cmd.rtt_tex_h = tex_h;
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_bitmap(rf::vm::RfVm& vm, int bm_handle, float x, float y, float w, float h,
                                  float sx, float sy, float sw, float sh, bool flip_x, bool flip_y, uint32_t mode) {
    bitmap_count_++;
    int bm_w = 0, bm_h = 0;
    int tex_key = ensure_texture_loaded(vm, bm_handle, bm_w, bm_h);
    if (bm_w <= 0 || bm_h <= 0) return;

    sw = std::min(sw, static_cast<float>(bm_w) - sx);
    sh = std::min(sh, static_cast<float>(bm_h) - sy);
    if (sw <= 0.0f || sh <= 0.0f || w <= 0.0f || h <= 0.0f) return;

    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;
    build_frame_.screen_w = scr_w;
    build_frame_.screen_h = scr_h;

    float gx0 = static_cast<float>(off_x) + x;
    float gx1 = static_cast<float>(off_x) + x + w;
    float gy0 = static_cast<float>(off_y) + y;
    float gy1 = static_cast<float>(off_y) + y + h;
    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);
    int out_cx = off_x, out_cy = off_y, out_cw = clip_w, out_ch = clip_h;
    if (g_hud_2d_xform.active) {
        gx0 = hud_tx(gx0);
        gx1 = hud_tx(gx1);
        gy0 = hud_ty(gy0);
        gy1 = hud_ty(gy1);
        if (use_clip && g_hud_2d_xform.transform_clip) {
            hud_transform_clip(scr_w, scr_h, out_cx, out_cy, out_cw, out_ch);
        }
    }

    float x0 = gx0 / static_cast<float>(scr_w) * 2.0f - 1.0f;
    float x1 = gx1 / static_cast<float>(scr_w) * 2.0f - 1.0f;
    float y0 = gy0 / static_cast<float>(scr_h) * -2.0f + 1.0f;
    float y1 = gy1 / static_cast<float>(scr_h) * -2.0f + 1.0f;

    float u0 = sx / static_cast<float>(bm_w);
    float u1 = (sx + sw) / static_cast<float>(bm_w);
    float v0 = sy / static_cast<float>(bm_h);
    float v1 = (sy + sh) / static_cast<float>(bm_h);
    if (flip_x) std::swap(u0, u1);
    if (flip_y) std::swap(v0, v1);

    uint8_t r = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 0);
    uint8_t g = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 1);
    uint8_t b = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 2);
    uint8_t a = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 3);

    uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
    GlesVertex q[6] = {
        { x0, y0, 0.0f, 1.0f, u0, v0, 0, 0, r, g, b, a },
        { x1, y0, 0.0f, 1.0f, u1, v0, 0, 0, r, g, b, a },
        { x1, y1, 0.0f, 1.0f, u1, v1, 0, 0, r, g, b, a },
        { x0, y0, 0.0f, 1.0f, u0, v0, 0, 0, r, g, b, a },
        { x1, y1, 0.0f, 1.0f, u1, v1, 0, 0, r, g, b, a },
        { x0, y1, 0.0f, 1.0f, u0, v1, 0, 0, r, g, b, a },
    };
    build_frame_.verts.insert(build_frame_.verts.end(), q, q + 6);

    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kTriangles;
    cmd.bm_handle = tex_key;
    cmd.mode = mode;
    cmd.vert_offset = base;
    cmd.vert_count = 6;
    cmd.use_clip = use_clip;
    cmd.clip_x = out_cx;
    cmd.clip_y = out_cy;
    cmd.clip_w = out_cw;
    cmd.clip_h = out_ch;
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_poly(rf::vm::RfVm& vm, int nv, uint32_t verts_pp, int attr, uint32_t mode, bool is_3d,
                                bool constant_sw, float sw_val) {
    if (nv < 3 || nv > 64 || !verts_pp) return;
    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;

    uint32_t ts = (mode >> 0) & 0x1Fu;
    uint32_t cs = (mode >> 5) & 0x1Fu;
    uint32_t as = (mode >> 10) & 0x1Fu;
    uint32_t zbt = (mode >> 20) & 0x1Fu;

    int bm_handle = -1;
    if (ts != 0) {
        int raw_bm = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenCurTex1));
        if (raw_bm < 0) return;
        int tw = 0, th = 0;
        bm_handle = ensure_texture_loaded(vm, raw_bm, tw, th);
        if (bm_handle < 0) return; // Finished one-shot animated VBM or invalid texture -> do not draw solid white quad!
        if (tw <= 0 || th <= 0) {
            static int bad_poly_tex_logs = 0;
            if (bad_poly_tex_logs++ < 25) {
                vm.logf("GR_GLES3 POLY MISSING TEX raw_bm=0x%X key=0x%X mode=0x%X is3d=%d attr=0x%X",
                        static_cast<uint32_t>(raw_bm), static_cast<uint32_t>(bm_handle), mode, is_3d ? 1 : 0, attr);
            }
            return;
        }
    }

    bool use_vert_color = (ts == 0) || (cs != 1u);
    bool use_vert_alpha = (ts == 0) || (as != 2u);
    uint8_t def_r = use_vert_color ? vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 0) : 255;
    uint8_t def_g = use_vert_color ? vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 1) : 255;
    uint8_t def_b = use_vert_color ? vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 2) : 255;
    uint8_t def_a = use_vert_alpha ? vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 3) : 255;

    float msz = read_f32(vm, kAddrMatrixScale + 8);
    if (std::fabs(msz) < 1e-6f) msz = 1.0f;
    float zn = 0.1f, zf = 1700.0f;
    float za = (zf + zn) / (zf - zn);
    float zb = (-2.0f * zf * zn) / (zf - zn);

    bool use_depth_2d = (!is_3d) && (zbt != 0);

    GlesVertex poly_v[64];
    const uint8_t* vp_arr = vm.translate_ptr(verts_pp, static_cast<uint32_t>(nv) * 4u);

    // For 3D polygons (gr_d3d_poly), prefer true homogeneous 3D clip-space coordinates
    // whenever valid camera-space (wx, wy, wz) are present — even if the caller pre-called
    // gr_project_vertex (e.g. VfxPartSys water splash triangles at 0x00557460). That lets
    // GLES3 hardware frustum clipping clip near/behind-camera splash triangles cleanly instead
    // of exploding across the screen from 2D pre-projected coordinates.
    bool use_3d_clip = false;
    if (is_3d) {
        bool any_nonzero_3d = false;
        bool all_finite_3d = true;
        bool any_in_front = false;
        for (int i = 0; i < nv; ++i) {
            uint32_t vp = vp_arr ? ptr_u32(vp_arr, static_cast<uint32_t>(i) * 4u)
                                 : vm.read_u32(verts_pp + static_cast<uint32_t>(i) * 4u);
            if (!vp) return;
            const uint8_t* vptr = vm.translate_ptr(vp, 0x0Cu);
            float wx = vptr ? ptr_f32(vptr, 0x00) : read_f32(vm, vp + 0x00);
            float wy = vptr ? ptr_f32(vptr, 0x04) : read_f32(vm, vp + 0x04);
            float wz = vptr ? ptr_f32(vptr, 0x08) : read_f32(vm, vp + 0x08);
            if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz)) {
                all_finite_3d = false;
                break;
            }
            if (std::fabs(wx) > 1e-6f || std::fabs(wy) > 1e-6f || std::fabs(wz) > 1e-6f) {
                any_nonzero_3d = true;
            }
            if ((wz / msz) > 0.01f) any_in_front = true;
        }
        if (all_finite_3d && any_nonzero_3d) {
            if (!any_in_front) return; // Entire 3D polygon is behind camera
            use_3d_clip = true;
        }
    }

    for (int i = 0; i < nv; ++i) {
        uint32_t vp = vp_arr ? ptr_u32(vp_arr, static_cast<uint32_t>(i) * 4u)
                             : vm.read_u32(verts_pp + static_cast<uint32_t>(i) * 4u);
        if (!vp) return;
        const uint8_t* vptr = vm.translate_ptr(vp, 0x30u);
        float u1 = vptr ? ptr_f32(vptr, 0x1C) : read_f32(vm, vp + 0x1C);
        float v1 = vptr ? ptr_f32(vptr, 0x20) : read_f32(vm, vp + 0x20);
        uint8_t r = (use_vert_color && (attr & 4)) ? (vptr ? vptr[0x2C] : vm.read_u8(vp + 0x2C)) : def_r;
        uint8_t g = (use_vert_color && (attr & 4)) ? (vptr ? vptr[0x2D] : vm.read_u8(vp + 0x2D)) : def_g;
        uint8_t b = (use_vert_color && (attr & 4)) ? (vptr ? vptr[0x2E] : vm.read_u8(vp + 0x2E)) : def_b;
        uint8_t a = (use_vert_alpha && (attr & 8)) ? (vptr ? vptr[0x2F] : vm.read_u8(vp + 0x2F)) : def_a;
        uint8_t vflags = vptr ? vptr[0x19] : vm.read_u8(vp + 0x19);

        if (use_3d_clip || (is_3d && !(vflags & 1u))) {
            float wx = vptr ? ptr_f32(vptr, 0x00) : read_f32(vm, vp + 0x00);
            float wy = vptr ? ptr_f32(vptr, 0x04) : read_f32(vm, vp + 0x04);
            float wz = vptr ? ptr_f32(vptr, 0x08) : read_f32(vm, vp + 0x08);
            float cx = wx / msz;
            float cy = wy / msz;
            float cw = wz / msz;
            float cz = cw * za + zb;
            if (constant_sw && std::fabs(sw_val) > 1e-4f) {
                float uz = sw_val / msz;
                float ndc_z = (uz * za + zb) / uz;
                cz = ndc_z * cw;
            }
            poly_v[i] = { cx, cy, cz, cw, u1, v1, 0, 0, r, g, b, a };
        } else {
            float sx = vptr ? ptr_f32(vptr, 0x0C) : read_f32(vm, vp + 0x0C);
            float sy = vptr ? ptr_f32(vptr, 0x10) : read_f32(vm, vp + 0x10);
            float sz = 0.0f;
            float w_clip = 1.0f;
            if (is_3d || use_depth_2d) {
                float sw = vptr ? ptr_f32(vptr, 0x14) : read_f32(vm, vp + 0x14);
                if (constant_sw && std::fabs(sw_val) > 1e-4f) {
                    float uz = sw_val / msz;
                    sw = (uz * za + zb) / uz;
                }
                sz = std::clamp(sw, -0.9999f, 0.9999f);
                // Unproject eye-space W so GPU does perspective-correct UV & fog interpolation
                float denom = za - sz;
                if (std::fabs(denom) > 1e-5f) {
                    float eye_w = -zb / denom;
                    if (eye_w > 0.05f && eye_w < 5000.0f) w_clip = eye_w;
                }
            }
            bool apply_hud_2d = (!is_3d && !use_depth_2d && g_hud_2d_xform.active);
            float ndc_x, ndc_y;
            if (apply_hud_2d) {
                ndc_x = hud_tx(sx) / static_cast<float>(scr_w) * 2.0f - 1.0f;
                ndc_y = hud_ty(sy) / static_cast<float>(scr_h) * -2.0f + 1.0f;
            } else {
                ndc_x = (sx - static_cast<float>(off_x)) / static_cast<float>(clip_w) * 2.0f - 1.0f;
                ndc_y = (sy - static_cast<float>(off_y)) / static_cast<float>(clip_h) * -2.0f + 1.0f;
            }
            poly_v[i] = {
                ndc_x * w_clip,
                ndc_y * w_clip,
                sz * w_clip,
                w_clip, u1, v1, 0, 0, r, g, b, a
            };
        }
    }

    uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
    for (int i = 2; i < nv; ++i) {
        build_frame_.verts.push_back(poly_v[0]);
        build_frame_.verts.push_back(poly_v[i - 1]);
        build_frame_.verts.push_back(poly_v[i]);
    }

    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);
    int out_cx = off_x, out_cy = off_y, out_cw = clip_w, out_ch = clip_h;
    bool apply_hud_2d_cmd = (!is_3d && !use_depth_2d && g_hud_2d_xform.active);
    if (apply_hud_2d_cmd && use_clip && g_hud_2d_xform.transform_clip) {
        hud_transform_clip(scr_w, scr_h, out_cx, out_cy, out_cw, out_ch);
    }

    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kTriangles;
    cmd.bm_handle = bm_handle;
    cmd.mode = mode;
    cmd.is_3d = is_3d || use_depth_2d;
    cmd.use_poly_offset = (is_3d && zbt == 1u);
    cmd.use_clip = use_clip;
    cmd.use_clip_viewport = use_clip && !apply_hud_2d_cmd;
    cmd.clip_x = out_cx;
    cmd.clip_y = out_cy;
    cmd.clip_w = out_cw;
    cmd.clip_h = out_ch;
    cmd.vert_offset = base;
    cmd.vert_count = static_cast<uint32_t>((nv - 2) * 3);
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_line_2d(rf::vm::RfVm& vm, float x1, float y1, float x2, float y2, uint32_t mode) {
    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;

    uint8_t r = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 0);
    uint8_t g = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 1);
    uint8_t b = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 2);
    uint8_t a = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 3);

    float gx1 = static_cast<float>(off_x) + x1;
    float gy1 = static_cast<float>(off_y) + y1;
    float gx2 = static_cast<float>(off_x) + x2;
    float gy2 = static_cast<float>(off_y) + y2;
    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);
    int out_cx = off_x, out_cy = off_y, out_cw = clip_w, out_ch = clip_h;
    if (g_hud_2d_xform.active) {
        gx1 = hud_tx(gx1);
        gy1 = hud_ty(gy1);
        gx2 = hud_tx(gx2);
        gy2 = hud_ty(gy2);
        if (use_clip && g_hud_2d_xform.transform_clip) {
            hud_transform_clip(scr_w, scr_h, out_cx, out_cy, out_cw, out_ch);
        }
    }

    uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
    build_frame_.verts.push_back({ gx1 / scr_w * 2.0f - 1.0f, gy1 / scr_h * -2.0f + 1.0f, 0, 1, 0, 0, 0, 0, r, g, b, a });
    build_frame_.verts.push_back({ gx2 / scr_w * 2.0f - 1.0f, gy2 / scr_h * -2.0f + 1.0f, 0, 1, 0, 0, 0, 0, r, g, b, a });

    GlesDrawCmd cmd;
    cmd.type = GlesDrawCmd::kLines;
    cmd.bm_handle = -1;
    cmd.mode = mode;
    cmd.use_clip = use_clip;
    cmd.clip_x = out_cx;
    cmd.clip_y = out_cy;
    cmd.clip_w = out_cw;
    cmd.clip_h = out_ch;
    cmd.vert_offset = base;
    cmd.vert_count = 2;
    build_frame_.cmds.push_back(cmd);
}

void GrGles3Renderer::emit_face_decals(rf::vm::RfVm& vm, const Cam3D& cam, const uint8_t* fp, int lm_bm,
                                       const float (*face_pos)[3], const float (*face_lm_uv)[2], int face_nv,
                                       uint8_t shade, bool use_clip, int off_x, int off_y, int clip_w, int clip_h,
                                       bool fog_on, float fog_r, float fog_g, float fog_b, float fog_near, float fog_far) {
    uint32_t dpoly_va = ptr_u32(fp, 0x4C); // GFace::decal_list (GDecalPoly*)
    if (!dpoly_va) return;

    // Precompute planar barycentric basis on the parent face to interpolate lightmap UVs (u2, v2)
    bool has_lm_basis = false;
    float p0[3] = {}, e1[3] = {}, e2[3] = {};
    float d11 = 0, d12 = 0, d22 = 0, inv_det = 0;
    float uv0[2] = {}, duv1[2] = {}, duv2[2] = {};
    if (lm_bm >= 0 && face_pos && face_lm_uv && face_nv >= 3) {
        p0[0] = face_pos[0][0]; p0[1] = face_pos[0][1]; p0[2] = face_pos[0][2];
        e1[0] = face_pos[1][0] - p0[0]; e1[1] = face_pos[1][1] - p0[1]; e1[2] = face_pos[1][2] - p0[2];
        int best_k = -1;
        float best_area2 = 1e-8f;
        for (int k = 2; k < face_nv; ++k) {
            float tx = face_pos[k][0] - p0[0];
            float ty = face_pos[k][1] - p0[1];
            float tz = face_pos[k][2] - p0[2];
            float cx = e1[1] * tz - e1[2] * ty;
            float cy = e1[2] * tx - e1[0] * tz;
            float cz = e1[0] * ty - e1[1] * tx;
            float a2 = cx * cx + cy * cy + cz * cz;
            if (a2 > best_area2) {
                best_area2 = a2;
                best_k = k;
            }
        }
        if (best_k >= 2) {
            e2[0] = face_pos[best_k][0] - p0[0];
            e2[1] = face_pos[best_k][1] - p0[1];
            e2[2] = face_pos[best_k][2] - p0[2];
            d11 = e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2];
            d12 = e1[0] * e2[0] + e1[1] * e2[1] + e1[2] * e2[2];
            d22 = e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2];
            float det = d11 * d22 - d12 * d12;
            if (std::fabs(det) > 1e-8f) {
                inv_det = 1.0f / det;
                uv0[0] = face_lm_uv[0][0]; uv0[1] = face_lm_uv[0][1];
                duv1[0] = face_lm_uv[1][0] - uv0[0]; duv1[1] = face_lm_uv[1][1] - uv0[1];
                duv2[0] = face_lm_uv[best_k][0] - uv0[0]; duv2[1] = face_lm_uv[best_k][1] - uv0[1];
                has_lm_basis = true;
            }
        }
    }

    int guard = 0;
    while (dpoly_va && guard++ < 64) {
        const uint8_t* dp = vm.translate_ptr(dpoly_va, 0x534u);
        if (!dp) break;
        uint32_t next_va = ptr_u32(dp, 0x530);
        uint32_t decal_va = ptr_u32(dp, 0x524);
        if (decal_va) {
            const uint8_t* decp = vm.translate_ptr(decal_va, 0x54u);
            if (decp) {
                uint32_t dflags = ptr_u32(decp, 0x50);
                uint8_t alpha = decp[0x4C];
                int bm_id = static_cast<int>(ptr_u32(decp, 0x3C));
                if (!(dflags & 0x80000000u) && alpha > 0 && bm_id >= 0) {
                    int tw = 0, th = 0;
                    int tex_key = ensure_texture_loaded(vm, bm_id, tw, th);
                    if (tex_key >= 0 && tw > 0 && th > 0) {
                        bool self_lit = (dflags & 0x20u) != 0;
                        bool is_level_decal = (dflags & 0x08u) != 0;
                        bool tile_u = (dflags & 0x40u) != 0;
                        bool tile_v = (dflags & 0x80u) != 0;

                        GlesVertex dverts[64];
                        int out_nv = 0;
                        int decal_lm = -1;

                        if (is_level_decal) {
                            // Level decals (wall posters, banners, signs — face->flags |= 0x200000):
                            // GDecalPoly stores per-face-vertex (u, v) at +0x00 (stride 8) instead of
                            // pre-clipped vertices at +0xD4 (see 0x004D66B5). Clip the parent face
                            // polygon against [0, 1] on non-tiled UV axes so posters never bleed.
                            if (face_pos && face_lm_uv && face_nv >= 3 && face_nv <= 25) {
                                struct ClipVert {
                                    float x, y, z, u, v, u2, v2;
                                };
                                ClipVert buf_a[48], buf_b[48];
                                int cnt = face_nv;
                                for (int i = 0; i < cnt; ++i) {
                                    buf_a[i] = {
                                        face_pos[i][0], face_pos[i][1], face_pos[i][2],
                                        ptr_f32(dp, static_cast<uint32_t>(i) * 8u + 0u),
                                        ptr_f32(dp, static_cast<uint32_t>(i) * 8u + 4u),
                                        face_lm_uv[i][0], face_lm_uv[i][1]
                                    };
                                }
                                auto clip_halfspace = [](const ClipVert* in, int in_n, ClipVert* out,
                                                         auto eval_fn) -> int {
                                    if (in_n < 3) return 0;
                                    int n = 0;
                                    ClipVert prev = in[in_n - 1];
                                    float prev_d = eval_fn(prev);
                                    for (int i = 0; i < in_n; ++i) {
                                        const ClipVert& cur = in[i];
                                        float cur_d = eval_fn(cur);
                                        bool cur_in = (cur_d >= 0.0f);
                                        bool prev_in = (prev_d >= 0.0f);
                                        if (cur_in != prev_in && n < 48) {
                                            float denom = prev_d - cur_d;
                                            float t = (std::fabs(denom) > 1e-7f) ? (prev_d / denom) : 0.0f;
                                            t = std::clamp(t, 0.0f, 1.0f);
                                            out[n++] = {
                                                prev.x + (cur.x - prev.x) * t,
                                                prev.y + (cur.y - prev.y) * t,
                                                prev.z + (cur.z - prev.z) * t,
                                                prev.u + (cur.u - prev.u) * t,
                                                prev.v + (cur.v - prev.v) * t,
                                                prev.u2 + (cur.u2 - prev.u2) * t,
                                                prev.v2 + (cur.v2 - prev.v2) * t
                                            };
                                        }
                                        if (cur_in && n < 48) {
                                            out[n++] = cur;
                                        }
                                        prev = cur;
                                        prev_d = cur_d;
                                    }
                                    return n;
                                };
                                ClipVert* cur_buf = buf_a;
                                ClipVert* tmp_buf = buf_b;
                                if (!tile_u) {
                                    cnt = clip_halfspace(cur_buf, cnt, tmp_buf, [](const ClipVert& c) { return c.u; });
                                    std::swap(cur_buf, tmp_buf);
                                    cnt = clip_halfspace(cur_buf, cnt, tmp_buf, [](const ClipVert& c) { return 1.0f - c.u; });
                                    std::swap(cur_buf, tmp_buf);
                                }
                                if (!tile_v) {
                                    cnt = clip_halfspace(cur_buf, cnt, tmp_buf, [](const ClipVert& c) { return c.v; });
                                    std::swap(cur_buf, tmp_buf);
                                    cnt = clip_halfspace(cur_buf, cnt, tmp_buf, [](const ClipVert& c) { return 1.0f - c.v; });
                                    std::swap(cur_buf, tmp_buf);
                                }
                                decal_lm = (!self_lit && lm_bm >= 0) ? lm_bm : -1;
                                uint8_t c_rgb = (self_lit || decal_lm >= 0) ? 255 : shade;
                                out_nv = std::min(cnt, 48);
                                for (int i = 0; i < out_nv; ++i) {
                                    float cx, cy, cz, cw;
                                    project_world_to_clip(cam, cur_buf[i].x, cur_buf[i].y, cur_buf[i].z, cx, cy, cz, cw);
                                    dverts[i] = { cx, cy, cz, cw, cur_buf[i].u, cur_buf[i].v,
                                                  cur_buf[i].u2, cur_buf[i].v2, c_rgb, c_rgb, c_rgb, alpha };
                                }
                            }
                        } else {
                            // Dynamic decals (bullet holes, blast scorches — face->flags |= 0x100000):
                            // GDecalPoly stores clipped vertices at +0xD0 (nv) and +0xD4 (stride 0x2C).
                            int nv = static_cast<int>(ptr_u32(dp, 0xD0));
                            if (nv >= 3 && nv <= 25) {
                                decal_lm = (!self_lit && has_lm_basis) ? lm_bm : -1;
                                uint8_t c_rgb = (self_lit || decal_lm >= 0) ? 255 : shade;
                                out_nv = nv;
                                for (int i = 0; i < nv; ++i) {
                                    uint32_t voff = 0xD4u + static_cast<uint32_t>(i) * 0x2Cu;
                                    float u1 = ptr_f32(dp, voff + 0x00);
                                    float v1 = ptr_f32(dp, voff + 0x04);
                                    float wx = ptr_f32(dp, voff + 0x10);
                                    float wy = ptr_f32(dp, voff + 0x14);
                                    float wz = ptr_f32(dp, voff + 0x18);
                                    float cx, cy, cz, cw;
                                    project_world_to_clip(cam, wx, wy, wz, cx, cy, cz, cw);
                                    float u2 = 0.0f, v2 = 0.0f;
                                    if (decal_lm >= 0) {
                                        float dpx = wx - p0[0], dpy = wy - p0[1], dpz = wz - p0[2];
                                        float b1 = dpx * e1[0] + dpy * e1[1] + dpz * e1[2];
                                        float b2 = dpx * e2[0] + dpy * e2[1] + dpz * e2[2];
                                        float s = (b1 * d22 - b2 * d12) * inv_det;
                                        float t = (d11 * b2 - d12 * b1) * inv_det;
                                        u2 = uv0[0] + s * duv1[0] + t * duv2[0];
                                        v2 = uv0[1] + s * duv1[1] + t * duv2[1];
                                    }
                                    dverts[i] = { cx, cy, cz, cw, u1, v1, u2, v2, c_rgb, c_rgb, c_rgb, alpha };
                                }
                            }
                        }

                        if (out_nv >= 3) {
                            uint32_t ts = tile_u ? 8u : (tile_v ? 9u : 2u);
                            // cs=2 (VERTEX_TIMES_TEX), as=3 (VERTEX_ALPHA*TEX_ALPHA), ab=3 (ALPHA), zbt=1 (DEPTH_READ)
                            uint32_t dmode = (ts << 0) | (2u << 5) | (3u << 10) | (3u << 15) | (1u << 20);
                            uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
                            uint32_t added = static_cast<uint32_t>((out_nv - 2) * 3);
                            for (int i = 2; i < out_nv; ++i) {
                                build_frame_.verts.push_back(dverts[0]);
                                build_frame_.verts.push_back(dverts[i - 1]);
                                build_frame_.verts.push_back(dverts[i]);
                            }
                            GlesDrawCmd cmd;
                            cmd.type = GlesDrawCmd::kTriangles;
                            cmd.bm_handle = tex_key;
                            cmd.bm_handle2 = decal_lm;
                            cmd.mode = dmode;
                            cmd.is_3d = true;
                            cmd.use_poly_offset = true;
                            cmd.use_clip = use_clip;
                            cmd.use_clip_viewport = use_clip;
                            cmd.clip_x = off_x;
                            cmd.clip_y = off_y;
                            cmd.clip_w = clip_w;
                            cmd.clip_h = clip_h;
                            cmd.use_fog = fog_on;
                            cmd.fog_r = fog_r; cmd.fog_g = fog_g; cmd.fog_b = fog_b;
                            cmd.fog_near = fog_near; cmd.fog_far = fog_far;
                            cmd.vert_offset = base;
                            cmd.vert_count = added;
                            build_frame_.cmds.push_back(cmd);
                        }
                    }
                }
            }
        }
        dpoly_va = next_va;
    }
}

void GrGles3Renderer::emit_face_list(rf::vm::RfVm& vm, const Cam3D& cam, uint32_t solid_va, uint32_t first_face_va,
                                     int next_list_idx, bool has_model, const float* model_pos, const float* model_mat,
                                     bool alpha_only, bool is_sky) {
    // GSolid::surfaces VArray<GSurface*> is at solid_va + 0xC0 (num=+0xC0, elements=+0xC8)
    int num_surfaces = solid_va ? static_cast<int>(vm.read_u32(solid_va + 0xC0)) : 0;
    uint32_t surfaces_arr = solid_va ? vm.read_u32(solid_va + 0xC8) : 0;

    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;
    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);

    bool fog_on = !is_sky && (vm.read_u8(kAddrGrScreen + kOffScreenFogMode) != 0);
    float fog_r = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 0) / 255.0f;
    float fog_g = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 1) / 255.0f;
    float fog_b = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 2) / 255.0f;
    float fog_near = read_f32(vm, kAddrGrScreen + kOffScreenFogNear);
    float fog_far = read_f32(vm, kAddrGrScreen + kOffScreenFogFar);
    if (fog_far <= fog_near + 0.01f) fog_on = false;

    uint32_t face_va = first_face_va;
    int guard = 0;
    const uint8_t* surf_arr_p = surfaces_arr ? vm.translate_ptr(surfaces_arr, static_cast<uint32_t>(std::max(num_surfaces, 0)) * 4u) : nullptr;
    while (face_va && guard++ < 8192) {
        const uint8_t* fp = vm.translate_ptr(face_va, 0x64u);
        if (!fp) break;
        uint32_t flags = ptr_u32(fp, 0x28);
        int bm_id = static_cast<int>(ptr_u32(fp, 0x30));
        int16_t portal_id = static_cast<int16_t>(ptr_u16(fp, 0x34));
        int16_t surf_idx = static_cast<int16_t>(ptr_u16(fp, 0x36));
        uint32_t edge_head = ptr_u32(fp, 0x40);
        uint32_t next_face = ptr_u32(fp, 0x54u + static_cast<uint32_t>(next_list_idx) * 4u);

        bool skip = (portal_id > 0) || ((flags & 0x2001u) != 0) || !edge_head;
        bool is_see_thru = (flags & 0x40u) != 0;
        if (!skip && (alpha_only ? !is_see_thru : is_see_thru)) {
            skip = true;
        }

        if (!skip) {
            float nx = ptr_f32(fp, 0x00);
            float ny = ptr_f32(fp, 0x04);
            float nz = ptr_f32(fp, 0x08);
            float wnx = nx, wny = ny, wnz = nz;
            if (has_model) {
                wnx = nx * model_mat[0] + ny * model_mat[3] + nz * model_mat[6];
                wny = nx * model_mat[1] + ny * model_mat[4] + nz * model_mat[7];
                wnz = nx * model_mat[2] + ny * model_mat[5] + nz * model_mat[8];
            }

            // Back-face cull single-sided GSolid faces (matches RF 0x004D3517 & 0x00547960).
            // Eliminates Z-fighting between front faces and back-facing undersides of thin
            // metal gratings, steel trusses, recessed glass panes, and thin walls.
            if (!is_sky && !(flags & 0x1000u) && (wnx * wnx + wny * wny + wnz * wnz) > 1e-6f) {
                const uint8_t* fvp0 = vm.translate_ptr(edge_head, 0x04u);
                uint32_t gv0 = fvp0 ? ptr_u32(fvp0, 0x00) : 0u;
                const uint8_t* gvp0 = gv0 ? vm.translate_ptr(gv0, 0x0Cu) : nullptr;
                if (gvp0) {
                    float lx0 = ptr_f32(gvp0, 0x00);
                    float ly0 = ptr_f32(gvp0, 0x04);
                    float lz0 = ptr_f32(gvp0, 0x08);
                    float wx0 = lx0, wy0 = ly0, wz0 = lz0;
                    if (has_model) {
                        wx0 = model_pos[0] + lx0 * model_mat[0] + ly0 * model_mat[3] + lz0 * model_mat[6];
                        wy0 = model_pos[1] + lx0 * model_mat[1] + ly0 * model_mat[4] + lz0 * model_mat[7];
                        wz0 = model_pos[2] + lx0 * model_mat[2] + ly0 * model_mat[5] + lz0 * model_mat[8];
                    }
                    float facing = (cam.ex - wx0) * wnx + (cam.ey - wy0) * wny + (cam.ez - wz0) * wnz;
                    if (facing <= -0.01f) {
                        face_va = next_face;
                        continue;
                    }
                }
            }

            int lm_bm = -1;
            if (!is_sky && surf_arr_p && surf_idx >= 0 && surf_idx < num_surfaces) {
                uint32_t surf_va = ptr_u32(surf_arr_p, static_cast<uint32_t>(surf_idx) * 4u);
                if (const uint8_t* sp = surf_va ? vm.translate_ptr(surf_va, 0x10u) : nullptr) {
                    uint32_t lm_va = ptr_u32(sp, 0x0C);
                    if (const uint8_t* lp = lm_va ? vm.translate_ptr(lm_va, 0x14u) : nullptr) {
                        int cand_lm = static_cast<int>(ptr_u32(lp, 0x10));
                        if (ensure_lightmap_loaded(vm, lm_va, cand_lm)) {
                            lm_bm = cand_lm;
                        }
                    }
                }
            }

            int tw = 0, th = 0;
            int tex_key = ensure_texture_loaded(vm, bm_id, tw, th);

            uint8_t shade = 255;
            if (lm_bm < 0 && !is_sky) {
                float ndl = 0.55f + 0.45f * std::fabs(nx * 0.35f + ny * 0.85f + nz * 0.40f);
                shade = static_cast<uint8_t>(std::clamp(ndl, 0.35f, 1.0f) * 255.0f);
            }

            GlesVertex fverts[64];
            float fpos[64][3];
            float flmuv[64][2];
            int nv = 0;
            uint32_t fv = edge_head;
            while (fv && nv < 64) {
                const uint8_t* fvp = vm.translate_ptr(fv, 0x18u);
                if (!fvp) break;
                uint32_t gv = ptr_u32(fvp, 0x00);
                const uint8_t* gvp = gv ? vm.translate_ptr(gv, 0x0Cu) : nullptr;
                if (!gvp) break;
                float lx = ptr_f32(gvp, 0x00);
                float ly = ptr_f32(gvp, 0x04);
                float lz = ptr_f32(gvp, 0x08);
                float wx = lx, wy = ly, wz = lz;
                if (has_model) {
                    wx = model_pos[0] + lx * model_mat[0] + ly * model_mat[3] + lz * model_mat[6];
                    wy = model_pos[1] + lx * model_mat[1] + ly * model_mat[4] + lz * model_mat[7];
                    wz = model_pos[2] + lx * model_mat[2] + ly * model_mat[5] + lz * model_mat[8];
                }
                float cx, cy, cz, cw;
                project_world_to_clip(cam, wx, wy, wz, cx, cy, cz, cw);
                float u1 = ptr_f32(fvp, 0x04);
                float v1 = ptr_f32(fvp, 0x08);
                float u2 = ptr_f32(fvp, 0x0C);
                float v2 = ptr_f32(fvp, 0x10);
                fpos[nv][0] = wx; fpos[nv][1] = wy; fpos[nv][2] = wz;
                flmuv[nv][0] = u2; flmuv[nv][1] = v2;
                fverts[nv++] = { cx, cy, cz, cw, u1, v1, u2, v2, shade, shade, shade, 255 };
                fv = ptr_u32(fvp, 0x14);
                if (fv == edge_head) break;
            }

            if (nv >= 3) {
                uint32_t ab = alpha_only ? 3u : 0u;
                uint32_t zbt = is_sky ? 1u : (alpha_only ? 5u : 4u);
                uint32_t mode = (1u << 0) | (2u << 5) | (2u << 10) | (ab << 15) | (zbt << 20);

                bool can_merge = !build_frame_.cmds.empty() &&
                                 build_frame_.cmds.back().type == GlesDrawCmd::kTriangles &&
                                 build_frame_.cmds.back().is_3d &&
                                 !build_frame_.cmds.back().use_poly_offset &&
                                 build_frame_.cmds.back().bm_handle == tex_key &&
                                 build_frame_.cmds.back().bm_handle2 == lm_bm &&
                                 build_frame_.cmds.back().mode == mode &&
                                 build_frame_.cmds.back().use_clip == use_clip &&
                                 build_frame_.cmds.back().use_clip_viewport == use_clip &&
                                 (!use_clip || (build_frame_.cmds.back().clip_x == off_x &&
                                                build_frame_.cmds.back().clip_y == off_y &&
                                                build_frame_.cmds.back().clip_w == clip_w &&
                                                build_frame_.cmds.back().clip_h == clip_h));

                uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
                uint32_t added = static_cast<uint32_t>((nv - 2) * 3);
                for (int i = 2; i < nv; ++i) {
                    build_frame_.verts.push_back(fverts[0]);
                    build_frame_.verts.push_back(fverts[i - 1]);
                    build_frame_.verts.push_back(fverts[i]);
                }

                if (can_merge) {
                    build_frame_.cmds.back().vert_count += added;
                } else {
                    GlesDrawCmd cmd;
                    cmd.type = GlesDrawCmd::kTriangles;
                    cmd.bm_handle = tex_key;
                    cmd.bm_handle2 = lm_bm;
                    cmd.mode = mode;
                    cmd.is_3d = true;
                    cmd.use_clip = use_clip;
                    cmd.use_clip_viewport = use_clip;
                    cmd.clip_x = off_x;
                    cmd.clip_y = off_y;
                    cmd.clip_w = clip_w;
                    cmd.clip_h = clip_h;
                    cmd.use_fog = fog_on;
                    cmd.fog_r = fog_r; cmd.fog_g = fog_g; cmd.fog_b = fog_b;
                    cmd.fog_near = fog_near; cmd.fog_far = fog_far;
                    cmd.vert_offset = base;
                    cmd.vert_count = added;
                    build_frame_.cmds.push_back(cmd);
                }

                // Render wall posters, banners, signs, bullet holes, and scorch decals on static faces
                if (!has_model && !is_sky && (flags & 0x300000u) != 0) {
                    emit_face_decals(vm, cam, fp, lm_bm, fpos, flmuv, nv, shade,
                                     use_clip, off_x, off_y, clip_w, clip_h,
                                     fog_on, fog_r, fog_g, fog_b, fog_near, fog_far);
                }
            }
        }
        face_va = next_face;
    }
}

void GrGles3Renderer::emit_static_solid(rf::vm::RfVm& vm, uint32_t solid_va, uint32_t rooms_pp, int num_rooms) {
    if (!solid_va || !rooms_pp || num_rooms <= 0 || num_rooms > 1024) return;
    solid_draws_++;
    Cam3D cam = read_camera(vm);
    bool log_diag = (solid_draws_ == 1);
    if (log_diag) {
        vm.logf("SOLID #1: num_rooms=%d cam=(%.2f,%.2f,%.2f) f=(%.2f,%.2f,%.2f) scale=(%.3f,%.3f)",
                num_rooms, cam.ex, cam.ey, cam.ez, cam.fx, cam.fy, cam.fz, cam.sx, cam.sy);
    }
    static thread_local std::vector<uint32_t> rendered_rooms;
    rendered_rooms.clear();
    auto already_rendered = [&](uint32_t rva) -> bool {
        for (uint32_t prev : rendered_rooms) {
            if (prev == rva) return true;
        }
        rendered_rooms.push_back(rva);
        return false;
    };
    for (int i = 0; i < num_rooms; ++i) {
        uint32_t room_va = vm.read_u32(rooms_pp + static_cast<uint32_t>(i) * 4u);
        if (!room_va) continue;
        if (vm.read_u8(room_va + 0x02) != 0) continue; // is_invisible
        if (already_rendered(room_va)) continue;
        uint32_t face_head = vm.read_u32(room_va + 0x28); // GRoom::face_list.head
        int face_cnt = static_cast<int>(vm.read_u32(room_va + 0x2C));
        int num_details = static_cast<int>(vm.read_u32(room_va + 0x6C));
        uint32_t details_arr = vm.read_u32(room_va + 0x74);
        if (log_diag && i < 8) {
            vm.logf("  room[%d] va=0x%08X faces=%d details=%d", i, room_va, face_cnt, num_details);
            uint32_t f = face_head;
            int k = 0;
            while (f && k < 16) {
                uint32_t fl = vm.read_u32(f + 0x28);
                int bm = static_cast<int>(vm.read_u32(f + 0x30));
                int16_t pid = static_cast<int16_t>(vm.read_u16(f + 0x34));
                int16_t sid = static_cast<int16_t>(vm.read_u16(f + 0x36));
                vm.logf("    face[%d] fl=0x%X bm=%d portal=%d surf=%d n=(%.2f,%.2f,%.2f)",
                        k, fl, bm, pid, sid, read_f32(vm, f+0), read_f32(vm, f+4), read_f32(vm, f+8));
                f = vm.read_u32(f + 0x5C);
                k++;
            }
        }
        emit_face_list(vm, cam, solid_va, face_head, 2 /* FACE_LIST_ROOM */, false, nullptr, nullptr, false, false);

        // Render opaque detail rooms attached to this normal room (deduplicated so none draw twice!)
        if (details_arr && num_details > 0 && num_details < 256) {
            for (int d = 0; d < num_details; ++d) {
                uint32_t droom_va = vm.read_u32(details_arr + static_cast<uint32_t>(d) * 4u);
                if (!droom_va || vm.read_u8(droom_va + 0x02) != 0) continue;
                if (vm.read_u32(droom_va + 0x78) != room_va) continue; // room_to_render_with
                if (already_rendered(droom_va)) continue;
                uint32_t dface_head = vm.read_u32(droom_va + 0x28);
                emit_face_list(vm, cam, solid_va, dface_head, 2, false, nullptr, nullptr, false, false);
            }
        }
    }
}

void GrGles3Renderer::emit_movable_solid(rf::vm::RfVm& vm, uint32_t solid_va, uint32_t pos_va, uint32_t orient_va) {
    if (!solid_va || !pos_va || !orient_va) return;
    solid_draws_++;
    Cam3D cam = read_camera(vm);
    float pos[3] = { read_f32(vm, pos_va + 0), read_f32(vm, pos_va + 4), read_f32(vm, pos_va + 8) };
    float mat[9];
    for (int i = 0; i < 9; ++i) mat[i] = read_f32(vm, orient_va + static_cast<uint32_t>(i) * 4u);
    uint32_t face_head = vm.read_u32(solid_va + 0x70); // GSolid::face_list.head
    emit_face_list(vm, cam, solid_va, face_head, 0 /* FACE_LIST_SOLID */, true, pos, mat, false, false);
}

void GrGles3Renderer::emit_sky_room(rf::vm::RfVm& vm, uint32_t room_va) {
    if (!room_va) return;
    Cam3D cam = read_camera(vm);
    // Skybox follows eye_pos relative to sky_room_center
    float pos[3] = {
        cam.ex - read_f32(vm, kAddrSkyRoomCenter + 0) + read_f32(vm, kAddrSkyRoomOffset + 0),
        cam.ey - read_f32(vm, kAddrSkyRoomCenter + 4) + read_f32(vm, kAddrSkyRoomOffset + 4),
        cam.ez - read_f32(vm, kAddrSkyRoomCenter + 8) + read_f32(vm, kAddrSkyRoomOffset + 8),
    };
    float id[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    uint32_t face_head = vm.read_u32(room_va + 0x28);
    emit_face_list(vm, cam, 0u, face_head, 2, true, pos, id, false, true);
}

void GrGles3Renderer::emit_alpha_detail_room(rf::vm::RfVm& vm, uint32_t room_va, uint32_t solid_va) {
    if (!room_va || !solid_va) return;
    Cam3D cam = read_camera(vm);
    uint32_t face_head = vm.read_u32(room_va + 0x28);
    emit_face_list(vm, cam, solid_va, face_head, 2, false, nullptr, nullptr, true, false);
}

void GrGles3Renderer::emit_face_ptr_array(rf::vm::RfVm& vm, uint32_t solid_va, int num_faces, uint32_t face_ptrs_va,
                                          bool is_liquid, bool use_alpha, bool colored) {
    if (!solid_va || !face_ptrs_va || num_faces <= 0 || num_faces > 8192) return;
    Cam3D cam = read_camera(vm);

    int num_surfaces = static_cast<int>(vm.read_u32(solid_va + 0xC0));
    uint32_t surfaces_arr = vm.read_u32(solid_va + 0xC8);
    const uint8_t* surf_arr_p = surfaces_arr
        ? vm.translate_ptr(surfaces_arr, static_cast<uint32_t>(std::max(num_surfaces, 0)) * 4u)
        : nullptr;
    const uint8_t* ptrs_p = vm.translate_ptr(face_ptrs_va, static_cast<uint32_t>(num_faces) * 4u);
    if (!ptrs_p) return;

    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;
    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);

    bool fog_on = (vm.read_u8(kAddrGrScreen + kOffScreenFogMode) != 0);
    float fog_r = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 0) / 255.0f;
    float fog_g = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 1) / 255.0f;
    float fog_b = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 2) / 255.0f;
    float fog_near = read_f32(vm, kAddrGrScreen + kOffScreenFogNear);
    float fog_far = read_f32(vm, kAddrGrScreen + kOffScreenFogFar);
    if (fog_far <= fog_near + 0.01f) fog_on = false;

    uint32_t mode = 0;
    if (is_liquid) {
        mode = vm.read_u32(kAddrGrLiquidMode);
        if (mode == 0) mode = (1u << 0) | (1u << 5) | (2u << 10) | (3u << 15) | (1u << 20);
    } else if (use_alpha) {
        mode = vm.read_u32(kAddrGrSolidAlphaMode);
        if (mode == 0) mode = (4u << 0) | (1u << 5) | (2u << 10) | (3u << 15) | (5u << 20);
    } else {
        mode = vm.read_u32(kAddrGrSolidMode);
        if (mode == 0) mode = (4u << 0) | (1u << 5) | (0u << 10) | (0u << 15) | (4u << 20);
    }

    uint8_t cr = 255, cg = 255, cb = 255, ca = 255;
    if (colored) {
        cr = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 0);
        cg = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 1);
        cb = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 2);
        ca = vm.read_u8(kAddrGrScreen + kOffScreenCurColor + 3);
        mode = (mode & ~((0x1Fu << 5) | (0x1Fu << 10))) | (2u << 5) | (3u << 10);
    }

    static int s_fl_log = 0;
    for (int fi = 0; fi < num_faces; ++fi) {
        uint32_t face_va = ptr_u32(ptrs_p, static_cast<uint32_t>(fi) * 4u);
        const uint8_t* fp = face_va ? vm.translate_ptr(face_va, 0x64u) : nullptr;
        if (!fp) continue;
        uint32_t flags = ptr_u32(fp, 0x28);
        int bm_id = static_cast<int>(ptr_u32(fp, 0x30));
        int16_t surf_idx = static_cast<int16_t>(ptr_u16(fp, 0x36));
        uint32_t edge_head = ptr_u32(fp, 0x40);
        if (!edge_head) continue;

        // Back-face cull non-liquid single-sided faces (keep liquids visible above & below)
        if (!is_liquid && !(flags & 0x1000u)) {
            float nx = ptr_f32(fp, 0x00);
            float ny = ptr_f32(fp, 0x04);
            float nz = ptr_f32(fp, 0x08);
            if ((nx * nx + ny * ny + nz * nz) > 1e-6f) {
                const uint8_t* fvp0 = vm.translate_ptr(edge_head, 0x04u);
                uint32_t gv0 = fvp0 ? ptr_u32(fvp0, 0x00) : 0u;
                const uint8_t* gvp0 = gv0 ? vm.translate_ptr(gv0, 0x0Cu) : nullptr;
                if (gvp0) {
                    float wx0 = ptr_f32(gvp0, 0x00);
                    float wy0 = ptr_f32(gvp0, 0x04);
                    float wz0 = ptr_f32(gvp0, 0x08);
                    float facing = (cam.ex - wx0) * nx + (cam.ey - wy0) * ny + (cam.ez - wz0) * nz;
                    if (facing <= -0.01f) continue;
                }
            }
        }

        int tw = 0, th = 0;
        int tex_key = ensure_texture_loaded(vm, bm_id, tw, th);
        if (tex_key < 0) continue;

        int lm_bm = -1;
        if (surf_arr_p && surf_idx >= 0 && surf_idx < num_surfaces) {
            uint32_t surf_va = ptr_u32(surf_arr_p, static_cast<uint32_t>(surf_idx) * 4u);
            if (const uint8_t* sp = surf_va ? vm.translate_ptr(surf_va, 0x10u) : nullptr) {
                uint32_t lm_va = ptr_u32(sp, 0x0C);
                if (const uint8_t* lp = lm_va ? vm.translate_ptr(lm_va, 0x14u) : nullptr) {
                    int cand_lm = static_cast<int>(ptr_u32(lp, 0x10));
                    if (ensure_lightmap_loaded(vm, lm_va, cand_lm)) {
                        lm_bm = cand_lm;
                    }
                }
            }
        }

        if (s_fl_log < 8) {
            s_fl_log++;
            vm.logf("GR_GLES3 face_list #%d: n=%d liq=%d alpha=%d col=%d fl=0x%X bm=%d tex=%d(%dx%d) lm=%d mode=0x%X",
                    s_fl_log, num_faces, is_liquid ? 1 : 0, use_alpha ? 1 : 0, colored ? 1 : 0,
                    flags, bm_id, tex_key, tw, th, lm_bm, mode);
        }

        GlesVertex fverts[64];
        float fpos[64][3];
        float flmuv[64][2];
        int nv = 0;
        uint32_t fv = edge_head;
        while (fv && nv < 64) {
            const uint8_t* fvp = vm.translate_ptr(fv, 0x18u);
            if (!fvp) break;
            uint32_t gv = ptr_u32(fvp, 0x00);
            const uint8_t* gvp = gv ? vm.translate_ptr(gv, 0x0Cu) : nullptr;
            if (!gvp) break;
            float wx = ptr_f32(gvp, 0x00);
            float wy = ptr_f32(gvp, 0x04);
            float wz = ptr_f32(gvp, 0x08);
            float cx, cy, cz, cw;
            project_world_to_clip(cam, wx, wy, wz, cx, cy, cz, cw);
            float u1 = ptr_f32(fvp, 0x04);
            float v1 = ptr_f32(fvp, 0x08);
            float u2 = ptr_f32(fvp, 0x0C);
            float v2 = ptr_f32(fvp, 0x10);
            fpos[nv][0] = wx; fpos[nv][1] = wy; fpos[nv][2] = wz;
            flmuv[nv][0] = u2; flmuv[nv][1] = v2;
            fverts[nv++] = { cx, cy, cz, cw, u1, v1, u2, v2, cr, cg, cb, ca };
            fv = ptr_u32(fvp, 0x14);
            if (fv == edge_head) break;
        }

        if (nv >= 3) {
            bool can_merge = !build_frame_.cmds.empty() &&
                             build_frame_.cmds.back().type == GlesDrawCmd::kTriangles &&
                             build_frame_.cmds.back().is_3d &&
                             !build_frame_.cmds.back().use_poly_offset &&
                             build_frame_.cmds.back().bm_handle == tex_key &&
                             build_frame_.cmds.back().bm_handle2 == lm_bm &&
                             build_frame_.cmds.back().mode == mode &&
                             build_frame_.cmds.back().use_fog == fog_on &&
                             build_frame_.cmds.back().use_clip == use_clip &&
                             build_frame_.cmds.back().use_clip_viewport == use_clip &&
                             (!use_clip || (build_frame_.cmds.back().clip_x == off_x &&
                                            build_frame_.cmds.back().clip_y == off_y &&
                                            build_frame_.cmds.back().clip_w == clip_w &&
                                            build_frame_.cmds.back().clip_h == clip_h));

            uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
            uint32_t added = static_cast<uint32_t>((nv - 2) * 3);
            for (int i = 2; i < nv; ++i) {
                build_frame_.verts.push_back(fverts[0]);
                build_frame_.verts.push_back(fverts[i - 1]);
                build_frame_.verts.push_back(fverts[i]);
            }

            if (can_merge) {
                build_frame_.cmds.back().vert_count += added;
            } else {
                GlesDrawCmd cmd;
                cmd.type = GlesDrawCmd::kTriangles;
                cmd.bm_handle = tex_key;
                cmd.bm_handle2 = lm_bm;
                cmd.mode = mode;
                cmd.is_3d = true;
                cmd.use_clip = use_clip;
                cmd.use_clip_viewport = use_clip;
                cmd.clip_x = off_x;
                cmd.clip_y = off_y;
                cmd.clip_w = clip_w;
                cmd.clip_h = clip_h;
                cmd.use_fog = fog_on;
                cmd.fog_r = fog_r; cmd.fog_g = fog_g; cmd.fog_b = fog_b;
                cmd.fog_near = fog_near; cmd.fog_far = fog_far;
                cmd.vert_offset = base;
                cmd.vert_count = added;
                build_frame_.cmds.push_back(cmd);
            }

            if (!is_liquid && (flags & 0x300000u) != 0) {
                emit_face_decals(vm, cam, fp, lm_bm, fpos, flmuv, nv, 255,
                                 use_clip, off_x, off_y, clip_w, clip_h,
                                 fog_on, fog_r, fog_g, fog_b, fog_near, fog_far);
            }
        }
    }
}

void GrGles3Renderer::emit_vif_mesh(rf::vm::RfVm& vm, uint32_t lod_mesh_va, uint32_t explicit_mesh_va, int lod_index,
                                    uint32_t pos_va, uint32_t orient_va, uint32_t ci_va, uint32_t params_va) {
    if ((!lod_mesh_va && !explicit_mesh_va) || !pos_va || !orient_va) return;
    uint32_t mesh_va = explicit_mesh_va;
    if (!mesh_va && lod_mesh_va) {
        int num_levels = static_cast<int>(vm.read_u32(lod_mesh_va + 0x00));
        if (num_levels <= 0 || num_levels > 8) return;
        if (lod_index < 0 || lod_index >= num_levels) lod_index = 0;
        mesh_va = vm.read_u32(lod_mesh_va + 0x04 + static_cast<uint32_t>(lod_index) * 4u);
    }
    if (!mesh_va) return;

    uint32_t chunks_va = vm.read_u32(mesh_va + 0x08);
    uint16_t num_chunks = vm.read_u16(mesh_va + 0x0C);
    if (!chunks_va || num_chunks == 0 || num_chunks > 128) return;

    uint32_t params_flags = params_va ? vm.read_u32(params_va + 0x00) : 0u;
    bool custom_color = (params_flags & 0x08u) != 0; // MRF_SCANNER_2 / flat thermal tint
    uint8_t custom_r = 255, custom_g = 255, custom_b = 255;
    if (custom_color) {
        custom_r = vm.read_u8(params_va + 0x0C + 0);
        custom_g = vm.read_u8(params_va + 0x0C + 1);
        custom_b = vm.read_u8(params_va + 0x0C + 2);
    }
    uint32_t alt_tex_va = params_va ? vm.read_u32(params_va + 0x10) : 0u;
    int alpha_i = params_va ? static_cast<int>(vm.read_u32(params_va + 0x08)) : 255;
    uint8_t mesh_alpha = static_cast<uint8_t>(std::clamp(alpha_i, 0, 255));

    float pos[3] = { read_f32(vm, pos_va + 0), read_f32(vm, pos_va + 4), read_f32(vm, pos_va + 8) };
    float mat[9];
    for (int i = 0; i < 9; ++i) mat[i] = read_f32(vm, orient_va + static_cast<uint32_t>(i) * 4u);

    // Optional bone matrices from CharacterInstance::bone_transforms_final[50] at ci_va + 0x960
    float bones[50][12];
    bool bone_valid[50] = {};
    int num_bones = 50;
    bool has_bones = (ci_va != 0);
    if (has_bones) {
        uint32_t base_char_va = vm.read_u32(ci_va + 0x1D50u);
        if (base_char_va) {
            int nb = static_cast<int>(vm.read_u32(base_char_va + 0x48u));
            if (nb > 0 && nb <= 50) num_bones = nb;
        }
        for (int b = 0; b < 50; ++b) {
            if (b < num_bones) {
                uint32_t bva = ci_va + 0x0960u + static_cast<uint32_t>(b) * 0x30u;
                bool ok = true;
                for (int k = 0; k < 12; ++k) {
                    float v = read_f32(vm, bva + static_cast<uint32_t>(k) * 4u);
                    if (!std::isfinite(v)) { ok = false; break; }
                    bones[b][k] = v;
                }
                bone_valid[b] = ok;
            }
            if (!bone_valid[b]) {
                // Identity 3x3 + zero origin fallback for unused/uninitialized bones
                std::memset(bones[b], 0, sizeof(bones[b]));
                bones[b][0] = bones[b][4] = bones[b][8] = 1.0f;
            }
        }
    }

    mesh_draws_++;
    Cam3D cam = read_camera(vm);

    int scr_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxW));
    int scr_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenMaxH));
    int off_x = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetX));
    int off_y = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenOffsetY));
    int clip_w = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipW));
    int clip_h = static_cast<int>(vm.read_u32(kAddrGrScreen + kOffScreenClipH));
    if (scr_w <= 0) scr_w = 1280;
    if (scr_h <= 0) scr_h = 800;
    if (clip_w <= 0) clip_w = scr_w;
    if (clip_h <= 0) clip_h = scr_h;
    bool use_clip = (off_x != 0 || off_y != 0 || clip_w != scr_w || clip_h != scr_h);

    bool fog_on = (vm.read_u8(kAddrGrScreen + kOffScreenFogMode) != 0);
    float fog_r = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 0) / 255.0f;
    float fog_g = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 1) / 255.0f;
    float fog_b = vm.read_u8(kAddrGrScreen + kOffScreenFogColor + 2) / 255.0f;
    float fog_near = read_f32(vm, kAddrGrScreen + kOffScreenFogNear);
    float fog_far = read_f32(vm, kAddrGrScreen + kOffScreenFogFar);
    if (fog_far <= fog_near + 0.01f) fog_on = false;

    for (uint16_t ci = 0; ci < num_chunks; ++ci) {
        uint32_t cva = chunks_va + static_cast<uint32_t>(ci) * 0x38u;
        uint32_t mode = vm.read_u32(cva + 0x00);
        uint32_t vecs_va = vm.read_u32(cva + 0x04);
        uint32_t norms_va = vm.read_u32(cva + 0x08);
        uint32_t uvs_va = vm.read_u32(cva + 0x0C);
        uint32_t faces_va = vm.read_u32(cva + 0x14);
        uint32_t svo_va = vm.read_u32(cva + 0x18);
        uint32_t wi_va = vm.read_u32(cva + 0x1C);
        int tex_idx = static_cast<int>(vm.read_u32(cva + 0x20));
        uint16_t num_vecs = vm.read_u16(cva + 0x28);
        uint16_t num_faces = vm.read_u16(cva + 0x2A);
        if (!vecs_va || !faces_va || num_vecs == 0 || num_faces == 0 || num_vecs > 8192 || num_faces > 16384) {
            continue;
        }

        int bm_handle = -1;
        if (!custom_color && tex_idx >= 0 && tex_idx < 16) {
            uint32_t tex_table_va = alt_tex_va ? alt_tex_va : (mesh_va + 0x20u);
            int raw_bm = static_cast<int>(vm.read_u32(tex_table_va + static_cast<uint32_t>(tex_idx) * 4u));
            int tw = 0, th = 0;
            bm_handle = ensure_texture_loaded(vm, raw_bm, tw, th);
        }

        const uint8_t* vecs_p = vm.translate_ptr(vecs_va, static_cast<uint32_t>(num_vecs) * 12u);
        const uint8_t* norms_p = norms_va ? vm.translate_ptr(norms_va, static_cast<uint32_t>(num_vecs) * 12u) : nullptr;
        const uint8_t* uvs_p = uvs_va ? vm.translate_ptr(uvs_va, static_cast<uint32_t>(num_vecs) * 8u) : nullptr;
        const uint8_t* svo_p = svo_va ? vm.translate_ptr(svo_va, static_cast<uint32_t>(num_vecs) * 2u) : nullptr;
        const uint8_t* wi_p = (has_bones && wi_va) ? vm.translate_ptr(wi_va, static_cast<uint32_t>(num_vecs) * 8u) : nullptr;
        const uint8_t* faces_p = vm.translate_ptr(faces_va, static_cast<uint32_t>(num_faces) * 8u);
        if (!vecs_p || !faces_p) continue;

        static thread_local std::vector<GlesVertex> xformed;
        xformed.resize(num_vecs);
        for (uint16_t vi = 0; vi < num_vecs; ++vi) {
            int pvi = static_cast<int>(vi);
            if (svo_p) {
                int16_t off = static_cast<int16_t>(ptr_u16(svo_p, vi * 2u));
                if (off > 0 && pvi >= off) pvi -= off;
            }
            float lx = ptr_f32(vecs_p, static_cast<uint32_t>(pvi) * 12u + 0);
            float ly = ptr_f32(vecs_p, static_cast<uint32_t>(pvi) * 12u + 4);
            float lz = ptr_f32(vecs_p, static_cast<uint32_t>(pvi) * 12u + 8);
            if (wi_p) {
                float sx = 0, sy = 0, sz = 0, wsum = 0;
                const uint8_t* wp = wi_p + static_cast<uint32_t>(pvi) * 8u;
                for (int k = 0; k < 4; ++k) {
                    uint8_t wb = wp[k];
                    uint8_t bi = wp[4 + k];
                    if (wb == 0 || bi >= 50) continue;
                    float w = wb * (1.0f / 255.0f);
                    const float* bm = bones[bi];
                    sx += w * (bm[9]  + lx * bm[0] + ly * bm[3] + lz * bm[6]);
                    sy += w * (bm[10] + lx * bm[1] + ly * bm[4] + lz * bm[7]);
                    sz += w * (bm[11] + lx * bm[2] + ly * bm[5] + lz * bm[8]);
                    wsum += w;
                }
                if (wsum > 0.01f) { float inv = 1.0f / wsum; lx = sx * inv; ly = sy * inv; lz = sz * inv; }
            }
            float wx = pos[0] + lx * mat[0] + ly * mat[3] + lz * mat[6];
            float wy = pos[1] + lx * mat[1] + ly * mat[4] + lz * mat[7];
            float wz = pos[2] + lx * mat[2] + ly * mat[5] + lz * mat[8];
            float cx, cy, cz, cw;
            project_world_to_clip(cam, wx, wy, wz, cx, cy, cz, cw);

            uint8_t vr = custom_r, vg = custom_g, vb = custom_b;
            if (!custom_color) {
                uint8_t shade = 220;
                if (norms_p) {
                    float nx = ptr_f32(norms_p, static_cast<uint32_t>(pvi) * 12u + 0);
                    float ny = ptr_f32(norms_p, static_cast<uint32_t>(pvi) * 12u + 4);
                    float nz = ptr_f32(norms_p, static_cast<uint32_t>(pvi) * 12u + 8);
                    float ndl = 0.50f + 0.50f * std::max(0.0f, nx * 0.3f + ny * 0.85f + nz * 0.4f);
                    shade = static_cast<uint8_t>(std::clamp(ndl, 0.35f, 1.0f) * 255.0f);
                }
                vr = vg = vb = shade;
            }
            float u = uvs_p ? ptr_f32(uvs_p, vi * 8u + 0) : 0.0f;
            float v = uvs_p ? ptr_f32(uvs_p, vi * 8u + 4) : 0.0f;
            xformed[vi] = { cx, cy, cz, cw, u, v, 0, 0, vr, vg, vb, mesh_alpha };
        }

        uint32_t base = static_cast<uint32_t>(build_frame_.verts.size());
        uint32_t added = 0;
        for (uint16_t fi = 0; fi < num_faces; ++fi) {
            uint16_t i0 = ptr_u16(faces_p, fi * 8u + 0);
            uint16_t i1 = ptr_u16(faces_p, fi * 8u + 2);
            uint16_t i2 = ptr_u16(faces_p, fi * 8u + 4);
            if (i0 < num_vecs && i1 < num_vecs && i2 < num_vecs) {
                build_frame_.verts.push_back(xformed[i0]);
                build_frame_.verts.push_back(xformed[i1]);
                build_frame_.verts.push_back(xformed[i2]);
                added += 3;
            }
        }

        if (added > 0) {
            if (custom_color) {
                mode = (0u << 0) | (0u << 5) | (0u << 10) | ((mesh_alpha < 255 ? 3u : 0u) << 15) | (4u << 20);
            } else if (has_bones) {
                // RF gr_d3d_render_character_vif (0x0052EB2B) always uses mode 0x00518C41:
                // ts=1(WRAP), cs=2(VERTEX_TIMES_TEXTURE), as=3(VERTEX_TIMES_TEXTURE), ab=3(ALPHA), zbt=5(FULL)
                mode = (1u << 0) | (2u << 5) | (3u << 10) | (3u << 15) | (5u << 20);
            } else if (mode == 0) {
                // Ensure sensible 3D depth & texture mode if chunk mode is 0
                mode = (1u << 0) | (2u << 5) | (3u << 10) | ((mesh_alpha < 255 ? 3u : 0u) << 15) | (4u << 20);
            }
            GlesDrawCmd cmd;
            cmd.type = GlesDrawCmd::kTriangles;
            cmd.bm_handle = bm_handle;
            cmd.mode = mode;
            cmd.is_3d = true;
            cmd.use_clip = use_clip;
            cmd.use_clip_viewport = use_clip;
            cmd.clip_x = off_x;
            cmd.clip_y = off_y;
            cmd.clip_w = clip_w;
            cmd.clip_h = clip_h;
            cmd.use_fog = fog_on;
            cmd.fog_r = fog_r; cmd.fog_g = fog_g; cmd.fog_b = fog_b;
            cmd.fog_near = fog_near; cmd.fog_far = fog_far;
            cmd.vert_offset = base;
            cmd.vert_count = added;
            build_frame_.cmds.push_back(cmd);
        }
    }
}

void GrGles3Renderer::handle_flip(rf::vm::RfVm& vm) {
    flip_count_++;
    // Dash Faction: allow high FPS safely up to 240 FPS and keep square pixel aspect (1.0) for Hor+ FOV
    vm.write_u32(kAddrFrametimeMin, f32_as_u32(1.0f / 240.0f));
    vm.write_u32(kAddrGrScreen + kOffScreenAspect, f32_as_u32(1.0f));

    double now = mono_sec();
    if (fps_window_start_ <= 0.0) {
        fps_window_start_ = now;
        fps_window_flips_ = 0;
    } else {
        fps_window_flips_++;
        double dt = now - fps_window_start_;
        if (dt >= 0.5) {
            game_fps_.store(static_cast<float>(fps_window_flips_ / dt));
            fps_window_start_ = now;
            fps_window_flips_ = 0;
        }
    }

    if (flip_count_ <= 5 || (flip_count_ % 180) == 0) {
        Cam3D cam = read_camera(vm);
        uint32_t lvl_ptr = vm.read_u32(0x00645FD8u + 0x10u); // rf::level.filename.data
        std::string lvl = lvl_ptr ? vm.read_cstr(lvl_ptr, 48) : "";
        vm.logf("GR_GLES3 flip #%llu | GameFPS=%.1f | lvl='%s' pos=(%.2f,%.2f,%.2f) fwd=(%.2f,%.2f,%.2f) (cmds=%zu verts=%zu bitmaps=%llu solids=%llu meshes=%llu)",
                static_cast<unsigned long long>(flip_count_),
                game_fps_.load(),
                lvl.c_str(),
                cam.ex, cam.ey, cam.ez,
                cam.fx, cam.fy, cam.fz,
                build_frame_.cmds.size(),
                build_frame_.verts.size(),
                static_cast<unsigned long long>(bitmap_count_),
                static_cast<unsigned long long>(solid_draws_),
                static_cast<unsigned long long>(mesh_draws_));
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        present_frame_.screen_w = build_frame_.screen_w;
        present_frame_.screen_h = build_frame_.screen_h;
        present_frame_.verts.swap(build_frame_.verts);
        present_frame_.cmds.swap(build_frame_.cmds);
        present_frame_id_ = next_frame_id_++;
        has_frame_ = true;
    }
    build_frame_.verts.clear();
    build_frame_.cmds.clear();
}

void GrGles3Renderer::gl_init() {
    gl_shutdown();
    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
    prog_ = glCreateProgram();
    glAttachShader(prog_, vs);
    glAttachShader(prog_, fs);
    glLinkProgram(prog_);
    glDeleteShader(vs);
    glDeleteShader(fs);

    u_tex_ = glGetUniformLocation(prog_, "uTex");
    u_tex2_ = glGetUniformLocation(prog_, "uTex2");
    u_use_tex_ = glGetUniformLocation(prog_, "uUseTex");
    u_use_tex2_ = glGetUniformLocation(prog_, "uUseTex2");
    u_color_src_ = glGetUniformLocation(prog_, "uColorSrc");
    u_alpha_src_ = glGetUniformLocation(prog_, "uAlphaSrc");
    u_alpha_test_ = glGetUniformLocation(prog_, "uAlphaTest");
    u_fog_enable_ = glGetUniformLocation(prog_, "uFogEnable");
    u_fog_color_ = glGetUniformLocation(prog_, "uFogColor");
    u_fog_range_ = glGetUniformLocation(prog_, "uFogRange");

    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex), reinterpret_cast<void*>(16));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex), reinterpret_cast<void*>(24));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlesVertex), reinterpret_cast<void*>(32));
    glBindVertexArray(0);

    uint32_t white = 0xFFFFFFFFu;
    glGenTextures(1, &white_tex_);
    glBindTexture(GL_TEXTURE_2D, white_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    max_aniso_ = 0.0f;
    const char* exts = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (exts && std::strstr(exts, "GL_EXT_texture_filter_anisotropic") != nullptr) {
        GLfloat max_a = 1.0f;
        glGetFloatv(0x84FFu /*GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT*/, &max_a);
        if (max_a > 1.0f) {
            max_aniso_ = std::min(static_cast<float>(max_a), 16.0f);
        }
    }
}

void GrGles3Renderer::gl_shutdown() {
    for (auto& kv : gl_textures_) {
        if (kv.second.id) glDeleteTextures(1, &kv.second.id);
    }
    gl_textures_.clear();
    if (rtt_fbo_) { glDeleteFramebuffers(1, &rtt_fbo_); rtt_fbo_ = 0; }
    if (fbo_depth_) { glDeleteRenderbuffers(1, &fbo_depth_); fbo_depth_ = 0; }
    if (fbo_color_) { glDeleteRenderbuffers(1, &fbo_color_); fbo_color_ = 0; }
    if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }
    fbo_w_ = 0;
    fbo_h_ = 0;
    has_last_vbo_ = false;
    last_uploaded_frame_id_ = 0;
    if (white_tex_) { glDeleteTextures(1, &white_tex_); white_tex_ = 0; }
    if (vbo_) { glDeleteBuffers(1, &vbo_); vbo_ = 0; }
    if (vao_) { glDeleteVertexArrays(1, &vao_); vao_ = 0; }
    if (prog_) { glDeleteProgram(prog_); prog_ = 0; }
}

void GrGles3Renderer::ensure_fbo(int w, int h) {
    if (w < 64) w = 640;
    if (h < 64) h = 480;
    if (fbo_ && fbo_w_ == w && fbo_h_ == h) return;

    if (rtt_fbo_) { glDeleteFramebuffers(1, &rtt_fbo_); rtt_fbo_ = 0; }
    if (fbo_depth_) { glDeleteRenderbuffers(1, &fbo_depth_); fbo_depth_ = 0; }
    if (fbo_color_) { glDeleteRenderbuffers(1, &fbo_color_); fbo_color_ = 0; }
    if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }

    glGenFramebuffers(1, &fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);

    glGenRenderbuffers(1, &fbo_color_);
    glBindRenderbuffer(GL_RENDERBUFFER, fbo_color_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, fbo_color_);

    glGenRenderbuffers(1, &fbo_depth_);
    glBindRenderbuffer(GL_RENDERBUFFER, fbo_depth_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_depth_);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fbo_w_ = w;
    fbo_h_ = h;
    has_last_vbo_ = false;
}

GLuint GrGles3Renderer::get_or_upload_gl_tex(int bm_handle, bool wrap_s, bool wrap_t, bool want_mipmaps) {
    if (bm_handle < 0) return white_tex_;

    int w = 0, h = 0;
    uint64_t rev = 0;
    std::vector<uint8_t> upload_bytes;
    bool need_upload = false;
    bool can_mipmap = false;
    GLuint existing = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = cpu_textures_.find(bm_handle);
        if (it == cpu_textures_.end()) return white_tex_;
        can_mipmap = want_mipmaps && !it->second.is_rtt && !it->second.is_lightmap && (it->second.guest_lock_buf == 0);
        if (it->second.is_rtt) {
            auto git = gl_textures_.find(bm_handle);
            if (git == gl_textures_.end() || git->second.id == 0) return white_tex_;
            existing = git->second.id;
        } else {
            if (it->second.rgba.empty()) return white_tex_;
            auto git = gl_textures_.find(bm_handle);
            if (git != gl_textures_.end() && git->second.id != 0 && git->second.uploaded_rev == it->second.revision) {
                existing = git->second.id;
            } else {
                w = it->second.width;
                h = it->second.height;
                rev = it->second.revision;
                upload_bytes = it->second.rgba;
                need_upload = true;
            }
        }
    }

    auto& gt = gl_textures_[bm_handle];
    GLuint id = existing;
    if (need_upload) {
        if (!gt.id) glGenTextures(1, &gt.id);
        id = gt.id;
        glBindTexture(GL_TEXTURE_2D, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, upload_bytes.data());
        gt.width = w;
        gt.height = h;
        gt.uploaded_rev = rev;
        gt.has_mipmaps = false;
    } else {
        glBindTexture(GL_TEXTURE_2D, id);
    }

    if (can_mipmap) {
        if (!gt.has_mipmaps) {
            glGenerateMipmap(GL_TEXTURE_2D);
            gt.has_mipmaps = true;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (max_aniso_ > 1.0f) {
            glTexParameterf(GL_TEXTURE_2D, 0x84FEu /*GL_TEXTURE_MAX_ANISOTROPY_EXT*/, max_aniso_);
        }
    } else {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (max_aniso_ > 1.0f) {
            glTexParameterf(GL_TEXTURE_2D, 0x84FEu /*GL_TEXTURE_MAX_ANISOTROPY_EXT*/, 1.0f);
        }
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_s ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_t ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    return id;
}

void GrGles3Renderer::gl_render_latest_frame(int surface_w, int surface_h) {
    bool clear_all_gl = false;
    std::vector<int> deletes;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (gl_clear_all_textures_) {
            clear_all_gl = true;
            gl_clear_all_textures_ = false;
        }
        if (!pending_gl_deletes_.empty()) {
            deletes.swap(pending_gl_deletes_);
        }
    }
    if (clear_all_gl) {
        for (auto& kv : gl_textures_) {
            if (kv.second.id) glDeleteTextures(1, &kv.second.id);
        }
        gl_textures_.clear();
        has_last_vbo_ = false;
        last_uploaded_frame_id_ = 0;
    } else if (!deletes.empty()) {
        for (int bm : deletes) {
            auto git = gl_textures_.find(bm);
            if (git != gl_textures_.end()) {
                if (git->second.id) glDeleteTextures(1, &git->second.id);
                gl_textures_.erase(git);
            }
        }
    }

    GlesFrame frame;
    uint64_t fid = 0;
    bool need_redraw = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!has_frame_) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, surface_w, surface_h);
            glClearColor(0.16f, 0.05f, 0.03f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            return;
        }
        fid = present_frame_id_;
        if (fid != last_uploaded_frame_id_ || !has_last_vbo_) {
            frame = present_frame_;
            need_redraw = true;
        }
    }

    int rw = target_w_.load();
    int rh = target_h_.load();
    if (rw < 320 || rh < 240) {
        rw = (frame.screen_w > 0) ? frame.screen_w : 1280;
        rh = (frame.screen_h > 0) ? frame.screen_h : 800;
    }
    ensure_fbo(rw, rh);
    if (!has_last_vbo_) need_redraw = true;

    if (need_redraw) {
        if (frame.verts.empty() && frame.cmds.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            frame = present_frame_;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glViewport(0, 0, rw, rh);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LEQUAL);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        if (!frame.verts.empty() && prog_) {
            glUseProgram(prog_);
            glBindVertexArray(vao_);
            glBindBuffer(GL_ARRAY_BUFFER, vbo_);
            glBufferData(GL_ARRAY_BUFFER, frame.verts.size() * sizeof(GlesVertex), frame.verts.data(), GL_STREAM_DRAW);
            glUniform1i(u_tex_, 0);
            glUniform1i(u_tex2_, 1);

            float sx_scale = static_cast<float>(rw) / static_cast<float>(frame.screen_w > 0 ? frame.screen_w : rw);
            float sy_scale = static_cast<float>(rh) / static_cast<float>(frame.screen_h > 0 ? frame.screen_h : rh);

            for (const auto& cmd : frame.cmds) {
                if (cmd.type == GlesDrawCmd::kCopyBackbuffer) {
                    if (cmd.bm_handle < 0 || cmd.clip_w <= 0 || cmd.clip_h <= 0) continue;
                    int tex_w = std::max(cmd.rtt_tex_w, cmd.clip_w);
                    int tex_h = std::max(cmd.rtt_tex_h, cmd.clip_h);
                    auto& gt = gl_textures_[cmd.bm_handle];
                    bool newly_allocated = false;
                    if (!gt.id || gt.width != tex_w || gt.height != tex_h) {
                        if (!gt.id) glGenTextures(1, &gt.id);
                        glBindTexture(GL_TEXTURE_2D, gt.id);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex_w, tex_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                        gt.width = tex_w;
                        gt.height = tex_h;
                        gt.uploaded_rev = 1;
                        newly_allocated = true;
                    }
                    if (!rtt_fbo_) glGenFramebuffers(1, &rtt_fbo_);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rtt_fbo_);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gt.id, 0);
                    glDisable(GL_SCISSOR_TEST);
                    if (newly_allocated) {
                        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        glClear(GL_COLOR_BUFFER_BIT);
                    }
                    int sx = std::clamp(static_cast<int>(std::lround(cmd.clip_x * sx_scale)), 0, rw - 1);
                    int sw = std::clamp(static_cast<int>(std::lround(cmd.clip_w * sx_scale)), 1, rw - sx);
                    int sh = std::clamp(static_cast<int>(std::lround(cmd.clip_h * sy_scale)), 1, rh);
                    int sy = std::clamp(rh - static_cast<int>(std::lround((cmd.clip_y + cmd.clip_h) * sy_scale)), 0, rh - sh);
                    int dst_w = std::clamp(cmd.clip_w, 1, tex_w);
                    int dst_h = std::clamp(cmd.clip_h, 1, tex_h);
                    // Y-flip blit: GL top of fbo_ rect (sy + sh) maps to texture row 0 (v = 0)
                    glBlitFramebuffer(sx, sy + sh, sx + sw, sy, 0, 0, dst_w, dst_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                    // Force alpha channel = 1.0 (matches RF.exe 0x0050E57E)
                    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
                    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
                    continue;
                }
                if (cmd.type == GlesDrawCmd::kClear) {
                    if (cmd.use_clip) {
                        int sx = static_cast<int>(std::lround(cmd.clip_x * sx_scale));
                        int sw = std::max(1, static_cast<int>(std::lround(cmd.clip_w * sx_scale)));
                        int sh = std::max(1, static_cast<int>(std::lround(cmd.clip_h * sy_scale)));
                        int sy = rh - static_cast<int>(std::lround((cmd.clip_y + cmd.clip_h) * sy_scale));
                        glEnable(GL_SCISSOR_TEST);
                        glScissor(sx, sy, sw, sh);
                    } else {
                        glDisable(GL_SCISSOR_TEST);
                    }
                    glDepthMask(GL_TRUE);
                    glClearColor(cmd.clear_r, cmd.clear_g, cmd.clear_b, 1.0f);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    continue;
                }
                if (cmd.type == GlesDrawCmd::kClearZ) {
                    if (cmd.use_clip) {
                        int sx = static_cast<int>(std::lround(cmd.clip_x * sx_scale));
                        int sw = std::max(1, static_cast<int>(std::lround(cmd.clip_w * sx_scale)));
                        int sh = std::max(1, static_cast<int>(std::lround(cmd.clip_h * sy_scale)));
                        int sy = rh - static_cast<int>(std::lround((cmd.clip_y + cmd.clip_h) * sy_scale));
                        glEnable(GL_SCISSOR_TEST);
                        glScissor(sx, sy, sw, sh);
                    } else {
                        glDisable(GL_SCISSOR_TEST);
                    }
                    glDepthMask(GL_TRUE);
                    glClear(GL_DEPTH_BUFFER_BIT);
                    continue;
                }

                if (cmd.use_clip) {
                    int sx = static_cast<int>(std::lround(cmd.clip_x * sx_scale));
                    int sw = std::max(1, static_cast<int>(std::lround(cmd.clip_w * sx_scale)));
                    int sh = std::max(1, static_cast<int>(std::lround(cmd.clip_h * sy_scale)));
                    int sy = rh - static_cast<int>(std::lround((cmd.clip_y + cmd.clip_h) * sy_scale));
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(sx, sy, sw, sh);
                    if (cmd.use_clip_viewport) {
                        glViewport(sx, sy, sw, sh);
                    } else {
                        glViewport(0, 0, rw, rh);
                    }
                } else {
                    glDisable(GL_SCISSOR_TEST);
                    glViewport(0, 0, rw, rh);
                }

                uint32_t ts = (cmd.mode >> 0) & 0x1Fu;
                uint32_t cs = (cmd.mode >> 5) & 0x1Fu;
                uint32_t as = (cmd.mode >> 10) & 0x1Fu;
                uint32_t ab = (cmd.mode >> 15) & 0x1Fu;
                uint32_t zbt = (cmd.mode >> 20) & 0x1Fu;

                if (cmd.is_3d && zbt != 0) {
                    glEnable(GL_DEPTH_TEST);
                    glDepthMask((zbt == 3 || zbt == 4 || zbt == 5) ? GL_TRUE : GL_FALSE);
                } else {
                    glDisable(GL_DEPTH_TEST);
                    glDepthMask(GL_FALSE);
                }
                if (cmd.use_poly_offset) {
                    glEnable(GL_POLYGON_OFFSET_FILL);
                    glPolygonOffset(-2.0f, -4.0f);
                } else {
                    glDisable(GL_POLYGON_OFFSET_FILL);
                }

                bool wrap_s = (ts == 1 || ts == 4 || ts == 5 || ts == 8 || ts == 10);
                bool wrap_t = (ts == 1 || ts == 4 || ts == 5 || ts == 9 || ts == 10);
                bool use_tex = (cmd.bm_handle >= 0) && (ts != 0);
                glActiveTexture(GL_TEXTURE0);
                GLuint tid = use_tex ? get_or_upload_gl_tex(cmd.bm_handle, wrap_s, wrap_t, cmd.is_3d) : white_tex_;
                glBindTexture(GL_TEXTURE_2D, tid);

                bool use_tex2 = (cmd.bm_handle2 >= 0);
                glActiveTexture(GL_TEXTURE1);
                GLuint tid2 = use_tex2 ? get_or_upload_gl_tex(cmd.bm_handle2, false, false, false) : white_tex_;
                glBindTexture(GL_TEXTURE_2D, tid2);

                glUniform1i(u_use_tex_, use_tex ? 1 : 0);
                glUniform1i(u_use_tex2_, use_tex2 ? 1 : 0);
                glUniform1i(u_color_src_, static_cast<int>(cs));
                glUniform1i(u_alpha_src_, static_cast<int>(as));
                glUniform1i(u_alpha_test_, (zbt == 5) ? 1 : 0);
                uint32_t ft = (cmd.mode >> 25) & 0x1Fu;
                bool apply_fog = cmd.is_3d && cmd.use_fog && (ft != 3u);
                glUniform1i(u_fog_enable_, apply_fog ? 1 : 0);
                if (apply_fog) {
                    glUniform3f(u_fog_color_, cmd.fog_r, cmd.fog_g, cmd.fog_b);
                    glUniform2f(u_fog_range_, cmd.fog_near, cmd.fog_far);
                }

                switch (ab) {
                    case 0: // NONE
                        glDisable(GL_BLEND);
                        break;
                    case 1: // ADDITIVE
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_ONE, GL_ONE);
                        break;
                    case 2: // ALPHA_ADDITIVE
                    case 4: // SRC_COLOR
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
                        break;
                    case 5: // LIGHTMAP
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_DST_COLOR, GL_ZERO);
                        break;
                    case 6: // SUBTRACTIVE (white corners transparent, dark smoke darkens)
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_ONE_MINUS_DST_COLOR, GL_ZERO);
                        break;
                    case 7: // SWAPPED_SRC_DEST_COLOR
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
                        break;
                    default: // ALPHA (3)
                        glEnable(GL_BLEND);
                        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                        break;
                }

                GLenum prim = (cmd.type == GlesDrawCmd::kLines) ? GL_LINES : GL_TRIANGLES;
                glDrawArrays(prim, static_cast<GLint>(cmd.vert_offset), static_cast<GLsizei>(cmd.vert_count));
            }

            glDisable(GL_POLYGON_OFFSET_FILL);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
            glBindVertexArray(0);
        }

        last_uploaded_frame_id_ = fid;
        has_last_vbo_ = true;
    }

    // Blit target-resolution FBO to the native XComponent surface
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, rw, rh, 0, 0, surface_w, surface_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

} // namespace rf::shims
