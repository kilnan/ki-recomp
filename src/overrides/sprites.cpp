// Overrides around sprite and stage drawing (built with --override, see CMakeLists.txt).
#include "ki/hooks.h"
#include "recompiled.h"

namespace ki::gen {

// The scaled sprite blitter: lets the host observe each sprite drawn, then
// draws it with the recompiled original.
void func_880107a8(ki::Context& c) {
    if (ki::hooks::sprite) ki::hooks::sprite(c);
    func_880107a8_original(c);
    // The translation ends in tail calls (j to other parts of the blitter):
    // finish them here, so the "after" hook sees the sprite drawn. The call
    // site would run them next anyway.
    ki::drain(c);
    if (ki::hooks::sprite_after) ki::hooks::sprite_after(c);
}

// The stage panorama copy (sky and buildings of some stages): lets the host
// replace what was copied with its HD panorama.
void func_88018c98(ki::Context& c) {
    if (ki::hooks::panorama) ki::hooks::panorama(c);
    func_88018c98_original(c);
    ki::drain(c);
    if (ki::hooks::panorama_after) ki::hooks::panorama_after(c);
}

// The pre-rendered stage renderer (whole screen from a stage frame).
void func_88030b9c(ki::Context& c) {
    if (ki::hooks::prerendered) ki::hooks::prerendered(c);
    func_88030b9c_original(c);
    ki::drain(c);
    if (ki::hooks::prerendered_after) ki::hooks::prerendered_after(c);
}

}  // namespace ki::gen

namespace ki::gen {

// Set-up step of the pre-rendered renderer (its source pointer is final after it).
void func_8803108c(ki::Context& c) {
    if (ki::hooks::prerendered_setup) ki::hooks::prerendered_setup(c);
    func_8803108c_original(c);
    ki::drain(c);
    if (ki::hooks::prerendered_setup_after) ki::hooks::prerendered_setup_after(c);
}

// The end-of-fight screen (saved, darkened frame under the text).
void func_88023008(ki::Context& c) {
    func_88023008_original(c);
    ki::drain(c);
    if (ki::hooks::screen_save_after) ki::hooks::screen_save_after(c);
}

void func_8802309c(ki::Context& c) {
    func_8802309c_original(c);
    ki::drain(c);
    if (ki::hooks::screen_restore_after) ki::hooks::screen_restore_after(c);
}

// Full-screen RLE picture (the select screen's background).
void func_8800c598(ki::Context& c) {
    if (ki::hooks::picture) ki::hooks::picture(c);
    func_8800c598_original(c);
    ki::drain(c);
    if (ki::hooks::picture_after) ki::hooks::picture_after(c);
}

// Whole-screen darkening.
void func_8800153c(ki::Context& c) {
    if (ki::hooks::tint) ki::hooks::tint(c);
    func_8800153c_original(c);
    ki::drain(c);
    if (ki::hooks::tint_after) ki::hooks::tint_after(c);
}

// Select-screen portrait.
void func_880250f4(ki::Context& c) {
    if (ki::hooks::portrait) ki::hooks::portrait(c);
    func_880250f4_original(c);
    ki::drain(c);
    if (ki::hooks::portrait_after) ki::hooks::portrait_after(c);
}

}  // namespace ki::gen

namespace ki::gen {

// Polygon span routines (floors and other textured polygons): host hooks around each.
#define KI_SPAN_OVERRIDE(addr)                                        \
    void func_##addr(ki::Context& c) {                               \
        if (ki::hooks::span) ki::hooks::span(c, 0x##addr);           \
        func_##addr##_original(c);                                    \
        ki::drain(c);                                                 \
        if (ki::hooks::span_after) ki::hooks::span_after(c, 0x##addr); \
    }
KI_SPAN_OVERRIDE(8801aa00)
KI_SPAN_OVERRIDE(8801aaf0)
KI_SPAN_OVERRIDE(8801abe0)
KI_SPAN_OVERRIDE(8801ad14)
KI_SPAN_OVERRIDE(8801ae48)
KI_SPAN_OVERRIDE(8801af80)
KI_SPAN_OVERRIDE(8801b9ac)
KI_SPAN_OVERRIDE(8801baec)
KI_SPAN_OVERRIDE(8801bc28)
KI_SPAN_OVERRIDE(8801bd68)
KI_SPAN_OVERRIDE(8801c740)
KI_SPAN_OVERRIDE(8801c820)
KI_SPAN_OVERRIDE(8801c900)
KI_SPAN_OVERRIDE(8801ca10)
KI_SPAN_OVERRIDE(8801cb1c)
KI_SPAN_OVERRIDE(8801cc30)
#undef KI_SPAN_OVERRIDE

}  // namespace ki::gen
