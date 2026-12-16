#ifndef SOUND_CONFIG_H
#define SOUND_CONFIG_H

#include "audio.h"

enum Color { BACKGROUND, PANEL, FOREGROUND, MUTED, BORDER, ACCENT, ON_ACCENT, SIGNAL, WARNING, COLOR_COUNT };
enum { MIN_WINDOW_WIDTH = 510, MIN_WINDOW_HEIGHT = 340 };

typedef struct {
    int width, height, radius, font_size, max_volume, volume_step;
    float scale;
    AudioKind tab;
    bool animations, meters, show_monitors, show_virtual, show_unavailable;
    long colors[COLOR_COUNT];
    char font[1024], mono[1024], picker[256];
} Config;

extern const char *const color_names[COLOR_COUNT];
extern const unsigned color_defaults[COLOR_COUNT];
bool config_read(Config *, const char *path);
bool config_tab(const char *, AudioKind *);
long config_color(const char *);

#endif
