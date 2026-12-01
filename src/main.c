#include "ui.h"
#include "eq.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SOUND_VERSION
#define SOUND_VERSION "0.1.0-dev"
#endif

extern const unsigned char sound_config_start[], sound_config_end[];

static const char help[] =
    "Sound " SOUND_VERSION "\n"
    "  sound [--config FILE] [--tab TAB]\n"
    "  sound status [--json] | watch [--json] | launch\n"
    "  sound output|input DEVICE volume PERCENT|+STEP|-STEP\n"
    "  sound output|input DEVICE mute on|off|toggle\n"
    "  sound output|input DEVICE default | port NAME | balance -100..100\n"
    "  sound input DEVICE test [SECONDS]  # JSON peak sample, default 2s\n"
    "  sound playback|recording ID volume PERCENT | mute on|off|toggle\n"
    "  sound playback|recording ID move DEVICE | balance -100..100\n"
    "  sound profile CARD set NAME\n"
    "  sound eq presets | restore\n"
    "  sound eq output|input DEVICE status | on | off | preset NAME\n"
    "  sound eq output|input DEVICE set GAIN80 GAIN250 GAIN500 GAIN1400 GAIN4000 GAIN8500\n"
    "\n"
    "Devices and cards accept names or IDs. Devices also accept @default.\n"
    "Tabs: playback, recording, output, input, profiles.\n"
    "Options: --print-config, --help, --version\n";

static volatile sig_atomic_t stopped;

static void stop(int signal_number) { (void)signal_number; stopped = 1; }

static bool
wait_audio(Audio *audio)
{
    int64_t deadline = monotonic_ms() + 3000;
    while (audio_state(audio) == AUDIO_CONNECTING && monotonic_ms() < deadline)
        if (audio_step(audio, -1, 100) < 0) return false;
    return audio_state(audio) == AUDIO_READY;
}

static int
error(const char *text)
{
    fprintf(stderr, "sound: %s\n", text);
    return 1;
}

static int
audio_failure(Audio *audio, const char *fallback)
{
    const char *message = audio_error(audio);
    return error(*message ? message : fallback);
}

static int
apply(Audio *audio, AudioKind kind, const AudioItem *item, AudioAction action, double value,
    const char *target)
{
    uint64_t failures = audio_failures(audio);
    if (!audio_apply(audio, kind, item, action, value, target))
        return audio_failure(audio, "Action failed");
    int64_t deadline = monotonic_ms() + 3000;
    while (audio_pending(audio) && audio_state(audio) == AUDIO_READY && monotonic_ms() < deadline)
        if (audio_step(audio, -1, 100) < 0) return error("Audio connection failed");
    if (audio_pending(audio)) return error("Audio server did not acknowledge the command");
    if (audio_state(audio) != AUDIO_READY || audio_failures(audio) != failures)
        return audio_failure(audio, "Audio command failed");
    return 0;
}

static void
json_string(const char *string)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)string; *p; p++) {
        if (*p == '"' || *p == '\\') putchar('\\');
        if (*p < 32) printf("\\u%04x", (unsigned)*p);
        else putchar(*p);
    }
    putchar('"');
}

static const char *truth(bool value) { return value ? "true" : "false"; }

static void
json_id(uint32_t id)
{
    if (id == PA_INVALID_INDEX) fputs("null", stdout);
    else printf("%u", id);
}

static const char *
availability(Availability value)
{
    return value == AVAILABLE ? "available" : value == UNAVAILABLE ? "unavailable" : "unknown";
}

