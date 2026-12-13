#include "ki_model3d.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ki {

namespace {
constexpr int kSS = 2;  // software rasteriser: supersampling per axis
constexpr int kMove = 4;  // displayed frames a move from one sprite's pose to the next takes, at most

template <typename T> bool rd(FILE* f, T* p, size_t n = 1) { return std::fread(p, sizeof(T), n, f) == n; }

// 3x4 matrices, row major.
void mul34(const float* a, const float* b, float* o) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c];
        o[r * 4 + 3] += a[r * 4 + 3];
    }
}
void inv_rigid(const float* m, float* o) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) o[r * 4 + c] = m[c * 4 + r];
        o[r * 4 + 3] = -(m[r] * m[3] + m[4 + r] * m[7] + m[8 + r] * m[11]);
    }
}
void to_quat(const float* m, float* q) {
    float tr = m[0] + m[5] + m[10];
    if (tr > 0) {
        float s = std::sqrt(tr + 1) * 2;
        q[3] = s / 4, q[0] = (m[9] - m[6]) / s, q[1] = (m[2] - m[8]) / s, q[2] = (m[4] - m[1]) / s;
    } else if (m[0] > m[5] && m[0] > m[10]) {
        float s = std::sqrt(1 + m[0] - m[5] - m[10]) * 2;
        q[3] = (m[9] - m[6]) / s, q[0] = s / 4, q[1] = (m[1] + m[4]) / s, q[2] = (m[2] + m[8]) / s;
    } else if (m[5] > m[10]) {
        float s = std::sqrt(1 + m[5] - m[0] - m[10]) * 2;
        q[3] = (m[2] - m[8]) / s, q[0] = (m[1] + m[4]) / s, q[1] = s / 4, q[2] = (m[6] + m[9]) / s;
    } else {
        float s = std::sqrt(1 + m[10] - m[0] - m[5]) * 2;
        q[3] = (m[4] - m[1]) / s, q[0] = (m[2] + m[8]) / s, q[1] = (m[6] + m[9]) / s, q[2] = s / 4;
    }
}
void from_quat(const float* q, const float* t, float* m) {
    float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - z * w), m[2] = 2 * (x * z + y * w), m[3] = t[0];
    m[4] = 2 * (x * y + z * w), m[5] = 1 - 2 * (x * x + z * z), m[6] = 2 * (y * z - x * w), m[7] = t[1];
    m[8] = 2 * (x * z - y * w), m[9] = 2 * (y * z + x * w), m[10] = 1 - 2 * (x * x + y * y), m[11] = t[2];
}
}  // namespace

SceneLight& scene_light() {
    static SceneLight* s = [] {
        auto* l = new SceneLight;
        if (const char* e = std::getenv("KI_LIGHT")) l->dynamic = std::strcmp(e, "classic") != 0;
        if (const char* e = std::getenv("KI_LIGHT_FX")) l->fx = std::atoi(e) != 0;
        if (const char* e = std::getenv("KI_LIGHT_TUNE"))
            std::sscanf(e, "%f,%f,%f,%f,%f,%f,%f,%f", &l->tune[0], &l->tune[1], &l->tune[2], &l->tune[3], &l->tune[4], &l->tune[5], &l->tune[6], &l->tune[7]);
        return l;
    }();
    return *s;
}

Model3d::Model3d() : gpu_(nullptr, model3d_gpu_destroy) {}
namespace {
// KI_MODEL3D_STATS: per model, how often a drawn pose was an in-between one.
struct BlendStats { long draws = 0, between = 0, no_next = 0, far = 0; };
std::unordered_map<const Model3d*, BlendStats>& blend_stats() { static auto* m = new std::unordered_map<const Model3d*, BlendStats>; return *m; }  // never destroyed: read by the models' destructors
}  // namespace

Model3d::~Model3d() {
    save_timing();
    if (auto it = blend_stats().find(this); it != blend_stats().end())
        std::fprintf(stderr, "3D model %s: %ld draws, %ld in-between poses, %ld without a known next pose, %ld next pose too far\n", timing_file_.c_str(), it->second.draws,
                     it->second.between, it->second.no_next, it->second.far);
}

void Model3d::save_timing() const {
    if (!timing_changed_ || timing_file_.empty()) return;
    if (FILE* f = std::fopen(timing_file_.c_str(), "wb")) {
        uint32_t n = static_cast<uint32_t>(next_.size());
        std::fwrite("K3DT", 1, 4, f), std::fwrite(&n, 4, 1, f);
        std::fwrite(next_.data(), sizeof(int), n, f), std::fwrite(hold_.data(), sizeof(int), n, f);
        std::fclose(f);
    }
}

