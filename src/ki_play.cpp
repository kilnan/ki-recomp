// Plays the recompiled Killer Instinct program in a window (SDL2).
//
// usage: ki_play [--data <dir>] [--scale N] [--mute] [--fullscreen] [--opponent NAMES] [--stage N,...]
//        ki_play --boot <snapshot dir|rom> --disk <kinst.img> --rom <ki-l15d.u98>
//                [--sound-roms <dir>] [--scale N] [--mute]      (development)
//
// Normally the program starts like the arcade board, at the reset vector,
// from the player's MAME `kinst` set: a folder with kinst.zip (or its files)
// and kinst.chd, given with --data, dropped onto the window, or remembered
// from the last run. Every file is checked against MAME's SHA1. Sectors the
// game writes (settings, high scores) are kept in the user's preferences
// folder and put back on the next start.
//
// The guest runs on the main thread; at every VBLANK the board callback
// presents the framebuffer, reads input, queues the DCS samples produced
// during the frame and paces emulation to the arcade's refresh rate
// (6.25 MHz / (406 x 261) = 58.98 Hz).
//
// Keys (player 1): arrows move, A S D = high quick/medium/fierce,
// Z X C = low quick/medium/fierce, 1 = start, 5 = coin.
// Player 2: I J K L move, Q W E / T Y U attacks... see kKeys. F2 = service
// (test switch), Esc quits, Tab toggles unthrottled speed (no sound while on).
// Gamepads work too (Xbox layout by default, see ki_pad.cpp); G opens the
// controller setup screen. F5 saves the state, F9 loads it.
// P pauses, R resets. --opponent NAME[,NAME...] and --stage N[,N...] choose the coming
// fights (in turn, one per fight); F6 / F7 cycle the opponent / stage of the
// next fight (shown in the title bar).
#include <SDL.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ki/kinst_board.h"
#include "ki/runtime.h"
#include "ki_boot.h"
#include "ki_console.h"
#include "ki_fight.h"
#include "ki_pad.h"
#include "ki_pad_ui.h"
#include "ki_platform.h"
#ifdef _WIN32
#define execv ki::exec_quoted
#endif
#ifdef KI_HAVE_FILES
#include "ki_files.h"
#endif
#ifdef KI_HAVE_HD
#include "ki_hd.h"
#endif

namespace {

struct KeyBit {
    SDL_Scancode key;
    int player;  // 1 or 2
    uint32_t bit;
};

// Bits of the P1/P2 ports (active low), MAME kinst.cpp INPUT_PORTS_START(kinst).
const KeyBit kKeys[] = {
    {SDL_SCANCODE_A, 1, 0x001},     {SDL_SCANCODE_S, 1, 0x002},     {SDL_SCANCODE_D, 1, 0x004},
    {SDL_SCANCODE_Z, 1, 0x008},     {SDL_SCANCODE_X, 1, 0x010},     {SDL_SCANCODE_C, 1, 0x020},
    {SDL_SCANCODE_UP, 1, 0x040},    {SDL_SCANCODE_DOWN, 1, 0x080},  {SDL_SCANCODE_LEFT, 1, 0x100},
    {SDL_SCANCODE_RIGHT, 1, 0x200}, {SDL_SCANCODE_1, 1, 0x400},     {SDL_SCANCODE_5, 1, 0x800},
    {SDL_SCANCODE_F2, 1, 0x1000},   // service mode (test switch)
    {SDL_SCANCODE_Q, 2, 0x001},     {SDL_SCANCODE_W, 2, 0x002},     {SDL_SCANCODE_E, 2, 0x004},
    {SDL_SCANCODE_T, 2, 0x008},     {SDL_SCANCODE_Y, 2, 0x010},     {SDL_SCANCODE_U, 2, 0x020},
    {SDL_SCANCODE_I, 2, 0x040},     {SDL_SCANCODE_K, 2, 0x080},     {SDL_SCANCODE_J, 2, 0x100},
    {SDL_SCANCODE_L, 2, 0x200},     {SDL_SCANCODE_2, 2, 0x400},     {SDL_SCANCODE_6, 2, 0x800},
};

constexpr double kFrameSeconds = 1.0 / (6.25e6 / (406.0 * 261.0));
constexpr const char* kTitle = "Killer Instinct (recompiled)";
constexpr int kWideW = 427;  // 240 * 16 / 9

void write_ppm_file(const std::string& path, const std::vector<uint8_t>& rgb, int w, int h) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "P6\n%d %d\n255\n", w, h);
        std::fwrite(rgb.data(), 1, rgb.size(), f);
        std::fclose(f);
    }
}

std::string pref_path() {
    char* p = SDL_GetPrefPath("kilnan", "KIRecompiled");
    std::string s = p ? p : "./";
    SDL_free(p);
    return s;
}

