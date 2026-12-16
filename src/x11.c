#include "ui.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cui/cui_software.h>
#include <cui/cui_text.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern const unsigned char geist_start[], geist_end[], geist_medium_start[], geist_medium_end[];
extern const unsigned char geist_mono_start[], geist_mono_end[];

typedef struct {
    Display *display;
    int screen, width, height, screen_width, screen_height;
    Window root, resource_root, window, settings_window;
    Atom wm_delete, manager, settings_selection, settings_property;
    GC gc;
    XImage *image;
    cui_software *renderer;
    cui_font *font, *medium, *mono;
    cui_context *context;
    View view;
    bool closed, dirty, exposed, rendered, resources_changed;
} X11;

enum { DEFAULT_DPI = 96, MAX_WINDOW_SIZE = 8192 };

typedef struct {
    long colors[3][COLOR_COUNT];
    int radius[2];
    char font[2][1024], mono[2][1024];
} Resources;

static const char *const global_colors[COLOR_COUNT] = {
    "background", NULL, "foreground", "color8", NULL, "cursorColor", "background", NULL, NULL
};

static const char *const mwm_colors[COLOR_COUNT] = {
    "normbg", "statusbg", "normfg", NULL, "normborder", "selbg", "selfg", "traysuccess", "systemwarn"
};

static uint32_t
settings_uint(const unsigned char *data, unsigned bytes, bool little_endian)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; i++)
        value = (value << 8) | data[little_endian ? bytes - 1 - i : i];
    return value;
}

static double
parse_settings_dpi(const unsigned char *data, size_t size)
{
    if (size < 12 || (data[0] != LSBFirst && data[0] != MSBFirst)) return 0;
    bool little_endian = data[0] == LSBFirst;
    uint32_t count = settings_uint(data + 8, 4, little_endian);
    const unsigned char *end = data + size;
    data += 12;
    for (uint32_t i = 0; i < count; i++) {
        if (end - data < 8) return 0;
        unsigned type = data[0];
        size_t name_size = settings_uint(data + 2, 2, little_endian);
        /* The padded name is followed by a four-byte change serial. */
        size_t header_size = 8 + ((name_size + 3) & ~(size_t)3);
        if ((size_t)(end - data) < header_size) return 0;
        bool is_dpi = type == 0 && name_size == sizeof("Xft/DPI") - 1 &&
            memcmp(data + 4, "Xft/DPI", name_size) == 0;
        data += header_size;
        size_t value_size;
        switch (type) {
        case 0:
            if (end - data < 4) return 0;
            if (is_dpi) return settings_uint(data, 4, little_endian) / 1024.0;
            value_size = 4;
            break;
        case 1:
            if (end - data < 4) return 0;
            value_size = settings_uint(data, 4, little_endian);
            data += 4;
            if (value_size > (size_t)(end - data)) return 0;
            value_size = (value_size + 3) & ~(size_t)3;
            break;
        case 2: value_size = 8; break;
        default: return 0;
        }
        if (value_size > (size_t)(end - data)) return 0;
        data += value_size;
    }
    return 0;
}

static double
settings_dpi(X11 *x)
{
    Atom type;
    int format, status = BadWindow;
    unsigned long count, remaining;
    unsigned char *data = NULL;
    /* Keep the selection owner alive while subscribing and reading its property. */
    XGrabServer(x->display);
    Window owner = XGetSelectionOwner(x->display, x->settings_selection);
    if (owner != None) {
        if (owner != x->settings_window)
            XSelectInput(x->display, owner, StructureNotifyMask | PropertyChangeMask);
        status = XGetWindowProperty(x->display, owner, x->settings_property, 0, 65536, False,
            x->settings_property, &type, &format, &count, &remaining, &data);
    }
    x->settings_window = owner;
    XUngrabServer(x->display);
    XFlush(x->display);
    double dpi = 0;
    if (status == Success && type == x->settings_property && format == 8 && !remaining && data)
        dpi = parse_settings_dpi(data, count);
    if (data) XFree(data);
    return dpi;
}

static bool
valid_dpi(double dpi)
{
    return dpi >= 48 && dpi <= 768;
}

static float
session_scale(X11 *x, XrmDatabase database)
{
    double dpi = settings_dpi(x);
    if (!valid_dpi(dpi) && database) {
        char *type;
        XrmValue value;
        if (XrmGetResource(database, "Xft.dpi", "Xft.Dpi", &type, &value) && !strcmp(type, "String")) {
            char *end;
            dpi = strtod(value.addr, &end);
            end += strspn(end, " \t\r\n");
            if (*end) dpi = 0;
        }
    }
    return valid_dpi(dpi) ? (float)(dpi / DEFAULT_DPI) : 1;
}

