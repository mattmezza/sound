#include "ui.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern const unsigned char sound_icons[];
enum Icon { SPEAKER, MUTED_SPEAKER, MIC, PLAY, CARD, CHECK, BACK, NEXT, SETTINGS, ICON_COUNT };
enum { ICON_SIZE = 24 };
static const char *const labels[] = {"Playback", "Recording", "Output", "Input", "Profiles"};

static cui_color
rgb(unsigned color)
{
    return (cui_color){color >> 16, color >> 8, color, 255};
}

static float
px(const View *view, float value)
{
    return view->config->scale * value;
}

static cui_color
mix(cui_color a, cui_color b, float weight)
{
    return cui_color_mix_oklab(a, b, weight);
}

void
view_theme(View *view, const unsigned colors[COLOR_COUNT], int radius)
{
    cui_theme theme = cui_theme_dark();
    theme.background = rgb(colors[BACKGROUND]);
    theme.surface = rgb(colors[PANEL]);
    theme.text = rgb(colors[FOREGROUND]);
    theme.muted = rgb(colors[MUTED]);
    theme.border = rgb(colors[BORDER]);
    theme.primary = theme.accent = theme.focus = rgb(colors[ACCENT]);
    theme.on_primary = rgb(colors[ON_ACCENT]);
    theme.success = rgb(colors[SIGNAL]);
    theme.warning = rgb(colors[WARNING]);
    theme.radius = px(view, radius);
    theme.font_size = px(view, view->config->font_size);
    theme.title_bar = theme.background;
    theme.tab_bar = theme.background;
    theme.tab_foreground = theme.muted;
    theme.tab_active = theme.accent;
    theme.tab_active_foreground = theme.text;
    theme.input_background = theme.surface;
    theme.scrollbar = (cui_scrollbar_style){.thickness = px(view, 5), .thumb_radius = px(view, 3),
        .no_track = true, .no_fade = true, .custom_thumb_color = true, .thumb_color = theme.border};
    view->theme = theme;
    view->signal = theme.success;
}

void
view_init(View *view, const Config *config, Audio *audio, cui_context *context, AudioKind tab)
{
    *view = (View){.ui = context, .config = config, .audio = audio, .tab = tab,
        .selection = PA_INVALID_INDEX, .testing = PA_INVALID_INDEX,
        .monitors = config->show_monitors, .virtual_devices = config->show_virtual, .unavailable = config->show_unavailable};
    view_theme(view, color_defaults, config->radius < 0 ? 6 : config->radius);
}

static void
notice(View *view, const char *message)
{
    snprintf(view->notice, sizeof(view->notice), "%s", message);
    view->notice_until = monotonic_ms() + 4600;
}

static void
select_tab(View *view, AudioKind tab)
{
    view->tab = tab;
    view->page = MIXER;
    view->testing = PA_INVALID_INDEX;
    cui_invalidate(view->ui);
}

bool
view_key(View *view, cui_key key, unsigned modifiers)
{
    if (modifiers) return false;
    if (key >= CUI_KEY_1 && key <= CUI_KEY_5) {
        select_tab(view, (AudioKind)(key - CUI_KEY_1));
        return true;
    }
    if (key == CUI_KEY_ESCAPE && view->page != MIXER) {
        view->page = (view->page == PORT || view->page == EQUALIZER) ? DEVICE : MIXER;
        view->detail_scroll = (cui_scroll_state){0};
        view->testing = PA_INVALID_INDEX;
        cui_invalidate(view->ui);
        return true;
    }
    return false;
}

static bool
box(View *view, cui_id id, cui_box options)
{
    cui_begin_box(view->ui, id, options);
    if (cui_last_error(view->ui) == CUI_OK) return true;
    cui_end_box(view->ui);
    return false;
}

static void end(View *view) { cui_end_box(view->ui); }
static cui_id id(View *view, const char *name) { return cui_id_from(view->ui, name); }

static void
spacer(View *view, float width, float height)
{
    if (box(view, 0, (cui_box){.width = width, .height = height})) end(view);
}

static void
icon(View *view, enum Icon index, float size, cui_color color)
{
    static unsigned char pixels[ICON_COUNT][ICON_SIZE * ICON_SIZE * 4];
    static bool ready;
    if (!ready) {
        for (size_t i = 0; i < ICON_COUNT; i++) {
            for (size_t j = 0; j < ICON_SIZE * ICON_SIZE; j++) {
                unsigned char *pixel = &pixels[i][4 * j];
                pixel[0] = pixel[1] = pixel[2] = 255;
                pixel[3] = sound_icons[i * ICON_SIZE * ICON_SIZE + j];
            }
        }
        ready = true;
    }
    cui_paint_bitmap(view->ui, 0, (cui_bitmap_paint){
        .bitmap = {pixels[index], ICON_SIZE, ICON_SIZE, ICON_SIZE * 4, 1},
        .opacity = 1, .custom_tint = true, .tint = color
    }, (cui_box){.width = px(view, size), .height = px(view, size)});
}

static void
text(View *view, const char *value, float size, cui_color color, bool mono, bool medium)
{
    cui_text_ex(view->ui, cui_string(value), px(view, size), color, 0,
        (cui_text_style){.monospace = mono, .weight = medium ? CUI_TEXT_WEIGHT_MEDIUM : CUI_TEXT_WEIGHT_NORMAL});
}

