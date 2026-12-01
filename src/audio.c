#include "audio.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { SERVER = AUDIO_KIND_COUNT, FACILITIES, MAX_METERS = 24 };
enum { ALL = (1 << FACILITIES) - 1 };

typedef struct {
    pa_stream *stream;
    AudioKind kind;
    uint32_t id, source;
    bool wanted;
    float peak;
    int64_t sample_at;
} Meter;

typedef struct {
    uint32_t id, monitor;
    char name[512], target[512];
} Filter;

typedef struct {
    Filter *items;
    size_t count;
} FilterList;

struct Audio {
    pa_mainloop *loop;
    pa_context *context;
    AudioList lists[AUDIO_KIND_COUNT], staging[AUDIO_KIND_COUNT];
    FilterList filters[2], filter_staging[2];
    unsigned dirty, loading, loaded;
    uint64_t revision, failures;
    int pending, fd, timeout;
    char error[256], server[128], output[512], input[512];
    Meter meters[MAX_METERS];
};

int64_t
monotonic_ms(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void
copy(char *destination, size_t size, const char *source)
{
    if (!source) {
        destination[0] = 0;
        return;
    }
    size_t length = strnlen(source, size);
    if (length == size) {
        length--;
        while (length && ((unsigned char)source[length] & 0xc0) == 0x80) length--;
    }
    memcpy(destination, source, length);
    destination[length] = 0;
}

static void
clear_list(AudioList *list)
{
    for (size_t i = 0; i < list->count; i++) free(list->items[i].options);
    free(list->items);
    *list = (AudioList){0};
}

static AudioItem *
append(Audio *audio, AudioKind kind)
{
    AudioList *list = &audio->staging[kind];
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 8;
        AudioItem *items = realloc(list->items, capacity * sizeof(*items));
        if (!items) return NULL;
        list->items = items;
        list->capacity = capacity;
    }
    AudioItem *item = &list->items[list->count++];
    *item = (AudioItem){.target = PA_INVALID_INDEX, .card = PA_INVALID_INDEX,
        .monitor = PA_INVALID_INDEX, .client = PA_INVALID_INDEX};
    return item;
}

static void
clear_filters(FilterList *list)
{
    free(list->items);
    *list = (FilterList){0};
}

static bool
filter_name(const char *name)
{
    return name && !strncmp(name, "sound.eq.", 9);
}

static bool
filter_device(Audio *audio, AudioKind kind, uint32_t id, uint32_t monitor,
    const char *name, pa_proplist *properties)
{
    if (!filter_name(name)) return false;
    const char *target = pa_proplist_gets(properties, "sound.eq.target");
    if (target && !strstr(name, ".monitor")) {
        FilterList *list = &audio->filter_staging[kind - OUTPUT];
        Filter *items = realloc(list->items, (list->count + 1) * sizeof(*items));
        if (items) {
            list->items = items;
            Filter *filter = &items[list->count++];
            filter->id = id;
            filter->monitor = monitor;
            copy(filter->name, sizeof(filter->name), name);
            copy(filter->target, sizeof(filter->target), target);
        }
    }
    return true;
}

static const Filter *
find_filter(const Audio *audio, AudioKind kind, uint32_t id, const char *name)
{
    const FilterList *list = &audio->filters[kind - OUTPUT];
    for (size_t i = 0; i < list->count; i++)
        if (name ? !strcmp(name, list->items[i].name) : list->items[i].id == id)
            return &list->items[i];
    return NULL;
}

static void
complete(Audio *audio, unsigned kind, bool success)
{
    unsigned bit = 1u << kind;
    if (kind < AUDIO_KIND_COUNT) {
        if (success) {
            clear_list(&audio->lists[kind]);
            audio->lists[kind] = audio->staging[kind];
            audio->staging[kind] = (AudioList){0};
        } else clear_list(&audio->staging[kind]);
    }
    if (kind == OUTPUT || kind == INPUT) {
        size_t i = kind - OUTPUT;
        if (success) {
            clear_filters(&audio->filters[i]);
            audio->filters[i] = audio->filter_staging[i];
            audio->filter_staging[i] = (FilterList){0};
        } else clear_filters(&audio->filter_staging[i]);
    }
    audio->loading &= ~bit;
    audio->loaded |= bit;
    audio->revision++;
}