static Bool
resource(XrmDatabase *database, XrmBindingList bindings, XrmQuarkList quarks, XrmRepresentation *type,
    XrmValue *value, XPointer pointer)
{
    (void)database; (void)bindings; (void)type;
    Resources *resources = (Resources *)pointer;
    if (!value->addr || !quarks[0]) return False;
    const char *section = XrmQuarkToString(quarks[0]), *key = section;
    int group = 0;
    if (quarks[1]) {
        if (quarks[2]) return False;
        if (!strcasecmp(section, "mwm")) group = 1;
        else if (!strcasecmp(section, "sound")) group = 2;
        else return False;
        key = XrmQuarkToString(quarks[1]);
    }
    const char *const *names = group == 0 ? global_colors : group == 1 ? mwm_colors : color_names;
    for (int i = 0; i < COLOR_COUNT; i++) {
        const char *name = names[i];
        if ((name && !strcasecmp(name, key)) || (group == 2 && i == ON_ACCENT && !strcasecmp(key, "onAccent"))) {
            long color = config_color(value->addr);
            if (color >= 0) resources->colors[group][i] = color;
        }
    }
    if (!group) return False;
    int layer = group - 1;
    if (!strcasecmp(key, "cornerRadius") || !strcasecmp(key, "corner_radius")) {
        char *end;
        long radius = strtol(value->addr, &end, 10);
        if (end != value->addr && !*end && radius >= 0 && radius <= 24) resources->radius[layer] = (int)radius;
    }
    if ((!strcasecmp(key, "font") || !strcasecmp(key, "mono")) && value->addr[0] == '/') {
        char *path = !strcasecmp(key, "font") ? resources->font[layer] : resources->mono[layer];
        snprintf(path, sizeof(resources->font[layer]), "%s", value->addr);
    }
    return False;
}

static void
load_resources(X11 *x, const Config *config, char font[1024], char mono[1024])
{
    Resources resources = {.radius = {-1, -1}};
    for (int group = 0; group < 3; group++) {
        for (int i = 0; i < COLOR_COUNT; i++) resources.colors[group][i] = -1;
    }
    Atom type;
    int format;
    unsigned long count, remaining;
    unsigned char *data = NULL;
    XrmDatabase database = NULL;
    if (XGetWindowProperty(x->display, x->resource_root, XA_RESOURCE_MANAGER, 0, 262144, False,
        XA_STRING, &type, &format, &count, &remaining, &data) == Success &&
        data && format == 8 && type == XA_STRING && !remaining) {
        database = XrmGetStringDatabase((char *)data);
        XrmName names[] = {NULLQUARK};
        XrmClass classes[] = {NULLQUARK};
        if (database)
            XrmEnumerateDatabase(database, names, classes, XrmEnumAllLevels, resource, (XPointer)&resources);
    }
    if (data) XFree(data);
    float scale = config->scale > 0 ? config->scale : session_scale(x, database);
    if (database) XrmDestroyDatabase(database);
    /* Fit the minimum logical layout on the screen even at high DPI. */
    x->view.scale = fminf(scale, fminf((float)x->screen_width / MIN_WINDOW_WIDTH,
        (float)x->screen_height / MIN_WINDOW_HEIGHT));
    unsigned colors[COLOR_COUNT];
    for (int i = 0; i < COLOR_COUNT; i++) {
        colors[i] = color_defaults[i];
        for (int group = 0; group < 3; group++) {
            if (resources.colors[group][i] >= 0) colors[i] = (unsigned)resources.colors[group][i];
        }
        if (config->colors[i] >= 0) colors[i] = (unsigned)config->colors[i];
    }
    if (colors[PANEL] == colors[BACKGROUND] && resources.colors[2][PANEL] < 0 && config->colors[PANEL] < 0) {
        unsigned panel = 0;
        for (unsigned shift = 0; shift < 24; shift += 8) {
            unsigned base = (colors[BACKGROUND] >> shift) & 255;
            unsigned border = (colors[BORDER] >> shift) & 255;
            panel |= ((base * 4 + border) / 5) << shift;
        }
        colors[PANEL] = panel;
    }
    int radius = 6;
    for (int layer = 0; layer < 2; layer++) {
        if (resources.radius[layer] >= 0) radius = resources.radius[layer];
        if (font && *resources.font[layer]) strcpy(font, resources.font[layer]);
        if (mono && *resources.mono[layer]) strcpy(mono, resources.mono[layer]);
    }
    if (config->radius >= 0) radius = config->radius;
    if (font && *config->font) strcpy(font, config->font);
    if (mono && *config->mono) strcpy(mono, config->mono);
    view_theme(&x->view, colors, radius);
}