static void
ellipsize(View *view, const char *key, const char *value, float size, cui_color color, bool medium)
{
    char line[768];
    snprintf(line, sizeof(line), "%s", value);
    for (char *p = line; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    cui_text_ellipsis(view->ui, id(view, key), cui_string(line), (cui_text_ellipsis_options){
        .width = -1, .font_size = px(view, size), .color = color,
        .text_style = {.weight = medium ? CUI_TEXT_WEIGHT_MEDIUM : CUI_TEXT_WEIGHT_NORMAL}
    });
}

static bool
button(View *view, const char *key, const char *label, bool solid, bool disabled, float max_label)
{
    cui_theme *t = &view->theme;
    cui_color background = solid ? t->surface : t->background;
    cui_color normal = solid ? mix(t->surface, t->border, .36f) : (cui_color){0,0,0,0};
    return cui_button_ex(view->ui, id(view, key), t, cui_string(label), (cui_button_options){
        .variant = CUI_BUTTON_CUSTOM, .size = CUI_CONTROL_SMALL, .disabled = disabled,
        .height = px(view, 30), .font_size = t->font_size - px(view, 1), .label_width = max_label,
        .rounding = CUI_BUTTON_ROUNDED_CUSTOM, .radius = t->radius, .custom_colors = true,
        .colors = {.normal = normal, .hover = mix(background, t->accent, .14f),
            .active = mix(background, t->accent, .23f), .foreground = t->text}
    });
}

static void
pill(View *view, const char *label, cui_color foreground)
{
    cui_theme *t = &view->theme;
    if (box(view, 0, (cui_box){.row = true, .height = px(view, 21), .align_y = CUI_ALIGN_CENTER,
        .gap = px(view, 5), .radius = t->radius, .background = mix(t->surface, foreground, .12f)})) {
        spacer(view, px(view, 2), 0);
        text(view, label, 11, foreground, false, true);
        spacer(view, px(view, 2), 0);
        end(view);
    }
}

static void
page(View *view, Page target, const AudioItem *item)
{
    view->page = target;
    view->selection = item->id;
    snprintf(view->selection_name, sizeof(view->selection_name), "%s", item->name);
    view->detail_scroll = (cui_scroll_state){0};
    cui_invalidate(view->ui);
}

static bool
mutate(View *view, AudioKind kind, const AudioItem *item, AudioAction action, double value,
    const char *target)
{
    if (audio_apply(view->audio, kind, item, action, value, target)) {
        cui_invalidate(view->ui);
        return true;
    }
    const char *message = audio_error(view->audio);
    notice(view, *message ? message : "Audio action unavailable");
    return false;
}

static void
eq_start(View *view)
{
    view->eq_due = 0;
    int pipefd[2];
    if (pipe(pipefd) < 0) { notice(view, "Could not start the equalizer"); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDERR_FILENO) < 0) _exit(126);
        close(pipefd[1]);
        char gain[EQ_BANDS][12];
        const char *args[6 + EQ_BANDS] = {"sound", "eq", audio_kind_name(view->eq_kind), view->eq_name,
            view->eq.enabled ? "set" : "off"};
        if (view->eq.enabled) {
            for (size_t i = 0; i < EQ_BANDS; i++) {
                snprintf(gain[i], sizeof(gain[i]), "%.1f", view->eq.gain[i] / 10.0);
                args[5 + i] = gain[i];
            }
        }
        execv("/proc/self/exe", (char *const *)args);
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) {
        close(pipefd[0]);
        notice(view, "Could not start the equalizer");
        return;
    }
    view->eq_pid = pid;
    view->eq_pipe = pipefd[0];
}

static void
eq_reap(View *view, bool wait)
{
    if (!view->eq_pid) return;
    int status;
    pid_t result;
    do { result = waitpid(view->eq_pid, &status, wait ? 0 : WNOHANG); } while (result < 0 && errno == EINTR);
    if (!result) return;
    char message[EQ_ERROR_SIZE] = "";
    ssize_t length = read(view->eq_pipe, message, sizeof(message) - 1);
    close(view->eq_pipe);
    view->eq_pid = 0;
    if (result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) return;
    if (length > 0) message[strcspn(message, "\n")] = 0;
    notice(view, *message ? message : "Could not update the equalizer");
    eq_load(view->eq_kind, view->eq_name, &view->eq, message);
    view->eq_due = 0;
}

void
view_finish(View *view)
{
    eq_reap(view, true);
    if (view->eq_due) {
        eq_start(view);
        eq_reap(view, true);
    }
}

static void
open_equalizer(View *view, const AudioItem *item)
{
    if (view->eq_pid || view->eq_due) {
        notice(view, "Finishing the previous equalizer change");
        return;
    }
    char message[EQ_ERROR_SIZE];
    if (!eq_load(view->tab, item->name, &view->eq, message)) { notice(view, message); return; }
    view->eq_kind = view->tab;
    snprintf(view->eq_name, sizeof(view->eq_name), "%s", item->name);
    view->testing = PA_INVALID_INDEX;
    page(view, EQUALIZER, item);
}

static float
signal_fraction(float signal)
{
    return signal > .001f ? fminf(1, (20 * log10f(signal) + 60) / 60) : 0;
}

static void
signal_meter(View *view, float signal, float width, float height)
{
    cui_theme *t = &view->theme;
    float fraction = signal_fraction(signal);
    if (box(view, 0, (cui_box){.width = width, .height = height, .radius = fminf(t->radius, height / 2),
        .background = mix(t->surface, t->border, .52f)})) {
        if (fraction > 0) {
            float color = fminf(1, fmaxf(0, (fraction - .82f) / .16f));
            if (box(view, 0, (cui_box){.width = fmaxf(1, width * fraction), .height = height,
                .radius = fminf(t->radius, height / 2), .background = mix(view->signal, t->warning, color)}))
                end(view);
        }
        end(view);
    }
}

