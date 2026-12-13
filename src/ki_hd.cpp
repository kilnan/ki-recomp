#include "ki_hd.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include <miniz.h>

#include "ki/hooks.h"
#include "ki_pool.h"
#include "ki_sprites.h"

namespace ki {

namespace {
uint64_t fnv64(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull) {  // as sprite_key()
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
}  // namespace

namespace {

HdRenderer* g_hd = nullptr;

uint32_t argb_of(uint16_t v) {  // BGR555, as KinstBoard::framebuffer_rgb
    auto e = [](unsigned v5) { return (v5 << 3) | (v5 >> 2); };
    return 0xff000000u | e(v & 31) << 16 | e((v >> 5) & 31) << 8 | e((v >> 10) & 31);
}

uint16_t pixel(const Context& c, uint32_t bank, int x, int y) {
    x = std::clamp(x, 0, 319);
    y = std::clamp(y, 0, 239);
    uint32_t a = bank + (y * 320 + x) * 2;
    return static_cast<uint16_t>(c.sram[a] | c.sram[a + 1] << 8);
}

}  // namespace

bool HdRenderer::load_pack(const std::string& dir) {
    std::ifstream in(dir + "/index.txt");
    if (!in) return false;
    dir_ = dir;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string key, image;
        Image im;
        if (!(ls >> key >> image >> im.ox >> im.oy >> im.w >> im.h)) continue;
        im.file = dir + "/" + image + ".ki4";
        pack_[std::stoull(key, nullptr, 16)] = im;
    }
    std::ifstream pf(dir + "/panoramas.txt");
    while (std::getline(pf, line)) {
        std::istringstream ls(line);
        std::string key;
        Panorama pano;
        if (!(ls >> key >> pano.w >> pano.stride >> pano.h)) continue;
        pano.file = dir + "/pano_" + key;
        panoramas_[std::stoull(key, nullptr, 16)] = pano;
    }
    std::ifstream pr(dir + "/prerendered.txt");
    while (std::getline(pr, line)) {
        std::istringstream ls(line);
        std::string key;
        Prerendered stage;
        if (!(ls >> key >> stage.frames) || stage.frames <= 0) continue;
        stage.prefix = dir + "/pre_" + key + "_";
        stage.hd.resize(stage.frames);
        stage.tried.assign(stage.frames, false);
        prerendered_[std::stoull(key, nullptr, 16)] = stage;
    }
    std::ifstream sc(dir + "/screens.txt");
    while (std::getline(sc, line)) {
        std::istringstream ls(line);
        std::string key;
        if (ls >> key) screens_[std::stoull(key, nullptr, 16)] = dir + "/screen_" + key + ".ki4";
    }
    std::ifstream po(dir + "/portraits.txt");
    while (std::getline(po, line)) {
        std::istringstream ls(line);
        std::string key;
        if (ls >> key) portraits_[std::stoull(key, nullptr, 16)] = dir + "/portrait_" + key + ".ki4";
    }
    std::ifstream sh(dir + "/shapes.txt");
    while (std::getline(sh, line)) {
        std::istringstream ls(line);
        std::string key, image;
        Image im;
        if (!(ls >> key >> image >> im.ox >> im.oy >> im.w >> im.h)) continue;
        im.file = dir + "/" + image + ".ki4";
        im.kix_file = dir + "/" + image + ".kix";
        shapes_[std::stoull(key, nullptr, 16)] = im;
    }
    // sequences.txt: "id t key image ox oy w h [loop]", one line per displayed frame t of sequence id.
    std::ifstream sq(dir + "/sequences.txt");
    std::map<std::string, std::map<int, std::pair<uint64_t, Image>>> seqs;
    std::set<std::string> loops;
    while (std::getline(sq, line)) {
        std::istringstream ls(line);
        std::string id, key, image, flag;
        int t;
        Image im;
        if (!(ls >> id >> t >> key >> image >> im.ox >> im.oy >> im.w >> im.h)) continue;
        if (ls >> flag && flag == "loop") loops.insert(id);
        im.file = dir + "/" + image + ".ki4";
        seqs[id][t] = {std::stoull(key, nullptr, 16), im};
    }
    std::ifstream ix(dir + "/index.txt");
    std::unordered_map<uint64_t, std::string> image_of;
    while (std::getline(ix, line)) {
        std::istringstream ls(line);
        std::string key, image;
        if (ls >> key >> image) image_of[std::stoull(key, nullptr, 16)] = image;
    }
    std::set<uint64_t> palettes_seen;
    for (auto& [id, frames] : seqs) {
        Sequence s;
        s.loop = loops.count(id) > 0;
        for (auto& [t, f] : frames) s.keys.push_back(f.first), s.images.push_back(f.second);
        for (uint64_t k : std::set<uint64_t>(s.keys.begin(), s.keys.end())) {
            auto p = pack_.find(k);
            if (p == pack_.end()) continue;
            Image o = p->second;
            o.kix_file = dir + "/" + image_of[k] + ".kix";
            if (!load_kix(o)) continue;
            if (s.palette.empty()) s.palette = o.palette;
            else if (s.palette != o.palette) continue;
            for (uint8_t e : o.entries)
                if (e != 0xff) s.used[e & 0x7f] = true;
        }
        if (!s.palette.empty() && palettes_seen.insert(fnv64(s.palette.data(), s.palette.size())).second)
            sequence_palettes_.push_back(s.palette);
        for (uint64_t k : std::set<uint64_t>(s.keys.begin(), s.keys.end()))
            sequences_by_key_[k].push_back(static_cast<int>(sequences_.size()));
        sequences_.push_back(std::move(s));
    }
    return !pack_.empty() || !panoramas_.empty() || !prerendered_.empty() || !screens_.empty() || !sequences_.empty() ||
           !portraits_.empty();
}

HdRenderer::Image* HdRenderer::sequence_image(uint64_t key, int slot) {
    auto by = sequences_by_key_.find(key);
    if (by == sequences_by_key_.end()) return nullptr;
    std::vector<SeqCursor>& cursors = seq_cursors_[slot];
    int step = static_cast<int>(std::min<uint64_t>(epoch_ - seq_epoch_[slot], 1000));
    if (step > 2) cursors.clear();  // the game stopped drawing them
    seq_epoch_[slot] = epoch_;
    std::vector<SeqCursor> next;
    for (SeqCursor c : cursors) {
        const Sequence& sq = sequences_[c.seq];
        int n = static_cast<int>(sq.keys.size());
        auto at = [&](int u) { return sq.loop ? ((u % n) + n) % n : u; };
        auto ok = [&](int u) { return (sq.loop || (u >= 0 && u < n)) && sq.keys[at(u)] == key; };
        int want = c.pos + c.dir * step, found = -1;
        // Expected frame, else the nearest frame drawing this key: the game may
        // hold a sprite a frame more or less than when the sequence was recorded.
        for (int d = 0; d <= 3 && found < 0; ++d)
            for (int u : {want - d * c.dir, want + d * c.dir})
                if (ok(u)) { found = u; break; }
        if (found < 0)  // the animation turned back (the idle loop does): an adjacent block of this key
            for (int d = 1; d <= 8 && found < 0; ++d)
                for (int u : {c.pos - d * c.dir, c.pos + d * c.dir})
                    if (ok(u)) { found = u, c.dir = (u - c.pos) * c.dir > 0 ? c.dir : -c.dir; break; }
        if (found < 0) continue;
        c.pos = at(found);
        next.push_back(c);
    }
    if (next.empty())  // a new animation: the sequences starting with this key, or a loop at any point
        for (int s : by->second) {
            const Sequence& sq = sequences_[s];
            if (sq.keys[0] == key) next.push_back({s, 0, 1});
            else if (sq.loop)
                for (int u = 0; u < static_cast<int>(sq.keys.size()); ++u)
                    if (sq.keys[u] == key) { next.push_back({s, u, 1}); break; }
        }
    cursors = next;
    if (cursors.empty()) return nullptr;
    const SeqCursor& c = cursors.front();
    seq_last_ = c.seq;
    return &sequences_[c.seq].images[c.pos];
}

// This sprite with the palette of a sequence (the same pose drawn for player 2,
// in another costume, flashing): that sequence, recoloured to the current palette.
HdRenderer::Image* HdRenderer::sequence_other_palette(const Context& c, int slot) {
    for (const auto& p : sequence_palettes_) {
        uint64_t k = fnv64(p.data(), p.size(), shape_);
        if (k == key_ || !sequences_by_key_.count(k)) continue;
        if (Image* im = sequence_image(k, slot)) return sequence_recoloured(c, *im, sequences_[seq_last_]);
    }
    return nullptr;
}

HdRenderer::Image* HdRenderer::sequence_recoloured(const Context& c, Image& im, const Sequence& sq) {
    if (!im.loaded) load(im);
    if (im.missing) return nullptr;
    const uint8_t* pal = &c.dram[0x90000];
    uint64_t h = fnv64(pal, 0x100, std::hash<std::string>{}(im.file) ^ 0x5e9u);
    auto it = variants_.find(h);
    if (it != variants_.end()) return &it->second;
    auto rgb = [](const uint8_t* p, int n, int ch) {
        uint16_t v = static_cast<uint16_t>(p[2 * n] | p[2 * n + 1] << 8);
        int c5 = (v >> (5 * ch)) & 31;
        return (c5 << 3) | (c5 >> 2);
    };
    auto t0 = std::chrono::steady_clock::now();
    // No original pixels to say which entry a pixel comes from (an in-between):
    // the entries whose original colour is closest to the HD pixel's colour
    // decide its correction, as in recoloured(). That depends only on the colour,
    // so it is tabulated once per pair of palettes, on a 32x32x32 grid.
    uint64_t lk = fnv64(pal, 0x100, fnv64(sq.palette.data(), sq.palette.size()));
    auto lut_it = seq_luts_.find(lk);
    if (lut_it == seq_luts_.end()) {
        std::vector<int> ents;
        double bc[128][3], dv[128][3];
        for (int n = 0; n < 128; ++n) {
            if (!sq.used[n]) continue;
            ents.push_back(n);
            for (int ch = 0; ch < 3; ++ch) {
                bc[n][ch] = rgb(sq.palette.data(), n, ch);
                dv[n][ch] = rgb(pal, n, ch) - bc[n][ch];
            }
        }
        std::vector<int16_t> lut(32 * 32 * 32 * 3, 0);
        for (int cell = 0; cell < 32 * 32 * 32; ++cell) {
            double c0[3] = {double((cell >> 10) * 8 + 4), double((cell >> 5 & 31) * 8 + 4), double((cell & 31) * 8 + 4)};
            double best[3] = {1e18, 1e18, 1e18};
            int bn[3] = {-1, -1, -1};
            for (int n : ents) {
                double d = 0;
                for (int ch = 0; ch < 3; ++ch) d += (c0[ch] - bc[n][ch]) * (c0[ch] - bc[n][ch]);
                for (int i = 0; i < 3; ++i)
                    if (d < best[i]) {
                        for (int j = 2; j > i; --j) best[j] = best[j - 1], bn[j] = bn[j - 1];
                        best[i] = d, bn[i] = n;
                        break;
                    }
            }
            double d[3] = {0, 0, 0}, wsum = 0;
            for (int i = 0; i < 3; ++i) {
                if (bn[i] < 0) continue;
                double w = 1.0 / (best[i] + 16.0);
                for (int ch = 0; ch < 3; ++ch) d[ch] += w * dv[bn[i]][ch];
                wsum += w;
            }
            if (wsum > 0)
                for (int ch = 0; ch < 3; ++ch) lut[cell * 3 + ch] = static_cast<int16_t>(std::lround(d[ch] / wsum));
        }
        lut_it = seq_luts_.emplace(lk, std::move(lut)).first;
    }
    const std::vector<int16_t>& lut = lut_it->second;
    Image& v = variants_[h];
    v = im;
    for (uint32_t& px : v.argb) {
        if (!(px >> 24)) continue;
        int c0[3] = {int((px >> 16) & 255), int((px >> 8) & 255), int(px & 255)};
        const int16_t* d = &lut[((c0[0] >> 3) << 10 | (c0[1] >> 3) << 5 | c0[2] >> 3) * 3];
        uint32_t out = px & 0xff000000u;
        for (int ch = 0; ch < 3; ++ch) out |= static_cast<uint32_t>(std::clamp(c0[ch] + d[ch], 0, 255)) << (16 - 8 * ch);
        px = out;
    }
    if (std::getenv("KI_HD_TRACE"))
        std::fprintf(stderr, "seq recolour %s %dx%d %.1f ms\n", im.file.c_str(), v.iw, v.ih,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    return &v;
}

void HdRenderer::attach() {
    g_hd = this;
    hooks::sprite = on_before;
    hooks::sprite_after = on_after;
    hooks::panorama = on_panorama;
    hooks::panorama_after = on_panorama_after;
    const char* spans = std::getenv("KI_HD_SPANS");
    if (!spans || std::strcmp(spans, "0") != 0) {  // 4x floors (stages 6-9); KI_HD_SPANS=0: the game's, upscaled
        hooks::span = on_span;
        hooks::span_after = on_span_after;
    }
    hooks::prerendered_setup = on_prerendered_setup_before;
    hooks::prerendered_setup_after = on_prerendered_setup;
    hooks::screen_save_after = on_screen_save;
    hooks::screen_restore_after = on_screen_restore;
    hooks::picture = on_picture;
    hooks::picture_after = on_picture_after;
    hooks::portrait = on_portrait;
    hooks::portrait_after = on_portrait_after;
    hooks::tint = on_tint;
    hooks::tint_after = on_tint_after;
    // Pre-rendered stages (off with KI_HD_PRERENDERED=0); see TECHNICAL_NOTE.
    const char* pre = std::getenv("KI_HD_PRERENDERED");
    if (!pre || std::strcmp(pre, "0") != 0) {
        hooks::prerendered = on_prerendered;
        hooks::prerendered_after = on_prerendered_after;
    }
}

void HdRenderer::detach() {
    hooks::sprite = nullptr;
    hooks::sprite_after = nullptr;
    hooks::panorama = nullptr;
    hooks::panorama_after = nullptr;
    hooks::span = nullptr;
    hooks::span_after = nullptr;
    hooks::prerendered_setup = nullptr;
    hooks::prerendered_setup_after = nullptr;
    hooks::screen_save_after = nullptr;
    hooks::screen_restore_after = nullptr;
    hooks::picture = nullptr;
    hooks::picture_after = nullptr;
    hooks::portrait = nullptr;
    hooks::portrait_after = nullptr;
    hooks::tint = nullptr;
    hooks::tint_after = nullptr;
    hooks::prerendered = nullptr;
    hooks::prerendered_after = nullptr;
    g_hd = nullptr;
}

bool HdRenderer::load(Image& im) {
    // .ki4: "KIHD", u32 width, u32 height, u32 deflate size, zlib data of ARGB8888 pixels (LE)
    im.loaded = true;
    std::ifstream f(im.file, std::ios::binary);
    char magic[4];
    uint32_t hdr[3];
    if (!f.read(magic, 4) || std::memcmp(magic, "KIHD", 4) || !f.read(reinterpret_cast<char*>(hdr), sizeof hdr)) {
        im.missing = true;
        return false;
    }
    std::vector<unsigned char> z(hdr[2]);
    f.read(reinterpret_cast<char*>(z.data()), hdr[2]);
    im.iw = static_cast<int>(hdr[0]);
    im.ih = static_cast<int>(hdr[1]);
    im.argb.resize(static_cast<size_t>(im.iw) * im.ih);
    mz_ulong n = static_cast<mz_ulong>(im.argb.size() * 4);
    if (mz_uncompress(reinterpret_cast<unsigned char*>(im.argb.data()), &n, z.data(), hdr[2]) != MZ_OK) {
        im.missing = true;
        return false;
    }
    return true;
}

bool HdRenderer::load_kix(Image& im) {
    im.kix_loaded = true;
    std::ifstream f(im.kix_file, std::ios::binary);
    char magic[4];
    uint32_t dims[2];
    if (!f.read(magic, 4) || std::memcmp(magic, "KIIX", 4) || !f.read(reinterpret_cast<char*>(dims), sizeof dims))
        return false;
    im.palette.resize(0x100);
    im.entries.resize(static_cast<size_t>(dims[0]) * dims[1]);
    if (!f.read(reinterpret_cast<char*>(im.palette.data()), 0x100) ||
        !f.read(reinterpret_cast<char*>(im.entries.data()), static_cast<std::streamsize>(im.entries.size())) ||
        static_cast<int>(dims[0]) != im.w || static_cast<int>(dims[1]) != im.h) {
        im.entries.clear();
        return false;
    }
    // Transparent pixels take the entry of an opaque neighbour (a few passes),
    // so the colour correction near the edge is the edge's own, not zero:
    // otherwise the original's pixel staircase shows along the outline.
    std::vector<uint8_t> e = im.entries;
    for (int pass = 0; pass < 3; ++pass) {
        std::vector<uint8_t> next = e;
        for (int y = 0; y < im.h; ++y)
            for (int x = 0; x < im.w; ++x) {
                if (e[static_cast<size_t>(y) * im.w + x] != 0xff) continue;
                static const int kN[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (const auto& d : kN) {
                    int nx = x + d[0], ny = y + d[1];
                    if (nx < 0 || ny < 0 || nx >= im.w || ny >= im.h) continue;
                    uint8_t v = e[static_cast<size_t>(ny) * im.w + nx];
                    if (v != 0xff) {
                        next[static_cast<size_t>(y) * im.w + x] = v;
                        break;
                    }
                }
            }
        e.swap(next);
    }
    im.entries = e;
    return true;
}

HdRenderer::Image* HdRenderer::recoloured(const Context& c, Image& base) {
    if (!base.loaded) load(base);
    if (!base.kix_loaded) load_kix(base);
    if (base.missing || base.entries.empty()) return nullptr;
    const uint8_t* pal = &c.dram[0x90000];
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 0x100; ++i) h = (h ^ pal[i]) * 1099511628211ull;
    h ^= std::hash<std::string>{}(base.file);
    auto it = variants_.find(h);
    if (it != variants_.end()) return &it->second;
    // Per palette entry, the colour difference between now and the original;
    // over the image, upscaled bilinearly and added to the HD colours. Inside
    // an area of one entry this is the exact new colour; the detail stays.
    auto rgb = [](const uint8_t* p, int n, int ch) {
        uint16_t v = static_cast<uint16_t>(p[2 * n] | p[2 * n + 1] << 8);
        int c5 = (v >> (5 * ch)) & 31;
        return (c5 << 3) | (c5 >> 2);
    };
    bool same = true;
    for (int n = 0; n < 128 && same; ++n)
        for (int ch = 0; ch < 3; ++ch) same = same && rgb(pal, n, ch) == rgb(base.palette.data(), n, ch);
    Image& v = variants_[h];
    v = base;
    v.entries.clear();
    v.palette.clear();
    if (same) return &v;
    // First a colour transform common to all entries (a stage's lighting, a
    // flash): new = M * old + t, fitted by least squares over the entries the
    // image uses, applied to the HD pixels themselves. What it does not explain
    // (a costume) is added per entry as before.
    unsigned used[128] = {};
    for (uint8_t e : base.entries)
        if (e != 0xff) ++used[e & 0x7f];
    double ata[4][4] = {}, atb[4][3] = {};
    for (int n = 0; n < 128; ++n) {
        if (!used[n]) continue;
        double x[4] = {double(rgb(base.palette.data(), n, 0)), double(rgb(base.palette.data(), n, 1)),
                       double(rgb(base.palette.data(), n, 2)), 1.0};
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) ata[i][j] += used[n] * x[i] * x[j];
            for (int ch = 0; ch < 3; ++ch) atb[i][ch] += used[n] * x[i] * rgb(pal, n, ch);
        }
    }
    double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};  // identity if the fit is singular
    {
        double a[4][7];
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) a[i][j] = ata[i][j] + (i == j ? 1e-3 : 0);  // ridge, for flat images
            for (int ch = 0; ch < 3; ++ch) a[i][4 + ch] = atb[i][ch];
        }
        bool ok = true;
        for (int col = 0; col < 4 && ok; ++col) {
            int piv = col;
            for (int i = col + 1; i < 4; ++i)
                if (std::fabs(a[i][col]) > std::fabs(a[piv][col])) piv = i;
            if (std::fabs(a[piv][col]) < 1e-9) ok = false;
            else {
                for (int j = 0; j < 7; ++j) std::swap(a[col][j], a[piv][j]);
                for (int i = 0; i < 4; ++i)
                    if (i != col) {
                        double f = a[i][col] / a[col][col];
                        for (int j = 0; j < 7; ++j) a[i][j] -= f * a[col][j];
                    }
            }
        }
        if (ok)
            for (int ch = 0; ch < 3; ++ch)
                for (int i = 0; i < 4; ++i) m[ch][i] = a[i][4 + ch] / a[i][i];
    }
    auto apply = [&](int ch, double r, double g, double b) { return m[ch][0] * r + m[ch][1] * g + m[ch][2] * b + m[ch][3]; };
    int delta[128][3];
    for (int n = 0; n < 128; ++n)
        for (int ch = 0; ch < 3; ++ch)
            delta[n][ch] = static_cast<int>(std::lround(
                rgb(pal, n, ch) - apply(ch, rgb(base.palette.data(), n, 0), rgb(base.palette.data(), n, 1),
                                        rgb(base.palette.data(), n, 2))));
    const int w = base.w, ht = base.h;
    // Per HD pixel: of the (up to 4) original pixels around it, the entries
    // whose original colour is closest to the HD pixel's colour decide the
    // correction (weights by colour distance). The correction then follows the
    // HD detail instead of the original pixel grid, which an interpolated
    // correction map would show again when every entry changes (a tinted stage).
    double bc[128][3], dv[128][3];
    for (int n = 0; n < 128; ++n)
        for (int ch = 0; ch < 3; ++ch) {
            bc[n][ch] = rgb(base.palette.data(), n, ch);
            dv[n][ch] = rgb(pal, n, ch) - bc[n][ch];
        }
    (void)delta;
    auto entry = [&](int x, int y) {
        x = std::clamp(x, 0, w - 1), y = std::clamp(y, 0, ht - 1);
        uint8_t e = base.entries[static_cast<size_t>(y) * w + x];
        return e == 0xff ? -1 : e & 0x7f;
    };
    for (int y = 0; y < v.ih; ++y) {
        float fy = (y + 0.5f) * ht / v.ih - 0.5f;
        int y0 = static_cast<int>(std::floor(fy));
        for (int x = 0; x < v.iw; ++x) {
            uint32_t& px = v.argb[static_cast<size_t>(y) * v.iw + x];
            if (!(px >> 24)) continue;
            float fx = (x + 0.5f) * w / v.iw - 0.5f;
            int x0 = static_cast<int>(std::floor(fx));
            double c0[3] = {double((px >> 16) & 255), double((px >> 8) & 255), double(px & 255)};
            double d[3] = {0, 0, 0}, wsum = 0;
            const int es[4] = {entry(x0, y0), entry(x0 + 1, y0), entry(x0, y0 + 1), entry(x0 + 1, y0 + 1)};
            for (int e : es) {
                if (e < 0) continue;
                double dist = 0;
                for (int ch = 0; ch < 3; ++ch) dist += (c0[ch] - bc[e][ch]) * (c0[ch] - bc[e][ch]);
                double wt = std::exp(-dist / (2 * 20.0 * 20.0)) + 1e-6;
                for (int ch = 0; ch < 3; ++ch) d[ch] += wt * dv[e][ch];
                wsum += wt;
            }
            if (wsum <= 0) continue;
            uint32_t out = px & 0xff000000u;
            for (int ch = 0; ch < 3; ++ch) {
                int val = static_cast<int>(std::lround(c0[ch] + d[ch] / wsum));
                out |= static_cast<uint32_t>(std::clamp(val, 0, 255)) << (16 - 8 * ch);
            }
            px = out;
        }
    }
    return &v;
}