static void
server_info(pa_context *context, const pa_server_info *info, void *data)
{
    (void)context;
    Audio *audio = data;
    if (info) {
        copy(audio->output, sizeof(audio->output), info->default_sink_name);
        copy(audio->input, sizeof(audio->input), info->default_source_name);
        copy(audio->server, sizeof(audio->server), info->server_name);
    }
    complete(audio, SERVER, info != NULL);
}

static Availability
port_availability(int value)
{
    switch (value) {
    case PA_PORT_AVAILABLE_YES: return AVAILABLE;
    case PA_PORT_AVAILABLE_NO: return UNAVAILABLE;
    default: return UNKNOWN;
    }
}

static void
device_item(AudioItem *item, const char *name, const char *label, uint32_t id, uint32_t card,
    pa_cvolume volume, pa_channel_map channels, bool muted, bool running, bool decibels)
{
    copy(item->name, sizeof(item->name), name);
    copy(item->label, sizeof(item->label), label ? label : name);
    item->id = id;
    item->card = card;
    item->volume = volume;
    item->channels = channels;
    item->muted = muted;
    item->running = running;
    item->decibels = decibels;
    item->has_volume = item->writable = pa_cvolume_valid(&item->volume);
}

static void
option(AudioItem *item, size_t i, const char *name, const char *label, Availability available)
{
    AudioOption *entry = &item->options[i];
    copy(entry->name, sizeof(entry->name), name);
    copy(entry->label, sizeof(entry->label), label ? label : name);
    entry->availability = available;
}

static bool
allocate_options(AudioItem *item, size_t count)
{
    if (!count) return false;
    item->options = calloc(count, sizeof(*item->options));
    if (!item->options) return false;
    item->option_count = count;
    return true;
}

static void
sink_info(pa_context *context, const pa_sink_info *info, int end, void *data)
{
    (void)context;
    Audio *audio = data;
    if (end) { complete(audio, OUTPUT, end > 0); return; }
    if (!info || filter_device(audio, OUTPUT, info->index, info->monitor_source, info->name, info->proplist)) return;
    AudioItem *item = append(audio, OUTPUT);
    if (!item) return;
    device_item(item, info->name, info->description, info->index, info->card,
        info->volume, info->channel_map, info->mute, info->state == PA_SINK_RUNNING,
        info->flags & PA_SINK_DECIBEL_VOLUME);
    item->monitor = info->monitor_source;
    item->linked_device = pa_proplist_contains(info->proplist, "node.link-group");
    item->is_virtual = !(info->flags & PA_SINK_HARDWARE) && info->card == PA_INVALID_INDEX;
    if (info->active_port) {
        copy(item->selected, sizeof(item->selected), info->active_port->name);
        copy(item->detail, sizeof(item->detail), info->active_port->description);
        item->availability = port_availability(info->active_port->available);
    }
    if (allocate_options(item, info->n_ports)) {
        for (size_t i = 0; i < item->option_count; i++)
            option(item, i, info->ports[i]->name, info->ports[i]->description,
                port_availability(info->ports[i]->available));
    }
}

