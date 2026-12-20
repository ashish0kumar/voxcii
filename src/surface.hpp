#pragma once
#include "vec3.hpp"
#include <vector>
#include <string>
#include <limits>

struct Pixel {
    float z = std::numeric_limits<float>::infinity();
    char c = ' ';
    int material = -1;
    int shade = 0;
};

struct Triangle {
    Vec3 p1, p2, p3;
};

struct GlyphStyle {
    std::vector<std::string> ramp;
    bool use_color = false;
    bool truecolor = false;
    bool use_material = false;
    int color_levels = 1;
    std::vector<int> palette;
};

class Surface {
    int width, height;
    float logical_w, logical_h;
    float dx, dy;
    std::vector<Pixel> pixels;

public:
    Surface(int w, int h, float lw, float lh);
    
    void clear();
    void drawTriangle(const Triangle& tri, char c, int mat_idx, int shade = 0);
    void print(bool color_support) const;
    void printNCurses(bool color_support) const;
    void printGlyphs(const GlyphStyle& style) const;

private:
    int idxX(float x) const;
    int idxY(float y) const;
};