void HdRenderer::upscale_pixel(Bank& b, const uint16_t* lo, int x, int y) {
    // Bilinear 4x: subpixel u of pixel x samples x-1/x (u < 2) or x/x+1,
    // with weights in eighths.
    static const int kNear[4] = {-1, -1, 1, 1}, kWfar[4] = {3, 1, 1, 3};
    // The three channels side by side in 16-bit lanes of one integer: the weighted sums stay below 2^16
    // (255 * 64 + 32), so no lane carries into the next and the result is that of each channel alone.
    auto lanes = [](uint16_t p) {
        auto e = [](uint64_t v) { return v << 3 | v >> 2; };
        return e(p & 31) | e((p >> 5) & 31) << 16 | e((p >> 10) & 31) << 32;
    };
    uint64_t nb[3][3];  // [dy+1][dx+1]
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            nb[dy + 1][dx + 1] = lanes(lo[std::clamp(y + dy, 0, 239) * 320 + std::clamp(x + dx, 0, 319)]);
    // Horizontal first, then vertical: the same integer sums as weighting the four neighbours at once.
    uint64_t hz[3][kScale];  // [row dy+1][u4]
    for (int r = 0; r < 3; ++r)
        for (int u4 = 0; u4 < kScale; ++u4)
            hz[r][u4] = nb[r][1] * static_cast<uint64_t>(8 - kWfar[u4]) + nb[r][1 + kNear[u4]] * static_cast<uint64_t>(kWfar[u4]);
    constexpr uint64_t kHalf = 32ull | 32ull << 16 | 32ull << 32;
    for (int v4 = 0; v4 < kScale; ++v4) {
        const int oy = kNear[v4];
        const uint64_t wy = static_cast<uint64_t>(kWfar[v4]);
        uint32_t* row = &b.hd[(y * kScale + v4) * kW + x * kScale];
        for (int u4 = 0; u4 < kScale; ++u4) {
            const uint64_t o = (hz[1][u4] * (8 - wy) + hz[1 + oy][u4] * wy + kHalf) >> 6;
            row[u4] = 0xff000000u | static_cast<uint32_t>(o & 255) << 16 | static_cast<uint32_t>(o >> 16 & 255) << 8 |
                      static_cast<uint32_t>(o >> 32 & 255);
        }
    }
    b.owned[y * 320 + x] = 0;
}

void HdRenderer::sync(const Context& c, uint32_t bank) {
    Bank& b = bank_of(bank);
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[bank]);  // little-endian host
    // A changed pixel's own block, and the blocks of its neighbours, which
    // interpolate towards it (left stale they draw thin outlines where
    // something moved); not neighbours an HD image owns.
    // In two passes over rows, each on several threads: which pixels changed (`changed`, valid only in the
    // rows row_changed marks), then the pixels to upscale again. A row reads its neighbours' `changed` but
    // writes only its own pixels, so the result does not depend on the threads.
    // Called for every floor polygon (some 110 a frame on the sky stage).
    std::vector<uint8_t>& changed = scratch_;
    if (changed.size() != 320 * 240) changed.assign(320 * 240, 0);
    uint8_t row_changed[240];
    parallel_for(240, 30, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            row_changed[y] = 0;
            if (!std::memcmp(lo + y * 320, &b.shadow[y * 320], 640)) continue;  // most rows are unchanged
            row_changed[y] = 1;
            for (int x = 0; x < 320; ++x) {
                const uint16_t v = lo[y * 320 + x];
                uint16_t& s = b.shadow[y * 320 + x];
                changed[y * 320 + x] = v != s;
                s = v;
            }
        }
    });
    int y_first = 240, y_last = -1;
    for (int y = 0; y < 240; ++y)
        if (row_changed[y]) y_first = std::min(y_first, y), y_last = y;
    if (y_last < 0) return;
    const int r0 = std::max(y_first - 1, 0), r1 = std::min(y_last + 1, 239);
    parallel_for(r1 - r0 + 1, 8, [&](int i0, int i1) {
        for (int y = r0 + i0; y < r0 + i1; ++y) {
            const bool up = y > 0 && row_changed[y - 1], mid = row_changed[y], down = y < 239 && row_changed[y + 1];
            if (!up && !mid && !down) continue;
            // Per column: a change in this row or the next or previous (near[x + 1], with a zero either side).
            uint8_t near[322];
            near[0] = near[321] = 0;
            const uint8_t* c_up = &changed[(y - up) * 320];
            const uint8_t* c_mid = &changed[y * 320];
            const uint8_t* c_down = &changed[(y + down) * 320];
            for (int x = 0; x < 320; ++x)
                near[x + 1] = static_cast<uint8_t>((up & c_up[x]) | (mid & c_mid[x]) | (down & c_down[x]));
            for (int x = 0; x < 320; ++x) {
                const int p = y * 320 + x;
                if ((mid && c_mid[x]) || (!b.owned[p] && (near[x] | near[x + 1] | near[x + 2])))
                    upscale_pixel(b, lo, x, y);
            }
        }
    });
}

void HdRenderer::invalidate(const Context& c, uint32_t bank) {
    // A pixel the game redraws with the same value as before would otherwise
    // keep the HD image of the last frame (trails, fragments).
    Bank& b = bank_of(bank);
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    for (const Rect& r : b.hd_rects)
        for (int y = r.y0; y <= r.y1; ++y)
            for (int x = r.x0; x <= r.x1; ++x) b.shadow[y * 320 + x] = static_cast<uint16_t>(~lo[y * 320 + x]);
    b.hd_rects.clear();
}