static void
source_info(pa_context *context, const pa_source_info *info, int end, void *data)
{
    (void)context;
    Audio *audio = data;
    if (end) { complete(audio, INPUT, end > 0); return; }
    if (!info || filter_device(audio, INPUT, info->index, PA_INVALID_INDEX, info->name, info->proplist)) return;
    AudioItem *item = append(audio, INPUT);
    if (!item) return;
    device_item(item, info->name, info->description, info->index, info->card,
        info->volume, info->channel_map, info->mute, info->state == PA_SOURCE_RUNNING,
        info->flags & PA_SOURCE_DECIBEL_VOLUME);
    item->is_monitor = info->monitor_of_sink != PA_INVALID_INDEX;
    item->is_virtual = !item->is_monitor && !(info->flags & PA_SOURCE_HARDWARE) &&
        info->card == PA_INVALID_INDEX;
    item->monitor = info->monitor_of_sink;
    item->linked_device = pa_proplist_contains(info->proplist, "node.link-group");
    if (info->active_port) {
        copy(item->selected, sizeof(item->selected), info->active_port->name);
        copy(item->detail, sizeof(item->detail), info->active_port->description);
        item->availability = port_availability(info->active_port->available);
    }
    if (allocate_options(item, info->n_ports)) {
        for (size_t i = 0; i < item->option_count; i++)
            option(item, i, info->ports[i]->name, info->ports[i]->description,
                port_availability(info->ports[i]->available));
    }
}

static void
stream_item(AudioItem *item, pa_proplist *properties, const char *name, uint32_t id,
    uint32_t target, uint32_t client, pa_cvolume volume, pa_channel_map channels,
    bool muted, bool running, bool has_volume, bool writable)
{
    const char *application = pa_proplist_gets(properties, PA_PROP_APPLICATION_NAME);
    device_item(item, name, application ? application : name, id, PA_INVALID_INDEX,
        volume, channels, muted, running, true);
    if (name && strcmp(name, item->label)) copy(item->detail, sizeof(item->detail), name);
    item->target = target;
    item->client = client;
    item->has_volume = has_volume && item->has_volume;
    item->writable = writable && item->has_volume;
}

static void
playback_info(pa_context *context, const pa_sink_input_info *info, int end, void *data)
{
    Audio *audio = data;
    if (end) { complete(audio, PLAYBACK, end > 0); return; }
    if (!info || info->client == pa_context_get_index(context) ||
        filter_name(pa_proplist_gets(info->proplist, "node.name"))) return;
    AudioItem *item = append(audio, PLAYBACK);
    if (item) stream_item(item, info->proplist, info->name, info->index, info->sink, info->client,
        info->volume, info->channel_map, info->mute, !info->corked, info->has_volume,
        info->volume_writable);
}

static bool
meter_stream(pa_proplist *properties)
{
    const char *meter = pa_proplist_gets(properties, "sound.internal.meter");
    return meter && !strcmp(meter, "1");
}

static void
recording_info(pa_context *context, const pa_source_output_info *info, int end, void *data)
{
    Audio *audio = data;
    if (end) { complete(audio, RECORDING, end > 0); return; }
    if (!info || info->client == pa_context_get_index(context) || meter_stream(info->proplist) ||
        filter_name(pa_proplist_gets(info->proplist, "node.name"))) return;
    AudioItem *item = append(audio, RECORDING);
    if (item) stream_item(item, info->proplist, info->name, info->index, info->source, info->client,
        info->volume, info->channel_map, info->mute, !info->corked, info->has_volume,
        info->volume_writable);
}

static void
card_info(pa_context *context, const pa_card_info *info, int end, void *data)
{
    (void)context;
    Audio *audio = data;
    if (end) { complete(audio, PROFILE, end > 0); return; }
    AudioItem *item = append(audio, PROFILE);
    if (!item || !info) return;
    const char *label = pa_proplist_gets(info->proplist, PA_PROP_DEVICE_DESCRIPTION);
    item->id = info->index;
    copy(item->name, sizeof(item->name), info->name);
    copy(item->label, sizeof(item->label), label ? label : info->name);
    if (info->active_profile2) {
        copy(item->selected, sizeof(item->selected), info->active_profile2->name);
        copy(item->detail, sizeof(item->detail), info->active_profile2->description);
    }
    if (info->profiles2 && allocate_options(item, info->n_profiles)) {
        for (size_t i = 0; i < item->option_count; i++)
            option(item, i, info->profiles2[i]->name, info->profiles2[i]->description,
                info->profiles2[i]->available ? AVAILABLE : UNAVAILABLE);
    }
}