static void
json_item(Audio *audio, AudioKind kind, const AudioItem *item)
{
    bool device = kind == OUTPUT || kind == INPUT;
    printf("{\"id\":%u,\"name\":", item->id);
    json_string(item->name);
    fputs(",\"label\":", stdout);
    json_string(item->label);
    fputs(",\"detail\":", stdout);
    json_string(item->detail);
    fputs(",\"target_id\":", stdout);
    json_id(audio_stream_target(audio, kind, item));
    fputs(",\"card_id\":", stdout);
    json_id(item->card);
    fputs(",\"selected\":", stdout);
    json_string(item->selected);
    fputs(",\"availability\":", stdout);
    json_string(availability(item->availability));
    printf(",\"default\":%s,\"running\":%s,\"muted\":%s,\"monitor\":%s,\"virtual\":%s,\"volume_writable\":%s",
        truth(device && *item->name && !strcmp(item->name, audio_default(audio, kind))),
        truth(item->running), truth(item->muted), truth(item->is_monitor), truth(item->is_virtual), truth(item->writable));
    if (device) printf(",\"active_streams\":%zu", audio_usage(audio, kind, item->id));
    fputs(",\"volume_percent\":", stdout);
    if (item->has_volume) printf("%.2f", audio_volume(item));
    else fputs("null", stdout);
    double db = audio_decibels(item);
    fputs(",\"gain_db\":", stdout);
    if (isfinite(db)) printf("%.2f", db);
    else fputs("null", stdout);
    fputs(",\"balance\":", stdout);
    if (audio_has_balance(item)) printf("%.2f", audio_balance(item));
    else fputs("null", stdout);
    fputs(",\"options\":[", stdout);
    for (size_t i = 0; i < item->option_count; i++) {
        const AudioOption *option = &item->options[i];
        if (i) putchar(',');
        fputs("{\"name\":", stdout);
        json_string(option->name);
        fputs(",\"label\":", stdout);
        json_string(option->label);
        fputs(",\"availability\":", stdout);
        json_string(availability(option->availability));
        putchar('}');
    }
    fputs("]}", stdout);
}

static void
status_json(Audio *audio)
{
    fputs("{\"schema_version\":1,\"server\":", stdout);
    json_string(audio_server(audio));
    fputs(",\"default_output\":", stdout);
    json_string(audio_default(audio, OUTPUT));
    fputs(",\"default_input\":", stdout);
    json_string(audio_default(audio, INPUT));
    for (AudioKind kind = PLAYBACK; kind < AUDIO_KIND_COUNT; kind++) {
        const AudioList *list = audio_list(audio, kind);
        printf(",\"%s\":[", kind == PROFILE ? "profiles" : audio_kind_name(kind));
        for (size_t i = 0; i < list->count; i++) {
            if (i) putchar(',');
            json_item(audio, kind, &list->items[i]);
        }
        putchar(']');
    }
    puts("}");
    fflush(stdout);
}

static void
status_text(Audio *audio)
{
    puts(audio_server(audio));
    for (AudioKind kind = PLAYBACK; kind < AUDIO_KIND_COUNT; kind++) {
        const AudioList *list = audio_list(audio, kind);
        printf("\n%s\n", audio_kind_name(kind));
        for (size_t i = 0; i < list->count; i++) {
            const AudioItem *item = &list->items[i];
            printf("  %u  %s", item->id, item->label);
            if (item->has_volume) printf("  %.0f%%%s", audio_volume(item), item->muted ? " muted" : "");
            if (*item->name && !strcmp(item->name, audio_default(audio, kind))) printf("  default");
            if (*item->selected) printf("  %s", item->selected);
            printf("  [%s]\n", item->name);
        }
    }
    fflush(stdout);
}

static int
watch(Audio *audio, bool json)
{
    uint64_t previous = UINT64_MAX;
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    while (!stopped) {
        if (audio_state(audio) == AUDIO_OFFLINE) return audio_failure(audio, "Audio server disconnected");
        if (audio_revision(audio) != previous) {
            (json ? status_json : status_text)(audio);
            previous = audio_revision(audio);
            if (ferror(stdout)) return 1;
        }
        if (audio_step(audio, -1, 250) < 0) return error("Audio connection failed");
        /* Drain ready responses together so a hotplug normally emits one snapshot. */
        for (unsigned i = 0; i < 3; i++) audio_step(audio, -1, 0);
    }
    return 0;
}

static bool
percent(const char *text, double *value)
{
    char *end;
    errno = 0;
    double parsed = strtod(text, &end);
    if (end == text || (strcmp(end, "") && strcmp(end, "%")) || errno || !isfinite(parsed)) return false;
    *value = parsed;
    return true;
}

