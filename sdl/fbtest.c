/*
 * fbtest - check that SDL 1.2 can draw on the framebuffer, without DOSBox.
 *
 *   make fbtest && ./fbtest [WIDTH HEIGHT [BPP]]     (default: 640 400, desktop bpp)
 *
 * Run it from the Pi's own console. It prints which video driver and mode
 * SDL picked, then shows eight vertical colour bars (black to white) with a
 * white border for 5 seconds. You should see them on HDMI, and on the LCD if
 * t1kfb is running.
 */
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int w = argc > 2 ? atoi(argv[1]) : 640;
    int h = argc > 2 ? atoi(argv[2]) : 400;
    int bpp = argc > 3 ? atoi(argv[3]) : 0;

    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    char name[64] = "?";
    SDL_VideoDriverName(name, sizeof name);
    const SDL_VideoInfo *vi = SDL_GetVideoInfo();
    printf("driver: %s, desktop %d bpp, hw surfaces %s\n", name, vi->vfmt->BitsPerPixel,
           vi->hw_available ? "yes" : "no");

    SDL_Surface *s = SDL_SetVideoMode(w, h, bpp, SDL_FULLSCREEN | SDL_SWSURFACE);
    if (!s) {
        fprintf(stderr, "SDL_SetVideoMode(%d, %d, %d): %s\n", w, h, bpp, SDL_GetError());
        SDL_Quit();
        return 1;
    }
    printf("mode: %dx%d %d bpp, pitch %d, flags 0x%x\n", s->w, s->h, s->format->BitsPerPixel,
           s->pitch, (unsigned)s->flags);

    for (int i = 0; i < 8; i++) {
        Uint8 v = (Uint8)(i * 255 / 7);
        SDL_Rect r = {(Sint16)(i * s->w / 8), 0, (Uint16)(s->w / 8 + 1), (Uint16)s->h};
        SDL_FillRect(s, &r, SDL_MapRGB(s->format, v, v, v));
    }
    Uint32 white = SDL_MapRGB(s->format, 255, 255, 255);
    SDL_Rect border[4] = {{0, 0, (Uint16)s->w, 4},
                          {0, (Sint16)(s->h - 4), (Uint16)s->w, 4},
                          {0, 0, 4, (Uint16)s->h},
                          {(Sint16)(s->w - 4), 0, 4, (Uint16)s->h}};
    for (int i = 0; i < 4; i++) SDL_FillRect(s, &border[i], white);
    SDL_UpdateRect(s, 0, 0, 0, 0);

    SDL_Delay(5000);
    SDL_Quit();
    printf("done\n");
    return 0;
}
