// SxGL against the OpenGL specification, on the host
// (docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md).
//
// The conformance harness the roadmap's steps add to. Each case names the
// part of the specification it checks, so a failure says which promise
// broke, and the cases of a version are what lets GL_VERSION name it.
// sxgl_test.cpp stays the test of how SxGL draws; this one is the test of
// what it promises.
//
// Step 0 adds the binding: <GL/gl.h> and sxgl_get_proc_address agree, and
// GL_EXTENSIONS is what <GL/glext.h> says. Step 1 adds OpenGL 1.1 a part at a
// time, each with the cases of its section.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include "GL/glext.h"
#include "sxgfx/sxgl.h"
}

#ifndef SXGL_GL_HEADER
#error "SXGL_GL_HEADER must name include/GL/gl.h"
#endif

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const std::string& what)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
    }
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(nullptr);
}

using CaseFunction = void (*)();

struct Case {
    const char* section;
    const char* name;
    CaseFunction run;
};

std::vector<Case>& cases()
{
    static std::vector<Case> all;
    return all;
}

struct Register {
    Register(const char* section, const char* name, CaseFunction run)
    {
        cases().push_back({section, name, run});
    }
};

// SXGL_CASE(section, name): a case of the specification section `section`,
// named by its title, or "binding" for what OpenGL leaves to the platform,
// such as wglGetProcAddress and the headers.
#define SXGL_CASE(section, name)                                      \
    void sxgl_case_##name();                                          \
    const Register sxgl_register_##name(section, #name, sxgl_case_##name); \
    void sxgl_case_##name()

// A context over a small bitmap, current while it lives.
struct Context {
    std::vector<uint32_t> pixels;
    sx_bitmap bitmap{};
    sxgl_context* context = nullptr;

    Context(int width, int height, sx_pixel_format format = SX_PIXEL_FORMAT_BGRX8888)
        : pixels((size_t)width * (size_t)height, 0u)
    {
        bitmap.pixels = pixels.data();
        bitmap.info.width = (uint32_t)width;
        bitmap.info.height = (uint32_t)height;
        bitmap.info.pitch = (uint32_t)width * 4u;
        bitmap.info.bpp = 32u;
        bitmap.info.buffer_size = bitmap.info.pitch * bitmap.info.height;
        bitmap.format = format;
        bitmap.owns_pixels = 0;
        context = sxgl_context_create_ex(&bitmap, SXGL_CONTEXT_SOFTWARE);
        sxgl_make_current(context);
    }
    ~Context()
    {
        sxgl_make_current(nullptr);
        sxgl_context_destroy(context);
    }
};

// The entry points <GL/gl.h> declares, read from the header itself so a
// declaration added without registering it fails here.
std::vector<std::string> declared_entry_points()
{
    std::ifstream file(SXGL_GL_HEADER);
    std::stringstream text;
    text << file.rdbuf();
    const std::string source = text.str();
    const std::regex declaration(R"(APIENTRY\s+(gl[A-Z]\w*)\s*\()");
    std::vector<std::string> names;
    for (auto it = std::sregex_iterator(source.begin(), source.end(), declaration); it != std::sregex_iterator(); ++it) {
        names.push_back((*it)[1].str());
    }
    return names;
}

std::vector<std::string> split_extensions(const char* text)
{
    std::vector<std::string> names;
    std::string current;
    for (const char* ch = text; *ch != '\0'; ++ch) {
        if (*ch == ' ') {
            names.push_back(current);
            current.clear();
        } else {
            current.push_back(*ch);
        }
    }
    names.push_back(current);
    return names;
}

SXGL_CASE("binding", every_declared_entry_point_resolves)
{
    const std::vector<std::string> names = declared_entry_points();
    check(names.size() >= 70, "<GL/gl.h> was read (" + std::to_string(names.size()) + " entry points)");
    std::set<sxgl_proc> distinct;
    int missing = 0;
    for (const std::string& name : names) {
        const sxgl_proc proc = sxgl_get_proc_address(name.c_str());
        if (proc == nullptr) {
            ++missing;
            check(false, name + " is declared and does not resolve");
        }
        distinct.insert(proc);
    }
    check(missing == 0, "every entry point <GL/gl.h> declares resolves by name");
    check(distinct.size() == names.size(), "each name resolves to a function of its own");
    // The other direction needs no check of its own: the table registers a
    // function by taking its address, so it cannot name one no header
    // declares.
}

SXGL_CASE("binding", a_name_resolves_to_the_function_itself)
{
    check(sxgl_get_proc_address("glClear") == (sxgl_proc)glClear, "glClear is glClear");
    check(sxgl_get_proc_address("glDrawElements") == (sxgl_proc)glDrawElements, "glDrawElements is glDrawElements");
    check(sxgl_get_proc_address("glTexImage2D") == (sxgl_proc)glTexImage2D, "glTexImage2D is glTexImage2D");
}

SXGL_CASE("binding", an_absent_name_resolves_to_null)
{
    // Calls of later versions and of extensions SxGL does not advertise:
    // absent, not stubbed.
    for (const char* name : {"glDrawRangeElements", "glTexImage3D", "glBlendColor", "glActiveTexture",
             "glMultiTexCoord2f", "glLockArraysEXT"}) {
        check(sxgl_get_proc_address(name) == nullptr, std::string(name) + " is absent");
    }
    check(sxgl_get_proc_address("glclear") == nullptr, "names are case-sensitive");
    check(sxgl_get_proc_address("glClearX") == nullptr, "a longer name is not a prefix match");
    check(sxgl_get_proc_address("") == nullptr, "the empty name is absent");
    check(sxgl_get_proc_address(nullptr) == nullptr, "a null name is absent");
}

SXGL_CASE("binding", lookup_needs_no_current_context)
{
    sxgl_make_current(nullptr);
    check(sxgl_get_proc_address("glBegin") == (sxgl_proc)glBegin, "glBegin resolves with no context current");
}

SXGL_CASE("state queries: glGetString", version_string_has_the_specified_form)
{
    Context context(4, 4);
    check(context.context != nullptr, "a software context over a 4x4 bitmap");
    const char* version = (const char*)glGetString(GL_VERSION);
    check(version != nullptr, "GL_VERSION is a string");
    if (version != nullptr) {
        // "<major>.<minor>", optionally ".<release>", then a space and
        // vendor-specific text.
        check(std::regex_match(version, std::regex(R"(\d+\.\d+(\.\d+)?( .*)?)")),
            std::string("GL_VERSION begins with major.minor: \"") + version + "\"");
        check(std::strcmp(version, "1.1 SxGL") == 0, "GL_VERSION is 1.1, complete (roadmap step 1)");
    }
#ifdef GL_VERSION_1_1
    check(true, "GL_VERSION_1_1 is defined");
#else
    check(false, "GL_VERSION_1_1 is defined");
#endif
    check(declared_entry_points().size() == 336, "<GL/gl.h> declares the 336 entry points of OpenGL 1.1");
}

SXGL_CASE("state queries: glGetString", extensions_are_the_ones_glext_h_declares)
{
    Context context(4, 4);
    const char* text = (const char*)glGetString(GL_EXTENSIONS);
    check(text != nullptr, "GL_EXTENSIONS is a string");
    if (text == nullptr) {
        return;
    }
    const std::vector<std::string> names = split_extensions(text);
    bool well_formed = true;
    for (const std::string& name : names) {
        well_formed = well_formed && name.rfind("GL_", 0) == 0 && name.size() > 3;
    }
    check(well_formed, std::string("names separated by single spaces, each GL_*: \"") + text + "\"");
    const std::set<std::string> advertised(names.begin(), names.end());
    check(advertised.size() == names.size(), "no extension is listed twice");
    // Every extension <GL/glext.h> defines a macro for is advertised, and
    // nothing else is.
    std::set<std::string> declared;
#ifdef GL_EXT_bgra
    declared.insert("GL_EXT_bgra");
#endif
    check(advertised == declared, "GL_EXTENSIONS matches <GL/glext.h>");
}


// The colour of pixel (x, y) from the top, as 0xRRGGBB.
uint32_t pixel(const Context& context, int x, int y)
{
    return context.pixels[(size_t)y * context.bitmap.info.width + (size_t)x] & 0x00ffffffu;
}

int channel(uint32_t colour, int shift)
{
    return (int)((colour >> shift) & 0xffu);
}

bool near(int got, double expected, int tolerance = 2)
{
    const int want = (int)(expected * 255.0 + 0.5);
    return got >= want - tolerance && got <= want + tolerance;
}

// --- Points and lines (OpenGL 1.1 §§2.6, 2.11, 2.13.7, 3.3 and 3.4) -------

void primitive_view()
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, 16, 0, 16, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

uint32_t window_pixel(const Context& context, int x, int y)
{
    return pixel(context, x, (int)context.bitmap.info.height - 1 - y);
}

SXGL_CASE("3.3 and 3.4: rasterization state", defaults_queries_and_errors)
{
    Context context(16, 16);
    GLfloat size = 0, width = 0;
    GLint factor = 0, pattern = 0, enabled = -1;

    glGetFloatv(GL_POINT_SIZE, &size);
    glGetFloatv(GL_LINE_WIDTH, &width);
    glGetIntegerv(GL_LINE_STIPPLE_REPEAT, &factor);
    glGetIntegerv(GL_LINE_STIPPLE_PATTERN, &pattern);
    glGetIntegerv(GL_LINE_STIPPLE, &enabled);
    check(size == 1 && width == 1 && factor == 1 && pattern == 0xffff && enabled == 0 &&
        glIsEnabled(GL_LINE_STIPPLE) == GL_FALSE, "point and line rasterization defaults");

    glPointSize(2.75f);
    glLineWidth(1.75f);
    glPointSize(0);
    check(glGetError() == GL_INVALID_VALUE, "zero point size is rejected");
    glLineWidth(-1);
    check(glGetError() == GL_INVALID_VALUE, "negative line width is rejected");
    glLineStipple(0, 0x1234);
    glGetIntegerv(GL_LINE_STIPPLE_REPEAT, &factor);
    check(factor == 1 && glGetError() == GL_NO_ERROR, "stipple repeat clamps to one");

    glLineStipple(300, 0xaa55);
    glEnable(GL_LINE_STIPPLE);
    glBegin(GL_LINES);
    glPointSize(4);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "PointSize is rejected inside Begin/End");
    glBegin(GL_LINES);
    glLineWidth(4);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "LineWidth is rejected inside Begin/End");
    glBegin(GL_LINES);
    glLineStipple(4, 0);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "LineStipple is rejected inside Begin/End");

    glGetFloatv(GL_POINT_SIZE, &size);
    glGetFloatv(GL_LINE_WIDTH, &width);
    glGetIntegerv(GL_LINE_STIPPLE_REPEAT, &factor);
    glGetIntegerv(GL_LINE_STIPPLE_PATTERN, &pattern);
    glGetIntegerv(GL_LINE_STIPPLE, &enabled);
    check(size == 2.75f && width == 1.75f && factor == 256 && pattern == 0xaa55 && enabled == 1,
        "queries return the original widths and clamped stipple state after invalid calls");
    GLint rounded = 0;
    glGetIntegerv(GL_POINT_SIZE, &rounded);
    check(rounded == 3, "integer query rounds the point size");
}

SXGL_CASE("3.3: points", odd_and_even_coverage_and_center_clipping)
{
    Context context(16, 16);
    primitive_view();
    glViewport(2, 2, 12, 12);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(2, 14, 2, 14, -1, 1);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT_AND_BACK);

    glPointSize(2.6f);
    glBegin(GL_POINTS);
    glColor3f(1, 0, 0);
    glVertex2f(2.75f, 3.25f);
    glVertex2f(1.75f, 10.25f); // outside even though the square would overlap
    glEnd();
    glPointSize(2);
    glBegin(GL_POINTS);
    glColor3f(0, 1, 0);
    glVertex2f(9.75f, 8.25f);
    glEnd();
    glPointSize(0.2f);
    glBegin(GL_POINTS);
    glColor3f(0, 0, 1);
    glVertex2f(12.75f, 11.75f);
    glEnd();

    bool exact = true;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            uint32_t expected = 0;
            if (x >= 1 && x <= 3 && y >= 2 && y <= 4) expected = 0xff0000;
            if (x >= 9 && x <= 10 && y >= 7 && y <= 8) expected = 0x00ff00;
            if (x == 12 && y == 11) expected = 0x0000ff;
            exact &= window_pixel(context, x, y) == expected;
        }
    }
    check(exact && glGetError() == GL_NO_ERROR, "exact odd, even and minimum point coverage; outer point is clipped");
}

SXGL_CASE("2.6 and 3.4: lines", half_open_segments_and_array_assembly)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glColor3ub(64, 0, 0);
    glBegin(GL_LINE_STRIP);
    glVertex2f(1.5f, 1.5f);
    glVertex2f(5.5f, 5.5f);
    glVertex2f(10.5f, 10.5f);
    glEnd();
    bool half_open = true;
    for (int i = 0; i < 16; ++i) {
        half_open &= window_pixel(context, i, i) == (i >= 1 && i < 10 ? 0x400000u : 0u);
    }
    check(half_open, "a diagonal strip covers its joint once and omits its final fragment");

    glClear(GL_COLOR_BUFFER_BIT);
    GLfloat vertices[][2] = {{2.5f, 2.5f}, {10.5f, 2.5f}, {10.5f, 10.5f}, {2.5f, 10.5f}};
    const GLubyte indices[] = {1, 2, 3, 0};
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, vertices);
    glDrawElements(GL_LINE_LOOP, 4, GL_UNSIGNED_BYTE, indices);
    bool loop = true;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            bool edge = x >= 2 && x <= 10 && y >= 2 && y <= 10 && (x == 2 || x == 10 || y == 2 || y == 10);
            loop &= window_pixel(context, x, y) == (edge ? 0x400000u : 0u);
        }
    }
    check(loop, "indexed line loop closes, drawing all four corners once");

    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_LINES, 0, 3);
    check(window_pixel(context, 2, 2) == 0x400000 && window_pixel(context, 9, 2) == 0x400000 &&
        window_pixel(context, 10, 2) == 0 && window_pixel(context, 10, 10) == 0,
        "independent segments omit the final endpoint and an unmatched vertex");
    glDrawArrays(GL_POINTS, 2, 1);
    check(window_pixel(context, 10, 10) == 0x400000, "DrawArrays uses its first offset for points");
}

SXGL_CASE("3.4.2: line stipple and wide lines", repeat_and_phase_before_scissor)
{
    Context context(16, 16);
    primitive_view();
    glLineWidth(3);
    glLineStipple(2, 0x0005);
    glEnable(GL_LINE_STIPPLE);
    glEnable(GL_SCISSOR_TEST);
    glScissor(2, 0, 14, 16);
    glBegin(GL_LINE_STRIP);
    glVertex2f(0.5f, 5.5f);
    glVertex2f(3.5f, 5.5f);
    glVertex2f(8.5f, 5.5f);
    glEnd();

    bool strip = true;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            strip &= window_pixel(context, x, y) == ((x == 4 || x == 5) && y >= 4 && y <= 6 ? 0xffffffu : 0u);
        }
    }
    check(strip, "the strip keeps phase across joints and counts columns removed by scissor");

    glDisable(GL_SCISSOR_TEST);
    glLineWidth(2);
    glLineStipple(1, 0x0001);
    glBegin(GL_LINES);
    glVertex2f(8.5f, 9.5f); glVertex2f(3.5f, 9.5f);
    glVertex2f(12.5f, 9.5f); glVertex2f(12.5f, 13.5f);
    glEnd();
    // The even-width offset puts the reverse horizontal line between rows.
    // The diamond-exit perturbation starts it left of the x=8 diamond.
    check(window_pixel(context, 7, 8) == 0xffffff && window_pixel(context, 7, 9) == 0xffffff &&
        window_pixel(context, 8, 9) == 0 && window_pixel(context, 7, 10) == 0 &&
        window_pixel(context, 11, 9) == 0xffffff && window_pixel(context, 12, 9) == 0xffffff &&
        window_pixel(context, 12, 10) == 0, "independent lines reset phase and widen in the minor direction");
}

SXGL_CASE("2.11 and 2.13: clipped lines", flat_colour_and_smooth_interpolation)
{
    Context context(16, 16);
    primitive_view();
    glShadeModel(GL_FLAT);
    glBegin(GL_LINES);
    glColor3f(1, 0, 0);
    glVertex3f(1.5f, 3.5f, 0);
    glColor3f(0, 1, 0);
    glVertex3f(13.5f, 3.5f, 2);
    glEnd();
    check(window_pixel(context, 1, 3) == 0x00ff00 && window_pixel(context, 6, 3) == 0x00ff00 &&
        window_pixel(context, 7, 3) == 0, "depth clipping preserves the original provoking vertex's colour");

    glShadeModel(GL_SMOOTH);
    glBegin(GL_LINES);
    glColor3f(1, 0, 0); glVertex2f(-3.5f, 9.5f);
    glColor3f(0, 0, 1); glVertex2f(4.5f, 9.5f);
    glEnd();
    uint32_t centre = window_pixel(context, 0, 9);
    check(near(channel(centre, 16), 0.5) && near(channel(centre, 0), 0.5) &&
        window_pixel(context, 4, 9) == 0, "the visible start interpolates from the unclipped endpoints");
}

// --- Polygon depth offset (OpenGL 1.1 §§3.5.5 and 3.5.6) --------------------

void depth_quad(float depth)
{
    const GLfloat z = 1.0f - 2.0f * depth;
    glBegin(GL_QUADS);
    glVertex3f(2, 2, z);
    glVertex3f(14, 2, z);
    glVertex3f(14, 14, z);
    glVertex3f(2, 14, z);
    glEnd();
}

SXGL_CASE("3.5.6: polygon offset", initial_state_and_independent_enables)
{
    Context context(16, 16);
    const GLenum modes[] = {GL_POLYGON_OFFSET_POINT, GL_POLYGON_OFFSET_LINE, GL_POLYGON_OFFSET_FILL};
    GLfloat factor = 1.0f, units = 1.0f;
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &factor);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &units);
    check(factor == 0 && units == 0, "factor and units initially zero");
    for (GLenum mode : modes) {
        check(glIsEnabled(mode) == GL_FALSE, "each polygon offset starts disabled");
    }

    glPolygonOffset(-1.75f, 2.25f);
    glBegin(GL_TRIANGLES);
    glPolygonOffset(4, 5);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "PolygonOffset is rejected inside Begin/End");
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &factor);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &units);
    check(factor == -1.75f && units == 2.25f, "the rejected call preserves both signed parameters");
    GLint integer = 0;
    glGetIntegerv(GL_POLYGON_OFFSET_FACTOR, &integer);
    check(integer == -2, "the integer query rounds negative factors");
    glGetIntegerv(GL_POLYGON_OFFSET_UNITS, &integer);
    check(integer == 2, "the integer query rounds units");

    for (GLenum mode : modes) {
        glEnable(mode);
        bool independent = true;
        for (GLenum candidate : modes) {
            glGetIntegerv(candidate, &integer);
            independent &= integer == (candidate == mode) && glIsEnabled(candidate) == (candidate == mode);
        }
        glDisable(mode);
        check(independent && glIsEnabled(mode) == GL_FALSE, "the offset mode can be enabled and disabled independently");
    }
    check(glGetError() == GL_NO_ERROR, "all offset queries and enables are valid");
}

SXGL_CASE("3.5.5: polygon offset", units_bias_the_test_and_the_written_depth)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_DEPTH_TEST);
    glColor3f(1, 0, 0);
    depth_quad(0.5f);

    glPolygonOffset(7, -1);
    glColor3f(0, 1, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0xff0000, "disabled fill offset leaves coplanar depths equal");
    glEnable(GL_POLYGON_OFFSET_FILL);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x00ff00, "negative units pull a flat polygon forward under LESS");

    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_EQUAL);
    glColor3f(0, 0, 1);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x00ff00, "the biased depth was stored");
    glDepthFunc(GL_GREATER);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x0000ff, "the stored depth is less than the original depth");

    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-7, 1);
    glDepthMask(GL_FALSE);
    glColor3f(1, 1, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0xffff00, "positive units push a flat polygon back under GREATER");
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_EQUAL);
    glColor3f(1, 1, 1);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0xffffff, "depth mask still suppresses the biased write");
}

SXGL_CASE("3.5.5: polygon offset", factor_uses_both_axes_in_window_depth)
{
    Context context(16, 16);
    primitive_view();
    glDepthRange(0.25, 0.75);
    glEnable(GL_DEPTH_TEST);

    for (bool y_major : {false, true}) {
        const auto slope_triangle = [y_major](float depth_shift) {
            const float zx = y_major ? 0.875f : -0.25f;
            const float zy = y_major ? -0.25f : 0.875f;
            glBegin(GL_TRIANGLES);
            glVertex3f(2, 2, 0.5f - depth_shift);
            glVertex3f(14, 2, zx - depth_shift);
            glVertex3f(2, 14, zy - depth_shift);
            glEnd();
        };
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glColor3f(1, 0, 0);
        slope_triangle(0);
        // The larger window-depth slope has magnitude 1/64; the second draw
        // starts 3/256 farther away. A factor of -0.5 is too small, -1 passes.
        glEnable(GL_POLYGON_OFFSET_FILL);
        glColor3f(0, 1, 0);
        glPolygonOffset(-0.5f, 0);
        slope_triangle(3.0f / 64.0f);
        check(window_pixel(context, 5, 6) == 0xff0000, "half the window-depth slope cannot cover the gap");
        glPolygonOffset(-1, 0);
        slope_triangle(3.0f / 64.0f);
        check(window_pixel(context, 5, 6) == 0x00ff00, "the dominant axis supplies the negative offset");
    }
}

SXGL_CASE("3.5.5: polygon offset", a_clipped_triangle_keeps_one_offset)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_DEPTH_TEST);
    const auto triangle = [](float shift) {
        glBegin(GL_TRIANGLES);
        glVertex3f(-6, 2, 0.75f - shift);
        glVertex3f(14, 2, -0.5f - shift);
        glVertex3f(8, 14, -0.25f - shift);
        glEnd();
    };
    glColor3f(1, 0, 0);
    triangle(0);
    glColor3f(0, 1, 0);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-1, -1);
    triangle(1.0f / 32.0f);
    check(window_pixel(context, 2, 3) == 0x00ff00 && window_pixel(context, 9, 9) == 0x00ff00 &&
        window_pixel(context, 15, 2) == 0, "both pieces of the clipped triangle pass without changing its coverage");
}

SXGL_CASE("3.5.5: polygon offset", fragments_clamp_and_native_points_and_lines_are_unbiased)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_POLYGON_OFFSET_POINT);
    glEnable(GL_POLYGON_OFFSET_LINE);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_EQUAL);

    for (float boundary : {0.0f, 1.0f}) {
        glClearDepth(boundary);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glPolygonOffset(0, boundary == 0 ? -16777216.0f : 16777216.0f);
        glColor3f(1, 0, 0);
        depth_quad(0.5f);
        check(window_pixel(context, 7, 6) == 0xff0000, "out-of-range biased fragment depth clamps to the buffer range");
    }

    glClearDepth(0.5);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glPolygonOffset(0, -16777216.0f);
    glColor3f(0, 1, 0);
    glBegin(GL_POINTS);
    glVertex2f(5.5f, 6.5f);
    glEnd();
    glBegin(GL_LINES);
    glVertex2f(8.5f, 6.5f);
    glVertex2f(12.5f, 6.5f);
    glEnd();
    check(window_pixel(context, 5, 6) == 0x00ff00 && window_pixel(context, 9, 6) == 0x00ff00,
        "native points and lines retain their original depths with every polygon offset enabled");

    glDisable(GL_POLYGON_OFFSET_FILL);
    glColor3f(0, 0, 1);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x0000ff, "point and line offset enables do not affect filled polygons");
}

// --- Colour write masks (OpenGL 1.1 §§4.2.2 and 4.2.3) ---------------------

SXGL_CASE("4.2.2: colour write masks", rgba_state_and_begin_end_error)
{
    Context context(16, 16);
    GLboolean b[5] = {};
    GLint i[4] = {};
    GLfloat f[4] = {};

    b[4] = 42;
    glGetBooleanv(GL_COLOR_WRITEMASK, b);
    check(b[0] == GL_TRUE && b[1] == GL_TRUE && b[2] == GL_TRUE && b[3] == GL_TRUE && b[4] == 42,
        "all four channels initially enabled; the query writes exactly four values");

    glColorMask(2, GL_FALSE, GL_TRUE, GL_FALSE);
    glBegin(GL_TRIANGLES);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "ColorMask is rejected inside Begin/End");

    glGetBooleanv(GL_COLOR_WRITEMASK, b);
    glGetIntegerv(GL_COLOR_WRITEMASK, i);
    glGetFloatv(GL_COLOR_WRITEMASK, f);
    bool matches = true;
    for (int channel = 0; channel < 4; ++channel) {
        int expected = channel == 0 || channel == 2;
        matches &= b[channel] == expected && i[channel] == expected && f[channel] == (float)expected;
    }
    check(matches && glGetError() == GL_NO_ERROR, "nonzero enables a channel, and every query preserves RGBA order");

    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    glGetBooleanv(GL_COLOR_WRITEMASK, b);
    check(!b[0] && !b[1] && !b[2] && b[3], "alpha enable is stored independently of RGB");
}

SXGL_CASE("4.2.3: masked clears", preserves_unselected_channels_and_scissor)
{
    Context context(16, 16);
    glClearColor(1, 1, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    check(window_pixel(context, 0, 0) == 0x00ffff && window_pixel(context, 15, 15) == 0x00ffff,
        "full clear replaces red and blue while preserving green");

    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glScissor(3, 5, 4, 6);
    glEnable(GL_SCISSOR_TEST);
    glClearColor(1, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    check(window_pixel(context, 3, 5) == 0x0000ff && window_pixel(context, 6, 10) == 0x0000ff &&
        window_pixel(context, 2, 5) == 0x00ffff && window_pixel(context, 6, 11) == 0x00ffff,
        "scissored clear changes only the enabled channel inside the scissor");

    struct sx_rect damage = {};
    sxgl_swap_buffers(context.context, nullptr);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    const auto before = context.pixels;
    glClear(GL_COLOR_BUFFER_BIT);
    sxgl_swap_buffers(context.context, &damage);
    check(context.pixels == before && damage.width == 0 && damage.height == 0,
        "an alpha-only clear has no drawable channel and reports no colour damage");
}

SXGL_CASE("4.2.2: RGB visuals", bgra_bitmap_keeps_its_presentation_byte)
{
    Context context(16, 16, SX_PIXEL_FORMAT_BGRA8888);
    primitive_view();
    glClearColor(1, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE);
    glColor4ub(0, 255, 0, 0);
    depth_quad(0.5f);
    check(context.pixels[9 * 16 + 7] == 0xffffff00u,
        "partial RGB writes keep the BGRA bitmap opaque with alpha writes disabled");
}

SXGL_CASE("4.1 and 4.2.2: masked fragments", mask_applies_after_blending)
{
    Context context(16, 16);
    primitive_view();
    glClearColor(32.0f / 255, 64.0f / 255, 96.0f / 255, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE);
    glColor3ub(16, 32, 48);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x206060, "the enabled channel blends with its original destination");

    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA);
    glColor4ub(128, 144, 160, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x8060a0, "the RGB visual's destination alpha is one despite the mask");

    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColor4ub(255, 255, 255, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x8060a0, "disabling alpha writes leaves source alpha available for blending");

    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    glColor3ub(1, 2, 3);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x010203, "restoring all RGB channels takes effect on the next draw");
}

SXGL_CASE("4.2.2 and 4.2.3: depth with colour disabled", masked_draws_and_clears_still_write_depth)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_DEPTH_TEST);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glColor4f(1, 0, 0, 0);
    depth_quad(0.125f);
    glColor3f(1, 0, 0);
    depth_quad(0.25f);
    glDisable(GL_ALPHA_TEST);
    glFinish();
    check(window_pixel(context, 7, 6) == 0, "the depth-only draw leaves colour alone");

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColor3f(0, 1, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0, "the depth-only draw occludes a farther polygon");
    glDepthFunc(GL_EQUAL);
    depth_quad(0.25f);
    check(window_pixel(context, 7, 6) == 0x00ff00, "alpha rejection still applies with every colour channel disabled");
    glDepthFunc(GL_LESS);

    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glClearDepth(0.75);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    check(window_pixel(context, 0, 0) == 0, "a combined clear preserves all masked colour channels");
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColor3f(0, 0, 1);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x0000ff, "the combined clear still resets depth");
}

// --- Stencil (OpenGL 1.1 §§4.1.4, 4.1.5, 4.2.2 and 4.2.3) ------------------

GLint stencil_state(GLenum name)
{
    GLint value = -1;
    glGetIntegerv(name, &value);
    return value;
}

SXGL_CASE("4.1.4: stencil state", stencil_defaults_queries_and_errors)
{
    Context context(16, 16);
    check(glIsEnabled(GL_STENCIL_TEST) == GL_FALSE && stencil_state(GL_STENCIL_BITS) == 8,
        "the framebuffer has eight stencil bits and testing starts disabled");
    check(stencil_state(GL_STENCIL_FUNC) == GL_ALWAYS && stencil_state(GL_STENCIL_REF) == 0 &&
            stencil_state(GL_STENCIL_VALUE_MASK) == 255 && stencil_state(GL_STENCIL_WRITEMASK) == 255 &&
            stencil_state(GL_STENCIL_CLEAR_VALUE) == 0,
        "initial comparison, masks and clear value");
    check(stencil_state(GL_STENCIL_FAIL) == GL_KEEP && stencil_state(GL_STENCIL_PASS_DEPTH_FAIL) == GL_KEEP &&
            stencil_state(GL_STENCIL_PASS_DEPTH_PASS) == GL_KEEP, "all three actions initially keep stencil");

    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_GEQUAL, -5, 0x10f);
    glStencilMask(0x1f0);
    glStencilOp(GL_ZERO, GL_INCR, GL_DECR);
    glClearStencil(-2);
    check(glIsEnabled(GL_STENCIL_TEST) == GL_TRUE && stencil_state(GL_STENCIL_REF) == 0,
        "enabling stencil and clamping a negative reference");
    glStencilFunc(GL_GEQUAL, 999, 0x10f);
    GLfloat value_mask = 0;
    GLboolean enabled = GL_FALSE;
    glGetFloatv(GL_STENCIL_VALUE_MASK, &value_mask);
    glGetBooleanv(GL_STENCIL_TEST, &enabled);
    check(enabled == GL_TRUE && value_mask == 0x10f && stencil_state(GL_STENCIL_REF) == 255 &&
            stencil_state(GL_STENCIL_WRITEMASK) == 0x1f0 && stencil_state(GL_STENCIL_CLEAR_VALUE) == 254,
        "query conversions, high reference clamp and low eight bits of the clear value");

    glStencilFunc(GL_BLEND, 0, 0);
    check(glGetError() == GL_INVALID_ENUM, "invalid comparison is rejected");
    glStencilOp(GL_KEEP, GL_KEEP, GL_ALWAYS);
    check(glGetError() == GL_INVALID_ENUM, "invalid action is rejected without changing the other actions");
    for (void (*call)() : {+[] { glStencilFunc(GL_NEVER, 0, 0); }, +[] { glStencilMask(0); },
                          +[] { glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP); }, +[] { glClearStencil(0); },
                          +[] { glClear(GL_STENCIL_BUFFER_BIT); }}) {
        glBegin(GL_TRIANGLES);
        call();
        glEnd();
        check(glGetError() == GL_INVALID_OPERATION, "stencil state changes and clears are forbidden inside Begin/End");
    }
    check(stencil_state(GL_STENCIL_FUNC) == GL_GEQUAL && stencil_state(GL_STENCIL_REF) == 255 &&
            stencil_state(GL_STENCIL_WRITEMASK) == 0x1f0 && stencil_state(GL_STENCIL_FAIL) == GL_ZERO &&
            stencil_state(GL_STENCIL_PASS_DEPTH_FAIL) == GL_INCR && stencil_state(GL_STENCIL_PASS_DEPTH_PASS) == GL_DECR &&
            stencil_state(GL_STENCIL_CLEAR_VALUE) == 254 && glGetError() == GL_NO_ERROR,
        "rejected calls leave stencil state unchanged");
}

SXGL_CASE("4.1.4: stencil comparison", compares_masked_reference_to_masked_storage)
{
    Context context(16, 16);
    primitive_view();
    glClearStencil(0xa2);
    glClear(GL_STENCIL_BUFFER_BIT);
    glEnable(GL_STENCIL_TEST);
    const struct { GLenum function; GLint reference; bool pass; } cases[] = {
        {GL_NEVER, 0x72, false}, {GL_LESS, 0x71, true}, {GL_EQUAL, 0x72, true},
        {GL_LEQUAL, 0x73, false}, {GL_GREATER, 0x73, true}, {GL_NOTEQUAL, 0x72, false},
        {GL_GEQUAL, 0x71, false}, {GL_ALWAYS, 0x72, true},
    };
    for (const auto& entry : cases) {
        glClear(GL_COLOR_BUFFER_BIT);
        glStencilFunc(entry.function, entry.reference, 0x0f);
        glColor3ub(255, 255, 255);
        depth_quad(0.5f);
        check(window_pixel(context, 7, 6) == (entry.pass ? 0xffffffu : 0),
            "masked stencil comparison " + std::to_string(entry.function));
    }
}

SXGL_CASE("4.1.4 and 4.2.2: stencil operations", updates_saturate_and_obey_the_write_mask)
{
    Context context(16, 16);
    primitive_view();
    glEnable(GL_STENCIL_TEST);
    const struct { GLenum op; GLint initial; GLint reference; GLuint mask; GLint expected; } cases[] = {
        {GL_KEEP, 0x55, 0, 0xff, 0x55}, {GL_ZERO, 0xbe, 0, 0x0f, 0xb0},
        {GL_REPLACE, 0xa0, 0x3c, 0x0f, 0xac}, {GL_INVERT, 0x35, 0, 0xff, 0xca},
        {GL_INCR, 0x7f, 0, 0xf0, 0x8f}, {GL_INCR, 255, 0, 0xff, 255},
        {GL_DECR, 0x80, 0, 0x0f, 0x8f}, {GL_DECR, 0, 0, 0xff, 0},
        {GL_REPLACE, 0x9a, 0, 0xff00, 0x9a},
    };
    for (const auto& entry : cases) {
        glStencilMask(0xff);
        glClearStencil(entry.initial);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glStencilMask(entry.mask);
        glStencilOp(GL_KEEP, GL_KEEP, entry.op);
        glStencilFunc(GL_ALWAYS, entry.reference, 0);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        depth_quad(0.5f);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_EQUAL, entry.expected, 0xff);
        glColor3ub(255, 255, 255);
        depth_quad(0.5f);
        check(window_pixel(context, 7, 6) == 0xffffffu,
            "stencil operation " + std::to_string(entry.op) + " on " + std::to_string(entry.initial));
    }
}

SXGL_CASE("4.1.3–4.1.5: fragment ordering", alpha_stencil_and_depth_choose_the_correct_action)
{
    Context context(16, 16);
    primitive_view();
    glClearStencil(10);
    glClearDepth(0.5);
    glClear(GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glStencilOp(GL_ZERO, GL_INCR, GL_DECR);
    const struct { GLenum comparison; float depth; GLubyte alpha; GLint expected; } cases[] = {
        {GL_NEVER, 0.75f, 0, 10}, {GL_NEVER, 0.25f, 255, 0},
        {GL_ALWAYS, 0.75f, 255, 11}, {GL_ALWAYS, 0.25f, 255, 9},
    };
    for (const auto& entry : cases) {
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDepthMask(GL_FALSE);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glStencilFunc(entry.comparison, 0, 0xff);
        glStencilOp(GL_ZERO, GL_INCR, GL_DECR);
        glAlphaFunc(GL_GREATER, 0.5f);
        glColor4ub(255, 0, 0, entry.alpha);
        depth_quad(entry.depth);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilFunc(GL_EQUAL, entry.expected, 0xff);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glColor3ub(0, 255, 0);
        depth_quad(0.375f);
        check(window_pixel(context, 7, 6) == 0x00ff00u,
            "alpha, stencil and depth produce stencil " + std::to_string(entry.expected));
    }

    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glStencilFunc(GL_NEVER, 0, 0xff);
    glColor3ub(255, 0, 0);
    depth_quad(0.25f);
    glDisable(GL_STENCIL_TEST);
    glColor3ub(0, 255, 0);
    depth_quad(0.375f);
    check(window_pixel(context, 7, 6) == 0x00ff00u, "a stencil rejection writes neither colour nor depth");

    glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
    depth_quad(0.125f);
    glEnable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glStencilFunc(GL_EQUAL, 10, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glColor3ub(0, 0, 255);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0x0000ffu, "disabling stencil bypasses all stencil writes");
}

SXGL_CASE("4.2.3: stencil clears", respects_scissor_and_mask_with_tests_disabled_or_failing)
{
    Context context(16, 16);
    primitive_view();
    glClearStencil(0xa5);
    glClear(GL_STENCIL_BUFFER_BIT);
    glStencilMask(0x0f);
    glClearStencil(0x33);
    glClear(GL_STENCIL_BUFFER_BIT);

    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_NEVER, 0, 0xff);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_NEVER, 0);
    glScissor(4, 5, 4, 3);
    glEnable(GL_SCISSOR_TEST);
    glStencilMask(0xf0);
    glClearStencil(0x5a);
    glClear(GL_STENCIL_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glStencilMask(0xff00);
    glClearStencil(0);
    glClear(GL_STENCIL_BUFFER_BIT);
    glDisable(GL_ALPHA_TEST);

    sx_rect damage{};
    sxgl_swap_buffers(context.context, nullptr);
    glStencilMask(0);
    glClear(GL_STENCIL_BUFFER_BIT);
    sxgl_swap_buffers(context.context, &damage);
    check(damage.width == 0 && damage.height == 0, "stencil-only clear reports no colour damage");

    glStencilFunc(GL_EQUAL, 0x53, 0xff);
    glColor3ub(0, 255, 0);
    depth_quad(0.5f);
    glStencilFunc(GL_EQUAL, 0xa3, 0xff);
    glColor3ub(0, 0, 255);
    depth_quad(0.5f);
    check(window_pixel(context, 4, 5) == 0x00ff00u && window_pixel(context, 7, 7) == 0x00ff00u &&
            window_pixel(context, 3, 5) == 0x0000ffu && window_pixel(context, 7, 8) == 0x0000ffu,
        "only masked bits in the scissor change, even with failing fragment tests");

    Context other(16, 16);
    primitive_view();
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_EQUAL, 0, 0xff);
    depth_quad(0.5f);
    check(window_pixel(other, 7, 6) == 0xffffffu, "a second context has its own stencil buffer");

    sxgl_make_current(context.context);
    check(sxgl_context_resize(context.context, &context.bitmap) == 0, "reattaching the software framebuffer succeeds");
    glClear(GL_COLOR_BUFFER_BIT);
    glStencilFunc(GL_EQUAL, 0, 0xff);
    glColor3ub(255, 0, 0);
    depth_quad(0.5f);
    check(window_pixel(context, 7, 6) == 0xff0000u && glIsEnabled(GL_STENCIL_TEST),
        "reattaching resets stencil contents and retains stencil state");
}