static bool
slider(View *view, const char *key, const char *label, float width, float *value,
    float min, float max, bool disabled, bool muted)
{
    cui_theme *t = &view->theme;
    cui_id control = id(view, key);
    bool changed = false;
    if (box(view, control, (cui_box){.width = width, .height = px(view, 23), .row = true,
        .align_y = CUI_ALIGN_CENTER, .radius = t->radius, .border = t->focus,
        .border_width = cui_focused(view->ui) == control ? 1 : 0})) {
        changed = cui_base_slider(view->ui, control, cui_string(label), value, min, max, 1, disabled);
        float progress = fminf(1, fmaxf(0, (*value - min) / (max - min)));
        float thumb = px(view, 11);
        float track = px(view, 4);
        float filled = fmaxf(0, progress * (width - thumb - 2));
        cui_color accent = muted || disabled ? t->muted : t->primary;
        if (filled > 0 && box(view, 0, (cui_box){.width = filled, .height = track,
            .radius = fminf(t->radius, track / 2), .background = accent})) end(view);
        if (box(view, 0, (cui_box){.width = thumb, .height = thumb,
            .radius = thumb / 2, .background = accent})) end(view);
        if (box(view, 0, (cui_box){.width = -1, .height = track,
            .radius = fminf(t->radius, track / 2), .background = t->border})) end(view);
        end(view);
    }
    return changed;
}

static bool
volume_controls(View *view, const AudioItem *item, float width, bool meter)
{
    cui_theme *t = &view->theme;
    if (!item->has_volume) return false;
    float limit = view->config->max_volume;
    float readout = px(view, 119), gap = px(view, 14), track = fmaxf(px(view, 100), width - readout - gap);
    bool changed = false;
    if (box(view, 0, (cui_box){.width = -1, .row = true, .height = px(view, 33),
        .align_y = CUI_ALIGN_CENTER, .gap = gap})) {
        if (box(view, 0, (cui_box){.width = track, .gap = px(view, 1)})) {
            float volume = fminf(limit, audio_volume(item));
            if (slider(view, "volume", "Volume", track, &volume, 0, limit, !item->writable, item->muted)) {
                changed = mutate(view, view->tab, item, SET_VOLUME, volume, NULL);
            }
            if (meter) signal_meter(view, audio_peak(view->audio, view->tab, item->id), track, px(view, 3));
            end(view);
        }
        if (box(view, 0, (cui_box){.width = readout, .row = true, .gap = px(view, 9),
            .align_y = CUI_ALIGN_CENTER, .align_x = CUI_ALIGN_END})) {
            char percentage[24], gain[24];
            snprintf(percentage, sizeof(percentage), "%.0f%%", audio_volume(item));
            cui_id control = id(view, "percentage");
            if (box(view, control, (cui_box){.row = true, .width = px(view, 38), .height = px(view, 26),
                .align_x = CUI_ALIGN_CENTER, .align_y = CUI_ALIGN_CENTER, .radius = t->radius, .background =
                item->writable && cui_hovered(view->ui, control) ? mix(t->surface, t->accent, .14f) : t->surface})) {
                cui_interact(view->ui, control, CUI_ROLE_LABEL, cui_string(percentage), !item->writable, false, 0);
                /* Reserve vertical wheel events over this value before the enclosing list scrolls. */
                cui_set_semantic_details(view->ui, control, (cui_semantic_details){
                    .pointer_activatable = item->writable, .scrollable = item->writable,
                    .orientation = CUI_ORIENTATION_VERTICAL, .scroll_axis_lock = true,
                    .scroll_y = 1, .scroll_max_y = 2, .touch_scroll_disabled = true});
                text(view, percentage, 15, item->muted ? t->muted : t->text, true, true);
                float volume = audio_volume(item), next = volume;
                size_t count;
                const cui_event *events = cui_frame_events(view->ui, &count);
                for (size_t i = 0; item->writable && i < count; i++) {
                    if (cui_event_consumed(view->ui, i) || cui_event_target(view->ui, i) != control) continue;
                    if (events[i].type == CUI_EVENT_SCROLL) {
                        next = fmaxf(0, fminf(fmaxf(limit, next), next + events[i].dy * view->config->volume_step));
                    } else if (events[i].type == CUI_EVENT_POINTER_DOWN && events[i].pointer_button == CUI_POINTER_SECONDARY) {
                        next = next > 0 ? 0 : 100;
                    } else continue;
                    cui_consume_event(view->ui, i);
                }
                if (next != volume)
                    changed = mutate(view, view->tab, item, SET_VOLUME, next, NULL) || changed;
                end(view);
            }
            double db = audio_decibels(item);
            if (!isnan(db)) {
                if (isinf(db)) snprintf(gain, sizeof(gain), "−∞ dB");
                else snprintf(gain, sizeof(gain), "%+.1f dB", db);
                if (box(view, 0, (cui_box){.row = true, .width = px(view, 55), .align_x = CUI_ALIGN_END})) {
                    text(view, gain, 11, t->muted, true, false);
                    end(view);
                }
            }
            end(view);
        }
        end(view);
    }
    return changed;
}