bool Model3d::load(const std::string& file) {
    FILE* f = std::fopen(file.c_str(), "rb");
    if (!f) return false;
    if (FILE* t = std::fopen((file + ".txt").c_str(), "r")) {
        char line[128];
        while (std::fgets(line, sizeof line, t)) std::sscanf(line, "look %d", &own_look);
        std::fclose(t);
    }
    char magic[4];
    uint32_t h[10];
    bool ok = rd(f, magic, 4) && !std::memcmp(magic, "K3D2", 4) && rd(f, h, 10) && h[2] > 0 && h[2] <= 64;
    if (ok) {
        verts_.resize(h[0]);
        tris_.resize(static_cast<size_t>(h[1]) * 3);
        bones_ = static_cast<int>(h[2]);
        parent_.resize(bones_);
        rest_inv_.resize(static_cast<size_t>(bones_) * 12);
        glow_.resize(bones_);
        ok = rd(f, verts_.data(), verts_.size()) && rd(f, tris_.data(), tris_.size());
        for (int b = 0; ok && b < bones_; ++b) {
            int32_t p;
            ok = rd(f, &p) && p < b && rd(f, &rest_inv_[static_cast<size_t>(b) * 12], 12) && rd(f, &glow_[b]);
            parent_[b] = p;
        }
        for (int k = 0; ok && k < 3; ++k) {
            tex_[k].w = static_cast<int>(h[4 + 2 * k]), tex_[k].h = static_cast<int>(h[5 + 2 * k]);
            tex_[k].rgba.resize(static_cast<size_t>(tex_[k].w) * tex_[k].h * 4);
            ok = rd(f, tex_[k].rgba.data(), tex_[k].rgba.size());
        }
        std::vector<float> world(static_cast<size_t>(bones_) * 12);
        for (uint32_t i = 0; ok && i < h[3]; ++i) {
            uint32_t n;
            ok = rd(f, &n) && n < 4096;
            if (!ok) break;
            std::vector<uint64_t> shapes(n);
            Pose p;
            int32_t place[4], next;
            ok = rd(f, shapes.data(), n) && rd(f, place, 4) && rd(f, p.mu, 4) && rd(f, p.mv, 4) && rd(f, p.md, 4) && rd(f, &next) && rd(f, world.data(), world.size());
            if (!ok) break;
            p.ox = place[0], p.oy = place[1], p.w = place[2], p.h = place[3];
            p.next = next >= 0 && next < static_cast<int>(h[3]) ? next : -1;
            p.q.resize(static_cast<size_t>(bones_) * 4), p.t.resize(static_cast<size_t>(bones_) * 3);
            for (int b = 0; b < bones_; ++b) {  // relative to the parent
                float local[12];
                if (parent_[b] < 0) {
                    std::memcpy(local, &world[static_cast<size_t>(b) * 12], sizeof local);
                } else {
                    float inv[12];
                    inv_rigid(&world[static_cast<size_t>(parent_[b]) * 12], inv);
                    mul34(inv, &world[static_cast<size_t>(b) * 12], local);
                }
                to_quat(local, &p.q[static_cast<size_t>(b) * 4]);
                p.t[b * 3] = local[3], p.t[b * 3 + 1] = local[7], p.t[b * 3 + 2] = local[11];
            }
            for (uint64_t s : shapes) by_shape_.emplace(s, static_cast<int>(poses_.size()));
            poses_.push_back(std::move(p));
        }
    }
    std::fclose(f);
    for (uint32_t t : tris_) ok = ok && t < verts_.size();
    for (const Vertex& v : verts_)
        for (int k = 0; k < 4; ++k) ok = ok && v.bone[k] < bones_;
    if (!ok || poses_.empty()) {
        poses_.clear(), by_shape_.clear();
        return false;
    }
    next_.clear();
    for (const Pose& p : poses_) next_.push_back(p.next);
    hold_.assign(poses_.size(), 0);
    timing_file_ = file + ".timing";
    if (FILE* t = std::fopen(timing_file_.c_str(), "rb")) {
        char m[4];
        uint32_t n = 0;
        std::vector<int> nx(poses_.size()), hd(poses_.size());
        if (rd(t, m, 4) && !std::memcmp(m, "K3DT", 4) && rd(t, &n) && n == poses_.size() && rd(t, nx.data(), n) && rd(t, hd.data(), n)) {
            for (size_t i = 0; i < n; ++i)
                if (nx[i] >= -1 && nx[i] < static_cast<int>(n) && hd[i] >= 0 && hd[i] <= 30) next_[i] = nx[i], hold_[i] = hd[i];
        }
        std::fclose(t);
    }
    // What each bone moves, at rest: gives the rectangle a pose covers.
    box_.assign(static_cast<size_t>(bones_) * 6, 0);
    for (int b = 0; b < bones_; ++b)
        for (int k = 0; k < 3; ++k) box_[b * 6 + k] = 1e9f, box_[b * 6 + 3 + k] = -1e9f;
    for (const Vertex& v : verts_)
        for (int k = 0; k < 4 && v.weight[k]; ++k)
            for (int a = 0; a < 3; ++a) {
                float* bx = &box_[static_cast<size_t>(v.bone[k]) * 6];
                bx[a] = std::min(bx[a], v.pos[a]), bx[3 + a] = std::max(bx[3 + a], v.pos[a]);
            }
    floor_z_ = 1e9f;
    for (const Vertex& v : verts_) floor_z_ = std::min(floor_z_, v.pos[2]);
    if (!std::getenv("KI_MODEL3D_CPU")) gpu_.reset(model3d_gpu_create(verts_, tris_, tex_, bones_, glow_.data()));
    return true;
}

int Model3d::find(uint64_t shape) const {
    auto it = by_shape_.find(shape);
    return it == by_shape_.end() ? -1 : it->second;
}

void Model3d::blend(const Shown& a, const Shown& b, float k, Shown& out) const {
    out.q.resize(a.q.size()), out.t.resize(a.t.size());
    for (int i = 0; i < bones_; ++i) {
        const float* qa = &a.q[static_cast<size_t>(i) * 4];
        const float* qb = &b.q[static_cast<size_t>(i) * 4];
        float d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3], s = d < 0 ? -1.0f : 1.0f, q[4], n = 0;
        // Slerp weights (the joints of a kick turn far between two sprites).
        float wa = 1 - k, wb = k, ang = std::acos(std::min(1.0f, std::fabs(d)));
        if (ang > 1e-3f) wa = std::sin((1 - k) * ang) / std::sin(ang), wb = std::sin(k * ang) / std::sin(ang);
        for (int c = 0; c < 4; ++c) q[c] = wa * qa[c] + wb * s * qb[c], n += q[c] * q[c];
        n = 1 / std::sqrt(n);
        for (int c = 0; c < 4; ++c) out.q[static_cast<size_t>(i) * 4 + c] = q[c] * n;
        for (int c = 0; c < 3; ++c) out.t[i * 3 + c] = (1 - k) * a.t[i * 3 + c] + k * b.t[i * 3 + c];
    }
    for (int c = 0; c < 4; ++c) out.mu[c] = (1 - k) * a.mu[c] + k * b.mu[c], out.mv[c] = (1 - k) * a.mv[c] + k * b.mv[c];
}

