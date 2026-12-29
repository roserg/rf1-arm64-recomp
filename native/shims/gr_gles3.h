#pragma once

#include <GLES3/gl3.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "shims/vpp_assets.h"
#include "vm/rf_vm.h"

namespace rf::shims {

struct GlesVertex {
    float x, y, z, w;
    float u, v;
    float u2, v2;
    uint8_t r, g, b, a;
};

struct GlesDrawCmd {
    enum Type { kClear, kClearZ, kTriangles, kLines, kCopyBackbuffer } type = kTriangles;
    int bm_handle = -1;
    int bm_handle2 = -1;
    uint32_t mode = 0;
    uint32_t vert_offset = 0;
    uint32_t vert_count = 0;
    float clear_r = 0, clear_g = 0, clear_b = 0, clear_a = 1;
    bool use_clip = false;
    bool use_clip_viewport = false;
    bool is_3d = false;
    bool use_poly_offset = false;
    bool use_fog = false;
    float fog_r = 0, fog_g = 0, fog_b = 0, fog_near = 10.0f, fog_far = 100.0f;
    int clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;
    int rtt_tex_w = 0, rtt_tex_h = 0;
};

struct GlesFrame {
    int screen_w = 1280;
    int screen_h = 800;
    std::vector<GlesVertex> verts;
    std::vector<GlesDrawCmd> cmds;
};

class GrGles3Renderer {
public:
    GrGles3Renderer();
    ~GrGles3Renderer();

    void init_assets(const std::string& game_dir, const std::string& mod_name = "");
    void reset_state();
    void install_hooks(rf::vm::RfVm& vm);

    // Called on the EGL/GLES3 render thread once per vsync
    void gl_init();
    void gl_shutdown();
    void gl_render_latest_frame(int surface_w, int surface_h);

    uint64_t flip_count() const { return flip_count_; }
    uint64_t bitmap_count() const { return bitmap_count_; }
    uint64_t solid_draws() const { return solid_draws_; }
    uint64_t mesh_draws() const { return mesh_draws_; }
    float game_fps() const { return game_fps_.load(); }

    void set_target_resolution(int w, int h) {
        target_w_.store(w);
        target_h_.store(h);
    }
    int target_width() const { return target_w_.load(); }
    int target_height() const { return target_h_.load(); }

private:
    struct CpuTexture {
        int width = 0;
        int height = 0;
        uint32_t guest_lock_buf = 0; // guest heap pointer for gr_d3d_lock
        int lock_fmt = 7;
        bool is_lightmap = false;
        bool lm_dirty = true;
        bool is_anim = false;
        bool is_rtt = false;
        std::vector<uint8_t> rgba;
        uint64_t revision = 0;
    };

    struct GlTexture {
        GLuint id = 0;
        int width = 0;
        int height = 0;
        uint64_t uploaded_rev = 0;
        bool has_mipmaps = false;
    };

    struct Cam3D {
        float ex, ey, ez;
        float rx, ry, rz;
        float ux, uy, uz;
        float fx, fy, fz;
        float sx, sy;
        float zn, zf;
    };

