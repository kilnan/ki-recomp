// GPU renderer of ki_model3d: an offscreen OpenGL context (macOS: CGL, no
// window; Windows: WGL on a hidden window, ki_gl_win32.h), the model drawn with skinning in the vertex shader and a metal /
// roughness / normal-mapped material, 4x MSAA, read back into the HD picture.
#include "ki_model3d.h"

#if (defined(__APPLE__) || defined(_WIN32)) && !defined(KI_MODEL3D_NO_GL)
#ifdef __APPLE__
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#else  // Windows: the same context through WGL, the functions loaded from the driver
#include "ki_gl_win32.h"
using CGLContextObj = ki::wgl::Context*;
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ki {

struct Model3dGpu {
    CGLContextObj ctx = nullptr;
    GLuint vao = 0, vbo = 0, ebo = 0, prog = 0, tex[3] = {0, 0, 0}, mask = 0, floor_prog = 0, floor_vao = 0;
    GLuint sc_prog = 0, sc_vao = 0, sc_vbo = 0, sc_ebo = 0, sc_tex = 0, st_prog = 0, st_floor = 0;
    GLsizei sc_indices = 0;
    GLuint fbo = 0, rb_colour = 0, rb_depth = 0, fbo_resolve = 0, rb_resolve = 0;
    int fw = 0, fh = 0, bones = 0;
    GLsizei indices = 0;
    GLint u_skin = -1, u_mu = -1, u_mv = -1, u_xf = -1, u_target = -1, u_mirror = -1, u_tune = -1;
    GLuint env_tex = 0;  // SceneLight::env, sent when its version changes
    uint64_t env_version = 0;
};

namespace {

const char* kVertex = R"(#version 410 core
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in ivec4 a_bone;
layout(location = 4) in vec4 a_weight;
uniform vec4 u_skin[192];  // 3 rows per bone
uniform vec4 u_mu, u_mv, u_xf, u_target;  // xf: X, Y, sx, sy; target: w, h, scale, 0
uniform float u_mirror;
uniform float u_glow[64];
out vec3 v_pos;
out vec3 v_nrm;
out vec2 v_uv;
out float v_glow;
out float v_height;
uniform int u_pass;  // 0 model, 1 its reflection in the floor, 2 its shadow on the floor
uniform vec4 u_floor;  // floor height in model space, shadow direction (x, y per unit of height)
void main() {
    vec3 P = vec3(0.0), N = vec3(0.0);
    vec4 p = vec4(a_pos, 1.0);
    float glow = 0.0;
    for (int k = 0; k < 4; ++k) {
        int b = a_bone[k] * 3;
        float w = a_weight[k];
        glow += w * u_glow[a_bone[k]];
        P += w * vec3(dot(u_skin[b], p), dot(u_skin[b + 1], p), dot(u_skin[b + 2], p));
        N += w * vec3(dot(u_skin[b].xyz, a_nrm), dot(u_skin[b + 1].xyz, a_nrm), dot(u_skin[b + 2].xyz, a_nrm));
    }
    float height = P.z - u_floor.x;
    if (u_pass == 1) P.z = u_floor.x - height, N.z = -N.z;
    if (u_pass == 2) P.xy -= u_floor.yz * height * vec2(u_mirror, 1.0), P.z = u_floor.x;
    float u = dot(u_mu, vec4(P, 1.0)), v = dot(u_mv, vec4(P, 1.0));
    float gx = u_mirror < 0.0 ? u_xf.x - (u + 1.0) * u_xf.z + 1.0 : u_xf.x + (u + 1.0) * u_xf.z - 1.0;
    float gy = u_xf.y + v * u_xf.w;
    // Row 0 of the picture at the bottom of the framebuffer: read back top first.
    gl_Position = vec4(gx * u_target.z / u_target.x * 2.0 - 1.0, gy * u_target.z / u_target.y * 2.0 - 1.0, clamp(P.y / 4.0, -1.0, 1.0), 1.0);
    v_pos = P;
    v_nrm = N;
    v_uv = a_uv;
    v_glow = glow;
    v_height = height;
}
)";

// World: x to the right of the screen, y into it, z up; the viewer looks
// slightly down. The lights are fixed on the screen, so a mirrored fighter is
// lit from the same side.
const char* kFragment = R"(#version 410 core
in vec3 v_pos;
in vec3 v_nrm;
in vec2 v_uv;
in float v_glow;
in float v_height;
uniform int u_pass;
uniform vec4 u_ground;  // reflection strength, shadow darkness, 1 if the floor mask is to be used
uniform vec4 u_target;
uniform sampler2D t_mask;  // where the floor is, per game pixel
uniform sampler2D t_colour, t_orm, t_normal;
uniform float u_mirror;
uniform vec4 u_tune;  // exposure, normal strength, environment, rim
uniform vec4 u_tune2;  // metal look, blade glow, look 0: luminance from which the texture is a plate (from, to)
uniform float u_look;
// Dynamic light (SceneLight): u_dyn 1. Ambient from the stage picture (L1
// harmonics), reflections of a small copy of it, four directional lights
// coloured by it, and point lights in game pixels (x, row, depth; reach).
uniform float u_dyn;
uniform vec3 u_sh[4];
uniform vec3 u_ldir[4], u_lcol[4];
uniform sampler2D t_env;
uniform vec4 u_pl[8];
uniform vec3 u_plc[8];
uniform int u_npl;
uniform vec2 u_px;  // HD pixels per game pixel, game pixels per model unit
uniform vec4 u_dtune;  // the picture in reflections: strength, saturation; soft boxes' strength
out vec4 o_colour;
const float PI = 3.14159265;
vec3 envpic(vec3 d, float rough) {
    // The picture stands for the half of the sphere behind the fighters; the
    // half behind the viewer is the same, mirrored and dimmer.
    float back = d.y >= 0.0 ? 1.0 : u_dtune.w;
    vec2 t = vec2(0.5 + atan(d.x, abs(d.y)) / PI, 0.5 - asin(clamp(d.z, -1.0, 1.0)) / (0.9 * PI));
    return pow(textureLod(t_env, clamp(t, 0.0, 1.0), rough * 5.0).rgb, vec3(2.2)) * back;
}
// What the fighters reflect: that picture, and the soft boxes of the classic
// arena (key above in front, two strips behind) in the scene's colours.
vec3 envdyn(vec3 d, float rough) {
    vec3 c = envpic(d, rough);
    c = mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, u_dtune.y) * u_dtune.x;
    float box = smoothstep(0.93 - rough * 0.5, 1.0, dot(d, u_ldir[0])) * u_dtune.z;
    c += u_lcol[0] * (1.9 / 3.2) * box * (1.0 - rough * 0.6);
    float s1 = smoothstep(0.90 - rough * 0.4, 0.99, dot(d, u_ldir[3]));
    c += u_lcol[3] * (0.9 / 2.2) * s1 * (1.0 - rough * 0.6);
    float s2 = smoothstep(0.90 - rough * 0.4, 0.99, dot(d, u_ldir[2]));
    c += u_lcol[2] * (0.6 / 3.0) * s2 * (1.0 - rough * 0.6);
    return c;
}
vec3 env(vec3 d, float rough) {
    // A dark arena: dim ground, a cool sky brighter towards the horizon behind
    // the viewer, and a wide soft light above and in front.
    float up = d.z;
    vec3 sky = mix(vec3(0.20, 0.23, 0.30), vec3(0.05, 0.06, 0.10), clamp(up, 0.0, 1.0));
    vec3 ground = mix(vec3(0.10, 0.085, 0.075), vec3(0.03, 0.025, 0.02), clamp(-up, 0.0, 1.0));
    vec3 c = mix(ground, sky, smoothstep(-0.15 - rough * 0.5, 0.15 + rough * 0.5, up));
    float box = smoothstep(0.93 - rough * 0.5, 1.0, dot(d, normalize(vec3(-0.35, -0.55, 0.75))));
    c += vec3(1.9, 1.75, 1.55) * box * (1.0 - rough * 0.6);
    float strip = smoothstep(0.90 - rough * 0.4, 0.99, dot(d, normalize(vec3(0.8, 0.45, 0.35))));
    c += vec3(0.9, 0.55, 0.3) * strip * (1.0 - rough * 0.6);
    float strip2 = smoothstep(0.90 - rough * 0.4, 0.99, dot(d, normalize(vec3(-0.75, 0.55, 0.4))));
    c += vec3(0.35, 0.55, 1.0) * strip2 * (1.0 - rough * 0.6);
    return c;
}
float ggx(float nh, float a) { float a2 = a * a, d = nh * nh * (a2 - 1.0) + 1.0; return a2 / (PI * d * d); }
float smith(float nv, float nl, float a) { float k = (a + 1.0) * (a + 1.0) / 8.0; return (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k)); }
vec3 light(vec3 N, vec3 V, vec3 L, vec3 colour, vec3 albedo, vec3 F0, float metal, float rough) {
    float nl = max(dot(N, L), 0.0);
    if (nl <= 0.0) return vec3(0.0);
    vec3 H = normalize(V + L);
    float nv = max(dot(N, V), 1e-3), nh = max(dot(N, H), 0.0), vh = max(dot(V, H), 0.0);
    vec3 F = F0 + (1.0 - F0) * pow(1.0 - vh, 5.0);
    vec3 spec = F * ggx(nh, rough * rough) * smith(nv, nl, rough) / (4.0 * nv * nl + 1e-4);
    return ((1.0 - F) * (1.0 - metal) * albedo / PI + spec) * colour * nl;
}
void main() {
    if (u_pass != 0) {
        if (v_height < 0.0) discard;  // below the floor
        if (u_ground.z > 0.5 && texture(t_mask, gl_FragCoord.xy / u_target.xy).r < 0.5) discard;
    }
    if (u_pass == 2) {
        o_colour = vec4(0.0, 0.0, 0.0, u_ground.y * (1.0 - 0.6 * smoothstep(0.8, 3.0, v_height)));
        return;
    }
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec4 base = texture(t_colour, uv);
    vec3 albedo = pow(base.rgb, vec3(2.2));
    vec3 orm = texture(t_orm, uv).rgb;
    // The painted texture decides the material, as the armour is grey metal
    // and the rest black rubber: grey and not too dark = polished steel.
    float mx = max(albedo.r, max(albedo.g, albedo.b)), mn = min(albedo.r, min(albedo.g, albedo.b)), sat = mx > 1e-4 ? (mx - mn) / mx : 0.0;
    float steel = (1.0 - smoothstep(0.35, 0.6, sat)) * smoothstep(0.02, 0.10, mx);
    float lum = dot(albedo, vec3(0.2126, 0.7152, 0.0722)), metal, rough;
    if (u_look < 0.5) {
        // Look 0, "arcade": grey armour plates, metallic but not mirror-like,
        // with black joints, as in the original sprites.
        float plate = steel * smoothstep(u_tune2.z, u_tune2.w, lum);
        metal = 0.65 * plate, rough = clamp(mix(0.62, 0.38, plate) * mix(0.9, 1.1, orm.g), 0.2, 1.0);
        albedo = mix(albedo * 0.22, pow(vec3(lum), vec3(0.70)) * 0.95 * vec3(0.95, 0.99, 1.05), plate * u_tune2.x);
    } else if (u_look > 1.5) {
        // Look 2, "plain": the model's own textures.
        metal = orm.b, rough = clamp(orm.g, 0.2, 1.0);
    } else {
        // Look 1, "dark steel": everything grey is polished metal.
        metal = max(steel, orm.b * 0.5), rough = clamp(mix(0.55, 0.22, steel) * mix(0.8, 1.2, orm.g), 0.16, 1.0);
        albedo = mix(albedo, pow(vec3(lum), vec3(0.8)) * vec3(0.90, 0.96, 1.06), steel * u_tune2.x);  // cool, lightened: the texture has shading painted in
    }
    float blade = (u_look > 1.5 ? 0.0 : v_glow) * (u_look < 0.5 ? smoothstep(0.16, 0.40, lum) : smoothstep(0.30, 0.60, lum)) * (1.0 - smoothstep(0.30, 0.55, sat));
    // Normal map without stored tangents: the frame comes from the derivatives.
    vec3 N = normalize(v_nrm);
    vec3 tn = texture(t_normal, uv).xyz * 2.0 - 1.0;
    tn.xy *= u_tune.y;
    vec3 dp1 = dFdx(v_pos), dp2 = dFdy(v_pos);
    vec2 d1 = dFdx(v_uv), d2 = dFdy(v_uv);
    vec3 dp2p = cross(dp2, N), dp1p = cross(N, dp1);
    vec3 T = dp2p * d1.x + dp1p * d2.x, B = dp2p * d1.y + dp1p * d2.y;
    float im = inversesqrt(max(max(dot(T, T), dot(B, B)), 1e-20));
    N = normalize(mat3(T * im, B * im, N) * tn);
    N.x *= u_mirror;
    vec3 V = normalize(vec3(0.0, -0.974, 0.225));
    if (dot(N, V) < 0.0) N = reflect(N, V) * -1.0;  // back-facing after perturbation or on thin parts
    vec3 F0 = mix(vec3(0.04), albedo, metal);
    vec3 c = vec3(0.0);
    float nv = max(dot(N, V), 0.0);
    vec3 Fr = F0 + (max(vec3(1.0 - rough), F0) - F0) * pow(1.0 - nv, 5.0);
    vec3 R = reflect(-V, N);
    if (u_dyn < 0.5) {  // classic: fixed studio lights, the same on every stage
        c += light(N, V, normalize(vec3(-0.45, -0.60, 0.66)), vec3(1.00, 0.95, 0.88) * 3.2, albedo, F0, metal, rough);            // key
        c += light(N, V, normalize(vec3(0.75, -0.60, 0.10)), vec3(0.70, 0.82, 1.00) * 0.7, albedo, F0, metal, rough);             // fill
        c += light(N, V, normalize(vec3(-0.62, 0.66, 0.42)), vec3(0.45, 0.65, 1.00) * 3.0 * u_tune.w, albedo, F0, metal, rough);  // rim, blue
        c += light(N, V, normalize(vec3(0.70, 0.62, 0.35)), vec3(1.00, 0.60, 0.35) * 2.2 * u_tune.w, albedo, F0, metal, rough);   // rim, orange
        c += (1.0 - Fr) * (1.0 - metal) * albedo * env(N, 1.0) * u_tune.z;
        c += Fr * env(R, rough) * u_tune.z;
    } else {
        for (int k = 0; k < 4; ++k) c += light(N, V, u_ldir[k], u_lcol[k] * (k >= 2 ? u_tune.w : 1.0), albedo, F0, metal, rough);
        vec3 irr = max(u_sh[0] + N.x * u_sh[1] + N.y * u_sh[2] + N.z * u_sh[3], vec3(0.0));
        c += (1.0 - Fr) * (1.0 - metal) * albedo * irr * u_tune.z;
        c += Fr * envdyn(R, rough) * u_tune.z;
        // Point lights: the fragment in game pixels (x, row, depth into the screen).
        vec3 fp = vec3(gl_FragCoord.xy / u_px.x, v_pos.y * u_px.y);
        for (int i = 0; i < u_npl; ++i) {
            vec3 d = vec3(u_pl[i].x - fp.x, u_pl[i].z - fp.z, fp.y - u_pl[i].y);
            float d2 = dot(d, d), fall = 1.0 / (1.0 + d2 / (u_pl[i].w * u_pl[i].w));
            vec3 L = d * inversesqrt(max(d2, 1e-4));
            c += light(N, V, L, u_plc[i] * fall, albedo, F0, metal, rough);
            c += albedo * u_plc[i] * fall * 0.06 * (1.0 - metal * 0.5);  // a little wraps round
        }
    }
    c = mix(c, vec3(0.10, 0.55, 1.0) * (1.2 + 3.0 * pow(1.0 - nv, 2.0)) + vec3(0.5, 0.8, 1.0) * lum, min(1.0, blade * u_tune2.y * (u_look < 0.5 ? 1.6 : 1.0)));  // plasma blades
    c *= u_tune.x * (u_look < 0.5 ? 0.85 : 1.0);
    c = clamp((c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14), 0.0, 1.0);  // ACES fit
    o_colour = vec4(pow(c, vec3(1.0 / 2.2)), 1.0);
    if (u_pass == 1) o_colour *= u_ground.x * exp(-v_height * 0.9);  // fades with the distance from the floor
}
)";

