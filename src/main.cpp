#include "model.hpp"
#include "surface.hpp"
#include <ncurses.h>
#include <unistd.h>
#include <iostream>
#include <chrono>
#include <cstring>
#include <thread>
#include <algorithm>
#include <cmath>
#include <termios.h>
#include <poll.h>
#include <cctype>
#include <clocale>
#include <cstdlib>

enum class GlyphMode { Ascii, Blocks, Solid };

struct Config {
    std::string input_file;
    int w = 0, h = 0;
    int fps = 20;
    float zoom = 100.0f;
    bool interactive = false;
    bool color = false;
    std::string chars = ".,':;!+*=#$@";
    int axes[3] = {0, 1, 2};
    bool inv[3] = {false, false, false};
    GlyphMode glyph_mode = GlyphMode::Ascii;
    std::string custom_ramp;
    bool have_theme = false;
    float theme_fg[3] = {1, 1, 1};
    float theme_bg[3] = {0, 0, 0};
};

int getLumIdx(const Vec3& norm, const Vec3& light, size_t levels) {
    float sim = norm.dot(light) * 0.5f + 0.5f;
    size_t idx = std::clamp((size_t)std::round((levels - 1) * sim), (size_t)0, levels - 1);
    return (int)idx;
}

char getLumChar(const Vec3& norm, const Vec3& light, const std::string& chars) {
    return chars[getLumIdx(norm, light, chars.size())];
}

Vec3 mapToSurface(const Vec3& v, const Surface& surf, float lw, float lh, float zoom) {
    return {
        0.5f * lw + 0.5f * v.x * zoom,
        0.5f * lh - 0.5f * v.y * zoom,
        0.5f + 0.5f * v.z * zoom
    };
}

std::vector<std::string> splitUtf8(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        out.push_back(s.substr(i, n));
        i += n;
    }
    return out;
}

int xterm256(float r, float g, float b) {
    if (std::fabs(r - g) < 0.02f && std::fabs(g - b) < 0.02f) {
        return 232 + std::clamp((int)std::lround(r * 23.0f), 0, 23); // gray ramp
    }
    auto q = [](float v) { return std::clamp((int)std::lround(v * 5.0f), 0, 5); };
    return 16 + 36 * q(r) + 6 * q(g) + q(b);
}

bool parseOscRgb(const std::string& s, float out[3]) {
    size_t p = s.find("rgb:");
    if (p == std::string::npos) return false;
    p += 4;
    for (int k = 0; k < 3; ++k) {
        size_t e = p;
        while (e < s.size() && std::isxdigit((unsigned char)s[e])) ++e;
        size_t n = e - p;
        if (n == 0 || n > 4) return false;
        unsigned v = (unsigned)std::stoul(s.substr(p, n), nullptr, 16);
        out[k] = v / (float)((1u << (4 * n)) - 1);
        p = e;
        if (k < 2) {
            if (p >= s.size() || s[p] != '/') return false;
            ++p;
        }
    }
    return true;
}

bool queryOscColor(int code, float out[3]) {
    std::string q = "\x1b]" + std::to_string(code) + ";?\x07";
    if (write(STDOUT_FILENO, q.data(), q.size()) < 0) return false;

    std::string reply;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (true) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) break;
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        if (poll(&pfd, 1, (int)left) <= 0) break;
        char buf[64];
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n <= 0) break;
        reply.append(buf, (size_t)n);
        if (reply.back() == '\x07' ||
            (reply.size() >= 2 && reply[reply.size() - 2] == '\x1b' && reply.back() == '\\')) break;
    }
    return parseOscRgb(reply, out);
}

bool queryTerminalTheme(float fg[3], float bg[3]) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return false;

    termios old;
    if (tcgetattr(STDIN_FILENO, &old) != 0) return false;
    termios raw = old;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    bool ok = queryOscColor(10, fg) && queryOscColor(11, bg);

    tcflush(STDIN_FILENO, TCIFLUSH);
    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    return ok;
}

