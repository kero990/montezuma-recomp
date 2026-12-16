/*
 * curprobe - what pointer would the X server draw right now?
 *
 * Screenshots never include the pointer: `import`, `xwd` and every
 * screenshot tool capture the window's contents, and an X cursor is an overlay
 * the server composites afterwards. So there is no way to answer "is the game's
 * cursor on screen, and which shape is it" from a picture; XFixesGetCursorImage
 * is the one API that returns the image a compositor would paint.
 *
 * Build:  cc -O2 -o curprobe curprobe.c -lX11 -lXfixes
 * Use:    DISPLAY=:0 ./curprobe [out.ppm]
 *
 * Prints width/height, hotspot, how many pixels are opaque, a mean colour and
 * the server's cursor serial (which changes whenever the cursor is replaced);
 * with an argument, also writes the image as a PPM composited over white, so it
 * can be eyeballed next to the game's own Cursor.tga.
 */
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <stdio.h>

int main(int argc, char **argv) {
    Display *d = XOpenDisplay(NULL);
    if (!d) { printf("no display\n"); return 1; }
    XFixesCursorImage *im = XFixesGetCursorImage(d);
    if (!im) { printf("no cursor image\n"); return 1; }

    int n = im->width * im->height, opaque = 0, clear = 0;
    unsigned long sum = 0;
    for (int i = 0; i < n; i++) {
        unsigned long p = im->pixels[i];
        if ((p >> 24) & 255) opaque++; else clear++;
        sum += p & 0xfffffful;
    }
    printf("cursor %dx%d hotspot %d,%d opaque %d clear %d avg %06lx serial %lu\n",
           im->width, im->height, im->xhot, im->yhot, opaque, clear,
           n ? sum / (unsigned long)n : 0ul, im->cursor_serial);

    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", im->width, im->height);
            for (int i = 0; i < n; i++) {
                unsigned long p = im->pixels[i];
                int a = (int)((p >> 24) & 255), r = (int)((p >> 16) & 255),
                    g = (int)((p >> 8) & 255), b = (int)(p & 255);
                unsigned char px[3] = {
                    (unsigned char)(r * a / 255 + 255 - a),
                    (unsigned char)(g * a / 255 + 255 - a),
                    (unsigned char)(b * a / 255 + 255 - a) };
                fwrite(px, 1, 3, f);
            }
            fclose(f);
        }
    }
    XFree(im);
    return 0;
}