// --- Raster position, bitmap and storage ----------------------------------

SXGL_CASE("2.12: raster position", transforms_and_captures_associated_state)
{
    Context context(16, 16);
    GLfloat position[4], colour[4], tex[4], distance;
    GLboolean valid;
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    glGetFloatv(GL_CURRENT_RASTER_COLOR, colour);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(position[0] == 0 && position[1] == 0 && position[2] == 0 && position[3] == 1 && valid,
        "the default is window origin and valid");
    check(colour[0] == 1 && colour[1] == 1 && colour[2] == 1 && colour[3] == 1,
        "the initial raster colour is white");

    glViewport(2, 4, 8, 8);
    glDepthRange(0.25, 0.75);
    glTranslatef(0.5f, -0.5f, 0.25f);
    glColor4f(0.25f, 0.5f, 1.0f, 0.75f);
    glTexCoord2f(0.75f, 0.25f);
    const GLdouble coords[] = {0, 0, 0, 2};
    glRasterPos4dv(coords);
    glLoadIdentity();
    glColor3f(0, 0, 0);
    glTexCoord2f(0, 0);
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    glGetFloatv(GL_CURRENT_RASTER_COLOR, colour);
    glGetFloatv(GL_CURRENT_RASTER_TEXTURE_COORDS, tex);
    glGetFloatv(GL_CURRENT_RASTER_DISTANCE, &distance);
    check(position[0] == 8 && position[1] == 6 && position[2] == 0.5625f && position[3] == 2,
        "raster position uses the modelview, viewport, depth range and clip W");
    check(colour[0] == 0.25f && colour[1] == 0.5f && colour[2] == 1 && colour[3] == 0.75f &&
            tex[0] == 0.75f && tex[1] == 0.25f && tex[2] == 0 && tex[3] == 1 && distance == 0.25f,
        "raster attributes survive subsequent current attribute and matrix changes");

    glRasterPos2i(-2, 0);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(!valid, "a position outside the clip volume is invalid");
    glBegin(GL_POINTS);
    glRasterPos2s(0, 0);
    glEnd();
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(glGetError() == GL_INVALID_OPERATION && !valid, "RasterPos inside Begin/End leaves the position invalid");
    const GLshort edge[] = {-1, 1, 0};
    glRasterPos3sv(edge);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(glGetError() == GL_NO_ERROR && valid, "the clip-volume boundary is included");
}

SXGL_CASE("3.7: bitmaps", applies_origin_and_motion_and_uses_default_row_padding)
{
    Context context(16, 16);
    GLfloat position[4];
    primitive_view();
    glColor3ub(255, 0, 0);
    glRasterPos2f(5.75f, 6.25f);
    glColor3ub(0, 0, 255);
    const GLubyte mask[] = {0x80, 0xff, 0xff, 0xff, 0x40};
    glBitmap(2, 2, 1.0f, 0.5f, 3.25f, -2.25f, mask);
    check(window_pixel(context, 4, 5) == 0xff0000u && window_pixel(context, 5, 5) == 0 &&
            window_pixel(context, 4, 6) == 0 && window_pixel(context, 5, 6) == 0xff0000u,
        "bits are MSB-first in bottom-up rows aligned to four bytes");
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    check(position[0] == 9 && position[1] == 4 && position[2] == 0.5f && position[3] == 1,
        "bitmap movement preserves raster depth and clip W");
    glBitmap(0, 0, 0, 0, -1, 1, nullptr);
    glBitmap(1, 1, 0, 0, 0, 0, mask);
    check(window_pixel(context, 8, 5) == 0xff0000u, "an empty bitmap still moves the raster position");

    glRasterPos2i(17, 0);
    glBitmap(1, 1, 0, 0, -16, 1, mask);
    GLboolean valid;
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(!valid && window_pixel(context, 1, 1) == 0, "an invalid raster position discards the bitmap and its motion");
    glRasterPos2i(2, 2);
    glBitmap(-1, 1, 0, 0, 1, 1, mask);
    check(glGetError() == GL_INVALID_VALUE, "negative bitmap dimensions are rejected");
    glBegin(GL_POINTS);
    glBitmap(1, 1, 0, 0, 1, 1, mask);
    glEnd();
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    check(glGetError() == GL_INVALID_OPERATION && position[0] == 2 && position[1] == 2 &&
            window_pixel(context, 2, 2) == 0, "invalid bitmap calls neither move nor draw");
}

SXGL_CASE("2.12 and 3.7: raster lighting and fog", captures_lit_colour_and_applies_current_fog)
{
    Context context(16, 16);
    primitive_view();
    const GLfloat black[] = {0, 0, 0, 1};
    const GLfloat red[] = {1, 0, 0, 1};
    const GLfloat blue[] = {0, 0, 1, 1};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
    glMaterialfv(GL_FRONT, GL_EMISSION, red);
    glEnable(GL_LIGHTING);
    glRasterPos3f(3.5f, 3.5f, -0.5f);
    glMaterialfv(GL_FRONT, GL_EMISSION, blue);
    glDisable(GL_LIGHTING);
    glFogfv(GL_FOG_COLOR, blue);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 0);
    glFogf(GL_FOG_END, 1);
    glEnable(GL_FOG);
    const GLubyte bit = 0x80;
    glBitmap(1, 1, 0, 0, 0, 0, &bit);
    uint32_t result = window_pixel(context, 3, 3);
    check(near(channel(result, 16), 0.5, 1) && near(channel(result, 0), 0.5, 1) &&
            channel(result, 8) == 0 && glGetError() == GL_NO_ERROR,
        "bitmap fog uses the captured distance and lit colour with the current fog settings");
}

SXGL_CASE("3.6.1: pixel storage", state_conversion_and_bit_offsets)
{
    Context context(16, 16);
    GLint value = 0;
    GLfloat floating = 0;
    GLboolean boolean = GL_FALSE;
    glGetIntegerv(GL_PACK_ALIGNMENT, &value);
    check(value == 4, "pack alignment defaults to four bytes");
    glPixelStorei(GL_PACK_SKIP_ROWS, 16777217);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &value);
    check(value == 16777217, "integer storage queries preserve all integer bits");
    glPixelStoref(GL_UNPACK_ROW_LENGTH, 8.7f);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 7);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStoref(GL_UNPACK_LSB_FIRST, -0.1f);
    glPixelStorei(GL_UNPACK_SWAP_BYTES, -3);
    glGetFloatv(GL_UNPACK_ROW_LENGTH, &floating);
    glGetBooleanv(GL_UNPACK_LSB_FIRST, &boolean);
    glGetIntegerv(GL_UNPACK_SWAP_BYTES, &value);
    check(floating == 9 && boolean && value == 1, "floating values round for integers and use nonzero for booleans");
    glPixelStorei(GL_UNPACK_ALIGNMENT, 3);
    check(glGetError() == GL_INVALID_VALUE, "non-power-of-two alignment is rejected");
    glPixelStorei(GL_UNPACK_SKIP_ROWS, -1);
    check(glGetError() == GL_INVALID_VALUE, "negative offsets are rejected");
    glPixelStorei(GL_CURRENT_RASTER_POSITION_VALID, 0);
    check(glGetError() == GL_INVALID_ENUM, "non-storage tokens are rejected");
    glBegin(GL_POINTS);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "pixel storage is client state set outside Begin/End");
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &value);
    check(value == 2, "an invalid storage call preserves the previous alignment");

    primitive_view();
    glRasterPos2i(2, 3);
    const GLubyte mask[] = {0xff, 0xff, 0x80, 0x01, 0x00, 0x02};
    glBitmap(3, 2, 0, 0, 0, 0, mask);
    check(window_pixel(context, 2, 3) == 0xffffffu && window_pixel(context, 3, 3) == 0xffffffu &&
            window_pixel(context, 4, 3) == 0 && window_pixel(context, 4, 4) == 0xffffffu &&
            window_pixel(context, 2, 4) == 0 && window_pixel(context, 3, 4) == 0,
        "row and bit offsets apply before alignment and LSB-first extraction across bytes");
    {
        Context other(16, 16);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &value);
        check(value == 4, "pixel storage state belongs to the context");
    }
}

SXGL_CASE("3.6.1: texture unpack", aligns_uploads_and_applies_subimage_skips)
{
    Context context(16, 16);
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    const GLubyte image[] = {255, 0, 0, 0, 0, 255, 0};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, image);
    glEnable(GL_TEXTURE_2D);
    primitive_view();
    glTexCoord2f(0.5f, 0.75f);
    glRasterPos2i(3, 3);
    const GLubyte bit = 0x80;
    glBitmap(1, 1, 0, 0, 0, 0, &bit);
    check(window_pixel(context, 3, 3) == 0x00ff00u,
        "bitmap samples at captured texture coordinates and the RGB upload has four-byte rows");

    const GLubyte source[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255};
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 2);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 1, 1, 1, GL_RGB, GL_UNSIGNED_BYTE, source);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glRasterPos2i(4, 3);
    glTexCoord2f(0.5f, 0.25f);
    glBitmap(1, 1, 0, 0, 0, 0, &bit);
    check(window_pixel(context, 4, 3) == 0x0000ffu && glGetError() == GL_NO_ERROR,
        "subimage source skips are independent of destination and later texture coordinates");
}

// --- Pixel rectangles (OpenGL 1.1 §§3.6 and 4.3) ----------------------------

SXGL_CASE("3.6.2: pixel transfer", defaults_queries_and_map_conversion)
{
    Context context(16, 16);
    GLint value = 0;
    GLfloat real = 0;
    GLboolean flag = GL_TRUE;
    glGetIntegerv(GL_MAX_PIXEL_MAP_TABLE, &value);
    check(value >= 32, "supports at least 32 entries per pixel map");
    glGetIntegerv(GL_PIXEL_MAP_I_TO_R_SIZE, &value);
    glGetPixelMapfv(GL_PIXEL_MAP_I_TO_R, &real);
    glGetBooleanv(GL_MAP_COLOR, &flag);
    check(value == 1 && real == 0 && !flag, "mapping starts disabled with one zero entry per map");
    glGetFloatv(GL_RED_SCALE, &real);
    check(real == 1, "the initial scale is one");
    glGetFloatv(GL_DEPTH_BIAS, &real);
    check(real == 0, "the initial bias is zero");
    glGetFloatv(GL_ZOOM_Y, &real);
    check(real == 1, "the initial zoom is one");

    const GLushort red[] = {0, 32768, 65535};
    const GLuint indices[] = {0, 0xffffffffu};
    const GLfloat stencil[] = {0.49f, 3.6f};
    GLfloat floats[3];
    GLuint integers[3] = {};
    GLushort shorts[3] = {};
    glPixelMapusv(GL_PIXEL_MAP_R_TO_R, 3, red);
    glPixelMapuiv(GL_PIXEL_MAP_I_TO_I, 2, indices);
    glPixelMapfv(GL_PIXEL_MAP_S_TO_S, 2, stencil);
    glGetIntegerv(GL_PIXEL_MAP_R_TO_R_SIZE, &value);
    glGetPixelMapfv(GL_PIXEL_MAP_R_TO_R, floats);
    glGetPixelMapusv(GL_PIXEL_MAP_R_TO_R, shorts);
    check(value == 3 && floats[0] == 0 && std::abs(floats[1] - 32768.0f / 65535.0f) < 0.00001f &&
            floats[2] == 1 && shorts[1] == 32768 && shorts[2] == 65535,
        "component maps scale unsigned inputs and accept non-power-of-two lengths");
    glGetPixelMapuiv(GL_PIXEL_MAP_I_TO_I, integers);
    check(integers[1] == 0xffffffffu, "index maps preserve full unsigned indices");
    glGetPixelMapuiv(GL_PIXEL_MAP_S_TO_S, integers);
    check(integers[0] == 0 && integers[1] == 4, "stencil map floats round to integer indices");

    glPixelTransferf(GL_INDEX_SHIFT, -1.6f);
    glPixelTransferi(GL_INDEX_OFFSET, 16777217);
    glPixelTransferf(GL_MAP_COLOR, -0.01f);
    glPixelTransferi(GL_DEPTH_SCALE, -2);
    glGetIntegerv(GL_INDEX_SHIFT, &value);
    check(value == -2, "transfer indices round to nearest");
    glGetIntegerv(GL_INDEX_OFFSET, &value);
    check(value == 16777217, "integer offset is stored without float rounding");
    glGetBooleanv(GL_MAP_COLOR, &flag);
    glGetFloatv(GL_DEPTH_SCALE, &real);
    check(flag && real == -2, "transfer setters perform boolean and real conversion");
    glPixelMapusv(GL_PIXEL_MAP_I_TO_R, 3, red);
    check(glGetError() == GL_INVALID_VALUE, "maps addressed by an index require power-of-two sizes");
    glPixelMapusv(GL_PIXEL_MAP_R_TO_R, 0, red);
    check(glGetError() == GL_INVALID_VALUE, "empty maps are rejected");
    glPixelTransferi(GL_ZOOM_X, 3);
    check(glGetError() == GL_INVALID_ENUM, "zoom is set with PixelZoom");
    glGetPixelMapfv(GL_RED_BIAS, floats);
    check(glGetError() == GL_INVALID_ENUM, "GetPixelMap validates its target");
}

SXGL_CASE("3.6.3: pixel zoom", uses_half_open_pixel_centres_and_keeps_raster_position)
{
    Context context(16, 16);
    primitive_view();
    glRasterPos2f(6.5f, 6.5f);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const GLubyte rgb[] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0};
    glPixelZoom(-1, 1.5f);
    glDrawPixels(2, 2, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    check(window_pixel(context, 4, 6) == 0x00ff00 && window_pixel(context, 5, 6) == 0xff0000 &&
            window_pixel(context, 4, 7) == 0x00ff00 && window_pixel(context, 5, 8) == 0x0000ff &&
            window_pixel(context, 4, 8) == 0xffff00,
        "negative X reverses columns and fractional Y samples by pixel centre");
    check(window_pixel(context, 3, 6) == 0 && window_pixel(context, 6, 6) == 0 &&
            window_pixel(context, 4, 9) == 0, "coverage excludes the upper and right edges");
    GLfloat position[4];
    glGetFloatv(GL_CURRENT_RASTER_POSITION, position);
    check(position[0] == 6.5 && position[1] == 6.5, "DrawPixels does not advance the raster position");

    glRasterPos2f(10, 10);
    glPixelZoom(0, 2);
    glDrawPixels(1, 1, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    check(window_pixel(context, 10, 10) == 0, "zero zoom generates no fragments");
    glRasterPos2f(-1, 10);
    glPixelZoom(2, 2);
    glDrawPixels(1, 1, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    check(window_pixel(context, 0, 10) == 0, "invalid raster position discards drawing");
}

SXGL_CASE("3.6.3 and 4.3.2: colour pixel data", unpack_pack_and_byte_order)
{
    Context context(16, 16, SX_PIXEL_FORMAT_BGRA8888);
    primitive_view();
    glRasterPos2i(2, 3);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 3);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
    glPixelStorei(GL_UNPACK_SWAP_BYTES, 1);
    /* One red ushort at the second position of each eight-byte row. */
    const GLubyte source[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0x80, 0x00};
    glDrawPixels(1, 2, GL_RED, GL_UNSIGNED_SHORT, source);
    check(window_pixel(context, 2, 3) == 0xff0000 && window_pixel(context, 2, 4) == 0x800000,
        "draw honors unpack row layout and swapped 16-bit components");

    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 3);
    glPixelStorei(GL_PACK_SKIP_ROWS, 1);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 1);
    glPixelStorei(GL_PACK_SWAP_BYTES, 1);
    glScissor(0, 0, 0, 0);
    glEnable(GL_SCISSOR_TEST);
    GLubyte packed[48];
    std::memset(packed, 0x55, sizeof(packed));
    glReadPixels(2, 3, 1, 2, GL_LUMINANCE_ALPHA, GL_UNSIGNED_SHORT, packed);
    check(packed[20] == 0xff && packed[21] == 0xff && packed[22] == 0xff && packed[23] == 0xff &&
            packed[36] == 0x80 && packed[37] == 0x80 && packed[38] == 0xff && packed[39] == 0xff,
        "read ignores scissor and packs swapped components, with alpha one");
    check(packed[19] == 0x55 && packed[24] == 0x55 && packed[35] == 0x55,
        "read preserves skipped pixels and row padding");

    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_PACK_SWAP_BYTES, 0);
    float linear[4] = {};
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    glPixelTransferf(GL_GREEN_BIAS, 0.25f);
    glReadPixels(2, 3, 1, 1, GL_RGBA, GL_FLOAT, linear);
    check(linear[0] == 0.5f && linear[1] == 0.25f && linear[2] == 0.0f && linear[3] == 1.0f,
        "read applies pixel transfer to the raw framebuffer colour");
    check(glGetError() == GL_NO_ERROR, "all supported colour layouts are accepted");
}

SXGL_CASE("3.6.4: pixel transfer lookup", component_and_colour_index_draws)
{
    Context context(16, 16);
    primitive_view();
    const GLfloat red[] = {1.0f, 0.0f, 0.25f};
    const GLfloat zero = 0;
    const GLfloat one = 1;
    glPixelMapfv(GL_PIXEL_MAP_R_TO_R, 3, red);
    glPixelMapfv(GL_PIXEL_MAP_G_TO_G, 1, &zero);
    glPixelMapfv(GL_PIXEL_MAP_B_TO_B, 1, &zero);
    glPixelMapfv(GL_PIXEL_MAP_A_TO_A, 1, &one);
    glPixelTransferi(GL_MAP_COLOR, 1);
    glPixelTransferf(GL_RED_SCALE, -1);
    glPixelTransferf(GL_RED_BIAS, 1);
    const GLbyte bytes[] = {127, 63, -128};
    glRasterPos2i(2, 3);
    glDrawPixels(3, 1, GL_RED, GL_BYTE, bytes);
    check(window_pixel(context, 2, 3) == 0xff0000 && window_pixel(context, 3, 3) == 0 &&
            window_pixel(context, 4, 3) == 0x400000, "signed conversion, scale, bias, clamp and nearest map lookup");

    const GLfloat index_to_green[] = {0, 1, 0, 0};
    glPixelMapfv(GL_PIXEL_MAP_I_TO_G, 4, index_to_green);
    glPixelMapfv(GL_PIXEL_MAP_I_TO_A, 1, &one);
    glPixelTransferi(GL_INDEX_SHIFT, 1);
    glPixelTransferi(GL_INDEX_OFFSET, 1);
    const GLubyte bit = 0x80;
    glRasterPos2i(2, 4);
    glDrawPixels(2, 1, GL_COLOR_INDEX, GL_BITMAP, &bit);
    check(window_pixel(context, 2, 4) == 0 && window_pixel(context, 3, 4) == 0x00ff00,
        "index draws always use the index-to-RGBA maps after shift and offset");
}

SXGL_CASE("4.3.3: colour copies", snapshots_overlap_and_applies_transfer_once)
{
    Context context(16, 16);
    primitive_view();
    glRasterPos2i(2, 2);
    const GLubyte rgba[] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255};
    glDrawPixels(3, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 100);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 100);
    glRasterPos2i(3, 2);
    glCopyPixels(2, 2, 3, 1, GL_COLOR);
    check(window_pixel(context, 2, 2) == 0xff0000 && window_pixel(context, 3, 2) == 0x800000 &&
            window_pixel(context, 4, 2) == 0x00ff00 && window_pixel(context, 5, 2) == 0x0000ff,
        "overlapping copy reads the original source with one transfer and no client layout");
}

SXGL_CASE("4.3: depth pixels", draws_tests_reads_and_copies_depth)
{
    Context context(16, 16);
    primitive_view();
    glClearDepth(0.75);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glColor3ub(0, 255, 0);
    glRasterPos2i(2, 3);
    glPixelTransferf(GL_DEPTH_SCALE, 0.5f);
    glPixelTransferf(GL_DEPTH_BIAS, 0.125f);
    const GLfloat depth[] = {0.5f, 2.0f};
    glDrawPixels(2, 1, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    check(window_pixel(context, 2, 3) == 0x00ff00 && window_pixel(context, 3, 3) == 0,
        "depth rectangles take colour from raster state and test the transferred depth");

    GLfloat read[2];
    glReadPixels(2, 3, 2, 1, GL_DEPTH_COMPONENT, GL_FLOAT, read);
    check(read[0] == 0.3125f && read[1] == 0.5f, "depth read applies transfer and keeps the rejected fragment out");
    glDepthFunc(GL_ALWAYS);
    glColor3ub(255, 0, 0);
    glRasterPos2i(4, 4);
    glCopyPixels(2, 3, 2, 1, GL_DEPTH);
    glPixelTransferf(GL_DEPTH_SCALE, 1);
    glPixelTransferf(GL_DEPTH_BIAS, 0);
    glReadPixels(4, 4, 2, 1, GL_DEPTH_COMPONENT, GL_FLOAT, read);
    check(read[0] == 0.3125f && read[1] == 0.5f && window_pixel(context, 4, 4) == 0xff0000,
        "depth copy applies transfer once and uses the destination raster colour");
}

SXGL_CASE("4.3: stencil pixels", bypasses_fragment_tests_and_respects_masks_and_pack_bits)
{
    Context context(16, 16);
    primitive_view();
    glClearStencil(0xa0);
    glClear(GL_STENCIL_BUFFER_BIT);
    glStencilMask(0x0f);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_NEVER, 0, 0xff);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_NEVER);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_NEVER, 0);
    glScissor(3, 3, 2, 1);
    glEnable(GL_SCISSOR_TEST);
    const GLuint map[] = {7, 6, 5, 4};
    glPixelMapuiv(GL_PIXEL_MAP_S_TO_S, 4, map);
    glPixelTransferi(GL_INDEX_SHIFT, -1);
    glPixelTransferi(GL_INDEX_OFFSET, 1);
    glPixelTransferi(GL_MAP_STENCIL, 1);
    glRasterPos2i(2, 3);
    const GLubyte indices[] = {0, 2, 4};
    glDrawPixels(3, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, indices);
    glPixelTransferi(GL_INDEX_SHIFT, 0);
    glPixelTransferi(GL_INDEX_OFFSET, 0);
    glPixelTransferi(GL_MAP_STENCIL, 0);
    GLubyte read[3];
    glReadPixels(2, 3, 3, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, read);
    check(read[0] == 0xa0 && read[1] == 0xa5 && read[2] == 0xa4,
        "stencil draw honors scissor, index shift, offset, mapping and write mask and bypasses fragment tests");

    glDisable(GL_SCISSOR_TEST);
    glScissor(0, 0, 0, 0);
    glRasterPos2i(6, 3);
    glPixelTransferi(GL_INDEX_OFFSET, 1);
    glCopyPixels(3, 3, 2, 1, GL_STENCIL);
    glPixelTransferi(GL_INDEX_OFFSET, 0);
    glReadPixels(6, 3, 2, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, read);
    check(read[0] == 0xa6 && read[1] == 0xa5 && window_pixel(context, 6, 3) == 0,
        "stencil copy preserves masked bits, applies index transfer and leaves colour alone");

    glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
    glPixelStorei(GL_PACK_LSB_FIRST, 1);
    GLubyte bits = 0xff;
    glReadPixels(6, 3, 2, 1, GL_STENCIL_INDEX, GL_BITMAP, &bits);
    check(bits == 0xfb, "stencil bitmap read packs low bits and preserves neighboring bits");
}

SXGL_CASE("3.6.4 and 3.8.1: texture pixel transfer", uploads_and_subimages_share_pixel_conversion)
{
    Context context(16, 16);
    primitive_view();
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glEnable(GL_TEXTURE_2D);
    glTexCoord2f(0.5f, 0.5f);
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    glPixelTransferf(GL_BLUE_BIAS, 0.25f);
    const GLushort texel[] = {65535, 0, 0};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGB, GL_UNSIGNED_SHORT, texel);

    const GLubyte mark = 0x80;
    glRasterPos2i(5, 5);
    glBitmap(1, 1, 0, 0, 0, 0, &mark);
    check(window_pixel(context, 5, 5) == 0x800040, "texture upload applies scaling and bias before storage");

    const GLfloat green[] = {0, 1};
    const GLfloat alpha = 1;
    const GLubyte index = 1;
    glPixelMapfv(GL_PIXEL_MAP_I_TO_G, 2, green);
    glPixelMapfv(GL_PIXEL_MAP_I_TO_A, 1, &alpha);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_COLOR_INDEX, GL_UNSIGNED_BYTE, &index);
    glRasterPos2i(6, 5);
    glBitmap(1, 1, 0, 0, 0, 0, &mark);
    check(window_pixel(context, 6, 5) == 0x00ff00 && glGetError() == GL_NO_ERROR,
        "indexed subimage uploads use index-to-RGBA mapping");
}

SXGL_CASE("3.6 and 4.3: pixel operation errors", rejects_bad_enum_dimension_and_begin_end)
{
    Context context(16, 16);
    GLubyte pixel[4] = {};
    glDrawPixels(-1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    check(glGetError() == GL_INVALID_VALUE, "DrawPixels rejects negative dimensions");
    glDrawPixels(1, 1, GL_RGBA, GL_BITMAP, pixel);
    check(glGetError() == GL_INVALID_ENUM, "GL_BITMAP only encodes index pixels");
    glReadPixels(0, 0, 1, 1, GL_COLOR_INDEX, GL_UNSIGNED_BYTE, pixel);
    check(glGetError() == GL_INVALID_OPERATION, "RGBA contexts cannot read colour indices");
    glCopyPixels(0, 0, 1, 1, GL_RGB);
    check(glGetError() == GL_INVALID_ENUM, "CopyPixels requires a buffer selector");
    const auto check_inside = [](const auto& draw, const char* name) {
        glBegin(GL_POINTS);
        draw();
        glEnd();
        check(glGetError() == GL_INVALID_OPERATION, name);
    };
    check_inside([&] { glDrawPixels(1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel); }, "DrawPixels inside Begin");
    check_inside([&] { glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel); }, "ReadPixels inside Begin");
    check_inside([] { glCopyPixels(0, 0, 1, 1, GL_COLOR); }, "CopyPixels inside Begin");
    check_inside([] { glPixelZoom(2, 2); }, "PixelZoom inside Begin");
    check_inside([] { glPixelTransferi(GL_MAP_COLOR, 1); }, "PixelTransfer inside Begin");
    check_inside([] { const GLfloat zero = 0; glPixelMapfv(GL_PIXEL_MAP_R_TO_R, 1, &zero); }, "PixelMap inside Begin");
}

// --- Lighting --------------------------------------------------------------

std::string rgb(uint32_t colour)
{
    char text[16];
    std::snprintf(text, sizeof(text), "#%06x", colour);
    return text;
}

// A square over the whole 8x8 viewport, at eye depth -1, facing the viewer
// (normal +z), wound counter-clockwise unless `clockwise`.
void lit_square(bool clockwise = false)
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, 0.5, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glClear(GL_COLOR_BUFFER_BIT);
    glNormal3f(0.0f, 0.0f, 1.0f);
    glBegin(GL_QUADS);
    if (clockwise) {
        glVertex3f(-1.0f, -1.0f, -1.0f);
        glVertex3f(-1.0f, 1.0f, -1.0f);
        glVertex3f(1.0f, 1.0f, -1.0f);
        glVertex3f(1.0f, -1.0f, -1.0f);
    } else {
        glVertex3f(-1.0f, -1.0f, -1.0f);
        glVertex3f(1.0f, -1.0f, -1.0f);
        glVertex3f(1.0f, 1.0f, -1.0f);
        glVertex3f(-1.0f, 1.0f, -1.0f);
    }
    glEnd();
    glFinish();
}

// Lighting with nothing but what the case sets: no global ambient, a black
// material, light 0 directional along +z.
void dark_scene()
{
    const GLfloat black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const GLfloat along_z[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
    glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, black);
    glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, black);
    glLightfv(GL_LIGHT0, GL_POSITION, along_z);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
}

bool equal4(const GLfloat* got, float a, float b, float c, float d)
{
    return got[0] == a && got[1] == b && got[2] == c && got[3] == d;
}

SXGL_CASE("lighting", initial_state_is_the_specified_one)
{
    Context context(8, 8);
    GLfloat v[4] = {};
    GLint i[4] = {};
    glGetIntegerv(GL_MAX_LIGHTS, i);
    check(i[0] >= 8, "GL_MAX_LIGHTS is at least 8 (" + std::to_string(i[0]) + ")");
    glGetLightfv(GL_LIGHT0, GL_DIFFUSE, v);
    check(equal4(v, 1, 1, 1, 1), "light 0 diffuse is (1, 1, 1, 1)");
    glGetLightfv(GL_LIGHT0, GL_SPECULAR, v);
    check(equal4(v, 1, 1, 1, 1), "light 0 specular is (1, 1, 1, 1)");
    glGetLightfv(GL_LIGHT7, GL_DIFFUSE, v);
    check(equal4(v, 0, 0, 0, 1), "light 7 diffuse is (0, 0, 0, 1)");
    glGetLightfv(GL_LIGHT7, GL_SPECULAR, v);
    check(equal4(v, 0, 0, 0, 1), "light 7 specular is (0, 0, 0, 1)");
    glGetLightfv(GL_LIGHT3, GL_POSITION, v);
    check(equal4(v, 0, 0, 1, 0), "a light's position is (0, 0, 1, 0)");
    glGetLightfv(GL_LIGHT3, GL_SPOT_DIRECTION, v);
    check(v[0] == 0 && v[1] == 0 && v[2] == -1, "its spot direction is (0, 0, -1)");
    glGetLightfv(GL_LIGHT3, GL_SPOT_CUTOFF, v);
    check(v[0] == 180.0f, "its spot cutoff is 180");
    glGetLightfv(GL_LIGHT3, GL_CONSTANT_ATTENUATION, v);
    check(v[0] == 1.0f, "its constant attenuation is 1");
    glGetMaterialfv(GL_FRONT, GL_AMBIENT, v);
    check(equal4(v, 0.2f, 0.2f, 0.2f, 1), "material ambient is (0.2, 0.2, 0.2, 1)");
    glGetMaterialfv(GL_BACK, GL_DIFFUSE, v);
    check(equal4(v, 0.8f, 0.8f, 0.8f, 1), "back material diffuse is (0.8, 0.8, 0.8, 1)");
    glGetMaterialfv(GL_FRONT, GL_SPECULAR, v);
    check(equal4(v, 0, 0, 0, 1), "material specular is (0, 0, 0, 1)");
    glGetMaterialfv(GL_FRONT, GL_SHININESS, v);
    check(v[0] == 0.0f, "material shininess is 0");
    glGetMaterialfv(GL_FRONT, GL_COLOR_INDEXES, v);
    check(v[0] == 0 && v[1] == 1 && v[2] == 1, "material colour indexes are (0, 1, 1)");
    glGetFloatv(GL_LIGHT_MODEL_AMBIENT, v);
    check(equal4(v, 0.2f, 0.2f, 0.2f, 1), "the light model ambient is (0.2, 0.2, 0.2, 1)");
    glGetIntegerv(GL_LIGHT_MODEL_LOCAL_VIEWER, i);
    check(i[0] == 0, "the viewer is infinite");
    glGetIntegerv(GL_LIGHT_MODEL_TWO_SIDE, i);
    check(i[0] == 0, "lighting is one-sided");
    glGetIntegerv(GL_COLOR_MATERIAL_FACE, i);
    check(i[0] == GL_FRONT_AND_BACK, "GL_COLOR_MATERIAL_FACE is GL_FRONT_AND_BACK");
    glGetIntegerv(GL_COLOR_MATERIAL_PARAMETER, i);
    check(i[0] == GL_AMBIENT_AND_DIFFUSE, "GL_COLOR_MATERIAL_PARAMETER is GL_AMBIENT_AND_DIFFUSE");
    check(glIsEnabled(GL_NORMALIZE) == GL_FALSE, "GL_NORMALIZE is off");
    check(glIsEnabled(GL_LIGHT7) == GL_FALSE, "light 7 is off");
    check(glGetError() == GL_NO_ERROR, "no query raised an error");
}

SXGL_CASE("lighting", parameters_and_their_errors)
{
    Context context(8, 8);
    GLfloat v[4] = {};
    GLint i[4] = {};

    glEnable(GL_LIGHT7);
    check(glIsEnabled(GL_LIGHT7) == GL_TRUE && glGetError() == GL_NO_ERROR, "GL_LIGHT7 is a capability");
    glEnable(GL_LIGHT0 + 8);
    check(glGetError() == GL_INVALID_ENUM, "GL_LIGHT0 + GL_MAX_LIGHTS is not");

    // The position is stored in eye coordinates: the modelview of the call.
    const GLfloat position[4] = {1.0f, 2.0f, 3.0f, 1.0f};
    glTranslatef(10.0f, 0.0f, 0.0f);
    glLightfv(GL_LIGHT1, GL_POSITION, position);
    glLoadIdentity();
    glGetLightfv(GL_LIGHT1, GL_POSITION, v);
    check(equal4(v, 11, 2, 3, 1), "glLightfv(GL_POSITION) is transformed by the modelview of the call");

    // Integer colours map linearly: the largest integer is 1.0, and back.
    const GLint full[4] = {2147483647, 0, -2147483647 - 1, 2147483647};
    glLightiv(GL_LIGHT2, GL_SPECULAR, full);
    glGetLightfv(GL_LIGHT2, GL_SPECULAR, v);
    check(v[0] == 1.0f && std::fabs(v[1]) < 1e-6f && v[2] == -1.0f, "glLightiv maps colour integers to [-1, 1]");
    glGetLightiv(GL_LIGHT2, GL_SPECULAR, i);
    check(i[0] == 2147483647 && i[2] == -2147483647 - 1, "glGetLightiv maps them back");
    glLighti(GL_LIGHT2, GL_SPOT_EXPONENT, 7);
    glGetLightiv(GL_LIGHT2, GL_SPOT_EXPONENT, i);
    check(i[0] == 7, "a scalar converts directly");
    check(glGetError() == GL_NO_ERROR, "no error so far");

    glLightf(GL_LIGHT0, GL_DIFFUSE, 1.0f);
    check(glGetError() == GL_INVALID_ENUM, "glLightf with a vector parameter is GL_INVALID_ENUM");
    glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 129.0f);
    check(glGetError() == GL_INVALID_VALUE, "a spot exponent above 128 is GL_INVALID_VALUE");
    glLightModelf(GL_LIGHT_MODEL_AMBIENT, 1.0f);
    check(glGetError() == GL_INVALID_ENUM, "glLightModelf with the ambient vector is GL_INVALID_ENUM");
    glMaterialf(GL_FRONT, GL_AMBIENT, 1.0f);
    check(glGetError() == GL_INVALID_ENUM, "glMaterialf takes only GL_SHININESS");
    glMaterialf(GL_FRONT, GL_SHININESS, 128.5f);
    check(glGetError() == GL_INVALID_VALUE, "a shininess above 128 is GL_INVALID_VALUE");
    glGetMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, v);
    check(glGetError() == GL_INVALID_ENUM, "glGetMaterial names one face");
    glGetMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, v);
    check(glGetError() == GL_INVALID_ENUM, "GL_AMBIENT_AND_DIFFUSE is not a query");

    glMateriali(GL_BACK, GL_SHININESS, 64);
    glGetMaterialiv(GL_BACK, GL_SHININESS, i);
    glGetMaterialfv(GL_FRONT, GL_SHININESS, v);
    check(i[0] == 64 && v[0] == 0.0f, "GL_BACK sets the back material alone");
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1);
    glGetIntegerv(GL_LIGHT_MODEL_TWO_SIDE, i);
    check(i[0] == 1, "glLightModeli sets two-sided lighting");
    glColorMaterial(GL_BACK, GL_SPECULAR);
    glGetIntegerv(GL_COLOR_MATERIAL_FACE, i);
    check(i[0] == GL_BACK && glGetError() == GL_NO_ERROR, "glColorMaterial takes GL_BACK and GL_SPECULAR");

    // Inside glBegin/glEnd, glMaterial is legal and glLight is not.
    const GLfloat red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    glBegin(GL_TRIANGLES);
    glMaterialfv(GL_FRONT, GL_EMISSION, red);
    const GLenum material_error = glGetError();
    glLightfv(GL_LIGHT0, GL_DIFFUSE, red);
    const GLenum light_error = glGetError();
    glEnd();
    check(material_error == GL_NO_ERROR, "glMaterial between glBegin and glEnd is legal");
    check(light_error == GL_INVALID_OPERATION, "glLight between glBegin and glEnd is GL_INVALID_OPERATION");
}

SXGL_CASE("lighting", specular_follows_the_half_vector)
{
    // Light 0 at 60 degrees from the normal, infinite viewer: the half
    // vector is 30 degrees off it, so the specular term is cos(30)^10.
    Context context(8, 8);
    dark_scene();
    const GLfloat slanted[4] = {0.0f, std::sqrt(3.0f) / 2.0f, 0.5f, 0.0f};
    const GLfloat red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, slanted);
    glMaterialfv(GL_FRONT, GL_SPECULAR, red);
    glMaterialf(GL_FRONT, GL_SHININESS, 10.0f);
    lit_square();
    const double expected = std::pow(std::cos(3.14159265358979 / 6.0), 10.0);
    const uint32_t got = pixel(context, 4, 4);
    check(near(channel(got, 16), expected) && channel(got, 8) == 0 && channel(got, 0) == 0,
        "the highlight is cos(30)^10 of red: " + rgb(got));

    // No specular light where there is no diffuse light, even at shininess 0.
    const GLfloat behind[4] = {0.0f, 0.0f, -1.0f, 0.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, behind);
    glMaterialf(GL_FRONT, GL_SHININESS, 0.0f);
    lit_square();
    check(pixel(context, 4, 4) == 0, "a light behind the surface adds no highlight: " + rgb(pixel(context, 4, 4)));
}

SXGL_CASE("lighting", a_local_viewer_moves_the_highlight)
{
    // Light along +z onto a square at depth -1 whose corners are at
    // (+-1, +-1). Infinite viewer: n.h = 1, the full highlight. Local viewer:
    // every corner sees the eye along (-+1, -+1, 1)/sqrt(3), so n.h is
    // (1 + 1/sqrt(3)) / |(1/sqrt(3), 1/sqrt(3), 1 + 1/sqrt(3))| at each.
    Context context(8, 8);
    dark_scene();
    const GLfloat white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    glMaterialfv(GL_FRONT, GL_SPECULAR, white);
    glMaterialf(GL_FRONT, GL_SHININESS, 20.0f);
    lit_square();
    check(pixel(context, 4, 4) == 0xffffffu, "infinite viewer: the full highlight, " + rgb(pixel(context, 4, 4)));
    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
    lit_square();
    const double k = 1.0 / std::sqrt(3.0);
    const double n_dot_h = (1.0 + k) / std::sqrt(2.0 * k * k + (1.0 + k) * (1.0 + k));
    const uint32_t got = pixel(context, 4, 4);
    check(near(channel(got, 0), std::pow(n_dot_h, 20.0)), "local viewer: (n.h)^20, " + rgb(got));
}