namespace {
struct DrawCol { int sx0, sx1, wx; };  // HdRenderer::draw(): a target column's source columns and weight
// Rows y_from..y_to - 1 of HdRenderer::draw(). A plain function: its arguments are locals the stores into
// `hd` cannot alias, so the compiler keeps them in registers.
void draw_rows(const uint32_t* src, uint32_t* hd, const DrawCol* col_of, int iw, int ih, int dx0, int dy0, int dh,
               int x_first, int x_last, int y_from, int y_to) {
    constexpr int kW = HdRenderer::kW;
    auto at = [src, iw](int x, int y) { return src[static_cast<size_t>(y) * iw + x]; };
    for (int y = y_from; y < y_to; ++y) {
        int ty = dy0 + y;
        // Source position in 1/256 pixel.
        int fy = std::max(0, ((2 * y + 1) * ih * 128) / dh - 128);
        int sy0 = std::min(ih - 1, fy >> 8), sy1 = std::min(ih - 1, sy0 + 1), wy = fy & 255;
        for (int x = x_first; x <= x_last; ++x) {
            int tx = dx0 + x;
            const DrawCol& col = col_of[x - x_first];
            const int sx0 = col.sx0, sx1 = col.sx1, wx = col.wx;
            uint32_t p00 = at(sx0, sy0), p01 = at(sx1, sy0), p10 = at(sx0, sy1), p11 = at(sx1, sy1);
            const int wt[4] = {(256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy};
            if ((p00 & p01 & p10 & p11) >> 24 == 255) {
                // All four opaque: alpha is 255 throughout, so the un-premultiplied colour below is the weighted
                // sum over 2^16 and covers the target entirely (the same integers, without the divisions).
                uint32_t out = 0xff000000u;
                for (int ch = 0; ch < 3; ++ch) {
                    const int sh = 16 - 8 * ch;
                    out |= (((p00 >> sh) & 255) * wt[0] + ((p01 >> sh) & 255) * wt[1] + ((p10 >> sh) & 255) * wt[2] +
                            ((p11 >> sh) & 255) * wt[3]) >> 16 << sh;
                }
                hd[static_cast<size_t>(ty) * kW + tx] = out;
                continue;
            }
            // Premultiplied by alpha, so transparent neighbours do not darken the edge.
            uint32_t acc[4] = {0, 0, 0, 0};
            const uint32_t px[4] = {p00, p01, p10, p11};
            for (int k = 0; k < 4; ++k) {
                uint32_t a = px[k] >> 24;
                acc[3] += a * wt[k];
                for (int ch = 0; ch < 3; ++ch) acc[ch] += ((px[k] >> (16 - 8 * ch)) & 255) * a * wt[k];
            }
            unsigned a = acc[3] >> 16;
            if (!a) continue;
            uint32_t& d = hd[static_cast<size_t>(ty) * kW + tx];
            uint32_t out = 0xff000000u;
            for (int ch = 0; ch < 3; ++ch) {
                unsigned sc = static_cast<unsigned>(acc[ch] / acc[3]);  // un-premultiplied colour
                unsigned dc = (d >> (16 - 8 * ch)) & 255;
                out |= ((sc * a + dc * (255 - a)) / 255) << (16 - 8 * ch);
            }
            d = out;
        }
    }
}
}  // namespace

void HdRenderer::draw(Bank& b, const Image& im, int x0, int y0, int x1, int y1, bool mirror) {
    b.hd_rects.push_back({std::clamp(x0, 0, 319), std::clamp(y0, 0, 239), std::clamp(x1, 0, 319), std::clamp(y1, 0, 239)});
    if (b.hd_rects.back().x0 > b.hd_rects.back().x1 || b.hd_rects.back().y0 > b.hd_rects.back().y1) b.hd_rects.pop_back();
    // Maps the HD image onto original pixels x0..x1, y0..y1 (inclusive),
    // bilinearly: the game often draws fighters enlarged (the camera zooms in).
    int dx0 = x0 * kScale, dy0 = y0 * kScale, dw = (x1 - x0 + 1) * kScale, dh = (y1 - y0 + 1) * kScale;
    const int iw = im.iw, ih = im.ih;
    // The source columns of each target column, once per sprite instead of once per pixel.
    const int x_first = std::max(0, -dx0), x_last = std::min(dw - 1, kW - 1 - dx0);
    if (x_first > x_last) return;
    static std::vector<DrawCol> cols;
    cols.resize(static_cast<size_t>(x_last - x_first + 1));
    for (int x = x_first; x <= x_last; ++x) {
        int fx = std::max(0, ((2 * x + 1) * iw * 128) / dw - 128);
        int sx0 = std::min(iw - 1, fx >> 8), sx1 = std::min(iw - 1, sx0 + 1);
        if (mirror) sx0 = iw - 1 - sx0, sx1 = iw - 1 - sx1;
        cols[x - x_first] = {sx0, sx1, fx & 255};
    }
    const DrawCol* col_of = cols.data();
    // Rows on several threads: each writes only its own row of the HD picture.
    const int y_first = std::max(0, -dy0), y_last = std::min(dh - 1, kH - 1 - dy0);
    if (y_first > y_last) return;
    const uint32_t* const src = im.argb.data();
    uint32_t* const hd = b.hd.data();
    parallel_for(y_last - y_first + 1, std::max(4, 16384 / (x_last - x_first + 1)), [&](int i0, int i1) {
        draw_rows(src, hd, col_of, iw, ih, dx0, dy0, dh, x_first, x_last, y_first + i0, y_first + i1);
    });
}

void HdRenderer::on_before(Context& c) {
    HdRenderer& r = *g_hd;
    r.bank_ = (c.dram[0x86200] & 1) ? 0x58000 : 0x30000;  // the blitter's target (0x88010900)
    // The first sprite of a new frame in this bank (also when the game keeps
    // drawing into the same one, as on the title screen): what HD images
    // covered before is upscaled again from the game's pixels.
    if (r.bank_ != r.last_bank_ || r.epoch_ != r.last_epoch_) {
        r.invalidate(c, r.bank_);
        r.last_bank_ = r.bank_;
        r.last_epoch_ = r.epoch_;
    }
    r.sync(c, r.bank_);
    // The other one too: the footprint is then looked for in both, as on some
    // stages the call does not draw where 0x88086200 says at this point.
    r.sync(c, r.bank_ == 0x30000 ? 0x58000 : 0x30000);
    r.flush_floor(c, 0), r.flush_floor(c, 1);  // after the sync: the sky it stands against is up to date
    r.key_ = sprite_key(c);
    r.shape_ = sprite_shape_key(c);
    r.header_ = lo32(c.r[3]);
    r.s7_ = static_cast<int32_t>(lo32(c.r[23]));
    r.t8_ = static_cast<int32_t>(lo32(c.r[24]));
    r.t1_ = static_cast<int32_t>(lo32(c.r[9]));
    r.t3_ = static_cast<int32_t>(lo32(c.r[11]));
    r.t4_ = static_cast<int32_t>(lo32(c.r[12]));
    r.mode_ = static_cast<int32_t>(lo32(c.r[22]));
    r.a0_ = static_cast<int32_t>(lo32(c.r[4]));
}

void HdRenderer::on_after(Context& c) {
    HdRenderer& r = *g_hd;
    if (r.mode_ == 48) {  // shadows are drawn normally; picked up by the next sync
        // ... unless the fighter is a 3D model, which casts its own: the pixels
        // of this one are taken as synced, so the floor stays as it was.
        const int who = r.header_ >= 0x880b1400u && r.header_ < 0x88331000u ? 0 : 1;
        r.ground_y_[who] = r.t8_ / 256.0;
        bool as_model = r.model_ && r.model_->on && r.model_->recent(who, r.epoch_);
        for (Model3d* m : r.more_models_) as_model = as_model || (r.model_ && r.model_->on && m->recent(who, r.epoch_));
        if (as_model) {
            for (uint32_t bank : {0x30000u, 0x58000u}) {
                Bank& sb = r.bank_of(bank);
                const uint16_t* fb = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
                for (int i = 0; i < 320 * 240; ++i)
                    if (fb[i] != sb.shadow[i]) sb.shadow[i] = fb[i];
            }
        }
        static const bool shadow_trace = std::getenv("KI_HD_SHADOW_TRACE") != nullptr;
        if (shadow_trace)
            std::fprintf(stderr, "shadow: frame %llu header %08x X %.1f Y %.1f sx %.3f sy %.3f t4 %d a0 %d\n", static_cast<unsigned long long>(r.epoch_), r.header_, r.s7_ / 256.0, r.t8_ / 256.0,
                         r.t1_ / 4096.0, r.t3_ / 4096.0, r.t4_, r.a0_);
        return;
    }
    auto it = r.pack_.find(r.key_);
    Image* found = nullptr;
    int slot = r.header_ >= 0x880b1400u && r.header_ < 0x88331000u ? 0 : 1;
    // A 3D model takes the sprite over; only its placement is used below.
    Model3d* fighter = r.model_;  // the model that has this sprite, if any
    int pose_index = r.model_ && r.model_->on ? r.model_->find(r.shape_) : -1;
    if (r.model_ && r.model_->on)
        for (size_t i = 0; pose_index < 0 && i < r.more_models_.size(); ++i)
            if ((pose_index = r.more_models_[i]->find(r.shape_)) >= 0) fighter = r.more_models_[i], fighter->interpolate = r.model_->interpolate;
    const Model3d::Pose* pose = pose_index >= 0 ? &fighter->pose(pose_index) : nullptr;
    Image pose_im;
    if (pose) {
        pose_im.ox = pose->ox, pose_im.oy = pose->oy, pose_im.w = pose->w, pose_im.h = pose->h;
        pose_im.loaded = true;
        found = &pose_im;
    } else if (Image* seq = r.sequence_image(r.key_, slot)) {
        found = seq;
        ++r.hits_sequence_;
    } else if (Image* alt = r.mode_ == 0 ? r.sequence_other_palette(c, slot) : nullptr) {
        found = alt;
        ++r.hits_sequence_;
    } else if (it != r.pack_.end()) {
        found = &it->second;
        ++r.hits_exact_;
    } else if (r.mode_ == 0) {  // another palette (costume, flash, lighting): recolour the shape's image
        auto sh = r.shapes_.find(r.shape_);
        if (sh != r.shapes_.end()) found = r.recoloured(c, sh->second);
        if (found) ++r.hits_shape_;
    }
    if (!found) {
        ++r.misses_[static_cast<uint64_t>(r.header_) << 32 | static_cast<uint32_t>(r.mode_)];
        RecentMiss m{r.header_, r.mode_, r.key_, r.shape_, {}};
        std::memcpy(m.palette, &c.dram[0x90000], 0x100);
        if (r.recent_.size() >= 200) r.recent_.erase(r.recent_.begin());
        r.recent_.push_back(m);
        return;
    }
    Image& im = *found;
    if (!im.loaded) r.load(im);
    static const bool trace = std::getenv("KI_HD_TRACE") != nullptr;
    if (trace)
        std::fprintf(stderr, "hd draw: frame %llu header %08x mode %d scale %d/%d %s image %s %dx%d (original %dx%d)\n", static_cast<unsigned long long>(r.epoch_), r.header_, r.mode_,
                     r.t1_, r.t3_, it != r.pack_.end() ? "exact" : "shape", im.file.c_str(), im.iw, im.ih, im.w, im.h);
    if (im.missing) return;
    // Where the whole sprite goes (it may be clipped): see TECHNICAL_NOTE "Sprite blitter".
    double sx = r.t1_ / 4096.0, sy = r.t3_ / 4096.0, X = r.s7_ / 256.0, Y = r.t8_ / 256.0;
    bool mirror = r.t4_ < 0;
    double left = mirror ? X - (im.ox + 1) * sx + 1 - im.w * sx : X + (im.ox + 1) * sx - 1;
    double top = Y + im.oy * sy;
    int x0 = static_cast<int>(std::lround(left)), y0 = static_cast<int>(std::lround(top));
    int x1 = x0 + static_cast<int>(std::lround(im.w * sx)) - 1, y1 = y0 + static_cast<int>(std::lround(im.h * sy)) - 1;
    // The pixels this call changed (everything else was synced just before it),
    // looked for around the predicted rectangle.
    static const int kSearch = std::getenv("KI_HD_SEARCH") ? std::atoi(std::getenv("KI_HD_SEARCH")) : 4;
    int fx0 = 320, fy0 = 240, fx1 = -1, fy1 = -1;
    for (uint32_t bank : {r.bank_, r.bank_ == 0x30000 ? 0x58000u : 0x30000u}) {
        const Bank& bb = r.bank_of(bank);
        const uint16_t* fb = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
        for (int y = std::max(0, y0 - kSearch); y <= std::min(239, y1 + kSearch); ++y)
            for (int x = std::max(0, x0 - kSearch); x <= std::min(319, x1 + kSearch); ++x)
                if (fb[y * 320 + x] != bb.shadow[y * 320 + x]) {
                    fx0 = std::min(fx0, x), fy0 = std::min(fy0, y), fx1 = std::max(fx1, x), fy1 = std::max(fy1, y);
                }
        if (fx1 >= 0) {
            r.bank_ = bank;
            break;
        }
    }
    Bank& b = r.bank_of(r.bank_);
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[r.bank_]);
    if (trace && fx1 >= 0)
        std::fprintf(stderr, "  footprint %d,%d-%d,%d predicted %d,%d-%d,%d a0 %d anchor %.1f,%.1f\n", fx0, fy0, fx1, fy1, x0, y0, x1, y1, r.a0_, X, Y);
    if (fx1 < 0) {
        if (trace)
            std::fprintf(stderr, "  no footprint: header %08x predicted %d,%d-%d,%d bank %05x (blitter target bit %d)\n", r.header_,
                         x0, y0, x1, y1, r.bank_, c.dram[0x86200] & 1);
        return;
    }
    // Unclipped: the footprint itself is exact.
    bool clipped = fx0 == 0 || fy0 == 0 || fx1 == 319 || fy1 == 239;
    if (!clipped && std::abs((fx1 - fx0) - (x1 - x0)) <= 2 && std::abs((fy1 - fy0) - (y1 - y0)) <= 2)
        x0 = fx0, y0 = fy0, x1 = fx1, y1 = fy1;
    // Effects give light: sprites of the shared effects (sparks, blasts:
    // headers 0x88090000-0x880a1000; the HUD's start at 0x880a1000), and
    // sprites of a fighter drawn as a model that are not one of its poses (its
    // projectiles; fighters' data lies below the stage file at 0x885b1000),
    // below the HUD. The light is measured on the pixels this call drew, in
    // the palette it used: dim or strongly coloured ones (dust, blood) give none.
    if (!pose && scene_light().dynamic && scene_light().fx && fy1 > 28) {
        const bool shared_fx = r.header_ >= 0x88090000u && r.header_ < 0x880a1000u;
        bool own_fx = false;
        if (!shared_fx && r.header_ >= 0x880b1400u && r.header_ < 0x885b1000u && r.model_ && r.model_->on) {
            own_fx = r.model_->recent(slot, r.epoch_);
            for (Model3d* m : r.more_models_) own_fx = own_fx || m->recent(slot, r.epoch_);
        }
        if (shared_fx || own_fx) r.effect_light(lo, b.shadow.data(), fx0, fy0, fx1, fy1, shared_fx ? -1 : slot);
    }
    // The pixels the call drew are taken as synced without being upscaled:
    // under the HD image, and around its soft edge, stays what was there
    // before the sprite, not the original sprite enlarged.
    for (int y = fy0; y <= fy1; ++y) {
        std::memcpy(&b.shadow[y * 320 + fx0], lo + y * 320 + fx0, (fx1 - fx0 + 1) * 2);
        std::memset(&b.owned[y * 320 + fx0], 1, fx1 - fx0 + 1);
    }
    if (pose) {
        // The floor it stands on: the level of its last shadow, and on the
        // stages with a polygon floor (6-9) where that floor is on screen.
        Model3d::Floor floor;
        const int bi = r.bank_ == 0x58000 ? 1 : 0;
        floor.ground_y = std::isnan(r.ground_y_[slot]) ? Y : r.ground_y_[slot];
        floor.shadow = 0.5f;
        if (r.floor_epoch_[bi] == r.epoch_) {
            floor.mask = r.floor_mask_[bi].data(), floor.mask_w = 320, floor.mask_h = 240;
            floor.reflect = r.floor_tiles_epoch_ + 1 >= r.epoch_ ? 0.45f : r.stage3d_epoch_ + 1 >= r.epoch_ ? 0.35f : 0.0f;  // glossy: the sky stage's tiles, a 3D stage's floor
        }
        static const char* refl = std::getenv("KI_MODEL3D_REFLECT");
        if (refl && floor.mask) floor.reflect = static_cast<float>(std::atof(refl));
        if (r.light_epoch_ != r.epoch_) r.light_epoch_ = r.epoch_, r.light_frame(b);  // before the first fighter: the picture is the stage alone
        r.publish_lights();
        Model3d::Rect m = fighter->draw(b.hd.data(), kW, kH, kScale, pose_index, slot, r.epoch_, X, Y, sx, sy, mirror, &floor);
        if (m.x1 >= m.x0) b.hd_rects.push_back({m.x0 / kScale, m.y0 / kScale, std::min(319, m.x1 / kScale), std::min(239, m.y1 / kScale)});
    } else {
        r.draw(b, im, x0, y0, x1, y1, mirror);
    }
    ++r.hd_drawn_;
    if (const char* snap = std::getenv("KI_HD_SNAP")) {  // debug: the HD copy right after this header's draw
        static int n = 0;
        if (std::strtoul(snap, nullptr, 16) == r.header_ && n < 40) {
            char name[64];
            std::snprintf(name, sizeof name, "hd_snap_%02d.ppm", n++);
            if (FILE* f = std::fopen(name, "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
                for (uint32_t px : b.hd) {
                    uint8_t rgb[3] = {uint8_t(px >> 16), uint8_t(px >> 8), uint8_t(px)};
                    std::fwrite(rgb, 1, 3, f);
                }
                std::fclose(f);
            }
            std::fprintf(stderr, "snap %d: header %08x rect %d,%d-%d,%d footprint %d,%d-%d,%d bank %05x\n", n - 1, r.header_, x0, y0,
                         x1, y1, fx0, fy0, fx1, fy1, r.bank_);
        }
    }
}

namespace {
const float* srgb_to_linear() {
    static float t[256];
    static bool done = false;
    if (!done) {
        for (int i = 0; i < 256; ++i) t[i] = std::pow(i / 255.0f, 2.2f);
        done = true;
    }
    return t;
}
uint8_t linear_to_srgb(float v) {  // 4096-step table
    static uint8_t t[4097];
    static bool done = false;
    if (!done) {
        for (int i = 0; i <= 4096; ++i) t[i] = static_cast<uint8_t>(std::lround(std::pow(i / 4096.0f, 1 / 2.2f) * 255));
        done = true;
    }
    return t[static_cast<int>(std::clamp(v, 0.0f, 1.0f) * 4096.0f)];
}
float lum(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }
// A colour's hue at luminance 1, its saturation scaled by `sat` and kept within reason.
void chroma(const float* c, float sat, float* out) {
    float l = std::max(lum(c), 1e-4f);
    for (int k = 0; k < 3; ++k) out[k] = std::clamp(1.0f + (c[k] / l - 1.0f) * sat, 0.15f, 2.2f);
    float l2 = lum(out);
    for (int k = 0; k < 3; ++k) out[k] /= l2;
}
float smooth01(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
}  // namespace

// Once per frame, before the first fighter is drawn: the lights of the picture
// as it is (the stage alone), the effect lights decayed, and the floor lit by them.
void HdRenderer::light_frame(Bank& b) {
    SceneLight& sl = scene_light();
    // Effect lights fade fast: about a third is left after 3 frames.
    const uint64_t steps = fx_epoch_ ? std::min<uint64_t>(epoch_ - fx_epoch_, 30) : 1;
    fx_epoch_ = epoch_;
    for (FxLight& f : fx_) f.k *= std::pow(0.70f, static_cast<float>(steps));
    fx_.erase(std::remove_if(fx_.begin(), fx_.end(), [](const FxLight& f) { return f.k < 0.04f; }), fx_.end());
    // Sprites of a fighter of the last frames: projectiles if its model was
    // drawn in the same frame; if not, the sprite was the fighter itself (a
    // pose the model does not have, a flash) and gives no light.
    for (const Pending& p : pending_) {
        bool drawn = model_ && model_->last_drawn(p.slot) == p.epoch;
        for (Model3d* m : more_models_) drawn = drawn || m->last_drawn(p.slot) == p.epoch;
        if (drawn && epoch_ - p.epoch <= 2) add_fx(p.light);
        else if (light_trace) std::fprintf(stderr, "light: frame %llu fighter %d sprite at %.0f,%.0f dropped (no model drawn)\n", static_cast<unsigned long long>(p.epoch), p.slot, p.light.x, p.light.y);
    }
    pending_.clear();
    fire_[3] = 0;
    if (!sl.dynamic) return;
    // The stage's fire (3D stages with a fire line), flickering gently.
    float fp[4], fc[3];
    if (model_ && stage3d_epoch_ == epoch_ && model_->stage_fire(fp, fc)) {
        const float t = static_cast<float>(epoch_);
        const float flicker = 0.86f + 0.07f * std::sin(t * 0.37f) + 0.05f * std::sin(t * 1.13f + 1.7f) + 0.03f * std::sin(t * 2.71f + 0.4f);
        for (int k = 0; k < 4; ++k) fire_[k] = fp[k];
        for (int k = 0; k < 3; ++k) fire_[4 + k] = fc[k] * flicker;
    }
    // The picture, rows below the HUD, reduced to kEnvW x kEnvH (3 x 3 samples per cell).
    constexpr int EW = SceneLight::kEnvW, EH = SceneLight::kEnvH, kTop = 30 * kScale;
    const float* lin = srgb_to_linear();
    const bool first = env_lin_.size() != static_cast<size_t>(EW * EH * 3);
    if (first) env_lin_.assign(EW * EH * 3, 0.0f);
    const float follow = first ? 1.0f : 0.25f;  // smoothed: the camera pans, sprites come and go
    for (int j = 0; j < EH; ++j)
        for (int i = 0; i < EW; ++i) {
            float acc[3] = {0, 0, 0};
            for (int sy = 0; sy < 3; ++sy)
                for (int sx = 0; sx < 3; ++sx) {
                    const int x = (i * 3 + sx) * kW / (EW * 3) + kW / (EW * 6), y = kTop + ((j * 3 + sy) * (kH - kTop)) / (EH * 3) + (kH - kTop) / (EH * 6);
                    const uint32_t p = b.hd[static_cast<size_t>(std::min(y, kH - 1)) * kW + std::min(x, kW - 1)];
                    acc[0] += lin[(p >> 16) & 255], acc[1] += lin[(p >> 8) & 255], acc[2] += lin[p & 255];
                }
            float* e = &env_lin_[(static_cast<size_t>(j) * EW + i) * 3];
            for (int k = 0; k < 3; ++k) e[k] += (acc[k] / 9.0f - e[k]) * follow;
        }
    sl.env.resize(static_cast<size_t>(EW) * EH * 4);
    // L1 harmonics: the picture spread over the half of the sphere behind the
    // fighters (across: -90..90 degrees, rows: up to down), the half in front
    // the same mirrored at 60%. irradiance / pi = mean(L) + 2 mean(L w) . n.
    double m0[3] = {}, m1[3][3] = {}, wsum = 0;
    double bright[3] = {}, bw = 0, bx = 0, side[3][4] = {};  // side: left, right, floor (rgb, weight)
    for (int j = 0; j < EH; ++j) {
        const float th = (0.5f - (j + 0.5f) / EH) * 0.9f * 3.14159265f, ct = std::cos(th), st = std::sin(th);
        for (int i = 0; i < EW; ++i) {
            const float ph = ((i + 0.5f) / EW - 0.5f) * 3.14159265f;
            const float w[3] = {ct * std::sin(ph), ct * std::cos(ph), st};
            const float* e = &env_lin_[(static_cast<size_t>(j) * EW + i) * 3];
            for (int k = 0; k < 3; ++k) {
                // back half (weight ct) plus front half (0.6, y mirrored)
                m0[k] += ct * e[k] * 1.6;
                m1[k][0] += ct * e[k] * w[0] * 1.6, m1[k][1] += ct * e[k] * w[1] * 0.4, m1[k][2] += ct * e[k] * w[2] * 1.6;
            }
            wsum += 2 * ct;
            const double l = lum(e), bwt = l * l * l * l;
            for (int k = 0; k < 3; ++k) bright[k] += bwt * e[k];
            bw += bwt, bx += bwt * (i + 0.5) / EW;
            const int s = j >= EH * 2 / 3 ? 2 : i < EW / 3 ? 0 : i >= EW * 2 / 3 ? 1 : -1;
            if (s >= 0) {
                for (int k = 0; k < 3; ++k) side[s][k] += e[k];
                side[s][3] += 1;
            }
            uint8_t* o = &sl.env[(static_cast<size_t>(j) * EW + i) * 4];
            for (int k = 0; k < 3; ++k) o[k] = static_cast<uint8_t>(std::lround(std::pow(std::clamp(e[k], 0.0f, 1.0f), 1 / 2.2f) * 255));
            o[3] = 255;
        }
    }
    ++sl.env_version;
    const float* mix = model_ ? model_->light_mix() : nullptr;
    const float take = sl.tune[0] * (mix ? mix[0] : 1.0f), amb = sl.tune[1] * (mix ? mix[1] : 1.0f);
    float mean[3];
    for (int k = 0; k < 3; ++k) {
        mean[k] = static_cast<float>(m0[k] / wsum);
        sl.sh[0][k] = mean[k] * amb;
        for (int a = 0; a < 3; ++a) sl.sh[1 + a][k] = static_cast<float>(2.0 * m1[k][a] / wsum) * amb;
    }
    // Brighter stages light the fighters more, darker ones less, within limits.
    const float expo = std::clamp(std::pow(std::max(lum(mean), 1e-4f) / 0.08f, 0.3f), 0.75f, 1.25f) * sl.tune[2];
    auto colour = [&](const float* base, const double* src, float strength, float* out) {
        float c[3] = {static_cast<float>(src[0]), static_cast<float>(src[1]), static_cast<float>(src[2])}, h[3];
        chroma(c, 0.8f, h);
        for (int k = 0; k < 3; ++k) out[k] = (base[k] + (h[k] - base[k]) * take) * strength * expo;
    };
    auto set_dir = [&](int n, float x, float y, float z) {
        const float l = std::sqrt(x * x + y * y + z * z);
        sl.dir[n][0] = x / l, sl.dir[n][1] = y / l, sl.dir[n][2] = z / l;
    };
    // Key: from the front, above, on the side where the picture is brightest.
    const float kx = bw > 0 ? static_cast<float>(bx / bw) : 0.3f, key_x = -0.45f + ((kx - 0.5f) * 1.6f + 0.45f) * 0.6f;
    set_dir(0, key_x, -0.60f, 0.66f);
    set_dir(1, key_x < 0 ? 0.75f : -0.75f, -0.60f, 0.10f);  // fill: the other side, low
    set_dir(2, -0.62f, 0.66f, 0.42f), set_dir(3, 0.70f, 0.62f, 0.35f);
    static const float kKey[3] = {1.00f, 0.95f, 0.88f}, kFill[3] = {0.70f, 0.82f, 1.00f}, kRimL[3] = {0.45f, 0.65f, 1.00f}, kRimR[3] = {1.00f, 0.60f, 0.35f};
    double avg_side[3][3];
    float side_l[3];
    for (int s = 0; s < 3; ++s) {
        for (int k = 0; k < 3; ++k) avg_side[s][k] = side[s][3] > 0 ? side[s][k] / side[s][3] : mean[k];
        const float c[3] = {static_cast<float>(avg_side[s][0]), static_cast<float>(avg_side[s][1]), static_cast<float>(avg_side[s][2])};
        side_l[s] = std::clamp(std::sqrt(lum(c) / std::max(lum(mean), 1e-4f)), 0.6f, 1.5f);
    }
    double bc[3] = {bw > 0 ? bright[0] / bw : mean[0], bw > 0 ? bright[1] / bw : mean[1], bw > 0 ? bright[2] / bw : mean[2]};
    colour(kKey, bc, 3.2f, sl.col[0]);
    colour(kFill, avg_side[2], 0.7f, sl.col[1]);
    colour(kRimL, avg_side[0], 3.0f * side_l[0], sl.col[2]);
    colour(kRimR, avg_side[1], 2.2f * side_l[1], sl.col[3]);
    sl.valid = true;
    if (light_trace && epoch_ % 60 == 0 && fire_[3] > 0) std::fprintf(stderr, "stage fire: at %.0f,%.0f depth %.0f reach %.0f\n", fire_[0], fire_[1], fire_[2], fire_[3]);
    if (light_trace && epoch_ % 60 == 0)
        std::fprintf(stderr, "scene light: frame %llu mean %.3f %.3f %.3f expo %.2f key x %.2f col %.2f %.2f %.2f fill %.2f %.2f %.2f rims %.2f %.2f %.2f / %.2f %.2f %.2f sh1 %.3f %.3f %.3f\n",
                     static_cast<unsigned long long>(epoch_), mean[0], mean[1], mean[2], expo, key_x, sl.col[0][0], sl.col[0][1], sl.col[0][2], sl.col[1][0], sl.col[1][1], sl.col[1][2],
                     sl.col[2][0], sl.col[2][1], sl.col[2][2], sl.col[3][0], sl.col[3][1], sl.col[3][2], sl.sh[1][0], sl.sh[2][0], sl.sh[3][0]);
    // The floor (3D stages) lit by the effects and the fire: under each light, a
    // pool flattened by the view, brighter the lower the light.
    if (stage3d_epoch_ != epoch_ || !sl.fx || fx_.empty()) return;
    const int bi = &b == &banks_[1] ? 1 : 0;
    const std::vector<uint8_t>& mask = floor_mask_[bi];
    if (mask.size() != 320 * 240) return;
    for (const FxLight& f : fx_) {
        const float ground = std::isnan(ground_y_[0]) ? 215.0f : static_cast<float>(ground_y_[0]);
        const float height = std::max(ground - f.y, 0.0f), rx = f.reach * 1.6f, ry = f.reach * 0.45f;
        const float k0 = f.k * 1.0f / (1.0f + height * height / (f.reach * f.reach));
        if (k0 < 0.03f) continue;
        const int x0 = std::max(0, static_cast<int>((f.x - rx) * kScale)), x1 = std::min(kW - 1, static_cast<int>((f.x + rx) * kScale));
        const int y0 = std::max(0, static_cast<int>((ground - ry) * kScale)), y1 = std::min(kH - 1, static_cast<int>((ground + ry) * kScale));
        for (int y = y0; y <= y1; ++y) {
            if (!mask[(y / kScale) * 320 + std::min(319, x0 / kScale)] && !mask[(y / kScale) * 320 + std::min(319, x1 / kScale)]) continue;
            const float dy = (y / static_cast<float>(kScale) - ground) / ry;
            uint32_t* row = &b.hd[static_cast<size_t>(y) * kW];
            for (int x = x0; x <= x1; ++x) {
                const float dx = (x / static_cast<float>(kScale) - f.x) / rx, d2 = dx * dx + dy * dy;
                if (d2 >= 1.0f || !mask[(y / kScale) * 320 + x / kScale]) continue;
                const float a = k0 * (1.0f - d2) * (1.0f - d2);
                uint32_t p = row[x], out = 0xff000000u;
                for (int ch = 0; ch < 3; ++ch) {
                    const float lc = ch == 0 ? f.r : ch == 1 ? f.g : f.b;
                    const float v = lin[(p >> (16 - 8 * ch)) & 255];
                    const float nv = v * (1.0f + a * lc * (2.0f - 1.8f * v)) + a * lc * 0.02f;  // less on what is already bright (snow)
                    out |= static_cast<uint32_t>(linear_to_srgb(nv)) << (16 - 8 * ch);
                }
                row[x] = out;
            }
        }
    }
}

// A sprite of an effect was drawn at x0..x1, y0..y1 (game pixels): its glow
// becomes a point light, or feeds the one already there.
void HdRenderer::effect_light(const uint16_t* lo, const uint16_t* before, int x0, int y0, int x1, int y1, int owner) {
    // Light comes from bright pixels with a pale core (sparks, fire, plasma,
    // ice): blood and other strongly coloured splashes, bright as they may be,
    // have none. Its colour is that of the coloured glow round the cores.
    const float* lin = srgb_to_linear();
    double c[3] = {}, cw = 0, w = 0, cx = 0, cy = 0;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const uint16_t v = lo[y * 320 + x];
            if (v == before[y * 320 + x]) continue;  // not drawn by this call
            const uint32_t p = argb_of(v);
            const int mx = std::max({(p >> 16) & 255, (p >> 8) & 255, p & 255}), mn = std::min({(p >> 16) & 255, (p >> 8) & 255, p & 255});
            const float b = smooth01(0.45f, 0.90f, mx / 255.0f);
            if (b <= 0) continue;
            const float g = b * smooth01(0.70f, 0.95f, mx / 255.0f) * smooth01(0.40f, 0.70f, mn / static_cast<float>(mx));
            const float cb = b * (1.25f - mn / static_cast<float>(mx));
            c[0] += cb * lin[(p >> 16) & 255], c[1] += cb * lin[(p >> 8) & 255], c[2] += cb * lin[p & 255], cw += cb;
            w += g, cx += g * x, cy += g * y;
        }
    const float area = static_cast<float>(w);
    if (area < 12) {  // blood drops and small debris
        if (light_trace && area > 0) std::fprintf(stderr, "light: frame %llu header %08x too dim (area %.1f)\n", static_cast<unsigned long long>(epoch_), header_, area);
        return;
    }
    const float size = std::sqrt(area);
    const float k = std::min(size / 5.0f, 2.6f);
    // Its hue, more saturated than the average (the cores are near white), at most 1.
    const float avg[3] = {static_cast<float>(c[0] / cw), static_cast<float>(c[1] / cw), static_cast<float>(c[2] / cw)};
    float col[3];
    chroma(avg, 1.6f, col);
    const float mx = std::max({col[0], col[1], col[2], 1e-4f});
    for (float& v : col) v /= mx;
    FxLight n{static_cast<float>(cx / w) + 0.5f, static_cast<float>(cy / w) + 0.5f, -14.0f, std::min(40.0f + 2.0f * size, 120.0f), col[0], col[1], col[2], k};
    if (light_trace)
        std::fprintf(stderr, "light: frame %llu header %08x at %.0f,%.0f area %.0f k %.2f colour %.2f %.2f %.2f\n", static_cast<unsigned long long>(epoch_), header_, n.x, n.y, area, k, col[0],
                     col[1], col[2]);
    if (owner >= 0) {  // a fighter's own sprite: a projectile only if the fighter was drawn as a model in this frame too (light_frame decides)
        pending_.push_back({n, owner, epoch_});
        return;
    }
    add_fx(n);
}

void HdRenderer::add_fx(const FxLight& n) {
    for (FxLight& f : fx_)
        if (std::fabs(f.x - n.x) < 28 && std::fabs(f.y - n.y) < 28) {  // the same effect moving, or its next frame
            if (n.k >= f.k * 0.5f) f.x = n.x, f.y = n.y, f.reach = std::max(n.reach, f.reach * 0.9f), f.r = n.r, f.g = n.g, f.b = n.b;
            f.k = std::max(f.k, n.k);
            return;
        }
    if (fx_.size() >= SceneLight::kPoints - 1) {  // one place is kept for the fire
        auto weakest = std::min_element(fx_.begin(), fx_.end(), [](const FxLight& a, const FxLight& b) { return a.k < b.k; });
        if (weakest->k >= n.k) return;
        *weakest = n;
        return;
    }
    fx_.push_back(n);
}

void HdRenderer::publish_lights() {
    SceneLight& sl = scene_light();
    sl.points = 0;
    const float gain = sl.tune[3];
    for (const FxLight& f : fx_)
        if (sl.points < SceneLight::kPoints) sl.point[sl.points++] = {f.x, f.y, f.z, f.reach, f.r * f.k * gain, f.g * f.k * gain, f.b * f.k * gain};
    if (fire_[3] > 0 && sl.points < SceneLight::kPoints) sl.point[sl.points++] = {fire_[0], fire_[1], fire_[2], fire_[3], fire_[4], fire_[5], fire_[6]};
}

void HdRenderer::dump_recent_misses(FILE* f) {
    std::fprintf(f, "pack: %zu keys, %zu shapes\n", pack_.size(), shapes_.size());
    for (const RecentMiss& m : recent_) {
        std::fprintf(f, "header %08x mode %d key %016llx shape %016llx%s palette ", m.header, m.mode,
                     static_cast<unsigned long long>(m.key), static_cast<unsigned long long>(m.shape),
                     shapes_.count(m.shape) ? " (shape known)" : "");
        for (uint8_t b : m.palette) std::fprintf(f, "%02x", b);
        std::fprintf(f, "\n");
    }
    recent_.clear();
}

void HdRenderer::print_misses(FILE* f) const {
    std::vector<std::pair<uint64_t, unsigned>> v(misses_.begin(), misses_.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::fprintf(f, "HD misses (%zu header/mode pairs): header mode calls\n", v.size());
    for (const auto& [k, n] : v)
        std::fprintf(f, "  %08x %3d %u\n", static_cast<uint32_t>(k >> 32), static_cast<int32_t>(static_cast<uint32_t>(k)), n);
}

bool HdRenderer::load_panorama(Panorama& p) {
    p.loaded = true;
    std::ifstream raw(p.file + ".raw", std::ios::binary);
    p.original.resize(static_cast<size_t>(p.stride) * p.h);
    if (!raw.read(reinterpret_cast<char*>(p.original.data()), static_cast<std::streamsize>(p.original.size() * 2))) {
        p.original.clear();
        return false;
    }
    Image im;
    im.file = p.file + ".ki4";
    if (!load(im) || im.missing || im.iw != p.w * kScale || im.ih != p.h * kScale) {
        p.original.clear();
        return false;
    }
    p.hd = std::move(im.argb);
    return true;
}

// The floor polygons of this frame are all in: finds the game's view of the
// floor plane from them and has the plane drawn over them on the GPU.
void HdRenderer::flush_floor(const Context& c, int bi) {
    std::vector<FloorPoly>& polys = floor_polys_[bi];
    if (polys.empty()) return;
    std::vector<FloorPoly> ps;
    ps.swap(polys);
    if (!model_ || !model_->on || !model_->floor3d || !model_->on_gpu() || ps.size() < 12) return;
    // The tiles' sides: the left edge of a tile's first triangle (its top is an
    // edge) and the right edge of its second (its top is a point). They meet
    // at the vanishing point.
    double sxx = 0, sxy = 0, syy = 0, bx = 0, by = 0;
    std::map<int, std::vector<double>> rows;
    for (const FloorPoly& p : ps) {
        const bool first = p.a0 != p.a2;
        double x0 = (first ? p.a0 : p.a2) / 65536.0, m = (first ? p.t0 : p.t1) / 65536.0, y0 = p.a1;
        // x - m y = x0 - m y0
        double rhs = x0 - m * y0;
        sxx += 1, sxy += -m, syy += m * m, bx += rhs, by += -m * rhs;
        rows[p.a1].push_back(p.a0 / 65536.0), rows[p.a1].push_back(p.a2 / 65536.0);
    }
    double det = sxx * syy - sxy * sxy;
    if (std::fabs(det) < 1e-9) return;
    Model3d::FloorView v;
    v.xv = static_cast<float>((bx * syy - sxy * by) / det), v.yh = static_cast<float>((sxx * by - sxy * bx) / det);
    // Tile width per row: the distance between neighbouring sides there.
    std::vector<std::pair<int, double>> width;
    std::vector<double> phases;
    double ps_sin = 0, ps_cos = 0;
    for (auto& [y, xs] : rows) {
        std::sort(xs.begin(), xs.end());
        std::vector<double> d;
        for (size_t i = 1; i < xs.size(); ++i)
            if (xs[i] - xs[i - 1] > 1) d.push_back(xs[i] - xs[i - 1]);
        if (d.size() < 2) continue;
        std::sort(d.begin(), d.end());
        double sp = d[d.size() / 2];
        width.push_back({y, sp});
        double rs = 0, rc = 0;
        for (double x : xs) {
            double f = (x - v.xv) / sp * 6.283185307179586;
            ps_sin += std::sin(f), ps_cos += std::cos(f), rs += std::sin(f), rc += std::cos(f);
        }
        double rp = std::atan2(rs, rc) / 6.283185307179586;
        if (!phases.empty()) rp += std::round(phases.back() - rp);  // the same tile as on the row before
        phases.push_back(rp);
    }
    if (width.size() < 3) return;
    double s = 0, a = 0, bnum = 0, bden = 0, kmean = (width.size() - 1) / 2.0, imean = 0;
    for (auto& [y, sp] : width) s += sp / (y - v.yh), imean += 1 / sp;
    v.s = static_cast<float>(s / width.size());
    imean /= width.size();
    for (size_t k = 0; k < width.size(); ++k) bnum += (k - kmean) * (1 / width[k].second - imean), bden += (k - kmean) * (k - kmean);
    v.beta = static_cast<float>(bnum / bden), a = imean - bnum / bden * kmean;
    v.alpha = static_cast<float>(a);
    double ph = std::atan2(ps_sin, ps_cos) / 6.283185307179586;
    v.phase = static_cast<float>(ph - std::floor(ph));
    // Width against row, for outside the rows of corners.
    {
        double my = 0, ms = 0, num = 0, den = 0;
        for (auto& [y, sp] : width) my += y, ms += sp;
        my /= width.size(), ms /= width.size();
        for (auto& [y, sp] : width) num += (y - my) * (sp - ms), den += (y - my) * (y - my);
        v.s = static_cast<float>(num / den);
    }
    v.rows = static_cast<int>(std::min<size_t>(width.size(), 8));
    for (int k = 0; k < v.rows; ++k) {
        // A band's last row is still the tile before: the corners are a row lower (KI_HD_FLOOR_DY to try others).
        static const double dy = std::getenv("KI_HD_FLOOR_DY") ? std::atof(std::getenv("KI_HD_FLOOR_DY")) : 1.0;
        v.row[k][0] = static_cast<float>(width[k].first + dy), v.row[k][1] = static_cast<float>(width[k].second), v.row[k][2] = static_cast<float>(phases[k]);
    }
    if (!(v.s > 0.2f && v.s < 5 && v.beta < 0 && v.yh > 0 && v.yh < 239)) return;
    static const bool trace = std::getenv("KI_HD_FLOOR_TRACE") != nullptr;
    if (trace)
        std::fprintf(stderr, "floor: frame %llu xv %.2f yh %.2f s %.4f phase %.3f alpha %.5f beta %.5f rows %zu\n", static_cast<unsigned long long>(epoch_), v.xv, v.yh, v.s, v.phase,
                     v.alpha, v.beta, width.size());
    float ramp[48];
    for (int i = 0; i < 16; ++i) {
        uint32_t ad = floor_ramp_ + 2u * i - 0x88000000u;
        uint32_t px = ad + 1 < c.dram.size() ? argb_of(static_cast<uint16_t>(c.dram[ad] | c.dram[ad + 1] << 8)) : 0;
        ramp[i * 3] = ((px >> 16) & 255) / 255.0f, ramp[i * 3 + 1] = ((px >> 8) & 255) / 255.0f, ramp[i * 3 + 2] = (px & 255) / 255.0f;
    }
    Bank& b = banks_[bi];
    const std::vector<uint8_t>& mask = floor_mask_[bi];
    int y0 = 240, y1 = -1;
    for (int y = 0; y < 240; ++y)
        for (int x = 0; x < 320; x += 8)
            if (mask[y * 320 + x]) { y0 = std::min(y0, y), y1 = std::max(y1, y); break; }
    if (y1 < 0) return;
    model_->draw_floor(b.hd.data(), kW, kH, kScale, v, ramp, mask.data(), 320, 240, {0, y0 * kScale, kW - 1, y1 * kScale + kScale - 1});
    if (model_->scenery && model_->has_scenery() && model_->stage_key() == 0) {  // a set for this floor, not a whole stage rebuilt for another one
        // How far the view has moved across: the phase, followed through its wraps.
        double ph = v.row[v.rows - 1][2];
        if (floor_across_epoch_ + 30 < epoch_) floor_across_ = ph;  // a new fight
        floor_across_ = ph + std::round(floor_across_ - ph);
        floor_across_epoch_ = epoch_;
        v.across = static_cast<float>(floor_across_);
        v.yh_lin = v.row[v.rows - 1][0] - v.row[v.rows - 1][1] / v.s;
        Model3d::Rect m = model_->draw_scenery(b.hd.data(), kW, kH, kScale, v);
        if (m.x1 >= m.x0) b.hd_rects.push_back({m.x0 / kScale, m.y0 / kScale, std::min(319, m.x1 / kScale), std::min(239, m.y1 / kScale)});
    }
}

void HdRenderer::on_span(Context& c, unsigned addr) {
    if (addr != 0x8801c740 && addr != 0x8801c820) return;
    HdRenderer& r = *g_hd;
    for (int i = 0; i < 32; ++i) r.span_regs_[i] = lo32(c.r[i]);
    int32_t a1 = static_cast<int32_t>(r.span_regs_[5]);
    uint32_t bank = r.span_regs_[3] - 0x80000000u - static_cast<uint32_t>(a1 * 640);
    if (bank != 0x30000 && bank != 0x58000) { r.span_regs_[3] = 0; return; }
    if (bank != r.last_bank_ || r.epoch_ != r.last_epoch_) {  // as on_before: a new frame in this bank
        r.invalidate(c, bank);
        r.last_bank_ = bank;
        r.last_epoch_ = r.epoch_;
    }
    r.sync(c, bank);
}

void HdRenderer::on_span_after(Context& c, unsigned addr) {
    if (addr != 0x8801c740 && addr != 0x8801c820) return;
    HdRenderer& r = *g_hd;
    const uint32_t* g = r.span_regs_;
    if (!g[3]) return;
    const bool mirror = addr == 0x8801c820;
    int32_t a0 = static_cast<int32_t>(g[4]), a1 = static_cast<int32_t>(g[5]), a2 = static_cast<int32_t>(g[6]),
            a3 = std::min(static_cast<int32_t>(g[7]), 239), t0 = static_cast<int32_t>(g[8]), t1 = static_cast<int32_t>(g[9]);
    int32_t s1 = static_cast<int32_t>(g[17]), s2 = static_cast<int32_t>(g[18]), s3 = static_cast<int32_t>(g[19]);
    uint32_t gp = g[28];
    static const bool span_trace = std::getenv("KI_HD_SPAN_TRACE") != nullptr;
    // The sky stage (the game numbers stages 6-9 alike): its tiles are two triangles, each a ramp of 16 colours
    // starting at 15 and at 7. Kept for the 3D floor (flush_floor).
    if (!mirror && ((a0 != a2 && s3 == 15 << 20) || (a0 == a2 && s3 == 7 << 20 && s1 == 0))) {
        const int pb = (g[3] - 0x80000000u - static_cast<uint32_t>(a1 * 640)) == 0x58000 ? 1 : 0;
        r.floor_polys_[pb].push_back({a0, a1, a2, a3, t0, t1});
        r.floor_ramp_ = gp;
        r.floor_tiles_epoch_ = r.epoch_;
    }
    if (span_trace)
        std::fprintf(stderr, "span: frame %llu %08x a0 %d a1 %d a2 %d a3 %d t0 %d t1 %d s1 %d s2 %d s3 %d gp %08x\n", static_cast<unsigned long long>(r.epoch_), addr, a0, a1, a2, a3, t0, t1, s1,
                     s2, s3, gp);
    uint32_t bank = g[3] - 0x80000000u - static_cast<uint32_t>(a1 * 640);
    Bank& b = r.bank_of(bank);
    const int fbi = bank == 0x58000 ? 1 : 0;
    if (r.floor_epoch_[fbi] != r.epoch_) r.floor_epoch_[fbi] = r.epoch_, r.floor_mask_[fbi].assign(320 * 240, 0);
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    auto texel = [&](int32_t i) -> uint16_t {
        uint32_t a = gp + 2u * static_cast<uint32_t>(i) - 0x88000000u;
        return a + 1 < c.dram.size() ? static_cast<uint16_t>(c.dram[a] | c.dram[a + 1] << 8) : 0;
    };
    int bx0 = 320, bx1 = -1, by0 = 240, by1 = -1;
    // The rows' bookkeeping here, then their 4x sub-rows on several threads (each writes only its own).
    struct SpanRow { int32_t y, a0, a2, s3, L, R, gl, gr; };
    static std::vector<SpanRow> rows;
    rows.clear();
    for (int32_t y = a1; y <= a3; ++y, a0 += t0, a2 += t1, s3 += s1) {
        if (y < 0) continue;
        // The game's own row: pixels L..R (see 0x8801c740 / 0x8801c820), with the texture coordinate s3 on the
        // first pixel it steps from (L0 going right; R0 going left in the mirror).
        int32_t L = mirror ? (a2 >> 16) : (a0 >> 16), R = mirror ? (a0 >> 16) : (a2 >> 16);
        if (L > 319 || R < 0 || L > R) continue;
        int32_t gl = std::max(L, 0), gr = std::min(R, 319);
        for (int x = gl; x <= gr; ++x) {
            b.shadow[y * 320 + x] = lo[y * 320 + x];
            b.owned[y * 320 + x] = 1;
            r.floor_mask_[fbi][y * 320 + x] = 255;
        }
        bx0 = std::min(bx0, gl), bx1 = std::max(bx1, gr), by0 = std::min(by0, y), by1 = std::max(by1, y);
        rows.push_back({y, a0, a2, s3, L, R, gl, gr});
        ++r.span_rows_hd_;
    }
    parallel_for(static_cast<int>(rows.size()) * kScale, 8, [&](int i0, int i1) {
        static thread_local std::vector<uint32_t> span_tex, span_sum;  // one sub-row's texels and their running sums
        // Locals, not references into the caller: the stores into the picture cannot alias them.
        const bool mir = mirror;
        const int32_t T0 = t0, T1 = t1, S1 = s1, S2 = s2;
        uint32_t* const hd = b.hd.data();
        const uint8_t* const dram = c.dram.data();
        const size_t dram_size = c.dram.size();
        const uint32_t tex_base = gp;
        auto tex_at = [dram, dram_size, tex_base](int32_t i) -> uint16_t {
            uint32_t a = tex_base + 2u * static_cast<uint32_t>(i) - 0x88000000u;
            return a + 1 < dram_size ? static_cast<uint16_t>(dram[a] | dram[a + 1] << 8) : 0;
        };
        for (int i = i0; i < i1; ++i) {
            const int k = i % kScale;
            const SpanRow& sr = rows[i / kScale];
            const int32_t y = sr.y, a0 = sr.a0, a2 = sr.a2, s3 = sr.s3, L = sr.L, R = sr.R, gl = sr.gl, gr = sr.gr;
            double dy = (k + 0.5) / kScale - 0.5;  // from the row's centre
            double e0 = (a0 + T0 * dy) / 65536.0, e2 = (a2 + T1 * dy) / 65536.0;
            double left = mir ? e2 : e0, right = (mir ? e0 : e2) + 1.0;
            double tex0 = s3 + S1 * dy;  // at the centre of pixel `first`
            // ... which the game takes as the edge rounded down, so the slant of the wood grain steps from row to
            // row: here the texture follows the edge itself (on average the same place), smooth across sub-rows.
            double fa = (a0 + T0 * dy) / 65536.0 - 0.5;
            // The game's whole pixels: neighbouring polygons share their edge pixels, so a sub-pixel edge would
            // leave hairline gaps between them. Only the texture is evaluated at 4x.
            (void)left, (void)right;
            int h0 = gl * kScale, h1 = gr * kScale + kScale - 1;
            uint32_t* row = hd + static_cast<size_t>(y * kScale + k) * kW;
            // Texels this row can reach (the blend never reads past the texture's used part).
            double tl = mir ? tex0 + (fa - L) * S2 : tex0 + (L - fa) * S2, tr = mir ? tex0 + (fa - R) * S2 : tex0 + (R - fa) * S2;
            int32_t imin = static_cast<int32_t>(std::floor(std::min(tl, tr) / 1048576.0)), imax = static_cast<int32_t>(std::floor(std::max(tl, tr) / 1048576.0));
            // Those texels as ARGB, read once, with running sums of each channel for the minified average
            // (the same sums as adding them up tex_at by tex_at).
            const bool cache = static_cast<int64_t>(imax) - imin < 65536;
            std::vector<uint32_t>& tex = span_tex;
            std::vector<uint32_t>& sum = span_sum;
            if (cache) {
                const int32_t n_tex = imax - imin + 1;
                tex.resize(n_tex), sum.resize(3 * (n_tex + 1));
                sum[0] = sum[1] = sum[2] = 0;
                for (int32_t j = 0; j < n_tex; ++j) {
                    const uint32_t q = argb_of(tex_at(imin + j));
                    tex[j] = q;
                    sum[3 * j + 3] = sum[3 * j] + ((q >> 16) & 255);
                    sum[3 * j + 4] = sum[3 * j + 1] + ((q >> 8) & 255);
                    sum[3 * j + 5] = sum[3 * j + 2] + (q & 255);
                }
            }
            auto argb_at = [&](int32_t j) { return cache ? tex[j - imin] : argb_of(tex_at(j)); };
            for (int h = h0; h <= h1; ++h) {
                double xc = (h + 0.5) / kScale;
                double t = mir ? tex0 + (fa + 0.5 - xc) * S2 : tex0 + (xc - fa - 0.5) * S2;
                double ti = t / 1048576.0;
                int32_t i = std::clamp(static_cast<int32_t>(std::floor(ti)), imin, imax);
                double f = ti - i;
                uint32_t p0 = argb_at(i);
                // Magnified texture: blend with the neighbour the coordinate moves towards; minified: the average
                // of the texels under the sub-pixel.
                double foot = std::abs(S2) / 1048576.0 / kScale;
                if (foot > 1.0) {
                    int32_t j0 = std::max(imin, static_cast<int32_t>(std::floor(ti - foot / 2))),
                            j1 = std::min({imax, static_cast<int32_t>(std::floor(ti + foot / 2)), j0 + 15});
                    unsigned acc[3] = {}, n = 0;
                    if (cache) {
                        if (j1 >= j0) {
                            n = static_cast<unsigned>(j1 - j0 + 1);
                            for (int ch = 0; ch < 3; ++ch) acc[ch] = sum[3 * (j1 + 1 - imin) + ch] - sum[3 * (j0 - imin) + ch];
                        }
                    } else {
                        for (int32_t j = j0; j <= j1; ++j, ++n) {
                            uint32_t q = argb_of(tex_at(j));
                            acc[0] += (q >> 16) & 255, acc[1] += (q >> 8) & 255, acc[2] += q & 255;
                        }
                    }
                    if (n) row[h] = 0xff000000u | (acc[0] + n / 2) / n << 16 | (acc[1] + n / 2) / n << 8 | (acc[2] + n / 2) / n;
                    else row[h] = p0;
                } else if (std::abs(S2) < 0x100000 && f > 0.0) {
                    uint32_t p1 = argb_at(std::clamp(i + 1, imin, imax));
                    auto mix = [&](int sh) { return static_cast<uint32_t>(((p0 >> sh) & 255) * (1 - f) + ((p1 >> sh) & 255) * f + 0.5); };
                    row[h] = 0xff000000u | mix(16) << 16 | mix(8) << 8 | mix(0);
                } else {
                    row[h] = p0;
                }
            }
        }
    });
    if (bx1 >= 0) b.hd_rects.push_back({bx0, by0, bx1, by1});
}

void HdRenderer::on_panorama(Context& c) {
    HdRenderer& r = *g_hd;
    const int regs[6] = {2, 3, 4, 5, 6, 7};
    for (int i = 0; i < 6; ++i) r.pano_regs_[i] = lo32(c.r[regs[i]]);
}

void HdRenderer::on_panorama_after(Context& c) {
    HdRenderer& r = *g_hd;
    uint32_t dst = r.pano_regs_[0], src = r.pano_regs_[1];
    int col0 = static_cast<int32_t>(r.pano_regs_[2]), row0 = static_cast<int32_t>(r.pano_regs_[3]);
    int w = static_cast<int32_t>(r.pano_regs_[4]), rows = static_cast<int32_t>(r.pano_regs_[5]);
    uint32_t bank = dst & 0x1fffffffu;  // physical: the framebuffer's SRAM offset
    if ((bank != 0x30000 && bank != 0x58000) || w <= 0 || rows <= 0 || src - 0x88000000u >= c.dram.size()) return;
    const int stride = w + 4;
    uint32_t s0 = src - 0x88000000u;
    if (s0 + static_cast<uint64_t>(stride) * 2 > c.dram.size()) return;
    uint64_t key = 1469598103934665603ull;
    for (int i = 0; i < stride * 2; ++i) key = (key ^ c.dram[s0 + i]) * 1099511628211ull;
    auto it = r.panoramas_.find(key);
    static const bool debug = std::getenv("KI_HD_DEBUG") != nullptr;
    if (debug) {
        static int shown = 0;
        if (shown++ < 4)
            std::fprintf(stderr, "panorama copy: src %08x col %d row %d w %d rows %d key %016llx%s\n", src, col0, row0, w,
                         rows, static_cast<unsigned long long>(key), it == r.panoramas_.end() ? " (not in pack)" : "");
    }
    if (it == r.panoramas_.end()) return;
    Panorama& p = it->second;
    if (!p.loaded) r.load_panorama(p);
    if (p.original.empty() || p.w != w || p.stride != stride) return;
    if (std::getenv("KI_HD_DEBUG")) {  // which column shift makes the copied rows match the source
        static int shown = 0;
        const uint16_t* fb = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
        int row = std::max(0, -row0) + 2, y = row0 + row;
        if (shown++ < 4 && y >= 0 && y < 240 && row < p.h) {
            for (int shift = -8; shift <= 8; ++shift) {
                int ok = 0;
                for (int x = 0; x < 320; ++x)
                    ok += fb[y * 320 + x] == p.original[static_cast<size_t>(row) * stride + 4 + ((((col0 + x + shift) % w) + w) % w)];
                if (ok > 200) std::fprintf(stderr, "  row %d shift %d: %d/320 match\n", row, shift, ok);
            }
        }
    }
    // Synced first, so the pixels the copy changed are the only ones left.
    Bank& b = r.bank_of(bank);
    {
        auto& copies = r.pano_copies_[bank == 0x58000 ? 1 : 0];
        if (r.pano_epoch_[bank == 0x58000 ? 1 : 0] != r.epoch_) copies.clear(), r.pano_epoch_[bank == 0x58000 ? 1 : 0] = r.epoch_;
        copies.push_back({&p, row0, rows, ((col0 % w) + w) % w});
    }
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    col0 = ((col0 % w) + w) % w;
    for (int row = 0; row < rows && row < p.h; ++row) {
        int y = row0 + row;
        if (y < 0 || y >= 240) continue;
        for (int x = 0; x < 320; ++x) {
            int col = (col0 + x) % w;
            uint16_t v = lo[y * 320 + x];
            // Where the game drew over its panorama (the billboards), it stays
            // to the game: upscaled from its own pixels by the next sync.
            // Each row starts with 4 pixels of margin, then the w columns that wrap around.
            if (v != p.original[static_cast<size_t>(row) * stride + 4 + col]) {
                ++r.pano_kept_;
                continue;
            }
            ++r.pano_hd_;
            b.shadow[y * 320 + x] = v;
            b.owned[y * 320 + x] = 1;
            for (int sy = 0; sy < kScale; ++sy)
                std::memcpy(&b.hd[static_cast<size_t>(y * kScale + sy) * kW + x * kScale],
                            &p.hd[static_cast<size_t>(row * kScale + sy) * p.w * kScale + col * kScale], kScale * 4);
        }
    }
}

constexpr int kNoMatch = 1 << 20;

void HdRenderer::on_prerendered_setup_before(Context& c) {
    HdRenderer& r = *g_hd;
    r.pre_f0_ = lo32(c.f[0]);
    r.pre_f1_ = lo32(c.f[1]);
    r.pre_f2_ = lo32(c.f[2]);
    r.pre_f4_ = static_cast<int32_t>(lo32(c.f[4]));
}

void HdRenderer::on_prerendered_setup(Context& c) {
    HdRenderer& r = *g_hd;
    if (r.pre_rows_.empty()) r.pre_s7_ = lo32(c.r[23]), r.pre_first_f0_ = r.pre_f0_, r.pre_first_f1_ = r.pre_f1_, r.pre_first_f2_ = r.pre_f2_;
    PreRow row;
    row.gp = lo32(c.r[28]);
    row.staged = r.pre_f4_ >= 0;
    row.f2 = r.pre_f2_;
    if (row.staged) {
        // As 0x8803108c: 2 x 80 chunks, each 4 pixels x 4 rows, at f2 + 2 * index.
        uint32_t a0 = r.pre_f0_ - 0x88000000u, a1 = r.pre_f1_;
        auto word = [&](uint32_t off) {
            return off + 4 <= c.dram.size() ? static_cast<uint32_t>(c.dram[off] | c.dram[off + 1] << 8 | c.dram[off + 2] << 16 |
                                                                    static_cast<uint32_t>(c.dram[off + 3]) << 24)
                                            : 0u;
        };
        for (int n = 0; n < 160; ++n) {
            uint32_t t1 = (word(a0) << a1) >> 14;
            if (a1 >= 15) t1 |= word(a0 + 4) >> (46 - a1);
            row.chunk[n] = static_cast<int>(t1 & 0x3ffff);  // pixels from f2
            a1 += 18;
            if (a1 >= 32) a1 &= 31, a0 += 4;
        }
        std::memcpy(row.original, &c.sram[0x2ce00], sizeof row.original);
    }
    r.pre_rows_.push_back(row);
}

void HdRenderer::on_prerendered(Context& c) {
    // The renderer's inputs (0x88030b9c): k0 framebuffer, gp source pixels
    // (in a stage frame), s7 one depth byte per 8x8 block, k1 the camera
    // parameter (0..8), v0 & 7 rows the picture is moved down by.
    HdRenderer& r = *g_hd;
    r.pre_dest_ = lo32(c.r[26]);
    r.pre_gp_ = lo32(c.r[28]);
    r.pre_s7_ = lo32(c.r[23]);
    r.pre_k_ = std::clamp(static_cast<int32_t>(lo32(c.r[27])), 0, 8);
    r.pre_rows_.clear();
    r.pre_v0_ = static_cast<int>(lo32(c.r[2]) & 7);
}

void HdRenderer::on_prerendered_after(Context& c) {
    // The stage file is loaded at 0x885b1000; its first word is the offset of
    // the frames (320x240, 16-bit, one after the other).
    HdRenderer& r = *g_hd;
    if (r.prerendered_.empty()) return;
    // Screen shake: the picture is drawn a few lines up or down (k0 = bank +/- n * 640).
    uint32_t dest = r.pre_dest_ & 0x1fffffffu;
    uint32_t bank = dest < 0x44000 ? 0x30000 : 0x58000;
    int32_t off = static_cast<int32_t>(dest - bank);
    if (off % 640 != 0 || off < -64 * 640 || off > 64 * 640) return;
    const int dy = off / 640;
    constexpr uint32_t kStage = 0x5b1000;
    constexpr int kFrame = 320 * 240;
    uint32_t first = c.dram[kStage] | c.dram[kStage + 1] << 8 | c.dram[kStage + 2] << 16 |
                     static_cast<uint32_t>(c.dram[kStage + 3]) << 24;
    // After loading, the game has made the offset an address.
    if (first - 0x88000000u < 0x800000u) first -= 0x88000000u + kStage;
    if (first >= 0x100000u) return;
    const uint32_t frames0 = kStage + first;
    uint64_t key = 1469598103934665603ull;
    for (int i = 0; i < 320 * 2 * 8; ++i) key = (key ^ c.dram[frames0 + i]) * 1099511628211ull;
    // KI_HD_PRE_DUMP=DIR: the stage's own pictures as the game drew them (raw 320x240, 16 bit), one per position.
    if (const char* dump = std::getenv("KI_HD_PRE_DUMP")) {
        static std::set<int> done;
        int at = -1;
        for (int i = 0; i < 160 && at < 0; ++i) {
            uint32_t o = kStage + 8 + 4 * i;
            uint32_t e = c.dram[o] | c.dram[o + 1] << 8 | c.dram[o + 2] << 16 | static_cast<uint32_t>(c.dram[o + 3]) << 24;
            if (e + 4 == r.pre_first_f0_) at = i;
        }
        const int id = at * 8 + std::clamp(r.pre_k_, 0, 7);
        if (at >= 0 && dy == 0 && r.pre_v0_ == 0 && done.insert(id).second) {
            char name[512];
            std::snprintf(name, sizeof name, "%s/at%03d_k%d.raw", dump, at, id & 7);
            if (FILE* f = std::fopen(name, "wb")) std::fwrite(&c.sram[bank], 1, 320 * 240 * 2, f), std::fclose(f);
        }
    }
    // A 3D set for this stage: drawn whole, from where the game's camera is.
    // The stage's video is a list of frames (pointers from the file's third
    // word on: per key frame, itself and 13 steps towards the next), and k
    // moves the picture 8 more times within each.
    if (r.model_ && r.model_->scenery && r.model_->on_gpu() && r.model_->want_stage(key)) {
        int at = -1;
        for (int i = 0; i < 160 && at < 0; ++i) {
            uint32_t o = kStage + 8 + 4 * i;
            uint32_t e = c.dram[o] | c.dram[o + 1] << 8 | c.dram[o + 2] << 16 | static_cast<uint32_t>(c.dram[o + 3]) << 24;
            if (e + 4 == r.pre_first_f0_) at = i;
        }
        const int bi = bank == 0x58000 ? 1 : 0;
        Bank& b3 = r.bank_of(bank);
        int floor_y = 240;
        if (at >= 0 && r.model_->draw_stage(b3.hd.data(), kW, kH, kScale, at + std::clamp(r.pre_k_, 0, 7) / 8.0, dy + r.pre_v0_, &floor_y)) {
            std::memcpy(b3.shadow.data(), &c.sram[bank], 320 * 240 * 2);
            std::fill(b3.owned.begin(), b3.owned.end(), 1);
            b3.hd_rects.clear();  // the whole picture is new: nothing of the last frame's can stay
            r.floor_epoch_[bi] = r.epoch_, r.stage3d_epoch_ = r.epoch_;
            r.floor_mask_[bi].assign(320 * 240, 0);
            if (floor_y < 240) std::fill(r.floor_mask_[bi].begin() + std::max(0, floor_y) * 320, r.floor_mask_[bi].end(), 255);
            if (std::getenv("KI_HD_PRE_TRACE")) std::fprintf(stderr, "stage3d: frame %llu at %d k %d\n", static_cast<unsigned long long>(r.epoch_), at, r.pre_k_);
            return;
        }
    }
    auto it = r.prerendered_.find(key);
    if (std::getenv("KI_HD_DEBUG")) {
        static int shown = 0;
        if (shown++ < 3)
            std::fprintf(stderr, "pre-rendered stage: frames at %08x key %016llx%s\n", 0x88000000u + frames0,
                         static_cast<unsigned long long>(key), it == r.prerendered_.end() ? " (not in pack)" : "");
    }
    if (it == r.prerendered_.end()) return;
    Prerendered& st = it->second;
    if (frames0 + static_cast<uint64_t>(st.frames) * kFrame * 2 > c.dram.size()) return;
    const uint16_t* fb = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    // Block i (row br, column bc) shows its row's source from column bc*8,
    // moved right by s = (depth * k) >> 3 half pixels (an odd s averages two
    // neighbouring columns), at screen row v0 + 8*br: the parallax between the
    // stage's angles.
    if (std::getenv("KI_HD_DEBUG")) {
        static int shown = 0;
        if (shown++ < 4)
            std::fprintf(stderr, "pre-rendered call: k0 %08x s7 %08x k %d v0 %d rows %zu (%s first)\n", r.pre_dest_, r.pre_s7_, r.pre_k_,
                         r.pre_v0_, r.pre_rows_.size(), !r.pre_rows_.empty() && r.pre_rows_[0].staged ? "staged" : "direct");
    }
    if (std::getenv("KI_HD_PRE_TRACE") && !r.pre_rows_.empty()) {
        const PreRow& r0 = r.pre_rows_[0];
        const PreRow& r9 = r.pre_rows_[std::min<size_t>(20, r.pre_rows_.size() - 1)];
        auto where = [&](const PreRow& q) {
            int64_t p = q.staged ? (static_cast<int64_t>(q.f2) - 0x88000000 - frames0) / 2 + q.chunk[40] : (static_cast<int64_t>(q.gp) - 0x88000000 - frames0) / 2;
            return static_cast<int>(p);
        };
        int p0 = where(r0), p9 = where(r9);
        std::fprintf(stderr, "prs: frame %llu f0 %08x f1 %u f2 %08x gp %08x\n", static_cast<unsigned long long>(r.epoch_), r.pre_first_f0_, r.pre_first_f1_, r.pre_first_f2_, r0.gp);
        std::fprintf(stderr, "pre: frame %llu k %d v0 %d f4 %d staged %d row0 f%d y%d x%d row20 f%d y%d x%d\n", static_cast<unsigned long long>(r.epoch_), r.pre_k_, r.pre_v0_, r.pre_f4_,
                     r0.staged, p0 / 320 / 240, p0 / 320 % 240, p0 % 320, p9 / 320 / 240, p9 / 320 % 240, p9 % 320);
    }
    // The frames are one tall picture (320 x 240*frames). Each row of blocks
    // reads either a frame directly (still camera) or the 320x8 row the setup
    // step assembled from 4x4 chunks of the frames (moving camera); see hooks.h.
    const uint16_t* sp = reinterpret_cast<const uint16_t*>(&c.dram[frames0]);
    Bank& b = r.bank_of(bank);
    const int k = r.pre_k_, v0 = r.pre_v0_;
    const int rows_total = st.frames * 240;
    auto avg = [](uint16_t a, uint16_t bb) {  // as the renderer (0x88030db4): ((a + 0x421) & 0x7bde) + (b & 0x7bde), halved
        return static_cast<uint16_t>(((((a + 0x0421) & 0x7bde) + (bb & 0x7bde)) >> 1) & 0x7fff);
    };
    auto hd_frame = [&](int f) -> const std::vector<uint32_t>* {
        if (f < 0 || f >= st.frames) return nullptr;
        if (!st.tried[f]) {
            st.tried[f] = true;
            Image im;
            im.file = st.prefix + std::to_string(f) + ".ki4";
            if (r.load(im), !im.missing && im.iw == 320 * kScale && im.ih == 240 * kScale) st.hd[f] = std::move(im.argb);
        }
        return st.hd[f].empty() ? nullptr : &st.hd[f];
    };
    // HD colour at (hx, hy) of the tall picture, in HD pixels.
    auto hd_at = [&](int hx, int hy) -> uint32_t {
        const std::vector<uint32_t>* hf = hd_frame(hy / (240 * kScale));
        if (!hf) return 0;
        return (*hf)[static_cast<size_t>(hy % (240 * kScale)) * 320 * kScale + std::clamp(hx, 0, 320 * kScale - 1)];
    };
    const uint32_t depth = r.pre_s7_ - 0x88000000u;
    if (depth + 1200 > c.dram.size()) return;
    std::vector<uint32_t> hdrow(static_cast<size_t>(320 * kScale + 16) * 8 * kScale);
    for (int br = 0; br < static_cast<int>(r.pre_rows_.size()) && br < 30; ++br) {
        const PreRow& row = r.pre_rows_[br];
        int y0 = v0 + br * 8 + dy;
        if (y0 >= 240) break;
        if (y0 + 8 <= 0) continue;
        // Lines of the block on screen.
        const int ya = std::max(0, -y0), yb = std::min(8, 240 - y0);
        // The row's 8 source lines: originals (to check the model) and HD.
        uint16_t orig[8][321];
        bool usable = true;
        if (row.staged) {
            int base = static_cast<int>(static_cast<int64_t>(row.f2) - 0x88000000 - frames0) / 2;
            for (int y = 0; y < 8; ++y) {
                for (int x = 0; x < 320; ++x) orig[y][x] = row.original[y * 320 + x];
                orig[y][320] = orig[y][319];
            }
            for (int n = 0; n < 160 && usable; ++n) {
                int g = n / 80, j = n % 80, p = base + row.chunk[n];
                // Memory is linear: a chunk near the right edge continues on the next line.
                for (int y = 0; y < 4 && usable; ++y)
                    for (int x = 0; x < 4; ++x) {
                        int q = p + y * 320 + x, sy = q / 320, sx = q % 320;
                        if (q < 0 || sy >= rows_total) { usable = false; break; }
                        for (int y4 = 0; y4 < kScale; ++y4)
                            for (int x4 = 0; x4 < kScale; ++x4)
                                hdrow[static_cast<size_t>((g * 4 + y) * kScale + y4) * (320 * kScale + 16) + (j * 4 + x) * kScale + x4] =
                                    hd_at(sx * kScale + x4, sy * kScale + y4);
                    }
            }
        } else {
            int p0 = static_cast<int>(static_cast<int64_t>(row.gp) - 0x88000000 - frames0) / 2;
            int sy = p0 / 320, sx = p0 % 320;
            if (p0 < 0 || sy + 8 > rows_total) usable = false;
            for (int y = 0; y < 8 && usable; ++y) {
                for (int x = 0; x < 321; ++x) orig[y][x] = sp[(sy + y) * 320 + std::min(sx + x, 319)];
                for (int y4 = 0; y4 < kScale; ++y4)
                    for (int x = 0; x < 320 * kScale + 16; ++x)
                        hdrow[static_cast<size_t>(y * kScale + y4) * (320 * kScale + 16) + x] =
                            hd_at(sx * kScale + std::min(x, 320 * kScale - 1), (sy + y) * kScale + y4);
            }
        }
        if (!usable) {
            r.pre_blocks_kept_ += 40;
            continue;
        }
        for (int bc = 0; bc < 40; ++bc) {
            int i = br * 40 + bc;
            int d = static_cast<int8_t>(c.dram[depth + i]);
            int sh = (d * k) >> 3;  // half pixels
            int sx = bc * 8 + (sh >> 1);
            if (sx < 0 || sx + 9 > 321) {
                ++r.pre_blocks_kept_;
                continue;
            }
            // The model must give exactly the pixels drawn (not, e.g., the animated fire).
            bool same = true;
            for (int y = ya; y < yb && same; ++y)
                for (int x = 0; x < 8; ++x) {
                    uint16_t a = orig[y][sx + x];
                    uint16_t v = (sh & 1) ? avg(a, orig[y][sx + x + 1]) : a;
                    if (v != fb[(y0 + y) * 320 + bc * 8 + x]) {
                        same = false;
                        break;
                    }
                }
            if (!same) {
                ++r.pre_blocks_kept_;
                continue;
            }
            ++r.pre_blocks_hd_;
            // Half an original pixel is exactly 2 HD pixels: sampled there, not averaged.
            const int hx0 = sx * kScale + (sh & 1) * kScale / 2;
            for (int y = ya * kScale; y < yb * kScale; ++y) {
                const uint32_t* src = &hdrow[static_cast<size_t>(y) * (320 * kScale + 16)];
                uint32_t* out = &b.hd[static_cast<size_t>(y0 * kScale + y) * kW + bc * 8 * kScale];
                for (int x = 0; x < 8 * kScale; ++x) out[x] = src[std::min(hx0 + x, 320 * kScale + 15)];
            }
            for (int y = y0 + ya; y < y0 + yb; ++y) {
                std::memcpy(&b.shadow[y * 320 + bc * 8], fb + y * 320 + bc * 8, 16);
                std::memset(&b.owned[y * 320 + bc * 8], 1, 8);
            }
        }
    }
}

void HdRenderer::on_tint(Context& c) {
    // Brought up to date first: afterwards every pixel changes, and the HD image follows by the same rule.
    HdRenderer& r = *g_hd;
    r.tint_bank_ = c.dram[0x86200] & 1 ? 0x58000 : 0x30000;
    uint32_t v = (lo32(c.r[7]) & 0xff) >> 2;
    r.tint_sub_ = (v | v << 5 | v << 10) & (c.dram[0x8852a] | c.dram[0x8852b] << 8);
    r.sync(c, r.tint_bank_);
}

void HdRenderer::on_tint_after(Context& c) {
    HdRenderer& r = *g_hd;
    Bank& b = r.bank_of(r.tint_bank_);
    const uint32_t s = r.tint_sub_;
    // Per 8-bit channel (ARGB: red from bits 0-4), the 5-bit amount scaled as argb_of does.
    const int sr = ((s & 31) << 3) | ((s & 31) >> 2), sg = (((s >> 5) & 31) << 3) | (((s >> 5) & 31) >> 2),
              sb = (((s >> 10) & 31) << 3) | (((s >> 10) & 31) >> 2);
    for (uint32_t& p : b.hd) {
        int pr = std::max(0, static_cast<int>((p >> 16) & 255) - sr), pg = std::max(0, static_cast<int>((p >> 8) & 255) - sg),
            pb = std::max(0, static_cast<int>(p & 255) - sb);
        p = (p & 0xff000000u) | pr << 16 | pg << 8 | pb;
    }
    std::memcpy(b.shadow.data(), &c.sram[r.tint_bank_], 320 * 240 * 2);
}

void HdRenderer::on_screen_save(Context& c) {
    // The source is the other framebuffer than the target (the frame shown).
    HdRenderer& r = *g_hd;
    uint32_t target = (c.dram[0x40dc8] | c.dram[0x40dc9] << 8 | c.dram[0x40dca] << 16 |
                       static_cast<uint32_t>(c.dram[0x40dcb]) << 24) & 0x1fffffffu;
    if (target != 0x30000 && target != 0x58000) return;
    uint32_t source = target == 0x30000 ? 0x58000 : 0x30000;
    r.sync(c, source);
    const std::vector<uint32_t>& hd = r.bank_of(source).hd;
    r.saved_screen_.resize(hd.size());
    for (size_t i = 0; i < hd.size(); ++i) r.saved_screen_[i] = 0xff000000u | ((hd[i] >> 1) & 0x7f7f7f);  // half, as 0x7bde mask + shift
    r.put_saved_screen(c);
}

void HdRenderer::on_screen_restore(Context& c) {
    // 0x884a0000 holds either the saved frame or a picture read from disk
    // (0x8802dc40 reads the drive into it): a picture in the pack wins.
    HdRenderer& r = *g_hd;
    const uint8_t* pic = &c.dram[0x4a0000];
    uint64_t key = 1469598103934665603ull;
    for (int i = 0; i < 320 * 240 * 2; ++i) key = (key ^ pic[i]) * 1099511628211ull;
    if (!r.screen_dump_dir.empty()) {
        static std::set<uint64_t> seen;
        if (seen.insert(key).second) {
            char name[96];
            std::snprintf(name, sizeof name, "/screen_%016llx.raw", static_cast<unsigned long long>(key));
            if (FILE* f = std::fopen((r.screen_dump_dir + name).c_str(), "wb")) {
                std::fwrite(pic, 1, 320 * 240 * 2, f);
                std::fclose(f);
            }
        }
    }
    auto it = r.screens_.find(key);
    if (it != r.screens_.end()) {
        auto& hd = r.screen_cache_[key];
        if (hd.empty()) {
            Image im;
            im.file = it->second;
            if (r.load(im), !im.missing && im.iw == kW && im.ih == kH) hd = std::move(im.argb);
        }
        if (!hd.empty()) {
            r.saved_screen_ = hd;
            r.put_saved_screen(c);
            return;
        }
    }
    r.put_saved_screen(c);
}

void HdRenderer::put_saved_screen(const Context& c) {
    if (saved_screen_.empty()) return;
    uint32_t target = (c.dram[0x40dc8] | c.dram[0x40dc9] << 8 | c.dram[0x40dca] << 16 |
                       static_cast<uint32_t>(c.dram[0x40dcb]) << 24) & 0x1fffffffu;
    if (target != 0x30000 && target != 0x58000) return;
    Bank& b = bank_of(target);
    b.hd = saved_screen_;
    std::memcpy(b.shadow.data(), &c.sram[target], 320 * 240 * 2);
    std::fill(b.owned.begin(), b.owned.end(), 1);
    b.hd_rects.clear();
}

const std::vector<uint32_t>* HdRenderer::cached(std::unordered_map<uint64_t, std::vector<uint32_t>>& cache,
                                                const std::unordered_map<uint64_t, std::string>& files, uint64_t key, int w,
                                                int h) {
    auto it = files.find(key);
    if (it == files.end()) return nullptr;
    auto& hd = cache[key];
    if (hd.empty()) {
        Image im;
        im.file = it->second;
        if (load(im), !im.missing && im.iw == w && im.ih == h) hd = std::move(im.argb);
        else hd.assign(1, 0);  // tried: not usable
    }
    return hd.size() == static_cast<size_t>(w) * h ? &hd : nullptr;
}

void HdRenderer::dump_raw(const char* prefix, uint64_t key, const uint8_t* data, size_t size) {
    static std::set<uint64_t> seen;
    if (screen_dump_dir.empty() || !seen.insert(key).second) return;
    char name[96];
    std::snprintf(name, sizeof name, "/%s_%016llx.raw", prefix, static_cast<unsigned long long>(key));
    if (FILE* f = std::fopen((screen_dump_dir + name).c_str(), "wb")) {
        std::fwrite(data, 1, size, f);
        std::fclose(f);
    }
}

void HdRenderer::on_picture(Context& c) {
    HdRenderer& r = *g_hd;
    r.picture_dest_ = (lo32(c.r[2]) + (c.dram[0x86200] ? 0x28000u : 0u)) & 0x1fffffffu;
}

void HdRenderer::on_picture_after(Context& c) {
    // The picture covers the whole frame: its HD version replaces the bank's HD copy.
    HdRenderer& r = *g_hd;
    uint32_t bank = r.picture_dest_;
    if (bank != 0x30000 && bank != 0x58000) return;
    const uint8_t* pic = &c.sram[bank];
    uint64_t key = fnv64(pic, 320 * 240 * 2);
    r.dump_raw("screen", key, pic, 320 * 240 * 2);
    const std::vector<uint32_t>* hd = r.cached(r.screen_cache_, r.screens_, key, kW, kH);
    if (!hd) return;
    Bank& b = r.bank_of(bank);
    b.hd = *hd;
    std::memcpy(b.shadow.data(), pic, 320 * 240 * 2);
    std::fill(b.owned.begin(), b.owned.end(), 1);
    b.hd_rects.clear();
}

void HdRenderer::on_portrait(Context& c) {
    HdRenderer& r = *g_hd;
    for (int i = 0; i < 4; ++i) r.portrait_args_[i] = lo32(c.r[4 + i]);
    uint32_t bank = (c.dram[0x40dc8] | c.dram[0x40dc9] << 8 | c.dram[0x40dca] << 16 |
                     static_cast<uint32_t>(c.dram[0x40dcb]) << 24) & 0x1fffffffu;
    if (bank == 0x30000 || bank == 0x58000) r.sync(c, bank);  // the averaged variant reads what is under it
}

void HdRenderer::on_portrait_after(Context& c) {
    HdRenderer& r = *g_hd;
    uint32_t bank = (c.dram[0x40dc8] | c.dram[0x40dc9] << 8 | c.dram[0x40dca] << 16 |
                     static_cast<uint32_t>(c.dram[0x40dcb]) << 24) & 0x1fffffffu;
    if (bank != 0x30000 && bank != 0x58000) return;
    constexpr int kPw = 44, kPh = 46;
    uint32_t entry = 0x5a0000u + r.portrait_args_[0] * 4;
    if (entry + 4 > c.dram.size()) return;
    uint32_t src = (c.dram[entry] | c.dram[entry + 1] << 8 | c.dram[entry + 2] << 16 |
                    static_cast<uint32_t>(c.dram[entry + 3]) << 24) - 0x88000000u + 8;
    if (src + kPw * kPh * 2 > c.dram.size()) return;
    uint64_t key = fnv64(&c.dram[src], kPw * kPh * 2);
    r.dump_raw("portrait", key, &c.dram[src], kPw * kPh * 2);
    const std::vector<uint32_t>* hd = r.cached(r.portrait_cache_, r.portraits_, key, kPw * kScale, kPh * kScale);
    if (!hd) return;
    bool averaged = r.portrait_args_[1] == 0;
    int px = static_cast<int32_t>(r.portrait_args_[2]), py = static_cast<int32_t>(r.portrait_args_[3]);
    Bank& b = r.bank_of(bank);
    const uint16_t* lo = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    for (int y = std::max(0, py); y < std::min(240, py + kPh); ++y)
        for (int x = std::max(0, px); x < std::min(320, px + kPw); ++x) {
            for (int v = 0; v < kScale; ++v) {
                const uint32_t* s = &(*hd)[((y - py) * kScale + v) * kPw * kScale + (x - px) * kScale];
                uint32_t* d = &b.hd[(y * kScale + v) * kW + x * kScale];
                for (int u = 0; u < kScale; ++u)
                    d[u] = averaged ? 0xff000000u | (((d[u] & 0xfefefe) >> 1) + ((s[u] & 0xfefefe) >> 1)) : (s[u] | 0xff000000u);
            }
            b.shadow[y * 320 + x] = lo[y * 320 + x];
            b.owned[y * 320 + x] = 1;
        }
}

bool HdRenderer::sides(const Context& c, uint32_t bank, int side_px, std::vector<uint32_t>& left, std::vector<uint32_t>& right) {
    const uint16_t* fb = reinterpret_cast<const uint16_t*>(&c.sram[bank]);
    const int sw = side_px * kScale;
    left.assign(static_cast<size_t>(sw) * kH, 0);
    right.assign(static_cast<size_t>(sw) * kH, 0);
    const auto& copies = pano_copies_[bank == 0x58000 ? 1 : 0];
    bool any = false;
    for (const PanoCopy& pc : copies) {
        const Panorama& p = *pc.pano;
        if (p.hd.empty()) continue;
        const int pw = p.w * kScale;
        for (int row = 0; row < pc.rows && row < p.h; ++row) {
            int y = pc.row0 + row;
            if (y < 0 || y >= 240) continue;
            int shown = 0;
            for (int x = 0; x < 320; ++x)
                shown += fb[y * 320 + x] == p.original[static_cast<size_t>(row) * p.stride + 4 + (pc.col0 + x) % p.w];
            if (shown < 160) continue;
            for (int sy = 0; sy < kScale; ++sy) {
                const uint32_t* src = &p.hd[static_cast<size_t>(row * kScale + sy) * pw];
                uint32_t* l = &left[static_cast<size_t>(y * kScale + sy) * sw];
                uint32_t* rr = &right[static_cast<size_t>(y * kScale + sy) * sw];
                for (int x = 0; x < sw; ++x) {
                    // Columns left of screen column 0 and right of 319, wrapping as the copy does.
                    int lc = ((pc.col0 * kScale - sw + x) % pw + pw) % pw;
                    int rc = ((pc.col0 + 320) * kScale + x) % pw;
                    l[x] = src[lc] | 0xff000000u;
                    rr[x] = src[rc] | 0xff000000u;
                }
            }
            any = true;
        }
    }
    return any;
}

const std::vector<uint32_t>& HdRenderer::frame(const Context& c, uint32_t bank) {
    sync(c, bank);
    flush_floor(c, 0), flush_floor(c, 1);
    ++epoch_;
    return bank_of(bank).hd;
}

}  // namespace ki
