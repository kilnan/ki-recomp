// Real-time 3D fighters: a skinned, textured model drawn in place of a
// character's sprites (ki_play --model3d FILE.k3d, with --hd-pack).
// The file holds the mesh, its textures and one pose per sprite shape. The
// pose shown moves towards the pose of the sprite expected next, so the model
// animates at the display rate while the game still steps sprite by sprite.
// Drawn on the GPU where available (macOS), otherwise by a software rasteriser.
// Models are derived from the game: local only.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace ki {

struct Model3dGpu;  // ki_model3d_gl.cpp

// How the 3D fighters are lit, shared by all models (ki_hd.cpp fills it each
// frame). "classic": the fixed studio lights of before. "dynamic": the lights
// are taken from the stage picture on screen (ambient as L1 spherical
// harmonics, a small picture of it for reflections, key / fill / rim colours
// and the key's side), and short-lived point lights come from the game's
// effects (sparks, projectiles, blasts) and the stage's fire.
struct SceneLight {
    bool dynamic = true;  // KI_LIGHT=classic|dynamic, console `light`
    bool fx = true;       // effect lights (KI_LIGHT_FX=0, console `light fx off`)
    bool valid = false;   // filled from a picture at least once
    float sh[4][3] = {};  // irradiance / pi = sh[0] + n.x sh[1] + n.y sh[2] + n.z sh[3] (linear RGB; x right, y into the screen, z up)
    float dir[4][3] = {}, col[4][3] = {};  // key, fill, rim left, rim right: direction towards the light, colour (linear)
    static constexpr int kEnvW = 64, kEnvH = 32;
    std::vector<uint8_t> env;  // kEnvW x kEnvH RGBA: the picture behind the fighters (sRGB), for reflections
    uint64_t env_version = 0;
    // Point lights in game pixels: screen x, row, depth into the screen; reach; linear colour * strength.
    struct Point { float x, y, z, reach, r, g, b; };
    static constexpr int kPoints = 8;
    Point point[kPoints] = {};
    int points = 0;
    // KI_LIGHT_TUNE=take,ambient,key,fx, reflection strength,saturation,boxes,front: for trying looks out
    float tune[8] = {0.4f, 1.0f, 1.5f, 4.0f, 1.1f, 0.6f, 1.6f, 0.9f};
};
SceneLight& scene_light();

class Model3d {
public:
    struct Vertex { float pos[3], nrm[3], uv[2]; uint8_t bone[4], weight[4]; };
    struct Texture { int w = 0, h = 0; std::vector<uint8_t> rgba; };
    struct Pose {
        int ox = 0, oy = 0, w = 0, h = 0;  // the sprite's placement, as in the HD pack
        float mu[4], mv[4], md[4];         // world -> game pixels from the sprite's anchor, and depth
        int next = -1;                     // the pose that follows it in its animation
        std::vector<float> q, t;           // per bone: rotation (x, y, z, w) and translation, relative to the parent
    };
    struct Rect { int x0, y0, x1, y1; };
    // The floor under a fighter, for the model's shadow and reflection (GPU only).
    struct Floor {
        double ground_y = 0;            // the blitter's Y of the fighter standing on it
        float reflect = 0, shadow = 0;  // 0: none
        const uint8_t* mask = nullptr;  // optional, mask_w x mask_h, 255 where the floor shows
        int mask_w = 0, mask_h = 0;
    };
    // The game's view of a tiled floor plane, in game pixels: tiles are
    // `s * (y - yh)` wide on row y, their sides meet at (xv, yh); `phase`
    // places them across, and 1 / width = alpha + beta * (tiles from the first row).
    // row: where the game put the tiles' corners (y, tile width, phase across), far to near.
    // yh_lin: the row where the tile width reaches 0; across: how far the view has moved across, in tiles (continuous).
    struct FloorView { float xv = 0, yh = 0, s = 0, phase = 0, alpha = 0, beta = 0, yh_lin = 0, across = 0; int rows = 0; float row[8][3] = {}; };
    // Draws that floor where `mask` (mask_w x mask_h, per game pixel) says it shows; ramp: 16 RGB colours. GPU only.
    bool draw_floor(uint32_t* dst, int w, int h, int scale, const FloorView& v, const float* ramp, const uint8_t* mask, int mask_w, int mask_h, const Rect& area);
    bool floor3d = true;  // ki_play: key 8
    // A static set (.k3s) standing on that floor, behind the fighters. GPU only.
    bool load_scenery(const std::string& file);
    bool has_scenery() const { return !scenery_tris_.empty(); }
    Rect draw_scenery(uint32_t* dst, int w, int h, int scale, const FloorView& v);
    bool scenery = true;  // ki_play: key 9
    // The set as a whole stage, in place of a pre-rendered one (FILE.k3s.txt says
    // which and how: see load_scenery). `at`: where the game's camera is along
    // the stage's video, in frames of it; `down`: rows the picture is moved by.
    // Fills dst. floor_y: the first game row of the floor.
    uint64_t stage_key() const { return stage_.key; }
    // More sets, each for the stage its FILE.txt names: loaded when that stage comes up.
    void add_stage_file(const std::string& file);
    bool want_stage(uint64_t key);
    bool draw_stage(uint32_t* dst, int w, int h, int scale, double at, int down, int* floor_y);
    // After draw_stage: where the stage's fire is on screen (x, row, depth behind
    // the fighters, all in game pixels; reach) and its colour * strength. False without a fire line.
    bool stage_fire(float* pos, float* colour) const;
    const float* light_mix() const { return stage_.light_mix; }
    struct Ground {  // the same in model space, for the renderer
        float z = 0, shadow_dir[2] = {0, 0}, reflect = 0, shadow = 0;
        const uint8_t* mask = nullptr;
        int mask_w = 0, mask_h = 0;
    };

