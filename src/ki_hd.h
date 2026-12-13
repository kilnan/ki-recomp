// HD sprite rendering for ki_play: the game still draws its 320x240
// framebuffers; next to each one a 4x copy is kept, where sprites with an HD
// replacement are drawn in high resolution and everything else is upscaled
// from the original pixels, in drawing order.
//
// An HD pack is a folder with index.txt ("key image ox oy w h" per line, from
// ki_run --extract-sprites keys.txt) and one <image>.ki4 per image (tools/hd/).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "ki/runtime.h"

#include "ki_model3d.h"

#include <cmath>

namespace ki {

class HdRenderer {
public:
    static constexpr int kScale = 4, kW = 320 * kScale, kH = 240 * kScale;

    // Loads the pack's index; images are read when first drawn. False if no pack.
    bool load_pack(const std::string& dir);
    size_t pack_size() const { return pack_.size(); }
    size_t shape_count() const { return shapes_.size(); }
    // A 3D model drawn in place of the sprites it has a pose for (not owned).
    void set_model(Model3d* m) { model_ = m; }
    void add_model(Model3d* m) { more_models_.push_back(m); }
    void replace_model(Model3d* old, Model3d* m) { for (Model3d*& x : more_models_) if (x == old) x = m; }  // another model for the same fighter (not the first)  // further fighters; the first also draws floors and stages
    size_t sequence_count() const { return sequences_.size(); }
    // Installs the sprite hooks (one renderer at a time).
    void attach();
    void detach();
    // The HD picture of a framebuffer (SRAM offset 0x30000 or 0x58000), ARGB8888, kW x kH.
    const std::vector<uint32_t>& frame(const Context& c, uint32_t bank);
    // 16:9: what lies beyond the left and right edge of that picture, side_px
    // original pixels wide each (side_px * kScale x kH, ARGB; alpha 0 where
    // nothing is known). Filled from the stage panoramas copied this frame.
    // Only rows where the panorama shows at least half of the picture's width
    // are extended (not those the floor or the HUD cover).
    bool sides(const Context& c, uint32_t bank, int side_px, std::vector<uint32_t>& left, std::vector<uint32_t>& right);
    unsigned hd_sprites_drawn() const { return hd_drawn_; }
    // Blitter calls with no HD image, per header and mode (to find what a pack misses).
    void print_misses(FILE* f) const;
    // The misses of the last frames only (cleared by each call), with each sprite's palette.
    void dump_recent_misses(FILE* f);
    uint64_t panorama_pixels_hd() const { return pano_hd_; }
    uint64_t panorama_pixels_kept() const { return pano_kept_; }
    uint64_t prerendered_blocks_hd() const { return pre_blocks_hd_; }
    uint64_t prerendered_blocks_kept() const { return pre_blocks_kept_; }

private:
    struct Image {
        std::string file;
        int ox = 0, oy = 0, w = 0, h = 0;  // placement at scale 1, in original pixels
        bool loaded = false, missing = false;
        int iw = 0, ih = 0;
        std::vector<uint32_t> argb;
        // For recolouring (shapes.txt): the original's palette and palette entry per pixel (.kix).
        std::string kix_file;
        bool kix_loaded = false;
        std::vector<uint8_t> palette, entries;
    };
    struct Rect {
        int x0, y0, x1, y1;  // original pixels, inclusive
    };
    struct Bank {
        std::vector<uint16_t> shadow = std::vector<uint16_t>(320 * 240, 0xffff);
        std::vector<uint32_t> hd = std::vector<uint32_t>(kW * kH, 0xff000000u);
        // Where HD images were drawn: the HD copy there no longer matches the
        // shadow, so it is upscaled again when the game next draws this bank.
        std::vector<Rect> hd_rects;
        std::vector<uint8_t> owned = std::vector<uint8_t>(320 * 240, 0);  // pixel shows an HD image, not its upscale
    };
    // Dynamic light (ki_model3d.h, SceneLight): taken from the picture at the
    // first model drawn in each frame; effects drawn as sprites give point lights.
    void light_frame(Bank& b);
    void effect_light(const uint16_t* lo, const uint16_t* before, int x0, int y0, int x1, int y1, int owner);
    void publish_lights();
    uint64_t light_epoch_ = ~0ull, fx_epoch_ = 0;
    struct FxLight { float x, y, z, reach, r, g, b, k; };
    std::vector<FxLight> fx_;
    void add_fx(const FxLight& n);
    struct Pending { FxLight light; int slot; uint64_t epoch; };
    std::vector<Pending> pending_;
    std::vector<float> env_lin_;  // the picture behind the fighters, kEnvW x kEnvH linear RGB, smoothed over frames
    float fire_[7] = {};          // the stage's fire this frame (x, row, depth, reach, colour); fire_[3] 0: none
public:
    bool light_trace = std::getenv("KI_LIGHT_TRACE") != nullptr;
private:
    void upscale_pixel(Bank& b, const uint16_t* lo, int x, int y);
    std::vector<uint8_t> scratch_;
    std::vector<uint32_t> span_tex_, span_sum_;  // on_span_after: one sub-row's texels and their running sums
    void invalidate(const Context& c, uint32_t bank);
    // A stage panorama (panoramas.txt): its original pixels (to tell where the
    // game drew over its copy) and the HD picture, (w * 4) x (h * 4).
    struct Panorama {
        std::string file;
        int w = 0, stride = 0, h = 0;
        bool loaded = false;
        std::vector<uint16_t> original;
        std::vector<uint32_t> hd;
    };
    // A pre-rendered stage (prerendered.txt): HD pictures of its 320x240 frames,
    // read when first used. The originals are taken from DRAM (the stage file).
    struct Prerendered {
        std::string prefix;
        int frames = 0;
        std::vector<std::vector<uint32_t>> hd;  // per frame, (320 * 4) x (240 * 4), empty until loaded
        std::vector<bool> tried;
    };
    static void on_prerendered(Context& c);
    static void on_prerendered_setup(Context& c);
    static void on_prerendered_setup_before(Context& c);
    // Per row of blocks of the current renderer call: where its pixels come from.
    struct PreRow {
        bool staged = false;          // from the 320x8 row built at 0x8002ce00 (else gp points into the frames)
        uint32_t gp = 0;              // the row's source (staging or frame) as the loop uses it
        uint32_t f2 = 0;              // staged: the address chunk indices are relative to
        int chunk[160] = {};          // staged: source pixel (in the tall frames picture) of each 4x4 chunk
        uint16_t original[320 * 8];   // staged: the row as built
    };
    std::vector<PreRow> pre_rows_;
    uint64_t stage3d_epoch_ = 0;  // the last frame a 3D set was drawn as the stage
    uint32_t pre_first_f0_ = 0, pre_first_f1_ = 0, pre_first_f2_ = 0;
    uint32_t pre_f0_ = 0, pre_f1_ = 0, pre_f2_ = 0, pre_k0_row_ = 0;
    int32_t pre_f4_ = 0;
    static void on_prerendered_after(Context& c);
    std::unordered_map<uint64_t, Prerendered> prerendered_;  // key: FNV of frame 0's first 8 rows
    uint32_t pre_dest_ = 0, pre_gp_ = 0, pre_s7_ = 0;
    int pre_k_ = 0, pre_v0_ = 0;
    uint64_t pre_blocks_hd_ = 0, pre_blocks_kept_ = 0;
    static void on_screen_save(Context& c);
    static void on_screen_restore(Context& c);
    void put_saved_screen(const Context& c);
    std::vector<uint32_t> saved_screen_;  // HD of the darkened frame saved at 0x884a0000
    // Full-screen pictures copied from 0x884a0000 (screens.txt: key of the
    // 320x240 picture -> screen_<key>.ki4), e.g. the winner portraits.
    std::unordered_map<uint64_t, std::string> screens_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> screen_cache_;
    // Full-screen RLE pictures (hooks::picture: screens.txt keys too, FNV of the 320x240 result) and the
    // select-screen portraits (hooks::portrait; portraits.txt: key of the 44x46 source -> portrait_<key>.ki4).
    static void on_picture(Context& c);
    static void on_picture_after(Context& c);
    static void on_tint(Context& c);
    static void on_tint_after(Context& c);
    uint32_t tint_bank_ = 0, tint_sub_ = 0;
    static void on_portrait(Context& c);
    static void on_portrait_after(Context& c);
    uint32_t picture_dest_ = 0;
    uint32_t portrait_args_[4] = {};
    std::unordered_map<uint64_t, std::string> portraits_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> portrait_cache_;
    const std::vector<uint32_t>* cached(std::unordered_map<uint64_t, std::vector<uint32_t>>& cache,
                                        const std::unordered_map<uint64_t, std::string>& files, uint64_t key, int w, int h);
    void dump_raw(const char* prefix, uint64_t key, const uint8_t* data, size_t size);
public:
    std::string screen_dump_dir;  // ki_run: write each new picture copied from 0x884a0000 here (and RLE pictures, portraits)
private:
    // Polygon spans of the 3D floors (stages 6-9, hooks::span): 0x8801c740 and its mirror 0x8801c820 fill
    // rows with a 1D texture; redrawn here at 4x from the call's own edges and texture steps.
    static void on_span(Context& c, unsigned addr);
    static void on_span_after(Context& c, unsigned addr);
    uint32_t span_regs_[32] = {};
    uint64_t span_rows_hd_ = 0;
    // For 3D models: where the polygon floor is on screen this frame, per bank,
    // and the blitter's Y of each fighter's last shadow.
    std::vector<uint8_t> floor_mask_[2];
    uint64_t floor_epoch_[2] = {~0ull, ~0ull};
    double ground_y_[2] = {std::nan(""), std::nan("")};
    // The sky stage's floor polygons of the frame being drawn, per bank, and their colours.
    struct FloorPoly { int32_t a0, a1, a2, a3, t0, t1; };
    std::vector<FloorPoly> floor_polys_[2];
    uint32_t floor_ramp_ = 0;
    uint64_t floor_tiles_epoch_ = ~0ull - 8;
    double floor_across_ = 0;
    uint64_t floor_across_epoch_ = 0;
    void flush_floor(const Context& c, int bank_index);
public:
    uint64_t span_rows_hd() const { return span_rows_hd_; }
private:
    static void on_panorama(Context& c);
    static void on_panorama_after(Context& c);
    bool load_panorama(Panorama& p);
    std::unordered_map<uint64_t, Panorama> panoramas_;  // key: FNV of the first row
    struct PanoCopy {
        const Panorama* pano;
        int row0, rows, col0;
    };
    std::vector<PanoCopy> pano_copies_[2];  // per framebuffer, this frame's panorama copies
    uint64_t pano_epoch_[2] = {~0ull, ~0ull};
    uint32_t pano_regs_[6] = {};                      // v0 v1 a0 a1 a2 a3 at the copy's entry
    static void on_before(Context& c);
    static void on_after(Context& c);
    Bank& bank_of(uint32_t offset) { return banks_[offset == 0x58000 ? 1 : 0]; }
    void sync(const Context& c, uint32_t bank);  // upscale what changed since the last sync
public:
    // Per original pixel of the bank: 1 if it shows an HD image, 0 if only upscaled (after frame()).
    const std::vector<uint8_t>& owned(uint32_t bank) { return bank_of(bank).owned; }
private:
    bool load(Image& im);
    bool load_kix(Image& im);
    // The HD image of `base` (same shape) for the palette now in the zero page, cached.
    Image* recoloured(const Context& c, Image& base);
    void draw(Bank& b, const Image& im, int x0, int y0, int x1, int y1, bool mirror);
    Model3d* model_ = nullptr;
    std::vector<Model3d*> more_models_;

