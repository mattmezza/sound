#ifndef SOUND_EQ_H
#define SOUND_EQ_H

#include "audio.h"

enum { EQ_BANDS = 6, EQ_PRESET_COUNT = 5, EQ_ERROR_SIZE = 256 };

typedef struct {
    bool enabled;
    int gain[EQ_BANDS];  /* Tenths of a decibel. */
} Eq;

extern const int eq_frequency[EQ_BANDS];
extern const char *const eq_preset_names[EQ_PRESET_COUNT];
extern const int eq_presets[EQ_PRESET_COUNT][EQ_BANDS];

bool eq_pipewire(const Audio *);
bool eq_device(const AudioItem *);
/* The caller provides EQ_ERROR_SIZE bytes for an error message. */
bool eq_load(AudioKind, const char *name, Eq *, char *error);
bool eq_apply(AudioKind, const AudioItem *, const Eq *, bool keep_gains, char *error);
bool eq_restore(const Audio *, char *error);
bool eq_running(AudioKind, const char *name);
int eq_engine(const char *config, const char *profile);

#endif