static bool
visible(View *view, const AudioItem *item)
{
    bool is_default = !strcmp(item->name, audio_default(view->audio, view->tab));
    bool active = (view->tab == OUTPUT || view->tab == INPUT) && audio_usage(view->audio, view->tab, item->id);
    if (is_default || active) return true;
    if (item->is_monitor && !view->monitors) return false;
    if (item->is_virtual && !view->virtual_devices) return false;
    if (item->availability == UNAVAILABLE && !view->unavailable) return false;
    return true;
}

static bool
is_default(View *view, AudioKind kind, const AudioItem *item)
{
    return *item->name && !strcmp(item->name, audio_default(view->audio, kind));
}

static bool
can_meter(View *view, const AudioItem *item)
{
    if (!view->config->meters || item->muted) return false;
    switch (view->tab) {
    case PLAYBACK: case RECORDING: return item->running;
    case OUTPUT: return audio_usage(view->audio, OUTPUT, item->id) > 0;
    default: return false;
    }
}

static void
meter_need(View *view, const AudioItem *item)
{
    audio_meter(view->audio, view->tab, item);
    if (audio_meter_state(view->audio, view->tab, item->id) != METER_UNAVAILABLE)
        view->needs_meter_tick = true;
}

static bool
mute_button(View *view, const AudioItem *item)
{
    cui_theme *t = &view->theme;
    enum Icon glyph = item->muted ? MUTED_SPEAKER :
        view->tab == INPUT || view->tab == RECORDING ? MIC : SPEAKER;
    const char *label = item->muted ? "Unmute" : "Mute";
    cui_id control = id(view, "mute");
    bool clicked = false;
    bool highlighted = cui_hovered(view->ui, control) || cui_focused(view->ui) == control;
    if (box(view, control, (cui_box){.width = px(view, 33), .height = px(view, 30),
        .row = true, .align_y = CUI_ALIGN_CENTER, .align_x = CUI_ALIGN_CENTER,
        .radius = t->radius, .background = highlighted || item->muted ?
            mix(t->surface, item->muted ? t->warning : t->accent, .13f) : t->surface})) {
        cui_interaction interaction = cui_base_button(view->ui, control, cui_string(label), false);
        icon(view, glyph, 17, item->muted ? t->warning : t->text);
        clicked = interaction.activated;
        end(view);
    }
    return clicked;
}

static void
row(View *view, const AudioItem *item, float width, bool onscreen)
{
    cui_theme *t = &view->theme;
    bool device = view->tab == OUTPUT || view->tab == INPUT;
    bool card = view->tab == PROFILE;
    float padding = px(view, 14);
    float height = px(view, card ? 76 : 105);
    char unique[48];
    snprintf(unique, sizeof(unique), "%u-%u", (unsigned)view->tab, item->id);
    cui_push_id(view->ui, unique);
    if (box(view, id(view, "card"), (cui_box){.width = width, .height = height, .padding = padding,
        .gap = px(view, 7), .radius = t->radius, .background = t->surface, .border = t->border,
        .border_width = 1})) {
        if (box(view, 0, (cui_box){.width = -1, .row = true, .align_y = CUI_ALIGN_CENTER,
            .gap = px(view, 10), .height = px(view, 39)})) {
            enum Icon glyph = card ? CARD : view->tab == PLAYBACK ? PLAY :
                view->tab == OUTPUT ? SPEAKER : MIC;
            if (box(view, 0, (cui_box){.width = px(view, 33), .height = px(view, 33), .row = true,
                .align_x = CUI_ALIGN_CENTER, .align_y = CUI_ALIGN_CENTER, .radius = t->radius,
                .background = mix(t->surface, t->accent, .11f)})) {
                icon(view, glyph, 17, t->accent);
                end(view);
            }
            if (box(view, 0, (cui_box){.width = -1, .gap = px(view, 3)})) {
                ellipsize(view, "item-label", *item->label ? item->label : "Unknown", view->config->font_size + 1, t->text, true);
                char subtitle[600];
                const char *detail = item->detail;
                if (!device && !card) {
                    const AudioItem *target = audio_find(view->audio, view->tab == PLAYBACK ? OUTPUT : INPUT,
                        audio_stream_target(view->audio, view->tab, item));
                    const char *route = target ? target->label : "No device routed";
                    if (*item->detail) {
                        snprintf(subtitle, sizeof(subtitle), "%s · %s", item->detail, route);
                        detail = subtitle;
                    } else detail = route;
                }
                if (*detail) ellipsize(view, "item-detail", detail, view->config->font_size - 2, t->muted, false);
                end(view);
            }
            if (device) {
                if (is_default(view, view->tab, item)) pill(view, "Default", t->accent);
                else if (item->availability != UNAVAILABLE &&
                    button(view, "set-default", "Make default", true, false, 0))
                    mutate(view, view->tab, item, SET_DEFAULT, 0, NULL);
            }
            if (device && audio_usage(view->audio, view->tab, item->id)) pill(view, "In use", view->signal);
            if (device && item->availability == UNAVAILABLE) pill(view, "Unavailable", t->muted);
            if (!device && !card && !item->running) pill(view, "Paused", t->muted);
            if (!card && mute_button(view, item))
                mutate(view, view->tab, item, SET_MUTE, !item->muted, NULL);
            if (card && button(view, "profile", "Profile...", false, !item->option_count, px(view, 85)))
                page(view, CARD_PROFILE, item);
            if (device && button(view, "details", "Details...", false, false, px(view, 86)))
                page(view, DEVICE, item);
            if (!device && !card && button(view, "route", "Move to...", false, false, px(view, 82)))
                page(view, ROUTE, item);
            end(view);
        }
        if (!card) {
            bool meter = view->config->meters && view->tab != INPUT;
            if (meter && onscreen && can_meter(view, item)) meter_need(view, item);
            volume_controls(view, item, width - 2 * padding - 2, meter);
        }
        end(view);
    }
    cui_pop_id(view->ui);
}