// The tiled floor of the sky stage as a plane seen by the game's camera: each
// tile is one diagonal gradient through the stage's 16 colours.
const char* kFloorVertex = R"(#version 410 core
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }
)";
const char* kFloorFragment = R"(#version 410 core
uniform vec4 u_cam;      // vanishing point x, tile width gained per row, 1 / tile width gained per tile towards the viewer, rows
uniform vec3 u_rows[8];  // the rows where the game put the tiles' corners: y, tile width, phase across (tiles' sides at whole numbers)
uniform vec4 u_target;   // w, h, scale
uniform vec3 u_ramp[16];
uniform sampler2D t_mask;
out vec4 o_colour;
vec3 tile(vec2 g) {
    // Between two rows of corners the sides are straight, as the game draws them; depth goes with 1 / width.
    int n = int(u_cam.w);
    float sp, ph, V;
    if (g.y < u_rows[0].x) {
        sp = max(u_rows[0].y + u_cam.y * (g.y - u_rows[0].x), 0.25), ph = u_rows[0].z;
        V = (1.0 / sp - 1.0 / u_rows[0].y) / u_cam.z;
    } else if (g.y >= u_rows[n - 1].x) {
        sp = u_rows[n - 1].y + u_cam.y * (g.y - u_rows[n - 1].x), ph = u_rows[n - 1].z;
        V = float(n - 1) + (1.0 / sp - 1.0 / u_rows[n - 1].y) / u_cam.z;
    } else {
        int k = 0;
        for (int i = 1; i < n - 1; ++i)
            if (g.y >= u_rows[i].x) k = i;
        float t = (g.y - u_rows[k].x) / (u_rows[k + 1].x - u_rows[k].x);
        sp = mix(u_rows[k].y, u_rows[k + 1].y, t), ph = mix(u_rows[k].z, u_rows[k + 1].z, t);
        V = float(k) + (1.0 / sp - 1.0 / u_rows[k].y) / (1.0 / u_rows[k + 1].y - 1.0 / u_rows[k].y);
    }
    float U = (g.x - u_cam.x) / sp - ph;
    float d = fract(U) + fract(V), idx = clamp(d <= 1.0 ? 15.0 - 8.0 * d : 14.0 - 7.0 * d, 0.0, 15.0);
    int i = int(floor(idx));
    return mix(u_ramp[i], u_ramp[min(i + 1, 15)], idx - float(i));
}
void main() {
    if (texture(t_mask, gl_FragCoord.xy / u_target.xy).r < 0.5) discard;
    vec2 g = gl_FragCoord.xy / u_target.z;
    vec3 c = vec3(0.0);
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) c += tile(g + (vec2(float(i), float(j)) + 0.5) / 4.0 / u_target.z - 0.5 / u_target.z);
    o_colour = vec4(c / 16.0, 1.0);
}
)";