static int
input_test(Audio *audio, const AudioItem *item, const char *argument)
{
    long seconds = 2;
    if (argument) {
        char *end;
        errno = 0;
        seconds = strtol(argument, &end, 10);
        if (!*argument || *end || errno || seconds < 1 || seconds > 30) return 2;
    }
    uint32_t id = item->id;
    bool muted = item->muted;
    float peak = 0;
    if (!muted) {
        audio_meter(audio, INPUT, item);
        int64_t deadline = monotonic_ms() + 1000 * seconds;
        while (monotonic_ms() < deadline) {
            if (audio_meter_state(audio, INPUT, id) == METER_UNAVAILABLE)
                return error("Could not meter this input");
            if (audio_step(audio, -1, 25) < 0 || !audio_find(audio, INPUT, id))
                return error("Input disconnected during the test");
            peak = fmaxf(peak, audio_peak(audio, INPUT, id));
        }
        if (audio_meter_state(audio, INPUT, id) != METER_READY)
            return error("Audio server did not start the input test");
    }
    printf("{\"schema_version\":1,\"input_id\":%u,\"muted\":%s,\"peak\":%.4f,\"peak_dbfs\":", id, truth(muted), peak);
    if (peak > 0) printf("%.2f", 20 * log10f(peak));
    else fputs("null", stdout);
    puts("}");
    return ferror(stdout) ? 1 : 0;
}

static int
control(Audio *audio, const Config *config, int argc, char **argv)
{
    AudioKind kind;
    if (argc < 3 || argc > 4 || !config_tab(argv[0], &kind)) return 2;
    const AudioItem *item = audio_resolve(audio, kind, argv[1]);
    if (!item) return error("No such audio item. Use sound status --json to list items.");
    const char *verb = argv[2], *argument = argc == 4 ? argv[3] : NULL;
    double value;
    if (kind == INPUT && !strcmp(verb, "test")) return input_test(audio, item, argument);
    if (!argument && !strcmp(verb, "default"))
        return apply(audio, kind, item, SET_DEFAULT, 0, NULL);
    if (!argument) return 2;
    if (!strcmp(verb, "volume") && percent(argument, &value)) {
        if (*argument == '+' || *argument == '-') {
            double current = audio_volume(item);
            double maximum = value < 0 ? fmax(config->max_volume, current) : config->max_volume;
            if (value > 0 && current >= maximum) return 0;
            value = fmin(maximum, fmax(0, current + value));
        }
        if (value > config->max_volume && value >= audio_volume(item))
            return error("Volume exceeds the configured max_volume");
        return apply(audio, kind, item, SET_VOLUME, value, NULL);
    }
    if (!strcmp(verb, "mute")) {
        if (!strcmp(argument, "toggle")) value = !item->muted;
        else if (!strcmp(argument, "on")) value = 1;
        else if (!strcmp(argument, "off")) value = 0;
        else return 2;
        return apply(audio, kind, item, SET_MUTE, value, NULL);
    }
    if (!strcmp(verb, "balance") && percent(argument, &value))
        return apply(audio, kind, item, SET_BALANCE, value, NULL);
    if (!strcmp(verb, "port")) return apply(audio, kind, item, SET_PORT, 0, argument);
    if (!strcmp(verb, "set")) return apply(audio, kind, item, SET_PROFILE, 0, argument);
    if (!strcmp(verb, "move") && (kind == PLAYBACK || kind == RECORDING)) {
        const AudioItem *target = audio_resolve(audio, kind == PLAYBACK ? OUTPUT : INPUT, argument);
        if (!target) return error("No such destination device");
        return apply(audio, kind, item, MOVE_STREAM, 0, target->name);
    }
    return 2;
}

/* The picker reads literal labels. Operations are resolved locally and never
 * interpreted as shell commands. */