static cui_scroll_options
scroll_options(View *view, float width, float height, float content)
{
    return (cui_scroll_options){.width = width, .height = height, .content_width = width - px(view, 11),
        .content_height = content, .vertical = true, .gap = 0, .bar_thickness = px(view, 5),
        .wheel_step = px(view, 44), .hide_scrollbars = content <= height};
}

static void
empty(View *view, enum Icon glyph, const char *title, const char *detail)
{
    cui_theme *t = &view->theme;
    if (!box(view, 0, (cui_box){.width = -1, .height = px(view, 182), .align_x = CUI_ALIGN_CENTER,
        .align_y = CUI_ALIGN_CENTER, .gap = px(view, 9), .background = t->surface,
        .border = t->border, .border_width = 1, .radius = t->radius})) return;
    icon(view, glyph, 28, t->accent);
    text(view, title, 17, t->text, false, true);
    if (*detail) text(view, detail, 12, t->muted, false, false);
    end(view);
}

static void
list(View *view, float width, float height)
{
    const AudioList *list = audio_list(view->audio, view->tab);
    size_t count = 0;
    for (size_t i = 0; i < list->count; i++) if (visible(view, &list->items[i])) count++;
    if (!count) {
        static const char *const title[] = {"No playback streams", "No recording streams", "No outputs", "No inputs", "No audio cards"};
        static const char *const detail[] = {"Play audio in an app to see its controls.", "Start recording in an app to see its controls.",
            "Connect an audio device to get started.", "Connect a microphone to get started.", ""};
        empty(view, view->tab == RECORDING || view->tab == INPUT ? MIC : SPEAKER, title[view->tab], detail[view->tab]);
        return;
    }
    float stride = px(view, view->tab == PROFILE ? 85 : 114);
    cui_scroll_options options = scroll_options(view, width, height, count * stride - px(view, 9));
    if (options.hide_scrollbars) options.content_width = width;
    float row_width = options.content_width;
    cui_scroll_state *scroll = &view->scroll[view->tab];
    cui_id scroll_id = id(view, "list-scroll");
    cui_theme scroll_theme = view->theme;
    scroll_theme.surface = scroll_theme.background;
    if (cui_scrollable_begin(view->ui, scroll_id, &scroll_theme, scroll, options)) {
        /* Reserve the offscreen rows' height while limiting rendering and meters
         * to the visible window and immediate neighbors. */
        size_t ordinal = 0;
        bool devices = view->tab == OUTPUT || view->tab == INPUT;
        for (int pass = 0; pass < (devices ? 2 : 1); pass++) {
            for (size_t i = 0; i < list->count; i++) {
                const AudioItem *item = &list->items[i];
                if (!visible(view, item) || (devices && (is_default(view, view->tab, item) != (pass == 0)))) continue;
                float y = ordinal++ * stride;
                if (y + 2 * stride >= scroll->y && y - stride <= scroll->y + height)
                    row(view, item, row_width, y + stride > scroll->y && y < scroll->y + height);
                else spacer(view, row_width, stride - px(view, 9));
                if (ordinal < count) spacer(view, row_width, px(view, 9));
            }
        }
        cui_scrollable_end_ex(view->ui, scroll_id, &scroll_theme, scroll, options);
    }
}

static bool
choice(View *view, const char *key, const char *title, const char *detail, bool selected, bool available)
{
    cui_theme *t = &view->theme;
    cui_id control = id(view, key);
    bool clicked = false;
    bool highlighted = available && (cui_hovered(view->ui, control) || cui_focused(view->ui) == control);
    if (box(view, control, (cui_box){.width = -1, .height = px(view, 46), .padding = px(view, 11),
        .row = true, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 10), .radius = t->radius,
        .background = highlighted ? mix(t->surface, t->accent, .14f) : t->surface,
        .border = selected ? t->accent : t->border, .border_width = 1})) {
        cui_interaction interaction = cui_interact(view->ui, control, CUI_ROLE_BUTTON,
            cui_string(title), !available, selected, 0);
        cui_push_id(view->ui, key);
        ellipsize(view, "choice-label", title, view->config->font_size, available ? t->text : t->muted, false);
        cui_pop_id(view->ui);
        if (*detail) text(view, detail, 11, t->muted, false, false);
        if (selected) icon(view, CHECK, 16, t->accent);
        clicked = interaction.activated && available;
        end(view);
    }
    return clicked;
}