// A static set standing on the floor plane, seen by the game's camera.
// Positions in tiles: x across, y away from the viewer, z up.
const char* kSceneryVertex = R"(#version 410 core
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;
uniform vec4 u_cam;     // vanishing point x, horizon y, tile width per row below the horizon, 1 / (tile width * distance in tiles)
uniform vec4 u_place;   // across (tiles from the vanishing line), distance of its centre, size, 0
uniform vec4 u_target;  // w, h, scale
out vec3 v_nrm;
out vec2 v_uv;
out float v_dist;
void main() {
    float zt = max(u_place.y + u_place.z * a_pos.y, 0.2), sp = 1.0 / (u_cam.w * zt);
    float gx = u_cam.x + (u_place.z * a_pos.x + u_place.x) * sp, gy = u_cam.y + sp / u_cam.z - u_place.z * a_pos.z * sp;
    gl_Position = vec4(gx * u_target.z / u_target.x * 2.0 - 1.0, gy * u_target.z / u_target.y * 2.0 - 1.0, zt / 40.0 * 2.0 - 1.0, 1.0) * zt;
    v_nrm = a_nrm, v_uv = a_uv, v_dist = zt;
}
)";
const char* kSceneryFragment = R"(#version 410 core
in vec3 v_nrm;
in vec2 v_uv;
in float v_dist;
uniform sampler2D t_colour;
uniform vec4 u_light;  // haze colour, haze per tile
out vec4 o_colour;
void main() {
    vec3 n = normalize(v_nrm);
    vec3 c = pow(texture(t_colour, vec2(v_uv.x, 1.0 - v_uv.y)).rgb, vec3(2.2));
    float d = max(dot(n, normalize(vec3(-0.45, -0.60, 0.66))), 0.0), up = n.z * 0.5 + 0.5;
    c *= mix(vec3(0.16, 0.17, 0.21), vec3(0.34, 0.37, 0.44), up) + vec3(1.0, 0.95, 0.88) * 0.80 * d;
    c = mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, 1.25);  // a little more colour: the texture is pale
    c = mix(c, pow(u_light.rgb, vec3(2.2)), 1.0 - exp(-max(v_dist - 2.0, 0.0) * u_light.w));
    o_colour = vec4(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)), 1.0);
}
)";