// Whether b can be reached from a by moving the body: not a teleport or a
// sudden turn.
bool Model3d::near(const Pose& a, const Pose& b) const {
    float d = std::fabs(a.q[0] * b.q[0] + a.q[1] * b.q[1] + a.q[2] * b.q[2] + a.q[3] * b.q[3]);
    if (d < 0.5f) return false;  // the pelvis turns more than 120 degrees
    float ua = a.mu[0] * a.t[0] + a.mu[1] * a.t[1] + a.mu[2] * a.t[2] + a.mu[3], va = a.mv[0] * a.t[0] + a.mv[1] * a.t[1] + a.mv[2] * a.t[2] + a.mv[3];
    float ub = b.mu[0] * b.t[0] + b.mu[1] * b.t[1] + b.mu[2] * b.t[2] + b.mu[3], vb = b.mv[0] * b.t[0] + b.mv[1] * b.t[1] + b.mv[2] * b.t[2] + b.mv[3];
    return std::fabs(ua - ub) < 45 && std::fabs(va - vb) < 45;  // game pixels
}

void Model3d::skin_matrices(const Shown& s, std::vector<float>& out) const {
    std::vector<float> world(static_cast<size_t>(bones_) * 12);
    out.resize(static_cast<size_t>(bones_) * 12);
    for (int b = 0; b < bones_; ++b) {
        float local[12];
        from_quat(&s.q[static_cast<size_t>(b) * 4], &s.t[static_cast<size_t>(b) * 3], local);
        if (parent_[b] < 0) std::memcpy(&world[static_cast<size_t>(b) * 12], local, sizeof local);
        else mul34(&world[static_cast<size_t>(parent_[b]) * 12], local, &world[static_cast<size_t>(b) * 12]);
        mul34(&world[static_cast<size_t>(b) * 12], &rest_inv_[static_cast<size_t>(b) * 12], &out[static_cast<size_t>(b) * 12]);
    }
}

Model3d::Rect Model3d::bounds(const std::vector<float>& sm, const Shown& s, int w, int h, int scale, double X, double Y, double sx, double sy, bool mirror, const Ground* g) const {
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int b = 0; b < bones_; ++b) {
        const float* bx = &box_[static_cast<size_t>(b) * 6];
        if (bx[0] > bx[3]) continue;
        const float* m = &sm[static_cast<size_t>(b) * 12];
        for (int c = 0; c < 8; ++c) {
            float p[3] = {bx[c & 1 ? 3 : 0], bx[c & 2 ? 4 : 1], bx[c & 4 ? 5 : 2]}, P[3];
            for (int r = 0; r < 3; ++r) P[r] = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
            // The point itself, then its reflection and its shadow on the floor.
            for (int pass = 0; pass < (g ? 3 : 1); ++pass) {
                float Q[3] = {P[0], P[1], P[2]};
                if (pass && g) {
                    float ht = P[2] - g->z;
                    if (ht < 0) continue;
                    if (pass == 1 && g->reflect > 0) Q[2] = g->z - ht;
                    else if (pass == 2 && g->shadow > 0) Q[0] -= g->shadow_dir[0] * ht * (mirror ? -1.0f : 1.0f), Q[1] -= g->shadow_dir[1] * ht, Q[2] = g->z;
                    else continue;
                }
                double u = s.mu[0] * Q[0] + s.mu[1] * Q[1] + s.mu[2] * Q[2] + s.mu[3], v = s.mv[0] * Q[0] + s.mv[1] * Q[1] + s.mv[2] * Q[2] + s.mv[3];
                double gx = (mirror ? X - (u + 1) * sx + 1 : X + (u + 1) * sx - 1) * scale, gy = (Y + v * sy) * scale;
                x0 = std::min(x0, gx), y0 = std::min(y0, gy), x1 = std::max(x1, gx), y1 = std::max(y1, gy);
            }
        }
    }
    Rect r{std::max(0, static_cast<int>(std::floor(x0)) - 2), std::max(0, static_cast<int>(std::floor(y0)) - 2), std::min(w - 1, static_cast<int>(std::ceil(x1)) + 2),
           std::min(h - 1, static_cast<int>(std::ceil(y1)) + 2)};
    return r;
}