static void
choices(View *view, const AudioItem *item, float width, float height)
{
    bool route = view->page == ROUTE;
    bool profiles = view->page == CARD_PROFILE;
    AudioKind direction = view->tab == PLAYBACK ? OUTPUT : INPUT;
    const AudioList *targets = audio_list(view->audio, direction);
    size_t count = route ? targets->count : item->option_count;
    cui_scroll_options options = scroll_options(view, width, height, count * px(view, 53));
    if (options.hide_scrollbars) options.content_width = width;
    cui_id control = id(view, "choices");
    cui_theme scroll_theme = view->theme;
    scroll_theme.surface = scroll_theme.background;
    if (!cui_scrollable_begin(view->ui, control, &scroll_theme, &view->detail_scroll, options)) return;
    for (size_t i = 0; i < count; i++) {
        const AudioItem *target = route ? &targets->items[i] : NULL;
        const AudioOption *option = route ? NULL : &item->options[i];
        if (route && target->is_monitor && !view->monitors) continue;
        Availability availability = route ? target->availability : option->availability;
        const char *name = route ? target->name : option->name;
        const char *label = route ? target->label : option->label;
        bool selected = route ? target->id == audio_stream_target(view->audio, view->tab, item) :
            !strcmp(item->selected, name);
        const char *extra = availability == UNAVAILABLE ? "Unavailable" :
            route && is_default(view, direction, target) ? "Default" : "";
        char key[544];
        if (route) snprintf(key, sizeof(key), "route-%u", target->id);
        else snprintf(key, sizeof(key), "option-%s", name);
        if (choice(view, key, label, extra, selected, availability != UNAVAILABLE) &&
            (selected || mutate(view, view->tab, item, route ? MOVE_STREAM : profiles ? SET_PROFILE : SET_PORT, 0, name))) {
            view->page = route || profiles ? MIXER : DEVICE;
            cui_invalidate(view->ui);
        }
        spacer(view, 0, px(view, 7));
    }
    if (!count) empty(view, SPEAKER, "No devices available", "");
    cui_scrollable_end_ex(view->ui, control, &scroll_theme, &view->detail_scroll, options);
}

static void
device_details(View *view, const AudioItem *item, float width, float height)
{
    cui_theme *t = &view->theme;
    cui_scroll_options options = scroll_options(view, width, height, px(view, 305));
    if (options.hide_scrollbars) options.content_width = width;
    cui_id scroll_id = id(view, "device-scroll");
    cui_theme scroll_theme = *t;
    scroll_theme.surface = scroll_theme.background;
    if (!cui_scrollable_begin(view->ui, scroll_id, &scroll_theme, &view->detail_scroll, options)) return;
    float padding = px(view, 16);
    float inside = options.content_width - 2 * padding - 2;
    if (box(view, 0, (cui_box){.width = options.content_width, .padding = padding, .gap = px(view, 12),
        .radius = t->radius, .background = t->surface, .border = t->border, .border_width = 1})) {
        if (box(view, 0, (cui_box){.width = -1, .row = true, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 8)})) {
            ellipsize(view, "device-description", *item->detail ? item->detail : item->label,
                view->config->font_size, t->text, true);
            if (eq_pipewire(view->audio) && eq_device(item) &&
                button(view, "equalizer", "Equalizer...", false, false, 0))
                open_equalizer(view, item);
            if (mute_button(view, item)) mutate(view, view->tab, item, SET_MUTE, !item->muted, NULL);
            if (is_default(view, view->tab, item)) pill(view, "Default", t->accent);
            else if (button(view, "set-default", "Make default", true, item->availability == UNAVAILABLE, 0))
                mutate(view, view->tab, item, SET_DEFAULT, 0, NULL);
            end(view);
        }
        if (view->tab == OUTPUT && can_meter(view, item)) meter_need(view, item);
        volume_controls(view, item, inside, view->config->meters && view->tab == OUTPUT);
        if (audio_has_balance(item)) {
            if (box(view, 0, (cui_box){.width = -1, .row = true, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 10)})) {
                text(view, "Balance", 13, t->muted, false, false);
                text(view, "L", 12, t->muted, true, false);
                float balance = audio_balance(item);
                if (slider(view, "balance", "Channel balance", fmaxf(px(view, 110), inside - px(view, 160)),
                    &balance, -100, 100, false, item->muted)) mutate(view, view->tab, item, SET_BALANCE, balance, NULL);
                text(view, "R", 12, t->muted, true, false);
                if (button(view, "center", "Center", false, fabsf(balance) < 1, 0))
                    mutate(view, view->tab, item, SET_BALANCE, 0, NULL);
                end(view);
            }
        }
        if (item->option_count > 1 && button(view, "ports", "Change port...", true, false, 0))
            page(view, PORT, item);
        end(view);
    }
    if (view->tab == INPUT) {
        spacer(view, 0, px(view, 9));
        if (box(view, 0, (cui_box){.width = options.content_width, .padding = padding, .gap = px(view, 10),
            .radius = t->radius, .background = t->surface, .border = t->border, .border_width = 1})) {
            bool testing = view->testing == item->id && !strcmp(view->testing_name, item->name);
            if (box(view, 0, (cui_box){.row = true, .width = -1, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 9)})) {
                icon(view, MIC, 17, testing ? view->signal : t->accent);
                ellipsize(view, "test-title", testing ? "Input test running" : "Input test", 14, t->text, true);
                if (button(view, "test", testing ? "Stop test" : "Start test", true, false, 0)) {
                    testing = !testing;
                    view->testing = testing ? item->id : PA_INVALID_INDEX;
                    snprintf(view->testing_name, sizeof(view->testing_name), "%s", item->name);
                    cui_invalidate(view->ui);
                }
                end(view);
            }
            if (testing) {
                if (!item->muted) meter_need(view, item);
                signal_meter(view, audio_peak(view->audio, INPUT, item->id), inside, px(view, 5));
                MeterState state = audio_meter_state(view->audio, INPUT, item->id);
                const char *description = item->muted ? "Input is muted." :
                    state == METER_UNAVAILABLE ? "Level meter unavailable." :
                    state == METER_CONNECTING ? "Opening input..." : "Speak to check the input level.";
                text(view, description, 12, t->muted, false, false);
            }
            end(view);
        }
    }
    cui_scrollable_end_ex(view->ui, scroll_id, &scroll_theme, &view->detail_scroll, options);
}

