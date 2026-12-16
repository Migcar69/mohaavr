// Backend "preview": niente visore. Testa finta da pcvr.ini ([vr] preview_*), occhi alla distanza IPD.
// Serve a provare tutta la catena stereo senza visore: le immagini degli occhi si salvano con
// stereo::request_dump (tasto di cattura, CAPTURE dello script, screenshot periodici).
#include "backend.h"
#include "config.h"
#include "log.h"
#include <cmath>

namespace pcvr::vr {

namespace {

class Preview : public Backend {
    void haptic(int hand, float amplitude, float seconds) override {   // senza visore: solo nel log (prove)
        logf("vr: vibrazione mano %s %.2f per %.2f s", hand ? "destra" : "sinistra", amplitude, seconds);
    }
public:
    const char* name() const override { return "preview (senza visore)"; }
    bool needs_shared_textures() const override { return false; }
    bool recenter_at_start() const override { return false; }
    void eye_size(int& w, int& h) override { w = cfg().preview_eye_w; h = cfg().preview_eye_h; }
    bool begin_frame(EyeView out[2]) override {
        const Config& c = cfg();
        const float d2r = 3.14159265f / 180;
        // imbardata (positiva = guardo a destra), beccheggio (positivo = guardo in alto)
        vm::Quat q = vm::qmul(vm::quat_axis(0, 1, 0, c.preview_yaw * d2r), vm::quat_axis(1, 0, 0, -c.preview_pitch * d2r));
        vm::Vec3 right = vm::qrot(q, {1, 0, 0});
        float th = tanf(c.preview_fov * d2r / 2);
        for (int e = 0; e < 2; e++) {
            float s = (e == 0 ? -0.5f : 0.5f) * c.preview_ipd;
            out[e].q = q;
            out[e].p = {c.preview_x + right.x * s, c.preview_y + right.y * s, c.preview_z + right.z * s};
            out[e].tl = -th; out[e].tr = th; out[e].td = -th; out[e].tu = th;
        }
        return true;
    }
    void end_frame(const FrameSubmit&) override {}
};

} // namespace

Backend* create_preview() {
    logf("vr: preview: occhi %dx%d, FOV %.0f gradi, IPD %.3f m, testa yaw %.0f pitch %.0f pos %.2f %.2f %.2f",
         cfg().preview_eye_w, cfg().preview_eye_h, cfg().preview_fov, cfg().preview_ipd, cfg().preview_yaw,
         cfg().preview_pitch, cfg().preview_x, cfg().preview_y, cfg().preview_z);
    return new Preview();
}

} // namespace pcvr::vr