    Model3d();
    ~Model3d();
    bool load(const std::string& file);
    int find(uint64_t shape) const;  // pose index, -1 if none
    const Pose& pose(int i) const { return poses_[i]; }
    size_t pose_count() const { return poses_.size(); }
    bool same_character(const Model3d& o) const {  // some sprite shape has a pose in both
        for (const auto& kv : by_shape_) if (o.by_shape_.count(kv.first)) return true;
        return false;
    }
    bool on_gpu() const { return gpu_ != nullptr; }
    // Draws fighter `slot` (0, 1), whose sprite at displayed frame `frame` has
    // pose `pose`, into an ARGB picture of w x h pixels, `scale` per game
    // pixel. X, Y, sx, sy and mirror are the sprite blitter's anchor, scale and
    // direction. Returns the rectangle touched (empty: x1 < x0).
    Rect draw(uint32_t* dst, int w, int h, int scale, int pose, int slot, uint64_t frame, double X, double Y, double sx, double sy, bool mirror,
              const Floor* floor = nullptr);
    // Whether fighter `slot` was drawn as a model on the GPU in the last frames.
    uint64_t last_drawn(int slot) const { return slots_[slot & 1].valid ? slots_[slot & 1].last : ~0ull; }
    bool recent(int slot, uint64_t frame) const { return gpu_ && slots_[slot & 1].valid && frame - slots_[slot & 1].last <= 2; }

    bool on = true;           // ki_play: key 3
    bool interpolate = true;  // ki_play: key 4
    static constexpr int kLooks = 2;
    int own_look = -1;        // FILE.k3d.txt, "look N": this model's look whatever the key says (2: the textures as they are)
    int look = 0;             // ki_play: key 7, --model3d-look. 0: arcade (grey plates, black joints), 1: dark polished steel

private:
    struct Shown {  // a pose being displayed: blended bones and projection
        std::vector<float> q, t;
        float mu[4], mv[4];
    };
    struct Slot {
        int cur = -1, hold = 4;
        uint64_t start = 0, last = 0;
        bool mirror = false, valid = false, expected = false;
        Shown from, shown;
    };
    void blend(const Shown& a, const Shown& b, float k, Shown& out) const;
    bool near(const Pose& a, const Pose& b) const;
    void skin_matrices(const Shown& s, std::vector<float>& out) const;
    Rect bounds(const std::vector<float>& sm, const Shown& s, int w, int h, int scale, double X, double Y, double sx, double sy, bool mirror, const Ground* g) const;
    float floor_z_ = 0;  // the soles at rest
    void raster(const std::vector<float>& sm, const Shown& s, const Rect& r, int scale, double X, double Y, double sx, double sy, bool mirror);