SXGL_CASE("lighting", two_sided_lighting_lights_the_back_with_its_own_material)
{
    // The front material is diffuse green, the back one emits red and is
    // diffuse blue. The square is wound clockwise, so it shows its back.
    Context context(8, 8);
    dark_scene();
    const GLfloat green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const GLfloat red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const GLfloat blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    glMaterialfv(GL_FRONT, GL_DIFFUSE, green);
    glMaterialfv(GL_BACK, GL_EMISSION, red);
    glMaterialfv(GL_BACK, GL_DIFFUSE, blue);
    lit_square(true);
    check(pixel(context, 4, 4) == 0x00ff00u, "one-sided: a back face shows the front material, " +
            rgb(pixel(context, 4, 4)));
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
    lit_square(true);
    // The back face's normal is reversed, so the light along +z is behind it
    // and the blue diffuse adds nothing.
    check(pixel(context, 4, 4) == 0xff0000u, "two-sided: the back material, with the normal reversed, " +
            rgb(pixel(context, 4, 4)));
    lit_square(false);
    check(pixel(context, 4, 4) == 0x00ff00u, "two-sided: a front face keeps the front material, " +
            rgb(pixel(context, 4, 4)));
    glFrontFace(GL_CW);
    lit_square(true);
    check(pixel(context, 4, 4) == 0x00ff00u, "glFrontFace(GL_CW) decides which face that is, " +
            rgb(pixel(context, 4, 4)));
}

SXGL_CASE("lighting", normals_are_normalized_only_when_asked)
{
    // glScalef(2) shrinks the transformed normal to length 1/2.
    Context context(8, 8);
    dark_scene();
    const GLfloat grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    glMaterialfv(GL_FRONT, GL_DIFFUSE, grey);
    glScalef(2.0f, 2.0f, 2.0f);
    // The square is drawn at half size so it still covers the viewport.
    auto draw = [&]() {
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(-1.0, 1.0, -1.0, 1.0, 0.5, 10.0);
        glMatrixMode(GL_MODELVIEW);
        glClear(GL_COLOR_BUFFER_BIT);
        glNormal3f(0.0f, 0.0f, 1.0f);
        glBegin(GL_QUADS);
        glVertex3f(-0.5f, -0.5f, -0.5f);
        glVertex3f(0.5f, -0.5f, -0.5f);
        glVertex3f(0.5f, 0.5f, -0.5f);
        glVertex3f(-0.5f, 0.5f, -0.5f);
        glEnd();
        glFinish();
    };
    draw();
    uint32_t got = pixel(context, 4, 4);
    check(near(channel(got, 8), 0.25), "GL_NORMALIZE off: the scaled normal halves the diffuse, " + rgb(got));
    glEnable(GL_NORMALIZE);
    draw();
    got = pixel(context, 4, 4);
    check(near(channel(got, 8), 0.5), "GL_NORMALIZE on: unit length again, " + rgb(got));
}

SXGL_CASE("lighting", eight_lights_each_contribute)
{
    Context context(8, 8);
    dark_scene();
    const GLfloat white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const GLfloat tenth[4] = {0.1f, 0.1f, 0.1f, 1.0f};
    const GLfloat along_z[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    glMaterialfv(GL_FRONT, GL_DIFFUSE, white);
    for (GLenum light = GL_LIGHT0; light <= GL_LIGHT7; ++light) {
        glLightfv(light, GL_DIFFUSE, tenth);
        glLightfv(light, GL_POSITION, along_z);
        glEnable(light);
    }
    lit_square();
    uint32_t got = pixel(context, 4, 4);
    check(near(channel(got, 16), 0.8), "eight lights of 0.1 add to 0.8, " + rgb(got));
    glDisable(GL_LIGHT7);
    lit_square();
    got = pixel(context, 4, 4);
    check(near(channel(got, 16), 0.7), "light 7 off takes its 0.1 away, " + rgb(got));
}

SXGL_CASE("lighting", colour_material_tracks_the_current_colour)
{
    Context context(8, 8);
    GLfloat v[4] = {};
    glColor4f(0.1f, 0.2f, 0.3f, 0.4f);
    glEnable(GL_COLOR_MATERIAL);
    glGetMaterialfv(GL_BACK, GL_DIFFUSE, v);
    check(equal4(v, 0.1f, 0.2f, 0.3f, 0.4f), "enabling it copies the current colour into the material");
    glColor4f(0.5f, 0.6f, 0.7f, 0.8f);
    glGetMaterialfv(GL_FRONT, GL_AMBIENT, v);
    check(equal4(v, 0.5f, 0.6f, 0.7f, 0.8f), "a new colour reaches the tracked parameters");
    glGetMaterialfv(GL_FRONT, GL_SPECULAR, v);
    check(equal4(v, 0, 0, 0, 1), "an untracked one keeps its value");
    glDisable(GL_COLOR_MATERIAL);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glGetMaterialfv(GL_FRONT, GL_DIFFUSE, v);
    check(equal4(v, 0.5f, 0.6f, 0.7f, 0.8f), "disabled, the material keeps the last tracked colour");
    glColorMaterial(GL_FRONT, GL_EMISSION);
    glEnable(GL_COLOR_MATERIAL);
    glColor4f(0.25f, 0.5f, 0.75f, 1.0f);
    glGetMaterialfv(GL_FRONT, GL_EMISSION, v);
    GLfloat back[4] = {};
    glGetMaterialfv(GL_BACK, GL_EMISSION, back);
    check(equal4(v, 0.25f, 0.5f, 0.75f, 1.0f) && equal4(back, 0, 0, 0, 1),
        "glColorMaterial(GL_FRONT, GL_EMISSION) tracks the front emission alone");
}


// --- Texturing: mipmaps ----------------------------------------------------

// The solid colour of level i of the test chain, as 0xRRGGBB.
const uint32_t kLevelColours[7] = {0xff0000u, 0x00ff00u, 0x0000ffu, 0xffff00u, 0x00ffffu, 0xff00ffu, 0xffffffu};

// Level `level` of a 64x64 chain: `size` by `size`, all one colour.
void solid_level(int level, int size, uint32_t colour, GLint internal_format = GL_RGBA)
{
    std::vector<unsigned char> texels((size_t)size * (size_t)size * 4u);
    for (size_t index = 0; index < (size_t)size * (size_t)size; ++index) {
        texels[index * 4 + 0] = (unsigned char)(colour >> 16);
        texels[index * 4 + 1] = (unsigned char)(colour >> 8);
        texels[index * 4 + 2] = (unsigned char)colour;
        texels[index * 4 + 3] = 255;
    }
    glTexImage2D(GL_TEXTURE_2D, level, internal_format, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
}

// A bound 64x64 texture with all seven levels, level i in kLevelColours[i].
GLuint mip_chain(GLenum min_filter)
{
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    for (int level = 0; level < 7; ++level) {
        solid_level(level, 64 >> level, kLevelColours[level]);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)min_filter);
    return name;
}

// A square over the 16x16 viewport textured with s and t from 0 to
// `repeat`: rho is 64 * repeat / 16 texels per pixel, the same everywhere.
void textured_square(float repeat)
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex2f(-1.0f, -1.0f);
    glTexCoord2f(repeat, 0.0f);
    glVertex2f(1.0f, -1.0f);
    glTexCoord2f(repeat, repeat);
    glVertex2f(1.0f, 1.0f);
    glTexCoord2f(0.0f, repeat);
    glVertex2f(-1.0f, 1.0f);
    glEnd();
    glFinish();
}

// The repeat that makes lambda = log2(rho) the given value.
float repeat_for_lambda(double lambda)
{
    return (float)(std::pow(2.0, lambda) * 16.0 / 64.0);
}

SXGL_CASE("texturing: mipmaps", the_level_follows_lambda)
{
    Context context(16, 16);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    struct Expect {
        double lambda;
        int level;
        const char* why;
    };
    for (const Expect& expect : {Expect{-1.0, 0, "magnified: level 0"}, Expect{1.0, 1, "lambda 1: level 1"},
             Expect{1.4, 1, "lambda 1.4 rounds to level 1"}, Expect{1.6, 2, "lambda 1.6 rounds to level 2"},
             Expect{3.0, 3, "lambda 3: level 3"}, Expect{8.0, 6, "past the last level: the 1x1 one"}}) {
        textured_square(repeat_for_lambda(expect.lambda));
        const uint32_t got = pixel(context, 8, 8);
        check(got == kLevelColours[expect.level], std::string("GL_NEAREST_MIPMAP_NEAREST, ") + expect.why + ": " +
                rgb(got));
    }
}

SXGL_CASE("texturing: mipmaps", linear_mipmaps_blend_the_two_levels_around_lambda)
{
    Context context(16, 16);
    mip_chain(GL_LINEAR_MIPMAP_LINEAR);
    textured_square(repeat_for_lambda(1.5));
    uint32_t got = pixel(context, 8, 8);
    check(channel(got, 16) == 0 && near(channel(got, 8), 0.5, 3) && near(channel(got, 0), 0.5, 3),
        "lambda 1.5: half level 1, half level 2, " + rgb(got));
    textured_square(repeat_for_lambda(2.75));
    got = pixel(context, 8, 8);
    // Level 2 is blue, level 3 yellow: a quarter of blue, three of yellow.
    check(near(channel(got, 16), 0.75, 3) && near(channel(got, 8), 0.75, 3) && near(channel(got, 0), 0.25, 3),
        "lambda 2.75: a quarter of level 2, three quarters of level 3, " + rgb(got));

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_LINEAR);
    textured_square(repeat_for_lambda(1.5));
    got = pixel(context, 8, 8);
    check(channel(got, 16) == 0 && near(channel(got, 8), 0.5, 3) && near(channel(got, 0), 0.5, 3),
        "GL_NEAREST_MIPMAP_LINEAR blends the levels too, " + rgb(got));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    textured_square(repeat_for_lambda(1.6));
    got = pixel(context, 8, 8);
    check(got == kLevelColours[2], "GL_LINEAR_MIPMAP_NEAREST takes the nearest level alone, " + rgb(got));
}

SXGL_CASE("texturing: mipmaps", an_incomplete_texture_disables_texturing)
{
    Context context(16, 16);
    glColor3f(0.5f, 0.5f, 0.5f);
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    solid_level(0, 64, kLevelColours[0]);
    textured_square(1.0f);
    check(near(channel(pixel(context, 8, 8), 16), 0.5) && near(channel(pixel(context, 8, 8), 8), 0.5),
        "the initial minification filter mipmaps: level 0 alone is incomplete, " + rgb(pixel(context, 8, 8)));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0x800000u || pixel(context, 8, 8) == 0x7f0000u,
        "with GL_LINEAR, level 0 alone is complete, " + rgb(pixel(context, 8, 8)));

    // Complete, lambda 2 takes level 2, blue, modulated by the grey: 0x00007f.
    // Incomplete, the square is the grey itself.
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    solid_level(3, 4, kLevelColours[3]); // level 3 of a 64x64 chain is 8x8
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0x808080u, "a level of the wrong size makes it incomplete, " +
            rgb(pixel(context, 8, 8)));
    solid_level(3, 8, kLevelColours[3], GL_RGB);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0x808080u, "so does a level of another internal format, " +
            rgb(pixel(context, 8, 8)));
    solid_level(3, 8, kLevelColours[3]);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0x00007fu || pixel(context, 8, 8) == 0x000080u,
        "and redefining it right completes it again, " + rgb(pixel(context, 8, 8)));
}

SXGL_CASE("texturing: mipmaps", a_level_is_sampled_at_its_own_scale)
{
    // Level 1 (32x32) is red on its left half and green on its right. At
    // lambda 1 the square spans s from 0 to 0.5: the left half of every
    // level, so red, never green.
    Context context(16, 16);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    std::vector<unsigned char> halves(32 * 32 * 4, 0);
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            unsigned char* texel = &halves[((size_t)y * 32 + (size_t)x) * 4];
            texel[x < 16 ? 0 : 1] = 255;
            texel[3] = 255;
        }
    }
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, halves.data());
    textured_square(repeat_for_lambda(1.0));
    bool all_red = true;
    for (int x = 0; x < 16; ++x) {
        all_red = all_red && pixel(context, x, 8) == 0xff0000u;
    }
    check(all_red, "s from 0 to 0.5 stays in the left half of level 1, " + rgb(pixel(context, 12, 8)));
}

SXGL_CASE("texturing: mipmaps", rho_is_the_larger_of_the_two_directions)
{
    // Squeezed along one axis only: rho takes the larger scale factor.
    Context context(16, 16);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    auto stretched = [&](float s_repeat, float t_repeat) {
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_TEXTURE_2D);
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f);
        glVertex2f(-1.0f, -1.0f);
        glTexCoord2f(s_repeat, 0.0f);
        glVertex2f(1.0f, -1.0f);
        glTexCoord2f(s_repeat, t_repeat);
        glVertex2f(1.0f, 1.0f);
        glTexCoord2f(0.0f, t_repeat);
        glVertex2f(-1.0f, 1.0f);
        glEnd();
        glFinish();
    };
    stretched(repeat_for_lambda(2.0), repeat_for_lambda(-1.0));
    check(pixel(context, 8, 8) == kLevelColours[2], "minified along x alone: level 2, " + rgb(pixel(context, 8, 8)));
    stretched(repeat_for_lambda(-1.0), repeat_for_lambda(2.0));
    check(pixel(context, 8, 8) == kLevelColours[2], "minified along y alone: level 2, " + rgb(pixel(context, 8, 8)));
}

SXGL_CASE("texturing: mipmaps", the_switch_to_minification_is_at_c)
{
    // Level 0 is a texel checkerboard of black and white. At lambda 0.25 the
    // texture is minified, but with a GL_LINEAR magnification filter and a
    // GL_NEAREST_MIPMAP_* minification one, c is 0.5 and the magnification
    // filter applies: bilinear, so greys. With GL_NEAREST for both, c is 0
    // and the nearest texel of level 0 is taken: black or white only.
    Context context(16, 16);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    std::vector<unsigned char> checker(64 * 64 * 4, 0);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            unsigned char* texel = &checker[((size_t)y * 64 + (size_t)x) * 4];
            const unsigned char value = ((x ^ y) & 1) != 0 ? 255 : 0;
            texel[0] = texel[1] = texel[2] = value;
            texel[3] = 255;
        }
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, checker.data());
    auto greys = [&]() {
        int count = 0;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                const int value = channel(pixel(context, x, y), 0);
                count += value != 0 && value != 255 ? 1 : 0;
            }
        }
        return count;
    };
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    textured_square(repeat_for_lambda(0.25));
    const int linear_greys = greys();
    check(linear_greys > 0, "GL_LINEAR magnification below c = 0.5 filters bilinearly (" +
            std::to_string(linear_greys) + " grey pixels)");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    textured_square(repeat_for_lambda(0.25));
    check(greys() == 0, "GL_NEAREST for both: c = 0, the nearest texel (" + std::to_string(greys()) + " grey pixels)");
}

SXGL_CASE("texturing: mipmaps", under_perspective_the_level_grows_with_distance)
{
    // A floor from just below the eye to far away, under the solid chain:
    // going up the screen towards the horizon, each row samples the same
    // level as the row below it or a later one, from level 0 to the last.
    Context context(32, 32);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1.0, 1.0, -1.0, 1.0, 1.0, 400.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f);
    glVertex3f(-1.0f, -1.0f, -1.0f);
    glTexCoord2f(0.25f, 0.0f);
    glVertex3f(1.0f, -1.0f, -1.0f);
    glTexCoord2f(0.25f, 50.0f);
    glVertex3f(1.0f, -1.0f, -390.0f);
    glTexCoord2f(0.0f, 50.0f);
    glVertex3f(-1.0f, -1.0f, -390.0f);
    glEnd();
    glFinish();
    auto level_of = [](uint32_t colour) {
        for (int level = 0; level < 7; ++level) {
            if (kLevelColours[level] == colour) {
                return level;
            }
        }
        return -1;
    };
    int previous = 0;
    int highest = 0;
    bool monotonic = true;
    bool known = true;
    std::string levels;
    for (int y = 31; y >= 17; --y) {
        const int level = level_of(pixel(context, 16, y));
        known = known && level >= 0;
        monotonic = monotonic && level >= previous;
        previous = level > previous ? level : previous;
        highest = level > highest ? level : highest;
        levels += std::to_string(level);
    }
    check(known, "every row samples one level of the chain: " + levels);
    check(monotonic, "the level never falls towards the horizon: " + levels);
    check(level_of(pixel(context, 16, 31)) == 0 && highest == 6, "from level 0 near the eye to the last: " + levels);
}

SXGL_CASE("texturing: mipmaps", a_rectangular_chain_ends_at_one_by_one)
{
    // 8x2, 4x1, 2x1, 1x1: once one dimension reaches 1 it stays there.
    Context context(16, 16);
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    const int sizes[4][2] = {{8, 2}, {4, 1}, {2, 1}, {1, 1}};
    for (int level = 0; level < 4; ++level) {
        std::vector<unsigned char> texels((size_t)sizes[level][0] * (size_t)sizes[level][1] * 4u, 0);
        for (size_t index = 0; index < texels.size() / 4; ++index) {
            texels[index * 4 + 1] = 255;
            texels[index * 4 + 3] = 255;
        }
        glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, sizes[level][0], sizes[level][1], 0, GL_RGBA, GL_UNSIGNED_BYTE,
            texels.data());
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    textured_square(8.0f);
    check(pixel(context, 8, 8) == 0x00ff00u, "8x2 to 1x1 is complete and samples, " + rgb(pixel(context, 8, 8)));
}

SXGL_CASE("texturing: mipmaps", levels_are_specified_and_updated_one_at_a_time)
{
    Context context(16, 16);
    mip_chain(GL_NEAREST_MIPMAP_NEAREST);
    const unsigned char white[4 * 4 * 4] = {};
    std::vector<unsigned char> grey(32 * 32 * 4, 128);
    glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, grey.data());
    textured_square(repeat_for_lambda(1.0));
    check(pixel(context, 8, 8) == 0x808080u, "glTexSubImage2D at level 1 changes level 1, " +
            rgb(pixel(context, 8, 8)));
    textured_square(repeat_for_lambda(2.0));
    check(pixel(context, 8, 8) == kLevelColours[2], "and nothing else, " + rgb(pixel(context, 8, 8)));
    check(glGetError() == GL_NO_ERROR, "no error so far");

    glTexImage2D(GL_TEXTURE_2D, -1, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    check(glGetError() == GL_INVALID_VALUE, "a negative level is GL_INVALID_VALUE");
    glTexImage2D(GL_TEXTURE_2D, 11, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    check(glGetError() == GL_INVALID_VALUE, "a level past log2(GL_MAX_TEXTURE_SIZE) is GL_INVALID_VALUE");
    GLuint fresh = 0;
    glGenTextures(1, &fresh);
    glBindTexture(GL_TEXTURE_2D, fresh);
    solid_level(0, 4, kLevelColours[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, white);
    check(glGetError() == GL_INVALID_OPERATION, "glTexSubImage2D at a level never specified is GL_INVALID_OPERATION");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    check(glGetError() == GL_INVALID_ENUM, "a mipmapping magnification filter is GL_INVALID_ENUM");
    for (GLenum filter : {GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR,
             GL_LINEAR_MIPMAP_LINEAR}) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filter);
    }
    check(glGetError() == GL_NO_ERROR, "the four mipmapping minification filters are accepted");
}

// The texture coordinates a vertex gets, through the raster position, which
// goes through the same generation and texture matrix.
bool raster_tex_is(float s, float t, float r, float q)
{
    GLfloat got[4] = {-99.0f, -99.0f, -99.0f, -99.0f};
    const float want[4] = {s, t, r, q};
    glGetFloatv(GL_CURRENT_RASTER_TEXTURE_COORDS, got);
    for (int index = 0; index < 4; ++index) {
        if (!(std::fabs(got[index] - want[index]) < 1e-5f)) {
            std::printf("  got (%g %g %g %g)\n", got[0], got[1], got[2], got[3]);
            return false;
        }
    }
    return true;
}

SXGL_CASE("coordinate transformations: texture matrix", the_texture_matrix_has_a_stack_and_queries)
{
    Context context(16, 16);
    GLint depth = 0;
    GLint most = 0;
    GLfloat matrix[16] = {};
    glMatrixMode(GL_TEXTURE);
    glGetIntegerv(GL_TEXTURE_STACK_DEPTH, &depth);
    glGetIntegerv(GL_MAX_TEXTURE_STACK_DEPTH, &most);
    check(depth == 1 && most >= 2, "the stack starts with one matrix and holds at least two");
    glTranslatef(0.25f, 0.5f, 0.0f);
    for (GLint level = 1; level < most; ++level) {
        glPushMatrix();
    }
    check(glGetError() == GL_NO_ERROR, "it holds GL_MAX_TEXTURE_STACK_DEPTH matrices");
    glGetIntegerv(GL_TEXTURE_STACK_DEPTH, &depth);
    check(depth == most, "GL_TEXTURE_STACK_DEPTH counts them");
    glPushMatrix();
    check(glGetError() == GL_STACK_OVERFLOW, "one more is GL_STACK_OVERFLOW");
    glLoadIdentity();
    glRasterPos2f(0.0f, 0.0f);
    check(raster_tex_is(0, 0, 0, 1), "an identity on top transforms nothing");
    glPopMatrix();
    glRasterPos2f(0.0f, 0.0f);
    check(raster_tex_is(0.25f, 0.5f, 0, 1), "glPopMatrix brings the translation back");
    glGetFloatv(GL_TEXTURE_MATRIX, matrix);
    check(matrix[12] == 0.25f && matrix[13] == 0.5f && matrix[0] == 1.0f, "GL_TEXTURE_MATRIX returns it");
    glGetFloatv(GL_MODELVIEW_MATRIX, matrix);
    check(matrix[12] == 0.0f, "the modelview is another matrix");
    for (GLint level = 2; level < most; ++level) {
        glPopMatrix();
    }
    glPopMatrix();
    check(glGetError() == GL_STACK_UNDERFLOW, "popping the last matrix is GL_STACK_UNDERFLOW");
}

SXGL_CASE("coordinate transformations: texture matrix", the_texture_matrix_moves_what_is_sampled)
{
    Context context(16, 16);
    const unsigned char texels[2][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glMatrixMode(GL_TEXTURE);
    glTranslatef(0.5f, 0.0f, 0.0f);
    textured_square(1.0f);
    check(pixel(context, 3, 8) == 0x00ff00u && pixel(context, 12, 8) == 0xff0000u,
        "a translation by half exchanges the two texels");
    glMatrixMode(GL_TEXTURE);
    glLoadIdentity();
    textured_square(1.0f);
    check(pixel(context, 3, 8) == 0xff0000u && pixel(context, 12, 8) == 0x00ff00u, "the identity restores them");
}

SXGL_CASE("texture coordinate generation", linear_generation_uses_object_and_eye_planes)
{
    Context context(16, 16);
    const GLfloat object_plane[4] = {1.0f, 2.0f, 0.0f, 0.5f};
    const GLdouble eye_plane[4] = {0.0, 1.0, 0.0, 0.25};
    const GLint q_plane[4] = {0, 0, 0, 2};
    GLfloat got[4] = {};
    glTexCoord2f(0.125f, 0.375f);
    glMatrixMode(GL_MODELVIEW);
    glTranslatef(0.25f, 0.5f, 0.0f);
    glScalef(0.5f, 0.25f, 1.0f);
    // The eye plane goes through the inverse of this modelview.
    glTexGendv(GL_T, GL_EYE_PLANE, eye_plane);
    glGetTexGenfv(GL_T, GL_EYE_PLANE, got);
    check(std::fabs(got[0]) < 1e-5f && std::fabs(got[1] - 4.0f) < 1e-5f && std::fabs(got[3] + 1.75f) < 1e-5f,
        "GL_EYE_PLANE is stored times the inverse modelview");
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_S, GL_OBJECT_PLANE, object_plane);
    glRasterPos2f(0.5f, 0.75f);
    check(raster_tex_is(0.125f, 0.375f, 0, 1), "nothing is generated until it is enabled");
    glEnable(GL_TEXTURE_GEN_S);
    glRasterPos2f(0.5f, 0.75f);
    check(raster_tex_is(2.5f, 0.375f, 0, 1), "object linear replaces s alone");
    glEnable(GL_TEXTURE_GEN_T);
    glRasterPos2f(0.5f, 0.75f);
    check(raster_tex_is(2.5f, 1.0f, 0, 1), "under the modelview it was set with, the eye plane sees object space");
    glLoadIdentity();
    glRasterPos2f(0.5f, 0.75f);
    check(raster_tex_is(2.5f, 1.25f, 0, 1), "and stays in eye space when the modelview changes");
    glTexGenf(GL_Q, GL_TEXTURE_GEN_MODE, (GLfloat)GL_OBJECT_LINEAR);
    glTexGeniv(GL_Q, GL_OBJECT_PLANE, q_plane);
    glEnable(GL_TEXTURE_GEN_Q);
    glEnable(GL_TEXTURE_GEN_R);
    glMatrixMode(GL_TEXTURE);
    glScalef(2.0f, 1.0f, 1.0f);
    glTranslatef(0.0f, 1.0f, 0.5f);
    glRasterPos2f(0.5f, 0.75f);
    check(raster_tex_is(5.0f, 3.25f, 1.0f, 2.0f), "the texture matrix follows, over all four coordinates");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("texture coordinate generation", sphere_map_reflects_the_view_direction)
{
    Context context(16, 16);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glEnable(GL_TEXTURE_GEN_S);
    glEnable(GL_TEXTURE_GEN_T);
    glNormal3f(0.0f, 0.0f, 1.0f);
    glRasterPos3f(0.0f, 0.0f, -1.0f);
    check(raster_tex_is(0.5f, 0.5f, 0, 1), "facing the viewer is the centre of the map");
    // u = (3, 0, -4) / 5 reflects to (0.6, 0, 0.8); m = 2 sqrt(3.6).
    glRasterPos3f(0.6f, 0.0f, -0.8f);
    check(raster_tex_is((float)(0.6 / (2.0 * std::sqrt(3.6)) + 0.5), 0.5f, 0, 1), "an oblique view leans along s");
    // GL_NORMALIZE applies to this normal as it does to lighting's.
    glNormal3f(0.0f, 0.0f, 3.0f);
    glEnable(GL_NORMALIZE);
    glRasterPos3f(0.0f, 0.6f, -0.8f);
    check(raster_tex_is(0.5f, (float)(0.6 / (2.0 * std::sqrt(3.6)) + 0.5), 0, 1), "GL_NORMALIZE rescales the normal");
    // The normal is the eye-space one.
    glMatrixMode(GL_MODELVIEW);
    glRotatef(90.0f, 0.0f, 1.0f, 0.0f);
    glNormal3f(-1.0f, 0.0f, 0.0f);
    glRasterPos3f(1.0f, 0.0f, 0.0f);
    check(raster_tex_is(0.5f, 0.5f, 0, 1), "the normal is transformed to eye space");
}

SXGL_CASE("texture coordinate generation", state_and_errors)
{
    Context context(16, 16);
    GLint mode[4] = {};
    GLint plane[4] = {9, 9, 9, 9};
    GLdouble eye[4] = {};
    const GLfloat sphere = (GLfloat)GL_SPHERE_MAP;
    for (GLenum coord : {GL_S, GL_T, GL_R, GL_Q}) {
        const int index = (int)(coord - GL_S);
        glGetTexGeniv(coord, GL_TEXTURE_GEN_MODE, mode);
        glGetTexGeniv(coord, GL_OBJECT_PLANE, plane);
        glGetTexGendv(coord, GL_EYE_PLANE, eye);
        bool ok = mode[0] == GL_EYE_LINEAR && !glIsEnabled(GL_TEXTURE_GEN_S + (GLenum)index);
        for (int c = 0; c < 4; ++c) {
            const int want = c == index && index < 2 ? 1 : 0;
            ok = ok && plane[c] == want && eye[c] == want;
        }
        check(ok, "initial state of coordinate " + std::to_string(index));
    }
    glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    check(glGetError() == GL_INVALID_ENUM, "GL_SPHERE_MAP on r is GL_INVALID_ENUM");
    glTexGenfv(GL_Q, GL_TEXTURE_GEN_MODE, &sphere);
    check(glGetError() == GL_INVALID_ENUM, "GL_SPHERE_MAP on q is GL_INVALID_ENUM");
    glTexGend(GL_S, GL_OBJECT_PLANE, 1.0);
    check(glGetError() == GL_INVALID_ENUM, "a plane through the scalar form is GL_INVALID_ENUM");
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_LINEAR);
    check(glGetError() == GL_INVALID_ENUM, "an unknown mode is GL_INVALID_ENUM");
    glTexGeni(GL_TEXTURE_2D, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
    check(glGetError() == GL_INVALID_ENUM, "an unknown coordinate is GL_INVALID_ENUM");
    glGetTexGeniv(GL_S, GL_TEXTURE_ENV_MODE, mode);
    check(glGetError() == GL_INVALID_ENUM, "an unknown query is GL_INVALID_ENUM");
    glBegin(GL_TRIANGLES);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "glTexGen inside glBegin is GL_INVALID_OPERATION");
    glGetTexGeniv(GL_S, GL_TEXTURE_GEN_MODE, mode);
    check(mode[0] == GL_EYE_LINEAR, "and none of them changed the state");
}

// s = 1.5x and q = 1 + x over a square with x from 0 to 1.
void projective_square(float q_at_0, float q_at_1)
{
    const GLfloat s_plane[4] = {1.5f, 0.0f, 0.0f, 0.0f};
    const GLfloat q_plane[4] = {q_at_1 - q_at_0, 0.0f, 0.0f, q_at_0};
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, 1.0, 0.0, 1.0, -1.0, 1.0);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGeni(GL_Q, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_S, GL_OBJECT_PLANE, s_plane);
    glTexGenfv(GL_Q, GL_OBJECT_PLANE, q_plane);
    glEnable(GL_TEXTURE_GEN_S);
    glEnable(GL_TEXTURE_GEN_Q);
    glEnable(GL_TEXTURE_2D);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_QUADS);
    glVertex2f(0.0f, 0.0f);
    glVertex2f(1.0f, 0.0f);
    glVertex2f(1.0f, 1.0f);
    glVertex2f(0.0f, 1.0f);
    glEnd();
    glFinish();
}

SXGL_CASE("texturing: projective coordinates", q_divides_per_fragment)
{
    Context context(64, 64);
    const unsigned char texels[2][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    projective_square(1.0f, 2.0f);
    // s / q crosses 0.5 at x = 0.5; dividing at the vertices would at 0.667.
    check(pixel(context, 29, 32) == 0xff0000u, "left of x = 0.5 the first texel, " + rgb(pixel(context, 29, 32)));
    check(pixel(context, 35, 32) == 0x00ff00u, "right of it the second, " + rgb(pixel(context, 35, 32)));

    glBegin(GL_POINTS);
    glVertex2f(10.5f / 64.0f, 0.5f);
    glVertex2f(45.5f / 64.0f, 0.5f);
    glEnd();
    glFinish();
    check(pixel(context, 10, 31) == 0xff0000u && pixel(context, 45, 31) == 0x00ff00u, "points divide by q");
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_LINES);
    glVertex2f(0.0f, 0.5078125f);
    glVertex2f(1.0f, 0.5078125f);
    glEnd();
    glFinish();
    check(pixel(context, 29, 31) == 0xff0000u && pixel(context, 35, 31) == 0x00ff00u, "lines divide by q");
}

SXGL_CASE("texturing: projective coordinates", a_q_of_zero_stays_in_the_texture)
{
    Context context(64, 64);
    mip_chain(GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (GLenum filter : {GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_LINEAR}) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filter);
        projective_square(-1.0f, 1.0f);
        check(pixel(context, 32, 32) != 0u && pixel(context, 0, 0) != 0u, "q crossing zero draws texels");
        projective_square(0.0f, 0.0f);
        check(pixel(context, 32, 32) != 0u, "q of zero everywhere draws texels");
        glBegin(GL_LINES);
        glVertex2f(0.0f, 0.5f);
        glVertex2f(1.0f, 0.5f);
        glEnd();
    }
    glRasterPos2f(0.5f, 0.5f);
    glBitmap(1, 1, 0.0f, 0.0f, 0.0f, 0.0f, (const GLubyte[]){0x80});
    check(glGetError() == GL_NO_ERROR, "and raises no error");
}

void list_quad(float x0, float x1)
{
    glBegin(GL_QUADS);
    glVertex2f(x0, -1.0f);
    glVertex2f(x1, -1.0f);
    glVertex2f(x1, 1.0f);
    glVertex2f(x0, 1.0f);
    glEnd();
}

GLint integer(GLenum name)
{
    GLint value = -12345;
    glGetIntegerv(name, &value);
    return value;
}

// Every void entry point is either recorded or runs at once, and the
// specification says which (section 5.4). Called through the library's own
// table, so one added to the header without deciding fails here.
SXGL_CASE("display lists", every_command_is_recorded_or_immediate_as_specified)
{
    const std::set<std::string> immediate = {"glFlush", "glFinish", "glGetBooleanv", "glGetIntegerv", "glGetFloatv",
        "glGetDoublev", "glPushClientAttrib", "glPopClientAttrib", "glGetLightfv", "glGetLightiv", "glGetMaterialfv", "glGetMaterialiv", "glGetTexGeniv", "glGetTexGenfv",
        "glGetTexGendv", "glGetPixelMapfv", "glGetPixelMapuiv", "glGetPixelMapusv", "glReadPixels", "glGenTextures",
        "glDeleteTextures", "glPixelStorei", "glPixelStoref", "glEnableClientState", "glDisableClientState",
        "glVertexPointer", "glColorPointer", "glNormalPointer", "glTexCoordPointer", "glNewList", "glEndList",
        "glDeleteLists", "glGetError", "glGetString", "glIsEnabled", "glIsList", "glGenLists",
        "glGetClipPlane", "glIsTexture", "glIndexPointer", "glInterleavedArrays", "glGetPointerv", "glGetTexParameterfv",
        "glGetTexParameteriv", "glGetTexEnvfv", "glGetTexEnviv", "glGetTexImage", "glGetTexLevelParameteriv", "glGetPolygonStipple", "glEdgeFlagPointer",
        "glGetTexLevelParameterfv", "glAreTexturesResident", "glGetMapfv", "glGetMapdv", "glGetMapiv",
        "glRenderMode", "glSelectBuffer", "glFeedbackBuffer"};
    // These convert and call one that records. Their own cases record each.
    const std::set<std::string> converting = {"glLoadMatrixd", "glMultMatrixd", "glTranslated", "glScaled",
        "glRotated", "glFogiv", "glTexParameterf", "glTexParameterfv", "glTexParameteriv", "glTexEnvf", "glTexEnviv",
        "glArrayElement", "glPrioritizeTextures", "glEdgeFlagv", "glEvalCoord1f", "glEvalCoord1fv", "glEvalCoord1dv",
        "glEvalCoord2f", "glEvalCoord2fv", "glEvalCoord2dv", "glMapGrid1f", "glMapGrid2f"};
    std::stringstream text;
    text << std::ifstream(SXGL_SOURCE).rdbuf();
    const std::string source = text.str();
    bool all = !source.empty();
    for (const std::string& name : declared_entry_points()) {
        // Defined through a macro or a shared helper that records.
        if (name.rfind("glRasterPos", 0) == 0 || name.rfind("glVertex", 0) == 0 || name.rfind("glColor3", 0) == 0 ||
            name.rfind("glColor4", 0) == 0 || name.rfind("glNormal3", 0) == 0 || name.rfind("glTexCoord", 0) == 0 ||
            name.rfind("glIndex", 0) == 0 || name.rfind("glRect", 0) == 0 || converting.count(name) != 0) {
            if (immediate.count(name) == 0) {
                continue;
            }
        }
        const std::regex definition("\n\\w[\\w \\*]* \\*?" + name + "\\([^{]*\\)\n\\{\n([\\s\\S]*?)\n\\}\n");
        std::smatch match;
        if (!std::regex_search(source, match, definition)) {
            check(false, name + " has no definition");
            all = false;
            continue;
        }
        const std::string body = match[1].str();
        const bool records = body.find("SXGL_SAVE") != std::string::npos ||
            body.find("sxgl_save_arrays") != std::string::npos || body.find("sxgl_save_map") != std::string::npos;
        if (records == (immediate.count(name) != 0)) {
            check(false, name + (records ? " records and must not" : " does not record"));
            all = false;
        }
    }
    check(all, "every entry point is on the right side");
}

SXGL_CASE("display lists", compile_records_and_call_runs)
{
    Context context(16, 16);
    glClear(GL_COLOR_BUFFER_BIT);
    glNewList(5, GL_COMPILE);
    check(integer(GL_LIST_INDEX) == 5 && integer(GL_LIST_MODE) == GL_COMPILE, "the list being built is reported");
    check(!glIsList(5), "and is not a list yet");
    glColor3f(1.0f, 0.0f, 0.0f);
    list_quad(-1.0f, 1.0f);
    glEnable(GL_BLEND);
    glMatrixMode(GL_PROJECTION);
    glEndList();
    check(integer(GL_LIST_INDEX) == 0 && integer(GL_LIST_MODE) == 0, "nothing is, after glEndList");
    check(glIsList(5), "now it is a list");
    glFinish();
    check(pixel(context, 8, 8) == 0u && !glIsEnabled(GL_BLEND) && integer(GL_MATRIX_MODE) == GL_MODELVIEW,
        "GL_COMPILE changed nothing");
    glCallList(5);
    glFinish();
    check(pixel(context, 8, 8) == 0xff0000u && glIsEnabled(GL_BLEND) && integer(GL_MATRIX_MODE) == GL_PROJECTION,
        "glCallList did it all");
    check(integer(GL_MAX_LIST_NESTING) >= 64, "GL_MAX_LIST_NESTING is at least 64");
    glCallList(999);
    check(glGetError() == GL_NO_ERROR, "calling an undefined list does nothing");
}