Model3d::Rect Model3d::draw(uint32_t* dst, int w, int h, int scale, int pi, int slot, uint64_t frame, double X, double Y, double sx, double sy, bool mirror,
                            const Floor* floor) {
    using clock = std::chrono::steady_clock;
    static const bool stats = std::getenv("KI_MODEL3D_STATS") != nullptr;
    clock::time_point t0 = stats ? clock::now() : clock::time_point{};
    const Pose& p = poses_[pi];
    Slot& st = slots_[slot & 1];
    Shown target;
    target.q = p.q, target.t = p.t;
    std::memcpy(target.mu, p.mu, sizeof target.mu), std::memcpy(target.mv, p.mv, sizeof target.mv);
    if (!interpolate || !st.valid || mirror != st.mirror || frame - st.last > 3) {
        // Nothing to move from (first sprite, turned around, came back on screen).
        st.cur = pi, st.start = frame, st.hold = hold_[pi], st.from = target, st.shown = target;
    } else {
        if (pi != st.cur) {
            // What followed and how long it stayed, for the next time.
            st.expected = next_[st.cur] == pi;
            int held = static_cast<int>(std::clamp<uint64_t>(frame - st.start, 1, 30));
            if (next_[st.cur] != pi || hold_[st.cur] != held) next_[st.cur] = pi, hold_[st.cur] = held, timing_changed_ = true;
            st.hold = hold_[pi];
            st.from = st.shown, st.cur = pi, st.start = frame;
        }
        // Towards the sprite expected next, to be reached when it is drawn.
        int n = next_[pi];
        float e = static_cast<float>(frame - st.start);
        Shown ahead = target;
        if (stats) {
            BlendStats& bs = blend_stats()[this];
            ++bs.draws;
            if (n < 0 || n == pi || st.hold <= 0) ++bs.no_next;
            else if (!near(p, poses_[n])) ++bs.far;
        }
        if (n >= 0 && n != pi && st.hold > 0 && near(p, poses_[n])) {
            Shown nx;
            nx.q = poses_[n].q, nx.t = poses_[n].t;
            std::memcpy(nx.mu, poses_[n].mu, sizeof nx.mu), std::memcpy(nx.mv, poses_[n].mv, sizeof nx.mv);
            // The pose itself is held first (a kick stays out as long as the
            // sprite shows it); the move takes the last frames.
            float span = static_cast<float>(std::min(st.hold, kMove)), k = (e - (st.hold - span)) / span;
            if (k > 0) blend(target, nx, std::min(k, 1.0f), ahead);
            if (stats && k > 0 && k < 1) ++blend_stats()[this].between;
        }
        // From what was on screen when the sprite changed: no jump when the
        // sprite was not the expected one.
        if (e < 1 && !st.expected) blend(st.from, ahead, 0.5f, st.shown);
        else st.shown = ahead;
    }
    st.valid = true, st.mirror = mirror, st.last = frame;

    skin_matrices(st.shown, sm_);
    Ground ground;
    if (floor && gpu_ && (floor->reflect > 0 || floor->shadow > 0) && st.shown.mv[2] < 0 && sy > 0) {
        // The soles are on the floor when the fighter stands; in the air the
        // blitter's Y is above the floor's by the height of the jump.
        ground.z = floor_z_ + static_cast<float>((floor->ground_y - Y) / (sy * st.shown.mv[2]));
        ground.reflect = floor->reflect, ground.shadow = floor->shadow;
        ground.shadow_dir[0] = 0.38f, ground.shadow_dir[1] = 0.22f;  // the light high, slightly behind and to the right: the shadow stays near the feet, also in a jump
        ground.mask = floor->mask, ground.mask_w = floor->mask_w, ground.mask_h = floor->mask_h;
    }
    const bool grounded = ground.reflect > 0 || ground.shadow > 0;
    Rect r = bounds(sm_, st.shown, w, h, scale, X, Y, sx, sy, mirror, grounded ? &ground : nullptr);
    if (r.x1 < r.x0 || r.y1 < r.y0) return {0, 0, -1, -1};
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1;
    const double xform[4] = {X, Y, sx, sy};
    if (!gpu_ || !model3d_gpu_render(gpu_.get(), sm_.data(), st.shown.mu, st.shown.mv, xform, mirror, own_look >= 0 ? own_look : look, ground, w, h, scale, r, colour_))
        raster(sm_, st.shown, r, scale, X, Y, sx, sy, mirror);
    // Over the picture, by coverage; the rectangle touched is what was covered.
    Rect out{w, h, -1, -1};
    for (int y = 0; y < bh; ++y) {
        const uint32_t* s = &colour_[static_cast<size_t>(y) * bw];
        uint32_t* d = dst + static_cast<size_t>(r.y0 + y) * w + r.x0;
        for (int x = 0; x < bw; ++x) {
            uint32_t c = s[x], a = c >> 24;
            if (!a) continue;
            if (a == 255) {
                d[x] = c;
            } else {
                uint32_t k = 255 - a, o = d[x];
                d[x] = 0xff000000u | (((c >> 16) & 255) + ((o >> 16) & 255) * k / 255) << 16 | (((c >> 8) & 255) + ((o >> 8) & 255) * k / 255) << 8 | ((c & 255) + (o & 255) * k / 255);
            }
            out.x0 = std::min(out.x0, r.x0 + x), out.x1 = std::max(out.x1, r.x0 + x), out.y0 = std::min(out.y0, r.y0 + y), out.y1 = std::max(out.y1, r.y0 + y);
        }
    }
    if (stats) {
        static double total = 0;
        static int count = 0;
        total += std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        if (++count % 300 == 0) std::fprintf(stderr, "model3d: %.2f ms per draw (%s)\n", total / 300, gpu_ ? "GPU" : "CPU"), total = 0;
    }
    return out;
}

void Model3d::add_stage_file(const std::string& file) {
    FILE* t = std::fopen((file + ".txt").c_str(), "r");
    if (!t) return;
    char line[256];
    unsigned long long key = 0;
    while (std::fgets(line, sizeof line, t))
        if (std::sscanf(line, "stage %llx", &key) == 1 && key) stage_files_[key] = file;
    std::fclose(t);
}

bool Model3d::want_stage(uint64_t key) {
    if (stage_.key == key && !scenery_tris_.empty()) return true;
    auto it = stage_files_.find(key);
    if (it == stage_files_.end()) return false;
    const std::string file = it->second;
    stage_files_.erase(it);  // tried once; the one it replaces can come back
    uint64_t old = stage_.key;
    std::string old_file = scenery_file_;
    if (!load_scenery(file)) return false;
    if (old && !old_file.empty()) stage_files_[old] = old_file;
    return stage_.key == key;
}

