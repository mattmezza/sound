#ifndef SOUND_AUDIO_H
#define SOUND_AUDIO_H

#include <pulse/pulseaudio.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { PLAYBACK, RECORDING, OUTPUT, INPUT, PROFILE, AUDIO_KIND_COUNT } AudioKind;
typedef enum { UNKNOWN, UNAVAILABLE, AVAILABLE } Availability;

typedef struct {
    char name[256], label[256];
    Availability availability;
} AudioOption;

typedef struct {
    uint32_t id, target, card, monitor, client;
    char name[512], label[256], detail[256], selected[256];
    bool muted, running, has_volume, writable, decibels, is_monitor, is_virtual, linked_device;
    Availability availability;
    pa_cvolume volume;
    pa_channel_map channels;
    AudioOption *options;
    size_t option_count;
} AudioItem;

typedef struct {
    AudioItem *items;
    size_t count, capacity;
} AudioList;

typedef struct Audio Audio;
typedef enum { METER_UNAVAILABLE, METER_CONNECTING, METER_READY } MeterState;
typedef enum { AUDIO_CONNECTING, AUDIO_READY, AUDIO_OFFLINE } AudioState;
typedef enum { SET_VOLUME, SET_MUTE, SET_BALANCE, SET_DEFAULT, MOVE_STREAM, SET_PORT, SET_PROFILE } AudioAction;

Audio *audio_open(void);
void audio_close(Audio *);
void audio_reconnect(Audio *);
int audio_step(Audio *, int fd, int milliseconds);
AudioState audio_state(const Audio *);
const char *audio_error(const Audio *);
const char *audio_server(const Audio *);
const char *audio_default(const Audio *, AudioKind);
uint64_t audio_revision(const Audio *);
const AudioList *audio_list(const Audio *, AudioKind);
const AudioItem *audio_find(const Audio *, AudioKind, uint32_t id);
const AudioItem *audio_resolve(const Audio *, AudioKind, const char *selector);
uint32_t audio_stream_target(const Audio *, AudioKind, const AudioItem *);
size_t audio_usage(const Audio *, AudioKind, uint32_t id);
float audio_volume(const AudioItem *);
double audio_decibels(const AudioItem *);
float audio_balance(const AudioItem *);
bool audio_has_balance(const AudioItem *);
bool audio_apply(Audio *, AudioKind, const AudioItem *, AudioAction, double, const char *);
int audio_pending(const Audio *);
uint64_t audio_failures(const Audio *);
void audio_meter(Audio *, AudioKind, const AudioItem *);
void audio_meters_prune(Audio *);
MeterState audio_meter_state(const Audio *, AudioKind, uint32_t id);
float audio_peak(const Audio *, AudioKind, uint32_t id);
const char *audio_kind_name(AudioKind);
int64_t monotonic_ms(void);

#endif
