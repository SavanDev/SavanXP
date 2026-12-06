/* Exercise the real portable engine, including every stream split and refusal
 * before a host callback can touch an invalid resource. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../subsystems/linux/x11/x11.h"

static unsigned char output[131072];
static size_t used;
static int maps, destroys, presents;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "x11: line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static int send_output(void* h, const void* p, size_t n) { (void)h; CHECK(used + n <= sizeof(output)); memcpy(output + used, p, n); used += n; return 0; }
static int map(void* h, struct sx11_window* w) { (void)h; CHECK(w->bitmap.pixels != 0); ++maps; return 0; }
static void destroy(void* h, struct sx11_window* w) { (void)h; (void)w; ++destroys; }
static void present(void* h, struct sx11_window* w) { (void)h; (void)w; ++presents; }
static void w16(unsigned char* p, unsigned v) { p[0] = v; p[1] = v >> 8; }
static void w32(unsigned char* p, unsigned v) { w16(p, v); w16(p + 2, v >> 16); }
static uint32_t clock_ms(void* h) { (void)h; return 12345; }
static struct sx11_ops ops = {send_output, map, destroy, present, 0, clock_ms};
static void start(struct sx11_client* c) {
    sx11_init(c, &ops, 0, 640, 480); used = 0;
    unsigned char setup[12] = {'l', 0, 11};
    for (unsigned i = 0; i < 12; ++i) CHECK(!sx11_feed(c, setup + i, 1));
    CHECK(used == 136 && output[0] == 1 && !sx11_finish(c)); used = 0;
}
static void create(unsigned char p[40], unsigned id) {
    memset(p, 0, 40); p[0] = 1; w16(p + 2, 10); w32(p + 4, id); w32(p + 8, SX11_ROOT);
    w16(p + 16, 200); w16(p + 18, 150); w32(p + 28, 2 | (1u << 11)); w32(p + 32, 0xffffff);
    w32(p + 36, (1u << 15) | (1u << 17));
}
static void test_input(struct sx11_client* c) {
    const unsigned top = 0x200001, child = 0x200002;
    const unsigned mask = 0x620032; // Xt's startup mask
    unsigned char p[40], map_req[8] = {8, 0, 2};
    start(c); create(p, top); w32(p + 36, mask);
    CHECK(!sx11_feed(c, p, sizeof(p)) && !used);
    create(p, child); w32(p + 8, top); w16(p + 12, 20); w16(p + 14, 10);
    w16(p + 16, 60); w16(p + 18, 30); w32(p + 36, 0x31);
    CHECK(!sx11_feed(c, p, sizeof(p)) && !used);
    w32(map_req + 4, top); CHECK(!sx11_feed(c, map_req, sizeof(map_req)));
    w32(map_req + 4, child); CHECK(!sx11_feed(c, map_req, sizeof(map_req)));
    CHECK(used == 32); used = 0;
    CHECK(!sx11_input_snapshot(c, top, 101, 101, 100, 100, 1, 1, 0x100, 42));
    CHECK(used == 64 && output[0] == 9 && output[4] == 1 && output[32] == 7);
    CHECK(output[34] == 4 && output[36] == 42 && output[52] == 101);
    CHECK(output[56] == 1 && output[61] == 1 && output[63] == 3);
    used = 0;
    CHECK(!sx11_input_snapshot(c, top, 123, 114, 100, 100, 1, 1, 0, 43));
    CHECK(used == 64 && output[0] == 8 && output[1] == 2 && output[16] == 2);
    CHECK(output[32] == 7 && output[33] == 0 && output[44] == 2);
    CHECK(output[56] == 3 && output[58] == 4);
    used = 0;
    CHECK(!sx11_input_snapshot(c, top, 123, 114, 100, 100, 1, 1, 0, 44) && !used);
    const uint8_t a = sx11_ascii_keycode('A');
    CHECK(a == 'a' && sx11_ascii_keycode('!') == '1' && sx11_ascii_keycode(0xf1) == 0);
    CHECK(!sx11_key(c, a, 1, 1, 45));
    CHECK(used == 32 && output[0] == 2 && output[1] == 'a' && output[12] == 2 && output[28] == 1 && output[30] == 1);
    CHECK(!sx11_key(c, a, 0, 1, 46));
    CHECK(used == 64 && output[32] == 3 && output[44] == 1 && output[48] == 2); // propagates
    used = 0;
    CHECK(!sx11_input_snapshot(c, top, 123, 114, 100, 100, 0, 0, 0, 47)); // another native window occludes us
    CHECK(used == 96 && output[0] == 10 && output[32] == 8 && output[64] == 8);
    CHECK(!sx11_key(c, a, 0, 0, 48) && used == 96); // not focused
    unsigned char mapping[8] = {101, 0, 2, 0, 'a', 1};
    used = 0; CHECK(!sx11_feed(c, mapping, sizeof(mapping)));
    CHECK(used == 40 && output[1] == 2 && output[32] == 'a' && output[36] == 'A');
    mapping[4] = 255; mapping[5] = 2; used = 0;
    CHECK(!sx11_feed(c, mapping, sizeof(mapping)) && used == 32 && output[1] == 2);
    unsigned char modifiers[4] = {119, 0, 1, 0}; used = 0;
    CHECK(!sx11_feed(c, modifiers, sizeof(modifiers)) && used == 40 && output[32] == 132 && output[34] == 133);
    sx11_destroy(c);
    maps = destroys = presents = 0;
}
static unsigned wire16(const unsigned char* p) { return p[0] | p[1] << 8; }
static unsigned wire32(const unsigned char* p) { return wire16(p) | wire16(p + 2) << 16u; }
static void open_font(struct sx11_client* c, unsigned fid, const char* name) {
    unsigned char req[100] = {45};
    const size_t n = strlen(name), len = 12 + ((n + 3) & ~(size_t)3);
    CHECK(len <= sizeof(req)); w16(req + 2, len / 4); w32(req + 4, fid); w16(req + 8, n);
    memcpy(req + 12, name, n);
    used = 0; CHECK(!sx11_feed(c, req, len));
}
static void test_fixed_font(struct sx11_client* c) {
    const unsigned win = 0x200001, normal = 0x200002, bold = 0x200003, g = 0x200004;
    const char normal_name[] = "-Misc-Fixed-Medium-R-SemiCondensed--13-120-75-75-C-60-ISO8859-1";
    const char bold_name[] = "-Misc-Fixed-Bold-R-SemiCondensed--13-120-75-75-C-60-ISO8859-1";
    const char* names[] = {normal_name, bold_name};
    start(c);
    unsigned char p[40]; create(p, win); CHECK(!sx11_feed(c, p, sizeof(p)));
    open_font(c, normal, "FiXeD"); CHECK(!used);
    open_font(c, bold, "-Misc-Fixed-bold-R-*-*-13-120-75-75-C-60-ISO8859-1"); CHECK(!used);
    open_font(c, g, "-Misc-Fixed-Medium-R-*-*-13-120-75-75-C-60-ISO10646-1");
    CHECK(used == 32 && output[1] == 15);
    unsigned char id_req[8] = {47, 0, 2};
    for (unsigned i = 0; i < 2; ++i) {
        used = 0; w32(id_req + 4, normal + i);
        CHECK(!sx11_feed(c, id_req, sizeof(id_req)));
        CHECK(used == (i ? 3308 : 3316) && output[0] == 1 && wire32(output + 4) * 4 + 32 == used);
        CHECK(wire16(output + 42) == 255 && wire16(output + 52) == 11 && wire16(output + 54) == 2);
        uint32_t name_atom = 0;
        for (unsigned j = 0; j < wire16(output + 46); ++j)
            if (wire32(output + 60 + 8*j) == 18) name_atom = wire32(output + 64 + 8*j);
        CHECK(name_atom > 68);
        unsigned char name_req[8] = {17, 0, 2}; w32(name_req + 4, name_atom);
        used = 0; CHECK(!sx11_feed(c, name_req, sizeof(name_req)));
        const unsigned len = wire16(output + 8);
        CHECK(len == strlen(names[i]) && !memcmp(output + 32, names[i], len));
        w32(name_req + 4, 0x12345678); used = 0;
        CHECK(!sx11_feed(c, name_req, sizeof(name_req)) && used == 32 && output[1] == 5);
    }
    unsigned char gc_req[28] = {55, 0, 7};
    w32(gc_req + 4, g); w32(gc_req + 8, win); w32(gc_req + 12, 12 | (1u << 14));
    w32(gc_req + 16, 0x123456); w32(gc_req + 20, 0xf0f1f2); w32(gc_req + 24, bold);
    used = 0; CHECK(!sx11_feed(c, gc_req, sizeof(gc_req)) && !used);
    id_req[0] = 46; w32(id_req + 4, bold); CHECK(!sx11_feed(c, id_req, sizeof(id_req)) && !used);
    open_font(c, bold, "fixed"); CHECK(!used); // Reused ID must not change the GC's bold face.
    id_req[0] = 47; w32(id_req + 4, g);
    CHECK(!sx11_feed(c, id_req, sizeof(id_req)) && used == 3308);
    unsigned char update[16] = {56, 0, 4}; w32(update + 4, g); w32(update + 8, 1u << 14);
    w32(update + 12, 0x20000f); used = 0;
    CHECK(!sx11_feed(c, update, sizeof(update)) && used == 32 && output[1] == 7);

    unsigned char draw[20] = {76, 2, 5}; w32(draw + 4, win); w32(draw + 8, g);
    w16(draw + 12, 3); w16(draw + 14, 15); draw[16] = 'A'; draw[17] = ' ';
    used = 0; CHECK(!sx11_feed(c, draw, sizeof(draw)) && !used);
    const struct sx_bitmap* bmp = &c->windows[0].bitmap;
    const unsigned stride = bmp->info.pitch / 4;
    static const uint8_t bold_a[13] = {0, 0, 12, 30, 51, 51, 51, 63, 51, 51, 51, 0, 0};
    for (unsigned y = 0; y < 13; ++y) {
        const uint32_t* row = bmp->pixels + (4 + y) * stride;
        CHECK((row[2] & 0xffffff) == 0xffffff && (row[15] & 0xffffff) == 0xffffff);
        for (unsigned x = 0; x < 12; ++x)
            CHECK((row[3 + x] & 0xffffff) ==
                   (x < 6 && (bold_a[y] & (32u >> x)) ? 0x123456 : 0xf0f1f2));
    }
    // 16-bit ImageText uses CHAR2B; an unmapped code falls back to char 0.
    w32(update + 12, normal); CHECK(!sx11_feed(c, update, sizeof(update)) && !used);
    draw[0] = 77; draw[1] = 2; w16(draw + 12, -2); w16(draw + 14, 11);
    draw[16] = 0; draw[17] = 'A'; draw[18] = 0x01; draw[19] = 0;
    CHECK(!sx11_feed(c, draw, sizeof(draw)) && !used);
    CHECK((bmp->pixels[2 * stride] & 0xffffff) == 0x123456); // normal A row 2, col 2
    CHECK((bmp->pixels[2 * stride + 4] & 0xffffff) == 0x123456); // char 0 row 2, col 0
    draw[1] = 3; CHECK(!sx11_feed(c, draw, sizeof(draw)) && used == 32 && output[1] == 16);
    sx11_destroy(c);
    maps = destroys = presents = 0;
}
static void change_property(struct sx11_client* c, unsigned window, unsigned name, unsigned type,
                            unsigned format, unsigned mode, const unsigned char* data, unsigned length) {
    unsigned char q[24 + SX11_MAX_PROPERTY_BYTES + 4] = {18, mode};
    CHECK(length <= sizeof(q) - 24 && length % (format / 8) == 0);
    const unsigned n = 24 + ((length + 3) & ~3u);
    w16(q + 2, n / 4); w32(q + 4, window); w32(q + 8, name); w32(q + 12, type);
    q[16] = format; w32(q + 20, length / (format / 8));
    if (length) memcpy(q + 24, data, length);
    used = 0; CHECK(!sx11_feed(c, q, n));
}
static void get_property(struct sx11_client* c, unsigned win, unsigned name, unsigned type,
                         unsigned offset, unsigned length, unsigned remove) {
    unsigned char q[24] = {20, remove, 6};
    w32(q + 4, win); w32(q + 8, name); w32(q + 12, type); w32(q + 16, offset); w32(q + 20, length);
    used = 0; CHECK(!sx11_feed(c, q, sizeof(q)));
}
static void test_properties(struct sx11_client* c) {
    enum { hints = 40, hints_type = 41, title = 39, str = 31, w = 0x200001, w2 = 0x200002 };
    unsigned char q[40], sizes[72] = {0};
    start(c); create(q, w); w32(q + 36, 1u << 22);
    CHECK(!sx11_feed(c, q, sizeof(q)) && !used);
    create(q, w2); w32(q + 8, w); w32(q + 36, 0); // isolated child properties
    CHECK(!sx11_feed(c, q, sizeof(q)) && !used);
    get_property(c, SX11_ROOT, hints, 0, 0xffffffff, 4, 1);
    CHECK(used == 32 && output[0] == 1 && output[1] == 0 && wire32(output + 8) == 0);
    get_property(c, w, hints, 0xdeadbeef, 0, 4, 0);
    CHECK(used == 32 && output[1] == 5);

    for (unsigned i = 0; i < sizeof(sizes) / 4; ++i) w32(sizes + 4*i, 0xabcdef00 + i);
    change_property(c, w, hints, hints_type, 32, 0, sizes, sizeof(sizes));
    CHECK(used == 32 && output[0] == 28 && wire32(output + 4) == w && wire32(output + 8) == hints);
    CHECK(wire32(output + 12) == 12345 && output[16] == 0);
    get_property(c, w2, hints, 0, 0, 100, 0);
    CHECK(used == 32 && output[1] == 0);
    get_property(c, w, hints, str, 0xffffffff, 2, 1);
    CHECK(used == 32 && output[1] == 32 && wire32(output + 8) == hints_type && wire32(output + 12) == 72);
    get_property(c, w, hints, hints_type, 0, 0xffffffff, 0);
    CHECK(used == 104 && wire32(output + 4) == 18 && wire32(output + 16) == 18 && !memcmp(output + 32, sizes, 72));
    get_property(c, w, hints, 0, 10, 2, 1);
    CHECK(used == 40 && wire32(output + 12) == 24 && wire32(output + 16) == 2 && !memcmp(output + 32, sizes + 40, 8));
    get_property(c, w, hints, 0, 0xffffffff, 0xffffffff, 0);
    CHECK(used == 32 && output[1] == 2);
    get_property(c, w, hints, 0, 17, 1, 1);
    CHECK(used == 68 && !memcmp(output + 32, sizes + 68, 4) && output[36] == 28 && output[52] == 1);
    get_property(c, w, hints, 0, 0, 100, 0);
    CHECK(used == 32 && output[1] == 0);

    change_property(c, w, title, str, 8, 2, (const unsigned char*)"CD", 2);
    change_property(c, w, title, str, 8, 1, (const unsigned char*)"AB", 2);
    change_property(c, w, title, str, 8, 2, (const unsigned char*)"EFG", 3);
    CHECK(!strcmp(c->windows[0].title, "ABCDEFG"));
    change_property(c, w, title, hints_type, 32, 2, sizes, 4);
    CHECK(used == 32 && output[1] == 8 && !strcmp(c->windows[0].title, "ABCDEFG"));
    get_property(c, w, title, str, 1, 10, 0);
    CHECK(used == 36 && wire32(output + 16) == 3 && !memcmp(output + 32, "EFG\0", 4));
    unsigned char list[8] = {21, 0, 2}; w32(list + 4, w);
    used = 0; CHECK(!sx11_feed(c, list, sizeof(list)) && used == 36 && wire16(output + 8) == 1 && wire32(output + 32) == title);
    unsigned char del[12] = {19, 0, 3}; w32(del + 4, w); w32(del + 8, title);
    used = 0; CHECK(!sx11_feed(c, del, sizeof(del)) && used == 32 && output[16] == 1 && !c->windows[0].title[0]);
    used = 0; CHECK(!sx11_feed(c, del, sizeof(del)) && !used);
    change_property(c, w, hints, hints_type, 16, 0, sizes, 6);
    get_property(c, w, hints, 0, 1, 1, 0);
    CHECK(used == 36 && output[1] == 16 && wire32(output + 16) == 1 && !memcmp(output + 32, sizes + 4, 2));
    change_property(c, w, hints, hints_type, 32, 0, 0, 0);
    get_property(c, w, hints, 0, 0, 0, 0);
    CHECK(used == 32 && output[1] == 32 && wire32(output + 8) == hints_type && !wire32(output + 16));

    unsigned char big[SX11_MAX_PROPERTY_BYTES + 1] = {0x5a};
    change_property(c, w2, title, str, 8, 0, big, sizeof(big) - 1);
    CHECK(!used);
    change_property(c, w2, title, str, 8, 2, big, 1);
    CHECK(used == 32 && output[1] == 11);
    get_property(c, w2, title, 0, 0, 1, 0);
    CHECK(used == 36 && wire32(output + 12) == SX11_MAX_PROPERTY_BYTES - 4 && output[32] == 0x5a);

    // Destroying a parent releases properties of both windows, even when the
    // same XID subsequently names a different window.
    unsigned char destroy_req[8] = {4, 0, 2}; w32(destroy_req + 4, w);
    used = 0; CHECK(!sx11_feed(c, destroy_req, sizeof(destroy_req)) && !used);
    for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i)
        CHECK(!c->properties[i].window && !c->properties[i].data);
    create(q, w); w32(q + 36, 0);
    CHECK(!sx11_feed(c, q, sizeof(q)) && !used);
    for (unsigned i = 1; i <= SX11_MAX_PROPERTIES; ++i) {
        change_property(c, w, i, str, 8, 0, big, 1); CHECK(!used);
    }
    change_property(c, w, SX11_MAX_PROPERTIES + 1, str, 8, 0, big, 1);
    CHECK(used == 32 && output[1] == 11);
    sx11_destroy(c);
    for (unsigned i = 0; i < SX11_MAX_PROPERTIES; ++i) CHECK(!c->properties[i].data);
    maps = destroys = presents = 0;
}
static void test_widget_and_colors(struct sx11_client* c) {
    const unsigned top = 0x200001, child = 0x200002;
    unsigned char req[40], id[8] = {3, 0, 2};
    start(c); create(req, top); w32(req + 36, 0);
    CHECK(!sx11_feed(c, req, sizeof(req)));
    create(req, child); w32(req + 8, top); w16(req + 12, 20); w16(req + 14, 10);
    w16(req + 16, 60); w16(req + 18, 30); w16(req + 20, 1);
    w32(req + 36, 0x42a50f);
    CHECK(!sx11_feed(c, req, sizeof(req)) && !used);
    w32(id + 4, child); CHECK(!sx11_feed(c, id, sizeof(id)));
    CHECK(used == 44 && output[26] == 0 && wire32(output + 36) == 0x42a50f);
    id[0] = 14; used = 0; CHECK(!sx11_feed(c, id, sizeof(id)));
    CHECK(used == 32 && output[1] == 24 && wire32(output + 8) == SX11_ROOT);
    CHECK(wire16(output + 12) == 20 && wire16(output + 14) == 10 && wire16(output + 16) == 60);
    CHECK(wire16(output + 18) == 30 && wire16(output + 20) == 1);
    id[0] = 8; used = 0; CHECK(!sx11_feed(c, id, sizeof(id)));
    id[0] = 3; used = 0; CHECK(!sx11_feed(c, id, sizeof(id)) && output[26] == 1); // parent not mapped
    used = 0; id[0] = 8; w32(id + 4, top); CHECK(!sx11_feed(c, id, sizeof(id)));
    CHECK(!sx11_input_snapshot(c, top, 124, 114, 100, 100, 1, 0, 0, 20));
    used = 0;
    CHECK(!sx11_input_snapshot(c, top, 124, 114, 100, 100, 1, 0, 0x100, 21));
    CHECK(used == 32 && output[0] == 4 && output[1] == 1 && wire32(output + 12) == child && wire16(output + 28) == 0);
    CHECK(!sx11_input_snapshot(c, top, 126, 115, 100, 100, 1, 0, 0x100, 22));
    CHECK(used == 64 && output[32] == 6 && wire16(output + 56) == 6 && wire16(output + 60) == 0x100);
    CHECK(!sx11_input_snapshot(c, top, 126, 115, 100, 100, 1, 0, 0, 23));
    CHECK(used == 96 && output[64] == 5 && output[65] == 1 && wire16(output + 92) == 0x100);
    sx11_pointer_wheel(c, -1, 24);
    CHECK(used == 160 && output[96] == 4 && output[97] == 5 && output[128] == 5 && wire16(output + 156) == 0x1000);

    unsigned char color[16] = {84, 0, 4};
    w32(color + 4, 0x101); w16(color + 8, 0x12ff); w16(color + 10, 0xab00); w16(color + 12, 0x0040);
    used = 0; CHECK(!sx11_feed(c, color, sizeof(color)));
    CHECK(used == 32 && wire16(output + 8) == 0x1212 && wire16(output + 10) == 0xabab && wire16(output + 12) == 0);
    CHECK(wire32(output + 16) == 0x12ab00);

    unsigned char grab[24] = {28, 0, 6}; w32(grab + 4, top);
    w16(grab + 8, 12); grab[10] = grab[11] = 1; grab[20] = 1; w16(grab + 22, 0x8000);
    used = 0; CHECK(!sx11_feed(c, grab, sizeof(grab)) && !used);
    CHECK(!sx11_input_snapshot(c, top, 126, 115, 100, 100, 1, 0, 0x100, 25));
    CHECK(used == 32 && output[0] == 4 && wire32(output + 12) == top && wire32(output + 16) == child);
    CHECK(!sx11_input_snapshot(c, top, 126, 115, 100, 100, 1, 0, 0, 26));
    CHECK(used == 64 && output[32] == 5 && wire32(output + 44) == top);

    unsigned char pm[16] = {53, 24, 4}; const unsigned pic = 0x200003, gc = 0x200004;
    w32(pm + 4, pic); w32(pm + 8, top); w16(pm + 12, 2); w16(pm + 14, 2);
    used = 0; CHECK(!sx11_feed(c, pm, sizeof(pm)) && !used);
    unsigned char cg[16] = {55, 0, 4}; w32(cg + 4, gc); w32(cg + 8, pic);
    CHECK(!sx11_feed(c, cg, sizeof(cg)) && !used);
    unsigned char put[32] = {72, 2, 8}; w32(put + 4, pic); w32(put + 8, gc);
    w16(put + 12, 2); w16(put + 14, 1); w16(put + 16, -1); put[21] = 24;
    w32(put + 24, 0x123456); w32(put + 28, 0xaabbcc);
    CHECK(!sx11_feed(c, put, sizeof(put)) && !used);
    CHECK(c->pixmaps[0].bitmap.pixels[0] == 0xffaabbcc);
    unsigned char line[24] = {65, 1, 6}; w32(line + 4, top); w32(line + 8, gc);
    w16(line + 12, 1); w16(line + 14, 1); w16(line + 16, 4); w16(line + 22, 2);
    CHECK(!sx11_feed(c, line, sizeof(line)) && !used);
    const struct sx_bitmap* bitmap = &c->windows[0].bitmap;
    CHECK((bitmap->pixels[1 + bitmap->info.pitch / 4] & 0xffffff) == 0);
    CHECK((bitmap->pixels[5 + 3 * bitmap->info.pitch / 4] & 0xffffff) == 0);
    sx11_destroy(c);
    maps = destroys = presents = 0;
}
int main(void) {
    struct sx11_client* c = malloc(sizeof(*c)); CHECK(c);
    test_input(c);
    test_fixed_font(c);
    test_properties(c);
    test_widget_and_colors(c);
    unsigned char p[40];
    for (unsigned split = 0; split <= 40; ++split) {
        start(c); create(p, 0x200001);
        CHECK(!sx11_feed(c, p, split)); CHECK(!sx11_feed(c, p + split, 40 - split));
        CHECK(c->windows[0].id == 0x200001 && !used && !sx11_finish(c));
        unsigned char request[8] = {8, 0, 2}; w32(request + 4, 0x200001);
        CHECK(!sx11_feed(c, request, 8)); CHECK(used == 64 && output[0] == 19 && output[32] == 12);
        CHECK(!sx11_resize(c, 0x200001, 260, 180)); CHECK(used == 128 && output[64] == 22 && output[96] == 12);
        request[0] = 4; CHECK(!sx11_feed(c, request, 8)); CHECK(!c->windows[0].id);
        sx11_destroy(c);
    }
    CHECK(maps == 41 && destroys == 41);
    start(c);
    // A valid request following BadLength still receives the correct sequence.
    unsigned char malformed[4] = {1, 0, 1, 0}; CHECK(!sx11_feed(c, malformed, 4));
    CHECK(used == 32 && output[1] == 16 && output[2] == 1);
    malformed[0] = 43; CHECK(!sx11_feed(c, malformed, 4)); CHECK(used == 64 && output[32] == 1 && output[34] == 2);
    // Zero length cannot be resynchronized and terminates the connection.
    malformed[2] = 0; CHECK(sx11_feed(c, malformed, 4) == -1); CHECK(sx11_finish(c) == -1); sx11_destroy(c);
    for (unsigned truncated = 1; truncated < 40; ++truncated) {
        start(c); create(p, 0x200001); CHECK(!sx11_feed(c, p, truncated)); CHECK(sx11_finish(c) == -1);
        CHECK(!c->windows[0].id); sx11_destroy(c);
    }
    start(c); create(p, 0x200001); w32(p + 28, 0xffffffff); CHECK(!sx11_feed(c, p, 40)); CHECK(output[1] == 16);
    CHECK(!c->windows[0].id); sx11_destroy(c);
    start(c); create(p, 0x200001); CHECK(!sx11_feed(c, p, 40)); CHECK(!sx11_feed(c, p, 40));
    CHECK(used == 32 && output[1] == 14); sx11_destroy(c);
    start(c); create(p, 0x200001); CHECK(!sx11_feed(c, p, 40));
    unsigned char bad_property[24] = {18, 0, 6}; w32(bad_property + 4, 0x200001); bad_property[16] = 32;
    w32(bad_property + 20, 0xffffffff); CHECK(!sx11_feed(c, bad_property, sizeof(bad_property)));
    CHECK(used == 32 && output[1] == 16); sx11_destroy(c);
    // Capacity failure must preserve every existing resource and release
    // them all on disconnect, even when the client never sent DestroyWindow.
    start(c);
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) {
        create(p, 0x200001 + i); CHECK(!sx11_feed(c, p, 40));
    }
    create(p, 0x200100); CHECK(!sx11_feed(c, p, 40)); CHECK(used == 32 && output[1] == 11);
    sx11_destroy(c);
    for (unsigned i = 0; i < SX11_MAX_WINDOWS; ++i) CHECK(!c->windows[i].id);
    start(c); create(p, 0x200001); CHECK(!sx11_feed(c, p, 40));
    unsigned char mapped[8] = {8, 0, 2}; w32(mapped + 4, 0x200001); CHECK(!sx11_feed(c, mapped, 8));
    const int before_title = presents;
    unsigned char title[32] = {18, 0, 8}; w32(title + 4, 0x200001); w32(title + 8, 39);
    w32(title + 12, 31); title[16] = 8; w32(title + 20, 8); memcpy(title + 24, "new name", 8);
    CHECK(!sx11_feed(c, title, 32));
    CHECK(!strcmp(c->windows[0].title, "new name") && presents == before_title + 1);
    used = 0; w32(title + 8, 0); CHECK(!sx11_feed(c, title, 32)); CHECK(output[1] == 5);
    used = 0; w32(title + 8, 0xdeadbeef); CHECK(!sx11_feed(c, title, 32)); CHECK(output[1] == 5);
    sx11_destroy(c);
    start(c); create(p, 0x200001); w32(p + 36, 1u << 14); CHECK(!sx11_feed(c, p, 40));
    CHECK(used == 32 && output[1] == 2 && !c->windows[0].id); sx11_destroy(c);
    // xterm opens the actual icon font by name, not an arbitrary fallback.
    start(c);
    unsigned char open_font[20] = {45, 0, 5}; w32(open_font + 4, 0x200001);
    w16(open_font + 8, 6); memcpy(open_font + 12, "bogus!", 6);
    CHECK(!sx11_feed(c, open_font, sizeof(open_font))); CHECK(used == 32 && output[1] == 15);
    used = 0; open_font[2] = 4; w16(open_font + 8, 5);
    CHECK(!sx11_feed(c, open_font, 16)); CHECK(used == 32 && output[1] == 16);
    used = 0; w16(open_font + 8, 4); memcpy(open_font + 12, "NiL2", 4);
    CHECK(!sx11_feed(c, open_font, 16) && !used);
    create(p, 0x200001);
    CHECK(!sx11_feed(c, p, sizeof(p))); CHECK(used == 32 && output[1] == 14);
    unsigned char font_id[8] = {47, 0, 2}; w32(font_id + 4, 0x200001);
    used = 0; CHECK(!sx11_feed(c, font_id, sizeof(font_id)));
    CHECK(used == 3300 && output[0] == 1 && output[2] == 5);
    CHECK(output[10] == 1 && output[12] == 1 && output[14] == 2);
    CHECK(output[42] == 255 && output[46] == 21 && output[52] == 2);
    CHECK(output[56] == 0 && output[57] == 1);
    CHECK(output[60 + 21 * 8 + 12 * 127 + 4] == 1);
    CHECK(output[60 + 21 * 8 + 12 * 128 + 4] == 0);
    CHECK(output[60 + 21 * 8 + 12 * 160 + 4] == 1);
    unsigned char hidden[32] = {94, 0, 8};
    w32(hidden + 4, 0x200005); w32(hidden + 8, 0x200001); w32(hidden + 12, 0x200001);
    w16(hidden + 16, 'X'); w16(hidden + 18, ' ');
    used = 0; CHECK(!sx11_feed(c, hidden, sizeof(hidden)) && !used);
    CHECK(c->cursors[0].id == 0x200005 && c->cursors[0].width == 1 && c->cursors[0].height == 2);
    CHECK(!c->cursors[0].mask[0] && !c->cursors[0].mask[1]);
    used = 0; font_id[0] = 46; CHECK(!sx11_feed(c, font_id, sizeof(font_id)) && !used);
    font_id[0] = 47; CHECK(!sx11_feed(c, font_id, sizeof(font_id)));
    CHECK(used == 32 && output[1] == 7);
    used = 0; CHECK(!sx11_feed(c, p, sizeof(p)) && !used);
    sx11_destroy(c);
    // Real source/mask glyphs, window inheritance and ID lifetime.
    start(c);
    unsigned char face[20] = {45, 0, 5}; w32(face + 4, 0x200001);
    w16(face + 8, 6); memcpy(face + 12, "cursor", 6);
    CHECK(!sx11_feed(c, face, sizeof(face)) && !used);
    unsigned char glyph[32] = {94, 0, 8}; w32(glyph + 4, 0x200002);
    w32(glyph + 8, 0x200001); w32(glyph + 12, 0x200001);
    w16(glyph + 16, 154); w16(glyph + 18, 153);
    CHECK(!sx11_feed(c, glyph, sizeof(glyph)) && used == 32 && output[1] == 2);
    used = 0; w16(glyph + 16, 152); w16(glyph + 20, 0x1222); w16(glyph + 30, 0xfffe);
    CHECK(!sx11_feed(c, glyph, sizeof(glyph)) && !used);
    struct sx11_cursor* caret = &c->cursors[0];
    CHECK(caret->id == 0x200002 && caret->glyph == 152 && caret->foreground[0] == 0x1222 && caret->background[2] == 0xfffe);
    CHECK(caret->width == 9 && caret->height == 16 && caret->hotspot_x == 4 && caret->hotspot_y == 8);
    unsigned black = 0, white = 0;
    for (unsigned y = 0; y < caret->height; ++y) {
        CHECK(!(caret->source[y] & ~caret->mask[y]));
        black |= caret->source[y]; white |= caret->mask[y] & ~caret->source[y];
    }
    CHECK(black && white);
    create(p, 0x200003);
    CHECK(!sx11_feed(c, p, sizeof(p)));
    unsigned char attach_cursor[16] = {2, 0, 4}; w32(attach_cursor + 4, 0x200003);
    w32(attach_cursor + 8, 1u << 14); w32(attach_cursor + 12, 0x200002);
    CHECK(!sx11_feed(c, attach_cursor, sizeof(attach_cursor)) && caret->refs == 1);
    unsigned char map_req[8] = {8, 0, 2}; w32(map_req + 4, 0x200003);
    CHECK(!sx11_feed(c, map_req, sizeof(map_req)));
    CHECK(sx11_cursor_at(c, 0x200003, 12, 10) == caret && !sx11_cursor_at(c, 0x200003, -1, 30));
    unsigned char recolour[20] = {96, 0, 5}; w32(recolour + 4, 0x200002); w16(recolour + 8, 0xbeef);
    CHECK(!sx11_feed(c, recolour, sizeof(recolour)) && caret->foreground[0] == 0xbeef);
    unsigned char free_req[8] = {95, 0, 2}; w32(free_req + 4, 0x200002);
    CHECK(!sx11_feed(c, free_req, sizeof(free_req)) && !caret->id && caret->refs == 1);
    CHECK(sx11_cursor_at(c, 0x200003, 12, 10) == caret);
    // A freed cursor ID can name another object, not the older window reference.
    w16(glyph + 16, 116); w16(glyph + 18, 117);
    CHECK(!sx11_feed(c, glyph, sizeof(glyph)) && c->cursors[1].id == 0x200002);
    CHECK(sx11_cursor_at(c, 0x200003, 12, 10)->glyph == 152);
    create(p, 0x200004); w32(p + 8, 0x200003); w16(p + 12, 30); w16(p + 14, 20);
    w16(p + 16, 50); w16(p + 18, 40);
    CHECK(!sx11_feed(c, p, sizeof(p)));
    w32(map_req + 4, 0x200004); CHECK(!sx11_feed(c, map_req, sizeof(map_req)));
    CHECK(sx11_cursor_at(c, 0x200003, 40, 30) == caret); // Inherits.
    w32(attach_cursor + 4, 0x200004); CHECK(!sx11_feed(c, attach_cursor, sizeof(attach_cursor)));
    CHECK(sx11_cursor_at(c, 0x200003, 40, 30)->glyph == 116);
    CHECK(sx11_cursor_at(c, 0x200003, 12, 10) == caret);
    w32(attach_cursor + 4, 0x200003); w32(attach_cursor + 12, 0);
    CHECK(!sx11_feed(c, attach_cursor, sizeof(attach_cursor)) && !caret->refs);
    CHECK(!sx11_cursor_at(c, 0x200003, 12, 10));
    sx11_destroy(c);
    // xterm uploads its monochrome icon as an XYBitmap. Its bits are
    // interpreted through GC foreground/background, unlike XYPixmap.
    start(c);
    unsigned char icon[16] = {53, 1, 4}; w32(icon + 4, 0x200001);
    w32(icon + 8, SX11_ROOT); w16(icon + 12, 2); w16(icon + 14, 1);
    CHECK(!sx11_feed(c, icon, sizeof(icon)));
    unsigned char icon_gc[24] = {55, 0, 6}; w32(icon_gc + 4, 0x200002);
    w32(icon_gc + 8, 0x200001); w32(icon_gc + 12, 12); w32(icon_gc + 20, 1);
    CHECK(!sx11_feed(c, icon_gc, sizeof(icon_gc)));
    unsigned char icon_image[28] = {72, 0, 7}; w32(icon_image + 4, 0x200001);
    w32(icon_image + 8, 0x200002); w16(icon_image + 12, 2); w16(icon_image + 14, 1);
    icon_image[21] = 1; icon_image[24] = 1;
    CHECK(!sx11_feed(c, icon_image, sizeof(icon_image)) && !used);
    CHECK(c->pixmaps[0].bitmap.pixels[0] == 0 && c->pixmaps[0].bitmap.pixels[1] == 1);
    icon_image[1] = 1;
    CHECK(!sx11_feed(c, icon_image, sizeof(icon_image)) && !used);
    CHECK(c->pixmaps[0].bitmap.pixels[0] == 1 && c->pixmaps[0].bitmap.pixels[1] == 0);
    sx11_destroy(c);
    // The X11 GC keeps its stipple alive independently of the pixmap's XID.
    // Negative drawing coordinates clip the shape, not the pattern's phase.
    start(c); create(p, 0x200003); CHECK(!sx11_feed(c, p, sizeof(p)));
    w16(icon + 14, 2);
    CHECK(!sx11_feed(c, icon, sizeof(icon)) && !sx11_feed(c, icon_gc, sizeof(icon_gc)));
    unsigned char pattern[32] = {72, 1, 8}; w32(pattern + 4, 0x200001);
    w32(pattern + 8, 0x200002); w16(pattern + 12, 2); w16(pattern + 14, 2);
    pattern[21] = 1; pattern[24] = 1; pattern[28] = 2;
    CHECK(!sx11_feed(c, pattern, sizeof(pattern)) && !used);
    unsigned char stipple_gc[40] = {55, 0, 10}; w32(stipple_gc + 4, 0x200004);
    w32(stipple_gc + 8, 0x200003); w32(stipple_gc + 12, 0x390c);
    w32(stipple_gc + 16, 0x123456); w32(stipple_gc + 20, 0xa1b2c3);
    w32(stipple_gc + 24, 3); w32(stipple_gc + 28, 0x200001);
    w32(stipple_gc + 32, 1); w32(stipple_gc + 36, (uint32_t)-1);
    CHECK(!sx11_feed(c, stipple_gc, sizeof(stipple_gc)) && !used);
    CHECK(c->pixmaps[0].refs == 1 && c->gcs[1].stipple == &c->pixmaps[0]);
    unsigned char free_pixmap[8] = {54, 0, 2}; w32(free_pixmap + 4, 0x200001);
    CHECK(!sx11_feed(c, free_pixmap, sizeof(free_pixmap)) && !used);
    CHECK(!c->pixmaps[0].id && c->pixmaps[0].bitmap.pixels);
    CHECK(!sx11_feed(c, icon, sizeof(icon)) && c->pixmaps[1].id == 0x200001);
    unsigned char pattern_rect[20] = {70, 0, 5}; w32(pattern_rect + 4, 0x200003);
    w32(pattern_rect + 8, 0x200004); w16(pattern_rect + 12, (unsigned)-1);
    w16(pattern_rect + 14, (unsigned)-1); w16(pattern_rect + 16, 5); w16(pattern_rect + 18, 4);
    CHECK(!sx11_feed(c, pattern_rect, sizeof(pattern_rect)) && !used);
    const uint32_t* pixels = c->windows[0].bitmap.pixels;
    const unsigned pitch = c->windows[0].bitmap.info.pitch / 4;
    CHECK((pixels[0] & 0xffffffu) == 0x123456 && (pixels[1] & 0xffffffu) == 0xa1b2c3);
    CHECK((pixels[pitch] & 0xffffffu) == 0xa1b2c3 && (pixels[pitch + 1] & 0xffffffu) == 0x123456);
    CHECK((pixels[4] & 0xffffffu) == 0xffffff);
    unsigned char change[20] = {56, 0, 5}; w32(change + 4, 0x200004);
    w32(change + 8, 4 | (1u << 11)); w32(change + 12, 0x2468ac); w32(change + 16, 0x200100);
    CHECK(!sx11_feed(c, change, sizeof(change)) && used == 32 && output[1] == 4);
    CHECK(c->gcs[1].foreground == 0x123456 && c->pixmaps[0].refs == 1);
    used = 0; change[2] = 4; w32(change + 8, 1u << 8); w32(change + 12, 2);
    CHECK(!sx11_feed(c, change, 16) && !used);
    unsigned char pattern_arc[24] = {71, 0, 6}; w32(pattern_arc + 4, 0x200003); w32(pattern_arc + 8, 0x200004);
    w16(pattern_arc + 12, 10); w16(pattern_arc + 14, 10);
    w16(pattern_arc + 16, 6); w16(pattern_arc + 18, 6); w16(pattern_arc + 22, 360 * 64);
    CHECK(!sx11_feed(c, pattern_arc, sizeof(pattern_arc)));
    CHECK((pixels[12 * pitch + 12] & 0xffffffu) == 0x123456);
    CHECK((pixels[12 * pitch + 13] & 0xffffffu) == 0xffffff); // Zero bit is transparent.
    CHECK((pixels[10 * pitch + 10] & 0xffffffu) == 0xffffff); // Outside ellipse.
    w32(change + 8, 1u << 11); w32(change + 12, 0x200001);
    CHECK(!sx11_feed(c, change, 16) && !used);
    CHECK(!c->pixmaps[0].bitmap.pixels && c->pixmaps[1].refs == 1);
    unsigned char free_gc[8] = {60, 0, 2}; w32(free_gc + 4, 0x200004);
    CHECK(!sx11_feed(c, free_pixmap, sizeof(free_pixmap)) && c->pixmaps[1].bitmap.pixels);
    CHECK(!sx11_feed(c, free_gc, sizeof(free_gc)) && !c->pixmaps[1].bitmap.pixels);
    sx11_destroy(c);
    // Xt's atom burst and the font properties share the same table.
    // Existing names remain resolvable at capacity; new ones fail cleanly.
    start(c);
    unsigned char intern[12] = {16, 0, 3, 0, 4};
    memcpy(intern + 8, "a000", 4);
    for (unsigned i = 0; i < SX11_MAX_ATOMS; ++i) {
        intern[9] = '0' + i / 100; intern[10] = '0' + i / 10 % 10; intern[11] = '0' + i % 10;
        used = 0;
        CHECK(!sx11_feed(c, intern, sizeof(intern)) && used == 32 && output[0] == 1);
        CHECK(output[8] == 69 + i);
    }
    used = 0; intern[8] = 'b';
    CHECK(!sx11_feed(c, intern, sizeof(intern)) && output[0] == 0 && output[1] == 11);
    memcpy(intern + 8, "a000", 4); intern[1] = 1; used = 0;
    CHECK(!sx11_feed(c, intern, sizeof(intern)) && output[0] == 1 && output[8] == 69);
    sx11_destroy(c);
    // Sequence numbers on the wire wrap at 16 bits.
    start(c);
    unsigned char noop[4] = {127, 0, 1, 0};
    for (unsigned i = 0; i < 65536; ++i) CHECK(!sx11_feed(c, noop, 4));
    CHECK(c->sequence == 0 && !used);
    noop[0] = 43; CHECK(!sx11_feed(c, noop, 4)); CHECK(output[2] == 1 && output[3] == 0);
    sx11_destroy(c);
    // A truncated setup cannot be mistaken for a usable connection.
    for (unsigned i = 0; i < 12; ++i) {
        unsigned char prefix[12] = {'l', 0, 11};
        sx11_init(c, &ops, 0, 640, 480); CHECK(!sx11_feed(c, prefix, i)); CHECK(sx11_finish(c) == -1);
        sx11_destroy(c);
    }
    // L6: depth-1 icon storage, clipping, malformed image payloads and a
    // shared resource namespace. Errors must not consume/replace the pixmap.
    start(c);
    unsigned char pm[16] = {53, 1, 4}; w32(pm + 4, 0x200010); w32(pm + 8, SX11_ROOT);
    w16(pm + 12, 5); w16(pm + 14, 2); CHECK(!sx11_feed(c, pm, sizeof(pm)));
    CHECK(c->pixmaps[0].id == 0x200010 && !used);
    unsigned char cg[16] = {55, 0, 4}; w32(cg + 4, 0x200011); w32(cg + 8, 0x200010);
    CHECK(!sx11_feed(c, cg, sizeof(cg)));
    unsigned char put[32] = {72, 1, 8}; w32(put + 4, 0x200010); w32(put + 8, 0x200011);
    w16(put + 12, 5); w16(put + 14, 2); w16(put + 16, 0xffff); put[21] = 1; put[24] = 10; put[28] = 31;
    CHECK(!sx11_feed(c, put, sizeof(put)));
    CHECK(c->pixmaps[0].bitmap.pixels[0] == 1 && c->pixmaps[0].bitmap.pixels[1] == 0);
    used = 0; w16(put + 2, 7); CHECK(!sx11_feed(c, put, 28)); CHECK(output[1] == 16);
    CHECK(c->pixmaps[0].bitmap.pixels[0] == 1);
    used = 0; w16(put + 2, 8); put[1] = 2; put[21] = 24; CHECK(!sx11_feed(c, put, 32)); CHECK(output[1] == 8);
    used = 0; create(p, 0x200010); CHECK(!sx11_feed(c, p, 40)); CHECK(output[1] == 14);
    unsigned char fp[8] = {54, 0, 2}; w32(fp + 4, 0x200010); CHECK(!sx11_feed(c, fp, 8));
    CHECK(!c->pixmaps[0].id); used = 0; CHECK(!sx11_feed(c, fp, 8)); CHECK(output[1] == 4);
    sx11_destroy(c);
    CHECK(!c->gcs[0].id && !c->pixmaps[0].bitmap.pixels);

    // A mapped child is not viewable until its parent maps. It paints into
    // the top-level client area and is clipped by every ancestor.
    start(c); create(p, 0x200001); w16(p + 16, 20); w16(p + 18, 20); CHECK(!sx11_feed(c, p, 40));
    create(p, 0x200002); w32(p + 8, 0x200001); w16(p + 12, 15); w16(p + 14, 15);
    w16(p + 16, 10); w16(p + 18, 10); w32(p + 32, 0); CHECK(!sx11_feed(c, p, 40));
    unsigned char sub[8] = {9, 0, 2}; w32(sub + 4, 0x200001);
    CHECK(!sx11_feed(c, sub, 8)); CHECK(used == 32 && output[0] == 19);
    sub[0] = 8; CHECK(!sx11_feed(c, sub, 8)); CHECK(used == 128 && output[96] == 12);
    uint32_t frame[22 * 22]; for (unsigned i = 0; i < 22 * 22; ++i) frame[i] = 0xdeadbeef;
    sx11_composite(c, 0x200001, frame, 22, 20, 20);
    CHECK(frame[14 * 22 + 14] == 0xffffff && frame[15 * 22 + 15] == 0);
    CHECK(frame[19 * 22 + 19] == 0 && frame[20 * 22] == 0xdeadbeef && frame[19 * 22 + 20] == 0xdeadbeef);
    sx11_destroy(c); CHECK(!c->windows[0].id && !c->windows[1].id);
    free(c); puts("X11 PROTOCOL PASS: framing, IDs, drawing, fonts, input, properties, resize and teardown"); return 0;
}