std::string read_text(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

void write_text(const std::string& path, const std::string& text) {
    std::ofstream f(path);
    f << text << "\n";
}

// Disk sectors written by the game: [u32 lba][512 bytes] records.
void apply_saved_sectors(const std::string& path, std::vector<uint8_t>& disk) {
    std::ifstream f(path, std::ios::binary);
    uint8_t rec[4 + 512];
    while (f.read(reinterpret_cast<char*>(rec), sizeof rec)) {
        uint32_t lba = rec[0] | rec[1] << 8 | rec[2] << 16 | static_cast<uint32_t>(rec[3]) << 24;
        if ((static_cast<uint64_t>(lba) + 1) * 512 <= disk.size()) std::memcpy(&disk[lba * 512ull], rec + 4, 512);
    }
}

void save_sectors(const std::string& path, const ki::KinstBoard& board, const std::vector<uint32_t>& earlier) {
    std::vector<uint32_t> all = earlier;
    all.insert(all.end(), board.written_sectors().begin(), board.written_sectors().end());
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        for (uint32_t lba : all) {
            uint8_t head[4] = {static_cast<uint8_t>(lba), static_cast<uint8_t>(lba >> 8),
                               static_cast<uint8_t>(lba >> 16), static_cast<uint8_t>(lba >> 24)};
            f.write(reinterpret_cast<const char*>(head), 4);
            f.write(reinterpret_cast<const char*>(&board.disk()[lba * 512ull]), 512);
        }
    }
    ki::replace_file(tmp, path);
}

std::vector<uint32_t> saved_lbas(const std::string& path) {
    std::vector<uint32_t> out;
    std::ifstream f(path, std::ios::binary);
    uint8_t rec[4 + 512];
    while (f.read(reinterpret_cast<char*>(rec), sizeof rec))
        out.push_back(rec[0] | rec[1] << 8 | rec[2] << 16 | static_cast<uint32_t>(rec[3]) << 24);
    return out;
}

}  // namespace

char** g_argv = nullptr;  // for the reset key

int main(int argc, char** argv) {
    g_argv = argv;
    std::string boot, disk, rom, sound_roms, data, hd_pack, model3d;
    int model3d_look = 0;
    std::string scenery3d;
    std::string console_start;  // --console "cmd; cmd": run when the game starts
    static ki::FightChoice fight;
    std::string aspect_arg;
    int scale = 3;
    bool mute = false;
    bool fullscreen = false;  // --fullscreen; F11 or Alt+Enter switch while playing
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k == "--mute") { mute = true; continue; }
        if (k == "--fullscreen") { fullscreen = true; continue; }
        if (i + 1 >= argc) break;
        std::string v = argv[++i];
        if (k == "--boot") boot = v;
        else if (k == "--disk") disk = v;
        else if (k == "--rom") rom = v;
        else if (k == "--scale") scale = std::stoi(v);
        else if (k == "--sound-roms") sound_roms = v;
        else if (k == "--data") data = v;
        else if (k == "--hd-pack") hd_pack = v;
        else if (k == "--console") console_start = v;
        else if (k == "--scenery") scenery3d = v;  // with --model3d: a .k3s set standing on the sky stage's floor (9 switches)
        else if (k == "--model3d-look") model3d_look = std::stoi(v);  // 0 arcade, 1 dark steel (7 switches)
        else if (k == "--model3d") model3d = v;  // with --hd-pack: a .k3d model drawn in place of its sprites (3 switches)
        else if (k == "--aspect") aspect_arg = v;  // 16:9 or 4:3 (remembered; V switches while playing)
        else if (k == "--opponent" && !ki::parse_characters(v, fight.opponents)) {
            std::fprintf(stderr, "--opponent: names or numbers 0-10 (jago combo spinal thunder glacius fulgore cinder sabrewulf orchid riptor eyedol)\n");
            return 1;
        } else if (k == "--stage" && !ki::parse_numbers(v, ki::kStageCount, fight.stages)) {
            std::fprintf(stderr, "--stage: numbers 0-15\n");
            return 1;
        }
    }
    ki::install_fight_choice(&fight);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    int window_w = 320 * scale, window_h = 240 * scale;
#ifdef _WIN32
    // The manifest makes the process per-monitor DPI aware, so window sizes
    // are in pixels: at 200% display scaling 960x720 would be half as large
    // as on macOS, where it is in points. Scale by the display's DPI (96 is
    // 100%), but stay within the screen's usable area.
    float dpi = 0;
    if (SDL_GetDisplayDPI(0, nullptr, &dpi, nullptr) == 0 && dpi > 96.f) {
        window_w = static_cast<int>(window_w * dpi / 96.f);
        window_h = static_cast<int>(window_h * dpi / 96.f);
        SDL_Rect usable;
        if (SDL_GetDisplayUsableBounds(0, &usable) == 0 && usable.h > 0) {
            const int max_h = usable.h * 9 / 10;  // room for the title bar
            if (window_h > max_h) {
                window_w = window_w * max_h / window_h;
                window_h = max_h;
            }
        }
    }
