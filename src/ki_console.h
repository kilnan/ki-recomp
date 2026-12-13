// In-game console for ki_play, in the style of Quake's: the key left of 1
// (or F1) drops it over the top half of the picture; the game keeps running
// behind it and its keys go to the console. Commands are registered by
// ki_play (help lists them). Enter runs, Up/Down recall, Tab completes,
// PgUp/PgDn scroll, Esc closes.
#pragma once

#include <SDL.h>

#include <functional>
#include <string>
#include <vector>

namespace ki {

class Console {
public:
    using Fn = std::function<std::string(const std::vector<std::string>& args)>;  // args[0] is the command; returns what to print
    void add(const std::string& name, const std::string& help, Fn fn);
    bool open() const { return open_; }
    void toggle();
    // Keyboard events: true if the event was for the console.
    bool handle(const SDL_Event& ev);
    // Draws over whatever the renderer shows (call every frame before SDL_RenderPresent: it slides).
    void draw(SDL_Renderer* r);
    void print(const std::string& text);  // lines split at '\n'
    void run(const std::string& line);    // several commands may be separated by ';'

private:
    struct Command { std::string name, help; Fn fn; };
    std::vector<Command> commands_;
    std::vector<std::string> lines_, history_;
    std::string input_;
    bool open_ = false, skip_text_ = false;
    float shown_ = 0;  // rows of the panel on screen, in 240ths
    int scroll_ = 0, recall_ = -1;
    Uint32 opened_at_ = 0;
};

}  // namespace ki