static cui_font *
open_font(const char *path, const unsigned char *start, const unsigned char *end)
{
    if (*path) {
        cui_font *font = cui_font_open(path);
        if (font) return font;
        fprintf(stderr, "sound: could not open %s, using the embedded face\n", path);
    }
    return cui_font_open_memory(start, (size_t)((uintptr_t)end - (uintptr_t)start));
}

static bool
resize(X11 *x)
{
    if (x->width < 1 || x->height < 1 || x->width > MAX_WINDOW_SIZE || x->height > MAX_WINDOW_SIZE) return false;
    if (x->image && x->image->width == x->width && x->image->height == x->height) return true;
    XImage *image = XCreateImage(x->display, DefaultVisual(x->display, x->screen),
        (unsigned)DefaultDepth(x->display, x->screen), ZPixmap, 0, NULL,
        (unsigned)x->width, (unsigned)x->height, 32, 0);
    if (!image) return false;
    image->data = calloc((size_t)image->bytes_per_line, (size_t)x->height);
    if (!image->data || !cui_software_resize(x->renderer, (unsigned)x->width, (unsigned)x->height)) {
        XDestroyImage(image);
        return false;
    }
    if (x->image) XDestroyImage(x->image);
    x->image = image;
    x->rendered = false;
    return true;
}

static unsigned long
pixel_channel(unsigned char value, unsigned long mask)
{
    if (!mask) return 0;
    unsigned shift = 0;
    while (((mask >> shift) & 1) == 0) shift++;
    return ((((mask >> shift) * value + 127) / 255) << shift) & mask;
}

static bool
paint(X11 *x, cui_draw_list list)
{
    if (!list.commands || !resize(x) || !cui_software_render(x->renderer, &list, x->view.theme.background)) return false;
    const unsigned char *rgba = cui_software_pixels(x->renderer, NULL, NULL);
    XImage *image = x->image;
    bool direct = image->bits_per_pixel == 32 && image->byte_order == LSBFirst &&
        image->red_mask == 0xff0000 && image->green_mask == 0xff00 && image->blue_mask == 0xff;
    for (int row = 0; row < x->height; row++) {
        unsigned char *dest = (unsigned char *)image->data + row * image->bytes_per_line;
        for (int col = 0; col < x->width; col++, rgba += 4) {
            if (direct) {
                dest[col * 4 + 0] = rgba[2];
                dest[col * 4 + 1] = rgba[1];
                dest[col * 4 + 2] = rgba[0];
                dest[col * 4 + 3] = 255;
            } else {
                XPutPixel(image, col, row, pixel_channel(rgba[0], image->red_mask) |
                    pixel_channel(rgba[1], image->green_mask) | pixel_channel(rgba[2], image->blue_mask));
            }
        }
    }
    return true;
}

static void
present(X11 *x)
{
    XPutImage(x->display, x->window, x->gc, x->image, 0, 0, 0, 0,
        (unsigned)x->image->width, (unsigned)x->image->height);
    XFlush(x->display);
}

static cui_key
keycode(KeySym symbol)
{
    if ((symbol >= XK_0 && symbol <= XK_9) || symbol == XK_w || symbol == XK_W)
        return cui_key_from_character((char)symbol);
    switch (symbol) {
    case XK_Escape: return CUI_KEY_ESCAPE;
    case XK_Tab: case XK_ISO_Left_Tab: return CUI_KEY_TAB;
    case XK_Return: case XK_KP_Enter: return CUI_KEY_ENTER;
    case XK_space: return CUI_KEY_SPACE;
    case XK_Left: return CUI_KEY_LEFT;
    case XK_Right: return CUI_KEY_RIGHT;
    case XK_Up: return CUI_KEY_UP;
    case XK_Down: return CUI_KEY_DOWN;
    case XK_Home: return CUI_KEY_HOME;
    case XK_End: return CUI_KEY_END;
    case XK_Page_Up: return CUI_KEY_PAGEUP;
    case XK_Page_Down: return CUI_KEY_PAGEDOWN;
    default: return CUI_KEY_NONE;
    }
}