bool setupGlyphColors(const Model& model, const Config& cfg, GlyphStyle& style, int levels) {
    bool solid = cfg.glyph_mode == GlyphMode::Solid;
    if (!solid && !cfg.color) return false;

    bool truecolor = solid && cfg.have_theme;

    if (!truecolor) {
        const char* term = getenv("TERM");
        const char* ct = getenv("COLORTERM");
        bool ok256 = (term && std::string(term).find("256") != std::string::npos) || (ct && *ct);
        if (!ok256) return false;
    }

    bool tint = cfg.color && !model.materials.empty();
    int nmat = tint ? (int)model.materials.size() : 0;
    int clevels = solid ? levels : 1;

    style.palette.assign((size_t)(nmat + 1) * clevels, 0);
    for (int m = -1; m < nmat; ++m) {
        float kd[3] = {1.0f, 1.0f, 1.0f};
        if (m >= 0) for (int k = 0; k < 3; ++k) kd[k] = model.materials[m].kd[k];
        else if (truecolor) for (int k = 0; k < 3; ++k) kd[k] = cfg.theme_fg[k];

        for (int l = 0; l < clevels; ++l) {
            int idx = (m + 1) * clevels + l;
            if (truecolor) {
                float f = clevels > 1 ? 0.12f + 0.88f * l / (clevels - 1) : 1.0f;
                int c[3];
                for (int k = 0; k < 3; ++k) {
                    float v = cfg.theme_bg[k] + (kd[k] - cfg.theme_bg[k]) * f;
                    c[k] = std::clamp((int)std::lround(v * 255.0f), 0, 255);
                }
                style.palette[idx] = (c[0] << 16) | (c[1] << 8) | c[2];
            } else {
                float f = clevels > 1 ? 0.15f + 0.85f * l / (clevels - 1) : 1.0f;
                style.palette[idx] = xterm256(kd[0] * f, kd[1] * f, kd[2] * f);
            }
        }
    }
    style.use_color = true;
    style.truecolor = truecolor;
    style.use_material = tint;
    style.color_levels = clevels;
    return true;
}

