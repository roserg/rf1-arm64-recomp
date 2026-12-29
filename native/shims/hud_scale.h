#pragma once

namespace rf::shims {

struct Hud2DTransform {
    bool active = false;
    float ox = 0.0f;
    float oy = 0.0f;
    float sx = 1.0f;
    float sy = 1.0f;
    float dx = 0.0f;
    float dy = 0.0f;
    bool transform_clip = true;
};

// Thread-local scoped 2D HUD transform applied inside GrGles3Renderer
// (emit_bitmap, 2D emit_poly, emit_line_2d). Safe to nest and pause.
class ScopedHud2DTransform {
public:
    ScopedHud2DTransform(bool active, float ox, float oy, float sx, float sy,
                         float dx = 0.0f, float dy = 0.0f, bool transform_clip = true);
    ~ScopedHud2DTransform();
    ScopedHud2DTransform(const ScopedHud2DTransform&) = delete;
    ScopedHud2DTransform& operator=(const ScopedHud2DTransform&) = delete;

private:
    Hud2DTransform prev_;
};

} // namespace rf::shims