SXGL_CASE("display lists", compile_and_execute_runs_each_command_once)
{
    Context context(16, 16);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glMatrixMode(GL_MODELVIEW);
    glNewList(1, GL_COMPILE);
    glTranslatef(1.0f, 0.0f, 0.0f);
    glEndList();
    glNewList(2, GL_COMPILE_AND_EXECUTE);
    glColor3ub(64, 0, 0);
    list_quad(-1.0f, 1.0f);
    glCallList(1);
    glEndList();
    glFinish();
    GLfloat matrix[16];
    glGetFloatv(GL_MODELVIEW_MATRIX, matrix);
    check(pixel(context, 8, 8) == 0x400000u && matrix[12] == 1.0f, "once while compiling");
    glLoadIdentity();
    glCallList(2);
    glFinish();
    glGetFloatv(GL_MODELVIEW_MATRIX, matrix);
    check(pixel(context, 8, 8) == 0x800000u && matrix[12] == 1.0f, "and once when called");
}

SXGL_CASE("display lists", errors_belong_to_the_execution)
{
    Context context(16, 16);
    glNewList(1, GL_COMPILE);
    glEnable(0x7777);
    glEnd();
    glDrawElements(GL_TRIANGLES, 3, GL_FLOAT, nullptr);
    glEndList();
    check(glGetError() == GL_NO_ERROR, "compiling raises nothing");
    glCallList(1);
    check(glGetError() == GL_INVALID_ENUM, "running does");
    struct Wrong {
        void (*record)();
        GLenum error;
        const char* what;
    };
    static const float light[4] = {};
    const Wrong wrong[] = {
        {[] { glEnd(); }, GL_INVALID_OPERATION, "glEnd without glBegin"},
        {[] { glLightfv(GL_LIGHT0, 0x7777, light); }, GL_INVALID_ENUM, "an unknown light parameter"},
        {[] { glMaterialfv(GL_FRONT, 0x7777, light); }, GL_INVALID_ENUM, "an unknown material parameter"},
        {[] { glPixelMapfv(GL_PIXEL_MAP_R_TO_R, 100000, light); }, GL_INVALID_VALUE, "a table too large to read"},
        {[] { glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4096, 4096, 0, GL_RGBA, GL_UNSIGNED_BYTE, light); },
            GL_INVALID_VALUE, "an image too large to read"},
        {[] { glDrawPixels(1, 1, 0x7777, GL_UNSIGNED_BYTE, light); }, GL_INVALID_ENUM, "an unknown pixel format"},
        {[] { glDrawPixels(-1, 1, GL_RGBA, GL_UNSIGNED_BYTE, light); }, GL_INVALID_VALUE, "a negative size"},
        {[] { glBitmap(-1, 1, 0, 0, 0, 0, (const GLubyte*)light); }, GL_INVALID_VALUE, "a negative bitmap"},
        {[] { glDrawArrays(0x7777, 0, 3); }, GL_INVALID_ENUM, "an unknown primitive"},
        {[] { glDrawArrays(GL_TRIANGLES, 0, -1); }, GL_INVALID_VALUE, "a negative count"},
        {[] { glDrawElements(GL_TRIANGLES, 3, GL_FLOAT, light); }, GL_INVALID_ENUM, "an unknown index type"},
        {[] { glCallLists(-1, GL_INT, light); }, GL_INVALID_VALUE, "a negative list count"},
        {[] { glCallLists(1, 0x7777, light); }, GL_INVALID_ENUM, "an unknown list name type"},
        {[] { glBegin(GL_POINTS); glListBase(1); glEnd(); }, GL_INVALID_OPERATION, "glListBase inside glBegin"},
        {[] { glBegin(GL_POINTS); glDrawArrays(GL_POINTS, 0, 0); glEnd(); }, GL_INVALID_OPERATION,
            "glDrawArrays inside glBegin"},
    };
    for (const Wrong& entry : wrong) {
        glNewList(2, GL_COMPILE);
        entry.record();
        glEndList();
        const bool quiet = glGetError() == GL_NO_ERROR;
        glCallList(2);
        check(quiet && glGetError() == entry.error, entry.what);
        check(glGetError() == GL_NO_ERROR, "once");
    }
}

SXGL_CASE("display lists", building_errors)
{
    Context context(16, 16);
    glNewList(0, GL_COMPILE);
    check(glGetError() == GL_INVALID_VALUE, "list 0");
    glNewList(1, GL_RENDERER);
    check(glGetError() == GL_INVALID_ENUM, "mode");
    glEndList();
    check(glGetError() == GL_INVALID_OPERATION, "glEndList without glNewList");
    glNewList(1, GL_COMPILE);
    glNewList(2, GL_COMPILE);
    check(glGetError() == GL_INVALID_OPERATION, "glNewList while building");
    glEndList();
    check(glIsList(1) && !glIsList(2), "and the first goes on");
    glBegin(GL_POINTS);
    glNewList(3, GL_COMPILE);
    glEndList();
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION && !glIsList(3), "inside glBegin");
    check(glGenLists(-1) == 0 && glGetError() == GL_INVALID_VALUE, "glGenLists of a negative range");
    glDeleteLists(1, -1);
    check(glGetError() == GL_INVALID_VALUE && glIsList(1), "glDeleteLists of a negative range");
    glNewList(7, GL_COMPILE);
    glEnable(GL_FOG);
    // Destroyed with the context while still being built.
}

SXGL_CASE("display lists", names_are_generated_in_runs_and_deleted)
{
    Context context(16, 16);
    check(glGenLists(0) == 0 && glGetError() == GL_NO_ERROR, "an empty range");
    const GLuint first = glGenLists(3);
    check(first != 0 && glIsList(first) && glIsList(first + 2) && !glIsList(first + 3), "three names in a row");
    glNewList(first + 5, GL_COMPILE);
    glEndList();
    const GLuint two = glGenLists(2);
    check(two == first + 3, "a run that fits the gap");
    const GLuint four = glGenLists(4);
    check(four > first + 5, "one that does not goes past it");
    glDeleteLists(first + 1, 2);
    check(glIsList(first) && !glIsList(first + 1) && !glIsList(first + 2) && glIsList(first + 3), "a range deleted");
    check(glGenLists(2) == first + 1, "and its names used again");
    glNewList(0xffffffffu, GL_COMPILE);
    glEnable(GL_FOG);
    glEndList();
    glCallList(0xffffffffu);
    check(glIsList(0xffffffffu) && glIsEnabled(GL_FOG), "the largest name costs no table");
    check(glGenLists(2) != 0 && glGetError() == GL_NO_ERROR, "generation goes on below it");
    glDeleteLists(2, 0x7fffffff);
    glDeleteLists(0xfffffff0u, 1000);
    check(!glIsList(0xffffffffu) && glGetError() == GL_NO_ERROR, "a range past the last name");
}

SXGL_CASE("display lists", a_redefined_list_keeps_its_contents_until_the_end)
{
    Context context(16, 16);
    glNewList(1, GL_COMPILE);
    glEnable(GL_FOG);
    glEndList();
    glNewList(1, GL_COMPILE_AND_EXECUTE);
    glEnable(GL_BLEND);
    glCallList(1);
    glEndList();
    check(glIsEnabled(GL_FOG) && glIsEnabled(GL_BLEND), "the old one runs while the new one is built");
    glDisable(GL_FOG);
    glDisable(GL_BLEND);
    glCallList(1);
    check(!glIsEnabled(GL_FOG) && glIsEnabled(GL_BLEND), "and the new one, calling itself, ends at the nesting limit");
}

SXGL_CASE("display lists", call_lists_takes_every_name_type)
{
    Context context(16, 16);
    for (GLuint name : {100u, 200u, 356u, 65636u}) {
        glNewList(name, GL_COMPILE);
        glTranslatef((float)name, 0.0f, 0.0f);
        glEndList();
    }
    const auto called = [](GLuint base, GLsizei count, GLenum type, const void* names) {
        GLfloat matrix[16];
        glLoadIdentity();
        glListBase(base);
        glCallLists(count, type, names);
        glGetFloatv(GL_MODELVIEW_MATRIX, matrix);
        return matrix[12];
    };
    const GLbyte bytes[] = {-100, 0};
    const GLubyte ubytes[] = {100, 200};
    const GLshort shorts[] = {-100};
    const GLushort ushorts[] = {356};
    const GLint ints[] = {-100};
    const GLuint uints[] = {65636};
    const GLfloat floats[] = {-100.0f, 0.75f};
    const GLubyte big[] = {0, 1, 0, 100};
    check(called(200, 2, GL_BYTE, bytes) == 300.0f, "GL_BYTE, from a base");
    check(integer(GL_LIST_BASE) == 200, "GL_LIST_BASE");
    check(called(0, 2, GL_UNSIGNED_BYTE, ubytes) == 300.0f, "GL_UNSIGNED_BYTE");
    check(called(200, 1, GL_SHORT, shorts) == 100.0f, "GL_SHORT");
    check(called(0, 1, GL_UNSIGNED_SHORT, ushorts) == 356.0f, "GL_UNSIGNED_SHORT");
    check(called(200, 1, GL_INT, ints) == 100.0f, "GL_INT");
    check(called(0, 1, GL_UNSIGNED_INT, uints) == 65636.0f, "GL_UNSIGNED_INT");
    check(called(200, 2, GL_FLOAT, floats) == 300.0f, "GL_FLOAT");
    check(called(0, 1, GL_2_BYTES, big + 1) == 0.0f && called(0, 1, GL_2_BYTES, big + 2) == 100.0f, "GL_2_BYTES");
    check(called(0, 1, GL_3_BYTES, big + 1) == 65636.0f, "GL_3_BYTES");
    check(called(0, 1, GL_4_BYTES, big) == 65636.0f, "GL_4_BYTES");
    // Recorded: the names are copied, the base is the one at execution.
    GLubyte changing[] = {50};
    glNewList(1, GL_COMPILE);
    glCallLists(1, GL_UNSIGNED_BYTE, changing);
    glEndList();
    changing[0] = 0;
    glLoadIdentity();
    glListBase(150);
    glCallList(1);
    GLfloat matrix[16];
    glGetFloatv(GL_MODELVIEW_MATRIX, matrix);
    check(matrix[12] == 200.0f, "a recorded glCallLists copies its names and uses the base of the moment");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("display lists", a_list_can_run_inside_begin_and_end)
{
    Context context(16, 16);
    glNewList(1, GL_COMPILE);
    glColor3f(0.0f, 1.0f, 0.0f);
    glVertex2f(-1.0f, -1.0f);
    glVertex2f(1.0f, -1.0f);
    glEndList();
    glNewList(2, GL_COMPILE);
    glCallList(1);
    glEndList();
    glBegin(GL_QUADS);
    glCallList(2);
    glVertex2f(1.0f, 1.0f);
    glVertex2f(-1.0f, 1.0f);
    glEnd();
    glFinish();
    check(glGetError() == GL_NO_ERROR && pixel(context, 8, 8) == 0x00ff00u, "vertices from nested lists");
}

SXGL_CASE("display lists", client_data_is_copied)
{
    Context context(16, 16);
    GLfloat vertices[][3] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    GLubyte colours[][4] = {{255, 0, 255, 255}, {255, 0, 255, 255}, {255, 0, 255, 255}, {255, 0, 255, 255}};
    GLushort indices[] = {0, 1, 2, 0, 2, 3};
    GLfloat matrix[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 3, 0, 0, 1};
    GLfloat ambient[4] = {0.5f, 0.25f, 0.125f, 1.0f};
    GLfloat map[] = {0.0f, 1.0f};
    glVertexPointer(3, GL_FLOAT, 0, vertices);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, colours);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glNewList(1, GL_COMPILE);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, indices);
    glEndList();
    glNewList(2, GL_COMPILE);
    glDrawArrays(GL_QUADS, 0, 4);
    glEndList();
    glNewList(3, GL_COMPILE);
    glLoadMatrixf(matrix);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, ambient);
    glPixelMapfv(GL_PIXEL_MAP_R_TO_R, 2, map);
    glEndList();
    std::memset(vertices, 0, sizeof(vertices));
    std::memset(colours, 0, sizeof(colours));
    std::memset(indices, 0, sizeof(indices));
    std::memset(matrix, 0, sizeof(matrix));
    std::memset(ambient, 0, sizeof(ambient));
    map[1] = 0.0f;
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    for (GLuint list : {1u, 2u}) {
        glClear(GL_COLOR_BUFFER_BIT);
        glCallList(list);
        glFinish();
        check(pixel(context, 2, 2) == 0xff00ffu && pixel(context, 13, 13) == 0xff00ffu,
            list == 1 ? "glDrawElements keeps its vertices" : "glDrawArrays keeps its vertices");
    }
    glCallList(3);
    GLfloat got[16];
    glGetFloatv(GL_MODELVIEW_MATRIX, got);
    check(got[0] == 2.0f && got[12] == 3.0f, "matrices");
    glGetFloatv(GL_LIGHT_MODEL_AMBIENT, got);
    check(got[1] == 0.25f, "light model");
    glGetPixelMapfv(GL_PIXEL_MAP_R_TO_R, got);
    check(got[1] == 1.0f, "pixel maps");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("display lists", images_use_the_pixel_storage_of_compilation)
{
    Context context(16, 16);
    // Two texels, red and green, inside rows four texels long after a skipped
    // row and texel, with the bytes of each component swapped.
    std::vector<GLushort> image(4 * 2 * 4, 0x1234);
    const GLushort texels[2][4] = {{0xffff, 0, 0, 0xffff}, {0, 0x00ff, 0, 0xffff}};
    std::memcpy(&image[(4 + 1) * 4], texels, sizeof(texels));
    GLubyte bits[2] = {0xff, 0x02}; // row 1, bit 1 in LSB-first order
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 4);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
    glPixelStorei(GL_UNPACK_SWAP_BYTES, 1);
    glNewList(1, GL_COMPILE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_SHORT, image.data());
    glEndList();
    glNewList(2, GL_COMPILE);
    glDrawPixels(2, 1, GL_RGBA, GL_UNSIGNED_SHORT, image.data());
    glEndList();
    glNewList(4, GL_COMPILE);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 0, 1, 1, GL_RGBA, GL_UNSIGNED_SHORT, image.data());
    glEndList();
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 8);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_LSB_FIRST, 1);
    glNewList(3, GL_COMPILE);
    glBitmap(1, 1, 0, 0, 0, 0, bits);
    glEndList();
    std::fill(image.begin(), image.end(), (GLushort)0);
    bits[1] = 0;
    glCallList(1);
    check(integer(GL_UNPACK_ROW_LENGTH) == 8 && integer(GL_UNPACK_SWAP_BYTES) == 1 &&
            integer(GL_UNPACK_ALIGNMENT) == 1,
        "running a list leaves the pixel storage alone");
    textured_square(1.0f);
    check(pixel(context, 3, 8) == 0xff0000u && near(channel(pixel(context, 12, 8), 8), 0xff00 / 65535.0),
        "the texture image");
    glCallList(4);
    textured_square(1.0f);
    check(pixel(context, 12, 8) == 0xff0000u, "the texture subimage");
    glDisable(GL_TEXTURE_2D);
    glClear(GL_COLOR_BUFFER_BIT);
    glRasterPos2f(0.0f, 0.0f);
    glCallList(2);
    glFinish();
    check(pixel(context, 8, 7) == 0xff0000u && channel(pixel(context, 9, 7), 8) > 250, "the pixel rectangle");
    glColor3f(0.0f, 0.0f, 1.0f);
    glRasterPos2f(-0.5f, 0.0f);
    glCallList(3);
    glFinish();
    check(pixel(context, 4, 7) == 0x0000ffu, "the bitmap");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("display lists", a_long_list_grows)
{
    Context context(64, 64);
    glMatrixMode(GL_PROJECTION);
    glOrtho(0, 64, 0, 64, -1, 1);
    glNewList(1, GL_COMPILE);
    glBegin(GL_POINTS);
    for (int index = 0; index < 64 * 64; ++index) {
        glColor3ub((GLubyte)(index & 0xff), (GLubyte)(index >> 8), 77);
        glVertex2f((float)(index % 64) + 0.5f, (float)(index / 64) + 0.5f);
    }
    glEnd();
    glEndList();
    glCallList(1);
    glFinish();
    bool all = true;
    for (int index = 0; index < 64 * 64; ++index) {
        const uint32_t want = ((uint32_t)(index & 0xff) << 16) | ((uint32_t)(index >> 8) << 8) | 77u;
        all = all && pixel(context, index % 64, 63 - index / 64) == want;
    }
    check(all, "4096 coloured vertices come back");
}

// Every state variable that glGet returns, with the groups that hold it
// (OpenGL 1.1, tables 6.5 to 6.25), and a command that moves all of them.
struct GroupedState {
    GLenum name;
    GLbitfield groups;
};

const std::vector<GroupedState>& grouped_state()
{
    static std::vector<GroupedState> all = {
        {GL_CURRENT_COLOR, GL_CURRENT_BIT}, {GL_CURRENT_INDEX, GL_CURRENT_BIT},
        {GL_CURRENT_RASTER_INDEX, GL_CURRENT_BIT}, {GL_FOG_INDEX, GL_FOG_BIT}, {GL_CURRENT_NORMAL, GL_CURRENT_BIT},
        {GL_CURRENT_TEXTURE_COORDS, GL_CURRENT_BIT}, {GL_CURRENT_RASTER_POSITION, GL_CURRENT_BIT},
        {GL_CURRENT_RASTER_COLOR, GL_CURRENT_BIT}, {GL_CURRENT_RASTER_TEXTURE_COORDS, GL_CURRENT_BIT},
        {GL_CURRENT_RASTER_DISTANCE, GL_CURRENT_BIT}, {GL_POINT_SIZE, GL_POINT_BIT},
        {GL_LINE_WIDTH, GL_LINE_BIT}, {GL_LINE_STIPPLE_PATTERN, GL_LINE_BIT}, {GL_LINE_STIPPLE_REPEAT, GL_LINE_BIT},
        {GL_LINE_STIPPLE, GL_LINE_BIT | GL_ENABLE_BIT}, {GL_CULL_FACE, GL_POLYGON_BIT | GL_ENABLE_BIT},
        {GL_CULL_FACE_MODE, GL_POLYGON_BIT}, {GL_FRONT_FACE, GL_POLYGON_BIT},
        {GL_POLYGON_OFFSET_FACTOR, GL_POLYGON_BIT}, {GL_POLYGON_OFFSET_UNITS, GL_POLYGON_BIT},
        {GL_POLYGON_OFFSET_POINT, GL_POLYGON_BIT | GL_ENABLE_BIT},
        {GL_POLYGON_OFFSET_LINE, GL_POLYGON_BIT | GL_ENABLE_BIT},
        {GL_POLYGON_OFFSET_FILL, GL_POLYGON_BIT | GL_ENABLE_BIT}, {GL_POLYGON_MODE, GL_POLYGON_BIT},
        {GL_POLYGON_STIPPLE, GL_POLYGON_BIT | GL_ENABLE_BIT}, {GL_EDGE_FLAG, GL_CURRENT_BIT},
        {GL_MAP_COLOR, GL_PIXEL_MODE_BIT}, {GL_MAP_STENCIL, GL_PIXEL_MODE_BIT}, {GL_INDEX_SHIFT, GL_PIXEL_MODE_BIT},
        {GL_INDEX_OFFSET, GL_PIXEL_MODE_BIT}, {GL_ZOOM_X, GL_PIXEL_MODE_BIT}, {GL_ZOOM_Y, GL_PIXEL_MODE_BIT},
        {GL_RED_SCALE, GL_PIXEL_MODE_BIT}, {GL_DEPTH_BIAS, GL_PIXEL_MODE_BIT},
        // Pixel maps and pixel storage are in no server group.
        {GL_PIXEL_MAP_R_TO_R_SIZE, 0}, {GL_UNPACK_ROW_LENGTH, 0}, {GL_VERTEX_ARRAY, 0},
        {GL_LIGHTING, GL_LIGHTING_BIT | GL_ENABLE_BIT}, {GL_COLOR_MATERIAL, GL_LIGHTING_BIT | GL_ENABLE_BIT},
        {GL_COLOR_MATERIAL_FACE, GL_LIGHTING_BIT}, {GL_COLOR_MATERIAL_PARAMETER, GL_LIGHTING_BIT},
        {GL_SHADE_MODEL, GL_LIGHTING_BIT}, {GL_LIGHT_MODEL_AMBIENT, GL_LIGHTING_BIT},
        {GL_LIGHT_MODEL_LOCAL_VIEWER, GL_LIGHTING_BIT}, {GL_LIGHT_MODEL_TWO_SIDE, GL_LIGHTING_BIT},
        {GL_FOG, GL_FOG_BIT | GL_ENABLE_BIT}, {GL_FOG_MODE, GL_FOG_BIT}, {GL_FOG_DENSITY, GL_FOG_BIT},
        {GL_FOG_START, GL_FOG_BIT}, {GL_FOG_END, GL_FOG_BIT}, {GL_FOG_COLOR, GL_FOG_BIT},
        {GL_DEPTH_TEST, GL_DEPTH_BUFFER_BIT | GL_ENABLE_BIT}, {GL_DEPTH_FUNC, GL_DEPTH_BUFFER_BIT},
        {GL_DEPTH_WRITEMASK, GL_DEPTH_BUFFER_BIT}, {GL_DEPTH_CLEAR_VALUE, GL_DEPTH_BUFFER_BIT},
        {GL_STENCIL_TEST, GL_STENCIL_BUFFER_BIT | GL_ENABLE_BIT}, {GL_STENCIL_FUNC, GL_STENCIL_BUFFER_BIT},
        {GL_STENCIL_REF, GL_STENCIL_BUFFER_BIT}, {GL_STENCIL_VALUE_MASK, GL_STENCIL_BUFFER_BIT},
        {GL_STENCIL_FAIL, GL_STENCIL_BUFFER_BIT}, {GL_STENCIL_PASS_DEPTH_FAIL, GL_STENCIL_BUFFER_BIT},
        {GL_STENCIL_PASS_DEPTH_PASS, GL_STENCIL_BUFFER_BIT}, {GL_STENCIL_CLEAR_VALUE, GL_STENCIL_BUFFER_BIT},
        {GL_STENCIL_WRITEMASK, GL_STENCIL_BUFFER_BIT}, {GL_VIEWPORT, GL_VIEWPORT_BIT},
        {GL_DEPTH_RANGE, GL_VIEWPORT_BIT}, {GL_MATRIX_MODE, GL_TRANSFORM_BIT},
        {GL_NORMALIZE, GL_TRANSFORM_BIT | GL_ENABLE_BIT},
        // Matrices and their stacks are in no group.
        {GL_MODELVIEW_MATRIX, 0}, {GL_MODELVIEW_STACK_DEPTH, 0},
        {GL_ALPHA_TEST, GL_COLOR_BUFFER_BIT | GL_ENABLE_BIT}, {GL_ALPHA_TEST_FUNC, GL_COLOR_BUFFER_BIT},
        {GL_ALPHA_TEST_REF, GL_COLOR_BUFFER_BIT}, {GL_BLEND, GL_COLOR_BUFFER_BIT | GL_ENABLE_BIT},
        {GL_BLEND_SRC, GL_COLOR_BUFFER_BIT}, {GL_BLEND_DST, GL_COLOR_BUFFER_BIT},
        {GL_COLOR_CLEAR_VALUE, GL_COLOR_BUFFER_BIT}, {GL_COLOR_WRITEMASK, GL_COLOR_BUFFER_BIT},
        {GL_PERSPECTIVE_CORRECTION_HINT, GL_HINT_BIT}, {GL_FOG_HINT, GL_HINT_BIT}, {GL_LIST_BASE, GL_LIST_BIT},
        {GL_TEXTURE_2D, GL_TEXTURE_BIT | GL_ENABLE_BIT}, {GL_TEXTURE_BINDING_2D, GL_TEXTURE_BIT},
        {GL_SCISSOR_TEST, GL_SCISSOR_BIT | GL_ENABLE_BIT}, {GL_SCISSOR_BOX, GL_SCISSOR_BIT},
    };
    if (all.back().name == GL_SCISSOR_BOX) {
        for (GLenum index = 0; index < 4; ++index) {
            all.push_back({GL_TEXTURE_GEN_S + index, GL_TEXTURE_BIT | GL_ENABLE_BIT});
        }
        for (GLenum index = 0; index < 6; ++index) {
            all.push_back({GL_CLIP_PLANE0 + index, GL_TRANSFORM_BIT | GL_ENABLE_BIT});
        }
        for (GLenum index = 0; index < 8; ++index) {
            all.push_back({GL_LIGHT0 + index, GL_LIGHTING_BIT | GL_ENABLE_BIT});
        }
    }
    return all;
}

void move_all_state()
{
    static const float vector[4] = {0.5f, 0.25f, 0.75f, 0.125f};
    static float positions[8] = {};
    glIndexi(7);
    glFogi(GL_FOG_INDEX, 7);
    glColor4fv(vector);
    glNormal3f(0.5f, 0.25f, 0.75f);
    glTexCoord2f(0.5f, 0.25f);
    glTranslatef(0.25f, 0.5f, 0.125f);
    glRasterPos2f(0.0f, 0.0f);
    glPushMatrix();
    glPointSize(3.0f);
    glLineWidth(5.0f);
    glLineStipple(7, 0x1234);
    glCullFace(GL_FRONT);
    glFrontFace(GL_CW);
    glPolygonOffset(2.0f, 3.0f);
    glPolygonMode(GL_FRONT, GL_LINE);
    glEdgeFlag(GL_FALSE);
    glPixelTransferi(GL_MAP_COLOR, 1);
    glPixelTransferi(GL_MAP_STENCIL, 1);
    glPixelTransferi(GL_INDEX_SHIFT, 2);
    glPixelTransferi(GL_INDEX_OFFSET, 3);
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    glPixelTransferf(GL_DEPTH_BIAS, 0.5f);
    glPixelZoom(2.0f, 3.0f);
    glPixelMapfv(GL_PIXEL_MAP_R_TO_R, 2, vector);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 9);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 16, positions);
    glColorMaterial(GL_FRONT, GL_DIFFUSE);
    glShadeModel(GL_FLAT);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, vector);
    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_DENSITY, 0.5f);
    glFogf(GL_FOG_START, 2.0f);
    glFogf(GL_FOG_END, 3.0f);
    glFogfv(GL_FOG_COLOR, vector);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_FALSE);
    glClearDepth(0.25);
    glStencilFunc(GL_EQUAL, 5, 0x0f);
    glStencilOp(GL_INCR, GL_DECR, GL_REPLACE);
    glStencilMask(0x3c);
    glClearStencil(7);
    glViewport(1, 2, 3, 4);
    glDepthRange(0.25, 0.75);
    glAlphaFunc(GL_LESS, 0.5f);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glClearColor(0.5f, 0.25f, 0.75f, 0.125f);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST);
    glHint(GL_FOG_HINT, GL_FASTEST);
    glListBase(77);
    glBindTexture(GL_TEXTURE_2D, 5);
    glScissor(5, 6, 7, 8);
    for (const GroupedState& entry : grouped_state()) {
        // A server capability is in GL_ENABLE_BIT, and nothing else is.
        if (entry.groups & GL_ENABLE_BIT) {
            glEnable(entry.name);
        }
    }
    glMatrixMode(GL_PROJECTION);
}

std::vector<double> state_of(GLenum name)
{
    std::vector<double> values(16, -12345.0);
    glGetDoublev(name, values.data());
    return values;
}

SXGL_CASE("attribute groups", each_group_saves_its_state_and_no_other)
{
    const GLbitfield groups[] = {GL_CURRENT_BIT, GL_POINT_BIT, GL_LINE_BIT, GL_POLYGON_BIT, GL_POLYGON_STIPPLE_BIT,
        GL_PIXEL_MODE_BIT, GL_LIGHTING_BIT, GL_FOG_BIT, GL_DEPTH_BUFFER_BIT, GL_ACCUM_BUFFER_BIT,
        GL_STENCIL_BUFFER_BIT, GL_VIEWPORT_BIT, GL_TRANSFORM_BIT, GL_ENABLE_BIT, GL_COLOR_BUFFER_BIT, GL_HINT_BIT,
        GL_EVAL_BIT, GL_LIST_BIT, GL_TEXTURE_BIT, GL_SCISSOR_BIT, GL_ALL_ATTRIB_BITS, 0u};
    for (const GLbitfield group : groups) {
        Context context(16, 16);
        std::vector<std::vector<double>> before;
        for (const GroupedState& entry : grouped_state()) {
            before.push_back(state_of(entry.name));
        }
        glPushAttrib(group);
        move_all_state();
        std::string wrong;
        size_t index = 0;
        for (const GroupedState& entry : grouped_state()) {
            if (state_of(entry.name) == before[index++]) {
                wrong += " unmoved " + std::to_string(entry.name);
            }
        }
        glPopAttrib();
        index = 0;
        for (const GroupedState& entry : grouped_state()) {
            if ((state_of(entry.name) == before[index++]) != ((entry.groups & group) != 0)) {
                wrong += " " + std::to_string(entry.name);
            }
        }
        check(wrong.empty() && glGetError() == GL_NO_ERROR, "group " + std::to_string(group) + wrong);
    }
}

SXGL_CASE("attribute groups", lights_materials_and_texgen_come_back)
{
    Context context(16, 16);
    const float moved[4] = {0.5f, 0.25f, 0.75f, 0.125f};
    float value[4];
    glPushAttrib(GL_LIGHTING_BIT | GL_TEXTURE_BIT);
    for (GLenum name : {GL_AMBIENT, GL_DIFFUSE, GL_SPECULAR, GL_POSITION, GL_SPOT_DIRECTION}) {
        glLightfv(GL_LIGHT7, name, moved);
    }
    glLightf(GL_LIGHT7, GL_SPOT_CUTOFF, 45.0f);
    glLightf(GL_LIGHT7, GL_LINEAR_ATTENUATION, 2.0f);
    glMaterialfv(GL_BACK, GL_EMISSION, moved);
    glMaterialf(GL_FRONT, GL_SHININESS, 9.0f);
    glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_T, GL_EYE_PLANE, moved);
    glPopAttrib();
    glGetLightfv(GL_LIGHT7, GL_DIFFUSE, value);
    check(value[0] == 0.0f && value[3] == 1.0f, "light colour");
    glGetLightfv(GL_LIGHT7, GL_POSITION, value);
    check(value[0] == 0.0f && value[2] == 1.0f && value[3] == 0.0f, "light position");
    glGetLightfv(GL_LIGHT7, GL_SPOT_CUTOFF, value);
    check(value[0] == 180.0f, "spot cutoff");
    glGetLightfv(GL_LIGHT7, GL_LINEAR_ATTENUATION, value);
    check(value[0] == 0.0f, "attenuation");
    glGetMaterialfv(GL_BACK, GL_EMISSION, value);
    check(value[0] == 0.0f, "back material");
    glGetMaterialfv(GL_FRONT, GL_SHININESS, value);
    check(value[0] == 0.0f, "front shininess");
    GLint mode = 0;
    glGetTexGeniv(GL_T, GL_TEXTURE_GEN_MODE, &mode);
    glGetTexGenfv(GL_T, GL_EYE_PLANE, value);
    check(mode == GL_EYE_LINEAR && value[0] == 0.0f && value[1] == 1.0f, "texgen mode and plane");
}

SXGL_CASE("attribute groups", colour_material_tracks_what_was_restored)
{
    Context context(16, 16);
    float value[4];
    glEnable(GL_COLOR_MATERIAL);
    glColor3f(1.0f, 0.0f, 0.0f);
    glPushAttrib(GL_CURRENT_BIT);
    glColor3f(0.0f, 1.0f, 0.0f);
    glPopAttrib();
    glGetMaterialfv(GL_FRONT, GL_DIFFUSE, value);
    check(value[0] == 1.0f && value[1] == 0.0f, "the restored colour reaches the material");
    glPushAttrib(GL_ENABLE_BIT);
    glDisable(GL_COLOR_MATERIAL);
    glColor3f(0.0f, 0.0f, 1.0f);
    glPopAttrib();
    glGetMaterialfv(GL_FRONT, GL_DIFFUSE, value);
    check(value[0] == 0.0f && value[2] == 1.0f, "tracking restored follows the current colour");
    glPushAttrib(GL_LIGHTING_BIT);
    glDisable(GL_COLOR_MATERIAL);
    glColor3f(0.0f, 1.0f, 0.0f);
    glPopAttrib();
    glGetMaterialfv(GL_FRONT, GL_DIFFUSE, value);
    check(value[1] == 1.0f && value[2] == 0.0f, "over the saved material too");
}

SXGL_CASE("attribute groups", the_bound_texture_comes_back_with_its_parameters)
{
    Context context(16, 16);
    const GLubyte texels[8] = {255, 0, 0, 255, 0, 255, 0, 255};
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBindTexture(GL_TEXTURE_2D, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    textured_square(2.0f);
    glFinish();
    const std::vector<uint32_t> before = context.pixels;
    glPushAttrib(GL_TEXTURE_BIT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor3f(0.0f, 0.0f, 1.0f);
    textured_square(2.0f);
    glFinish();
    check(context.pixels != before, "the change is visible");
    glBindTexture(GL_TEXTURE_2D, 2);
    glPopAttrib();
    textured_square(2.0f);
    glFinish();
    check(context.pixels == before && integer(GL_TEXTURE_BINDING_2D) == 1, "binding, filters, wrap and environment");

    const GLuint name = 1;
    glPushAttrib(GL_TEXTURE_BIT);
    glBindTexture(GL_TEXTURE_2D, 2);
    glDeleteTextures(1, &name);
    glPopAttrib();
    textured_square(1.0f);
    check(integer(GL_TEXTURE_BINDING_2D) == 0 && glGetError() == GL_NO_ERROR, "a texture deleted meanwhile is unbound");
}

SXGL_CASE("attribute groups", the_stacks_nest_and_report_their_limits)
{
    Context context(16, 16);
    const GLint depth = integer(GL_MAX_ATTRIB_STACK_DEPTH);
    const GLint client_depth = integer(GL_MAX_CLIENT_ATTRIB_STACK_DEPTH);
    check(depth >= 16 && client_depth >= 16, "16 deep");
    glPopAttrib();
    check(glGetError() == GL_STACK_UNDERFLOW, "underflow");
    glPopClientAttrib();
    check(glGetError() == GL_STACK_UNDERFLOW, "client underflow");
    for (GLint level = 0; level < depth; ++level) {
        glPointSize((float)(level + 1));
        glPushAttrib(GL_POINT_BIT);
    }
    check(glGetError() == GL_NO_ERROR && integer(GL_ATTRIB_STACK_DEPTH) == depth, "filled");
    glPushAttrib(GL_POINT_BIT);
    check(glGetError() == GL_STACK_OVERFLOW && integer(GL_ATTRIB_STACK_DEPTH) == depth, "overflow changes nothing");
    bool nested = true;
    for (GLint level = depth; level > 0; --level) {
        glPointSize(50.0f);
        glPopAttrib();
        nested = nested && integer(GL_POINT_SIZE) == level;
    }
    check(nested && integer(GL_ATTRIB_STACK_DEPTH) == 0, "each pop restores its own push");
    for (GLint level = 0; level < client_depth; ++level) {
        glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
    }
    check(glGetError() == GL_NO_ERROR && integer(GL_CLIENT_ATTRIB_STACK_DEPTH) == client_depth, "client filled");
    glPushClientAttrib(0);
    check(glGetError() == GL_STACK_OVERFLOW, "client overflow");
    const struct {
        void (*call)();
        const char* name;
    } calls[] = {{[] { glPushAttrib(0); }, "glPushAttrib"}, {[] { glPopAttrib(); }, "glPopAttrib"},
        {[] { glPushClientAttrib(0); }, "glPushClientAttrib"}, {[] { glPopClientAttrib(); }, "glPopClientAttrib"}};
    for (const auto& entry : calls) {
        glBegin(GL_POINTS);
        entry.call();
        glEnd();
        check(glGetError() == GL_INVALID_OPERATION, std::string(entry.name) + " inside glBegin");
    }
}

SXGL_CASE("attribute groups", client_groups_are_separate)
{
    static float data[32] = {};
    const GLenum store[] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_UNPACK_ALIGNMENT, GL_UNPACK_SKIP_ROWS,
        GL_UNPACK_LSB_FIRST};
    const GLenum arrays[] = {GL_VERTEX_ARRAY, GL_COLOR_ARRAY, GL_NORMAL_ARRAY, GL_TEXTURE_COORD_ARRAY,
        GL_VERTEX_ARRAY_SIZE, GL_VERTEX_ARRAY_STRIDE, GL_COLOR_ARRAY_SIZE, GL_COLOR_ARRAY_TYPE,
        GL_COLOR_ARRAY_STRIDE, GL_NORMAL_ARRAY_STRIDE, GL_TEXTURE_COORD_ARRAY_SIZE, GL_TEXTURE_COORD_ARRAY_STRIDE,
        GL_EDGE_FLAG_ARRAY_STRIDE};
    for (GLbitfield mask : {0u, 1u, 2u, 0xffffffffu}) {
        Context context(16, 16);
        std::vector<GLint> before;
        std::vector<GLenum> names(store, store + 5);
        names.insert(names.end(), arrays, arrays + 13);
        for (GLenum name : names) {
            before.push_back(integer(name));
        }
        glPushClientAttrib(mask);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 3);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 4);
        glPixelStorei(GL_UNPACK_LSB_FIRST, 1);
        for (int index = 0; index < 4; ++index) {
            glEnableClientState(arrays[index]);
        }
        glVertexPointer(3, GL_FLOAT, 32, data);
        glColorPointer(3, GL_UNSIGNED_BYTE, 32, data);
        glNormalPointer(GL_FLOAT, 32, data);
        glTexCoordPointer(2, GL_FLOAT, 32, data);
        glEdgeFlagPointer(8, data);
        glPopClientAttrib();
        bool right = true;
        for (size_t index = 0; index < names.size(); ++index) {
            const GLbitfield group = index < 5 ? GL_CLIENT_PIXEL_STORE_BIT : GL_CLIENT_VERTEX_ARRAY_BIT;
            right = right && (integer(names[index]) == before[index]) == ((mask & group) != 0);
        }
        check(right && glGetError() == GL_NO_ERROR, "client mask " + std::to_string(mask));
    }
    Context context(16, 16);
    check(integer(GL_VERTEX_ARRAY_SIZE) == 4 && integer(GL_COLOR_ARRAY_SIZE) == 4 &&
            integer(GL_TEXTURE_COORD_ARRAY_SIZE) == 4 && integer(GL_NORMAL_ARRAY_TYPE) == GL_FLOAT,
        "initial array state");
    check(!glIsEnabled(GL_COLOR_ARRAY), "glIsEnabled takes the arrays");
}

SXGL_CASE("attribute groups", lists_record_the_server_stack_only)
{
    Context context(16, 16);
    glNewList(1, GL_COMPILE);
    glPushAttrib(GL_POINT_BIT);
    glPointSize(9.0f);
    glEndList();
    glNewList(2, GL_COMPILE);
    glPopAttrib();
    glPushClientAttrib(GL_CLIENT_PIXEL_STORE_BIT);
    glEndList();
    check(integer(GL_ATTRIB_STACK_DEPTH) == 0 && integer(GL_CLIENT_ATTRIB_STACK_DEPTH) == 1, "recorded and immediate");
    glCallList(1);
    check(integer(GL_ATTRIB_STACK_DEPTH) == 1 && integer(GL_POINT_SIZE) == 9, "a list pushes");
    glCallList(2);
    check(integer(GL_POINT_SIZE) == 1 && integer(GL_CLIENT_ATTRIB_STACK_DEPTH) == 1, "another pops");
}