// A whole stage in 3D: the set and a glossy floor, seen by a camera that
// stands on that floor (pre-rendered stages). World: x across, y away, z up.
const char* kStageVertex = R"(#version 410 core
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;
uniform vec4 u_cam;     // camera x, y, cos and sin of its turn to the right
uniform vec4 u_view;    // screen x straight ahead, horizon y, focal length (game pixels), camera height
uniform vec4 u_place;   // the set: x, y, size, height cut off its base
uniform vec4 u_rot;     // the set's turn (cos, sin), 1 or -1 (mirrored in the floor), its depth scaled by
uniform vec4 u_target;  // w, h, scale
out vec3 v_nrm;
out vec2 v_uv;
out vec3 v_world;
out float v_dist;
void main() {
    float ay = a_pos.y * u_rot.w;
    vec2 p = u_place.z * vec2(a_pos.x * u_rot.x - ay * u_rot.y, a_pos.x * u_rot.y + ay * u_rot.x) + u_place.xy;
    float z = u_place.z * (a_pos.z - u_place.w);
    v_world = vec3(p, z);
    vec2 rel = p - u_cam.xy;
    float xr = rel.x * u_cam.z - rel.y * u_cam.w, yr = rel.x * u_cam.w + rel.y * u_cam.z;
    float gx = u_view.x + u_view.z * xr / yr, gy = u_view.y + u_view.z * (u_view.w - z * u_rot.z) / yr;
    gl_Position = vec4((gx * u_target.z / u_target.x * 2.0 - 1.0) * yr, (gy * u_target.z / u_target.y * 2.0 - 1.0) * yr, (yr / 120.0 * 2.0 - 1.0) * yr, yr);
    v_nrm = vec3(a_nrm.x * u_rot.x - a_nrm.y * u_rot.y, a_nrm.x * u_rot.y + a_nrm.y * u_rot.x, a_nrm.z), v_uv = a_uv, v_dist = yr;
}
)";
const char* kStageFragment = R"(#version 410 core
in vec3 v_nrm;
in vec2 v_uv;
in vec3 v_world;
in float v_dist;
uniform sampler2D t_colour;
uniform vec4 u_rot;
uniform vec4 u_fire;   // the fire: x, y, z, reach
uniform vec4 u_tone;   // light, ambient, saturation, mirror strength
uniform vec4 u_cam;
uniform vec4 u_view;
out vec4 o_colour;
void main() {
    if (v_world.z < 0.0) discard;  // the set's own floor slab
    vec3 n = normalize(v_nrm);
    vec3 tex = texture(t_colour, vec2(v_uv.x, 1.0 - v_uv.y)).rgb;
    if (u_tone.x <= 0.0) {  // the texture is the stage's own pictures, light included: shown as it is
        vec3 c = pow(tex, vec3(2.2)) * u_tone.y;
        c = mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, u_tone.z);
        if (u_rot.z < 0.0) c *= u_tone.w * exp(-v_world.z * 0.10);
        o_colour = vec4(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)), 1.0);
        return;
    }
    vec3 c = pow(tex, vec3(2.9)) * vec3(1.0, 0.86, 0.62);  // the texture is pale: deeper, towards gold
    c = mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, u_tone.z);
    vec3 tofire = u_fire.xyz - v_world;
    float fd = length(tofire), fall = 1.0 / (1.0 + fd * fd / (u_fire.w * u_fire.w));
    float d = max(dot(n, tofire / fd), 0.0), up = n.z * 0.5 + 0.5;
    // A key light that stays up on the camera's left, as in the stage's pictures, and its glint on the gold.
    vec3 right = vec3(u_cam.z, -u_cam.w, 0.0), ahead = vec3(u_cam.w, u_cam.z, 0.0);
    vec3 key = normalize(-0.70 * right - 0.40 * ahead + vec3(0.0, 0.0, 0.55));
    vec3 eye = normalize(vec3(u_cam.xy, u_view.w) - v_world);
    float front = max(dot(n, key), 0.0), glint = pow(max(dot(n, normalize(key + eye)), 0.0), 18.0);
    vec3 l = vec3(0.50, 0.36, 0.20) * 0.30 * u_tone.y * mix(0.35, 1.0, up) + vec3(1.0, 0.62, 0.26) * u_tone.x * (0.15 + d) * fall * 2.6 + vec3(1.0, 0.82, 0.58) * 0.95 * u_tone.x * front * front;
    c = c * l + c * vec3(1.0, 0.9, 0.7) * glint * 1.4 * u_tone.x;
    c = c / (1.0 + c * 0.6) * 1.5;
    float a = 1.0;
    if (u_rot.z < 0.0) c *= u_tone.w * exp(-v_world.z * 0.10);
    o_colour = vec4(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)), a);
}
)";
const char* kStageFloorVertex = R"(#version 410 core
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
)";
const char* kStageFloorFragment = R"(#version 410 core
uniform vec4 u_cam;
uniform vec4 u_view;
uniform vec4 u_target;
uniform vec4 u_fire;
uniform vec4 u_tone;
out vec4 o_colour;
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float noise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(i), hash(i + vec2(1, 0)), f.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), f.x), f.y);
}
float fbm(vec2 p) {
    float v = 0.0, a = 0.5;
    for (int i = 0; i < 5; ++i) v += a * noise(p), p = p * 2.03 + vec2(17.3, 9.1), a *= 0.5;
    return v;
}
vec3 floor_at(vec2 g, out float dist) {
    float dy = max(g.y - u_view.y, 0.05);
    float yr = u_view.z * u_view.w / dy, xr = (g.x - u_view.x) * yr / u_view.z;
    dist = yr;
    vec2 w = u_cam.xy + xr * vec2(u_cam.z, -u_cam.w) + yr * vec2(u_cam.w, u_cam.z);
    // Marble slabs: dark, with red-brown veins.
    vec2 q = w * 0.55;
    float warp = fbm(q * 1.3 + 3.0);
    float vein = 1.0 - abs(fbm(q * 2.2 + warp * 2.5) * 2.0 - 1.0);
    vein = smoothstep(0.86, 0.99, vein) * smoothstep(8.0, 30.0, 400.0 / (1.0 + yr * 4.0));
    vec3 c = mix(vec3(0.030, 0.020, 0.012), vec3(0.060, 0.040, 0.022), fbm(q * 0.7));
    c = mix(c, vec3(0.16, 0.035, 0.015), vein * 0.8);
    vec2 t = w / 3.2;
    t = vec2(t.x + t.y, t.y - t.x) * 0.7071;  // slabs laid across the view
    vec2 e = abs(fract(t) - 0.5);
    float seam = smoothstep(0.492, 0.499, max(e.x, e.y)) * clamp(60.0 / (yr * yr), 0.0, 1.0);
    c *= 1.0 - 0.55 * seam;
    float fd = length(vec3(w, 0.0) - u_fire.xyz);
    c *= u_tone.y * 1.3 + u_tone.x * vec3(1.0, 0.62, 0.26) * 14.0 / (1.0 + fd * fd / (u_fire.w * u_fire.w) * 3.0) * (u_fire.z / max(fd, 0.5));
    return c * exp(-yr * 0.035);
}
void main() {
    vec2 g = gl_FragCoord.xy / u_target.z;
    if (g.y < u_view.y + 0.25) discard;
    float dist;
    vec3 c = floor_at(g, dist);
    c = c / (1.0 + c * 0.6) * 1.5;
    // Glossier at a grazing angle.
    float graze = clamp(1.0 - u_view.w / max(dist, 0.1) * 2.2, 0.0, 1.0);
    float a = mix(0.90, 0.58, graze);
    o_colour = vec4(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)) * a, a);
}
)";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::fprintf(stderr, "model3d shader: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