static unsigned
modifiers(unsigned state)
{
    return ((state & ShiftMask) ? CUI_MOD_SHIFT : 0) | ((state & ControlMask) ? CUI_MOD_CTRL : 0) |
        ((state & Mod1Mask) ? CUI_MOD_ALT : 0) | ((state & Mod4Mask) ? CUI_MOD_META : 0);
}

static void
button_event(X11 *x, XButtonEvent event, bool down)
{
    if (event.button >= Button4) {
        if (down && event.button <= 7) {
            cui_event scroll = {.type = CUI_EVENT_SCROLL, .x = event.x, .y = event.y,
                .dy = event.button == Button4 ? 1 : event.button == Button5 ? -1 : 0,
                .dx = event.button == 6 ? 1 : event.button == 7 ? -1 : 0,
                .modifiers = modifiers(event.state)};
            cui_queue_event(x->context, scroll);
        }
        return;
    }
    cui_queue_event(x->context, (cui_event){.type = down ? CUI_EVENT_POINTER_DOWN : CUI_EVENT_POINTER_UP,
        .x = event.x, .y = event.y, .modifiers = modifiers(event.state),
        .pointer_button = event.button == Button3 ? CUI_POINTER_SECONDARY :
            event.button == Button2 ? CUI_POINTER_MIDDLE : CUI_POINTER_PRIMARY});
}

static void
handle(X11 *x, XEvent event)
{
    switch (event.type) {
    case Expose: x->exposed = true; break;
    case ConfigureNotify:
        if (event.xconfigure.window == x->root) {
            x->screen_width = event.xconfigure.width;
            x->screen_height = event.xconfigure.height;
            x->resources_changed = true;
        } else if (event.xconfigure.window == x->window &&
            (x->width != event.xconfigure.width || x->height != event.xconfigure.height)) {
            x->width = event.xconfigure.width;
            x->height = event.xconfigure.height;
            x->dirty = true;
        }
        break;
    case PropertyNotify:
        if ((event.xproperty.window == x->resource_root && event.xproperty.atom == XA_RESOURCE_MANAGER) ||
            (event.xproperty.window == x->settings_window && event.xproperty.atom == x->settings_property))
            x->resources_changed = true;
        break;
    case ClientMessage:
        if (event.xclient.window == x->window && (Atom)event.xclient.data.l[0] == x->wm_delete)
            x->closed = true;
        if (event.xclient.window == x->root && event.xclient.message_type == x->manager &&
            event.xclient.format == 32 && (Atom)event.xclient.data.l[1] == x->settings_selection)
            x->resources_changed = true;
        break;
    case DestroyNotify:
        if (event.xdestroywindow.window == x->window) { x->closed = true; x->window = 0; }
        if (event.xdestroywindow.window == x->settings_window) {
            x->settings_window = None;
            x->resources_changed = true;
        }
        break;
    case KeyPress: case KeyRelease: {
        cui_key key = keycode(XLookupKeysym(&event.xkey, 0));
        unsigned mods = modifiers(event.xkey.state);
        if (event.type == KeyPress && key == CUI_KEY_W && mods == CUI_MOD_CTRL) {
            x->closed = true;
            break;
        }
        if (event.type == KeyPress && view_key(&x->view, key, mods)) break;
        if (event.type == KeyPress && key == CUI_KEY_ESCAPE && !mods) x->closed = true;
        else if (key != CUI_KEY_NONE) cui_queue_event(x->context, (cui_event){
            .type = event.type == KeyPress ? CUI_EVENT_KEY_DOWN : CUI_EVENT_KEY_UP, .key = key, .modifiers = mods});
        break;
    }
    case ButtonPress: case ButtonRelease:
        button_event(x, event.xbutton, event.type == ButtonPress);
        break;
    case MotionNotify:
        cui_queue_event(x->context, (cui_event){.type = CUI_EVENT_POINTER_MOVE,
            .x = event.xmotion.x, .y = event.xmotion.y, .modifiers = modifiers(event.xmotion.state)});
        break;
    case EnterNotify: case LeaveNotify:
        cui_queue_event(x->context, (cui_event){.type = event.type == EnterNotify ? CUI_EVENT_POINTER_ENTER :
            CUI_EVENT_POINTER_LEAVE, .x = event.xcrossing.x, .y = event.xcrossing.y});
        break;
    case FocusOut: cui_queue_event(x->context, (cui_event){.type = CUI_EVENT_CANCEL}); break;
    }
}

