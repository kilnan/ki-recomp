#include "ki_console.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

#include "ki_pad_ui.h"

namespace ki {

namespace {
constexpr float kPx = 0.5f;          // a font pixel, in 240ths of the picture's height
constexpr float kLine = 5.0f;        // line pitch
constexpr float kHeight = 126.0f;    // the open panel
constexpr size_t kKeep = 400;        // lines remembered

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}
}  // namespace

void Console::add(const std::string& name, const std::string& help, Fn fn) { commands_.push_back({name, help, std::move(fn)}); }

void Console::toggle() {
    open_ = !open_;
    recall_ = -1;
    if (open_) {
        SDL_StartTextInput();
        opened_at_ = SDL_GetTicks();
        if (lines_.empty()) print("KI console. Type help for the commands.");
    } else {
        SDL_StopTextInput();
    }
}

void Console::print(const std::string& text) {
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) std::fprintf(stderr, "console: %s\n", l.c_str()), lines_.push_back(l);
    if (lines_.size() > kKeep) lines_.erase(lines_.begin(), lines_.begin() + static_cast<long>(lines_.size() - kKeep));
    scroll_ = 0;
}

void Console::run(const std::string& line) {
    std::istringstream in(line);
    for (std::string one; std::getline(in, one, ';');) {
        std::vector<std::string> args = split(one);
        if (args.empty()) continue;
        print("> " + one);
        if (args[0] == "help") {
            for (const Command& c : commands_) print("  " + c.name + std::string(c.name.size() < 10 ? 10 - c.name.size() : 1, ' ') + c.help);
            print("  clear     empties the console");
            continue;
        }
        if (args[0] == "clear") {
            lines_.clear();
            continue;
        }
        auto it = std::find_if(commands_.begin(), commands_.end(), [&](const Command& c) { return c.name == args[0]; });
        if (it == commands_.end()) print("unknown command: " + args[0] + " (help lists them)");
        else if (std::string out = it->fn(args); !out.empty()) print(out);
    }
}

bool Console::handle(const SDL_Event& ev) {
    if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
        SDL_Scancode sc = ev.key.keysym.scancode;
        if (sc == SDL_SCANCODE_GRAVE || sc == SDL_SCANCODE_NONUSBACKSLASH || sc == SDL_SCANCODE_F1) {
            toggle();
            skip_text_ = open_;  // the key's own character
            return true;
        }
    }
    if (!open_) return false;
    if (ev.type == SDL_TEXTINPUT) {
        if (skip_text_ && SDL_GetTicks() - opened_at_ < 100) return true;
        skip_text_ = false;
        for (const char* p = ev.text.text; *p; ++p)
            if (static_cast<unsigned char>(*p) >= 32 && static_cast<unsigned char>(*p) < 127 && input_.size() < 200) input_ += *p;
        return true;
    }
    if (ev.type == SDL_KEYUP || ev.type == SDL_TEXTEDITING) return true;
    if (ev.type != SDL_KEYDOWN) return false;
    switch (ev.key.keysym.scancode) {
        case SDL_SCANCODE_ESCAPE: toggle(); break;
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER:
            if (!input_.empty()) {
                if (history_.empty() || history_.back() != input_) history_.push_back(input_);
                std::string line = input_;
                input_.clear();
                recall_ = -1;
                run(line);
            }
            break;
        case SDL_SCANCODE_BACKSPACE:
            if (!input_.empty()) input_.pop_back();
            break;
        case SDL_SCANCODE_UP:
            if (!history_.empty()) {
                recall_ = recall_ < 0 ? static_cast<int>(history_.size()) - 1 : std::max(0, recall_ - 1);
                input_ = history_[static_cast<size_t>(recall_)];
            }
            break;
        case SDL_SCANCODE_DOWN:
            if (recall_ >= 0) {
                if (++recall_ >= static_cast<int>(history_.size())) recall_ = -1, input_.clear();
                else input_ = history_[static_cast<size_t>(recall_)];
            }
            break;
        case SDL_SCANCODE_TAB: {
            if (input_.empty() || input_.find(' ') != std::string::npos) break;
            std::vector<std::string> hits;
            for (const Command& c : commands_)
                if (c.name.compare(0, input_.size(), input_) == 0) hits.push_back(c.name);
            if (hits.size() == 1) {
                input_ = hits[0] + " ";
            } else if (hits.size() > 1) {
                std::string all;
                for (const std::string& h : hits) all += h + "  ";
                print(all);
            }
            break;
        }
        case SDL_SCANCODE_PAGEUP: scroll_ = std::min(scroll_ + 8, std::max(0, static_cast<int>(lines_.size()) - 4)); break;
        case SDL_SCANCODE_PAGEDOWN: scroll_ = std::max(0, scroll_ - 8); break;
        default: break;
    }
    return true;
}

void Console::draw(SDL_Renderer* r) {
    shown_ += std::clamp((open_ ? kHeight : 0.0f) - shown_, -14.0f, 14.0f);
    if (shown_ <= 0) return;
    int lw = 0, lh = 0;
    SDL_RenderGetLogicalSize(r, &lw, &lh);
    if (lw == 0) SDL_GetRendererOutputSize(r, &lw, &lh), lw = lw * 240 / std::max(1, lh);
    const float w = static_cast<float>(lw), bottom = shown_;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 6, 8, 22, 222);
    SDL_FRect panel{0, 0, w, bottom};
    SDL_RenderFillRectF(r, &panel);
    SDL_SetRenderDrawColor(r, 250, 190, 40, 255);
    SDL_FRect edge{0, bottom - 1, w, 1};
    SDL_RenderFillRectF(r, &edge);
    const size_t columns = static_cast<size_t>((w - 8) / (6 * kPx));
    const SDL_Color white{225, 225, 230, 255}, yellow{250, 210, 60, 255}, grey{150, 160, 190, 255};
    // The input line, with a blinking cursor; a long line shows its end.
    std::string in = "] " + input_ + (SDL_GetTicks() / 300 % 2 ? "_" : " ");
    if (in.size() > columns) in = in.substr(in.size() - columns);
    float y = bottom - 3 - kLine;
    pad::draw_text(r, 4, y, in, kPx, yellow);
    for (int i = static_cast<int>(lines_.size()) - 1 - scroll_; i >= 0 && y - kLine > 0; --i) {
        const std::string& l = lines_[static_cast<size_t>(i)];
        // Long lines wrap; the wrapped parts are drawn bottom up.
        const size_t parts = l.empty() ? 1 : (l.size() + columns - 1) / columns;
        for (size_t p = parts; p-- > 0 && y - kLine > 0;) {
            y -= kLine;
            pad::draw_text(r, 4, y, l.substr(p * columns, columns), kPx, l.compare(0, 2, "> ") == 0 ? grey : white);
        }
    }
}

}  // namespace ki