SXGL_CASE("state queries", the_four_types_convert)
{
    Context context(16, 16);
    GLboolean flags[16];
    GLfloat floats[16];
    GLdouble doubles[16];
    glClearColor(1.0f, 0.0f, 0.5f, 1.0f);
    check(integer(GL_DEPTH_CLEAR_VALUE) == 2147483647, "depths map linearly to integers");
    glGetDoublev(GL_COLOR_CLEAR_VALUE, doubles);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, floats);
    glGetBooleanv(GL_COLOR_CLEAR_VALUE, flags);
    check(doubles[0] == 1.0 && doubles[2] == 0.5 && floats[2] == 0.5f && flags[0] && !flags[1] && flags[2],
        "a colour in each type");
    glLoadIdentity();
    glTranslatef(1.75f, -1.75f, 0.0f);
    GLint matrix[16];
    glGetIntegerv(GL_MODELVIEW_MATRIX, matrix);
    glGetBooleanv(GL_MODELVIEW_MATRIX, flags);
    check(matrix[12] == 2 && matrix[13] == -2 && flags[12] && !flags[14], "a matrix rounds to integers");
    glGetDoublev(GL_VIEWPORT, doubles);
    check(doubles[2] == 16.0 && doubles[3] == 16.0, "the viewport");
    glGetFloatv(GL_MATRIX_MODE, floats);
    check(floats[0] == (float)GL_MODELVIEW, "an enum as a float");
    doubles[0] = 7.0;
    glGetDoublev(0x7777, doubles);
    check(glGetError() == GL_INVALID_ENUM && doubles[0] == 7.0, "an unknown name writes nothing");
}

// The vertex families (section 2.7): each function, called and from a list.
struct Variant {
    const char* name;
    int count;
    const char* type;
    void (*call)();
};

// What table 2.6 makes of the values the colour and normal rows pass.
double normalized(const std::string& type, int component)
{
    if (type == "f" || type == "d") {
        return std::vector<double>{1.0, -1.0, 0.5, 0.25}[(size_t)component];
    }
    if (type[0] == 'u') {
        return std::vector<double>{1.0, 0.0, 0.5, 0.2}[(size_t)component];
    }
    return std::vector<double>{1.0, -1.0, 0.5, 0.0}[(size_t)component];
}

// Calls it, and then through a list; both must leave the same values.
void check_variant(const Variant& entry, GLenum name, const std::vector<double>& wanted, double tolerance,
    void (*reset)())
{
    for (int listed = 0; listed < 2; ++listed) {
        reset();
        if (listed) {
            const std::vector<double> before = state_of(name);
            glNewList(1, GL_COMPILE);
            entry.call();
            glEndList();
            check(state_of(name) == before, std::string(entry.name) + " records");
            glCallList(1);
        } else {
            entry.call();
        }
        const std::vector<double> found = state_of(name);
        bool right = glGetError() == GL_NO_ERROR;
        for (size_t index = 0; index < wanted.size(); ++index) {
            right = right && std::fabs(found[index] - wanted[index]) <= tolerance;
        }
        check(right, std::string(entry.name) + (listed ? " from a list" : ""));
    }
}

SXGL_CASE("vertex specification", every_colour_normal_texture_and_index_call)
{
    Context context(16, 16);
    const Variant colours[] = {
        {"glColor3b", 3, "b", [] { glColor3b((GLbyte)127, (GLbyte)-128, (GLbyte)63); }},
        {"glColor3bv", 3, "b", [] { const GLbyte v[] = {(GLbyte)127, (GLbyte)-128, (GLbyte)63}; glColor3bv(v); }},
        {"glColor4b", 4, "b", [] { glColor4b((GLbyte)127, (GLbyte)-128, (GLbyte)63, (GLbyte)0); }},
        {"glColor4bv", 4, "b", [] { const GLbyte v[] = {(GLbyte)127, (GLbyte)-128, (GLbyte)63, (GLbyte)0}; glColor4bv(v); }},
        {"glColor3d", 3, "d", [] { glColor3d((GLdouble)1, (GLdouble)-1, (GLdouble)0.5); }},
        {"glColor3dv", 3, "d", [] { const GLdouble v[] = {(GLdouble)1, (GLdouble)-1, (GLdouble)0.5}; glColor3dv(v); }},
        {"glColor4d", 4, "d", [] { glColor4d((GLdouble)1, (GLdouble)-1, (GLdouble)0.5, (GLdouble)0.25); }},
        {"glColor4dv", 4, "d", [] { const GLdouble v[] = {(GLdouble)1, (GLdouble)-1, (GLdouble)0.5, (GLdouble)0.25}; glColor4dv(v); }},
        {"glColor3f", 3, "f", [] { glColor3f((GLfloat)1, (GLfloat)-1, (GLfloat)0.5); }},
        {"glColor3fv", 3, "f", [] { const GLfloat v[] = {(GLfloat)1, (GLfloat)-1, (GLfloat)0.5}; glColor3fv(v); }},
        {"glColor4f", 4, "f", [] { glColor4f((GLfloat)1, (GLfloat)-1, (GLfloat)0.5, (GLfloat)0.25); }},
        {"glColor4fv", 4, "f", [] { const GLfloat v[] = {(GLfloat)1, (GLfloat)-1, (GLfloat)0.5, (GLfloat)0.25}; glColor4fv(v); }},
        {"glColor3i", 3, "i", [] { glColor3i((GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823); }},
        {"glColor3iv", 3, "i", [] { const GLint v[] = {(GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823}; glColor3iv(v); }},
        {"glColor4i", 4, "i", [] { glColor4i((GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823, (GLint)0); }},
        {"glColor4iv", 4, "i", [] { const GLint v[] = {(GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823, (GLint)0}; glColor4iv(v); }},
        {"glColor3s", 3, "s", [] { glColor3s((GLshort)32767, (GLshort)-32768, (GLshort)16383); }},
        {"glColor3sv", 3, "s", [] { const GLshort v[] = {(GLshort)32767, (GLshort)-32768, (GLshort)16383}; glColor3sv(v); }},
        {"glColor4s", 4, "s", [] { glColor4s((GLshort)32767, (GLshort)-32768, (GLshort)16383, (GLshort)0); }},
        {"glColor4sv", 4, "s", [] { const GLshort v[] = {(GLshort)32767, (GLshort)-32768, (GLshort)16383, (GLshort)0}; glColor4sv(v); }},
        {"glColor3ub", 3, "ub", [] { glColor3ub((GLubyte)255, (GLubyte)0, (GLubyte)127); }},
        {"glColor3ubv", 3, "ub", [] { const GLubyte v[] = {(GLubyte)255, (GLubyte)0, (GLubyte)127}; glColor3ubv(v); }},
        {"glColor4ub", 4, "ub", [] { glColor4ub((GLubyte)255, (GLubyte)0, (GLubyte)127, (GLubyte)51); }},
        {"glColor4ubv", 4, "ub", [] { const GLubyte v[] = {(GLubyte)255, (GLubyte)0, (GLubyte)127, (GLubyte)51}; glColor4ubv(v); }},
        {"glColor3ui", 3, "ui", [] { glColor3ui((GLuint)UINT32_MAX, (GLuint)0, (GLuint)2147483647); }},
        {"glColor3uiv", 3, "ui", [] { const GLuint v[] = {(GLuint)UINT32_MAX, (GLuint)0, (GLuint)2147483647}; glColor3uiv(v); }},
        {"glColor4ui", 4, "ui", [] { glColor4ui((GLuint)UINT32_MAX, (GLuint)0, (GLuint)2147483647, (GLuint)858993459); }},
        {"glColor4uiv", 4, "ui", [] { const GLuint v[] = {(GLuint)UINT32_MAX, (GLuint)0, (GLuint)2147483647, (GLuint)858993459}; glColor4uiv(v); }},
        {"glColor3us", 3, "us", [] { glColor3us((GLushort)65535, (GLushort)0, (GLushort)32767); }},
        {"glColor3usv", 3, "us", [] { const GLushort v[] = {(GLushort)65535, (GLushort)0, (GLushort)32767}; glColor3usv(v); }},
        {"glColor4us", 4, "us", [] { glColor4us((GLushort)65535, (GLushort)0, (GLushort)32767, (GLushort)13107); }},
        {"glColor4usv", 4, "us", [] { const GLushort v[] = {(GLushort)65535, (GLushort)0, (GLushort)32767, (GLushort)13107}; glColor4usv(v); }},
    };
    for (const Variant& entry : colours) {
        std::vector<double> wanted;
        for (int component = 0; component < 4; ++component) {
            wanted.push_back(component < entry.count ? normalized(entry.type, component) : 1.0);
        }
        check_variant(entry, GL_CURRENT_COLOR, wanted, 0.005, [] { glColor4f(0.1f, 0.1f, 0.1f, 0.1f); });
    }
    const Variant normals[] = {
        {"glNormal3b", 3, "b", [] { glNormal3b((GLbyte)127, (GLbyte)-128, (GLbyte)63); }},
        {"glNormal3bv", 3, "b", [] { const GLbyte v[] = {(GLbyte)127, (GLbyte)-128, (GLbyte)63}; glNormal3bv(v); }},
        {"glNormal3d", 3, "d", [] { glNormal3d((GLdouble)1, (GLdouble)-1, (GLdouble)0.5); }},
        {"glNormal3dv", 3, "d", [] { const GLdouble v[] = {(GLdouble)1, (GLdouble)-1, (GLdouble)0.5}; glNormal3dv(v); }},
        {"glNormal3f", 3, "f", [] { glNormal3f((GLfloat)1, (GLfloat)-1, (GLfloat)0.5); }},
        {"glNormal3fv", 3, "f", [] { const GLfloat v[] = {(GLfloat)1, (GLfloat)-1, (GLfloat)0.5}; glNormal3fv(v); }},
        {"glNormal3i", 3, "i", [] { glNormal3i((GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823); }},
        {"glNormal3iv", 3, "i", [] { const GLint v[] = {(GLint)INT32_MAX, (GLint)INT32_MIN, (GLint)1073741823}; glNormal3iv(v); }},
        {"glNormal3s", 3, "s", [] { glNormal3s((GLshort)32767, (GLshort)-32768, (GLshort)16383); }},
        {"glNormal3sv", 3, "s", [] { const GLshort v[] = {(GLshort)32767, (GLshort)-32768, (GLshort)16383}; glNormal3sv(v); }},
    };
    for (const Variant& entry : normals) {
        check_variant(entry, GL_CURRENT_NORMAL,
            {normalized(entry.type, 0), normalized(entry.type, 1), normalized(entry.type, 2)}, 0.005,
            [] { glNormal3f(0.1f, 0.1f, 0.1f); });
    }
    const Variant coordinates[] = {
        {"glTexCoord1d", 1, "d", [] { glTexCoord1d((GLdouble)2); }},
        {"glTexCoord1dv", 1, "d", [] { const GLdouble v[] = {(GLdouble)2}; glTexCoord1dv(v); }},
        {"glTexCoord2d", 2, "d", [] { glTexCoord2d((GLdouble)2, (GLdouble)-3); }},
        {"glTexCoord2dv", 2, "d", [] { const GLdouble v[] = {(GLdouble)2, (GLdouble)-3}; glTexCoord2dv(v); }},
        {"glTexCoord3d", 3, "d", [] { glTexCoord3d((GLdouble)2, (GLdouble)-3, (GLdouble)5); }},
        {"glTexCoord3dv", 3, "d", [] { const GLdouble v[] = {(GLdouble)2, (GLdouble)-3, (GLdouble)5}; glTexCoord3dv(v); }},
        {"glTexCoord4d", 4, "d", [] { glTexCoord4d((GLdouble)2, (GLdouble)-3, (GLdouble)5, (GLdouble)7); }},
        {"glTexCoord4dv", 4, "d", [] { const GLdouble v[] = {(GLdouble)2, (GLdouble)-3, (GLdouble)5, (GLdouble)7}; glTexCoord4dv(v); }},
        {"glTexCoord1f", 1, "f", [] { glTexCoord1f((GLfloat)2); }},
        {"glTexCoord1fv", 1, "f", [] { const GLfloat v[] = {(GLfloat)2}; glTexCoord1fv(v); }},
        {"glTexCoord2f", 2, "f", [] { glTexCoord2f((GLfloat)2, (GLfloat)-3); }},
        {"glTexCoord2fv", 2, "f", [] { const GLfloat v[] = {(GLfloat)2, (GLfloat)-3}; glTexCoord2fv(v); }},
        {"glTexCoord3f", 3, "f", [] { glTexCoord3f((GLfloat)2, (GLfloat)-3, (GLfloat)5); }},
        {"glTexCoord3fv", 3, "f", [] { const GLfloat v[] = {(GLfloat)2, (GLfloat)-3, (GLfloat)5}; glTexCoord3fv(v); }},
        {"glTexCoord4f", 4, "f", [] { glTexCoord4f((GLfloat)2, (GLfloat)-3, (GLfloat)5, (GLfloat)7); }},
        {"glTexCoord4fv", 4, "f", [] { const GLfloat v[] = {(GLfloat)2, (GLfloat)-3, (GLfloat)5, (GLfloat)7}; glTexCoord4fv(v); }},
        {"glTexCoord1i", 1, "i", [] { glTexCoord1i((GLint)2); }},
        {"glTexCoord1iv", 1, "i", [] { const GLint v[] = {(GLint)2}; glTexCoord1iv(v); }},
        {"glTexCoord2i", 2, "i", [] { glTexCoord2i((GLint)2, (GLint)-3); }},
        {"glTexCoord2iv", 2, "i", [] { const GLint v[] = {(GLint)2, (GLint)-3}; glTexCoord2iv(v); }},
        {"glTexCoord3i", 3, "i", [] { glTexCoord3i((GLint)2, (GLint)-3, (GLint)5); }},
        {"glTexCoord3iv", 3, "i", [] { const GLint v[] = {(GLint)2, (GLint)-3, (GLint)5}; glTexCoord3iv(v); }},
        {"glTexCoord4i", 4, "i", [] { glTexCoord4i((GLint)2, (GLint)-3, (GLint)5, (GLint)7); }},
        {"glTexCoord4iv", 4, "i", [] { const GLint v[] = {(GLint)2, (GLint)-3, (GLint)5, (GLint)7}; glTexCoord4iv(v); }},
        {"glTexCoord1s", 1, "s", [] { glTexCoord1s((GLshort)2); }},
        {"glTexCoord1sv", 1, "s", [] { const GLshort v[] = {(GLshort)2}; glTexCoord1sv(v); }},
        {"glTexCoord2s", 2, "s", [] { glTexCoord2s((GLshort)2, (GLshort)-3); }},
        {"glTexCoord2sv", 2, "s", [] { const GLshort v[] = {(GLshort)2, (GLshort)-3}; glTexCoord2sv(v); }},
        {"glTexCoord3s", 3, "s", [] { glTexCoord3s((GLshort)2, (GLshort)-3, (GLshort)5); }},
        {"glTexCoord3sv", 3, "s", [] { const GLshort v[] = {(GLshort)2, (GLshort)-3, (GLshort)5}; glTexCoord3sv(v); }},
        {"glTexCoord4s", 4, "s", [] { glTexCoord4s((GLshort)2, (GLshort)-3, (GLshort)5, (GLshort)7); }},
        {"glTexCoord4sv", 4, "s", [] { const GLshort v[] = {(GLshort)2, (GLshort)-3, (GLshort)5, (GLshort)7}; glTexCoord4sv(v); }},
    };
    for (const Variant& entry : coordinates) {
        const double values[] = {2, -3, 5, 7};
        const double defaults[] = {0, 0, 0, 1};
        std::vector<double> wanted;
        for (int component = 0; component < 4; ++component) {
            wanted.push_back(component < entry.count ? values[component] : defaults[component]);
        }
        check_variant(entry, GL_CURRENT_TEXTURE_COORDS, wanted, 0.0, [] { glTexCoord4f(8, 8, 8, 8); });
    }
    const Variant indexes[] = {
        {"glIndexd", 1, "d", [] { glIndexd((GLdouble)9); }},
        {"glIndexdv", 1, "d", [] { const GLdouble v[] = {(GLdouble)9}; glIndexdv(v); }},
        {"glIndexf", 1, "f", [] { glIndexf((GLfloat)9); }},
        {"glIndexfv", 1, "f", [] { const GLfloat v[] = {(GLfloat)9}; glIndexfv(v); }},
        {"glIndexi", 1, "i", [] { glIndexi((GLint)9); }},
        {"glIndexiv", 1, "i", [] { const GLint v[] = {(GLint)9}; glIndexiv(v); }},
        {"glIndexs", 1, "s", [] { glIndexs((GLshort)9); }},
        {"glIndexsv", 1, "s", [] { const GLshort v[] = {(GLshort)9}; glIndexsv(v); }},
        {"glIndexub", 1, "ub", [] { glIndexub((GLubyte)9); }},
        {"glIndexubv", 1, "ub", [] { const GLubyte v[] = {(GLubyte)9}; glIndexubv(v); }},
    };
    for (const Variant& entry : indexes) {
        check_variant(entry, GL_CURRENT_INDEX, {9.0}, 0.0, [] { glIndexf(1.0f); });
    }
}

// Pixel centres at integers, and a modelview that adds z to x, so z shows.
void integer_pixels()
{
    GLfloat matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1};
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-0.5, 15.5, -0.5, 15.5, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadMatrixf(matrix);
}

int lit_pixels(const Context& context)
{
    int count = 0;
    for (uint32_t value : context.pixels) {
        count += (value & 0xffffffu) != 0;
    }
    return count;
}

SXGL_CASE("vertex specification", every_vertex_call)
{
    Context context(16, 16);
    integer_pixels();
    const Variant vertices[] = {
        {"glVertex2d", 2, "d", [] { glVertex2d((GLdouble)3, (GLdouble)5); }},
        {"glVertex2dv", 2, "d", [] { const GLdouble v[] = {(GLdouble)3, (GLdouble)5}; glVertex2dv(v); }},
        {"glVertex3d", 3, "d", [] { glVertex3d((GLdouble)1, (GLdouble)5, (GLdouble)2); }},
        {"glVertex3dv", 3, "d", [] { const GLdouble v[] = {(GLdouble)1, (GLdouble)5, (GLdouble)2}; glVertex3dv(v); }},
        {"glVertex4d", 4, "d", [] { glVertex4d((GLdouble)2, (GLdouble)10, (GLdouble)4, (GLdouble)2); }},
        {"glVertex4dv", 4, "d", [] { const GLdouble v[] = {(GLdouble)2, (GLdouble)10, (GLdouble)4, (GLdouble)2}; glVertex4dv(v); }},
        {"glVertex2f", 2, "f", [] { glVertex2f((GLfloat)3, (GLfloat)5); }},
        {"glVertex2fv", 2, "f", [] { const GLfloat v[] = {(GLfloat)3, (GLfloat)5}; glVertex2fv(v); }},
        {"glVertex3f", 3, "f", [] { glVertex3f((GLfloat)1, (GLfloat)5, (GLfloat)2); }},
        {"glVertex3fv", 3, "f", [] { const GLfloat v[] = {(GLfloat)1, (GLfloat)5, (GLfloat)2}; glVertex3fv(v); }},
        {"glVertex4f", 4, "f", [] { glVertex4f((GLfloat)2, (GLfloat)10, (GLfloat)4, (GLfloat)2); }},
        {"glVertex4fv", 4, "f", [] { const GLfloat v[] = {(GLfloat)2, (GLfloat)10, (GLfloat)4, (GLfloat)2}; glVertex4fv(v); }},
        {"glVertex2i", 2, "i", [] { glVertex2i((GLint)3, (GLint)5); }},
        {"glVertex2iv", 2, "i", [] { const GLint v[] = {(GLint)3, (GLint)5}; glVertex2iv(v); }},
        {"glVertex3i", 3, "i", [] { glVertex3i((GLint)1, (GLint)5, (GLint)2); }},
        {"glVertex3iv", 3, "i", [] { const GLint v[] = {(GLint)1, (GLint)5, (GLint)2}; glVertex3iv(v); }},
        {"glVertex4i", 4, "i", [] { glVertex4i((GLint)2, (GLint)10, (GLint)4, (GLint)2); }},
        {"glVertex4iv", 4, "i", [] { const GLint v[] = {(GLint)2, (GLint)10, (GLint)4, (GLint)2}; glVertex4iv(v); }},
        {"glVertex2s", 2, "s", [] { glVertex2s((GLshort)3, (GLshort)5); }},
        {"glVertex2sv", 2, "s", [] { const GLshort v[] = {(GLshort)3, (GLshort)5}; glVertex2sv(v); }},
        {"glVertex3s", 3, "s", [] { glVertex3s((GLshort)1, (GLshort)5, (GLshort)2); }},
        {"glVertex3sv", 3, "s", [] { const GLshort v[] = {(GLshort)1, (GLshort)5, (GLshort)2}; glVertex3sv(v); }},
        {"glVertex4s", 4, "s", [] { glVertex4s((GLshort)2, (GLshort)10, (GLshort)4, (GLshort)2); }},
        {"glVertex4sv", 4, "s", [] { const GLshort v[] = {(GLshort)2, (GLshort)10, (GLshort)4, (GLshort)2}; glVertex4sv(v); }},
    };
    for (const Variant& entry : vertices) {
        for (int listed = 0; listed < 2; ++listed) {
            glClear(GL_COLOR_BUFFER_BIT);
            if (listed) {
                glNewList(1, GL_COMPILE);
            }
            glBegin(GL_POINTS);
            entry.call();
            glEnd();
            if (listed) {
                glEndList();
                check(lit_pixels(context) == 0, std::string(entry.name) + " records");
                glCallList(1);
            }
            check(pixel(context, 3, 15 - 5) == 0xffffffu && lit_pixels(context) == 1 && glGetError() == GL_NO_ERROR,
                std::string(entry.name) + (listed ? " from a list" : ""));
        }
    }
}

SXGL_CASE("vertex specification", every_rectangle_call)
{
    Context context(16, 16);
    const struct {
        const char* name;
        void (*call)();
    } rectangles[] = {
        {"glRectd", [] { glRectd((GLdouble)2, (GLdouble)3, (GLdouble)6, (GLdouble)9); }},
        {"glRectdv", [] { const GLdouble a[] = {2, 3}; const GLdouble b[] = {6, 9}; glRectdv(a, b); }},
        {"glRectf", [] { glRectf((GLfloat)2, (GLfloat)3, (GLfloat)6, (GLfloat)9); }},
        {"glRectfv", [] { const GLfloat a[] = {2, 3}; const GLfloat b[] = {6, 9}; glRectfv(a, b); }},
        {"glRecti", [] { glRecti((GLint)2, (GLint)3, (GLint)6, (GLint)9); }},
        {"glRectiv", [] { const GLint a[] = {2, 3}; const GLint b[] = {6, 9}; glRectiv(a, b); }},
        {"glRects", [] { glRects((GLshort)2, (GLshort)3, (GLshort)6, (GLshort)9); }},
        {"glRectsv", [] { const GLshort a[] = {2, 3}; const GLshort b[] = {6, 9}; glRectsv(a, b); }},
    };
    for (const auto& entry : rectangles) {
        for (int listed = 0; listed < 2; ++listed) {
            glMatrixMode(GL_PROJECTION);
            glLoadIdentity();
            glOrtho(0, 16, 0, 16, -1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            if (listed) {
                glNewList(1, GL_COMPILE);
                entry.call();
                glEndList();
                check(lit_pixels(context) == 0, std::string(entry.name) + " records");
                glCallList(1);
            } else {
                entry.call();
            }
            check(lit_pixels(context) == 24 && pixel(context, 2, 12) == 0xffffffu && pixel(context, 5, 7) == 0xffffffu &&
                    glGetError() == GL_NO_ERROR,
                std::string(entry.name) + (listed ? " from a list" : ""));
        }
    }
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_CULL_FACE);
    glRecti(6, 3, 2, 9);
    check(lit_pixels(context) == 0, "opposite corners reverse the winding");
    glBegin(GL_POINTS);
    glRecti(0, 0, 1, 1);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "glRect inside glBegin");
}

SXGL_CASE("vertex specification", colours_outside_the_range_clamp_before_clipping)
{
    Context context(16, 16);
    // Red goes from 3, clamped to 1, outside the left edge, to 0 at the right.
    glBegin(GL_QUADS);
    glColor3f(3.0f, 0.0f, 0.0f);
    glVertex2f(-3.0f, -1.0f);
    glColor3b(-128, -128, -128);
    glVertex2f(1.0f, -1.0f);
    glVertex2f(1.0f, 1.0f);
    glColor3f(3.0f, 0.0f, 0.0f);
    glVertex2f(-3.0f, 1.0f);
    glEnd();
    const int left = (int)(pixel(context, 0, 8) >> 16);
    check(left > 115 && left < 130, "the edge is half way along a ramp from 1 (" + std::to_string(left) + ")");
}

SXGL_CASE("vertex specification", projective_texture_coordinates)
{
    Context context(16, 16);
    const GLubyte texels[8] = {255, 0, 0, 255, 0, 255, 0, 255};
    glBindTexture(GL_TEXTURE_2D, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    // s / q: 1 / 4 over the whole square, then 3 / 4.
    glTexCoord4s(1, 0, 0, 4);
    glRecti(-1, -1, 1, 1);
    check(pixel(context, 8, 8) == 0xff0000u, "s over q");
    glTexCoord4d(3, 0, 0, 4);
    glRecti(-1, -1, 1, 1);
    check(pixel(context, 8, 8) == 0x00ff00u, "another q");
    // r reaches s through the texture matrix.
    GLdouble matrix[16] = {0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1};
    glMatrixMode(GL_TEXTURE);
    glLoadMatrixd(matrix);
    glTexCoord3d(0.75, 0.0, 0.25);
    glRecti(-1, -1, 1, 1);
    check(pixel(context, 8, 8) == 0xff0000u, "r through the texture matrix");
}

// Every type of every array, against the equivalent immediate call.
template <typename T>
void check_coordinates(const Context& context, GLenum type, const char* name)
{
    const T positions[3][4] = {{3, 5, 0, 1}, {1, 5, 2, 1}, {2, 10, 4, 2}};
    const T tex[4] = {2, (T)-3, 5, 7};
    for (int size = 2; size <= 4; ++size) {
        // Unaligned data, and the element after a stride.
        unsigned char raw[1 + 10 * sizeof(T)] = {};
        std::memcpy(raw + 1 + sizeof(T) * 5, positions[size - 2], sizeof(T) * (size_t)size);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(size, type, (GLsizei)(sizeof(T) * 5), raw + 1);
        glDrawArrays(GL_POINTS, 1, 1);
        check(pixel(context, 3, 10) == 0xffffffu && lit_pixels(context) == 1,
            std::string("vertices of ") + std::to_string(size) + " " + name);
    }
    glDisableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    for (int size = 1; size <= 4; ++size) {
        glTexCoordPointer(size, type, 0, tex);
        glTexCoord4f(8, 8, 8, 8);
        glArrayElement(0);
        const std::vector<double> found = state_of(GL_CURRENT_TEXTURE_COORDS);
        const double values[] = {2, -3, 5, 7};
        bool right = true;
        for (int component = 0; component < 4; ++component) {
            right = right && found[(size_t)component] ==
                (component < size ? values[component] : component == 3 ? 1.0 : 0.0);
        }
        check(right, std::string("texture coordinates of ") + std::to_string(size) + " " + name);
    }
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
}

template <typename T>
void check_attributes(GLenum type, const char* name, const std::vector<T>& values, bool normal)
{
    for (int size = 3; size <= 4; ++size) {
        glEnableClientState(GL_COLOR_ARRAY);
        glColorPointer(size, type, 0, values.data());
        glArrayElement(0);
        glDisableClientState(GL_COLOR_ARRAY);
        const std::vector<double> found = state_of(GL_CURRENT_COLOR);
        bool right = true;
        for (int component = 0; component < 4; ++component) {
            const double wanted = component < size ? normalized(name, component) : 1.0;
            right = right && std::fabs(found[(size_t)component] - wanted) < 0.005;
        }
        check(right, std::string("colours of ") + std::to_string(size) + " " + name);
    }
    if (normal) {
        glEnableClientState(GL_NORMAL_ARRAY);
        glNormalPointer(type, 0, values.data());
        glArrayElement(0);
        glDisableClientState(GL_NORMAL_ARRAY);
        const std::vector<double> found = state_of(GL_CURRENT_NORMAL);
        check(std::fabs(found[0] - 1.0) < 0.005 && std::fabs(found[1] + 1.0) < 0.005 &&
                std::fabs(found[2] - 0.5) < 0.005,
            std::string("normals of ") + name);
    }
}

SXGL_CASE("vertex arrays", every_type_of_every_array)
{
    Context context(16, 16);
    integer_pixels();
    check_coordinates<GLshort>(context, GL_SHORT, "s");
    check_coordinates<GLint>(context, GL_INT, "i");
    check_coordinates<GLfloat>(context, GL_FLOAT, "f");
    check_coordinates<GLdouble>(context, GL_DOUBLE, "d");
    check_attributes<GLbyte>(GL_BYTE, "b", {127, -128, 63, 0}, true);
    check_attributes<GLshort>(GL_SHORT, "s", {32767, -32768, 16383, 0}, true);
    check_attributes<GLint>(GL_INT, "i", {INT32_MAX, INT32_MIN, 1073741823, 0}, true);
    check_attributes<GLfloat>(GL_FLOAT, "f", {1, -1, 0.5f, 0.25f}, true);
    check_attributes<GLdouble>(GL_DOUBLE, "d", {1, -1, 0.5, 0.25}, true);
    check_attributes<GLubyte>(GL_UNSIGNED_BYTE, "ub", {255, 0, 127, 51}, false);
    check_attributes<GLushort>(GL_UNSIGNED_SHORT, "us", {65535, 0, 32767, 13107}, false);
    check_attributes<GLuint>(GL_UNSIGNED_INT, "ui", {UINT32_MAX, 0, 2147483647, 858993459}, false);
    const GLubyte small[] = {3, 9};
    glEnableClientState(GL_INDEX_ARRAY);
    glIndexPointer(GL_UNSIGNED_BYTE, 0, small);
    glArrayElement(1);
    check(integer(GL_CURRENT_INDEX) == 9, "colour indexes");
    GLvoid* pointer = nullptr;
    glGetPointerv(GL_INDEX_ARRAY_POINTER, &pointer);
    check(pointer == small && glGetError() == GL_NO_ERROR, "glGetPointerv");
    glGetPointerv(GL_VERTEX_ARRAY, &pointer);
    check(glGetError() == GL_INVALID_ENUM && pointer == small, "glGetPointerv of another name");
}

SXGL_CASE("vertex arrays", pointer_errors)
{
    Context context(16, 16);
    const struct {
        void (*call)();
        GLenum error;
        const char* what;
    } wrong[] = {
        {[] { glVertexPointer(1, GL_FLOAT, 0, nullptr); }, GL_INVALID_VALUE, "one coordinate"},
        {[] { glVertexPointer(5, GL_FLOAT, 0, nullptr); }, GL_INVALID_VALUE, "five coordinates"},
        {[] { glVertexPointer(2, GL_BYTE, 0, nullptr); }, GL_INVALID_ENUM, "byte vertices"},
        {[] { glVertexPointer(2, GL_FLOAT, -1, nullptr); }, GL_INVALID_VALUE, "negative stride"},
        {[] { glVertexPointer(2, GL_BITMAP, 0, nullptr); }, GL_INVALID_ENUM, "a type far from the others"},
        {[] { glVertexPointer(2, GL_2_BYTES, 0, nullptr); }, GL_INVALID_ENUM, "a list name type"},
        {[] { glVertexPointer(2, 0, 0, nullptr); }, GL_INVALID_ENUM, "type 0"},
        {[] { glColorPointer(2, GL_FLOAT, 0, nullptr); }, GL_INVALID_VALUE, "two colours"},
        {[] { glNormalPointer(GL_UNSIGNED_BYTE, 0, nullptr); }, GL_INVALID_ENUM, "unsigned normals"},
        {[] { glTexCoordPointer(0, GL_FLOAT, 0, nullptr); }, GL_INVALID_VALUE, "no coordinates"},
        {[] { glTexCoordPointer(2, GL_UNSIGNED_SHORT, 0, nullptr); }, GL_INVALID_ENUM, "unsigned coordinates"},
        {[] { glIndexPointer(GL_BYTE, 0, nullptr); }, GL_INVALID_ENUM, "signed byte indexes"},
        {[] { glInterleavedArrays(GL_T4F_C4F_N3F_V4F + 1, 0, nullptr); }, GL_INVALID_ENUM, "interleaved format"},
        {[] { glInterleavedArrays(GL_V2F, -1, nullptr); }, GL_INVALID_VALUE, "interleaved stride"},
    };
    for (const auto& entry : wrong) {
        entry.call();
        check(glGetError() == entry.error, entry.what);
    }
    check(!glIsEnabled(GL_VERTEX_ARRAY), "a refused interleaved format changes nothing");
}

SXGL_CASE("vertex arrays", every_interleaved_format)
{
    // Components of T, C, N and V per format, from table 2.5; a colour of -4
    // is four bytes.
    const int formats[14][4] = {{0, 0, 0, 2}, {0, 0, 0, 3}, {0, -4, 0, 2}, {0, -4, 0, 3}, {0, 3, 0, 3}, {0, 0, 3, 3},
        {0, 4, 3, 3}, {2, 0, 0, 3}, {4, 0, 0, 4}, {2, -4, 0, 3}, {2, 3, 0, 3}, {2, 0, 3, 3}, {2, 4, 3, 3},
        {4, 4, 3, 4}};
    for (int format = 0; format < 14; ++format) {
        for (int padded = 0; padded < 2; ++padded) {
            Context context(16, 16);
            integer_pixels();
            glClear(GL_COLOR_BUFFER_BIT);
            const int* parts = formats[format];
            std::vector<float> element;
            for (int index = 0; index < parts[0]; ++index) {
                element.push_back((float)(index + 2));
            }
            if (parts[1] < 0) {
                const GLubyte bytes[4] = {255, 0, 255, 255};
                float packed;
                std::memcpy(&packed, bytes, 4);
                element.push_back(packed);
            } else if (parts[1] > 0) {
                const float colour[4] = {1, 0, 1, 1};
                element.insert(element.end(), colour, colour + parts[1]);
            }
            if (parts[2] != 0) {
                element.insert(element.end(), {0.5f, 0.25f, 0.75f});
            }
            const float position[4] = {3, 5, 0, 1};
            element.insert(element.end(), position, position + parts[3]);
            std::vector<float> data = element;
            data.resize(element.size() + (padded ? 3 : 0), -9.0f);
            data.insert(data.end(), element.begin(), element.end());
            glEnableClientState(GL_INDEX_ARRAY);
            glInterleavedArrays((GLenum)(GL_V2F + format),
                padded ? (GLsizei)((element.size() + 3) * sizeof(float)) : 0, data.data());
            bool right = glIsEnabled(GL_VERTEX_ARRAY) && !glIsEnabled(GL_INDEX_ARRAY) &&
                (glIsEnabled(GL_COLOR_ARRAY) != 0) == (parts[1] != 0) &&
                (glIsEnabled(GL_NORMAL_ARRAY) != 0) == (parts[2] != 0) &&
                (glIsEnabled(GL_TEXTURE_COORD_ARRAY) != 0) == (parts[0] != 0);
            glBegin(GL_POINTS);
            glArrayElement(1);
            glEnd();
            right = right && pixel(context, 3, 10) == (parts[1] != 0 ? 0xff00ffu : 0xffffffu) &&
                lit_pixels(context) == 1;
            if (parts[2] != 0) {
                right = right && state_of(GL_CURRENT_NORMAL)[2] == 0.75;
            }
            for (int index = 0; index < parts[0]; ++index) {
                right = right && state_of(GL_CURRENT_TEXTURE_COORDS)[(size_t)index] == index + 2;
            }
            check(right && glGetError() == GL_NO_ERROR,
                "format " + std::to_string(format) + (padded ? " with a stride" : ""));
        }
    }
}

SXGL_CASE("vertex arrays", array_element_is_recorded_as_its_commands)
{
    Context context(16, 16);
    integer_pixels();
    glClear(GL_COLOR_BUFFER_BIT);
    GLint positions[] = {1, 1, 3, 5};
    GLubyte colours[] = {0, 0, 0, 255, 0, 255};
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glVertexPointer(2, GL_INT, 0, positions);
    glColorPointer(3, GL_UNSIGNED_BYTE, 0, colours);
    glNewList(1, GL_COMPILE);
    glBegin(GL_POINTS);
    glArrayElement(1);
    glEnd();
    glEndList();
    check(lit_pixels(context) == 0, "recorded");
    positions[2] = 9;
    colours[3] = 0;
    glCallList(1);
    check(pixel(context, 3, 10) == 0xff00ffu && lit_pixels(context) == 1, "with the values of that moment");
    glArrayElement(0);
    check(glGetError() == GL_INVALID_OPERATION, "its vertex outside glBegin is reported, as glVertex");
    glDisableClientState(GL_VERTEX_ARRAY);
    glArrayElement(0);
    check(glGetError() == GL_NO_ERROR && state_of(GL_CURRENT_COLOR)[0] == 0.0, "without a vertex array, attributes only");
}

// The variants that convert and call another function.
SXGL_CASE("state setting variants", each_sets_the_state_and_records)
{
    Context context(16, 16);
    static const GLdouble matrix[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 5, 6, 7, 1};
    static const GLint half[4] = {INT32_MAX, 0, 0, INT32_MAX};
    static const GLint linear[1] = {GL_LINEAR};
    static const GLint replace[1] = {GL_REPLACE};
    static const GLfloat nearest[1] = {GL_NEAREST};
    static const GLfloat decal[1] = {GL_DECAL};
    static const GLfloat colour[4] = {0.5f, 2.0f, -1.0f, 1.0f};
    glBindTexture(GL_TEXTURE_2D, 1);
    const struct {
        const char* name;
        void (*call)();
        std::vector<double> (*probe)();
        std::vector<double> wanted;
    } entries[] = {
        {"glLoadMatrixd", [] { glLoadMatrixd(matrix); }, [] { return state_of(GL_MODELVIEW_MATRIX); },
            std::vector<double>(matrix, matrix + 16)},
        {"glMultMatrixd", [] { glMultMatrixd(matrix); }, [] { return state_of(GL_MODELVIEW_MATRIX); },
            {4, 0, 0, 0, 0, 4, 0, 0, 0, 0, 4, 0, 15, 18, 21, 1}},
        {"glTranslated", [] { glTranslated(1, 0, 0); }, [] { return state_of(GL_MODELVIEW_MATRIX); },
            {4, 0, 0, 0, 0, 4, 0, 0, 0, 0, 4, 0, 19, 18, 21, 1}},
        {"glScaled", [] { glScaled(0.5, 1, 2); }, [] { return state_of(GL_MODELVIEW_MATRIX); },
            {2, 0, 0, 0, 0, 4, 0, 0, 0, 0, 8, 0, 19, 18, 21, 1}},
        {"glRotated", [] { glRotated(180, 0, 0, 1); }, [] { return state_of(GL_MODELVIEW_MATRIX); },
            {-2, 0, 0, 0, 0, -4, 0, 0, 0, 0, 8, 0, 19, 18, 21, 1}},
        {"glFogiv colour", [] { glFogiv(GL_FOG_COLOR, half); }, [] { return state_of(GL_FOG_COLOR); }, {1, 0, 0, 1}},
        {"glFogiv mode", [] { glFogiv(GL_FOG_MODE, linear); }, [] { return state_of(GL_FOG_MODE); }, {GL_LINEAR}},
        {"glFogf index", [] { glFogf(GL_FOG_INDEX, 3.0f); }, [] { return state_of(GL_FOG_INDEX); }, {3}},
        {"glTexParameterf", [] { glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP); },
            [] { GLint v = -1; glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &v); return std::vector<double>{(double)v}; },
            {GL_CLAMP}},
        {"glTexParameterfv", [] { glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, nearest); },
            [] { GLfloat v = -1; glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &v); return std::vector<double>{v}; },
            {GL_NEAREST}},
        {"glTexParameteriv", [] { glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear); },
            [] { GLint v = -1; glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &v); return std::vector<double>{(double)v}; },
            {GL_LINEAR}},
        {"glTexEnvf", [] { glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL); },
            [] { GLint v = -1; glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &v); return std::vector<double>{(double)v}; },
            {GL_DECAL}},
        {"glTexEnviv", [] { glTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, replace); },
            [] { GLfloat v = -1; glGetTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &v); return std::vector<double>{v}; },
            {GL_REPLACE}},
        {"glTexEnvfv", [] { glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, decal); },
            [] { GLfloat v = -1; glGetTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &v); return std::vector<double>{v}; },
            {GL_DECAL}},
        {"glTexEnviv colour", [] { glTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, half); },
            [] { GLfloat v[4] = {}; glGetTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, v); return std::vector<double>(v, v + 4); },
            {1, 0, 0, 1}},
        {"glTexEnvfv colour", [] { glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, colour); },
            [] { GLfloat v[4] = {}; glGetTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, v); return std::vector<double>(v, v + 4); },
            {0.5, 1, 0, 1}},
    };
    for (const auto& entry : entries) {
        const std::vector<double> before = entry.probe();
        glNewList(1, GL_COMPILE);
        entry.call();
        glEndList();
        const bool recorded = entry.probe() == before;
        glCallList(1);
        const std::vector<double> found = entry.probe();
        bool right = recorded && found != before;
        for (size_t index = 0; index < entry.wanted.size(); ++index) {
            right = right && std::fabs(found[index] - entry.wanted[index]) < 1e-4;
        }
        check(right && glGetError() == GL_NO_ERROR, entry.name);
    }
    GLint integers[4] = {};
    glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, integers);
    check(integers[1] == INT32_MAX, "the environment colour maps to integers");
    glPushAttrib(GL_TEXTURE_BIT);
    glTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, half);
    glPopAttrib();
    GLfloat back[4] = {};
    glGetTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, back);
    check(back[0] == 0.5f, "and is in GL_TEXTURE_BIT");
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 1e30f);
    check(glGetError() == GL_INVALID_ENUM, "a float that is no token");
    glFogf(GL_FOG_MODE, -1e30f);
    check(glGetError() == GL_INVALID_ENUM, "nor a fog mode");
    glGetTexParameteriv(GL_TEXTURE_2D, GL_SCISSOR_BOX, integers);
    check(glGetError() == GL_INVALID_ENUM, "an unknown texture parameter");
    glGetTexEnviv(GL_TEXTURE_ENV, GL_SCISSOR_BOX, integers);
    check(glGetError() == GL_INVALID_ENUM, "an unknown environment parameter");
}