    // Sequences (sequences.txt): an animation whose sprites the game holds for
    // several frames, drawn with one HD image per displayed frame (in-betweens).
    // Frame t of a sequence expects the game to draw keys[t]. Candidates are the
    // sequences consistent with what the game drew so far, each at a position
    // that moves one frame per displayed frame, forwards or backwards (the idle
    // loop also runs backwards), resyncing on the frames that draw the same key.
    struct Sequence {
        std::vector<uint64_t> keys;
        std::vector<Image> images;
        bool loop = false;
        // The palette it was made with (from its sprites' .kix) and the entries
        // they use: drawn with another palette (player 2, another costume, a
        // flash) the in-betweens are recoloured.
        std::vector<uint8_t> palette;
        bool used[128] = {};
    };
    struct SeqCursor {
        int seq, pos, dir;
    };
    // slot: whose sprite it is (0 player 1, 1 anything else), each with its own cursors.
    Image* sequence_image(uint64_t key, int slot);
    Image* sequence_recoloured(const Context& c, Image& im, const Sequence& sq);
    Image* sequence_other_palette(const Context& c, int slot);
    std::vector<Sequence> sequences_;
    std::unordered_map<uint64_t, std::vector<int>> sequences_by_key_;
    std::vector<std::vector<uint8_t>> sequence_palettes_;  // distinct Sequence::palette
    std::vector<SeqCursor> seq_cursors_[2];
    uint64_t seq_epoch_[2] = {};
    std::unordered_map<uint64_t, std::vector<int16_t>> seq_luts_;  // (palette, palette) -> sequence_recoloured()'s table
    int seq_last_ = -1;  // the sequence sequence_image() drew from