#endif
    SDL_Window* window = SDL_CreateWindow(kTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, window_w,
                                          window_h, SDL_WINDOW_RESIZABLE);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    // 16:9: the 4:3 picture in the middle of a 427x240 view; the sides show a
    // blurred, darkened copy of the picture ("ambient"). V switches, remembered.
    bool wide = read_text(pref_path() + "aspect.txt") == "16:9";
    if (!aspect_arg.empty()) wide = aspect_arg == "16:9";
    auto set_aspect = [&](bool w) {
        wide = w;
        SDL_RenderSetLogicalSize(renderer, wide ? kWideW : 320, 240);
        int ww = 0, wh = 0;
        SDL_GetWindowSize(window, &ww, &wh);
        if (!(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)))
            SDL_SetWindowSize(window, wh * (wide ? kWideW : 320) / 240, wh);
        write_text(pref_path() + "aspect.txt", wide ? "16:9" : "4:3");
    };
    set_aspect(wide);
    // Full screen: a borderless window the size of the desktop (the display mode is not changed),
    // the picture letterboxed by the logical size.
    auto set_fullscreen = [&](bool on) {
        SDL_SetWindowFullscreen(window, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
    };
    if (fullscreen) set_fullscreen(true);
    SDL_Texture* ambient = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, 40, 30);
    SDL_SetTextureScaleMode(ambient, SDL_ScaleModeLinear);
    SDL_Texture* texture =
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, 320, 240);
    SDL_Texture* hd_texture = nullptr;  // 4x picture when an HD pack is loaded (H toggles)

    // ---- the game's files ----
    std::vector<uint8_t> disk_image, boot_rom;
    std::vector<std::vector<uint8_t>> sound;
    const bool dev = !boot.empty();
    std::string saves;  // file with the sectors the game wrote (player mode only)
    std::vector<uint32_t> earlier_saves;
    if (dev) {
        if (disk.empty() || rom.empty()) {
            std::fprintf(stderr, "usage: %s --boot <dir|rom> --disk <img> --rom <u98> [--sound-roms <dir>]\n", argv[0]);
            return 2;
        }
        disk_image = ki::read_file_or_die(disk);
        boot_rom = ki::read_file_or_die(rom);
        if (sound_roms.empty()) {
            size_t slash = rom.find_last_of(ki::kPathSeparators);
            sound_roms = slash == std::string::npos ? "." : rom.substr(0, slash);
        }
        if (FILE* f = std::fopen((sound_roms + "/u10-l1").c_str(), "rb")) {
            std::fclose(f);
            sound = ki::read_sound_roms_or_die(sound_roms);
        }
    } else {
#ifdef KI_HAVE_FILES
        const std::string prefs = pref_path();
        if (data.empty()) data = read_text(prefs + "data_dir.txt");
        ki::GameFiles files;
        std::string error;
        bool ok = !data.empty() && ki::load_game_files(data, files, error, prefs);
        if (!ok) {
            std::string msg =
                (data.empty() ? std::string("Drag the folder with your MAME 'kinst' set onto this window.")
                              : "The game files in " + data + " cannot be used:\n" + error +
                                    "\n\nDrag another folder onto this window.") +
                "\n\nThe folder must contain kinst.zip (BIOS v1.5d) and kinst.chd (or a .zip with it).";
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, kTitle, msg.c_str(), window);
            SDL_SetWindowTitle(window, "Killer Instinct (recompiled): drop the kinst folder here");
            SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
            while (!ok) {
                SDL_RenderClear(renderer);
                SDL_RenderPresent(renderer);
                SDL_Event ev;
                if (!SDL_WaitEvent(&ev)) continue;
                if (ev.type == SDL_QUIT) return 0;
                if (ev.type != SDL_DROPFILE) continue;
                std::string dropped = ev.drop.file;
                SDL_free(ev.drop.file);
                // A dropped file (kinst.zip, kinst.chd) stands for its folder.
                if (!ki::load_game_files(dropped, files, error, prefs)) {
                    size_t slash = dropped.find_last_of(ki::kPathSeparators);
                    std::string parent = slash == std::string::npos ? dropped : dropped.substr(0, slash);
                    std::string e2;
                    if (ki::load_game_files(parent, files, e2, prefs)) dropped = parent;
                    else {
                        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, kTitle, error.c_str(), window);
                        continue;
                    }
                }
                data = dropped;
                ok = true;
            }
            SDL_SetWindowTitle(window, kTitle);
        }
        std::error_code ec;
        std::string absolute = std::filesystem::absolute(data, ec).lexically_normal().string();
        write_text(prefs + "data_dir.txt", ec ? data : absolute);
        disk_image = std::move(files.disk);
        boot_rom = std::move(files.boot_rom);
        sound = std::move(files.sound_roms);
        saves = prefs + "disk_writes.bin";
        earlier_saves = saved_lbas(saves);
        apply_saved_sectors(saves, disk_image);