SXGL_CASE("state queries", texture_names_and_implementation_values)
{
    Context context(16, 16);
    GLuint name = 0;
    glGenTextures(1, &name);
    check(!glIsTexture(name) && !glIsTexture(0), "a generated name is not a texture yet");
    glBindTexture(GL_TEXTURE_2D, name);
    check(glIsTexture(name), "bound, it is");
    glDeleteTextures(1, &name);
    check(!glIsTexture(name), "deleted, it is not");
    check(integer(GL_RED_BITS) == 8 && integer(GL_ALPHA_BITS) == 0 && integer(GL_DEPTH_BITS) == 24 &&
            integer(GL_RGBA_MODE) == 1 && integer(GL_INDEX_MODE) == 0 && integer(GL_STEREO) == 0 &&
            integer(GL_AUX_BUFFERS) == 0 && integer(GL_ACCUM_RED_BITS) == 0,
        "the pixel format");
    GLint dims[2] = {};
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, dims);
    glViewport(0, 0, dims[0] + 1, dims[1] + 1);
    GLint viewport[4] = {};
    glGetIntegerv(GL_VIEWPORT, viewport);
    check(viewport[2] == dims[0] && viewport[3] == dims[1], "a larger viewport clamps");
    glIndexi(4);
    glViewport(0, 0, 16, 16);
    glRasterPos2i(0, 0);
    glIndexi(5);
    check(integer(GL_CURRENT_RASTER_INDEX) == 4, "the raster position takes the index");
}

// One pixel per unit, the origin at the bottom left.
void unit_pixels()
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, 16, 0, 16, -16, 16);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

void clip(GLenum plane, double a, double b, double c, double d)
{
    const GLdouble equation[4] = {a, b, c, d};
    glClipPlane(plane, equation);
    glEnable(plane);
}

SXGL_CASE("clip planes", every_plane_cuts_filled_polygons)
{
    Context context(16, 16);
    unit_pixels();
    check(integer(GL_MAX_CLIP_PLANES) >= 6, "at least six");
    for (GLenum plane = GL_CLIP_PLANE0; plane < GL_CLIP_PLANE0 + 6; ++plane) {
        for (GLenum mode : {GL_QUADS, GL_POLYGON, GL_TRIANGLE_FAN, GL_QUAD_STRIP, GL_TRIANGLE_STRIP}) {
            const bool strip = mode == GL_QUAD_STRIP || mode == GL_TRIANGLE_STRIP;
            glClear(GL_COLOR_BUFFER_BIT);
            clip(plane, 1, 0, 0, -5);
            glBegin(mode);
            glVertex2i(0, 0);
            glVertex2i(16, 0);
            glVertex2i(strip ? 0 : 16, 16);
            glVertex2i(strip ? 16 : 0, 16);
            glEnd();
            check(lit_pixels(context) == 11 * 16 && pixel(context, 4, 8) == 0 && pixel(context, 5, 8) == 0xffffffu,
                "plane " + std::to_string(plane - GL_CLIP_PLANE0) + ", mode " + std::to_string(mode));
        }
        glDisable(plane);
        glClear(GL_COLOR_BUFFER_BIT);
        glRecti(0, 0, 16, 16);
        check(lit_pixels(context) == 256, "disabled, it cuts nothing");
    }
}

SXGL_CASE("clip planes", planes_intersect)
{
    Context context(16, 16);
    unit_pixels();
    clip(GL_CLIP_PLANE0, 1, 0, 0, -2);
    clip(GL_CLIP_PLANE1, -1, 0, 0, 9);
    clip(GL_CLIP_PLANE2, 0, 1, 0, -3);
    clip(GL_CLIP_PLANE3, 0, -1, 0, 12);
    clip(GL_CLIP_PLANE4, 1, 1, 0, 0);
    clip(GL_CLIP_PLANE5, 0, 0, 0, 0);
    glRecti(-100, -100, 100, 100);
    check(lit_pixels(context) == 7 * 9 && pixel(context, 2, 12) == 0xffffffu && pixel(context, 8, 4) == 0xffffffu,
        "a box, beyond the frustum too");
    // Blending once per pixel: the pieces neither overlap nor leave gaps.
    glClear(GL_COLOR_BUFFER_BIT);
    clip(GL_CLIP_PLANE4, 1, 2, 0, -20);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glColor3ub(100, 0, 0);
    glRecti(-100, -100, 100, 100);
    bool once = true;
    for (uint32_t value : context.pixels) {
        once = once && ((value & 0xffffffu) == 0 || (value & 0xffffffu) == 0x640000u);
    }
    check(once && lit_pixels(context) > 20, "each pixel drawn once");
    glClear(GL_COLOR_BUFFER_BIT);
    clip(GL_CLIP_PLANE5, 0, 0, 0, -1);
    glRecti(0, 0, 16, 16);
    check(lit_pixels(context) == 0, "a plane nothing is inside of");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("clip planes", the_modelview_transforms_the_equation_when_set)
{
    Context context(16, 16);
    unit_pixels();
    glTranslatef(4, 0, 0);
    glScalef(2, 1, 1);
    clip(GL_CLIP_PLANE0, 1, 0, 0, -2);
    GLdouble found[4] = {};
    glGetClipPlane(GL_CLIP_PLANE0, found);
    check(found[0] == 0.5 && found[1] == 0.0 && found[2] == 0.0 && found[3] == -4.0, "kept in eye coordinates");
    glLoadIdentity();
    glRecti(0, 0, 16, 16);
    check(lit_pixels(context) == 8 * 16 && pixel(context, 8, 8) == 0xffffffu && pixel(context, 7, 8) == 0,
        "a later modelview does not move it");
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glTranslatef(2, 0, 0);
    glRecti(-2, 0, 14, 16);
    check(pixel(context, 10, 8) == 0xffffffu && pixel(context, 9, 8) == 0, "the projection moves the eye's plane");
    glMatrixMode(GL_MODELVIEW);
    glLoadMatrixd(std::vector<double>(16, 0.0).data());
    clip(GL_CLIP_PLANE0, 9, 9, 9, 9);
    glGetClipPlane(GL_CLIP_PLANE0, found);
    check(found[0] == 0.5 && glGetError() == GL_NO_ERROR, "a singular modelview leaves it as it was");
}

SXGL_CASE("clip planes", attributes_interpolate_to_the_cut)
{
    Context context(16, 16);
    unit_pixels();
    const auto ramp = [] {
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glColor3f(0, 0, 0);
        glVertex2i(0, 0);
        glColor3f(1, 1, 1);
        glVertex2i(16, 0);
        glVertex2i(16, 16);
        glColor3f(0, 0, 0);
        glVertex2i(0, 16);
        glEnd();
    };
    ramp();
    const std::vector<uint32_t> whole = context.pixels;
    clip(GL_CLIP_PLANE2, 1, 0.5, 0, -8);
    ramp();
    bool same = true;
    int kept = 0;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const double distance = x + 0.5 + 0.5 * (15.5 - y) - 8;
            const size_t at = (size_t)(y * 16 + x);
            if (distance > 0.1) {
                same = same && std::abs((int)(context.pixels[at] & 255u) - (int)(whole[at] & 255u)) <= 1;
                kept += 1;
            } else if (distance < -0.1) {
                same = same && (context.pixels[at] & 0xffffffu) == 0;
            }
        }
    }
    check(same && kept > 100, "smooth colour, as without the cut");
    glShadeModel(GL_FLAT);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    glColor3ub(255, 0, 0);
    glVertex2i(0, 0);
    glVertex2i(32, 0);
    glColor3ub(0, 255, 0);
    glVertex2i(0, 32);
    glEnd();
    bool flat = lit_pixels(context) > 50;
    for (uint32_t value : context.pixels) {
        flat = flat && ((value & 0xffffffu) == 0 || (value & 0xffffffu) == 0x00ff00u);
    }
    check(flat, "flat colour, from a vertex cut away");
}

SXGL_CASE("clip planes", two_sided_lighting_and_culling_after_the_cut)
{
    Context context(16, 16);
    const GLfloat red[4] = {1, 0, 0, 1};
    const GLfloat green[4] = {0, 1, 0, 1};
    unit_pixels();
    clip(GL_CLIP_PLANE0, 1, 0, 0, -8);
    glEnable(GL_LIGHTING);
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1);
    glMaterialfv(GL_FRONT, GL_EMISSION, red);
    glMaterialfv(GL_BACK, GL_EMISSION, green);
    glRecti(0, 0, 16, 16);
    const uint32_t front = pixel(context, 12, 8);
    glRecti(16, 0, 0, 16);
    const uint32_t back = pixel(context, 12, 8);
    check((front >> 16) == 255 && (front & 0xff00u) < 0xff00u && (back & 0xff00u) == 0xff00u && pixel(context, 4, 8) == 0,
        "the face shown lights what is left");
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_CULL_FACE);
    glRecti(16, 0, 0, 16);
    check(lit_pixels(context) == 0, "back faces stay culled");
    glRecti(0, 0, 16, 16);
    check(lit_pixels(context) == 128, "front faces stay");
}

SXGL_CASE("clip planes", points_lines_and_the_raster_position)
{
    Context context(16, 16);
    unit_pixels();
    clip(GL_CLIP_PLANE5, 1, 0, 0, -8);
    glBegin(GL_POINTS);
    glVertex2f(7.5f, 3.5f);
    glVertex2f(8.5f, 3.5f);
    glEnd();
    check(lit_pixels(context) == 1 && pixel(context, 8, 12) == 0xffffffu, "points");
    glClear(GL_COLOR_BUFFER_BIT);
    glPointSize(5.0f);
    glBegin(GL_POINTS);
    glVertex2f(8.5f, 8.5f);
    glEnd();
    check(lit_pixels(context) == 25, "a point is in or out by its centre");
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_LINES);
    glVertex2f(0.0f, 5.5f);
    glVertex2f(16.0f, 5.5f);
    glVertex2f(16.0f, 7.5f);
    glVertex2f(0.0f, 7.5f);
    glVertex2f(0.0f, 9.5f);
    glVertex2f(7.0f, 9.5f);
    glEnd();
    bool cut = true;
    for (int x = 0; x < 16; ++x) {
        // The pixel the cut falls on may go either way, and a segment does
        // not draw the diamond it ends in (section 3.4.1): column 15.
        cut = cut && (x == 8 || x == 7 || x == 15 || (pixel(context, x, 10) != 0) == (x > 8)) &&
            (x == 8 || x == 7 || (pixel(context, x, 8) != 0) == (x > 8)) && pixel(context, x, 6) == 0;
    }
    check(cut, "lines, in both directions, and one all outside");
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_LINE_LOOP);
    glVertex2f(2.5f, 2.5f);
    glVertex2f(13.5f, 2.5f);
    glVertex2f(13.5f, 13.5f);
    glVertex2f(2.5f, 13.5f);
    glEnd();
    check(pixel(context, 13, 8) != 0 && pixel(context, 2, 8) == 0 && pixel(context, 11, 2) != 0, "a loop");
    GLboolean valid = GL_TRUE;
    glRasterPos2i(4, 4);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(!valid, "a raster position outside is not valid");
    glRasterPos2i(12, 4);
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    check(valid, "one inside is");
}

SXGL_CASE("clip planes", in_perspective)
{
    Context context(16, 16);
    glMatrixMode(GL_PROJECTION);
    glFrustum(-1, 1, -1, 1, 1, 100);
    glMatrixMode(GL_MODELVIEW);
    // Everything nearer than 4 goes: a floor seen from height 1 starts there.
    clip(GL_CLIP_PLANE1, 0, 0, -1, -4);
    glBegin(GL_QUADS);
    glVertex3i(-50, -1, 10);
    glVertex3i(50, -1, 10);
    glVertex3i(50, -1, -90);
    glVertex3i(-50, -1, -90);
    glEnd();
    // At depth 4 the floor is at y = -1/4: window y 6, row 9 from the top.
    check(pixel(context, 8, 9) == 0xffffffu && pixel(context, 8, 10) == 0 && pixel(context, 8, 15) == 0,
        "a polygon that passes behind the eye");
}

SXGL_CASE("clip planes", state_errors_lists_and_attributes)
{
    Context context(16, 16);
    const GLdouble equation[4] = {1, 2, 3, 4};
    GLdouble found[4] = {9, 9, 9, 9};
    glGetClipPlane(GL_CLIP_PLANE5, found);
    check(found[0] == 0 && found[3] == 0 && !glIsEnabled(GL_CLIP_PLANE5), "initially zero and disabled");
    glClipPlane(GL_CLIP_PLANE0 + 6, equation);
    check(glGetError() == GL_INVALID_ENUM, "a plane past the last");
    glClipPlane(GL_CLIP_PLANE0 - 1, equation);
    check(glGetError() == GL_INVALID_ENUM, "one before the first");
    glGetClipPlane(GL_CLIP_PLANE0 + 6, found);
    check(glGetError() == GL_INVALID_ENUM, "glGetClipPlane of one");
    glEnable(GL_CLIP_PLANE0 + 6);
    check(glGetError() == GL_INVALID_ENUM, "enabling one");
    glBegin(GL_POINTS);
    glClipPlane(GL_CLIP_PLANE0, equation);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "inside glBegin");
    glNewList(1, GL_COMPILE);
    glClipPlane(GL_CLIP_PLANE3, equation);
    glEndList();
    glGetClipPlane(GL_CLIP_PLANE3, found);
    check(found[0] == 0, "recorded");
    glCallList(1);
    glGetClipPlane(GL_CLIP_PLANE3, found);
    check(found[0] == 1 && found[1] == 2 && found[2] == 3 && found[3] == 4, "run from the list");
    glPushAttrib(GL_TRANSFORM_BIT);
    clip(GL_CLIP_PLANE3, 5, 6, 7, 8);
    glPopAttrib();
    glGetClipPlane(GL_CLIP_PLANE3, found);
    check(found[0] == 1 && !glIsEnabled(GL_CLIP_PLANE3), "GL_TRANSFORM_BIT holds equations and enables");
    glPushAttrib(GL_ENABLE_BIT);
    clip(GL_CLIP_PLANE3, 5, 6, 7, 8);
    glPopAttrib();
    glGetClipPlane(GL_CLIP_PLANE3, found);
    check(found[0] == 5 && !glIsEnabled(GL_CLIP_PLANE3), "GL_ENABLE_BIT only the enables");
}

// A floor at height -1 seen from the origin, 64 by 64 pixels, with a focal
// length of 1: the pixel (x, y) below the horizon sees depth d = 1 / -ndc_y,
// and the point ndc_x * d on it. `attribute` runs from 0 at depth `first` to 1
// at `last`, the red across from x = -`half` to `half`.
void perspective_floor(float first, float last, float half)
{
    glBegin(GL_QUADS);
    glColor3f(0, 0, 0);
    glVertex3f(-half, -1, -first);
    glColor3f(1, 0, 0);
    glVertex3f(half, -1, -first);
    glColor3f(1, 1, 0);
    glVertex3f(half, -1, -last);
    glColor3f(0, 1, 0);
    glVertex3f(-half, -1, -last);
    glEnd();
}

void perspective_view()
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1, 1, -1, 1, 1, 100);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

int worst_floor_error(const Context& context, float first, float last, float half, int* covered)
{
    int worst = 0;
    *covered = 0;
    for (int y = 33; y < 64; ++y) {
        const double depth = 1.0 / ((y + 0.5) / 32.0 - 1.0);
        for (int x = 0; x < 64; ++x) {
            const double across = ((x + 0.5) / 32.0 - 1.0) * depth;
            // Away from the polygon's own edges.
            if (depth < first * 1.05 || depth > last * 0.95 || std::fabs(across) > half * 0.95) {
                continue;
            }
            const uint32_t value = pixel(context, x, y);
            const double red = (across + half) / (2.0 * half) * 255.0;
            const double green = (depth - first) / (last - first) * 255.0;
            worst = std::max(worst, (int)std::fabs((double)(value >> 16) - red));
            worst = std::max(worst, (int)std::fabs((double)((value >> 8) & 255u) - green));
            *covered += 1;
        }
    }
    return worst;
}

SXGL_CASE("perspective", colour_interpolates_with_perspective)
{
    Context context(64, 64);
    int covered = 0;
    perspective_view();
    perspective_floor(1.0f, 20.0f, 10.0f);
    int worst = worst_floor_error(context, 1.0f, 20.0f, 10.0f, &covered);
    check(covered > 1000 && worst <= 4, "a floor that crosses the sides of the frustum (worst " + std::to_string(worst) + ")");
    glClear(GL_COLOR_BUFFER_BIT);
    perspective_floor(2.0f, 20.0f, 1.8f);
    worst = worst_floor_error(context, 2.0f, 20.0f, 1.8f, &covered);
    check(covered > 100 && worst <= 4, "one inside it (worst " + std::to_string(worst) + ")");
    // The polygon is the same one whatever the frustum cuts off it: it starts
    // behind the eye.
    glClear(GL_COLOR_BUFFER_BIT);
    perspective_floor(-30.0f, 60.0f, 80.0f);
    worst = worst_floor_error(context, -30.0f, 60.0f, 80.0f, &covered);
    check(covered > 1000 && worst <= 4, "one from behind the eye (worst " + std::to_string(worst) + ")");
    // Wound and started otherwise, the same.
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    for (int triangle = 0; triangle < 2; ++triangle) {
        for (int corner = 0; corner < 3; ++corner) {
            const int which = triangle == 0 ? corner : (corner + 2) % 4;
            const bool right = which == 1 || which == 2;
            const bool far_side = which >= 2;
            glColor3f(right ? 1.0f : 0.0f, far_side ? 1.0f : 0.0f, 0.0f);
            glVertex3f(right ? 10.0f : -10.0f, -1.0f, far_side ? -20.0f : -1.0f);
        }
    }
    glEnd();
    worst = worst_floor_error(context, 1.0f, 20.0f, 10.0f, &covered);
    check(covered > 1000 && worst <= 4, "two triangles (worst " + std::to_string(worst) + ")");
}

SXGL_CASE("perspective", textures_blending_and_masks_take_the_same_colour)
{
    Context context(64, 64);
    const GLubyte white[4] = {255, 255, 255, 255};
    int covered = 0;
    perspective_view();
    glBindTexture(GL_TEXTURE_2D, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D);
    // A q on the texture coordinates is not the colour's divisor.
    glTexCoord4f(0, 0, 0, 5);
    perspective_floor(1.0f, 20.0f, 10.0f);
    int worst = worst_floor_error(context, 1.0f, 20.0f, 10.0f, &covered);
    check(worst <= 4, "modulated, with q (worst " + std::to_string(worst) + ")");
    glDisable(GL_TEXTURE_2D);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    perspective_floor(1.0f, 20.0f, 10.0f);
    worst = worst_floor_error(context, 1.0f, 20.0f, 10.0f, &covered);
    check(worst <= 4, "added to black (worst " + std::to_string(worst) + ")");
    bool black = true;
    for (int x = 0; x < 64; ++x) {
        black = black && pixel(context, x, 10) == 0;
    }
    check(black, "nothing above the horizon");
}

SXGL_CASE("perspective", fog_interpolates_with_perspective)
{
    Context context(64, 64);
    const GLfloat black[4] = {0, 0, 0, 1};
    perspective_view();
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 0.0f);
    glFogf(GL_FOG_END, 40.0f);
    glFogfv(GL_FOG_COLOR, black);
    glBegin(GL_QUADS);
    glColor3f(1, 1, 1);
    glVertex3f(-30, -1, -1);
    glVertex3f(30, -1, -1);
    glVertex3f(30, -1, -39);
    glVertex3f(-30, -1, -39);
    glEnd();
    int worst = 0;
    for (int y = 34; y < 62; ++y) {
        const double depth = 1.0 / ((y + 0.5) / 32.0 - 1.0);
        for (int x = 0; x < 64; ++x) {
            const double wanted = (1.0 - depth / 40.0) * 255.0;
            worst = std::max(worst, (int)std::fabs((double)(pixel(context, x, y) & 255u) - wanted));
        }
    }
    check(worst <= 4, "linear fog over a floor (worst " + std::to_string(worst) + ")");
}

SXGL_CASE("perspective", lines_interpolate_with_perspective)
{
    Context context(64, 64);
    perspective_view();
    for (int reversed = 0; reversed < 2; ++reversed) {
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_LINES);
        if (reversed) {
            glColor3f(1, 1, 1);
            glVertex3f(0.5f, -1, -50);
        }
        glColor3f(0, 0, 0);
        glVertex3f(0.5f, -1, 10);
        if (!reversed) {
            glColor3f(1, 1, 1);
            glVertex3f(0.5f, -1, -50);
        }
        glEnd();
        int worst = 0;
        int covered = 0;
        for (int y = 35; y < 63; ++y) {
            const double depth = 1.0 / ((y + 0.5) / 32.0 - 1.0);
            for (int x = 30; x < 50; ++x) {
                const uint32_t value = pixel(context, x, y);
                if (value != 0) {
                    worst = std::max(worst, (int)std::fabs((double)(value & 255u) - (depth + 10.0) / 60.0 * 255.0));
                    covered += 1;
                }
            }
        }
        // The line's window y is a pixel coarse: far away, half a pixel is a
        // good part of the depth.
        check(covered >= 26 && worst <= 12, std::string(reversed ? "towards" : "away from") + " the eye (worst " +
                std::to_string(worst) + ")");
    }
}

SXGL_CASE("perspective", an_orthographic_ramp_is_linear)
{
    Context context(64, 64);
    glBegin(GL_QUADS);
    glColor3f(0, 0, 0);
    glVertex2f(-1, -1);
    glColor3f(1, 1, 1);
    glVertex2f(1, -1);
    glVertex2f(1, 1);
    glColor3f(0, 0, 0);
    glVertex2f(-1, 1);
    glEnd();
    int worst = 0;
    for (int x = 0; x < 64; ++x) {
        worst = std::max(worst, (int)std::fabs((double)(pixel(context, x, 20) & 255u) - (x + 0.5) / 64.0 * 255.0));
    }
    check(worst <= 1, "across the window (worst " + std::to_string(worst) + ")");
}

// ---- Textures (sections 3.8 and 6.1.4) ----

// Level 0 of the bound texture as one texel, and filters that need no more.
void one_texel(GLint internal_format, int r, int g, int b, int a)
{
    const unsigned char texel[4] = {(unsigned char)r, (unsigned char)g, (unsigned char)b, (unsigned char)a};
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

GLint level_parameter(GLenum target, GLint level, GLenum name)
{
    GLint value = -77;
    glGetTexLevelParameteriv(target, level, name, &value);
    return value;
}

SXGL_CASE("textures", environments_follow_the_base_format)
{
    Context context(16, 16);
    const double f[4] = {200 / 255.0, 100 / 255.0, 40 / 255.0, 160 / 255.0};
    const double t[4] = {80 / 255.0, 180 / 255.0, 220 / 255.0, 120 / 255.0};
    const GLfloat constant[4] = {0.1f, 0.9f, 0.5f, 0.25f};
    const GLenum bases[] = {GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_INTENSITY, GL_RGB, GL_RGBA};
    const char* names[] = {"alpha", "luminance", "luminance alpha", "intensity", "RGB", "RGBA"};
    const GLenum modes[] = {GL_REPLACE, GL_MODULATE, GL_BLEND, GL_DECAL};
    const char* mode_names[] = {"replace", "modulate", "blend", "decal"};
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, constant);
    for (int base = 0; base < 6; ++base) {
        for (int mode = 0; mode < 4; ++mode) {
            if (modes[mode] == GL_DECAL && base < 4) {
                continue; // undefined
            }
            const bool has_rgb = base != 0;
            const bool has_alpha = base == 0 || base == 2 || base == 3 || base == 5;
            const bool grey = base >= 1 && base <= 3;
            double want[4];
            for (int c = 0; c < 4; ++c) {
                const double texel = c < 3 ? (grey ? t[0] : t[c]) : (base == 3 ? t[0] : t[3]);
                const bool has = c < 3 ? has_rgb : has_alpha;
                want[c] = f[c];
                if (!has) {
                    continue;
                }
                switch (modes[mode]) {
                case GL_REPLACE: want[c] = texel; break;
                case GL_MODULATE: want[c] = f[c] * texel; break;
                case GL_BLEND:
                    want[c] = c < 3 || base == 3 ? f[c] * (1 - texel) + constant[c] * texel : f[c] * texel;
                    break;
                default: want[c] = c == 3 ? f[3] : base == 4 ? texel : f[c] * (1 - t[3]) + texel * t[3]; break;
                }
            }
            one_texel((GLint)bases[base], 80, 180, 220, 120);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)modes[mode]);
            glColor4f((float)f[0], (float)f[1], (float)f[2], (float)f[3]);
            textured_square(1.0f);
            const uint32_t colour = pixel(context, 8, 8);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ZERO);
            textured_square(1.0f);
            glDisable(GL_BLEND);
            const uint32_t scaled = pixel(context, 8, 8);
            bool ok = true;
            for (int c = 0; c < 3; ++c) {
                ok = ok && near(channel(colour, 16 - 8 * c), want[c]) &&
                    near(channel(scaled, 16 - 8 * c), want[c] * want[3]);
            }
            check(ok, std::string(names[base]) + ", " + mode_names[mode] + ": " + rgb(colour) + " " + rgb(scaled));
        }
    }
    check(glGetError() == GL_NO_ERROR, "and no error");
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
    GLint mode = 0;
    glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &mode);
    check(mode == GL_BLEND, "GL_BLEND is returned");
}

SXGL_CASE("textures", texture_zero_is_a_texture)
{
    Context context(16, 16);
    glColor3f(1.0f, 1.0f, 1.0f);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0xffffffu, "with no image, as if texturing were off");
    one_texel(GL_RGBA, 255, 0, 0, 255);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0xff0000u && integer(GL_TEXTURE_BINDING_2D) == 0, "it takes an image");
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    one_texel(GL_RGBA, 0, 255, 0, 255);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0x00ff00u, "another is another");
    glDeleteTextures(1, &name);
    textured_square(1.0f);
    GLint wrap = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap);
    check(pixel(context, 8, 8) == 0xff0000u && wrap == GL_REPEAT, "deleting the bound one goes back to texture 0");
    const GLuint zero = 0;
    glDeleteTextures(1, &zero);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0xff0000u && glIsTexture(0) == GL_FALSE, "which is not deleted, nor a name");
    glPushAttrib(GL_TEXTURE_BIT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glPopAttrib();
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap);
    check(wrap == GL_REPEAT, "the attribute stack keeps its parameters");
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    textured_square(1.0f);
    check(pixel(context, 8, 8) == 0xffffffu && level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 0,
        "a null image takes the texture away");
    // A deleted texture's parameters do not land on texture 0.
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glPushAttrib(GL_TEXTURE_BIT);
    glDeleteTextures(1, &name);
    glPopAttrib();
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap);
    check(integer(GL_TEXTURE_BINDING_2D) == 0 && wrap == GL_REPEAT, "nor does a deleted texture's state land on it");
    check(glGetError() == GL_NO_ERROR, "without errors");
}

SXGL_CASE("textures", every_internal_format_and_its_level_parameters)
{
    Context context(16, 16);
    struct Format {
        GLint first, last;
        GLenum base;
    };
    const Format formats[] = {{1, 1, GL_LUMINANCE}, {2, 2, GL_LUMINANCE_ALPHA}, {3, 3, GL_RGB}, {4, 4, GL_RGBA},
        {GL_ALPHA, GL_ALPHA, GL_ALPHA}, {GL_LUMINANCE, GL_LUMINANCE, GL_LUMINANCE},
        {GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA}, {GL_INTENSITY, GL_INTENSITY16, GL_INTENSITY},
        {GL_RGB, GL_RGB, GL_RGB}, {GL_RGBA, GL_RGBA, GL_RGBA}, {GL_BGRA, GL_BGRA, GL_RGBA},
        {GL_R3_G3_B2, GL_R3_G3_B2, GL_RGB}, {GL_ALPHA4, GL_ALPHA16, GL_ALPHA},
        {GL_LUMINANCE4, GL_LUMINANCE16, GL_LUMINANCE},
        {GL_LUMINANCE4_ALPHA4, GL_LUMINANCE16_ALPHA16, GL_LUMINANCE_ALPHA}, {GL_RGB4, GL_RGB16, GL_RGB},
        {GL_RGBA2, GL_RGBA16, GL_RGBA}};
    check(level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT) == 1 &&
            level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 0, "a level never defined has the initial state");
    int count = 0;
    bool ok = true;
    for (const Format& entry : formats) {
        for (GLint format = entry.first; format <= entry.last; ++format) {
            ++count;
            one_texel(format, 1, 2, 3, 4);
            const auto size = [](GLenum name) { return level_parameter(GL_TEXTURE_2D, 0, name) >= 8; };
            const bool colour = entry.base == GL_RGB || entry.base == GL_RGBA;
            const bool alpha = entry.base == GL_RGBA || entry.base == GL_LUMINANCE_ALPHA || entry.base == GL_ALPHA;
            const bool luminance = entry.base == GL_LUMINANCE || entry.base == GL_LUMINANCE_ALPHA;
            if (glGetError() != GL_NO_ERROR || level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT) != format ||
                size(GL_TEXTURE_RED_SIZE) != colour || size(GL_TEXTURE_GREEN_SIZE) != colour ||
                size(GL_TEXTURE_BLUE_SIZE) != colour || size(GL_TEXTURE_ALPHA_SIZE) != alpha ||
                size(GL_TEXTURE_LUMINANCE_SIZE) != luminance ||
                size(GL_TEXTURE_INTENSITY_SIZE) != (entry.base == GL_INTENSITY)) {
                ok = false;
                check(false, "internal format " + std::to_string(format));
            }
        }
    }
    check(ok && count == 43, "all " + std::to_string(count) + " of them");
    for (GLint format : {0, 5, (GLint)GL_RED, (GLint)GL_RGBA16 + 1, (GLint)GL_ALPHA4 - 1, -1}) {
        one_texel(format, 1, 2, 3, 4);
        check(glGetError() == GL_INVALID_VALUE, "and " + std::to_string(format) + " is not one");
    }
    glTexImage2D(GL_TEXTURE_2D, 2, GL_RGB8, 4, 8, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
    GLfloat height = 0.0f;
    glGetTexLevelParameterfv(GL_TEXTURE_2D, 2, GL_TEXTURE_HEIGHT, &height);
    check(level_parameter(GL_TEXTURE_2D, 2, GL_TEXTURE_WIDTH) == 4 && height == 8.0f &&
            level_parameter(GL_TEXTURE_2D, 2, GL_TEXTURE_BORDER) == 0, "a level's size and border");
    level_parameter(GL_TEXTURE_2D, 11, GL_TEXTURE_WIDTH);
    check(glGetError() == GL_INVALID_VALUE, "a level there cannot be");
    level_parameter(GL_TEXTURE_2D, -1, GL_TEXTURE_WIDTH);
    check(glGetError() == GL_INVALID_VALUE, "nor a negative one");
    level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_WRAP_S);
    check(glGetError() == GL_INVALID_ENUM, "not a level parameter");
    level_parameter(GL_TEXTURE, 0, GL_TEXTURE_WIDTH);
    check(glGetError() == GL_INVALID_ENUM, "not a target");
}

SXGL_CASE("textures", sized_formats_of_one_base_do_not_make_a_chain)
{
    Context context(16, 16);
    glColor3f(1.0f, 1.0f, 1.0f);
    const GLint formats[3] = {GL_RGBA8, GL_RGBA4, GL_RGBA8};
    for (int round = 0; round < 2; ++round) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexImage2D(GL_TEXTURE_2D, 1, formats[1 + round], 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        textured_square(1.0f);
        check(pixel(context, 8, 8) == (round == 0 ? 0xffffffu : 0u),
            round == 0 ? "levels of two formats are incomplete" : "of one, complete");
    }
}

SXGL_CASE("textures", proxies_answer_without_an_image)
{
    Context context(16, 16);
    const auto proxy = [](GLsizei width, GLsizei height, GLint level = 0) {
        glTexImage2D(GL_PROXY_TEXTURE_2D, level, GL_RGB8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    };
    proxy(256, 64, 1);
    check(level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_WIDTH) == 256 &&
            level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_HEIGHT) == 64 &&
            level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_INTERNAL_FORMAT) == GL_RGB8 &&
            level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_RED_SIZE) == 8, "one that fits");
    check(level_parameter(GL_TEXTURE_2D, 1, GL_TEXTURE_WIDTH) == 0, "the texture is not touched");
    proxy(1 << 20, 64, 1);
    check(glGetError() == GL_NO_ERROR && level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_WIDTH) == 0 &&
            level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_INTERNAL_FORMAT) == 0 &&
            level_parameter(GL_PROXY_TEXTURE_2D, 1, GL_TEXTURE_RED_SIZE) == 0, "one too large: zeros, and no error");
    proxy(-1, 4);
    check(glGetError() == GL_INVALID_VALUE, "a negative size is an error");
    proxy(4, 4, 30);
    check(glGetError() == GL_INVALID_VALUE, "so is the level");
    glTexImage2D(GL_PROXY_TEXTURE_2D, 0, GL_RGB, 4, 4, 0, GL_RGBA, 0x7777, nullptr);
    check(glGetError() == GL_INVALID_ENUM, "and the type");
    glNewList(1, GL_COMPILE);
    proxy(8, 8);
    glEndList();
    check(level_parameter(GL_PROXY_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 8, "a list does not hold it: it runs at once");
    proxy(16, 16);
    glCallList(1);
    check(level_parameter(GL_PROXY_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 16, "and not again");
    glBindTexture(GL_PROXY_TEXTURE_2D, 1);
    check(glGetError() == GL_INVALID_ENUM, "a proxy is not bound");
}

SXGL_CASE("textures", get_tex_image)
{
    Context context(16, 16);
    struct Result {
        GLint format;
        unsigned char want[4];
    };
    const Result results[] = {{GL_RGBA, {10, 20, 30, 40}}, {GL_RGB, {10, 20, 30, 255}}, {GL_ALPHA, {0, 0, 0, 40}},
        {GL_LUMINANCE, {10, 0, 0, 255}}, {GL_LUMINANCE_ALPHA, {10, 0, 0, 40}}, {GL_INTENSITY, {10, 0, 0, 255}}};
    for (const Result& entry : results) {
        unsigned char got[4] = {9, 9, 9, 9};
        one_texel(entry.format, 10, 20, 30, 40);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
        check(std::memcmp(got, entry.want, 4) == 0, "format " + std::to_string(entry.format));
    }
    unsigned char texels[4 * 2 * 4];
    for (int index = 0; index < 32; ++index) {
        texels[index] = (unsigned char)(index * 7);
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    unsigned char back[32] = {};
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back);
    check(std::memcmp(texels, back, 32) == 0, "what went in comes out");
    std::vector<unsigned char> packed(64, 0xcc);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 6);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_GREEN, GL_UNSIGNED_BYTE, packed.data());
    bool ok = packed[0] == 0xcc && packed[5] == 0xcc && packed[11] == 0xcc;
    for (int index = 0; index < 8; ++index) {
        ok = ok && packed[(size_t)(index / 4 * 6 + 1 + index % 4)] == texels[index * 4 + 1];
    }
    check(ok, "under the pack storage, and nothing else is written");
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    GLfloat red[8];
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, red);
    check(std::fabs(red[7] - texels[28] / 510.0f) < 1e-3f, "through the pixel transfer");
    glPixelTransferf(GL_RED_SCALE, 1.0f);
    unsigned char untouched = 0x5a;
    glGetTexImage(GL_TEXTURE_2D, 3, GL_RED, GL_UNSIGNED_BYTE, &untouched);
    check(glGetError() == GL_NO_ERROR && untouched == 0x5a, "a level with no image writes nothing");
    glGetTexImage(GL_PROXY_TEXTURE_2D, 0, GL_RED, GL_UNSIGNED_BYTE, &untouched);
    check(glGetError() == GL_INVALID_ENUM, "a proxy has no image");
    glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_BYTE, &untouched);
    check(glGetError() == GL_INVALID_ENUM, "nor a texture depth");
    glGetTexImage(GL_TEXTURE_2D, 11, GL_RED, GL_UNSIGNED_BYTE, &untouched);
    check(glGetError() == GL_INVALID_VALUE, "nor that level");
    glBegin(GL_POINTS);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_UNSIGNED_BYTE, &untouched);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION && untouched == 0x5a, "nor inside glBegin");
}

