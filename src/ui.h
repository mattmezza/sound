#ifndef SOUND_UI_H
#define SOUND_UI_H

#include "config.h"
#include "eq.h"
#include <cui/cui_components.h>
#include <sys/types.h>

typedef enum { MIXER, ROUTE, DEVICE, PORT, CARD_PROFILE, EQUALIZER } Page;

typedef struct {
    const Config *config;
    Audio *audio;
    cui_context *ui;
    cui_theme theme;
    float scale;
    cui_color signal;
    cui_scroll_state scroll[AUDIO_KIND_COUNT], detail_scroll;
    cui_tab_animation tabs_animation;
    AudioKind tab;
    Page page;
    uint32_t selection, testing;
    char selection_name[512], testing_name[512], notice[256];
    Eq eq;
    AudioKind eq_kind;
    char eq_name[512];
    pid_t eq_pid;
    int eq_pipe;
    int64_t eq_due;
    bool monitors, virtual_devices, unavailable, needs_meter_tick;
    int64_t notice_until;
    uint64_t failures;
} View;

void view_init(View *, const Config *, Audio *, cui_context *, AudioKind);
void view_theme(View *, const unsigned colors[COLOR_COUNT], int radius);
bool view_key(View *, cui_key, unsigned modifiers);
void view_finish(View *);
cui_draw_list view_frame(View *, float width, float height, double elapsed, float dt);
int mixer(const Config *, AudioKind);

#endif