static void
subscribe_event(pa_context *context, pa_subscription_event_type_t event, uint32_t id, void *data)
{
    (void)context;
    (void)id;
    Audio *audio = data;
    switch (event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) {
    case PA_SUBSCRIPTION_EVENT_SINK_INPUT: audio->dirty |= 1u << PLAYBACK; break;
    case PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT: audio->dirty |= 1u << RECORDING; break;
    case PA_SUBSCRIPTION_EVENT_SINK: audio->dirty |= 1u << OUTPUT; break;
    case PA_SUBSCRIPTION_EVENT_SOURCE: audio->dirty |= 1u << INPUT; break;
    case PA_SUBSCRIPTION_EVENT_CARD: audio->dirty |= 1u << PROFILE; break;
    case PA_SUBSCRIPTION_EVENT_SERVER: audio->dirty |= 1u << SERVER; break;
    default: break;
    }
}

static void
state_changed(pa_context *context, void *data)
{
    Audio *audio = data;
    switch (pa_context_get_state(context)) {
    case PA_CONTEXT_READY: {
        const pa_subscription_mask_t mask = PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE |
            PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT |
            PA_SUBSCRIPTION_MASK_CARD | PA_SUBSCRIPTION_MASK_SERVER;
        pa_context_set_subscribe_callback(context, subscribe_event, audio);
        pa_operation *op = pa_context_subscribe(context, mask, NULL, NULL);
        if (op) pa_operation_unref(op);
        audio->dirty = ALL;
        break;
    }
    case PA_CONTEXT_FAILED:
    case PA_CONTEXT_TERMINATED:
        copy(audio->error, sizeof(audio->error), pa_strerror(pa_context_errno(context)));
        audio->pending = 0;
        audio->revision++;
        break;
    default: break;
    }
}

static void
refresh(Audio *audio)
{
    unsigned mask = audio->dirty & ~audio->loading;
    pa_context *context = audio->context;
    if (!mask || !context || pa_context_get_state(context) != PA_CONTEXT_READY) return;
    for (unsigned kind = 0; kind < FACILITIES; kind++) {
        unsigned bit = 1u << kind;
        if (!(mask & bit)) continue;
        audio->dirty &= ~bit;
        audio->loading |= bit;
        pa_operation *op = NULL;
        switch (kind) {
        case PLAYBACK: op = pa_context_get_sink_input_info_list(context, playback_info, audio); break;
        case RECORDING: op = pa_context_get_source_output_info_list(context, recording_info, audio); break;
        case OUTPUT: op = pa_context_get_sink_info_list(context, sink_info, audio); break;
        case INPUT: op = pa_context_get_source_info_list(context, source_info, audio); break;
        case PROFILE: op = pa_context_get_card_info_list(context, card_info, audio); break;
        case SERVER: op = pa_context_get_server_info(context, server_info, audio); break;
        }
        if (op) pa_operation_unref(op);
        else complete(audio, kind, false);
    }
}

static void
meter_close(Meter *meter)
{
    if (meter->stream) {
        pa_stream_set_read_callback(meter->stream, NULL, NULL);
        pa_stream_disconnect(meter->stream);
        pa_stream_unref(meter->stream);
    }
    *meter = (Meter){0};
}