    std::vector<float> scenery_verts_;  // pos, normal, uv
    std::vector<uint32_t> scenery_tris_;
    Texture scenery_tex_;
    float scenery_box_[6] = {};
    struct Stage {
        uint64_t key = 0;                                        // the pre-rendered stage it stands for
        float focal = 300, horizon = 115, height = 1.76f;        // the camera: game pixels, row, metres above the floor
        float x0 = 0, y0 = 0, turn0 = 0, step = 0.0524f, turn = 0.0142f;  // where it is at 0, and per frame of the stage's video (metres, radians)
        float place[6] = {0, 12.6f, 14, 0.016f, 0.4f, 1};        // the set: x, y, size, height cut off its base, turn, depth scaled by
        float fire[4] = {-4, 9, 1.5f, 5};                        // the light of the fire: x, y, z, reach
        bool fire_set = false;                                   // a fire line was given: it lights the fighters too (dynamic light)
        float fire_colour[4] = {1.0f, 0.62f, 0.26f, 1.0f};       // fire_colour R G B STRENGTH (for the fighters)
        float light_mix[2] = {1, 1};                             // light_mix SCENE AMBIENT: how much of the picture's colour the fighters take, ambient strength
        float tone[4] = {1, 1, 1.2f, 0.5f};                      // light (0: the texture is already lit), ambient, saturation, mirror strength
        std::vector<float> poses;                                // optional, per frame of the stage's video: index, x, y, turn, height, horizon, focal (instead of the arc)
    } stage_;
    struct Part { uint32_t first, count; float box[6]; };  // triangles of the set that stand together, and the box around them
    std::vector<Part> stage_parts_;
    std::unordered_map<uint64_t, std::string> stage_files_;
    std::string scenery_file_;
    std::vector<uint32_t> stage_ranges_;
    std::vector<uint32_t> stage_picture_;  // the stage as last drawn, and the view it was drawn from
    float stage_state_[6] = {};
    float fire_screen_[4] = {};  // stage_fire()
    bool fire_screen_ok_ = false;
    std::vector<Vertex> verts_;
    std::vector<uint32_t> tris_;
    Texture tex_[3];  // colour, ORM, normals
    int bones_ = 0;
    std::vector<int> parent_;
    std::vector<float> rest_inv_;  // per bone, 3x4
    std::vector<float> glow_;      // per bone: 1 if its bright parts give off light (blades)
    std::vector<float> box_;       // per bone: min and max of the rest positions it moves
    std::vector<Pose> poses_;
    std::unordered_map<uint64_t, int> by_shape_;
    // Per pose, learnt while playing and kept in FILE.timing: the pose that
    // followed it and for how many displayed frames it stayed (0: not seen yet).
    std::vector<int> next_, hold_;
    std::string timing_file_;
    bool timing_changed_ = false;
    void save_timing() const;
    Slot slots_[2];
    std::unique_ptr<Model3dGpu, void (*)(Model3dGpu*)> gpu_;
    // Work buffers, kept between calls.
    struct Skinned { float x, y, z, u, v, light, spec; };
    std::vector<Skinned> sk_;
    std::vector<float> depth_, sm_;
    std::vector<uint32_t> colour_;  // premultiplied ARGB of the rectangle drawn
};

// GPU renderer (ki_model3d_gl.cpp). create returns null where there is none.
Model3dGpu* model3d_gpu_create(const std::vector<Model3d::Vertex>& verts, const std::vector<uint32_t>& tris, const Model3d::Texture* textures, int bones, const float* glow);
void model3d_gpu_destroy(Model3dGpu* g);
// Renders into `out` (premultiplied ARGB, rect rows top to bottom). xform:
// {X, Y, sx, sy}; target: w x h pixels, `scale` per game pixel.
bool model3d_gpu_scenery(Model3dGpu* g, const float* verts, size_t nv, const uint32_t* tris, size_t nt, const Model3d::Texture* tex, const Model3d::FloorView& v,
                         const float* place, const float* haze, int w, int h, int scale, const Model3d::Rect& r, std::vector<uint32_t>& out);
void model3d_gpu_scenery_reset(Model3dGpu* g);  // the set has changed: send it again
bool model3d_gpu_stage(Model3dGpu* g, const float* verts, size_t nv, const uint32_t* tris, size_t nt, const Model3d::Texture* tex, const float* cam, const float* view,
                       const float* place, const float* fire, const float* tone, const uint32_t* ranges, size_t nranges, int w, int h, int scale, std::vector<uint32_t>& out);
bool model3d_gpu_floor(Model3dGpu* g, const Model3d::FloorView& v, const float* ramp, const uint8_t* mask, int mask_w, int mask_h, int w, int h, int scale,
                       const Model3d::Rect& r, std::vector<uint32_t>& out);
bool model3d_gpu_render(Model3dGpu* g, const float* skin, const float* mu, const float* mv, const double* xform, bool mirror, int look, const Model3d::Ground& ground, int w, int h, int scale,
                        const Model3d::Rect& r, std::vector<uint32_t>& out);

}  // namespace ki