#ifdef _WIN32
using Current = wgl::Current;
#else
struct Current {  // makes the context current for a scope, then puts back the caller's
    CGLContextObj before;
    explicit Current(CGLContextObj c) : before(CGLGetCurrentContext()) { CGLSetCurrentContext(c); }
    ~Current() { CGLSetCurrentContext(before); }
};
#endif

bool make_target(Model3dGpu& g, int w, int h) {
    if (g.fw == w && g.fh == h) return true;
    if (!g.fbo) {
        glGenFramebuffers(1, &g.fbo), glGenFramebuffers(1, &g.fbo_resolve);
        glGenRenderbuffers(1, &g.rb_colour), glGenRenderbuffers(1, &g.rb_depth), glGenRenderbuffers(1, &g.rb_resolve);
    }
    glBindRenderbuffer(GL_RENDERBUFFER, g.rb_colour);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, g.rb_depth);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH_COMPONENT24, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, g.rb_resolve);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, g.fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g.rb_colour);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g.rb_depth);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, g.fbo_resolve);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g.rb_resolve);
    ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    g.fw = ok ? w : 0, g.fh = ok ? h : 0;
    return ok;
}

}  // namespace

Model3dGpu* model3d_gpu_create(const std::vector<Model3d::Vertex>& verts, const std::vector<uint32_t>& tris, const Model3d::Texture* textures, int bones, const float* glow) {
    if (bones > 64) return nullptr;
#ifdef _WIN32
    CGLContextObj context = wgl::create();
    if (!context) return nullptr;
    auto* g = new Model3dGpu;
    g->ctx = context;
#else
    CGLPixelFormatAttribute attrs[] = {kCGLPFAOpenGLProfile, static_cast<CGLPixelFormatAttribute>(kCGLOGLPVersion_GL4_Core), kCGLPFAAccelerated, kCGLPFAColorSize,
                                       static_cast<CGLPixelFormatAttribute>(24), static_cast<CGLPixelFormatAttribute>(0)};
    CGLPixelFormatObj pf = nullptr;
    GLint n = 0;
    if (CGLChoosePixelFormat(attrs, &pf, &n) != kCGLNoError || !pf) return nullptr;
    auto* g = new Model3dGpu;
    CGLError err = CGLCreateContext(pf, nullptr, &g->ctx);
    CGLDestroyPixelFormat(pf);
    if (err != kCGLNoError || !g->ctx) {
        delete g;
        return nullptr;
    }
#endif
    Current cur(g->ctx);
    g->bones = bones;
    GLuint vs = compile(GL_VERTEX_SHADER, kVertex), fs = compile(GL_FRAGMENT_SHADER, kFragment);
    GLint ok = 0;
    if (vs && fs) {
        g->prog = glCreateProgram();
        glAttachShader(g->prog, vs), glAttachShader(g->prog, fs);
        glLinkProgram(g->prog);
        glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048];
            glGetProgramInfoLog(g->prog, sizeof log, nullptr, log);
            std::fprintf(stderr, "model3d program: %s\n", log);
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!ok) {
        model3d_gpu_destroy(g);
        return nullptr;
    }
    {
        GLuint fv = compile(GL_VERTEX_SHADER, kFloorVertex), ff = compile(GL_FRAGMENT_SHADER, kFloorFragment);
        if (fv && ff) {
            g->floor_prog = glCreateProgram();
            glAttachShader(g->floor_prog, fv), glAttachShader(g->floor_prog, ff);
            glLinkProgram(g->floor_prog);
            GLint linked = 0;
            glGetProgramiv(g->floor_prog, GL_LINK_STATUS, &linked);
            if (!linked) g->floor_prog = 0;
        }
        if (fv) glDeleteShader(fv);
        if (ff) glDeleteShader(ff);
        glGenVertexArrays(1, &g->floor_vao);
    }
    glGenVertexArrays(1, &g->vao);
    glBindVertexArray(g->vao);
    glGenBuffers(1, &g->vbo), glGenBuffers(1, &g->ebo);
    glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(Model3d::Vertex)), verts.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(tris.size() * 4), tris.data(), GL_STATIC_DRAW);
    const GLsizei stride = sizeof(Model3d::Vertex);
    glEnableVertexAttribArray(0), glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1), glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(12));
    glEnableVertexAttribArray(2), glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(24));
    glEnableVertexAttribArray(3), glVertexAttribIPointer(3, 4, GL_UNSIGNED_BYTE, stride, reinterpret_cast<void*>(32));
    glEnableVertexAttribArray(4), glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, reinterpret_cast<void*>(36));
    g->indices = static_cast<GLsizei>(tris.size());
    glGenTextures(1, &g->mask);
    glBindTexture(GL_TEXTURE_2D, g->mask);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(3, g->tex);
    for (int k = 0; k < 3; ++k) {
        glBindTexture(GL_TEXTURE_2D, g->tex[k]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, textures[k].w, textures[k].h, 0, GL_RGBA, GL_UNSIGNED_BYTE, textures[k].rgba.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glUseProgram(g->prog);
    glUniform1i(glGetUniformLocation(g->prog, "t_colour"), 0);
    glUniform1i(glGetUniformLocation(g->prog, "t_orm"), 1);
    glUniform1i(glGetUniformLocation(g->prog, "t_normal"), 2);
    glUniform1i(glGetUniformLocation(g->prog, "t_mask"), 3);
    glUniform1i(glGetUniformLocation(g->prog, "t_env"), 4);
    {  // the stage picture for reflections: grey until the first one comes
        glGenTextures(1, &g->env_tex);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, g->env_tex);
        std::vector<uint8_t> grey(SceneLight::kEnvW * SceneLight::kEnvH * 4, 60);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SceneLight::kEnvW, SceneLight::kEnvH, 0, GL_RGBA, GL_UNSIGNED_BYTE, grey.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE0);
    }
    g->u_skin = glGetUniformLocation(g->prog, "u_skin"), g->u_mu = glGetUniformLocation(g->prog, "u_mu"), g->u_mv = glGetUniformLocation(g->prog, "u_mv");
    g->u_xf = glGetUniformLocation(g->prog, "u_xf"), g->u_target = glGetUniformLocation(g->prog, "u_target"), g->u_mirror = glGetUniformLocation(g->prog, "u_mirror");
    g->u_tune = glGetUniformLocation(g->prog, "u_tune");
    glUniform1fv(glGetUniformLocation(g->prog, "u_glow"), bones, glow);
    if (glGetError() != GL_NO_ERROR) {
        model3d_gpu_destroy(g);
        return nullptr;
    }
    return g;
}