static void
disconnect(Audio *audio)
{
    for (size_t i = 0; i < MAX_METERS; i++) meter_close(&audio->meters[i]);
    if (audio->context) {
        pa_context_set_state_callback(audio->context, NULL, NULL);
        pa_context_disconnect(audio->context);
        pa_context_unref(audio->context);
        audio->context = NULL;
    }
    for (unsigned i = 0; i < AUDIO_KIND_COUNT; i++) {
        clear_list(&audio->lists[i]);
        clear_list(&audio->staging[i]);
    }
    for (size_t i = 0; i < 2; i++) {
        clear_filters(&audio->filters[i]);
        clear_filters(&audio->filter_staging[i]);
    }
    audio->dirty = audio->loading = audio->loaded = 0;
    audio->pending = 0;
    audio->output[0] = audio->input[0] = audio->server[0] = 0;
}

void
audio_reconnect(Audio *audio)
{
    disconnect(audio);
    audio->error[0] = 0;
    audio->revision++;
    audio->context = pa_context_new(pa_mainloop_get_api(audio->loop), "Sound");
    if (!audio->context) {
        copy(audio->error, sizeof(audio->error), "Could not create an audio connection");
        return;
    }
    pa_context_set_state_callback(audio->context, state_changed, audio);
    if (pa_context_connect(audio->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0)
        state_changed(audio->context, audio);
}

static int
poll_audio(struct pollfd *fds, unsigned long count, int wait, void *data)
{
    Audio *audio = data;
    if (audio->timeout >= 0 && (wait < 0 || wait > audio->timeout)) wait = audio->timeout;
    if (audio->fd < 0) return poll(fds, count, wait);
    struct pollfd local[32];
    struct pollfd *both = count < 32 ? local : malloc((count + 1) * sizeof(*both));
    if (!both) return poll(fds, count, 0);
    if (count) memcpy(both, fds, count * sizeof(*fds));
    both[count] = (struct pollfd){.fd = audio->fd, .events = POLLIN};
    int result = poll(both, count + 1, wait);
    if (result >= 0) {
        for (unsigned long i = 0; i < count; i++) fds[i].revents = both[i].revents;
        if (both[count].revents) result--;
    }
    if (both != local) free(both);
    return result;
}

Audio *
audio_open(void)
{
    Audio *audio = calloc(1, sizeof(*audio));
    if (!audio) return NULL;
    audio->loop = pa_mainloop_new();
    if (!audio->loop) { free(audio); return NULL; }
    pa_mainloop_set_poll_func(audio->loop, poll_audio, audio);
    audio_reconnect(audio);
    return audio;
}

void
audio_close(Audio *audio)
{
    if (!audio) return;
    disconnect(audio);
    pa_mainloop_free(audio->loop);
    free(audio);
}

int
audio_step(Audio *audio, int fd, int wait)
{
    audio->fd = fd;
    audio->timeout = wait;
    refresh(audio);
    int result = pa_mainloop_iterate(audio->loop, wait != 0, NULL);
    return result < 0 && errno != EINTR ? -1 : 0;
}

AudioState
audio_state(const Audio *audio)
{
    if (!audio->context || !PA_CONTEXT_IS_GOOD(pa_context_get_state(audio->context)))
        return AUDIO_OFFLINE;
    return audio->loaded == ALL ? AUDIO_READY : AUDIO_CONNECTING;
}

const char *audio_error(const Audio *audio) { return audio->error; }
const char *audio_server(const Audio *audio) { return audio->server; }
uint64_t audio_revision(const Audio *audio) { return audio->revision; }
const AudioList *audio_list(const Audio *audio, AudioKind kind) { return &audio->lists[kind]; }
int audio_pending(const Audio *audio) { return audio->pending; }
uint64_t audio_failures(const Audio *audio) { return audio->failures; }

const char *
audio_default(const Audio *audio, AudioKind kind)
{
    if (kind != OUTPUT && kind != INPUT) return "";
    const char *name = kind == OUTPUT ? audio->output : audio->input;
    const Filter *filter = find_filter(audio, kind, 0, name);
    return filter ? filter->target : name;
}

const AudioItem *
audio_find(const Audio *audio, AudioKind kind, uint32_t id)
{
    const AudioList *list = audio_list(audio, kind);
    for (size_t i = 0; i < list->count; i++)
        if (list->items[i].id == id) return &list->items[i];
    return NULL;
}

const AudioItem *
audio_resolve(const Audio *audio, AudioKind kind, const char *selector)
{
    if (!strcmp(selector, "@default")) selector = audio_default(audio, kind);
    if (!*selector) return NULL;
    const AudioList *list = audio_list(audio, kind);
    bool stream = kind == PLAYBACK || kind == RECORDING;
    if (!stream) {
        for (size_t i = 0; i < list->count; i++)
            if (!strcmp(list->items[i].name, selector)) return &list->items[i];
    }
    char *end;
    errno = 0;
    unsigned long id = strtoul(selector, &end, 10);
    if (selector[0] < '0' || selector[0] > '9' || *end || errno || id >= PA_INVALID_INDEX) return NULL;
    return audio_find(audio, kind, (uint32_t)id);
}

uint32_t
audio_stream_target(const Audio *audio, AudioKind kind, const AudioItem *item)
{
    if (kind != PLAYBACK && kind != RECORDING) return item->target;
    AudioKind device = kind == PLAYBACK ? OUTPUT : INPUT;
    const Filter *filter = find_filter(audio, device, item->target, NULL);
    if (!filter) return item->target;
    const AudioItem *target = audio_resolve(audio, device, filter->target);
    return target ? target->id : PA_INVALID_INDEX;
}

size_t
audio_usage(const Audio *audio, AudioKind kind, uint32_t id)
{
    AudioKind stream = kind == OUTPUT ? PLAYBACK : RECORDING;
    const AudioList *list = audio_list(audio, stream);
    size_t count = 0;
    for (size_t i = 0; i < list->count; i++) {
        const AudioItem *item = &list->items[i];
        if (item->running && audio_stream_target(audio, stream, item) == id) count++;
    }
    return count;
}

float
audio_volume(const AudioItem *item)
{
    return item->has_volume ? 100.0f * pa_cvolume_max(&item->volume) / PA_VOLUME_NORM : 0;
}

double
audio_decibels(const AudioItem *item)
{
    return item->has_volume && item->decibels ? pa_sw_volume_to_dB(pa_cvolume_max(&item->volume)) : NAN;
}

bool
audio_has_balance(const AudioItem *item)
{
    return item->writable && pa_channel_map_can_balance(&item->channels);
}

float
audio_balance(const AudioItem *item)
{
    return audio_has_balance(item) ? pa_cvolume_get_balance(&item->volume, &item->channels) * 100 : 0;
}

static void
command_done(pa_context *context, int success, void *data)
{
    Audio *audio = data;
    audio->pending--;
    if (!success) {
        audio->failures++;
        copy(audio->error, sizeof(audio->error), pa_strerror(pa_context_errno(context)));
        audio->dirty |= ALL;
    }
    audio->revision++;
}

static pa_operation *
set_volume(Audio *audio, AudioKind kind, const AudioItem *item, const pa_cvolume *volume)
{
    pa_context *c = audio->context;
    switch (kind) {
    case OUTPUT: return pa_context_set_sink_volume_by_index(c, item->id, volume, command_done, audio);
    case INPUT: return pa_context_set_source_volume_by_index(c, item->id, volume, command_done, audio);
    case PLAYBACK: return pa_context_set_sink_input_volume(c, item->id, volume, command_done, audio);
    case RECORDING: return pa_context_set_source_output_volume(c, item->id, volume, command_done, audio);
    default: return NULL;
    }
}

static pa_operation *
set_mute(Audio *audio, AudioKind kind, const AudioItem *item, bool mute)
{
    pa_context *c = audio->context;
    switch (kind) {
    case OUTPUT: return pa_context_set_sink_mute_by_index(c, item->id, mute, command_done, audio);
    case INPUT: return pa_context_set_source_mute_by_index(c, item->id, mute, command_done, audio);
    case PLAYBACK: return pa_context_set_sink_input_mute(c, item->id, mute, command_done, audio);
    case RECORDING: return pa_context_set_source_output_mute(c, item->id, mute, command_done, audio);
    default: return NULL;
    }
}

static bool
has_option(const AudioItem *item, const char *name)
{
    for (size_t i = 0; name && i < item->option_count; i++)
        if (!strcmp(item->options[i].name, name) && item->options[i].availability != UNAVAILABLE)
            return true;
    return false;
}

bool
audio_apply(Audio *audio, AudioKind kind, const AudioItem *item, AudioAction action, double value,
    const char *target)
{
    if (audio_state(audio) != AUDIO_READY || !item) return false;
    pa_context *c = audio->context;
    pa_operation *op = NULL;
    pa_cvolume volume = item->volume;
    audio->error[0] = 0;
    switch (action) {
    case SET_VOLUME:
        if (!item->writable || !isfinite(value) || value < 0 || value > 150) break;
        pa_cvolume_scale(&volume, (pa_volume_t)lround(value * PA_VOLUME_NORM / 100.0));
        op = set_volume(audio, kind, item, &volume);
        break;
    case SET_BALANCE:
        if (!audio_has_balance(item) || !isfinite(value) || fabs(value) > 100) break;
        pa_cvolume_set_balance(&volume, &item->channels, (float)value / 100);
        op = set_volume(audio, kind, item, &volume);
        break;
    case SET_MUTE:
        op = set_mute(audio, kind, item, value != 0);
        break;
    case SET_DEFAULT:
        if (kind == OUTPUT) op = pa_context_set_default_sink(c, item->name, command_done, audio);
        if (kind == INPUT) op = pa_context_set_default_source(c, item->name, command_done, audio);
        break;
    case MOVE_STREAM:
        if (kind == PLAYBACK && target)
            op = pa_context_move_sink_input_by_name(c, item->id, target, command_done, audio);
        if (kind == RECORDING && target)
            op = pa_context_move_source_output_by_name(c, item->id, target, command_done, audio);
        break;
    case SET_PORT:
        if (!has_option(item, target)) break;
        if (kind == OUTPUT)
            op = pa_context_set_sink_port_by_index(c, item->id, target, command_done, audio);
        if (kind == INPUT)
            op = pa_context_set_source_port_by_index(c, item->id, target, command_done, audio);
        break;
    case SET_PROFILE:
        if (kind == PROFILE && has_option(item, target))
            op = pa_context_set_card_profile_by_index(c, item->id, target, command_done, audio);
        break;
    }
    if (!op) {
        int error = pa_context_errno(c);
        copy(audio->error, sizeof(audio->error), error ? pa_strerror(error) : "Action unavailable for this item");
        return false;
    }
    pa_operation_unref(op);
    audio->pending++;
    if (action == SET_VOLUME || action == SET_BALANCE)
        ((AudioItem *)item)->volume = volume;
    if (action == SET_MUTE) ((AudioItem *)item)->muted = value != 0;
    return true;
}

static void
meter_read(pa_stream *stream, size_t bytes, void *data)
{
    (void)bytes;
    Meter *meter = data;
    const void *samples = NULL;
    size_t available = 0;
    if (pa_stream_peek(stream, &samples, &available) < 0) return;
    if (!available) return;
    float peak = 0;
    if (samples && available % sizeof(float) == 0) {
        const float *values = samples;
        for (size_t i = 0; i < available / sizeof(float); i++)
            peak = fmaxf(peak, fabsf(values[i]));
    }
    meter->peak = fminf(peak, 1);
    meter->sample_at = monotonic_ms();
    pa_stream_drop(stream);
}

void
audio_meter(Audio *audio, AudioKind kind, const AudioItem *item)
{
    if (!item || audio_state(audio) != AUDIO_READY) return;
    uint32_t source = PA_INVALID_INDEX;
    char monitor[520];
    const char *input_name = NULL;
    if (kind == OUTPUT) source = item->monitor;
    if (kind == INPUT) source = item->id;
    if (kind == PLAYBACK) {
        const Filter *filter = find_filter(audio, OUTPUT, item->target, NULL);
        if (filter) {
            source = filter->monitor;
            snprintf(monitor, sizeof(monitor), "%s.monitor", filter->name);
            input_name = monitor;
        } else {
            const AudioItem *sink = audio_find(audio, OUTPUT, item->target);
            if (sink) source = sink->monitor;
        }
    }
    if (kind == RECORDING) source = audio_stream_target(audio, kind, item);
    if (source == PA_INVALID_INDEX) return;
    if (!input_name) {
        const AudioItem *input = audio_find(audio, INPUT, source);
        if (!input) return;
        input_name = input->name;
    }

    Meter *free_slot = NULL;
    for (size_t i = 0; i < MAX_METERS; i++) {
        Meter *meter = &audio->meters[i];
        if (meter->stream && meter->kind == kind && meter->id == item->id && meter->source == source) {
            meter->wanted = true;
            return;
        }
        if (!meter->stream && !free_slot) free_slot = meter;
    }
    if (!free_slot) return;
    pa_sample_spec sample = {.format = PA_SAMPLE_FLOAT32NE, .rate = 25, .channels = 1};
    pa_proplist *properties = pa_proplist_new();
    if (!properties) return;
    pa_proplist_sets(properties, "sound.internal.meter", "1");
    pa_stream *stream = pa_stream_new_with_proplist(audio->context, "Sound level meter", &sample, NULL, properties);
    pa_proplist_free(properties);
    if (!stream) return;
    *free_slot = (Meter){.stream = stream, .kind = kind, .id = item->id, .source = source, .wanted = true};
    pa_stream_set_read_callback(stream, meter_read, free_slot);
    pa_buffer_attr attributes = {.maxlength = UINT32_MAX, .fragsize = sizeof(float)};
    if ((kind == PLAYBACK && pa_stream_set_monitor_stream(stream, item->id) < 0) ||
        pa_stream_connect_record(stream, input_name, &attributes,
            PA_STREAM_PEAK_DETECT | PA_STREAM_DONT_MOVE | PA_STREAM_ADJUST_LATENCY |
                (kind == INPUT ? 0 : PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND)) < 0)
        meter_close(free_slot);
}

void
audio_meters_prune(Audio *audio)
{
    for (size_t i = 0; i < MAX_METERS; i++) {
        Meter *meter = &audio->meters[i];
        if (meter->stream && !meter->wanted) meter_close(meter);
        meter->wanted = false;
    }
}

MeterState
audio_meter_state(const Audio *audio, AudioKind kind, uint32_t id)
{
    for (size_t i = 0; i < MAX_METERS; i++) {
        const Meter *meter = &audio->meters[i];
        if (!meter->stream || meter->kind != kind || meter->id != id) continue;
        pa_stream_state_t state = pa_stream_get_state(meter->stream);
        if (state == PA_STREAM_READY) return METER_READY;
        if (state == PA_STREAM_CREATING) return METER_CONNECTING;
    }
    return METER_UNAVAILABLE;
}

float
audio_peak(const Audio *audio, AudioKind kind, uint32_t id)
{
    for (size_t i = 0; i < MAX_METERS; i++) {
        const Meter *meter = &audio->meters[i];
        if (meter->stream && meter->kind == kind && meter->id == id) {
            int64_t age = monotonic_ms() - meter->sample_at;
            return meter->peak * fmaxf(0, 1 - (float)(age > 80 ? age - 80 : 0) / 300);
        }
    }
    return 0;
}

const char *
audio_kind_name(AudioKind kind)
{
    static const char *const names[] = {"playback", "recording", "output", "input", "profile"};
    return names[kind];
}