    // VM-thread side helpers
    Cam3D read_camera(rf::vm::RfVm& vm) const;
    void project_world_to_clip(const Cam3D& cam, float wx, float wy, float wz,
                               float& cx, float& cy, float& cz, float& cw) const;
    int ensure_texture_loaded(rf::vm::RfVm& vm, int bm_handle, int& out_w, int& out_h);
    bool ensure_lightmap_loaded(rf::vm::RfVm& vm, uint32_t lm_va, int lm_bm);
    void emit_bitmap(rf::vm::RfVm& vm, int bm_handle, float x, float y, float w, float h,
                     float sx, float sy, float sw, float sh, bool flip_x, bool flip_y, uint32_t mode);
    void emit_poly(rf::vm::RfVm& vm, int nv, uint32_t verts_pp, int attr, uint32_t mode, bool is_3d,
                   bool constant_sw = false, float sw_val = 0.0f);
    void emit_line_2d(rf::vm::RfVm& vm, float x1, float y1, float x2, float y2, uint32_t mode);
    void emit_clear(rf::vm::RfVm& vm);
    void emit_zclear(rf::vm::RfVm& vm);
    void emit_copy_backbuffer(rf::vm::RfVm& vm, int x, int y, int w, int h, int dst_bm);
    void emit_face_decals(rf::vm::RfVm& vm, const Cam3D& cam, const uint8_t* fp, int lm_bm,
                          const float (*face_pos)[3], const float (*face_lm_uv)[2], int face_nv,
                          uint8_t shade, bool use_clip, int off_x, int off_y, int clip_w, int clip_h,
                          bool fog_on, float fog_r, float fog_g, float fog_b, float fog_near, float fog_far);
    void emit_face_list(rf::vm::RfVm& vm, const Cam3D& cam, uint32_t solid_va, uint32_t first_face_va,
                        int next_list_idx, bool has_model, const float* model_pos, const float* model_mat,
                        bool alpha_only, bool is_sky);
    void emit_face_ptr_array(rf::vm::RfVm& vm, uint32_t solid_va, int num_faces, uint32_t face_ptrs_va,
                             bool is_liquid, bool use_alpha, bool colored);
    void emit_static_solid(rf::vm::RfVm& vm, uint32_t solid_va, uint32_t rooms_pp, int num_rooms);
    void emit_movable_solid(rf::vm::RfVm& vm, uint32_t solid_va, uint32_t pos_va, uint32_t orient_va);
    void emit_sky_room(rf::vm::RfVm& vm, uint32_t room_va);
    void emit_alpha_detail_room(rf::vm::RfVm& vm, uint32_t room_va, uint32_t solid_va);
    void emit_vif_mesh(rf::vm::RfVm& vm, uint32_t lod_mesh_va, uint32_t explicit_mesh_va, int lod_index,
                       uint32_t pos_va, uint32_t orient_va, uint32_t ci_va, uint32_t params_va);
    void handle_project_vertex(rf::vm::RfVm& vm, uint32_t vert_va);
    bool handle_lock(rf::vm::RfVm& vm, int bm_handle, int section, uint32_t lock_info_va);
    void handle_unlock(rf::vm::RfVm& vm, uint32_t lock_info_va);
    void handle_flip(rf::vm::RfVm& vm);

    // GL-thread helpers
    GLuint get_or_upload_gl_tex(int bm_handle, bool wrap_s, bool wrap_t, bool want_mipmaps = false);

    VppAssetStore assets_;

    // VM-thread staging frame
    GlesFrame build_frame_;

    // Shared between VM thread and GL thread
    std::mutex mu_;
    GlesFrame present_frame_;
    bool has_frame_ = false;
    std::unordered_map<int, CpuTexture> cpu_textures_;
    uint64_t next_tex_rev_ = 1;
    bool gl_clear_all_textures_ = false;
    std::vector<int> pending_gl_deletes_;

    // GL-thread owned
    GLuint prog_ = 0;
    GLuint vao_ = 0;
    GLuint vbo_ = 0;
    GLuint white_tex_ = 0;
    GLint u_tex_ = -1;
    GLint u_tex2_ = -1;
    GLint u_use_tex_ = -1;
    GLint u_use_tex2_ = -1;
    GLint u_color_src_ = -1;
    GLint u_alpha_src_ = -1;
    GLint u_alpha_test_ = -1;
    GLint u_fog_enable_ = -1;
    GLint u_fog_color_ = -1;
    GLint u_fog_range_ = -1;
    std::unordered_map<int, GlTexture> gl_textures_;
    float max_aniso_ = 0.0f;

    uint64_t flip_count_ = 0;
    uint64_t bitmap_count_ = 0;
    uint64_t solid_draws_ = 0;
    uint64_t mesh_draws_ = 0;
    std::atomic<float> game_fps_{0.0f};
    double fps_window_start_ = 0.0;
    uint64_t fps_window_flips_ = 0;
    std::atomic<int> target_w_{1280};
    std::atomic<int> target_h_{800};

    // GL-thread offscreen render target at target resolution (e.g. 1280x800)
    GLuint fbo_ = 0;
    GLuint fbo_color_ = 0;
    GLuint fbo_depth_ = 0;
    GLuint rtt_fbo_ = 0;
    int fbo_w_ = 0;
    int fbo_h_ = 0;
    uint64_t last_uploaded_frame_id_ = 0;
    uint64_t next_frame_id_ = 1;
    uint64_t present_frame_id_ = 0;
    bool has_last_vbo_ = false;
    void ensure_fbo(int w, int h);
};

} // namespace rf::shims