SXGL_CASE("textures", copies_from_the_framebuffer)
{
    Context context(16, 16);
    // Four columns of colour over the whole height, x 4 to 7, and row 5 blue.
    glEnable(GL_SCISSOR_TEST);
    const uint32_t colours[4] = {0xff0000u, 0x00ff00u, 0xffffffu, 0x404040u};
    for (int index = 0; index < 4; ++index) {
        glScissor(4 + index, 0, 1, 16);
        glClearColor(channel(colours[index], 16) / 255.0f, channel(colours[index], 8) / 255.0f,
            channel(colours[index], 0) / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glScissor(0, 5, 16, 1);
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, 4, 4, 4, 2, 0);
    unsigned char got[32];
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    bool ok = glGetError() == GL_NO_ERROR;
    for (int index = 0; index < 4; ++index) {
        ok = ok && got[index * 4] == channel(colours[index], 16) && got[index * 4 + 1] == channel(colours[index], 8) &&
            got[index * 4 + 2] == channel(colours[index], 0) && got[index * 4 + 3] == 255 &&
            got[16 + index * 4] == 0 && got[16 + index * 4 + 2] == 255;
    }
    check(ok && level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT) == GL_RGB8,
        "the lower left corner is the first texel");
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 2, 1, 4, 4, 2, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[16 + 4 + 2] == 255 && got[16 + 8] == 255 && got[16 + 10] == 0 && got[16 + 12 + 1] == 255,
        "a part of it, at its offset");
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, -2, -1, 4, 2);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2147483647, 2147483647, 4, 2);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, -2147483647 - 1, 0, 4, 2);
    check(glGetError() == GL_NO_ERROR, "past the edges of the framebuffer there is no error");
    glPixelTransferf(GL_BLUE_BIAS, 1.0f);
    glPixelTransferf(GL_BLUE_SCALE, 0.0f);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 6, 0, 1, 1, 0);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[0] == 255 && got[3] == 255, "luminance takes red");
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 4, 0, 1, 1, 0);
    glPixelTransferf(GL_BLUE_BIAS, 0.0f);
    glPixelTransferf(GL_BLUE_SCALE, 1.0f);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[0] == 255 && got[1] == 0 && got[2] == 255, "through the pixel transfer");
    struct Wrong {
        void (*call)();
        GLenum error;
        const char* what;
    };
    const Wrong wrong[] = {
        {[] { glCopyTexImage2D(GL_TEXTURE_2D, 0, 3, 0, 0, 4, 4, 0); }, GL_INVALID_ENUM, "3 is not a format here"},
        {[] { glCopyTexImage2D(GL_PROXY_TEXTURE_2D, 0, GL_RGB, 0, 0, 4, 4, 0); }, GL_INVALID_ENUM, "a proxy"},
        {[] { glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, 3, 4, 0); }, GL_INVALID_VALUE, "three texels wide"},
        {[] { glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, -4, 4, 0); }, GL_INVALID_VALUE, "a negative width"},
        {[] { glCopyTexImage2D(GL_TEXTURE_2D, 11, GL_RGB, 0, 0, 1, 1, 0); }, GL_INVALID_VALUE, "that level"},
        {[] { glCopyTexSubImage2D(GL_TEXTURE, 0, 0, 0, 0, 0, 1, 1); }, GL_INVALID_ENUM, "a part, of no target"},
        {[] { glCopyTexSubImage2D(GL_TEXTURE_2D, 5, 0, 0, 0, 0, 1, 1); }, GL_INVALID_OPERATION, "of no image"},
        {[] { glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 1, 0, 0, 0, 1, 1); }, GL_INVALID_VALUE, "outside the image"},
        {[] { glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 1, -1); }, GL_INVALID_VALUE, "of a negative size"},
    };
    for (const Wrong& entry : wrong) {
        entry.call();
        check(glGetError() == entry.error, entry.what);
    }
    glNewList(1, GL_COMPILE);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 5, 0, 2, 1, 0);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 1, 0, 4, 5, 1, 1);
    glEndList();
    check(level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 1, "a list holds both");
    glCallList(1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[1] == 255 && got[0] == 0 && got[4] == 0 && got[6] == 255, "and copies when called");
}

SXGL_CASE("textures", priorities_and_residency)
{
    Context context(16, 16);
    GLuint names[3] = {};
    glGenTextures(3, names);
    GLboolean resident[2] = {7, 7};
    check(glAreTexturesResident(2, names, resident) == GL_FALSE && glGetError() == GL_INVALID_VALUE,
        "a name never bound is not a texture");
    glBindTexture(GL_TEXTURE_2D, names[0]);
    glBindTexture(GL_TEXTURE_2D, names[1]);
    check(glAreTexturesResident(2, names, resident) == GL_TRUE && resident[0] == 7 && glGetError() == GL_NO_ERROR,
        "all are resident, and then nothing is written");
    const GLuint zero = 0;
    check(glAreTexturesResident(1, &zero, resident) == GL_FALSE && glGetError() == GL_INVALID_VALUE, "nor is 0 one");
    glAreTexturesResident(-1, names, resident);
    check(glGetError() == GL_INVALID_VALUE, "a negative count");
    const auto priority = [] {
        GLfloat value = -1.0f;
        glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, &value);
        return value;
    };
    check(priority() == 1.0f, "the initial priority is 1");
    const GLuint mixed[4] = {0, names[0], 999, names[1]};
    const GLclampf values[4] = {0.125f, 0.25f, 0.5f, 7.0f};
    glPrioritizeTextures(4, mixed, values);
    check(priority() == 1.0f && glGetError() == GL_NO_ERROR, "clamped, past 0 and what is not a texture");
    glBindTexture(GL_TEXTURE_2D, names[0]);
    check(priority() == 0.25f, "each its own");
    glNewList(1, GL_COMPILE);
    const GLclampf other[2] = {0.5f, 0.75f};
    glPrioritizeTextures(2, names, other);
    glPrioritizeTextures(-1, names, other);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glEndList();
    check(priority() == 0.25f && glGetError() == GL_NO_ERROR, "a list holds it");
    glCallList(1);
    check(priority() == 0.5f && glGetError() == GL_INVALID_VALUE, "and runs it, error included");
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, 0.75f);
    check(priority() == 0.75f, "as a parameter");
    const GLfloat vector = 0.125f;
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, &vector);
    check(priority() == 0.125f, "by pointer");
    glPushAttrib(GL_TEXTURE_BIT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, 0x7fffffff);
    GLint integer_priority = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, &integer_priority);
    check(priority() == 1.0f && integer_priority > 0x7fffff00, "integers map linearly");
    glNewList(2, GL_COMPILE);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_PRIORITY, 0.5f);
    glEndList();
    check(priority() == 1.0f, "recorded");
    glCallList(2);
    check(priority() == 0.5f, "and run");
    glPopAttrib();
    check(priority() == 0.125f, "GL_TEXTURE_BIT restores it");
    GLint is_resident = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_RESIDENT, &is_resident);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_RESIDENT, 1);
    check(is_resident == 1 && glGetError() == GL_INVALID_ENUM, "residency is read, not set");
}

// ---- 1D textures and borders (sections 3.8.1 to 3.8.4) ----

// The 16x16 window covered, s from s0 to s1 across x and t from t0 to t1 up y.
void st_square(float s0, float s1, float t0, float t1)
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_QUADS);
    glTexCoord2f(s0, t0);
    glVertex2f(-1.0f, -1.0f);
    glTexCoord2f(s1, t0);
    glVertex2f(1.0f, -1.0f);
    glTexCoord2f(s1, t1);
    glVertex2f(1.0f, 1.0f);
    glTexCoord2f(s0, t1);
    glVertex2f(-1.0f, 1.0f);
    glEnd();
    glFinish();
}

// RGBA bytes of `count` texels of the colours given as 0xRRGGBB.
std::vector<unsigned char> texel_bytes(std::initializer_list<uint32_t> colours)
{
    std::vector<unsigned char> bytes;
    for (uint32_t colour : colours) {
        bytes.push_back((unsigned char)(colour >> 16));
        bytes.push_back((unsigned char)(colour >> 8));
        bytes.push_back((unsigned char)colour);
        bytes.push_back(255);
    }
    return bytes;
}

bool near_rgb(uint32_t got, uint32_t want, int tolerance = 2)
{
    for (int shift = 0; shift <= 16; shift += 8) {
        if (std::abs(channel(got, shift) - channel(want, shift)) > tolerance) {
            return false;
        }
    }
    return true;
}

SXGL_CASE("textures: 1D and borders", one_dimensional_textures)
{
    Context context(16, 16);
    const auto texels = texel_bytes({0xff0000u, 0x00ff00u, 0x0000ffu, 0xffffffu});
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_1D);
    glColor3f(1.0f, 1.0f, 1.0f);
    st_square(0.0f, 1.0f, -5.0f, 7.0f);
    check(pixel(context, 1, 3) == 0xff0000u && pixel(context, 5, 12) == 0x00ff00u && pixel(context, 9, 0) == 0x0000ffu &&
            pixel(context, 14, 15) == 0xffffffu, "s picks the texel, whatever t is");
    check(glIsEnabled(GL_TEXTURE_1D) && integer(GL_TEXTURE_BINDING_1D) == 0, "texture 0 of GL_TEXTURE_1D");
    check(level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_WIDTH) == 4 &&
            level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_HEIGHT) == 1 &&
            level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_INTERNAL_FORMAT) == GL_RGB, "its level parameters");

    one_texel(GL_RGBA, 255, 255, 0, 255);
    glEnable(GL_TEXTURE_2D);
    st_square(0.0f, 1.0f, 0.0f, 1.0f);
    check(pixel(context, 1, 3) == 0xffff00u, "GL_TEXTURE_2D wins");
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    st_square(0.0f, 1.0f, 0.0f, 1.0f);
    check(pixel(context, 1, 3) == 0xffffffu, "even incomplete: then nothing textures");
    glDisable(GL_TEXTURE_2D);

    // A mipmapped one: lambda follows s alone.
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_1D, name);
    for (int level = 0; level < 7; ++level) {
        std::vector<unsigned char> row;
        for (int index = 0; index < (64 >> level); ++index) {
            const auto one = texel_bytes({kLevelColours[level]});
            row.insert(row.end(), one.begin(), one.end());
        }
        glTexImage1D(GL_TEXTURE_1D, level, GL_RGBA, 64 >> level, 0, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
    }
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    st_square(0.0f, repeat_for_lambda(2.0), 0.0f, 300.0f);
    check(pixel(context, 8, 8) == kLevelColours[2], "lambda 2: level 2, " + rgb(pixel(context, 8, 8)));
    st_square(0.0f, repeat_for_lambda(-1.0), 0.0f, 300.0f);
    check(pixel(context, 8, 8) == kLevelColours[0], "magnified: level 0");
    // A filter that does not mipmap chooses per triangle by s alone.
    const auto stripes = texel_bytes({0xff0000u, 0x0000ffu});
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, stripes.data());
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    st_square(0.0f, 0.5f, 0.0f, 50.0f);
    check(pixel(context, 7, 8) == 0xff0000u, "magnified, nearest, though t runs fast");
    st_square(0.0f, 32.0f, 0.0f, 0.0f);
    check(near_rgb(pixel(context, 8, 8), 0x800080u, 3), "minified, linear: " + rgb(pixel(context, 8, 8)));

    // Dimensions are the first bind's.
    glBindTexture(GL_TEXTURE_2D, name);
    check(glGetError() == GL_INVALID_OPERATION && integer(GL_TEXTURE_BINDING_2D) == 0, "a 1D texture is not 2D");
    GLuint other = 0;
    glGenTextures(1, &other);
    glBindTexture(GL_TEXTURE_2D, other);
    glBindTexture(GL_TEXTURE_1D, other);
    check(glGetError() == GL_INVALID_OPERATION && integer(GL_TEXTURE_BINDING_1D) == (GLint)name, "nor the reverse");
    glDeleteTextures(1, &name);
    check(integer(GL_TEXTURE_BINDING_1D) == 0, "deleting unbinds it");

    // The other calls.
    const auto four = texel_bytes({0x101010u, 0x202020u, 0x303030u, 0x404040u});
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, four.data());
    const auto two = texel_bytes({0xff0000u, 0x00ff00u});
    glTexSubImage1D(GL_TEXTURE_1D, 0, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, two.data());
    unsigned char got[16];
    glGetTexImage(GL_TEXTURE_1D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[0] == 0x10 && got[4] == 0xff && got[9] == 0xff && got[12] == 0x40, "glTexSubImage1D and glGetTexImage");
    glTexSubImage1D(GL_TEXTURE_1D, 0, 3, 2, GL_RGBA, GL_UNSIGNED_BYTE, two.data());
    check(glGetError() == GL_INVALID_VALUE, "not past the end");
    glTexSubImage1D(GL_TEXTURE_2D, 0, 0, 1, GL_RGBA, GL_UNSIGNED_BYTE, two.data());
    check(glGetError() == GL_INVALID_ENUM, "nor on GL_TEXTURE_2D");
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glCopyTexSubImage1D(GL_TEXTURE_1D, 0, 2, 3, 4, 1);
    glGetTexImage(GL_TEXTURE_1D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[8] == 0 && got[10] == 255 && got[4] == 0xff, "glCopyTexSubImage1D");
    glCopyTexImage1D(GL_TEXTURE_1D, 0, GL_LUMINANCE8, 0, 0, 8, 0);
    check(level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_WIDTH) == 8 &&
            level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_LUMINANCE_SIZE) == 8, "glCopyTexImage1D");
    glCopyTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 0, 0, 6, 0);
    check(glGetError() == GL_INVALID_VALUE, "six texels wide");
    glTexImage1D(GL_PROXY_TEXTURE_1D, 0, GL_RGB, 2048, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    check(glGetError() == GL_NO_ERROR && level_parameter(GL_PROXY_TEXTURE_1D, 0, GL_TEXTURE_WIDTH) == 0, "a proxy");
    glTexImage1D(GL_PROXY_TEXTURE_1D, 0, GL_RGB, 258, 1, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    check(level_parameter(GL_PROXY_TEXTURE_1D, 0, GL_TEXTURE_WIDTH) == 258 &&
            level_parameter(GL_PROXY_TEXTURE_1D, 0, GL_TEXTURE_BORDER) == 1, "with a border");
    glTexImage1D(GL_TEXTURE_2D, 0, GL_RGB, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    check(glGetError() == GL_INVALID_ENUM, "glTexImage1D takes no 2D target");

    // Lists and the attribute stack.
    glNewList(1, GL_COMPILE);
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, stripes.data());
    glTexSubImage1D(GL_TEXTURE_1D, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, four.data());
    glCopyTexImage1D(GL_TEXTURE_1D, 1, GL_RGB, 0, 0, 1, 0);
    glCopyTexSubImage1D(GL_TEXTURE_1D, 1, 0, 0, 0, 1);
    glEndList();
    check(level_parameter(GL_TEXTURE_1D, 1, GL_TEXTURE_WIDTH) == 0, "a list holds them");
    glCallList(1);
    glGetTexImage(GL_TEXTURE_1D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[0] == 255 && got[4] == 0x10 && level_parameter(GL_TEXTURE_1D, 1, GL_TEXTURE_WIDTH) == 1 &&
            glGetError() == GL_NO_ERROR, "and runs them");
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_1D, name);
    glPushAttrib(GL_TEXTURE_BIT);
    glDisable(GL_TEXTURE_1D);
    glBindTexture(GL_TEXTURE_1D, 0);
    glPopAttrib();
    check(glIsEnabled(GL_TEXTURE_1D) && integer(GL_TEXTURE_BINDING_1D) == (GLint)name, "GL_TEXTURE_BIT keeps 1D");
    glPushAttrib(GL_ENABLE_BIT);
    glDisable(GL_TEXTURE_1D);
    glPopAttrib();
    check(glIsEnabled(GL_TEXTURE_1D), "and GL_ENABLE_BIT its enable");
    glDisable(GL_TEXTURE_1D);
}

SXGL_CASE("textures: 1D and borders", clamp_reaches_the_border_colour)
{
    Context context(16, 16);
    const auto texels = texel_bytes({0xff0000u, 0xff0000u, 0xff0000u, 0xff0000u});
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const GLfloat blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, blue);
    glEnable(GL_TEXTURE_2D);
    glColor3f(1.0f, 1.0f, 1.0f);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    // s = -1 + 3 (x + 0.5) / 16: below 0 up to x 4, past 1 from x 11.
    check(near_rgb(pixel(context, 1, 8), 0x800080u) && near_rgb(pixel(context, 14, 8), 0x800080u),
        "past the edge, half the edge texel and half the border colour: " + rgb(pixel(context, 1, 8)));
    check(pixel(context, 8, 8) == 0xff0000u, "inside, the image");
    check(near_rgb(pixel(context, 5, 8), 0x8f006fu), "at s = 0.03, a little of it: " + rgb(pixel(context, 5, 8)));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(pixel(context, 1, 8) == 0xff0000u, "GL_CLAMP_TO_EDGE never does");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(pixel(context, 1, 8) == 0xff0000u && pixel(context, 14, 8) == 0xff0000u, "nor GL_NEAREST");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // The colour as the base format keeps it, and the queries.
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    glColor3f(0.0f, 1.0f, 0.0f);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(pixel(context, 1, 8) == 0x00ff00u, "an alpha texture's border colour has no colour");
    GLint as_integers[4];
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, as_integers);
    GLfloat as_floats[4];
    glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, as_floats);
    check(as_integers[2] == 0x7fffffff && as_integers[0] <= 0 && as_integers[0] >= -1 && equal4(as_floats, 0.0f, 0.0f, 1.0f, 1.0f),
        "it is returned");
    const GLint half[4] = {0x3fffffff, 0, 0, -5};
    glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, half);
    glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, as_floats);
    check(std::fabs(as_floats[0] - 0.5f) < 1e-3f && as_floats[3] == 0.0f, "integers map linearly and clamp");
    glPushAttrib(GL_TEXTURE_BIT);
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, blue);
    glPopAttrib();
    glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, as_floats);
    check(std::fabs(as_floats[0] - 0.5f) < 1e-3f, "GL_TEXTURE_BIT restores it");
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    glColor3f(1.0f, 1.0f, 1.0f);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(near_rgb(pixel(context, 1, 8), 0xbf0000u), "and draws with it, half red: " + rgb(pixel(context, 1, 8)));
    glNewList(1, GL_COMPILE);
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, blue);
    glEndList();
    glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, as_floats);
    check(std::fabs(as_floats[0] - 0.5f) < 1e-3f, "a list holds it");
    glCallList(1);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(near_rgb(pixel(context, 1, 8), 0x800080u), "and sets it");
}

SXGL_CASE("textures: 1D and borders", border_texels)
{
    Context context(16, 16);
    // A 2x2 red image inside a ring of blue, 4x4 with the border.
    std::vector<unsigned char> image;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const bool ring = x == 0 || y == 0 || x == 3 || y == 3;
            const auto one = texel_bytes({ring ? (x == 3 ? 0x00ff00u : 0x0000ffu) : 0xff0000u});
            image.insert(image.end(), one.begin(), one.end());
        }
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, image.data());
    check(glGetError() == GL_NO_ERROR && level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) == 4 &&
            level_parameter(GL_TEXTURE_2D, 0, GL_TEXTURE_BORDER) == 1, "an image with a border");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const GLfloat white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, white);
    glEnable(GL_TEXTURE_2D);
    glColor3f(1.0f, 1.0f, 1.0f);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(near_rgb(pixel(context, 1, 8), 0x800080u) && near_rgb(pixel(context, 14, 8), 0x808000u),
        "GL_CLAMP blends in the border texels, not the colour: " + rgb(pixel(context, 1, 8)) + " " +
            rgb(pixel(context, 14, 8)));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(pixel(context, 1, 8) == 0xff0000u && pixel(context, 14, 8) == 0xff0000u, "GL_REPEAT ignores them");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    unsigned char got[64];
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(std::memcmp(got, image.data(), 64) == 0, "glGetTexImage returns the border");
    const auto yellow = texel_bytes({0xffff00u});
    glTexSubImage2D(GL_TEXTURE_2D, 0, -1, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, yellow.data());
    glTexSubImage2D(GL_TEXTURE_2D, 0, -1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, yellow.data());
    st_square(-1.0f, 2.0f, 0.25f, 0.75f);
    check(near_rgb(pixel(context, 1, 8), 0xff8000u), "a sub-image may write the border: " + rgb(pixel(context, 1, 8)));
    glTexSubImage2D(GL_TEXTURE_2D, 0, -2, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, yellow.data());
    check(glGetError() == GL_INVALID_VALUE, "not past it");
    glTexSubImage2D(GL_TEXTURE_2D, 0, 2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, yellow.data());
    check(glGetError() == GL_NO_ERROR, "the far border too");

    // Sizes.
    struct Size {
        GLsizei size;
        GLint border;
        bool valid;
    };
    for (const Size& entry : {Size{3, 1, true}, Size{2, 1, false}, Size{5, 1, false}, Size{1026, 1, true},
             Size{1027, 1, false}, Size{4, 2, false}, Size{4, -1, false}, Size{0, 1, true}}) {
        glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, entry.size, entry.size, entry.border, GL_RGBA, GL_UNSIGNED_BYTE,
            nullptr);
        check((glGetError() == GL_NO_ERROR) == entry.valid,
            std::to_string(entry.size) + " with border " + std::to_string(entry.border));
    }
    // A chain whose levels do not share a border is incomplete.
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, yellow.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    st_square(0.0f, 1.0f, 0.0f, 1.0f);
    check(pixel(context, 8, 8) == 0xffffffu, "levels of two borders are incomplete");
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 3, 3, 1, GL_RGBA, GL_UNSIGNED_BYTE, image.data());
    st_square(0.0f, 1.0f, 0.0f, 1.0f);
    check(pixel(context, 8, 8) == 0xff0000u, "of one, complete");

    // A 1D texture's border, and a copy into a border.
    glDisable(GL_TEXTURE_2D);
    const auto row = texel_bytes({0x0000ffu, 0xff0000u, 0xff0000u, 0x00ff00u});
    glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glEnable(GL_TEXTURE_1D);
    st_square(-1.0f, 2.0f, -3.0f, 4.0f);
    check(near_rgb(pixel(context, 1, 8), 0x800080u) && near_rgb(pixel(context, 14, 2), 0x808000u) &&
            pixel(context, 8, 15) == 0xff0000u, "1D: " + rgb(pixel(context, 1, 8)) + " " + rgb(pixel(context, 14, 2)));
    glClearColor(1.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glCopyTexSubImage1D(GL_TEXTURE_1D, 0, -1, 0, 0, 1);
    glGetTexImage(GL_TEXTURE_1D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
    check(got[0] == 255 && got[1] == 255 && got[2] == 0 && got[4] == 255 && got[5] == 0, "copied into the border");
    glCopyTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 0, 0, 4, 1);
    check(level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_WIDTH) == 4 &&
            level_parameter(GL_TEXTURE_1D, 0, GL_TEXTURE_BORDER) == 1, "and a copy with a border");
    glDisable(GL_TEXTURE_1D);
}

// ---- Polygons (section 3.5) ----

// A square from (3.5, 3.5) to (12.5, 12.5) in primitive_view, counter-
// clockwise, with the edge flag of each vertex from `flags` (bit i: vertex i).
void outline_square(unsigned flags = 0xfu, bool clockwise = false)
{
    const float corners[4][2] = {{3.5f, 3.5f}, {12.5f, 3.5f}, {12.5f, 12.5f}, {3.5f, 12.5f}};
    glBegin(GL_QUADS);
    for (int index = 0; index < 4; ++index) {
        const int corner = clockwise ? 3 - index : index;
        glEdgeFlag((flags >> index) & 1u ? GL_TRUE : GL_FALSE);
        glVertex2f(corners[corner][0], corners[corner][1]);
    }
    glEnd();
    glEdgeFlag(GL_TRUE);
    glFinish();
}

int lit_count(const Context& context, int x0, int y0, int x1, int y1)
{
    int lit = 0;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            lit += window_pixel(context, x, y) != 0;
        }
    }
    return lit;
}

SXGL_CASE("polygons", modes_draw_the_boundary)
{
    Context context(16, 16);
    GLint modes[2] = {};
    glGetIntegerv(GL_POLYGON_MODE, modes);
    check(modes[0] == GL_FILL && modes[1] == GL_FILL && glIsEnabled(GL_EDGE_FLAG) == GL_FALSE, "the initial state");
    GLboolean edge = GL_FALSE;
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(edge == GL_TRUE, "the edge flag starts true");
    primitive_view();
    glColor3f(1.0f, 1.0f, 1.0f);
    glPolygonMode(GL_FRONT, GL_LINE);
    outline_square();
    check(window_pixel(context, 3, 3) != 0 && window_pixel(context, 5, 3) != 0 && window_pixel(context, 12, 6) != 0 &&
            window_pixel(context, 5, 12) != 0 && window_pixel(context, 3, 7) != 0, "GL_LINE draws the four edges");
    check(lit_count(context, 4, 4, 11, 11) == 0 && lit_count(context, 0, 0, 15, 15) == 36, "and nothing else");
    primitive_view();
    outline_square(0xfu & ~2u);
    check(window_pixel(context, 12, 6) == 0 && window_pixel(context, 5, 3) != 0 && window_pixel(context, 5, 12) != 0,
        "an edge flag false leaves its edge out");
    primitive_view();
    outline_square(0xfu, true);
    check(lit_count(context, 4, 4, 11, 11) == 64, "a back face is filled still");
    glPolygonMode(GL_BACK, GL_POINT);
    primitive_view();
    outline_square(0xfu & ~2u, true);
    check(lit_count(context, 0, 0, 15, 15) == 3 && window_pixel(context, 3, 3) != 0, "GL_POINT: the flagged vertices");
    glEnable(GL_CULL_FACE);
    primitive_view();
    outline_square(0xfu, true);
    check(lit_count(context, 0, 0, 15, 15) == 0, "culling goes first");
    glDisable(GL_CULL_FACE);
    glGetIntegerv(GL_POLYGON_MODE, modes);
    check(modes[0] == GL_LINE && modes[1] == GL_POINT, "GL_POLYGON_MODE is front, back");

    // Strips and fans: every edge, the inner ones too, whatever the flags.
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    primitive_view();
    glEdgeFlag(GL_FALSE);
    glBegin(GL_TRIANGLE_STRIP);
    glVertex2f(3.5f, 3.5f);
    glVertex2f(12.5f, 3.5f);
    glVertex2f(3.5f, 12.5f);
    glVertex2f(12.5f, 12.5f);
    glEnd();
    glEdgeFlag(GL_TRUE);
    glFinish();
    check(lit_count(context, 4, 4, 11, 11) >= 7 && window_pixel(context, 5, 3) != 0, "a strip shows its diagonal");
    primitive_view();
    outline_square();
    check(lit_count(context, 4, 4, 11, 11) == 0, "a quad does not");

    // A polygon: its flat colour is its first vertex's.
    glShadeModel(GL_FLAT);
    primitive_view();
    glBegin(GL_POLYGON);
    const float hexagon[6][2] = {{5.5f, 2.5f}, {10.5f, 2.5f}, {13.5f, 7.5f}, {10.5f, 12.5f}, {5.5f, 12.5f}, {2.5f, 7.5f}};
    for (int index = 0; index < 6; ++index) {
        glColor3f(index == 0 ? 1.0f : 0.0f, index == 0 ? 0.0f : 1.0f, 0.0f);
        glVertex2f(hexagon[index][0], hexagon[index][1]);
    }
    glEnd();
    glFinish();
    check(window_pixel(context, 7, 2) == 0xff0000u && window_pixel(context, 7, 12) == 0xff0000u &&
            lit_count(context, 5, 5, 10, 10) == 0, "a polygon of six, in the first vertex's colour");
    glShadeModel(GL_SMOOTH);
    glColor3f(1.0f, 1.0f, 1.0f);

    // A clip plane cuts it, and the cut is no edge.
    const GLdouble keep_left[4] = {-1.0, 0.0, 0.0, 8.0};
    glClipPlane(GL_CLIP_PLANE0, keep_left);
    glEnable(GL_CLIP_PLANE0);
    primitive_view();
    outline_square();
    glDisable(GL_CLIP_PLANE0);
    check(window_pixel(context, 3, 7) != 0 && window_pixel(context, 5, 3) != 0 && window_pixel(context, 5, 12) != 0 &&
            lit_count(context, 8, 4, 15, 11) == 0, "a clipped polygon draws no edge along the plane");

    // Polygon offset for lines and points, against a filled polygon in the
    // same plane.
    glEnable(GL_DEPTH_TEST);
    glPolygonOffset(0.0f, -4.0f);
    for (GLenum mode : {GL_LINE, GL_POINT}) {
        const GLenum capability = mode == GL_LINE ? GL_POLYGON_OFFSET_LINE : GL_POLYGON_OFFSET_POINT;
        for (int offset = 0; offset < 2; ++offset) {
            primitive_view();
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            glColor3f(0.0f, 0.0f, 1.0f);
            glRectf(1.0f, 1.0f, 15.0f, 15.0f);
            glPolygonMode(GL_FRONT_AND_BACK, mode);
            glColor3f(1.0f, 1.0f, 0.0f);
            if (offset) {
                glEnable(capability);
            }
            outline_square();
            glDisable(capability);
            check(window_pixel(context, 3, 3) == (offset ? 0xffff00u : 0x0000ffu),
                std::string(mode == GL_LINE ? "lines" : "points") +
                    (offset ? ": the offset brings them forward" : ": coplanar, they fail GL_LESS"));
        }
    }
    glEnable(GL_POLYGON_OFFSET_FILL);
    primitive_view();
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColor3f(0.0f, 0.0f, 1.0f);
    glRectf(1.0f, 1.0f, 15.0f, 15.0f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glColor3f(1.0f, 1.0f, 0.0f);
    outline_square();
    check(window_pixel(context, 3, 3) == 0x0000ffu, "and GL_POLYGON_OFFSET_FILL does not");
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_POLYGON_OFFSET_POINT);
    glDisable(GL_POLYGON_OFFSET_LINE);
    glDisable(GL_DEPTH_TEST);

    // Errors, lists and the attribute stack.
    glPolygonMode(GL_FRONT, 0x7777);
    check(glGetError() == GL_INVALID_ENUM, "an unknown mode");
    glPolygonMode(0x7777, GL_LINE);
    check(glGetError() == GL_INVALID_ENUM, "an unknown face");
    glBegin(GL_POINTS);
    glPolygonMode(GL_FRONT, GL_LINE);
    glEdgeFlag(GL_FALSE);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION && glIsEnabled(GL_EDGE_FLAG) == GL_FALSE, "not inside glBegin");
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(edge == GL_FALSE, "though the edge flag is set there");
    glEdgeFlag(GL_TRUE);
    glNewList(1, GL_COMPILE);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glEdgeFlag(GL_FALSE);
    glEndList();
    glGetIntegerv(GL_POLYGON_MODE, modes);
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(modes[0] == GL_LINE && edge == GL_TRUE, "a list holds both");
    glCallList(1);
    glGetIntegerv(GL_POLYGON_MODE, modes);
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(modes[0] == GL_FILL && modes[1] == GL_FILL && edge == GL_FALSE, "and sets them");
    glPushAttrib(GL_POLYGON_BIT | GL_CURRENT_BIT);
    glPolygonMode(GL_BACK, GL_LINE);
    glEdgeFlag(GL_TRUE);
    glPopAttrib();
    glGetIntegerv(GL_POLYGON_MODE, modes);
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(modes[1] == GL_FILL && edge == GL_FALSE, "GL_POLYGON_BIT and GL_CURRENT_BIT keep them");
}

SXGL_CASE("polygons", edge_flag_arrays)
{
    Context context(16, 16);
    static const GLfloat corners[8] = {3.5f, 3.5f, 12.5f, 3.5f, 12.5f, 12.5f, 3.5f, 12.5f};
    static const GLboolean flags[4] = {GL_TRUE, GL_FALSE, GL_TRUE, GL_TRUE};
    primitive_view();
    glColor3f(1.0f, 1.0f, 1.0f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, corners);
    glEdgeFlagPointer(0, flags);
    glEnableClientState(GL_EDGE_FLAG_ARRAY);
    check(glIsEnabled(GL_EDGE_FLAG_ARRAY) == GL_TRUE && integer(GL_EDGE_FLAG_ARRAY_STRIDE) == 0, "it is enabled");
    GLvoid* pointer = nullptr;
    glGetPointerv(GL_EDGE_FLAG_ARRAY_POINTER, &pointer);
    check(pointer == flags, "and points at the flags");
    glDrawArrays(GL_QUADS, 0, 4);
    glFinish();
    check(window_pixel(context, 12, 6) == 0 && window_pixel(context, 5, 3) != 0, "glDrawArrays takes the flags");
    glNewList(1, GL_COMPILE);
    glDrawArrays(GL_QUADS, 0, 4);
    glEndList();
    glDisableClientState(GL_EDGE_FLAG_ARRAY);
    primitive_view();
    glCallList(1);
    glFinish();
    check(window_pixel(context, 12, 6) == 0 && window_pixel(context, 5, 3) != 0, "and a list keeps them");
    primitive_view();
    glDrawArrays(GL_QUADS, 0, 4);
    glFinish();
    check(window_pixel(context, 12, 6) != 0, "the current flag when the array is off");
    glEnableClientState(GL_EDGE_FLAG_ARRAY);
    primitive_view();
    glBegin(GL_QUADS);
    for (int index = 0; index < 4; ++index) {
        glArrayElement(index);
    }
    glEnd();
    glFinish();
    GLboolean edge = GL_TRUE;
    glGetBooleanv(GL_EDGE_FLAG, &edge);
    check(window_pixel(context, 12, 6) == 0 && edge == GL_TRUE, "glArrayElement sets the current flag");
    glEdgeFlagPointer(-1, flags);
    check(glGetError() == GL_INVALID_VALUE, "a negative stride");
    glPushClientAttrib(GL_CLIENT_VERTEX_ARRAY_BIT);
    glEdgeFlagPointer(4, corners);
    glDisableClientState(GL_EDGE_FLAG_ARRAY);
    glPopClientAttrib();
    glGetPointerv(GL_EDGE_FLAG_ARRAY_POINTER, &pointer);
    check(pointer == flags && glIsEnabled(GL_EDGE_FLAG_ARRAY) == GL_TRUE, "the client stack keeps the array");
    glInterleavedArrays(GL_V2F, 0, corners);
    check(glIsEnabled(GL_EDGE_FLAG_ARRAY) == GL_FALSE, "glInterleavedArrays turns it off");
    glDisableClientState(GL_VERTEX_ARRAY);
}

SXGL_CASE("polygons", stipple)
{
    Context context(16, 16);
    // A checkerboard: window pixel (x, y) is drawn when x + y is even.
    GLubyte checker[128];
    for (int row = 0; row < 32; ++row) {
        for (int byte = 0; byte < 4; ++byte) {
            checker[row * 4 + byte] = (row & 1) ? 0x55 : 0xaa;
        }
    }
    GLubyte back[128];
    glGetPolygonStipple(back);
    check(std::all_of(back, back + 128, [](GLubyte value) { return value == 0xff; }), "the initial stipple is solid");
    glPolygonStipple(checker);
    glEnable(GL_POLYGON_STIPPLE);
    primitive_view();
    glColor3f(1.0f, 1.0f, 1.0f);
    glRectf(0.0f, 0.0f, 16.0f, 16.0f);
    glFinish();
    bool ok = true;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            ok = ok && (window_pixel(context, x, y) != 0) == ((x + y) % 2 == 0);
        }
    }
    check(ok, "fragments follow the pattern in window coordinates");
    glViewport(3, 0, 13, 16);
    primitive_view();
    glRectf(0.0f, 0.0f, 16.0f, 16.0f);
    glFinish();
    check(window_pixel(context, 3, 0) == 0 && window_pixel(context, 4, 0) != 0, "not the viewport's");
    glViewport(0, 0, 16, 16);
    primitive_view();
    glBegin(GL_LINES);
    glVertex2f(0.0f, 4.5f);
    glVertex2f(16.0f, 4.5f);
    glEnd();
    glBegin(GL_POINTS);
    glVertex2f(1.5f, 1.5f);
    glEnd();
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glRectf(6.5f, 8.5f, 12.5f, 12.5f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glFinish();
    // The line ends in pixel 15's diamond, which it does not leave.
    check(lit_count(context, 0, 4, 14, 4) == 15 && window_pixel(context, 1, 1) != 0 &&
            lit_count(context, 6, 8, 11, 8) == 6, "points, lines and outlines are not stippled");
    glGetPolygonStipple(back);
    check(std::memcmp(back, checker, 128) == 0, "it is returned");
    glPixelStorei(GL_PACK_LSB_FIRST, 1);
    glGetPolygonStipple(back);
    check(back[0] == 0x55 && back[4] == 0xaa, "under the pack storage");
    glPixelStorei(GL_PACK_LSB_FIRST, 0);
    glPixelStorei(GL_UNPACK_LSB_FIRST, 1);
    glPolygonStipple(checker);
    glPixelStorei(GL_UNPACK_LSB_FIRST, 0);
    primitive_view();
    glRectf(0.0f, 0.0f, 16.0f, 16.0f);
    glFinish();
    check(window_pixel(context, 0, 0) == 0 && window_pixel(context, 1, 0) != 0, "and the unpack storage");
    glPushAttrib(GL_POLYGON_STIPPLE_BIT);
    glPolygonStipple(checker);
    glPopAttrib();
    glGetPolygonStipple(back);
    check(back[0] == 0x55, "GL_POLYGON_STIPPLE_BIT restores it");
    glNewList(1, GL_COMPILE);
    glPolygonStipple(checker);
    glEndList();
    glGetPolygonStipple(back);
    check(back[0] == 0x55, "a list holds it");
    glCallList(1);
    glGetPolygonStipple(back);
    check(back[0] == 0xaa, "and sets it");
    glDisable(GL_POLYGON_STIPPLE);
    primitive_view();
    glRectf(0.0f, 0.0f, 16.0f, 16.0f);
    glFinish();
    check(lit_count(context, 0, 0, 15, 15) == 256, "off, every fragment");
}