static int
pick(const Config *config, const char *prompt, const char *const *labels, size_t count)
{
    if (!count) return -1;
    FILE *input = tmpfile(), *output = tmpfile();
    if (!input || !output) {
        if (input) fclose(input);
        if (output) fclose(output);
        error("Unable to create picker files");
        return -2;
    }
    for (size_t i = 0; i < count; i++) fprintf(input, "%s\n", labels[i]);
    if (fflush(input) == EOF || fseek(input, 0, SEEK_SET) < 0) {
        fclose(input);
        fclose(output);
        return -2;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (dup2(fileno(input), STDIN_FILENO) < 0 || dup2(fileno(output), STDOUT_FILENO) < 0) _exit(126);
        fclose(input);
        fclose(output);
        char rows[12];
        snprintf(rows, sizeof(rows), "%u", (unsigned)(count > 10 ? 10 : count));
        if (!strcmp(config->picker, "launch"))
            execlp(config->picker, config->picker, "pick", "--require-match", "-l", rows, "-p", prompt, (char *)NULL);
        else
            execlp(config->picker, config->picker, "-i", "-l", rows, "-p", prompt, (char *)NULL);
        _exit(127);
    }
    int result = -2, status;
    pid_t waited = -1;
    if (pid > 0) do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited > 0 && WIFEXITED(status)) {
        if (WEXITSTATUS(status) == 1) result = -1;
        if (WEXITSTATUS(status) == 0) {
            char *line = NULL;
            size_t capacity = 0;
            rewind(output);
            ssize_t length = getline(&line, &capacity, output);
            if (length > 0 && line[length - 1] == '\n') line[length - 1] = 0;
            result = -1;
            for (size_t i = 0; length > 0 && i < count; i++) {
                if (!strcmp(line, labels[i])) { result = (int)i; break; }
            }
            free(line);
        }
    }
    fclose(input);
    fclose(output);
    if (result == -2) error("Could not run the configured Launch picker");
    return result;
}

static bool
launch_visible(Audio *audio, const Config *config, AudioKind kind, const AudioItem *item)
{
    return !strcmp(item->name, audio_default(audio, kind)) ||
        ((!item->is_monitor || config->show_monitors) && (!item->is_virtual || config->show_virtual) &&
         (item->availability != UNAVAILABLE || config->show_unavailable));
}