    std::string dir_;
    std::unordered_map<uint64_t, Image> pack_;
    std::unordered_map<uint64_t, Image> shapes_;    // shape key -> base image
    std::unordered_map<uint64_t, Image> variants_;  // (base image, palette) -> recoloured
    Bank banks_[2];
    // the current blitter call
    uint64_t key_ = 0, shape_ = 0;
    uint32_t bank_ = 0, last_bank_ = ~0u;
    uint64_t epoch_ = 0, last_epoch_ = 0;  // frames shown (frame() calls)
    int32_t s7_ = 0, t8_ = 0, t1_ = 4096, t3_ = 4096, t4_ = 2, mode_ = 0, a0_ = 0;
    unsigned hd_drawn_ = 0;
    uint64_t pano_hd_ = 0, pano_kept_ = 0;
public:
    uint64_t hits_exact_ = 0, hits_shape_ = 0;  // sprites drawn in HD: exact key / recoloured shape
    uint64_t hits_sequence_ = 0;                 // ... / in-between of a sequence
private:  // panorama pixels replaced / left to the game
    uint32_t header_ = 0;
    std::unordered_map<uint64_t, unsigned> misses_;  // header << 32 | mode -> calls
    struct RecentMiss {
        uint32_t header;
        int mode;
        uint64_t key, shape;
        uint8_t palette[0x100];
    };
    std::vector<RecentMiss> recent_;  // last ~200 misses
};

}  // namespace ki