#else
        std::fprintf(stderr, "built without KI_WITH_CHD: use --boot/--disk/--rom\n");
        return 2;
#endif
    }

    static ki::Context c;
    // --boot rom (and player mode): start at the reset vector, like the real board.
    const bool cold = !dev || boot == "rom";
    uint32_t entry = cold ? ki::cold_reset(c) : ki::load_boot_state(c, boot);
    static ki::KinstBoard board(std::move(disk_image), std::move(boot_rom));
    c.io = &board;
    if (cold) board.set_cycles_to_vblank(0);
    static std::unique_ptr<ki::Dcs> dcs;
    SDL_AudioDeviceID audio = 0;
    if (!sound.empty()) {
        dcs = std::make_unique<ki::Dcs>(sound);
        board.dcs = dcs.get();
        if (!mute) {
            // KI's DCS program drives the DAC at 31250 Hz; SDL converts to the device rate.
            SDL_AudioSpec want{};
            want.freq = 31250;
            want.format = AUDIO_S16SYS;
            want.channels = 1;
            want.samples = 1024;
            audio = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
            if (!audio) std::fprintf(stderr, "no audio: %s\n", SDL_GetError());
            else SDL_PauseAudioDevice(audio, 0);
        }
    }

#ifdef KI_HAVE_HD
    static ki::HdRenderer hd;
    static ki::Model3d model;
    static std::vector<std::unique_ptr<ki::Model3d>> more_models;  // --model3d A.k3d,B.k3d: one per character (and those the console loaded)
    static std::vector<std::pair<std::string, ki::Model3d*>> shown_models;  // the further models in use: file, model
    const std::string model_dir = model3d.find_first_of(ki::kPathSeparators) == std::string::npos ? "." : model3d.substr(0, model3d.find_last_of(ki::kPathSeparators, model3d.find(',')));
    const std::string first_model = model3d.substr(0, model3d.find(','));
    bool hd_on = false;
    if (!hd_pack.empty()) {
        if (hd.load_pack(hd_pack)) {
            hd.attach();
            hd_on = true;
            hd_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                           ki::HdRenderer::kW, ki::HdRenderer::kH);
            std::fprintf(stderr, "HD pack: %zu sprites, %zu shapes (H switches HD on and off)\n", hd.pack_size(), hd.shape_count());
            if (!model3d.empty()) {
                std::string others;
                if (size_t c = model3d.find(','); c != std::string::npos) others = model3d.substr(c + 1), model3d.resize(c);
                if (model.load(model3d)) {
                    hd.set_model(&model);
                    for (size_t i = 0; i < others.size();) {
                        size_t j = std::min(others.find(',', i), others.size());
                        auto m = std::make_unique<ki::Model3d>();
                        if (m->load(others.substr(i, j - i))) hd.add_model(m.get()), shown_models.push_back({others.substr(i, j - i), m.get()}), more_models.push_back(std::move(m));
                        else std::fprintf(stderr, "no 3D model in %s\n", others.substr(i, j - i).c_str());
                        i = j + 1;
                    }
                    model.look = std::clamp(model3d_look, 0, ki::Model3d::kLooks - 1);
                    // --scenery A.k3s[,B.k3s...]: the first is loaded now, the others when their stage comes up.
                    for (size_t i = 0, n = 0; i < scenery3d.size(); ++n) {
                        size_t j = std::min(scenery3d.find(',', i), scenery3d.size());
                        const std::string one = scenery3d.substr(i, j - i);
                        if (n) model.add_stage_file(one);
                        else if (!model.load_scenery(one)) std::fprintf(stderr, "no 3D scenery in %s\n", one.c_str());
                        i = j + 1;
                    }
                    std::fprintf(stderr, "3D model: %zu poses, drawn on the %s (3 switches it on and off, 4 the in-between poses, 7 the look)\n", model.pose_count(), model.on_gpu() ? "GPU" : "CPU");
                } else {
                    std::fprintf(stderr, "no 3D model in %s\n", model3d.c_str());
                }
            }
        } else {
            std::fprintf(stderr, "no HD pack in %s\n", hd_pack.c_str());
        }
    }