static int
launch_device(Audio *audio, const Config *config, AudioKind kind)
{
    const AudioList *list = audio_list(audio, kind);
    char (*names)[sizeof(((AudioItem *)0)->name)] = calloc(list->count, sizeof(*names));
    char (*labels)[544] = calloc(list->count, sizeof(*labels));
    const char **rows = calloc(list->count, sizeof(*rows));
    if (list->count && (!names || !labels || !rows)) {
        free(names); free(labels); free(rows);
        return error("Unable to build device list");
    }
    size_t count = 0;
    for (size_t i = 0; i < list->count; i++) {
        const AudioItem *item = &list->items[i];
        bool is_default = !strcmp(item->name, audio_default(audio, kind));
        if (!launch_visible(audio, config, kind, item)) continue;
        strcpy(names[count], item->name);
        snprintf(labels[count], sizeof(*labels), "%s%s  [%u]", item->label,
            is_default ? " (default)" : "", item->id);
        for (char *p = labels[count]; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        rows[count] = labels[count];
        count++;
    }
    int selected = pick(config, kind == OUTPUT ? "Output" : "Input", rows, count);
    int status = selected == -2;
    if (selected >= 0) {
        /* Reconnect after the picker to resolve the device against current server state. */
        audio_reconnect(audio);
        if (!wait_audio(audio)) status = audio_failure(audio, "Audio server disconnected");
        else {
            const AudioItem *item = audio_resolve(audio, kind, names[selected]);
            status = item ? apply(audio, kind, item, SET_DEFAULT, 0, NULL) : error("Device disappeared");
        }
    }
    free(rows); free(labels); free(names);
    return status;
}

enum { OPEN, SWITCH_OUTPUT, SWITCH_INPUT, TOGGLE_OUTPUT, TOGGLE_INPUT, LOUDER, QUIETER };
static const char *const choices[] = {"Open mixer", "Switch output...", "Switch input...", "Toggle output mute",
    "Toggle mic mute", "Raise output volume", "Lower output volume"};
static const char *const tokens[] = {"mixer", "output", "input", "mute-output", "mute-input", "louder", "quieter"};

static int
launch_action(const Config *config, int choice)
{
    if (choice == OPEN) return mixer(config, config->tab);
    Audio *audio = audio_open();
    if (!audio) return error("Unable to initialize audio");
    int rc;
    if (!wait_audio(audio)) rc = audio_failure(audio, "Audio server unavailable");
    else if (choice == SWITCH_OUTPUT || choice == SWITCH_INPUT)
        rc = launch_device(audio, config, choice == SWITCH_OUTPUT ? OUTPUT : INPUT);
    else {
        AudioKind kind = choice == TOGGLE_INPUT ? INPUT : OUTPUT;
        const AudioItem *item = audio_resolve(audio, kind, "@default");
        if (!item) rc = error("No default audio device");
        else if (choice == TOGGLE_OUTPUT || choice == TOGGLE_INPUT)
            rc = apply(audio, kind, item, SET_MUTE, !item->muted, NULL);
        else {
            char step[16];
            snprintf(step, sizeof(step), "%+d", choice == LOUDER ? config->volume_step : -config->volume_step);
            char *args[] = {"output", "@default", "volume", step};
            rc = control(audio, config, 4, args);
        }
    }
    audio_close(audio);
    return rc;
}

static int
launch_panel(const Config *config, const char *verb, const char *token)
{
    bool items = !strcmp(verb, "--items");
    if (!items && (strcmp(verb, "--run") || !token)) return 2;
    if (items && !token) {
        for (size_t i = 0; i < sizeof(choices) / sizeof(*choices); i++)
            printf("%s\t%s\t%s\n", i == OPEN ? "open" : i <= SWITCH_INPUT ? "menu" : "run", tokens[i], choices[i]);
        return ferror(stdout) ? 1 : 0;
    }
    if (!items) {
        for (size_t i = 0; i < sizeof(tokens) / sizeof(*tokens); i++)
            if (i != SWITCH_OUTPUT && i != SWITCH_INPUT && !strcmp(tokens[i], token)) return launch_action(config, (int)i);
    }
    AudioKind kind;
    if (items && !strcmp(token, "output")) kind = OUTPUT;
    else if (items && !strcmp(token, "input")) kind = INPUT;
    else if (!items && !strncmp(token, "output:", 7)) kind = OUTPUT;
    else if (!items && !strncmp(token, "input:", 6)) kind = INPUT;
    else return 2;
    Audio *audio = audio_open();
    if (!audio) return error("Unable to initialize audio");
    int status = 0;
    if (!wait_audio(audio)) status = audio_failure(audio, "Audio server unavailable");
    else if (items) {
        const char *prefix = kind == OUTPUT ? "output" : "input";
        const AudioList *list = audio_list(audio, kind);
        for (size_t i = 0; i < list->count; i++) {
            const AudioItem *item = &list->items[i];
            if (item->availability == UNAVAILABLE || !launch_visible(audio, config, kind, item) ||
                strpbrk(item->name, "\t\r\n")) continue;
            char label[sizeof(item->name)];
            snprintf(label, sizeof(label), "%s", *item->label ? item->label : item->name);
            for (char *p = label; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
            printf("run\t%s:%s\t%s\t%s\n", prefix, item->name, label,
                !strcmp(item->name, audio_default(audio, kind)) ? "Default" : "");
        }
        status = ferror(stdout);
    } else {
        const AudioItem *item = audio_resolve(audio, kind, strchr(token, ':') + 1);
        status = item && item->availability != UNAVAILABLE ? apply(audio, kind, item, SET_DEFAULT, 0, NULL) :
            error("Device is unavailable");
    }
    audio_close(audio);
    return status;
}

static int
equalizer(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "presets")) {
        for (size_t i = 0; i < EQ_PRESET_COUNT; i++) puts(eq_preset_names[i]);
        return ferror(stdout) ? 1 : 0;
    }
    bool restore = argc == 1 && !strcmp(argv[0], "restore");
    AudioKind kind = OUTPUT;
    if (!restore && (argc < 3 || !config_tab(argv[0], &kind) || (kind != INPUT && kind != OUTPUT))) return 2;
    Audio *audio = audio_open();
    if (!audio) return error("Unable to initialize audio");
    int status = 0;
    char message[EQ_ERROR_SIZE] = "";
    if (!wait_audio(audio)) { status = audio_failure(audio, "Audio server unavailable"); goto done; }
    if (restore) { status = eq_restore(audio, message) ? 0 : error(message); goto done; }
    const AudioItem *item = audio_resolve(audio, kind, argv[1]);
    if (!item) { status = error("No such audio device"); goto done; }
    if (!eq_pipewire(audio) || !eq_device(item)) {
        status = error("Equalizer requires a mono or stereo device on PipeWire");
        goto done;
    }
    Eq eq;
    if (!eq_load(kind, item->name, &eq, message)) { status = error(message); goto done; }
    if (argc == 3 && !strcmp(argv[2], "status")) {
        fputs("{\"device\":", stdout);
        json_string(item->name);
        printf(",\"enabled\":%s,\"running\":%s,\"bands\":[", truth(eq.enabled),
            truth(eq.enabled && eq_running(kind, item->name)));
        for (size_t i = 0; i < EQ_BANDS; i++)
            printf("%s{\"hz\":%d,\"gain_db\":%.1f}", i ? "," : "", eq_frequency[i], eq.gain[i] / 10.0);
        puts("]}");
        status = ferror(stdout) ? 1 : 0;
        goto done;
    }
    bool toggle = argc == 3 && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"));
    if (toggle) {
        eq.enabled = !strcmp(argv[2], "on");
    } else if (argc == 4 && !strcmp(argv[2], "preset")) {
        size_t i = 0;
        while (i < EQ_PRESET_COUNT && strcasecmp(argv[3], eq_preset_names[i])) i++;
        if (i == EQ_PRESET_COUNT) { status = error("Unknown equalizer preset"); goto done; }
        memcpy(eq.gain, eq_presets[i], sizeof(eq.gain));
        eq.enabled = true;
    } else if (argc == 3 + EQ_BANDS && !strcmp(argv[2], "set")) {
        for (size_t i = 0; i < EQ_BANDS; i++) {
            char *end;
            double gain = strtod(argv[3 + i], &end);
            if (end == argv[3 + i] || *end || !isfinite(gain) || fabs(gain) > 12) {
                status = error("Equalizer gains must be between −12 and +12 dB");
                goto done;
            }
            eq.gain[i] = (int)lround(gain * 10);
        }
        eq.enabled = true;
    } else { status = 2; goto done; }
    if (!eq_apply(kind, item, &eq, toggle, message)) status = error(message);
done:
    audio_close(audio);
    return status;
}