bool Model3d::load_scenery(const std::string& file) {
    FILE* f = std::fopen(file.c_str(), "rb");
    if (!f) return false;
    scenery_file_ = file;
    stage_picture_.clear();
    if (gpu_) model3d_gpu_scenery_reset(gpu_.get());
    char magic[4];
    uint32_t h[4];
    bool ok = rd(f, magic, 4) && !std::memcmp(magic, "K3S1", 4) && rd(f, h, 4) && h[0] < 4000000 && h[1] < 4000000 && h[2] <= 8192 && h[3] <= 8192;
    if (ok) {
        scenery_verts_.resize(static_cast<size_t>(h[0]) * 8), scenery_tris_.resize(static_cast<size_t>(h[1]) * 3);
        scenery_tex_.w = static_cast<int>(h[2]), scenery_tex_.h = static_cast<int>(h[3]);
        scenery_tex_.rgba.resize(static_cast<size_t>(h[2]) * h[3] * 4);
        ok = rd(f, scenery_verts_.data(), scenery_verts_.size()) && rd(f, scenery_tris_.data(), scenery_tris_.size()) && rd(f, scenery_tex_.rgba.data(), scenery_tex_.rgba.size());
    }
    std::fclose(f);
    for (uint32_t t : scenery_tris_) ok = ok && t < h[0];
    if (!ok) {
        scenery_verts_.clear(), scenery_tris_.clear();
        return false;
    }
    // FILE.txt, optional: the pre-rendered stage this set replaces and the view of it.
    //   stage KEY                       (hex: the key in prerendered.txt)
    //   camera FOCAL HORIZON HEIGHT     (game pixels, row, metres)
    //   path X Y TURN STEP TURNSTEP     (at frame 0 of the stage's video, then per frame)
    //   place X Y SIZE CUT TURN DEPTH   (the set; CUT: height taken off its base, in its own units; DEPTH: its depth scaled by)
    //   fire X Y Z REACH | tone LIGHT AMBIENT SATURATION MIRROR
    //   fire_colour R G B STRENGTH      (the fire's light on the fighters, dynamic light; with a fire line and LIGHT > 0)
    //   light_mix SCENE AMBIENT         (dynamic light: how much of the picture's colour the fighters take, 0-1; ambient strength)
    stage_ = Stage();
    auto parse = [&](const char* word, const char* v) {
        if (!std::strcmp(word, "stage")) stage_.key = std::strtoull(v, nullptr, 16);
        else if (!std::strcmp(word, "camera")) std::sscanf(v, "%f %f %f", &stage_.focal, &stage_.horizon, &stage_.height);
        else if (!std::strcmp(word, "path")) std::sscanf(v, "%f %f %f %f %f", &stage_.x0, &stage_.y0, &stage_.turn0, &stage_.step, &stage_.turn);
        else if (!std::strcmp(word, "pose")) {
            // pose INDEX X Y TURN [HEIGHT HORIZON FOCAL]: the last three default to the camera line's (0 here, filled in below)
            float q[7] = {};
            if (std::sscanf(v, "%f %f %f %f %f %f %f", &q[0], &q[1], &q[2], &q[3], &q[4], &q[5], &q[6]) >= 4) stage_.poses.insert(stage_.poses.end(), q, q + 7);
        }
        else if (!std::strcmp(word, "place")) std::sscanf(v, "%f %f %f %f %f %f", &stage_.place[0], &stage_.place[1], &stage_.place[2], &stage_.place[3], &stage_.place[4], &stage_.place[5]);
        else if (!std::strcmp(word, "fire")) stage_.fire_set = std::sscanf(v, "%f %f %f %f", &stage_.fire[0], &stage_.fire[1], &stage_.fire[2], &stage_.fire[3]) >= 3;
        else if (!std::strcmp(word, "fire_colour")) std::sscanf(v, "%f %f %f %f", &stage_.fire_colour[0], &stage_.fire_colour[1], &stage_.fire_colour[2], &stage_.fire_colour[3]);
        else if (!std::strcmp(word, "light_mix")) std::sscanf(v, "%f %f", &stage_.light_mix[0], &stage_.light_mix[1]);
        else if (!std::strcmp(word, "tone")) std::sscanf(v, "%f %f %f %f", &stage_.tone[0], &stage_.tone[1], &stage_.tone[2], &stage_.tone[3]);
    };
    if (FILE* t = std::fopen((file + ".txt").c_str(), "r")) {
        char line[256], word[32];
        int n = 0;
        while (std::fgets(line, sizeof line, t))
            if (std::sscanf(line, "%31s %n", word, &n) == 1) parse(word, line + n);
        std::fclose(t);
    }
    // Debug: KI_STAGE3D="camera 300 115 1.76;place 0 12 14 0.016 0.4" overrides lines of it.
    if (const char* e = std::getenv("KI_STAGE3D")) {
        std::string all = e;
        for (size_t i = 0; i < all.size();) {
            size_t j = all.find(';', i);
            if (j == std::string::npos) j = all.size();
            std::string one = all.substr(i, j - i);
            char word[32];
            int n = 0;
            if (std::sscanf(one.c_str(), "%31s %n", word, &n) == 1) parse(word, one.c_str() + n);
            i = j + 1;
        }
    }
    for (size_t i = 0; i + 7 <= stage_.poses.size(); i += 7)
        if (stage_.poses[i + 6] <= 0) stage_.poses[i + 4] = stage_.height, stage_.poses[i + 5] = stage_.horizon, stage_.poses[i + 6] = stage_.focal;
    // Parts, to leave out what the camera does not see: runs of triangles, cut
    // where the next one starts far from the last (the sets joined in the file).
    stage_parts_.clear();
    {
        const size_t nt = scenery_tris_.size() / 3, run = 4096;
        for (size_t t0 = 0; t0 < nt; t0 += run) {
            Part p{static_cast<uint32_t>(t0), static_cast<uint32_t>(std::min(run, nt - t0)), {1e9f, 1e9f, 1e9f, -1e9f, -1e9f, -1e9f}};
            for (size_t i = t0 * 3; i < (t0 + p.count) * 3; ++i)
                for (int k = 0; k < 3; ++k) {
                    float v = scenery_verts_[static_cast<size_t>(scenery_tris_[i]) * 8 + k];
                    p.box[k] = std::min(p.box[k], v), p.box[3 + k] = std::max(p.box[3 + k], v);
                }
            stage_parts_.push_back(p);
        }
    }
    for (int k = 0; k < 3; ++k) scenery_box_[k] = 1e9f, scenery_box_[3 + k] = -1e9f;
    for (size_t i = 0; i < scenery_verts_.size(); i += 8)
        for (int k = 0; k < 3; ++k) scenery_box_[k] = std::min(scenery_box_[k], scenery_verts_[i + k]), scenery_box_[3 + k] = std::max(scenery_box_[3 + k], scenery_verts_[i + k]);
    return true;
}