#endif
    static ki::SaveState state;  // F5 / F9
    state.bind(board, dcs.get(), sound);

    bool turbo = false;
    std::vector<SDL_GameController*> pads;  // opened as SDL reports them (SDL_CONTROLLERDEVICEADDED)
    uint64_t saved_writes = 0;
    uint64_t title_reset_frame = 0;
    auto save = [&]() {
        if (!saves.empty() && board.disk_writes() != saved_writes) {
            save_sectors(saves, board, earlier_saves);
            saved_writes = board.disk_writes();
        }
    };
    auto next_frame = std::chrono::steady_clock::now();
    bool paused = false;
    // Controller bindings: G opens the setup screen (game paused meanwhile).
    static std::vector<ki::pad::Action> pad_actions = ki::pad::load_bindings(pref_path() + "pad_map.txt");
    static ki::pad::SetupScreen pad_setup(pad_actions, pref_path() + "pad_map.txt");
    static ki::Console console;  // the key left of 1, or F1
    auto present = [&](ki::Context& ctx) {
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        auto rgb = board.framebuffer_rgb(ctx);
        const SDL_FRect game{wide ? (kWideW - 320) / 2.0f : 0.0f, 0.0f, 320.0f, 240.0f};
        if (wide) {
            // Ambient sides: the picture averaged down to 40x30, stretched over the
            // whole view (the linear filter blurs it), then darkened.
            std::vector<uint8_t> small(40 * 30 * 3);
            for (int y = 0; y < 30; ++y)
                for (int x = 0; x < 40; ++x)
                    for (int ch = 0; ch < 3; ++ch) {
                        int sum = 0;
                        for (int yy = 0; yy < 8; ++yy)
                            for (int xx = 0; xx < 8; ++xx) sum += rgb[((y * 8 + yy) * 320 + x * 8 + xx) * 3 + ch];
                        small[(y * 40 + x) * 3 + ch] = static_cast<uint8_t>(sum / 64);
                    }
            SDL_UpdateTexture(ambient, nullptr, small.data(), 40 * 3);
            // Each side continues the picture's outer columns (blurred by the
            // linear filter), fading to dark towards the window's edge.
            const SDL_Rect left_src{0, 0, 2, 30}, right_src{38, 0, 2, 30};
            const SDL_FRect left_dst{0.0f, 0.0f, game.x, 240.0f}, right_dst{game.x + 320.0f, 0.0f, game.x, 240.0f};
            SDL_RenderCopyF(renderer, ambient, &left_src, &left_dst);
            SDL_RenderCopyF(renderer, ambient, &right_src, &right_dst);
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            const int side = static_cast<int>(game.x);
            for (int x = 0; x < side; ++x) {
                Uint8 a = static_cast<Uint8>(60 + 170 * (side - x) / side);  // darker away from the picture
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, a);
                SDL_RenderDrawLine(renderer, x, 0, x, 239);
                SDL_RenderDrawLine(renderer, kWideW - 1 - x, 0, kWideW - 1 - x, 239);
            }
        }
#ifdef KI_HAVE_HD
        // The HD copy is kept up to date even when not shown, so H switches instantly.
        if (hd_texture) {
            const std::vector<uint32_t>& px = hd.frame(ctx, board.displayed_bank());
            if (hd_on) {
                // 16:9 on stages drawn from a wide panorama: the real sky and
                // buildings beyond the picture's edges, over the ambient fill.
                static std::vector<uint32_t> left, right;
                static SDL_Texture* side_tex[2] = {};
                constexpr int kSide = 54;
                if (wide && hd.sides(ctx, board.displayed_bank(), kSide, left, right)) {
                    for (int i = 0; i < 2; ++i) {
                        if (!side_tex[i]) {
                            side_tex[i] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                                            kSide * ki::HdRenderer::kScale, ki::HdRenderer::kH);
                            SDL_SetTextureBlendMode(side_tex[i], SDL_BLENDMODE_BLEND);
                        }
                        SDL_UpdateTexture(side_tex[i], nullptr, (i ? right : left).data(), kSide * ki::HdRenderer::kScale * 4);
                    }
                    const SDL_FRect l{game.x - kSide, 0.0f, static_cast<float>(kSide), 240.0f}, r{game.x + 320.0f, 0.0f, static_cast<float>(kSide), 240.0f};
                    SDL_RenderCopyF(renderer, side_tex[0], nullptr, &l);
                    SDL_RenderCopyF(renderer, side_tex[1], nullptr, &r);
                }
                SDL_UpdateTexture(hd_texture, nullptr, px.data(), ki::HdRenderer::kW * 4);
                SDL_RenderCopyF(renderer, hd_texture, nullptr, &game);
            }
        }
        if (!hd_on)