void model3d_gpu_destroy(Model3dGpu* g) {
    if (!g) return;
#ifdef _WIN32
    wgl::destroy(g->ctx);
#else
    if (g->ctx) CGLDestroyContext(g->ctx);  // takes its objects with it
#endif
    delete g;
}

bool model3d_gpu_render(Model3dGpu* g, const float* skin, const float* mu, const float* mv, const double* xform, bool mirror, int look, const Model3d::Ground& ground, int w, int h, int scale,
                        const Model3d::Rect& r, std::vector<uint32_t>& out) {
    // KI_MODEL3D_TUNE=exposure,normal,environment,rim,metal,blades,plate from,plate to (for trying looks out)
    static float tune[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.04f, 0.11f};
    static bool tuned = false;
    if (!tuned) {
        tuned = true;
        if (const char* e = std::getenv("KI_MODEL3D_TUNE")) std::sscanf(e, "%f,%f,%f,%f,%f,%f,%f,%f", &tune[0], &tune[1], &tune[2], &tune[3], &tune[4], &tune[5], &tune[6], &tune[7]);
    }
    Current cur(g->ctx);
    if (!make_target(*g, w, h)) return false;
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1;
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, w, h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(r.x0, r.y0, bw, bh);
    glDisable(GL_BLEND), glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(g->prog);
    glUniform4fv(g->u_skin, g->bones * 3, skin);
    glUniform4fv(g->u_mu, 1, mu), glUniform4fv(g->u_mv, 1, mv);
    glUniform4f(g->u_xf, static_cast<float>(xform[0]), static_cast<float>(xform[1]), static_cast<float>(xform[2]), static_cast<float>(xform[3]));
    glUniform4f(g->u_target, static_cast<float>(w), static_cast<float>(h), static_cast<float>(scale), 0);
    glUniform1f(g->u_mirror, mirror ? -1.0f : 1.0f);
    glUniform4fv(g->u_tune, 1, tune);
    glUniform4fv(glGetUniformLocation(g->prog, "u_tune2"), 1, tune + 4);
    glUniform1f(glGetUniformLocation(g->prog, "u_look"), static_cast<float>(look));
    for (int k = 0; k < 3; ++k) glActiveTexture(GL_TEXTURE0 + k), glBindTexture(GL_TEXTURE_2D, g->tex[k]);
    {
        const SceneLight& sl = scene_light();
        const bool dyn = sl.dynamic && sl.valid;
        glUniform1f(glGetUniformLocation(g->prog, "u_dyn"), dyn ? 1.0f : 0.0f);
        if (dyn) {
            glActiveTexture(GL_TEXTURE4);
            glBindTexture(GL_TEXTURE_2D, g->env_tex);
            if (g->env_version != sl.env_version && sl.env.size() == static_cast<size_t>(SceneLight::kEnvW * SceneLight::kEnvH * 4)) {
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SceneLight::kEnvW, SceneLight::kEnvH, GL_RGBA, GL_UNSIGNED_BYTE, sl.env.data());
                glGenerateMipmap(GL_TEXTURE_2D);
                g->env_version = sl.env_version;
            }
            glUniform3fv(glGetUniformLocation(g->prog, "u_sh"), 4, sl.sh[0]);
            glUniform3fv(glGetUniformLocation(g->prog, "u_ldir"), 4, sl.dir[0]);
            glUniform3fv(glGetUniformLocation(g->prog, "u_lcol"), 4, sl.col[0]);
            float pl[SceneLight::kPoints][4], plc[SceneLight::kPoints][3];
            const int n = sl.fx ? std::min(sl.points, SceneLight::kPoints) : 0;
            for (int i = 0; i < n; ++i) {
                const SceneLight::Point& p = sl.point[i];
                pl[i][0] = p.x, pl[i][1] = p.y, pl[i][2] = p.z, pl[i][3] = p.reach, plc[i][0] = p.r, plc[i][1] = p.g, plc[i][2] = p.b;
            }
            glUniform1i(glGetUniformLocation(g->prog, "u_npl"), n);
            if (n) glUniform4fv(glGetUniformLocation(g->prog, "u_pl"), n, pl[0]), glUniform3fv(glGetUniformLocation(g->prog, "u_plc"), n, plc[0]);
            const float ppu = std::sqrt(mu[0] * mu[0] + mu[1] * mu[1] + mu[2] * mu[2]) * static_cast<float>(xform[2]);
            glUniform2f(glGetUniformLocation(g->prog, "u_px"), static_cast<float>(scale), ppu);
            glUniform4fv(glGetUniformLocation(g->prog, "u_dtune"), 1, sl.tune + 4);
        }
    }
    glBindVertexArray(g->vao);
    const GLint u_pass = glGetUniformLocation(g->prog, "u_pass");
    glUniform4f(glGetUniformLocation(g->prog, "u_floor"), ground.z, ground.shadow_dir[0], ground.shadow_dir[1], 0);
    glUniform4f(glGetUniformLocation(g->prog, "u_ground"), ground.reflect, ground.shadow, ground.mask ? 1.0f : 0.0f, 0);
    if (ground.mask) {
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_2D, g->mask);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, ground.mask_w, ground.mask_h, 0, GL_RED, GL_UNSIGNED_BYTE, ground.mask);
    }
    if (ground.shadow > 0) {  // one flat layer on the floor
        glUniform1i(u_pass, 2);
        glDrawElements(GL_TRIANGLES, g->indices, GL_UNSIGNED_INT, nullptr);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    if (ground.reflect > 0) {  // its nearest surface only, over the shadow
        glUniform1i(u_pass, 1);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glDrawElements(GL_TRIANGLES, g->indices, GL_UNSIGNED_INT, nullptr);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthFunc(GL_LEQUAL);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glDrawElements(GL_TRIANGLES, g->indices, GL_UNSIGNED_INT, nullptr);
        glDisable(GL_BLEND);
        glDepthFunc(GL_LESS);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    glUniform1i(u_pass, 0);
    glDrawElements(GL_TRIANGLES, g->indices, GL_UNSIGNED_INT, nullptr);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->fbo_resolve);
    glBlitFramebuffer(r.x0, r.y0, r.x1 + 1, r.y1 + 1, r.x0, r.y0, r.x1 + 1, r.y1 + 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo_resolve);
    out.resize(static_cast<size_t>(bw) * bh);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(r.x0, r.y0, bw, bh, GL_BGRA, GL_UNSIGNED_BYTE, out.data());
    return glGetError() == GL_NO_ERROR;
}