Model3d::Rect Model3d::draw_scenery(uint32_t* dst, int w, int h, int scale, const FloorView& v) {
    if (!gpu_ || scenery_tris_.empty() || !(v.beta < 0) || !(v.s > 0)) return {0, 0, -1, -1};
    // KI_SCENERY_PLACE=across,distance,size (tiles): where the set stands.
    static float place[4] = {0.0f, 6.2f, 5.0f, 0};
    static const float haze[4] = {0.62f, 0.80f, 0.95f, 0.010f};
    static bool read = false;
    if (!read) {
        read = true;
        if (const char* e = std::getenv("KI_SCENERY_PLACE")) std::sscanf(e, "%f,%f,%f", &place[0], &place[1], &place[2]);
    }
    const float pl[4] = {place[0] + v.across, place[1], place[2], 0};
    // The rectangle its box covers.
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int c = 0; c < 8; ++c) {
        float p[3] = {scenery_box_[c & 1 ? 3 : 0], scenery_box_[c & 2 ? 4 : 1], scenery_box_[c & 4 ? 5 : 2]};
        double zt = std::max(pl[1] + pl[2] * p[1], 0.2f), sp = 1.0 / (-v.beta * zt);
        double gx = (v.xv + (pl[2] * p[0] + pl[0]) * sp) * scale, gy = (v.yh_lin + sp / v.s - pl[2] * p[2] * sp) * scale;
        x0 = std::min(x0, gx), y0 = std::min(y0, gy), x1 = std::max(x1, gx), y1 = std::max(y1, gy);
    }
    Rect r{std::max(0, static_cast<int>(std::floor(x0)) - 2), std::max(0, static_cast<int>(std::floor(y0)) - 2), std::min(w - 1, static_cast<int>(std::ceil(x1)) + 2),
           std::min(h - 1, static_cast<int>(std::ceil(y1)) + 2)};
    if (r.x1 < r.x0 || r.y1 < r.y0) return {0, 0, -1, -1};
    if (!model3d_gpu_scenery(gpu_.get(), scenery_verts_.data(), scenery_verts_.size() / 8, scenery_tris_.data(), scenery_tris_.size() / 3, &scenery_tex_, v, pl, haze, w, h, scale, r,
                             colour_))
        return {0, 0, -1, -1};
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1;
    for (int y = 0; y < bh; ++y) {
        const uint32_t* s = &colour_[static_cast<size_t>(y) * bw];
        uint32_t* d = dst + static_cast<size_t>(r.y0 + y) * w + r.x0;
        for (int x = 0; x < bw; ++x) {
            uint32_t c = s[x], a = c >> 24;
            if (!a) continue;
            if (a == 255) { d[x] = c; continue; }
            uint32_t k = 255 - a, o = d[x];
            d[x] = 0xff000000u | (((c >> 16) & 255) + ((o >> 16) & 255) * k / 255) << 16 | (((c >> 8) & 255) + ((o >> 8) & 255) * k / 255) << 8 | ((c & 255) + (o & 255) * k / 255);
        }
    }
    return r;
}