#endif
        {
            SDL_UpdateTexture(texture, nullptr, rgb.data(), 320 * 3);
            SDL_RenderCopyF(renderer, texture, nullptr, &game);
        }
        // The setup screen is laid out for the 4:3 area.
        SDL_Rect area{static_cast<int>(game.x), 0, 320, 240};
        SDL_RenderSetViewport(renderer, &area);
        pad_setup.draw(renderer, pads);
        SDL_RenderSetViewport(renderer, nullptr);
        console.draw(renderer);
        SDL_RenderPresent(renderer);
    };
    auto on_off = [](const std::vector<std::string>& a, bool& v) {
        if (a.size() > 1) v = a[1] == "on" || a[1] == "1";
        else v = !v;
        return a[0] + (v ? ": on" : ": off");
    };
    auto next_fight = [&]() {
        return std::string("next fight: opponent ") + (fight.opponents.empty() ? "(game)" : ki::kCharacterNames[fight.opponents[0]]) + ", stage " +
               (fight.stages.empty() ? "(game)" : std::to_string(fight.stages[0]));
    };
    console.add("pause", "stops the game and resumes it (also P)", [&](const std::vector<std::string>& a) {
        on_off(a, paused);
        if (audio) SDL_PauseAudioDevice(audio, paused ? 1 : 0);
        return std::string(paused ? "paused" : "running");
    });
    console.add("turbo", "[on|off] runs as fast as it can (also Tab)", [&](const std::vector<std::string>& a) { return on_off(a, turbo); });
    console.add("aspect", "4:3 | 16:9", [&](const std::vector<std::string>& a) {
        if (a.size() > 1) set_aspect(a[1] == "16:9");
        return std::string(wide ? "16:9" : "4:3");
    });
    console.add("stage", "N | game: the stage of the next fight (0-15)", [&](const std::vector<std::string>& a) {
        if (a.size() > 1) {
            fight.stages.clear();
            if (a[1] != "game" && !ki::parse_numbers(a[1], ki::kStageCount, fight.stages)) return std::string("stage 0-15, or game");
            fight.fights = 0;
        }
        return next_fight();
    });
    console.add("opponent", "NAME | game: the opponent of the next fight", [&](const std::vector<std::string>& a) {
        if (a.size() > 1) {
            fight.opponents.clear();
            if (a[1] != "game" && !ki::parse_characters(a[1], fight.opponents)) {
                std::string names = "one of:";
                for (const char* n : ki::kCharacterNames) names += std::string(" ") + n;
                return names;
            }
            fight.fights = 0;
        }
        return next_fight();
    });
    console.add("reset", "restarts the game", [&](const std::vector<std::string>&) {
        save();
        if (audio) SDL_CloseAudioDevice(audio);
        SDL_Quit();
        execv(g_argv[0], g_argv);
        return std::string("reset failed");
    });
    console.add("quit", "closes the game", [&](const std::vector<std::string>&) {
        save();
        SDL_Quit();
        std::exit(0);
        return std::string();
    });
#ifdef KI_HAVE_HD
    console.add("hd", "[on|off] the HD pack (also H)", [&](const std::vector<std::string>& a) { return hd_texture ? on_off(a, hd_on) : std::string("no HD pack"); });
    console.add("3d", "[on|off] the 3D fighters (also 3)", [&](const std::vector<std::string>& a) { return on_off(a, model.on); });
    console.add("stage3d", "[on|off] the 3D stages (also 9)", [&](const std::vector<std::string>& a) { return on_off(a, model.scenery); });
    console.add("floor3d", "[on|off] the 3D floor (also 8)", [&](const std::vector<std::string>& a) { return on_off(a, model.floor3d); });
    console.add("interp", "[on|off] the in-between poses (also 4)", [&](const std::vector<std::string>& a) { return on_off(a, model.interpolate); });
    console.add("light", "dynamic | classic | fx on|off: how the 3D fighters are lit (also KI_LIGHT, KI_LIGHT_FX)", [&](const std::vector<std::string>& a) {
        ki::SceneLight& sl = ki::scene_light();
        if (a.size() >= 2 && a[1] == "dynamic") sl.dynamic = true;
        else if (a.size() >= 2 && a[1] == "classic") sl.dynamic = false;
        else if (a.size() >= 3 && a[1] == "fx") sl.fx = a[2] != "off";
        else if (a.size() >= 2) return std::string("light dynamic | classic | fx on|off");
        return std::string("light ") + (sl.dynamic ? "dynamic" : "classic") + ", effect lights " + (sl.fx ? "on" : "off");
    });
    console.add("look", "N: the first model's look (also 7)", [&](const std::vector<std::string>& a) {
        if (a.size() > 1) model.look = std::clamp(std::atoi(a[1].c_str()), 0, ki::Model3d::kLooks - 1);
        return "look " + std::to_string(model.look);
    });
    console.add("models", "the 3D models in use and those in their folder", [&](const std::vector<std::string>&) {
        std::string out = "in use: " + first_model;
        for (const auto& m : shown_models) out += ", " + m.first;
        std::error_code ec;
        std::vector<std::string> names;
        for (const auto& e : std::filesystem::directory_iterator(model_dir, ec))
            if (e.path().extension() == ".k3d") names.push_back(e.path().stem().string());
        std::sort(names.begin(), names.end());
        out += "\nin " + model_dir + ":";
        for (const std::string& n : names) out += " " + n;
        return out;
    });
    console.add("model", "NAME: loads NAME.k3d in place of the model of the same fighter", [&](const std::vector<std::string>& a) {
        if (a.size() < 2) return std::string("model NAME (models lists them)");
        if (model.pose_count() == 0) return std::string("start with --model3d first");
        std::string file = a[1].find_first_of(ki::kPathSeparators) != std::string::npos ? a[1] : model_dir + "/" + a[1];
        if (file.size() < 4 || file.compare(file.size() - 4, 4, ".k3d") != 0) file += ".k3d";
        static std::unordered_map<std::string, ki::Model3d*> loaded;  // every model loaded stays: going back to one is immediate
        for (const auto& m : shown_models) loaded.emplace(m.first, m.second);
        ki::Model3d* m = nullptr;
        if (auto it = loaded.find(file); it != loaded.end()) {
            m = it->second;
        } else {
            auto fresh = std::make_unique<ki::Model3d>();
            if (!fresh->load(file)) return "no 3D model in " + file;
            m = fresh.get();
            loaded.emplace(file, m);
            more_models.push_back(std::move(fresh));
        }
        if (m->same_character(model)) return std::string("the first model (") + first_model + ") cannot be changed while running: it also draws the stage";
        for (auto& s : shown_models)
            if (s.second == m) return file + " is already in use";
        for (auto& s : shown_models)
            if (s.second->same_character(*m)) {
                std::string was = s.first;
                hd.replace_model(s.second, m);
                s = {file, m};
                return file + " in place of " + was + " (" + std::to_string(m->pose_count()) + " poses)";
            }
        hd.add_model(m);
        shown_models.push_back({file, m});
        return file + " added (" + std::to_string(m->pose_count()) + " poses)";
    });
