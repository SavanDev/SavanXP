/* Viewport outcomes, independent of SUN handles and the GUI host. */
#include <stdio.h>
#include <string.h>
#include "view.h"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n",__LINE__,#c); ++failures; } } while (0)
int main(void)
{
    struct iv_view v={640,400,0,0,1000,1,0,0};
    iv_view_resize(&v,1000,600);
    CHECK(v.zoom==1000 && iv_view_width(&v)==640 && iv_view_height(&v)==400);
    iv_view_resize(&v,320,200);
    CHECK(v.zoom==500 && iv_view_width(&v)==320 && iv_view_height(&v)==200);
    iv_view_step(&v,1);
    CHECK(!v.fit && v.zoom==750 && v.x==80 && v.y==50);
    iv_view_zoom(&v,2000);
    CHECK(v.x==480 && v.y==300 && iv_view_width(&v)==1280);
    iv_view_scroll(&v,-1,100000);
    CHECK(v.x==0 && v.y==600);
    iv_view_resize(&v,2000,2000);
    CHECK(v.x==0 && v.y==0 && v.zoom==2000);
    v=(struct iv_view){5,3,20,10,1000,1,0,0};
    iv_view_resize(&v,20,10); iv_view_zoom(&v,16000);
    CHECK(iv_view_width(&v)==80 && iv_view_height(&v)==48 && v.x==30 && v.y==19);
    iv_view_zoom(&v,1); CHECK(v.zoom==125 && iv_view_width(&v)==1 && iv_view_height(&v)==1);
    iv_view_zoom(&v,99999); CHECK(v.zoom==16000);
    v=(struct iv_view){4096,4096,0,0,1000,1,0,0};
    iv_view_resize(&v,319,199);
    CHECK(iv_view_width(&v)<=319 && iv_view_height(&v)<=199 && v.zoom==48);
    iv_view_step(&v,1); CHECK(v.zoom==125 && !v.fit);
    for (int i=0;i<20;++i) iv_view_step(&v,1);
    CHECK(v.zoom==16000 && iv_view_width(&v)==65536);
    for (int i=0;i<20;++i) iv_view_step(&v,-1);
    CHECK(v.zoom==125);
    v.fit=1;iv_view_resize(&v,4096,4096);CHECK(v.zoom==1000 && v.x==0 && v.y==0);
    CHECK(iv_image_name("Photo.JPEG") && iv_image_name("x.JpG") && iv_image_name("x.PNG") &&
          iv_image_name("x.bmp") && iv_image_name("x.GiF"));
    CHECK(!iv_image_name("x.png.bak") && !iv_image_name("x.webp") && !iv_image_name("image"));
    CHECK(iv_name_compare("a.png","B.bmp")<0 && iv_name_compare("PHOTO.JPEG","photo.jpeg")==0);
    /* Rotation: 3x2 -> 2x3 CW and CCW, and round-trip. */
    {
        static const uint32_t src[6] = {0x110000, 0x220000, 0x330000, 0x440000, 0x550000, 0x660000};
        uint32_t cw[6], ccw[6], back[6];
        iv_rotate_pixels(src, cw, 3, 2, 1);
        CHECK(cw[0]==0x440000 && cw[1]==0x110000 && cw[2]==0x550000 &&
              cw[3]==0x220000 && cw[4]==0x660000 && cw[5]==0x330000);
        iv_rotate_pixels(cw, back, 2, 3, 0);
        CHECK(memcmp(src, back, sizeof(src))==0);
        iv_rotate_pixels(src, ccw, 3, 2, 0);
        CHECK(ccw[0]==0x330000 && ccw[1]==0x660000 && ccw[2]==0x220000 &&
              ccw[3]==0x550000 && ccw[4]==0x110000 && ccw[5]==0x440000);
        iv_rotate_pixels(ccw, back, 2, 3, 1);
        CHECK(memcmp(src, back, sizeof(src))==0);
    }
    /* BMP encoding for clipboard: 2x2 (stride 8, total 70 bytes), bottom-up BGR. */
    {
        static const uint32_t px[4] = {0x00112233u, 0x00445566u, 0x00778899u, 0x00aabbccu};
        unsigned char bmp[70];
        size_t sz = 0;
        CHECK(iv_bmp_size(2, 2) == 70);
        CHECK(iv_encode_bmp(px, 2, 2, bmp, 69, &sz) < 0);
        CHECK(iv_encode_bmp(px, 2, 2, bmp, sizeof(bmp), &sz) == 0 && sz == 70);
        CHECK(bmp[0]=='B' && bmp[1]=='M' && bmp[18]==2 && bmp[22]==2 && bmp[28]==24);
        /* Bottom row (y=1): 0x778899 -> B=0x99 G=0x88 R=0x77 */
        CHECK(bmp[54]==0x99 && bmp[55]==0x88 && bmp[56]==0x77 &&
              bmp[57]==0xcc && bmp[58]==0xbb && bmp[59]==0xaa);
        /* Top row (y=0) at offset 54+8=62: 0x112233 -> B=0x33 G=0x22 R=0x11 */
        CHECK(bmp[62]==0x33 && bmp[63]==0x22 && bmp[64]==0x11 &&
              bmp[65]==0x66 && bmp[66]==0x55 && bmp[67]==0x44);
    }
    if (failures) return 1;
    puts("IMGVIEW VIEW TEST PASS"); return 0;
}