bool Model3d::draw_stage(uint32_t* dst, int w, int h, int scale, double at, int down, int* floor_y) {
    if (!gpu_ || scenery_tris_.empty() || !stage_.key) return false;
    // The camera goes along an arc, turning as it moves to its right.
    double th = stage_.turn0 + stage_.turn * at;
    double x = stage_.x0, y = stage_.y0;
    double height = stage_.height, horizon = stage_.horizon, focal = stage_.focal;
    if (const size_t n = stage_.poses.size() / 7; n >= 2) {
        // The camera's own places, one per frame of the stage's video (sorted); beyond the ends it carries on straight.
        const float* q = stage_.poses.data();
        size_t i = 0;
        while (i + 2 < n && at >= q[7 * (i + 1)]) ++i;
        const float* a = q + 7 * i;
        const float* b = a + 7;
        const double k = (at - a[0]) / (b[0] - a[0]);
        x = a[1] + (b[1] - a[1]) * k, y = a[2] + (b[2] - a[2]) * k, th = a[3] + (b[3] - a[3]) * k;
        const double kc = std::clamp(k, 0.0, 1.0);  // height, horizon and focal stay as at the ends
        height = a[4] + (b[4] - a[4]) * kc, horizon = a[5] + (b[5] - a[5]) * kc, focal = a[6] + (b[6] - a[6]) * kc;
    } else if (std::fabs(stage_.turn) > 1e-7)
        x += stage_.step / stage_.turn * (std::sin(th) - std::sin(stage_.turn0)), y += stage_.step / stage_.turn * (std::cos(th) - std::cos(stage_.turn0));
    else
        x += stage_.step * at * std::cos(th), y -= stage_.step * at * std::sin(th);
    const float cam[4] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(std::cos(th)), static_cast<float>(std::sin(th))};
    const float view[4] = {160, static_cast<float>(horizon) + down, static_cast<float>(focal), static_cast<float>(height)};
    // The camera often stands still: the last picture is kept.
    static const bool stats = std::getenv("KI_MODEL3D_STATS") != nullptr;
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const float state[6] = {cam[0], cam[1], cam[2], cam[3], view[1] + 1000 * view[2] + 31 * view[3], static_cast<float>(w)};
    if (stage_picture_.size() != static_cast<size_t>(w) * h || std::memcmp(state, stage_state_, sizeof state)) {
        // The parts in view: not all behind the camera, nor all off one side. Neighbours are drawn together.
        stage_ranges_.clear();
        const float pc = std::cos(stage_.place[4]), ps = std::sin(stage_.place[4]);
        for (const Part& p : stage_parts_) {
            int behind = 0, left = 0, right = 0;
            for (int c = 0; c < 8; ++c) {
                const float ax = p.box[c & 1 ? 3 : 0], ay = p.box[c & 2 ? 4 : 1] * stage_.place[5];
                const float wx = stage_.place[2] * (ax * pc - ay * ps) + stage_.place[0] - cam[0], wy = stage_.place[2] * (ax * ps + ay * pc) + stage_.place[1] - cam[1];
                const float xr = wx * cam[2] - wy * cam[3], yr = wx * cam[3] + wy * cam[2];
                if (yr < 0.05f) { ++behind; continue; }
                const float gx = view[0] + view[2] * xr / yr;
                left += gx < -8, right += gx > 328;
            }
            if (behind == 8 || left == 8 || right == 8) continue;
            if (!stage_ranges_.empty() && stage_ranges_[stage_ranges_.size() - 2] + stage_ranges_.back() == p.first) stage_ranges_.back() += p.count;
            else stage_ranges_.push_back(p.first), stage_ranges_.push_back(p.count);
        }
        if (!model3d_gpu_stage(gpu_.get(), scenery_verts_.data(), scenery_verts_.size() / 8, scenery_tris_.data(), scenery_tris_.size() / 3, &scenery_tex_, cam, view, stage_.place,
                               stage_.fire, stage_.tone, stage_ranges_.data(), stage_ranges_.size() / 2, w, h, scale, stage_picture_)) {
            stage_picture_.clear();
            return false;
        }
        std::memcpy(stage_state_, state, sizeof state);
        for (uint32_t& p : stage_picture_) p |= 0xff000000u;
        if (stats) {
            static double total = 0;
            static int count = 0;
            total += std::chrono::duration<double, std::milli>(clock::now() - t0).count();
            if (++count % 100 == 0) std::fprintf(stderr, "stage3d: %.2f ms per new picture\n", total / 100), total = 0;
        }
    }
    std::memcpy(dst, stage_picture_.data(), stage_picture_.size() * 4);
    if (floor_y) *floor_y = static_cast<int>(std::ceil(horizon + down)) + 1;
    // The fire as the camera sees it, for the fighters' light: they stand about
    // where the game puts their feet (row ~215), which gives their distance.
    fire_screen_ok_ = false;
    if (stage_.fire_set && stage_.tone[0] > 0) {
        const double rx = stage_.fire[0] - x, ry = stage_.fire[1] - y;
        const double xr = rx * cam[2] - ry * cam[3], yr = rx * cam[3] + ry * cam[2];
        const double feet = focal * height / std::max(215.0 - (horizon + down), 20.0), ppm = focal / feet;
        if (yr > 0.1) {
            fire_screen_[0] = static_cast<float>(160 + focal * xr / yr);
            fire_screen_[1] = static_cast<float>(horizon + down + focal * (height - stage_.fire[2]) / yr);
            fire_screen_[2] = static_cast<float>((yr - feet) * ppm);
            fire_screen_[3] = static_cast<float>(stage_.fire[3] * ppm);
            fire_screen_ok_ = true;
        }
    }
    return true;
}

bool Model3d::stage_fire(float* pos, float* colour) const {
    if (!fire_screen_ok_) return false;
    std::memcpy(pos, fire_screen_, sizeof fire_screen_);
    for (int k = 0; k < 3; ++k) colour[k] = stage_.fire_colour[k] * stage_.fire_colour[3];
    return true;
}

bool Model3d::draw_floor(uint32_t* dst, int w, int h, int scale, const FloorView& v, const float* ramp, const uint8_t* mask, int mask_w, int mask_h, const Rect& area) {
    if (!gpu_ || area.x1 < area.x0 || area.y1 < area.y0) return false;
    if (!model3d_gpu_floor(gpu_.get(), v, ramp, mask, mask_w, mask_h, w, h, scale, area, colour_)) return false;
    const int bw = area.x1 - area.x0 + 1, bh = area.y1 - area.y0 + 1;
    for (int y = 0; y < bh; ++y) {
        const uint32_t* s = &colour_[static_cast<size_t>(y) * bw];
        uint32_t* d = dst + static_cast<size_t>(area.y0 + y) * w + area.x0;
        for (int x = 0; x < bw; ++x)
            if (s[x] >> 24) d[x] = s[x] | 0xff000000u;
    }
    return true;
}