#endif
    if (!console_start.empty()) console.run(console_start);
    board.on_vblank = [&](ki::Context& ctx, uint64_t frame) {
        SDL_Event ev;
        for (bool first = true; first || paused || pad_setup.open(); first = false) {
            if (!first) {
                // Paused: the frame stays on screen (H still switches HD, to compare), the game does not run.
                present(ctx);
                SDL_Delay(16);
                next_frame = std::chrono::steady_clock::now();
            }
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEREMOVED || ev.type == SDL_QUIT) {
                    // handled below even while the setup screen is open
                } else if (console.handle(ev)) {
                    continue;
                } else if (pad_setup.handle(ev)) {
                    continue;
                } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_G) {
                    pad_setup.toggle();
                    continue;
                }
                if (ev.type == SDL_QUIT || (ev.type == SDL_KEYDOWN && ev.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) {
                    save();
                    SDL_Quit();
                    std::exit(0);
                }
                if (ev.type == SDL_KEYDOWN && ev.key.keysym.scancode == SDL_SCANCODE_TAB && !ev.key.repeat) turbo = !turbo;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat &&
                    (ev.key.keysym.scancode == SDL_SCANCODE_F11 ||
                     (ev.key.keysym.scancode == SDL_SCANCODE_RETURN && (ev.key.keysym.mod & KMOD_ALT))))
                    set_fullscreen(!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP));
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat &&
                    (ev.key.keysym.scancode == SDL_SCANCODE_F6 || ev.key.keysym.scancode == SDL_SCANCODE_F7)) {
                    // Next fight: off -> 0 -> 1 ... -> off. Replaces any --opponent / --stage list.
                    bool opp = ev.key.keysym.scancode == SDL_SCANCODE_F6;
                    std::vector<int>& list = opp ? fight.opponents : fight.stages;
                    int limit = opp ? 11 : ki::kStageCount;
                    int next = list.size() == 1 ? list[0] + 1 : 0;
                    list.clear();
                    if (next < limit) list.push_back(next);
                    fight.fights = 0;
                    std::string t = std::string(kTitle) + ": next fight: opponent " +
                                    (fight.opponents.empty() ? "(game)" : ki::kCharacterNames[fight.opponents[0]]) +
                                    ", stage " + (fight.stages.empty() ? "(game)" : std::to_string(fight.stages[0]));
                    SDL_SetWindowTitle(window, t.c_str());
                }
#ifdef KI_HAVE_HD
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_M && hd_texture) {
                    // Diagnostics: the sprites recently drawn without HD, and the two pictures.
                    std::string base = pref_path() + "hd_report";
                    if (FILE* f = std::fopen((base + ".txt").c_str(), "w")) {
                        hd.dump_recent_misses(f);
                        std::fclose(f);
                    }
                    write_ppm_file(base + "_original.ppm", board.framebuffer_rgb(ctx), 320, 240);
                    const std::vector<uint32_t>& px = hd.frame(ctx, board.displayed_bank());
                    std::vector<uint8_t> rgb(px.size() * 3);
                    for (size_t i = 0; i < px.size(); ++i)
                        rgb[3 * i] = px[i] >> 16, rgb[3 * i + 1] = px[i] >> 8, rgb[3 * i + 2] = px[i];
                    write_ppm_file(base + "_hd.ppm", rgb, ki::HdRenderer::kW, ki::HdRenderer::kH);
                    SDL_SetWindowTitle(window, ("Killer Instinct (recompiled): report in " + base + ".txt").c_str());
                }