static void
equalizer_page(View *view, const AudioItem *item, float width, float height)
{
    cui_theme *t = &view->theme;
    float padding = px(view, 16);
    cui_scroll_options options = scroll_options(view, width, height, px(view, 286));
    if (options.hide_scrollbars) options.content_width = width;
    float inner = options.content_width - 2 * padding - 2;
    cui_id control = id(view, "equalizer-scroll");
    cui_theme scroll_theme = *t;
    scroll_theme.surface = scroll_theme.background;
    if (!cui_scrollable_begin(view->ui, control, &scroll_theme, &view->detail_scroll, options)) return;
    if (box(view, 0, (cui_box){.width = options.content_width, .padding = padding, .gap = px(view, 8),
        .background = t->surface, .border = t->border, .border_width = 1, .radius = t->radius})) {
        if (box(view, 0, (cui_box){.row = true, .width = -1, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 8)})) {
            if (box(view, 0, (cui_box){.width = -1, .height = px(view, 20)})) {
                ellipsize(view, "device-name", item->label, view->config->font_size, t->text, true);
                end(view);
            }
            if (view->eq_pid || view->eq_due) text(view, "Applying…", 12, t->muted, false, false);
            else pill(view, view->eq.enabled ? "Enabled" : "Bypassed", view->eq.enabled ? view->signal : t->muted);
            if (button(view, "eq-toggle", view->eq.enabled ? "Bypass" : "Enable EQ", true, false, 0)) {
                view->eq.enabled = !view->eq.enabled;
                view->eq_due = monotonic_ms();
                cui_invalidate(view->ui);
            }
            end(view);
        }
        if (box(view, 0, (cui_box){.row = true, .width = -1, .align_y = CUI_ALIGN_CENTER, .gap = px(view, 5)})) {
            text(view, "Preset", 12, t->muted, false, false);
            spacer(view, px(view, 3), 0);
            for (size_t i = 0; i < EQ_PRESET_COUNT; i++) {
                const char *name = eq_preset_names[i];
                bool selected = !memcmp(view->eq.gain, eq_presets[i], sizeof(view->eq.gain));
                if (button(view, name, name, selected, false, 0) && !selected) {
                    memcpy(view->eq.gain, eq_presets[i], sizeof(view->eq.gain));
                    if (view->eq.enabled) view->eq_due = monotonic_ms();
                    cui_invalidate(view->ui);
                }
            }
            end(view);
        }
        for (size_t i = 0; i < EQ_BANDS; i++) {
            char freq[20], key[20], gain[20];
            snprintf(freq, sizeof(freq), "%d Hz", eq_frequency[i]);
            snprintf(key, sizeof(key), "eq-band-%zu", i);
            if (!box(view, 0, (cui_box){.row = true, .width = -1, .height = px(view, 23),
                .align_y = CUI_ALIGN_CENTER, .gap = px(view, 10)})) continue;
            if (box(view, 0, (cui_box){.width = px(view, 63)})) {
                text(view, freq, 12, t->muted, true, false);
                end(view);
            }
            float value = view->eq.gain[i] / 10.0f;
            if (slider(view, key, freq, fmaxf(px(view, 100), inner - px(view, 145)), &value,
                -12, 12, false, !view->eq.enabled)) {
                view->eq.gain[i] = (int)lroundf(value * 10);
                if (view->eq.enabled) view->eq_due = monotonic_ms() + 85;
                cui_invalidate(view->ui);
            }
            if (box(view, 0, (cui_box){.row = true, .width = px(view, 62), .align_x = CUI_ALIGN_END})) {
                if (value) snprintf(gain, sizeof(gain), "%+.1f dB", value);
                else snprintf(gain, sizeof(gain), "0.0 dB");
                text(view, gain, 12, t->text, true, false);
                end(view);
            }
            end(view);
        }
        end(view);
    }
    cui_scrollable_end_ex(view->ui, control, &scroll_theme, &view->detail_scroll, options);
}

static void
header(View *view, float width, float dt)
{
    cui_theme *t = &view->theme;
    if (box(view, 0, (cui_box){.width = -1, .height = px(view, 42), .row = true,
        .align_y = CUI_ALIGN_CENTER, .gap = px(view, 10)})) {
        icon(view, SPEAKER, 24, t->accent);
        text(view, "Sound", 26, t->text, false, true);
        spacer(view, -1, 0);
        if (audio_state(view->audio) == AUDIO_READY) {
            const char *type = strstr(audio_server(view->audio), "PipeWire") ? "PipeWire" : "PulseAudio";
            if (box(view, 0, (cui_box){.width = px(view, 5), .height = px(view, 5), .radius = px(view, 2.5f),
                .background = view->signal})) end(view);
            text(view, type, 12, t->muted, false, false);
        }
        end(view);
    }
    cui_choice_item tabs[AUDIO_KIND_COUNT];
    for (int i = 0; i < AUDIO_KIND_COUNT; i++)
        tabs[i] = (cui_choice_item){.id = id(view, labels[i]), .label = cui_string(labels[i])};
    cui_id selected = tabs[view->tab].id;
    cui_theme tabs_theme = *t;
    tabs_theme.border.a = 0;
    if (cui_tabs(view->ui, id(view, "tabs"), &tabs_theme, tabs, AUDIO_KIND_COUNT, &selected,
        (cui_tabs_options){.variant = CUI_TAB_UNDERLINE, .size = CUI_TAB_MEDIUM,
            .height = px(view, 36), .density = view->config->scale,
            .max_width = width / AUDIO_KIND_COUNT, .animation = &view->tabs_animation, .dt = dt,
            .reduced_motion = !view->config->animations}, NULL, NULL)) {
        for (AudioKind i = PLAYBACK; i < AUDIO_KIND_COUNT; i++)
            if (tabs[i].id == selected) { select_tab(view, i); break; }
    }
    cui_separator(view->ui, 0, t, width);
}

