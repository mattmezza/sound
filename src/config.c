#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const color_names[COLOR_COUNT] = {
    "background", "panel", "foreground", "muted", "border", "accent", "on_accent", "signal", "warning"
};
const unsigned color_defaults[COLOR_COUNT] = {
    0x101014, 0x1c1c22, 0xdbdee0, 0xa2a3a5, 0x3f3f46, 0x9fa4a6, 0x101014, 0x8ed7a6, 0xebc480
};

bool
config_tab(const char *text, AudioKind *tab)
{
    for (AudioKind kind = PLAYBACK; kind < AUDIO_KIND_COUNT; kind++) {
        if (!strcmp(text, audio_kind_name(kind))) {
            *tab = kind;
            return true;
        }
    }
    if (!strcmp(text, "profiles")) { *tab = PROFILE; return true; }
    return false;
}

long
config_color(const char *text)
{
    if (!text || text[0] != '#' || strlen(text) != 7) return -1;
    for (const char *p = text + 1; *p; p++) {
        if (!isxdigit((unsigned char)*p)) return -1;
    }
    return strtol(text + 1, NULL, 16);
}

static char *
trim(char *text)
{
    while (isspace((unsigned char)*text)) text++;
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) *--end = 0;
    return text;
}

static bool
number(const char *text, int *out, int min, int max)
{
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (!*text || *end || errno || value < min || value > max) return false;
    *out = (int)value;
    return true;
}

static bool
boolean(const char *text, bool *out)
{
    if (!strcmp(text, "true")) { *out = true; return true; }
    if (!strcmp(text, "false")) { *out = false; return true; }
    return false;
}

static bool
settings(Config *c, const char *section, const char *key, const char *text)
{
    if (!strcmp(section, "ui")) {
        if (!strcmp(key, "width")) return number(text, &c->width, MIN_WINDOW_WIDTH, 2400);
        if (!strcmp(key, "height")) return number(text, &c->height, MIN_WINDOW_HEIGHT, 1600);
        if (!strcmp(key, "corner_radius")) return number(text, &c->radius, 0, 24);
        if (!strcmp(key, "font_size")) return number(text, &c->font_size, 11, 24);
        if (!strcmp(key, "start_tab")) return config_tab(text, &c->tab);
        if (!strcmp(key, "animations")) return boolean(text, &c->animations);
        if (!strcmp(key, "scale")) {
            if (!strcmp(text, "auto")) { c->scale = 0; return true; }
            char *end;
            float scale = strtof(text, &end);
            if (*end || !isfinite(scale) || scale < 0.75f || scale > 8) return false;
            c->scale = scale;
            return true;
        }
        if (!strcmp(key, "font") || !strcmp(key, "mono")) {
            if (strlen(text) >= sizeof(c->font) || (*text && *text != '/')) return false;
            strcpy(!strcmp(key, "font") ? c->font : c->mono, text);
            return true;
        }
        for (int i = 0; i < COLOR_COUNT; i++) {
            if (!strcmp(key, color_names[i])) {
                long color = config_color(text);
                if (color < 0) return false;
                c->colors[i] = color;
                return true;
            }
        }
    }
    if (!strcmp(section, "audio")) {
        if (!strcmp(key, "max_volume")) return number(text, &c->max_volume, 100, 150);
        if (!strcmp(key, "volume_step")) return number(text, &c->volume_step, 1, 25);
        if (!strcmp(key, "meters")) return boolean(text, &c->meters);
        if (!strcmp(key, "show_monitors")) return boolean(text, &c->show_monitors);
        if (!strcmp(key, "show_virtual")) return boolean(text, &c->show_virtual);
        if (!strcmp(key, "show_unavailable")) return boolean(text, &c->show_unavailable);
    }
    if (!strcmp(section, "launch") && !strcmp(key, "picker")) {
        if (!*text || strlen(text) >= sizeof(c->picker)) return false;
        strcpy(c->picker, text);
        return true;
    }
    return false;
}

bool
config_read(Config *config, const char *path)
{
    *config = (Config){.width = 720, .height = 560, .radius = -1, .font_size = 14,
        .max_volume = 100, .volume_step = 5, .animations = true, .meters = true, .picker = "launch"};
    for (int i = 0; i < COLOR_COUNT; i++) config->colors[i] = -1;
    char fallback[4096];
    bool explicit_path = path != NULL;
    if (!path) {
        const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
        int length;
        if (xdg && xdg[0] == '/') length = snprintf(fallback, sizeof(fallback), "%s/sound/config.ini", xdg);
        else if (home && home[0] == '/') length = snprintf(fallback, sizeof(fallback), "%s/.config/sound/config.ini", home);
        else return true;
        if (length < 0 || (size_t)length >= sizeof(fallback)) return false;
        path = fallback;
    }
    FILE *file = fopen(path, "r");
    if (!file) {
        if (!explicit_path && errno == ENOENT) return true;
        fprintf(stderr, "sound: %s: %s\n", path, strerror(errno));
        return false;
    }
    char *line = NULL, section[32] = "";
    size_t capacity = 0;
    unsigned number_line = 0;
    bool valid = true;
    while (getline(&line, &capacity, file) >= 0) {
        number_line++;
        char *text = trim(line);
        if (!*text || *text == '#' || *text == ';') continue;
        size_t length = strlen(text);
        if (*text == '[' && length > 2 && length - 2 < sizeof(section) && text[length - 1] == ']') {
            text[length - 1] = 0;
            strcpy(section, text + 1);
            continue;
        }
        char *equal = strchr(text, '=');
        if (equal) {
            *equal = 0;
            if (settings(config, section, trim(text), trim(equal + 1))) continue;
        }
        fprintf(stderr, "sound: %s:%u: invalid setting\n", path, number_line);
        valid = false;
        break;
    }
    free(line);
    if (ferror(file)) valid = false;
    fclose(file);
    return valid;
}