int
main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--eq-engine") && argv[2][0] == '/' && argv[3][0] == '/')
        return eq_engine(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--version")) { puts("sound " SOUND_VERSION); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--help")) { fputs(help, stdout); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--print-config")) {
        fwrite(sound_config_start, 1, (size_t)((uintptr_t)sound_config_end - (uintptr_t)sound_config_start), stdout);
        return ferror(stdout) ? 1 : 0;
    }
    const char *path = NULL;
    int first = 1;
    if (argc > 2 && !strcmp(argv[1], "--config")) { path = argv[2]; first = 3; }
    int count = argc - first;
    char **args = argv + first;
    if (count && !strcmp(args[0], "eq")) {
        int rc = equalizer(count - 1, args + 1);
        if (rc == 2) fputs(help, stderr);
        return rc;
    }
    Config config;
    if (!config_read(&config, path)) return 1;
    if (count == 0) return mixer(&config, config.tab);
    if (count == 2 && !strcmp(args[0], "--tab") && config_tab(args[1], &config.tab))
        return mixer(&config, config.tab);
    if (!strcmp(args[0], "launch")) {
        if (count == 1) {
            int choice = pick(&config, "Sound", choices, sizeof(choices) / sizeof(*choices));
            return choice < 0 ? choice == -2 : launch_action(&config, choice);
        }
        if (count <= 3) return launch_panel(&config, args[1], count == 3 ? args[2] : NULL);
        return 2;
    }
    bool status = !strcmp(args[0], "status");
    bool watching = !strcmp(args[0], "watch");
    bool json = count == 2 && !strcmp(args[1], "--json");
    AudioKind ignored;
    if (((status || watching) && count != 1 && !json) ||
        (!(status || watching) && (!config_tab(args[0], &ignored) || count < 3 || count > 4))) {
        fputs(help, stderr);
        return 2;
    }

    Audio *audio = audio_open();
    if (!audio) return error("Unable to initialize audio");
    int rc = 0;
    if (!wait_audio(audio)) rc = audio_failure(audio, "Audio server unavailable");
    else if (status) (json ? status_json : status_text)(audio);
    else if (watching) rc = watch(audio, json);
    else rc = control(audio, &config, count, args);
    audio_close(audio);
    if (rc == 2) fputs(help, stderr);
    return rc;
}