void run(Model& model, Config& cfg) {
    initscr();
    noecho();
    curs_set(0);
    timeout(0);
    keypad(stdscr, TRUE);

    if (cfg.w == 0) getmaxyx(stdscr, cfg.h, cfg.w);

    const bool glyphs = cfg.glyph_mode != GlyphMode::Ascii;
    if (glyphs) { clear(); refresh(); }

    // initialize colors (og path, ascii mode only)
    if (cfg.color && !glyphs) {
        start_color();
        if (can_change_color()) {
            for(size_t i=0; i < model.materials.size(); ++i) {
                auto& m = model.materials[i];
                // scale 0-1 float to 0-1000 short for ncurses
                init_color(i+1, (short)(m.kd[0]*1000), (short)(m.kd[1]*1000), (short)(m.kd[2]*1000));
                init_pair(i+1, i+1, 0);
            }
        }
    }

    GlyphStyle style;
    int levels = (int)cfg.chars.size();
    if (glyphs) {
        const std::vector<std::string> default_blocks = {" ", "░", "▒", "▓", "█"};
        if (!cfg.custom_ramp.empty()) style.ramp = splitUtf8(cfg.custom_ramp);
        else style.ramp = default_blocks;

        if (cfg.glyph_mode == GlyphMode::Solid && cfg.custom_ramp.empty()) {
            style.ramp = {"█"};
            levels = 16;
            if (!setupGlyphColors(model, cfg, style, levels)) {
                // no 256 colors then fall back to shade blocks
                style.ramp = default_blocks;
                style.use_color = false;
                style.truecolor = false;
                levels = (int)style.ramp.size();
            }
        } else {
            levels = (int)style.ramp.size();
            setupGlyphColors(model, cfg, style, levels);
        }
    }

    // aspect ratio correction for characters
    float logical_h = 1.0f;
    float logical_w = (float)cfg.w / (cfg.h * 1.8f);

    Surface surface(cfg.w, cfg.h, logical_w, logical_h);

    // state variables
    float az = 0, al = 0;
    float zoom = cfg.zoom / 100.0f;
    bool running = true;
    Vec3 light = Vec3(1, -1, 0).normalize();

    // animation constants
    const float PI = 3.14159265359f;
    const float GOLDEN_RATIO = 1.6180339887f;
    const float az_speed = 2.0f;
    const float al_speed = GOLDEN_RATIO * 0.25f;

    auto start_time = std::chrono::steady_clock::now();
    auto next_frame = start_time;
    int frame_us = 1000000 / cfg.fps;

    while(running) {
        auto now = std::chrono::steady_clock::now();

        // rotation logic
        if (!cfg.interactive) {
            std::chrono::duration<float> elapsed = now - start_time;
            float t = elapsed.count();

            az = az_speed * t;
            // oscillate altitude slightly for 3D
            al = 0.125f * PI * (1.0f - std::sin(al_speed * t));
        }

        // drawing
        surface.clear();

        float cos_az = std::cos(az), sin_az = std::sin(az);
        float cos_al = std::cos(-al), sin_al = std::sin(-al);

        for (const auto& face : model.faces) {
            Triangle t = {
                model.vertices[face.idxs[0]],
                model.vertices[face.idxs[1]],
                model.vertices[face.idxs[2]]
            };

            // rotate
            auto transform = [&](Vec3 v) {
                v = v.rotateY(cos_az, sin_az);
                v = v.rotateX(cos_al, sin_al);
                return v;
            };

            t.p1 = transform(t.p1);
            t.p2 = transform(t.p2);
            t.p3 = transform(t.p3);

            // lighting (calc normal after rotation)
            Vec3 normal = (t.p2 - t.p1).cross(t.p3 - t.p1).normalize();
            int shade = glyphs ? getLumIdx(normal * -1.0f, light, levels) : 0;
            char c = glyphs ? '#' : getLumChar(normal * -1.0f, light, cfg.chars);

            // map to screen surface
            t.p1 = mapToSurface(t.p1, surface, logical_w, logical_h, zoom);
            t.p2 = mapToSurface(t.p2, surface, logical_w, logical_h, zoom);
            t.p3 = mapToSurface(t.p3, surface, logical_w, logical_h, zoom);
            
            surface.drawTriangle(t, c, face.material_idx, shade);
        }

        if (glyphs) surface.printGlyphs(style);
        else        surface.printNCurses(cfg.color);
        refresh();

        // input handling
        int ch = getch();
        if (ch == 'q') running = false;
        
        if (cfg.interactive) {
            if (ch == KEY_LEFT) az += 0.1f;
            if (ch == KEY_RIGHT) az -= 0.1f;
            if (ch == KEY_UP) al += 0.1f;
            if (ch == KEY_DOWN) al -= 0.1f;
        }

        if (ch == '+' || ch == '=') zoom *= 1.1f;
        if (ch == '-') zoom *= 0.9f;
        zoom = std::clamp(zoom, 0.1f, 10.0f);
        
        // timing
        next_frame += std::chrono::microseconds(frame_us);
        std::this_thread::sleep_until(next_frame);
    }

    endwin();
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " [options] file.obj\n";
        std::cerr << "Options:\n";
        std::cerr << "  -i, --interactive   Manual control (Arrow keys)\n";
        std::cerr << "  -c, --color         Enable colors (if supported)\n";
        std::cerr << "  -z, --zoom <num>    Zoom level (default 100)\n";
        std::cerr << "  -g, --glyphs <mode> ascii (default), blocks, solid\n";
        std::cerr << "      --ramp <chars>  Custom UTF-8 shade ramp, dark to light\n";
        return 1;
    }

    Config cfg;
    for(int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--color" || arg == "-c") cfg.color = true;
        else if (arg == "--interactive" || arg == "-i") cfg.interactive = true;
        else if ((arg=="--zoom" || arg=="-z") && i+1 < argc) cfg.zoom = std::stof(argv[++i]);
        else if ((arg=="--glyphs" || arg=="-g") && i+1 < argc) {
            std::string m = argv[++i];
            if (m == "blocks") cfg.glyph_mode = GlyphMode::Blocks;
            else if (m == "solid") cfg.glyph_mode = GlyphMode::Solid;
            else if (m == "ascii") cfg.glyph_mode = GlyphMode::Ascii;
            else { std::cerr << "Unknown glyph mode: " << m << "\n"; return 1; }
        }
        else if (arg == "--ramp" && i+1 < argc) {
            cfg.custom_ramp = argv[++i];
            if (cfg.glyph_mode == GlyphMode::Ascii) cfg.glyph_mode = GlyphMode::Blocks;
        }
        else if (arg[0] != '-') cfg.input_file = arg;
    }

    if (cfg.input_file.empty()) return 1;

    Model model;
    if (cfg.input_file.find(".obj") != std::string::npos) {
        model = Model::loadFromObj(cfg.input_file, cfg.color);
        model.invertTriangles(); // fix winding order
        model.transform(0, 1, 2, false, false, true); // invert z for obj standard
    } else {
        model = Model::loadFromStl(cfg.input_file);
    }

    if (model.vertices.empty()) {
        std::cerr << "Error: No vertices loaded.\n";
        return 1;
    }

    model.normalize();

    // query terminal colors before ncurses takes over the tty
    if (cfg.glyph_mode == GlyphMode::Solid)
        cfg.have_theme = queryTerminalTheme(cfg.theme_fg, cfg.theme_bg);

    run(model, cfg);
    return 0;
}