static GLuint link(const char* vsrc, const char* fsrc) {
    GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
    if (!vs || !fs) return 0;
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs), glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs), glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024] = {};
        glGetProgramInfoLog(prog, sizeof log - 1, nullptr, log);
        std::fprintf(stderr, "model3d: link: %s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

void model3d_gpu_scenery_reset(Model3dGpu* g) {
    if (!g->sc_vao) return;
    Current cur(g->ctx);
    glDeleteVertexArrays(1, &g->sc_vao), glDeleteBuffers(1, &g->sc_vbo), glDeleteBuffers(1, &g->sc_ebo), glDeleteTextures(1, &g->sc_tex);
    g->sc_vao = g->sc_vbo = g->sc_ebo = g->sc_tex = 0;
}

// The set's mesh and texture, sent once.
static bool scenery_buffers(Model3dGpu* g, const float* verts, size_t nv, const uint32_t* tris, size_t nt, const Model3d::Texture* tex) {
    if (g->sc_vao) return true;
    glGenVertexArrays(1, &g->sc_vao);
    glBindVertexArray(g->sc_vao);
    glGenBuffers(1, &g->sc_vbo), glGenBuffers(1, &g->sc_ebo);
    glBindBuffer(GL_ARRAY_BUFFER, g->sc_vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(nv * 32), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->sc_ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(nt * 12), tris, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0), glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1), glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<void*>(12));
    glEnableVertexAttribArray(2), glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<void*>(24));
    g->sc_indices = static_cast<GLsizei>(nt * 3);
    glGenTextures(1, &g->sc_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g->sc_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex->w, tex->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex->rgba.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return true;
}

bool model3d_gpu_scenery(Model3dGpu* g, const float* verts, size_t nv, const uint32_t* tris, size_t nt, const Model3d::Texture* tex, const Model3d::FloorView& v,
                         const float* place, const float* haze, int w, int h, int scale, const Model3d::Rect& r, std::vector<uint32_t>& out) {
    Current cur(g->ctx);
    if (!g->sc_prog && !(g->sc_prog = link(kSceneryVertex, kSceneryFragment))) return false;
    if (!scenery_buffers(g, verts, nv, tris, nt, tex)) return false;
    if (!make_target(*g, w, h)) return false;
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1;
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, w, h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(r.x0, r.y0, bw, bh);
    glDisable(GL_BLEND), glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(g->sc_prog);
    glUniform4f(glGetUniformLocation(g->sc_prog, "u_cam"), v.xv, v.yh_lin, v.s, -v.beta);
    glUniform4fv(glGetUniformLocation(g->sc_prog, "u_place"), 1, place);
    glUniform4fv(glGetUniformLocation(g->sc_prog, "u_light"), 1, haze);
    glUniform4f(glGetUniformLocation(g->sc_prog, "u_target"), static_cast<float>(w), static_cast<float>(h), static_cast<float>(scale), 0);
    glUniform1i(glGetUniformLocation(g->sc_prog, "t_colour"), 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g->sc_tex);
    glBindVertexArray(g->sc_vao);
    glDrawElements(GL_TRIANGLES, g->sc_indices, GL_UNSIGNED_INT, nullptr);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->fbo_resolve);
    glBlitFramebuffer(r.x0, r.y0, r.x1 + 1, r.y1 + 1, r.x0, r.y0, r.x1 + 1, r.y1 + 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo_resolve);
    out.resize(static_cast<size_t>(bw) * bh);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(r.x0, r.y0, bw, bh, GL_BGRA, GL_UNSIGNED_BYTE, out.data());
    return glGetError() == GL_NO_ERROR;
}