#endif
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_R) {
                    // Reset: like switching the board off and on (same arguments).
                    save();
                    if (audio) SDL_CloseAudioDevice(audio);
                    SDL_Quit();
                    execv(g_argv[0], g_argv);
                    std::perror("reset");
                    std::exit(1);
                }
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_V) set_aspect(!wide);
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_P) {
                    paused = !paused;
                    if (audio) SDL_PauseAudioDevice(audio, paused ? 1 : 0);
                    SDL_SetWindowTitle(window, paused ? "Killer Instinct (recompiled): paused (P resumes)" : kTitle);
                }
#ifdef KI_HAVE_HD
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_H && hd_texture)
                    hd_on = !hd_on;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_3) model.on = !model.on;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_4) model.interpolate = !model.interpolate;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_8) model.floor3d = !model.floor3d;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_9) model.scenery = !model.scenery;
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_7) model.look = (model.look + 1) % ki::Model3d::kLooks;
#endif
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_F5)
                    state.request(ctx);  // taken at the next dispatcher entry
                if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.keysym.scancode == SDL_SCANCODE_F9 && state.valid())
                    throw ki::LoadStateRequest{};
                if (ev.type == SDL_CONTROLLERDEVICEADDED) {
                    if (SDL_GameController* pad = SDL_GameControllerOpen(ev.cdevice.which)) pads.push_back(pad);
                }
                if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                    for (SDL_GameController*& pad : pads)
                        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == ev.cdevice.which) {
                            SDL_GameControllerClose(pad);
                            pad = nullptr;
                        }
                    pads.erase(std::remove(pads.begin(), pads.end(), nullptr), pads.end());
                }
            }
        }
        if (frame % 600 == 0) save();  // every ~10 s, if the game wrote anything
        if (state.just_saved()) {
            SDL_SetWindowTitle(window, "Killer Instinct (recompiled): state saved (F9 loads it)");
            title_reset_frame = frame + 120;
        }
        if (title_reset_frame && frame >= title_reset_frame) {
            SDL_SetWindowTitle(window, kTitle);
            title_reset_frame = 0;
        }
        const Uint8* keys = SDL_GetKeyboardState(nullptr);
        uint32_t p1 = 0xffffffff, p2 = 0xffffffff;
        for (const KeyBit& k : kKeys)
            if (keys[k.key] && !console.open()) (k.player == 1 ? p1 : p2) &= ~k.bit;  // the console takes the keyboard
        int player = 0;
        for (SDL_GameController* pad : pads)
            if (pad && SDL_GameControllerGetAttached(pad) && player < 2) (player++ == 0 ? p1 : p2) &= ~ki::pad::pressed(pad, pad_actions);
        board.p1 = p1;
        board.p2 = p2;

        if (dcs) {
            std::vector<int16_t>& pcm = dcs->samples();
            // Drop audio in turbo mode, or if the queue backs up past 200 ms.
            if (audio && !turbo && SDL_GetQueuedAudioSize(audio) < 31250 * 2 / 5)
                SDL_QueueAudio(audio, pcm.data(), static_cast<Uint32>(pcm.size() * sizeof(int16_t)));
            pcm.clear();
        }
        if (!turbo || frame % 8 == 0) present(ctx);
        if (!turbo) {
            next_frame += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(kFrameSeconds));
            // Follow the audio clock: when more than ~60 ms are queued, slow down slightly.
            if (audio && SDL_GetQueuedAudioSize(audio) > 31250 * 2 * 6 / 100)
                next_frame += std::chrono::microseconds(500);
            auto now = std::chrono::steady_clock::now();
            if (next_frame > now) std::this_thread::sleep_until(next_frame);
            else if (now - next_frame > std::chrono::milliseconds(100)) next_frame = now;  // fell behind: resync
        }
    };
    ki::schedule(c);
    bool ok = false;
    for (;;) {
        try {
            ok = ki::run_entry(c, entry);
            break;
        } catch (const ki::LoadStateRequest&) {
            entry = state.restore(c);
            if (audio) SDL_ClearQueuedAudio(audio);
            next_frame = std::chrono::steady_clock::now();
            SDL_SetWindowTitle(window, "Killer Instinct (recompiled): state loaded");
        }
    }
    save();
    if (!ok)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kTitle,
                                 "The recompiled program stopped on an unexpected guest fault "
                                 "(details on the terminal).",
                                 window);
    SDL_Quit();
    return ok ? 0 : 1;
}