// --- Antialiasing (OpenGL 1.1 §§3.3.2, 3.4.2 and 3.5.6) ----------------------

SXGL_CASE("antialiasing", state_ranges_and_hints)
{
    Context context(4, 4);
    const GLenum caps[3] = {GL_POINT_SMOOTH, GL_LINE_SMOOTH, GL_POLYGON_SMOOTH};
    const GLenum hints[3] = {GL_POINT_SMOOTH_HINT, GL_LINE_SMOOTH_HINT, GL_POLYGON_SMOOTH_HINT};
    bool off = true;
    for (int index = 0; index < 3; ++index) {
        GLint hint = 0;
        glGetIntegerv(hints[index], &hint);
        off = off && !glIsEnabled(caps[index]) && hint == GL_DONT_CARE;
    }
    check(off, "smoothing starts off, its hints GL_DONT_CARE");
    GLfloat range[2] = {0, 0};
    GLfloat granularity = 0;
    glGetFloatv(GL_POINT_SIZE_RANGE, range);
    glGetFloatv(GL_POINT_SIZE_GRANULARITY, &granularity);
    check(range[0] == 1.0f && range[1] == 64.0f && granularity == 0.125f, "the point size range and granularity");
    glGetFloatv(GL_LINE_WIDTH_RANGE, range);
    glGetFloatv(GL_LINE_WIDTH_GRANULARITY, &granularity);
    check(range[0] == 1.0f && range[1] == 64.0f && granularity == 0.125f, "the line width range and granularity");
    glHint(GL_POLYGON_SMOOTH_HINT, GL_NICEST);
    GLint hint = 0;
    glGetIntegerv(GL_POLYGON_SMOOTH_HINT, &hint);
    check(hint == GL_NICEST && glGetError() == GL_NO_ERROR, "a smooth hint is kept");
    glHint(GL_LINE_SMOOTH_HINT, GL_LINE);
    check(glGetError() == GL_INVALID_ENUM, "a bad hint mode is GL_INVALID_ENUM");
    glPushAttrib(GL_POINT_BIT | GL_LINE_BIT | GL_POLYGON_BIT | GL_HINT_BIT);
    for (GLenum cap : caps) {
        glEnable(cap);
    }
    glHint(GL_POLYGON_SMOOTH_HINT, GL_FASTEST);
    glPopAttrib();
    glGetIntegerv(GL_POLYGON_SMOOTH_HINT, &hint);
    check(!glIsEnabled(GL_POINT_SMOOTH) && !glIsEnabled(GL_LINE_SMOOTH) && !glIsEnabled(GL_POLYGON_SMOOTH) &&
            hint == GL_NICEST, "the point, line, polygon and hint groups hold them");
    glPushAttrib(GL_ENABLE_BIT);
    glEnable(GL_LINE_SMOOTH);
    glPopAttrib();
    check(!glIsEnabled(GL_LINE_SMOOTH), "and the enable group");
}

// White over black with GL_SRC_ALPHA, GL_ONE: a pixel's red channel is its
// coverage, and a pixel drawn twice shows it.
void coverage_view(GLfloat grey)
{
    primitive_view();
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glColor4f(grey, grey, grey, 1.0f);
}

double coverage_sum(const Context& context)
{
    double sum = 0.0;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            sum += channel(window_pixel(context, x, y), 16) / 255.0;
        }
    }
    return sum;
}

SXGL_CASE("antialiasing", smooth_points)
{
    Context context(16, 16);
    coverage_view(1.0f);
    glEnable(GL_POINT_SMOOTH);
    glPointSize(4.0f);
    glBegin(GL_POINTS);
    glVertex2f(8.0f, 8.0f);
    glEnd();
    glFinish();
    const int corner = channel(window_pixel(context, 6, 6), 16);
    check(channel(window_pixel(context, 7, 7), 16) == 255 && channel(window_pixel(context, 8, 8), 16) == 255,
        "a pixel inside the disc is covered whole");
    check(corner > 0 && corner < 255 && channel(window_pixel(context, 9, 9), 16) == corner &&
            channel(window_pixel(context, 6, 9), 16) == corner && channel(window_pixel(context, 9, 6), 16) == corner,
        "the rim is partial, and symmetric");
    check(window_pixel(context, 5, 7) == 0 && window_pixel(context, 10, 8) == 0, "nothing past the radius");
    const double area = coverage_sum(context);
    check(area > 12.0 && area < 13.2, "the coverage adds up to the disc's area");
    glPointSize(4.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_POINTS);
    glVertex2f(8.0f, 8.0f);
    glEnd();
    glFinish();
    check(coverage_sum(context) > area + 2.0, "the size is not rounded");
    glDisable(GL_BLEND);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_POINTS);
    glVertex2f(8.0f, 8.0f);
    glEnd();
    glFinish();
    check(window_pixel(context, 6, 6) == 0xffffff, "coverage changes alpha only");
}

SXGL_CASE("antialiasing", smooth_lines)
{
    Context context(16, 16);
    coverage_view(1.0f);
    glEnable(GL_LINE_SMOOTH);
    glBegin(GL_LINES);
    glVertex2f(2.0f, 8.0f);
    glVertex2f(14.0f, 8.0f);
    glEnd();
    glFinish();
    bool half = true;
    for (int x = 2; x < 14; ++x) {
        half = half && near(channel(window_pixel(context, x, 7), 16), 0.5) &&
            near(channel(window_pixel(context, x, 8), 16), 0.5);
    }
    check(half, "a width-1 line between rows covers half of each");
    check(window_pixel(context, 1, 8) == 0 && window_pixel(context, 14, 8) == 0 && window_pixel(context, 8, 6) == 0,
        "the rectangle has no caps");
    glClear(GL_COLOR_BUFFER_BIT);
    glLineWidth(2.0f);
    glBegin(GL_LINES);
    glVertex2f(2.0f, 3.0f);
    glVertex2f(14.0f, 13.0f);
    glEnd();
    glFinish();
    const double area = coverage_sum(context);
    const double expected = 2.0 * std::sqrt(12.0 * 12.0 + 10.0 * 10.0);
    check(area > expected - 1.0 && area < expected + 1.0, "a slanted wide line covers its rectangle's area");
    glClear(GL_COLOR_BUFFER_BIT);
    glLineWidth(1.0f);
    glEnable(GL_LINE_STIPPLE);
    glLineStipple(1, 0x00ff);
    glBegin(GL_LINES);
    glVertex2f(2.0f, 8.0f);
    glVertex2f(14.0f, 8.0f);
    glEnd();
    glFinish();
    check(window_pixel(context, 9, 8) != 0 && window_pixel(context, 10, 8) == 0,
        "the stipple counts unit lengths along the line");
    glDisable(GL_LINE_STIPPLE);
}

SXGL_CASE("antialiasing", smooth_polygons)
{
    Context context(16, 16);
    coverage_view(0.25f);
    glEnable(GL_POLYGON_SMOOTH);
    glRectf(2.5f, 2.5f, 12.5f, 10.5f);
    glFinish();
    bool interior = true;
    for (int y = 3; y < 10; ++y) {
        for (int x = 3; x < 12; ++x) {
            interior = interior && window_pixel(context, x, y) == window_pixel(context, 5, 5);
        }
    }
    check(near(channel(window_pixel(context, 5, 5), 16), 0.25) && interior,
        "inside, each pixel once: no seam along the fan's diagonal");
    check(near(channel(window_pixel(context, 2, 6), 16), 0.125) && near(channel(window_pixel(context, 12, 6), 16), 0.125) &&
            near(channel(window_pixel(context, 7, 10), 16), 0.125) &&
            near(channel(window_pixel(context, 2, 2), 16), 0.0625),
        "edges half covered, corners a quarter");
    check(window_pixel(context, 1, 6) == 0 && window_pixel(context, 13, 6) == 0, "nothing beyond");
    glClear(GL_COLOR_BUFFER_BIT);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glBegin(GL_TRIANGLES);
    glColor4f(0.25f, 0.25f, 0.25f, 1.0f);
    glVertex2f(1.3f, 1.7f);
    glVertex2f(14.6f, 3.2f);
    glVertex2f(6.1f, 14.4f);
    glEnd();
    glFinish();
    const double area = coverage_sum(context) * 4.0;
    const double expected = 0.5 * std::fabs((14.6 - 1.3) * (14.4 - 1.7) - (6.1 - 1.3) * (3.2 - 1.7));
    check(area > expected - 1.5 && area < expected + 1.5, "a triangle's coverage adds up to its area");
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_BLEND);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.6f);
    glColor3f(1.0f, 1.0f, 1.0f);
    glRectf(2.5f, 2.5f, 12.5f, 10.5f);
    glFinish();
    check(window_pixel(context, 2, 6) == 0 && window_pixel(context, 5, 5) == 0xffffff,
        "the alpha test sees the coverage");
    glDisable(GL_ALPHA_TEST);
    glClear(GL_COLOR_BUFFER_BIT);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glRectf(2.5f, 2.5f, 12.5f, 10.5f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glFinish();
    check(window_pixel(context, 2, 6) == 0xffffff, "an outline is a line, which GL_POLYGON_SMOOTH leaves alone");
    check(glGetError() == GL_NO_ERROR, "no error");
}

// --- The framebuffer (OpenGL 1.1 §§4.1.7, 4.2 and 4.3) ----------------------

SXGL_CASE("4.2: framebuffer", buffers_accumulation_and_index_state)
{
    Context context(16, 16);
    GLint value = 0;
    glGetIntegerv(GL_DRAW_BUFFER, &value);
    check(value == GL_BACK, "the draw buffer starts as the back");
    glGetIntegerv(GL_READ_BUFFER, &value);
    check(value == GL_BACK, "and the read buffer");
    GLboolean flag = GL_FALSE;
    glGetBooleanv(GL_DOUBLEBUFFER, &flag);
    check(flag == GL_TRUE, "the pixel format is double-buffered");
    check(glIsEnabled(GL_DITHER) && !glIsEnabled(GL_COLOR_LOGIC_OP) && !glIsEnabled(GL_INDEX_LOGIC_OP),
        "dithering starts on, the logic ops off");

    primitive_view();
    glColor3f(1.0f, 1.0f, 1.0f);
    glDrawBuffer(GL_NONE);
    glRectf(0.0f, 0.0f, 8.0f, 8.0f);
    glClearColor(0.0f, 0.0f, 1.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    check(window_pixel(context, 2, 2) == 0 && window_pixel(context, 12, 12) == 0, "GL_NONE writes no colour");
    for (GLenum mode : {GL_FRONT, GL_BACK, GL_LEFT, GL_FRONT_LEFT, GL_BACK_LEFT, GL_FRONT_AND_BACK}) {
        glDrawBuffer(mode);
    }
    glRectf(0.0f, 0.0f, 8.0f, 8.0f);
    glFinish();
    check(window_pixel(context, 2, 2) == 0xffffff && glGetError() == GL_NO_ERROR, "the front and back name the image");
    glDrawBuffer(GL_RIGHT);
    check(glGetError() == GL_INVALID_OPERATION, "there is no right buffer");
    glDrawBuffer(GL_AUX0);
    check(glGetError() == GL_INVALID_OPERATION, "nor an auxiliary one");
    glDrawBuffer(GL_TEXTURE_2D);
    check(glGetError() == GL_INVALID_ENUM, "a draw buffer that is no buffer is GL_INVALID_ENUM");
    glReadBuffer(GL_FRONT);
    glGetIntegerv(GL_READ_BUFFER, &value);
    check(value == GL_FRONT && glGetError() == GL_NO_ERROR, "the read buffer is kept");
    glReadBuffer(GL_NONE);
    check(glGetError() == GL_INVALID_ENUM, "GL_NONE cannot be read");
    glReadBuffer(GL_BACK_RIGHT);
    check(glGetError() == GL_INVALID_OPERATION, "nor a right buffer");
    GLubyte read[4] = {0, 0, 0, 0};
    glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, read);
    check(read[0] == 255 && read[2] == 255, "pixels are read from the image");

    glAccum(GL_ACCUM, 0.5f);
    check(glGetError() == GL_INVALID_OPERATION, "glAccum with no accumulation buffer is GL_INVALID_OPERATION");
    glAccum(GL_TEXTURE_2D, 0.5f);
    check(glGetError() == GL_INVALID_ENUM, "a bad accumulation operation is GL_INVALID_ENUM");
    glClearAccum(2.0f, -2.0f, 0.5f, 0.0f);
    GLfloat accum[4] = {0, 0, 0, 0};
    glGetFloatv(GL_ACCUM_CLEAR_VALUE, accum);
    check(accum[0] == 1.0f && accum[1] == -1.0f && accum[2] == 0.5f && accum[3] == 0.0f,
        "the accumulation clear value is clamped to [-1, 1]");
    glClear(GL_ACCUM_BUFFER_BIT);
    check(glGetError() == GL_NO_ERROR, "clearing the absent accumulation buffer does nothing");
    glIndexMask(5u);
    glClearIndex(3.5f);
    GLfloat index = 0.0f;
    glGetIntegerv(GL_INDEX_WRITEMASK, &value);
    glGetFloatv(GL_INDEX_CLEAR_VALUE, &index);
    check(value == 5 && index == 3.5f, "the colour index state is kept");

    glPushAttrib(GL_COLOR_BUFFER_BIT | GL_PIXEL_MODE_BIT | GL_ACCUM_BUFFER_BIT);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_BACK);
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_XOR);
    glIndexMask(0u);
    glClearAccum(0.0f, 0.0f, 0.0f, 0.0f);
    glPopAttrib();
    GLint draw = 0, read_buffer = 0, op = 0;
    glGetIntegerv(GL_DRAW_BUFFER, &draw);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glGetIntegerv(GL_LOGIC_OP_MODE, &op);
    glGetIntegerv(GL_INDEX_WRITEMASK, &value);
    glGetFloatv(GL_ACCUM_CLEAR_VALUE, accum);
    check(draw == GL_FRONT_AND_BACK && read_buffer == GL_FRONT && op == GL_COPY && value == 5 && accum[0] == 1.0f &&
            !glIsEnabled(GL_COLOR_LOGIC_OP),
        "the colour buffer, pixel mode and accumulation groups hold them");
    check(glGetError() == GL_NO_ERROR, "no error");
}

SXGL_CASE("4.1.7: logic operations", every_operation_on_rgb)
{
    Context context(16, 16);
    const uint32_t s = 0xf03caa;
    const uint32_t d = 0x3355cc;
    const GLenum ops[16] = {GL_CLEAR, GL_AND, GL_AND_REVERSE, GL_COPY, GL_AND_INVERTED, GL_NOOP, GL_XOR, GL_OR,
        GL_NOR, GL_EQUIV, GL_INVERT, GL_OR_REVERSE, GL_COPY_INVERTED, GL_OR_INVERTED, GL_NAND, GL_SET};
    const uint32_t expected[16] = {0u, s & d, s & ~d, s, ~s & d, d, s ^ d, s | d, ~(s | d), ~(s ^ d), ~d, s | ~d, ~s,
        ~s | d, ~(s & d), ~0u};
    primitive_view();
    glEnable(GL_COLOR_LOGIC_OP);
    // Blending is replaced, not combined.
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    bool every = true;
    for (int index = 0; index < 16; ++index) {
        glLogicOp(GL_COPY);
        glColor3ub(0x33, 0x55, 0xcc);
        glRectf((float)index, 0.0f, (float)index + 1.0f, 1.0f);
        glLogicOp(ops[index]);
        glColor3ub(0xf0, 0x3c, 0xaa);
        glRectf((float)index, 0.0f, (float)index + 1.0f, 1.0f);
    }
    glFinish();
    for (int index = 0; index < 16; ++index) {
        every = every && window_pixel(context, index, 0) == (expected[index] & 0xffffffu);
    }
    check(every, "each of the 16 operations combines the colour with the buffer");
    glDisable(GL_COLOR_LOGIC_OP);
    glColor3ub(0x10, 0x10, 0x10);
    glRectf(0.0f, 0.0f, 1.0f, 1.0f);
    glFinish();
    check(window_pixel(context, 0, 0) == 0x101010, "off, blending is back");
    // min(As, 1 - Ad) with destination alpha 1: the source adds nothing.
    glBlendFunc(GL_SRC_ALPHA_SATURATE, GL_ONE);
    glColor3ub(0xff, 0xff, 0xff);
    glRectf(0.0f, 0.0f, 1.0f, 1.0f);
    glFinish();
    check(window_pixel(context, 0, 0) == 0x101010 && glGetError() == GL_NO_ERROR,
        "GL_SRC_ALPHA_SATURATE is a source factor, zero without destination alpha");
    glBlendFunc(GL_ONE, GL_SRC_ALPHA_SATURATE);
    check(glGetError() == GL_INVALID_ENUM, "and not a destination one");
    glLogicOp(GL_INVERT + 0x10);
    check(glGetError() == GL_INVALID_ENUM, "an unknown operation is GL_INVALID_ENUM");
    glNewList(1, GL_COMPILE);
    glLogicOp(GL_NAND);
    glEndList();
    GLint op = 0;
    glGetIntegerv(GL_LOGIC_OP_MODE, &op);
    check(op == GL_SET, "a list holds it");
    glCallList(1);
    glGetIntegerv(GL_LOGIC_OP_MODE, &op);
    check(op == GL_NAND && glGetError() == GL_NO_ERROR, "and sets it");
}

// --- Evaluators (OpenGL 1.1 §5.1) --------------------------------------------

SXGL_CASE("5.1: evaluators", curves_state_and_errors)
{
    Context context(16, 16);
    GLint value = 0;
    glGetIntegerv(GL_MAX_EVAL_ORDER, &value);
    check(value >= 8, "GL_MAX_EVAL_ORDER is at least 8");
    GLfloat values[16] = {};
    glGetMapfv(GL_MAP1_VERTEX_4, GL_COEFF, values);
    check(values[0] == 0.0f && values[3] == 1.0f, "an undefined map is its initial point");
    glGetMapfv(GL_MAP2_COLOR_4, GL_DOMAIN, values);
    check(values[0] == 0.0f && values[1] == 1.0f && values[2] == 0.0f && values[3] == 1.0f, "and the unit domain");
    glGetIntegerv(GL_MAP1_GRID_SEGMENTS, &value);
    check(value == 1 && !glIsEnabled(GL_MAP1_VERTEX_3) && !glIsEnabled(GL_AUTO_NORMAL), "the grid has one segment");

    const GLfloat curve[9] = {2, 2, 0, 8, 14, 0, 14, 2, 0};
    glMap1f(GL_MAP2_VERTEX_3, 0, 1, 3, 3, curve);
    check(glGetError() == GL_INVALID_ENUM, "a 2D target for glMap1 is GL_INVALID_ENUM");
    glMap1f(GL_MAP1_VERTEX_3, 1, 1, 3, 3, curve);
    check(glGetError() == GL_INVALID_VALUE, "an empty domain is GL_INVALID_VALUE");
    glMap1f(GL_MAP1_VERTEX_3, 0, 1, 2, 3, curve);
    check(glGetError() == GL_INVALID_VALUE, "a stride shorter than a point is GL_INVALID_VALUE");
    glMap1f(GL_MAP1_VERTEX_3, 0, 1, 3, 0, curve);
    check(glGetError() == GL_INVALID_VALUE, "order 0 is GL_INVALID_VALUE");
    glMap1f(GL_MAP1_VERTEX_3, 0, 1, 3, 3, curve);
    GLint order = 0;
    glGetMapiv(GL_MAP1_VERTEX_3, GL_ORDER, &order);
    glGetMapfv(GL_MAP1_VERTEX_3, GL_COEFF, values);
    check(order == 3 && values[3] == 8.0f && values[4] == 14.0f && glGetError() == GL_NO_ERROR,
        "the map is kept and returned");

    primitive_view();
    glEnable(GL_MAP1_VERTEX_3);
    const GLfloat red_to_blue[8] = {1, 0, 0, 1, 0, 0, 1, 1};
    glMap1f(GL_MAP1_COLOR_4, 0, 1, 4, 2, red_to_blue);
    glEnable(GL_MAP1_COLOR_4);
    glColor3f(0.0f, 1.0f, 0.0f);
    glBegin(GL_POINTS);
    glEvalCoord1f(0.5f);
    glEnd();
    glFinish();
    const uint32_t middle = window_pixel(context, 8, 8);
    check(near(channel(middle, 16), 0.5) && channel(middle, 8) == 0 && near(channel(middle, 0), 0.5),
        "the curve's point, coloured by the colour map");
    GLfloat current[4] = {};
    glGetFloatv(GL_CURRENT_COLOR, current);
    check(current[0] == 0.0f && current[1] == 1.0f, "evaluation leaves the current colour alone");
    glDisable(GL_MAP1_COLOR_4);

    glClear(GL_COLOR_BUFFER_BIT);
    glMapGrid1f(4, 0.0f, 1.0f);
    glEvalMesh1(GL_POINT, 0, 4);
    glFinish();
    check(lit_count(context, 0, 0, 15, 15) == 5 && window_pixel(context, 2, 2) != 0 &&
            window_pixel(context, 14, 2) != 0 && window_pixel(context, 8, 8) != 0,
        "glEvalMesh1 evaluates the grid's points, ends included");
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_POINTS);
    glEvalPoint1(2);
    glEnd();
    glFinish();
    check(lit_count(context, 0, 0, 15, 15) == 1 && window_pixel(context, 8, 8) != 0, "glEvalPoint1 is one grid point");
    glEvalMesh1(GL_FILL, 0, 4);
    check(glGetError() == GL_INVALID_ENUM, "glEvalMesh1 takes points or lines");
    glBegin(GL_POINTS);
    glEvalMesh1(GL_POINT, 0, 4);
    glEnd();
    check(glGetError() == GL_INVALID_OPERATION, "glEvalMesh1 inside glBegin is GL_INVALID_OPERATION");
    glMapGrid1f(0, 0.0f, 1.0f);
    check(glGetError() == GL_INVALID_VALUE, "a grid of no segments is GL_INVALID_VALUE");

    // A list holds the map and the mesh.
    const GLfloat line[6] = {1, 12.5f, 0, 15, 12.5f, 0};
    glNewList(1, GL_COMPILE);
    glMap1f(GL_MAP1_VERTEX_3, 0, 1, 3, 2, line);
    glEvalMesh1(GL_LINE, 0, 4);
    glEndList();
    glGetMapiv(GL_MAP1_VERTEX_3, GL_ORDER, &order);
    check(order == 3, "compiling does not define the map");
    glClear(GL_COLOR_BUFFER_BIT);
    glCallList(1);
    glFinish();
    glGetMapiv(GL_MAP1_VERTEX_3, GL_ORDER, &order);
    check(order == 2 && lit_count(context, 0, 12, 15, 12) >= 13 && glGetError() == GL_NO_ERROR,
        "calling it defines the map and draws the mesh");
}

SXGL_CASE("5.1: evaluators", surfaces_and_automatic_normals)
{
    Context context(16, 16);
    primitive_view();
    // A bilinear patch: u along x, v along y.
    const GLfloat patch[12] = {2, 2, 0, 2, 14, 0, 14, 2, 0, 14, 14, 0};
    glMap2f(GL_MAP2_VERTEX_3, 0, 1, 6, 2, 0, 1, 3, 2, patch);
    glEnable(GL_MAP2_VERTEX_3);
    glMapGrid2f(6, 0.0f, 1.0f, 6, 0.0f, 1.0f);
    GLfloat domain[4] = {};
    GLint segments[2] = {};
    glGetFloatv(GL_MAP2_GRID_DOMAIN, domain);
    glGetIntegerv(GL_MAP2_GRID_SEGMENTS, segments);
    check(domain[1] == 1.0f && domain[3] == 1.0f && segments[0] == 6 && segments[1] == 6, "the 2D grid is kept");
    glColor3f(1.0f, 1.0f, 1.0f);
    glEvalMesh2(GL_FILL, 0, 6, 0, 6);
    glFinish();
    check(lit_count(context, 2, 2, 13, 13) == 144 && lit_count(context, 0, 0, 15, 15) == 144,
        "glEvalMesh2 fills the patch, exactly");
    // Lines through pixel centres, every two pixels from 2.5.
    const GLfloat centred[12] = {2.5f, 2.5f, 0, 2.5f, 14.5f, 0, 14.5f, 2.5f, 0, 14.5f, 14.5f, 0};
    glMap2f(GL_MAP2_VERTEX_3, 0, 1, 6, 2, 0, 1, 3, 2, centred);
    glClear(GL_COLOR_BUFFER_BIT);
    glEvalMesh2(GL_LINE, 0, 6, 0, 6);
    glFinish();
    check(window_pixel(context, 4, 9) != 0 && window_pixel(context, 9, 6) != 0 && window_pixel(context, 5, 5) == 0,
        "and draws its grid lines");
    glMap2f(GL_MAP2_VERTEX_3, 0, 1, 6, 2, 0, 1, 3, 2, patch);

    // Lit from +z: the automatic normal faces it one way round and not the
    // other, and replaces the current normal only while evaluating.
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    const GLfloat from_front[4] = {0, 0, 1, 0};
    glLightfv(GL_LIGHT0, GL_POSITION, from_front);
    glNormal3f(0.0f, 0.0f, -1.0f);
    glEnable(GL_AUTO_NORMAL);
    glClear(GL_COLOR_BUFFER_BIT);
    glEvalMesh2(GL_FILL, 0, 6, 0, 6);
    glFinish();
    const int facing = channel(window_pixel(context, 8, 8), 16);
    const GLfloat flipped[12] = {2, 2, 0, 14, 2, 0, 2, 14, 0, 14, 14, 0};
    glMap2f(GL_MAP2_VERTEX_3, 0, 1, 6, 2, 0, 1, 3, 2, flipped);
    glClear(GL_COLOR_BUFFER_BIT);
    glEvalMesh2(GL_FILL, 0, 6, 0, 6);
    glFinish();
    const int away = channel(window_pixel(context, 8, 8), 16);
    GLfloat normal[3] = {};
    glGetFloatv(GL_CURRENT_NORMAL, normal);
    check(facing > 150 && away < 80, "GL_AUTO_NORMAL takes the cross product of the partial derivatives");
    check(normal[2] == -1.0f, "and leaves the current normal alone");
    glDisable(GL_AUTO_NORMAL);
    const GLfloat towards[12] = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
    glMap2f(GL_MAP2_NORMAL, 0, 1, 6, 2, 0, 1, 3, 2, towards);
    glEnable(GL_MAP2_NORMAL);
    glClear(GL_COLOR_BUFFER_BIT);
    glEvalMesh2(GL_FILL, 0, 6, 0, 6);
    glFinish();
    check(channel(window_pixel(context, 8, 8), 16) > 150, "without it, the normal map is evaluated");
    glDisable(GL_LIGHTING);

    glPushAttrib(GL_EVAL_BIT);
    glDisable(GL_MAP2_VERTEX_3);
    glEnable(GL_AUTO_NORMAL);
    glMapGrid2f(2, 0.0f, 1.0f, 3, 0.0f, 1.0f);
    glPopAttrib();
    glGetIntegerv(GL_MAP2_GRID_SEGMENTS, segments);
    check(glIsEnabled(GL_MAP2_VERTEX_3) && !glIsEnabled(GL_AUTO_NORMAL) && segments[0] == 6,
        "GL_EVAL_BIT holds the enables and the grid");
    glPushAttrib(GL_ENABLE_BIT);
    glDisable(GL_MAP2_NORMAL);
    glPopAttrib();
    check(glIsEnabled(GL_MAP2_NORMAL), "and GL_ENABLE_BIT the enables");
    glEvalMesh2(GL_LINE_STRIP, 0, 1, 0, 1);
    check(glGetError() == GL_INVALID_ENUM, "glEvalMesh2 takes points, lines or fill");
    glMap2f(GL_MAP2_VERTEX_3, 0, 1, 2, 2, 0, 1, 3, 2, patch);
    check(glGetError() == GL_INVALID_VALUE, "a short u stride is GL_INVALID_VALUE");
    double points[12];
    for (int index = 0; index < 12; ++index) {
        points[index] = patch[index];
    }
    glMap2d(GL_MAP2_VERTEX_3, 0, 1, 6, 2, 0, 1, 3, 2, points);
    GLdouble coefficients[12] = {};
    glGetMapdv(GL_MAP2_VERTEX_3, GL_COEFF, coefficients);
    check(coefficients[3] == 2.0 && coefficients[4] == 14.0 && glGetError() == GL_NO_ERROR,
        "glMap2d and glGetMapdv");
}

// --- Selection and feedback (OpenGL 1.1 §§5.2 and 5.3) ----------------------

bool depth_near(GLuint got, double z)
{
    const double want = z * 4294967295.0;
    return (double)got > want - 512.0 && (double)got < want + 512.0;
}

SXGL_CASE("5.2: selection", hit_records_name_stack_and_errors)
{
    Context context(16, 16);
    primitive_view();
    glClearColor(0.0f, 0.0f, 1.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    GLuint buffer[64] = {};
    glRenderMode(GL_SELECT);
    check(glGetError() == GL_INVALID_OPERATION, "selection needs a buffer");
    glSelectBuffer(64, buffer);
    GLint value = 0;
    check(glRenderMode(GL_SELECT) == 0, "leaving GL_RENDER returns 0");
    glGetIntegerv(GL_RENDER_MODE, &value);
    check(value == GL_SELECT, "the mode is kept");
    glSelectBuffer(64, buffer);
    check(glGetError() == GL_INVALID_OPERATION, "the buffer cannot change in selection mode");
    glInitNames();
    glLoadName(1);
    check(glGetError() == GL_INVALID_OPERATION, "glLoadName on an empty stack is GL_INVALID_OPERATION");
    glPopName();
    check(glGetError() == GL_STACK_UNDERFLOW, "glPopName on an empty stack underflows");
    glPushName(0);
    glLoadName(1);
    glColor3f(1.0f, 1.0f, 1.0f);
    glRectf(2.0f, 2.0f, 6.0f, 6.0f);
    glLoadName(2);
    glBegin(GL_POINTS);
    glVertex3f(20.0f, 20.0f, 0.0f);
    glEnd();
    glLoadName(3);
    glBegin(GL_LINES);
    glVertex3f(1.0f, 8.0f, 0.5f);
    glVertex3f(15.0f, 8.0f, -0.5f);
    glEnd();
    glPushName(7);
    glRasterPos2f(4.0f, 4.0f);
    glGetIntegerv(GL_NAME_STACK_DEPTH, &value);
    check(value == 2, "the name stack's depth");
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT_AND_BACK);
    glLoadName(9);
    glRectf(2.0f, 2.0f, 6.0f, 6.0f);
    glDisable(GL_CULL_FACE);
    const GLint hits = glRenderMode(GL_RENDER);
    check(hits == 3, "a record for each name set that something hit");
    check(buffer[0] == 1 && depth_near(buffer[1], 0.5) && depth_near(buffer[2], 0.5) && buffer[3] == 1,
        "the rectangle's record: one name, its depths");
    check(buffer[4] == 1 && depth_near(buffer[5], 0.25) && depth_near(buffer[6], 0.75) && buffer[7] == 3,
        "the line's: the nearest and farthest depth it reaches; the clipped point has none");
    check(buffer[8] == 2 && depth_near(buffer[9], 0.5) && buffer[11] == 3 && buffer[12] == 7,
        "a valid raster position hits, under the whole stack; a culled polygon does not");
    glFinish();
    check(window_pixel(context, 3, 3) == 0x0000ff && window_pixel(context, 8, 8) == 0x0000ff,
        "selection draws nothing");

    glPushName(5);
    glGetIntegerv(GL_NAME_STACK_DEPTH, &value);
    check(value == 0 && glGetError() == GL_NO_ERROR, "outside selection the name stack is left alone");
    glSelectBuffer(3, buffer);
    glRenderMode(GL_SELECT);
    glPushName(4);
    glRectf(2.0f, 2.0f, 6.0f, 6.0f);
    check(glRenderMode(GL_RENDER) == -1, "a record that does not fit makes glRenderMode return -1");
    glSelectBuffer(64, buffer);
    glRenderMode(GL_SELECT);
    for (int index = 0; index < 64; ++index) {
        glPushName((GLuint)index);
    }
    check(glGetError() == GL_NO_ERROR, "the stack holds 64 names");
    glPushName(64);
    check(glGetError() == GL_STACK_OVERFLOW, "and no more");
    glRenderMode(GL_RENDER);
    glGetIntegerv(GL_MAX_NAME_STACK_DEPTH, &value);
    check(value == 64, "GL_MAX_NAME_STACK_DEPTH");
    glRenderMode(GL_LINE);
    check(glGetError() == GL_INVALID_ENUM, "an unknown mode is GL_INVALID_ENUM");
    GLvoid* pointer = nullptr;
    glGetPointerv(GL_SELECTION_BUFFER_POINTER, &pointer);
    glGetIntegerv(GL_SELECTION_BUFFER_SIZE, &value);
    check(pointer == buffer && value == 64, "the buffer is queried");
    glNewList(1, GL_COMPILE);
    glPushName(3);
    glEndList();
    glRenderMode(GL_SELECT);
    glCallList(1);
    glGetIntegerv(GL_NAME_STACK_DEPTH, &value);
    glRenderMode(GL_RENDER);
    check(value == 1, "a list holds the name stack commands");
}

SXGL_CASE("5.3: feedback", tokens_and_vertices)
{
    Context context(16, 16);
    primitive_view();
    GLfloat buffer[128] = {};
    glFeedbackBuffer(128, GL_LINE, buffer);
    check(glGetError() == GL_INVALID_ENUM, "an unknown feedback type is GL_INVALID_ENUM");
    glFeedbackBuffer(128, GL_3D_COLOR, buffer);
    glRenderMode(GL_FEEDBACK);
    glClearColor(0.0f, 0.0f, 1.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(1.0f, 0.0f, 0.0f);
    glBegin(GL_POINTS);
    glVertex3f(4.0f, 5.0f, 0.0f);
    glEnd();
    glPassThrough(42.0f);
    glColor3f(0.0f, 1.0f, 0.0f);
    glBegin(GL_LINE_STRIP);
    glVertex2f(1.0f, 1.0f);
    glVertex2f(3.0f, 1.0f);
    glVertex2f(3.0f, 3.0f);
    glEnd();
    glBegin(GL_TRIANGLES);
    glVertex2f(-2.0f, 2.0f);
    glVertex2f(6.0f, 2.0f);
    glVertex2f(6.0f, 10.0f);
    glEnd();
    glRasterPos2f(3.0f, 3.0f);
    glBitmap(0, 0, 0.0f, 0.0f, 1.0f, 0.0f, nullptr);
    const GLint count = glRenderMode(GL_RENDER);
    // A 3D_COLOR vertex is x, y, z and RGBA.
    const GLfloat point[8] = {(GLfloat)GL_POINT_TOKEN, 4, 5, 0.5f, 1, 0, 0, 1};
    check(std::memcmp(buffer, point, sizeof(point)) == 0, "a point: its token, window position, depth and colour");
    check(buffer[8] == (GLfloat)GL_PASS_THROUGH_TOKEN && buffer[9] == 42.0f, "glPassThrough's marker");
    check(buffer[10] == (GLfloat)GL_LINE_RESET_TOKEN && buffer[11] == 1.0f && buffer[18] == 3.0f &&
            buffer[25] == (GLfloat)GL_LINE_TOKEN && buffer[26] == 3.0f && buffer[34] == 3.0f,
        "a strip: the first segment resets the stipple, the next does not");
    // The triangle loses its corner left of x = 0: four vertices.
    check(buffer[40] == (GLfloat)GL_POLYGON_TOKEN && buffer[41] == 4.0f, "a clipped polygon, whole");
    check(buffer[42 + 4 * 7] == (GLfloat)GL_BITMAP_TOKEN && buffer[42 + 4 * 7 + 1] == 3.0f,
        "a bitmap: its token and the raster position");
    check(count == 42 + 4 * 7 + 8, "glRenderMode returns how many values it wrote");
    GLfloat raster[4] = {};
    glGetFloatv(GL_CURRENT_RASTER_POSITION, raster);
    check(raster[0] == 4.0f, "the bitmap still moves the raster position");
    glFinish();
    check(window_pixel(context, 0, 0) == 0 && lit_count(context, 0, 0, 15, 15) == 0,
        "feedback draws nothing, and glClear clears nothing");

    glFeedbackBuffer(128, GL_4D_COLOR_TEXTURE, buffer);
    glRenderMode(GL_FEEDBACK);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glTexCoord4f(0.25f, 0.5f, 0.0f, 2.0f);
    glRectf(2.0f, 2.0f, 6.0f, 6.0f);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    const GLint outline = glRenderMode(GL_RENDER);
    // 4D_COLOR_TEXTURE: x, y, z, w, RGBA, STRQ: 12 values a vertex.
    check(outline == 4 * (1 + 2 * 12) && buffer[0] == (GLfloat)GL_LINE_RESET_TOKEN &&
            buffer[25] == (GLfloat)GL_LINE_TOKEN && buffer[4] == 1.0f && buffer[9] == 0.25f && buffer[12] == 2.0f,
        "a polygon drawn as lines feeds back its edges, with w and texture coordinates");
    glFeedbackBuffer(4, GL_2D, buffer);
    glRenderMode(GL_FEEDBACK);
    glRectf(2.0f, 2.0f, 6.0f, 6.0f);
    check(glRenderMode(GL_RENDER) == -1, "values that do not fit make glRenderMode return -1");
    GLvoid* pointer = nullptr;
    GLint value = 0;
    glGetPointerv(GL_FEEDBACK_BUFFER_POINTER, &pointer);
    glGetIntegerv(GL_FEEDBACK_BUFFER_TYPE, &value);
    check(pointer == buffer && value == GL_2D && glGetError() == GL_NO_ERROR, "the buffer is queried");
}

} // namespace

int main()
{
    const char* section = nullptr;
    for (const Case& entry : cases()) {
        if (section == nullptr || std::strcmp(section, entry.section) != 0) {
            section = entry.section;
            std::printf("%s\n", section);
        }
        std::printf(" %s\n", entry.name);
        entry.run();
    }
    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