static int
window_dimension(float pixels, int screen_dimension)
{
    return (int)lroundf(fmaxf(1, fminf(pixels, fminf(screen_dimension, MAX_WINDOW_SIZE))));
}

static void
window_hints(X11 *x)
{
    XSizeHints hints = {.flags = PMinSize,
        .min_width = window_dimension(MIN_WINDOW_WIDTH * x->view.scale, x->screen_width),
        .min_height = window_dimension(MIN_WINDOW_HEIGHT * x->view.scale, x->screen_height)};
    XSetWMNormalHints(x->display, x->window, &hints);
}

static void
refresh_resources(X11 *x, const Config *config)
{
    float previous = x->view.scale;
    load_resources(x, config, NULL, NULL);
    x->resources_changed = false;
    x->dirty = true;
    if (x->view.scale == previous) return;

    float ratio = x->view.scale / previous;
    for (int i = 0; i < AUDIO_KIND_COUNT; i++) x->view.scroll[i].y *= ratio;
    x->view.detail_scroll.y *= ratio;
    x->view.tabs_animation = (cui_tab_animation){0};
    cui_queue_event(x->context, (cui_event){.type = CUI_EVENT_CANCEL});
    window_hints(x);
    int width = window_dimension(fmaxf(x->width * ratio, MIN_WINDOW_WIDTH * x->view.scale), x->screen_width);
    int height = window_dimension(fmaxf(x->height * ratio, MIN_WINDOW_HEIGHT * x->view.scale), x->screen_height);
    int left, top;
    Window child;
    if (XTranslateCoordinates(x->display, x->window, x->root, 0, 0, &left, &top, &child)) {
        int x_pos = (int)fmaxf(0, fminf(left, x->screen_width - width));
        int y_pos = (int)fmaxf(0, fminf(top, x->screen_height - height));
        if (left != x_pos || top != y_pos) {
            XMoveResizeWindow(x->display, x->window, x_pos, y_pos, (unsigned)width, (unsigned)height);
            return;
        }
    }
    XResizeWindow(x->display, x->window, (unsigned)width, (unsigned)height);
}