// Software rasteriser: vertex lighting, colour texture only. Fills colour_
// with the rectangle, premultiplied.
void Model3d::raster(const std::vector<float>& sm, const Shown& s, const Rect& r, int scale, double X, double Y, double sx, double sy, bool mirror) {
    static const float L[3] = {-0.35f, -0.62f, 0.70f};
    static const float Hh[3] = {-0.19f, -0.88f, 0.44f};  // half vector between the light and the viewer (0, -1, 0)
    const Texture& tx = tex_[0];
    sk_.resize(verts_.size());
    for (size_t i = 0; i < verts_.size(); ++i) {
        const Vertex& v = verts_[i];
        float P[3] = {0, 0, 0}, N[3] = {0, 0, 0};
        for (int k = 0; k < 4 && v.weight[k]; ++k) {
            const float* m = &sm[static_cast<size_t>(v.bone[k]) * 12];
            float wt = v.weight[k] * (1.0f / 255);
            for (int a = 0; a < 3; ++a) {
                P[a] += wt * (m[a * 4] * v.pos[0] + m[a * 4 + 1] * v.pos[1] + m[a * 4 + 2] * v.pos[2] + m[a * 4 + 3]);
                N[a] += wt * (m[a * 4] * v.nrm[0] + m[a * 4 + 1] * v.nrm[1] + m[a * 4 + 2] * v.nrm[2]);
            }
        }
        float u = s.mu[0] * P[0] + s.mu[1] * P[1] + s.mu[2] * P[2] + s.mu[3], vv = s.mv[0] * P[0] + s.mv[1] * P[1] + s.mv[2] * P[2] + s.mv[3];
        double gx = mirror ? X - (u + 1) * sx + 1 : X + (u + 1) * sx - 1, gy = Y + vv * sy;
        Skinned& o = sk_[i];
        o.x = static_cast<float>((gx * scale - r.x0) * kSS), o.y = static_cast<float>((gy * scale - r.y0) * kSS), o.z = P[1];
        o.u = v.uv[0] * tx.w - 0.5f, o.v = (1 - v.uv[1]) * tx.h - 0.5f;
        float nl = std::sqrt(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]) + 1e-9f;
        float nx = (mirror ? -N[0] : N[0]) / nl, ny = N[1] / nl, nz = N[2] / nl;
        float d = std::max(0.0f, nx * L[0] + ny * L[1] + nz * L[2]), sp = std::max(0.0f, nx * Hh[0] + ny * Hh[1] + nz * Hh[2]);
        sp *= sp, sp *= sp, sp *= sp, sp *= sp;
        float rim = 1 - std::fabs(ny);
        o.light = 0.42f + 0.80f * d, o.spec = 0.30f * sp + 0.10f * rim * rim * rim;
    }
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1, W = bw * kSS, H = bh * kSS;
    depth_.assign(static_cast<size_t>(W) * H, 1e30f);
    std::vector<uint32_t> ss(static_cast<size_t>(W) * H, 0);
    for (size_t t = 0; t + 2 < tris_.size(); t += 3) {
        const Skinned& a = sk_[tris_[t]];
        const Skinned& b = sk_[tris_[t + 1]];
        const Skinned& c = sk_[tris_[t + 2]];
        float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (std::fabs(area) < 1e-6f) continue;
        int tx0 = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x})))), tx1 = std::min(W - 1, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
        int ty0 = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y})))), ty1 = std::min(H - 1, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
        float inv = 1 / area;
        for (int y = ty0; y <= ty1; ++y) {
            float py = y + 0.5f;
            for (int x = tx0; x <= tx1; ++x) {
                float px = x + 0.5f;
                float w0 = ((b.x - px) * (c.y - py) - (b.y - py) * (c.x - px)) * inv, w1 = ((c.x - px) * (a.y - py) - (c.y - py) * (a.x - px)) * inv, w2 = 1 - w0 - w1;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                float z = w0 * a.z + w1 * b.z + w2 * c.z;
                size_t o = static_cast<size_t>(y) * W + x;
                if (z >= depth_[o]) continue;
                depth_[o] = z;
                float u = w0 * a.u + w1 * b.u + w2 * c.u, v = w0 * a.v + w1 * b.v + w2 * c.v;
                int ui = std::clamp(static_cast<int>(u + 0.5f), 0, tx.w - 1), vi = std::clamp(static_cast<int>(v + 0.5f), 0, tx.h - 1);
                const uint8_t* tp = &tx.rgba[(static_cast<size_t>(vi) * tx.w + ui) * 4];
                float li = w0 * a.light + w1 * b.light + w2 * c.light, sp = (w0 * a.spec + w1 * b.spec + w2 * c.spec) * 255;
                int rr = std::min(255, static_cast<int>(tp[0] * li + sp)), g = std::min(255, static_cast<int>(tp[1] * li + sp)), bl = std::min(255, static_cast<int>(tp[2] * li + sp * 1.15f));
                ss[o] = 0xff000000u | static_cast<uint32_t>(rr) << 16 | static_cast<uint32_t>(g) << 8 | static_cast<uint32_t>(bl);
            }
        }
    }
    colour_.assign(static_cast<size_t>(bw) * bh, 0);
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x) {
            unsigned n = 0, rr = 0, g = 0, b = 0;
            for (int j = 0; j < kSS; ++j)
                for (int i = 0; i < kSS; ++i) {
                    uint32_t c = ss[static_cast<size_t>(y * kSS + j) * W + (x * kSS + i)];
                    if (c) ++n, rr += (c >> 16) & 255, g += (c >> 8) & 255, b += c & 255;
                }
            const unsigned full = kSS * kSS;
            if (n) colour_[static_cast<size_t>(y) * bw + x] = (n * 255 / full) << 24 | (rr / full) << 16 | (g / full) << 8 | (b / full);
        }
}

}  // namespace ki