bool model3d_gpu_stage(Model3dGpu* g, const float* verts, size_t nv, const uint32_t* tris, size_t nt, const Model3d::Texture* tex, const float* cam, const float* view,
                       const float* place, const float* fire, const float* tone, const uint32_t* ranges, size_t nranges, int w, int h, int scale, std::vector<uint32_t>& out) {
    Current cur(g->ctx);
    if (!g->st_prog && !(g->st_prog = link(kStageVertex, kStageFragment))) return false;
    if (!g->st_floor && !(g->st_floor = link(kStageFloorVertex, kStageFloorFragment))) return false;
    if (!scenery_buffers(g, verts, nv, tris, nt, tex)) return false;
    if (!make_target(*g, w, h)) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST), glDisable(GL_BLEND), glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const float rc = std::cos(place[4]), rs = std::sin(place[4]);
    auto set = [&](float mirror) {
        glUseProgram(g->st_prog);
        glUniform4fv(glGetUniformLocation(g->st_prog, "u_cam"), 1, cam);
        glUniform4fv(glGetUniformLocation(g->st_prog, "u_view"), 1, view);
        glUniform4fv(glGetUniformLocation(g->st_prog, "u_place"), 1, place);
        glUniform4f(glGetUniformLocation(g->st_prog, "u_rot"), rc, rs, mirror, place[5]);
        glUniform4fv(glGetUniformLocation(g->st_prog, "u_fire"), 1, fire);
        glUniform4fv(glGetUniformLocation(g->st_prog, "u_tone"), 1, tone);
        glUniform4f(glGetUniformLocation(g->st_prog, "u_target"), static_cast<float>(w), static_cast<float>(h), static_cast<float>(scale), 0);
        glUniform1i(glGetUniformLocation(g->st_prog, "t_colour"), 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g->sc_tex);
        glBindVertexArray(g->sc_vao);
        for (size_t i = 0; i < nranges; ++i)  // the parts in view: first triangle, count
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(ranges[i * 2 + 1] * 3), GL_UNSIGNED_INT, reinterpret_cast<void*>(static_cast<uintptr_t>(ranges[i * 2]) * 12));
    };
    static const bool prof = std::getenv("KI_STAGE3D_PROF") != nullptr;
    static double acc[5] = {};
    static int calls = 0;
    auto t0 = std::chrono::steady_clock::now();
    auto lap = [&](int k) {
        if (!prof) return;
        glFinish();
        auto t1 = std::chrono::steady_clock::now();
        acc[k] += std::chrono::duration<double, std::milli>(t1 - t0).count(), t0 = t1;
    };
    lap(0);
    const bool own_floor = tone[0] <= 0;  // a set made of the stage's own pictures has its floor in it, reflections included
    if (!own_floor) {
    set(-1);  // mirrored in the floor
    lap(1);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND), glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(g->st_floor);
    glUniform4fv(glGetUniformLocation(g->st_floor, "u_cam"), 1, cam);
    glUniform4fv(glGetUniformLocation(g->st_floor, "u_view"), 1, view);
    glUniform4fv(glGetUniformLocation(g->st_floor, "u_fire"), 1, fire);
    glUniform4fv(glGetUniformLocation(g->st_floor, "u_tone"), 1, tone);
    glUniform4f(glGetUniformLocation(g->st_floor, "u_target"), static_cast<float>(w), static_cast<float>(h), static_cast<float>(scale), 0);
    glBindVertexArray(g->floor_vao ? g->floor_vao : g->sc_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    lap(2);
    }
    set(1);
    lap(3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->fbo_resolve);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo_resolve);
    out.resize(static_cast<size_t>(w) * h);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, out.data());
    lap(4);
    if (prof && ++calls % 100 == 0) {
        std::fprintf(stderr, "stage3d passes: setup %.2f mirror %.2f floor %.2f set %.2f read %.2f ms\n", acc[0] / 100, acc[1] / 100, acc[2] / 100, acc[3] / 100, acc[4] / 100);
        for (double& a : acc) a = 0;
    }
    return glGetError() == GL_NO_ERROR;
}

bool model3d_gpu_floor(Model3dGpu* g, const Model3d::FloorView& v, const float* ramp, const uint8_t* mask, int mask_w, int mask_h, int w, int h, int scale,
                       const Model3d::Rect& r, std::vector<uint32_t>& out) {
    if (!g->floor_prog) return false;
    Current cur(g->ctx);
    if (!make_target(*g, w, h)) return false;
    const int bw = r.x1 - r.x0 + 1, bh = r.y1 - r.y0 + 1;
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, w, h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(r.x0, r.y0, bw, bh);
    glDisable(GL_BLEND), glDisable(GL_CULL_FACE), glDisable(GL_DEPTH_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g->floor_prog);
    glUniform4f(glGetUniformLocation(g->floor_prog, "u_cam"), v.xv, v.s, v.beta, static_cast<float>(v.rows));
    glUniform3fv(glGetUniformLocation(g->floor_prog, "u_rows"), 8, v.row[0]);
    glUniform4f(glGetUniformLocation(g->floor_prog, "u_target"), static_cast<float>(w), static_cast<float>(h), static_cast<float>(scale), 0);
    glUniform3fv(glGetUniformLocation(g->floor_prog, "u_ramp"), 16, ramp);
    glUniform1i(glGetUniformLocation(g->floor_prog, "t_mask"), 3);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g->mask);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, mask_w, mask_h, 0, GL_RED, GL_UNSIGNED_BYTE, mask);
    glBindVertexArray(g->floor_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->fbo_resolve);
    glBlitFramebuffer(r.x0, r.y0, r.x1 + 1, r.y1 + 1, r.x0, r.y0, r.x1 + 1, r.y1 + 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo_resolve);
    out.resize(static_cast<size_t>(bw) * bh);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(r.x0, r.y0, bw, bh, GL_BGRA, GL_UNSIGNED_BYTE, out.data());
    return glGetError() == GL_NO_ERROR;
}

}  // namespace ki

#else  // no GPU renderer here: the software rasteriser is used

namespace ki {
Model3dGpu* model3d_gpu_create(const std::vector<Model3d::Vertex>&, const std::vector<uint32_t>&, const Model3d::Texture*, int, const float*) { return nullptr; }
void model3d_gpu_destroy(Model3dGpu*) {}
bool model3d_gpu_stage(Model3dGpu*, const float*, size_t, const uint32_t*, size_t, const Model3d::Texture*, const float*, const float*, const float*, const float*, const float*, const uint32_t*, size_t, int, int, int,
                       std::vector<uint32_t>&) {
    return false;
}
bool model3d_gpu_scenery(Model3dGpu*, const float*, size_t, const uint32_t*, size_t, const Model3d::Texture*, const Model3d::FloorView&, const float*, const float*, int, int, int,
                         const Model3d::Rect&, std::vector<uint32_t>&) { return false; }
bool model3d_gpu_floor(Model3dGpu*, const Model3d::FloorView&, const float*, const uint8_t*, int, int, int, int, int, const Model3d::Rect&, std::vector<uint32_t>&) { return false; }
bool model3d_gpu_render(Model3dGpu*, const float*, const float*, const float*, const double*, bool, int, const Model3d::Ground&, int, int, int, const Model3d::Rect&, std::vector<uint32_t>&) { return false; }
}  // namespace ki

#endif