static const AudioItem *
selection(View *view)
{
    const AudioItem *item = audio_find(view->audio, view->tab, view->selection);
    if (item && !strcmp(item->name, view->selection_name)) return item;
    if (view->tab != PLAYBACK && view->tab != RECORDING) {
        item = audio_resolve(view->audio, view->tab, view->selection_name);
        if (item) { view->selection = item->id; return item; }
    }
    return NULL;
}

cui_draw_list
view_frame(View *view, float width, float height, double elapsed, float dt)
{
    cui_theme *t = &view->theme;
    float padding = px(view, 22), content_width = width - 2 * padding;
    eq_reap(view, false);
    if (view->eq_due && !view->eq_pid && view->eq_due <= monotonic_ms()) eq_start(view);
    view->needs_meter_tick = view->eq_pid || view->eq_due;
    if (!cui_begin_frame(view->ui, width, height, elapsed)) return (cui_draw_list){0};
    if (audio_failures(view->audio) != view->failures) {
        view->failures = audio_failures(view->audio);
        notice(view, audio_error(view->audio));
    }
    if (box(view, id(view, "sound"), (cui_box){.width = -1, .height = -1, .padding = padding,
        .gap = px(view, 8), .background = t->background, .clip = true})) {
        header(view, content_width, dt);
        float content_height = fmaxf(px(view, 80), height - 2 * padding - px(view, 178));
        AudioState state = audio_state(view->audio);
        if (state != AUDIO_READY) {
            view->page = MIXER;
            view->testing = PA_INVALID_INDEX;
            empty(view, SPEAKER, state == AUDIO_OFFLINE ? "Audio server unavailable" : "Connecting to audio",
                state == AUDIO_OFFLINE ? "Waiting for PipeWire or PulseAudio." : "");
        } else {
            const AudioItem *item = view->page == MIXER ? NULL : selection(view);
            if (view->page != MIXER && !item) {
                view->page = MIXER;
                view->testing = PA_INVALID_INDEX;
                notice(view, "Audio item disconnected");
            }
            if (box(view, 0, (cui_box){.width = -1, .row = true, .height = px(view, 37),
                .align_y = CUI_ALIGN_CENTER, .gap = px(view, 8)})) {
                if (view->page != MIXER) {
                    if (button(view, "back", "Back", false, false, 0)) view_key(view, CUI_KEY_ESCAPE, 0);
                    const char *title = view->page == ROUTE ? "Move stream" : view->page == PORT ?
                        "Choose port" : view->page == CARD_PROFILE ? "Choose profile" :
                        view->page == EQUALIZER ? "Equalizer" : item->label;
                    ellipsize(view, "page-title", title, 18, t->text, true);
                } else {
                    const AudioList *items = audio_list(view->audio, view->tab);
                    char total[40];
                    size_t count = 0;
                    for (size_t i = 0; i < items->count; i++) if (visible(view, &items->items[i])) count++;
                    const char *one = view->tab == PROFILE ? "card" :
                        view->tab == PLAYBACK || view->tab == RECORDING ? "stream" : "device";
                    snprintf(total, sizeof(total), "%zu %s%s", count, one, count == 1 ? "" : "s");
                    text(view, total, 12, t->muted, false, false);
                    spacer(view, -1, 0);
                    bool monitors = view->tab == INPUT || view->tab == RECORDING;
                    if (monitors && button(view, "monitors", view->monitors ? "Hide monitors" : "Show monitors", false, false, 0)) {
                        view->monitors = !view->monitors;
                        cui_invalidate(view->ui);
                    }
                    bool devices = view->tab == OUTPUT || view->tab == INPUT;
                    if (devices && button(view, "virtual", view->virtual_devices ? "Hide virtual" : "Show virtual", false, false, 0)) {
                        view->virtual_devices = !view->virtual_devices;
                        cui_invalidate(view->ui);
                    }
                    if (devices && button(view, "unavailable",
                        view->unavailable ? "Hide unavailable" : "Show unavailable", false, false, 0)) {
                        view->unavailable = !view->unavailable;
                        cui_invalidate(view->ui);
                    }
                }
                end(view);
            }
            if (view->page == MIXER) list(view, content_width, content_height);
            else if (view->page == DEVICE) device_details(view, item, content_width, content_height);
            else if (view->page == EQUALIZER) equalizer_page(view, item, content_width, content_height);
            else choices(view, item, content_width, content_height);
        }
        spacer(view, 0, -1);
        if (box(view, 0, (cui_box){.width = -1, .height = px(view, 18), .row = true,
            .align_y = CUI_ALIGN_CENTER, .gap = px(view, 9)})) {
            if (view->notice_until > monotonic_ms()) ellipsize(view, "notice", view->notice, 12, t->warning, false);
            else {
                text(view, "1–5", 11, t->text, true, false);
                text(view, "Tabs", 11, t->muted, false, false);
                spacer(view, px(view, 3), 0);
                text(view, "Esc", 11, t->text, true, false);
                text(view, view->page == MIXER ? "Close" : "Back", 11, t->muted, false, false);
            }
            end(view);
        }
        end(view);
    }
    if (view->eq_due) view->needs_meter_tick = true;
    audio_meters_prune(view->audio);
    return cui_end_frame(view->ui);
}