static bool
open_window(X11 *x, const Config *config)
{
    x->width = window_dimension(config->width * x->view.scale, x->screen_width);
    x->height = window_dimension(config->height * x->view.scale, x->screen_height);
    int left = (x->screen_width - x->width) / 2;
    int top = (x->screen_height - x->height) / 2;
    x->window = XCreateSimpleWindow(x->display, x->root, left, top, (unsigned)x->width,
        (unsigned)x->height, 0, 0, 0x101014);
    XSelectInput(x->display, x->window, StructureNotifyMask | ExposureMask | KeyPressMask |
        KeyReleaseMask | FocusChangeMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
        EnterWindowMask | LeaveWindowMask);
    XStoreName(x->display, x->window, "Sound");
    Atom name = XInternAtom(x->display, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(x->display, "UTF8_STRING", False);
    XChangeProperty(x->display, x->window, name, utf8, 8, PropModeReplace, (const unsigned char *)"Sound", 5);
    XClassHint class_hint = {.res_name = "sound", .res_class = "Sound"};
    XSetClassHint(x->display, x->window, &class_hint);
    Atom type = XInternAtom(x->display, "_NET_WM_WINDOW_TYPE", False);
    Atom dialog = XInternAtom(x->display, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    XChangeProperty(x->display, x->window, type, XA_ATOM, 32, PropModeReplace,
        (const unsigned char *)&dialog, 1);
    window_hints(x);
    x->wm_delete = XInternAtom(x->display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(x->display, x->window, &x->wm_delete, 1);
    x->gc = XCreateGC(x->display, x->window, 0, NULL);
    return x->gc != NULL && resize(x);
}

static bool
run(X11 *x, const Config *config, Audio *audio)
{
    int fd = ConnectionNumber(x->display);
    int64_t start = monotonic_ms(), last = start - 16, retry = start;
    uint64_t revision = UINT64_MAX;
    x->dirty = true;
    while (!x->closed) {
        while (XPending(x->display)) {
            XEvent event;
            XNextEvent(x->display, &event);
            handle(x, event);
        }
        if (x->closed) break;
        if (x->resources_changed) refresh_resources(x, config);
        int64_t now = monotonic_ms();
        bool offline = audio_state(audio) == AUDIO_OFFLINE;
        if (!offline) retry = now + 1500;
        if (offline && now >= retry) {
            audio_reconnect(audio);
            offline = false;
            retry = now + 1500;
        }
        if (audio_revision(audio) != revision) {
            revision = audio_revision(audio);
            x->dirty = true;
        }
        if (x->view.notice_until && x->view.notice_until <= now) {
            x->view.notice_until = 0;
            x->dirty = true;
        }
        bool redraw = x->dirty || cui_needs_redraw(x->context);
        if ((redraw && now - last >= 16) || (x->view.needs_meter_tick && now - last >= 40)) {
            cui_draw_list list = view_frame(&x->view, x->width, x->height, (now - start) / 1000.0,
                (float)fmin(0.05, (now - last) / 1000.0));
            x->rendered = paint(x, list);
            x->dirty = false;
            x->exposed = true;
            last = now;
            if (!x->rendered) {
                fprintf(stderr, "sound: CUI could not render a frame (%d)\n", cui_last_error(x->context));
                return false;
            }
        }
        if (x->exposed && x->rendered) { present(x); x->exposed = false; }
        int64_t wake = now + 1500;
        if (redraw || cui_needs_redraw(x->context)) wake = last + 16;
        else if (x->view.needs_meter_tick) wake = last + 40;
        if (offline && retry < wake) wake = retry;
        if (x->view.notice_until && x->view.notice_until < wake) wake = x->view.notice_until;
        if (audio_step(audio, fd, (int)fmax(0, wake - monotonic_ms())) < 0) return false;
    }
    return true;
}

int
mixer(const Config *config, AudioKind tab)
{
    X11 x = {0};
    x.display = XOpenDisplay(NULL);
    if (!x.display) { fputs("sound: cannot open the X11 display\n", stderr); return 1; }
    XrmInitialize();
    x.screen = DefaultScreen(x.display);
    x.root = RootWindow(x.display, x.screen);
    x.resource_root = RootWindow(x.display, 0);
    x.screen_width = DisplayWidth(x.display, x.screen);
    x.screen_height = DisplayHeight(x.display, x.screen);
    XSelectInput(x.display, x.root, PropertyChangeMask | StructureNotifyMask);
    if (x.resource_root != x.root) XSelectInput(x.display, x.resource_root, PropertyChangeMask);
    if (!config->scale) {
        char selection[32];
        snprintf(selection, sizeof(selection), "_XSETTINGS_S%d", x.screen);
        x.manager = XInternAtom(x.display, "MANAGER", False);
        x.settings_selection = XInternAtom(x.display, selection, False);
        x.settings_property = XInternAtom(x.display, "_XSETTINGS_SETTINGS", False);
    }
    Audio *audio = audio_open();
    int status = 1;
    char font[1024] = "", mono[1024] = "";
    view_init(&x.view, config, audio, NULL, tab);
    load_resources(&x, config, font, mono);
    x.font = open_font(font, geist_start, geist_end);
    x.medium = *font ? NULL : open_font("", geist_medium_start, geist_medium_end);
    x.mono = open_font(mono, geist_mono_start, geist_mono_end);
    if (!audio || !x.font || !x.mono) goto cleanup;
    cui_font_set_style(x.font, (cui_text_style){.monospace = true}, x.mono);
    if (x.medium) cui_font_set_style(x.font, (cui_text_style){.weight = CUI_TEXT_WEIGHT_MEDIUM}, x.medium);
    x.context = cui_create((cui_config){.width = config->width, .height = config->height,
        .max_elements = 4096, .max_commands = 8192, .frame_bytes = 768 * 1024,
        .measure = cui_font_measure, .measure_styled = cui_font_measure_styled,
        .measure_user = x.font, .font_metrics = cui_font_get_metrics});
    x.renderer = cui_software_create(1, 1, x.font);
    if (!x.context || !x.renderer || !open_window(&x, config)) goto cleanup;
    x.view.ui = x.context;
    XMapRaised(x.display, x.window);
    XFlush(x.display);
    status = run(&x, config, audio) ? 0 : 1;

cleanup:
    if (status) fputs("sound: could not initialize the mixer\n", stderr);
    if (x.image) XDestroyImage(x.image);
    cui_software_destroy(x.renderer);
    cui_destroy(x.context);
    cui_font_close(x.font);
    cui_font_close(x.medium);
    cui_font_close(x.mono);
    if (x.gc) XFreeGC(x.display, x.gc);
    if (x.window) XDestroyWindow(x.display, x.window);
    XCloseDisplay(x.display);
    view_finish(&x.view);
    audio_close(audio);
    return status;
}
