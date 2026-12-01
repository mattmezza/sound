#define _GNU_SOURCE
#include "eq.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

const int eq_frequency[EQ_BANDS] = {80, 250, 500, 1400, 4000, 8500};
const char *const eq_preset_names[EQ_PRESET_COUNT] = {"Flat", "Bass", "Warm", "Voice", "Bright"};
const int eq_presets[EQ_PRESET_COUNT][EQ_BANDS] = {
    {0, 0, 0, 0, 0, 0},
    {60, 30, 0, 0, 0, 0},
    {20, 25, 10, 0, -15, -20},
    {-60, -35, -15, 25, 40, 0},
    {-15, -15, 0, 10, 25, 45}
};

typedef struct {
    unsigned id, serial;
} Node;

static bool
fail(char *error, const char *message)
{
    snprintf(error, EQ_ERROR_SIZE, "%s", message);
    return false;
}

bool
eq_pipewire(const Audio *audio)
{
    return strstr(audio_server(audio), "PipeWire") != NULL;
}

bool
eq_device(const AudioItem *item)
{
    if (!item || item->is_monitor || item->linked_device || !*item->name || item->availability == UNAVAILABLE)
        return false;
    const pa_channel_map *map = &item->channels;
    return (map->channels == 1 && (map->map[0] == PA_CHANNEL_POSITION_MONO ||
        map->map[0] == PA_CHANNEL_POSITION_FRONT_CENTER)) ||
        (map->channels == 2 && pa_channel_map_has_position(map, PA_CHANNEL_POSITION_FRONT_LEFT) &&
            pa_channel_map_has_position(map, PA_CHANNEL_POSITION_FRONT_RIGHT));
}

static bool
valid_name(const char *name)
{
    if (!*name || strlen(name) >= sizeof(((AudioItem *)0)->name)) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 32 || *p == 127) return false;
    return true;
}

static bool
directory(const char *path)
{
    struct stat s;
    if (mkdir(path, 0700) == 0) return true;
    return errno == EEXIST && stat(path, &s) == 0 && S_ISDIR(s.st_mode);
}

static bool
paths(char dir[PATH_MAX], bool create)
{
    const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    int n;
    if (state && *state == '/') n = snprintf(dir, PATH_MAX, "%s", state);
    else if (home && *home == '/') n = snprintf(dir, PATH_MAX, "%s/.local/state", home);
    else return false;
    if (n < 0 || n >= PATH_MAX - 10) return false;
    strcat(dir, "/sound/eq");
    if (!create) return true;
    for (char *p = dir + 1; (p = strchr(p, '/')); p++) {
        *p = 0;
        bool ok = directory(dir);
        *p = '/';
        if (!ok) return false;
    }
    return directory(dir);
}

static void
key(char result[32], AudioKind kind, const char *name)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    snprintf(result, 32, "%s-%016llx", kind == OUTPUT ? "out" : "in", (unsigned long long)hash);
}

static bool
profile_path(char file[PATH_MAX], const char *dir, const char *key)
{
    int n = snprintf(file, PATH_MAX, "%s/%s.conf", dir, key);
    return n >= 0 && n < PATH_MAX;
}

static bool
read_profile(FILE *file, AudioKind *kind, char name[512], unsigned *channels, Eq *eq)
{
    char line[160], direction;
    unsigned enabled;
    if (!fgets(line, sizeof(line), file) ||
        sscanf(line, "# sound-eq 1 %c %u %u %d %d %d %d %d %d", &direction, channels, &enabled,
          &eq->gain[0], &eq->gain[1], &eq->gain[2], &eq->gain[3], &eq->gain[4], &eq->gain[5]) != 9 ||
        (direction != 'O' && direction != 'I') || (*channels != 1 && *channels != 2) || enabled > 1)
        return false;
    for (size_t i = 0; i < EQ_BANDS; i++)
        if (eq->gain[i] < -120 || eq->gain[i] > 120) return false;
    char target[516];
    if (!fgets(target, sizeof(target), file) || strncmp(target, "# ", 2)) return false;
    char *end = strchr(target + 2, '\n');
    if (!end) return false;
    *end = 0;
    if (!valid_name(target + 2)) return false;
    memcpy(name, target + 2, strlen(target + 2) + 1);
    *kind = direction == 'O' ? OUTPUT : INPUT;
    eq->enabled = enabled;
    return true;
}

static bool
load_profile(const char *path, AudioKind kind, const char *name, Eq *eq, unsigned *channels, char *error)
{
    *eq = (Eq){0};
    *channels = 0;
    FILE *file = fopen(path, "r");
    if (!file) return errno == ENOENT || fail(error, "Could not read the equalizer settings");
    AudioKind loaded_kind;
    char loaded_name[512];
    bool ok = read_profile(file, &loaded_kind, loaded_name, channels, eq) &&
        loaded_kind == kind && !strcmp(loaded_name, name);
    fclose(file);
    return ok || fail(error, "Invalid equalizer settings for this device");
}

bool
eq_load(AudioKind kind, const char *name, Eq *eq, char *error)
{
    char dir[PATH_MAX], file[PATH_MAX], id[32];
    unsigned channels;
    key(id, kind, name);
    *error = 0;
    if (!paths(dir, false) || !profile_path(file, dir, id))
        return fail(error, "Could not locate the equalizer settings");
    return load_profile(file, kind, name, eq, &channels, error);
}

static void
pause_ms(long milliseconds)
{
    struct timespec delay = {milliseconds / 1000, milliseconds % 1000 * 1000000};
    nanosleep(&delay, NULL);
}

static void
silence(int output)
{
    int input = open("/dev/null", O_RDWR);
    if (input < 0) _exit(126);
    if (dup2(input, STDIN_FILENO) < 0 || dup2(output < 0 ? input : output, STDOUT_FILENO) < 0 ||
        dup2(output < 0 ? input : output, STDERR_FILENO) < 0) _exit(126);
    if (input > STDERR_FILENO) close(input);
    if (output > STDERR_FILENO) close(output);
}

static FILE *
tool(const char *const *argv)
{
    FILE *out = tmpfile();
    if (!out) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        silence(fileno(out));
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    if (pid < 0) { fclose(out); return NULL; }
    int64_t deadline = monotonic_ms() + 1200;
    int status;
    pid_t result;
    do {
        result = waitpid(pid, &status, WNOHANG);
        if (!result) pause_ms(12);
    } while ((!result || (result < 0 && errno == EINTR)) && monotonic_ms() < deadline);
    if (!result) {
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    if (result != pid || !WIFEXITED(status) || WEXITSTATUS(status)) { fclose(out); return NULL; }
    rewind(out);
    return out;
}

static bool
tool_says(const char *const *argv, const char *success)
{
    FILE *out = tool(argv);
    if (!out) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), out)) {
        if (strstr(line, "Error:") || strstr(line, "error:")) { found = false; break; }
        if (strstr(line, success)) found = true;
    }
    fclose(out);
    return found;
}

static Node
find_node(const char *name)
{
    const char *const argv[] = {"pw-cli", "ls", "Node", NULL};
    FILE *out = tool(argv);
    if (!out) return (Node){0};
    char line[1200], node_name[512];
    Node current = {0}, match = {0};
    while (fgets(line, sizeof(line), out)) {
        unsigned id;
        if (sscanf(line, " id %u,", &id) == 1) current = (Node){.id = id};
        else if (sscanf(line, " object.serial = \"%u\"", &id) == 1) current.serial = id;
        else if (sscanf(line, " node.name = \"%511[^\n]", node_name) == 1) {
            char *end = strrchr(node_name, '"');
            if (end) *end = 0;
            if (!strcmp(node_name, name)) { match = current; break; }
        }
    }
    fclose(out);
    return match;
}

static void
filter_name(char name[64], const char *id)
{
    snprintf(name, 64, "sound.eq.%s.main", id);
}

bool
eq_running(AudioKind kind, const char *name)
{
    char id[32], filter[64];
    key(id, kind, name);
    filter_name(filter, id);
    return find_node(filter).id != 0;
}

/* Return a decimal in SPA syntax in every locale. */
static void
decimal(char result[20], int value, unsigned denominator, unsigned precision)
{
    unsigned magnitude = (unsigned)abs(value);
    snprintf(result, 20, "%s%u.%0*u", value < 0 ? "-" : "", magnitude / denominator,
        (int)precision, magnitude % denominator);
}

static int
headroom(const Eq *eq)
{
    int boost = 0;
    for (size_t i = 0; i < EQ_BANDS; i++)
        if (eq->gain[i] > 0) boost += eq->gain[i];
    return (int)lround(pow(10, -boost / 200.0) * 1000000);
}

static void
quote(FILE *out, const char *name)
{
    fputc('"', out);
    for (; *name; name++) {
        if (*name == '"' || *name == '\\') fputc('\\', out);
        fputc(*name, out);
    }
    fputc('"', out);
}

static bool
write_profile(char staged[PATH_MAX], const char *path, const char *id, AudioKind kind,
    const char *name, unsigned channels, const Eq *eq)
{
    int len = snprintf(staged, PATH_MAX, "%s.XXXXXX.conf", path);
    if (len < 0 || len >= PATH_MAX) return false;
    int fd = mkstemps(staged, 5);
    if (fd < 0) return false;
    FILE *out = fdopen(fd, "w");
    if (!out) { close(fd); unlink(staged); return false; }
    fprintf(out, "# sound-eq 1 %c %u %u", kind == OUTPUT ? 'O' : 'I', channels, (unsigned)eq->enabled);
    for (size_t i = 0; i < EQ_BANDS; i++) fprintf(out, " %d", eq->gain[i]);
    fprintf(out, "\n# %s\n", name);
    fputs("context.spa-libs = { audio.convert.* = audioconvert/libspa-audioconvert support.* = support/libspa-support }\n"
          "context.modules = [\n"
          " { name = libpipewire-module-rt flags = [ ifexists nofail ] }\n"
          " { name = libpipewire-module-protocol-native }\n"
          " { name = libpipewire-module-client-node }\n"
          " { name = libpipewire-module-adapter }\n"
          " { name = libpipewire-module-filter-chain args = {\n"
          "  node.description = \"Sound Equalizer\"\n"
          "  filter.graph = { nodes = [\n", out);
    char value[20];
    decimal(value, headroom(eq), 1000000, 6);
    fprintf(out, "   { type = builtin name = pre label = linear control = { Mult = %s } }\n", value);
    for (size_t i = 0; i < EQ_BANDS; i++) {
        const char *label = i == 0 ? "bq_lowshelf" : i == EQ_BANDS - 1 ? "bq_highshelf" : "bq_peaking";
        decimal(value, eq->gain[i], 10, 1);
        fprintf(out, "   { type = builtin name = band%zu label = %s control = { Freq = %d.0 Q = 0.9 Gain = %s } }\n",
            i, label, eq_frequency[i], value);
    }
    fputs("  ] links = [\n   { output = \"pre:Out\" input = \"band0:In\" }\n", out);
    for (size_t i = 1; i < EQ_BANDS; i++)
        fprintf(out, "   { output = \"band%zu:Out\" input = \"band%zu:In\" }\n", i - 1, i);
    fprintf(out, "  ] inputs = [ \"pre:In\" ] outputs = [ \"band%d:Out\" ] }\n", EQ_BANDS - 1);
    fprintf(out, "  audio.channels = %u\n  audio.position = [ %s ]\n", channels, channels == 1 ? "MONO" : "FL FR");
    fprintf(out, "  %s.props = {\n"
        "   node.name = sound.eq.%s.main\n   node.link-group = sound.eq.%s\n"
        "   node.virtual = true\n   priority.session = 0\n   media.class = Audio/%s\n"
        "   filter.smart = true\n   filter.smart.disabled = %s\n   filter.smart.target = { node.name = ",
        kind == OUTPUT ? "capture" : "playback", id, id, kind == OUTPUT ? "Sink" : "Source",
        eq->enabled ? "false" : "true");
    quote(out, name);
    fputs(" }\n   sound.eq.target = ", out);
    quote(out, name);
    fprintf(out, "\n  }\n  %s.props = {\n"
        "   node.name = sound.eq.%s.stream\n   node.link-group = sound.eq.%s\n"
        "   node.passive = true\n   node.dont-fallback = true\n   node.linger = true\n"
        "   sound.eq.target = ", kind == OUTPUT ? "playback" : "capture", id, id);
    quote(out, name);
    fputs("\n  }\n } }\n]\n", out);
    bool ok = fflush(out) == 0 && fsync(fd) == 0;
    if (fclose(out) != 0) ok = false;
    if (!ok) unlink(staged);
    return ok;
}

static bool
set_controls(Node node, const Eq *eq)
{
    char number[16], params[400], value[20];
    snprintf(number, sizeof(number), "%u", node.id);
    decimal(value, headroom(eq), 1000000, 6);
    size_t length = (size_t)snprintf(params, sizeof(params), "{ params = [ \"pre:Mult\" %s", value);
    for (size_t i = 0; i < EQ_BANDS; i++) {
        decimal(value, eq->gain[i], 10, 1);
        length += (size_t)snprintf(params + length, sizeof(params) - length, " \"band%zu:Gain\" %s", i, value);
    }
    memcpy(params + length, " ] }", sizeof(" ] }"));
    const char *const argv[] = {"pw-cli", "set-param", number, "Props", params, NULL};
    return tool_says(argv, "Spa:Pod:Object:Param:Props");
}

static bool
bypass(Node node, bool enabled)
{
    char number[16];
    snprintf(number, sizeof(number), "%u", node.id);
    const char *const argv[] = {"pw-metadata", "-n", "filters", number, "filter.smart.disabled",
        enabled ? "false" : "true", "Spa:String:JSON", NULL};
    return tool_says(argv, "set property:");
}

static bool
has_filters(void)
{
    const char *const argv[] = {"pw-metadata", "-n", "filters", NULL};
    return tool_says(argv, "Found \"filters\" metadata");
}

static bool
remote_socket(char path[PATH_MAX])
{
    const char *dir = getenv("PIPEWIRE_RUNTIME_DIR"), *remote = getenv("PIPEWIRE_REMOTE");
    if (!dir || *dir != '/') dir = getenv("XDG_RUNTIME_DIR");
    if (!remote || !*remote) remote = "pipewire-0";
    if (*remote == '/') return snprintf(path, PATH_MAX, "%s", remote) < PATH_MAX;
    if (strchr(remote, '/')) return false;
    if (dir && *dir == '/') return snprintf(path, PATH_MAX, "%s/%s", dir, remote) < PATH_MAX;
    return snprintf(path, PATH_MAX, "/run/user/%lu/%s", (unsigned long)getuid(), remote) < PATH_MAX;
}

int
eq_engine(const char *config, const char *profile)
{
    char socket[PATH_MAX];
    struct stat original, current;
    if (!remote_socket(socket) || stat(socket, &original) < 0 || !S_ISSOCK(original.st_mode)) return 1;
    pid_t parent = getpid();
    pid_t pid = fork();
    if (!pid) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(126);
        execlp("pipewire", "pipewire", "-c", config, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return 1;
    bool staging = strcmp(config, profile) != 0;
    int64_t staged_until = monotonic_ms() + 5000;
    while (waitpid(pid, NULL, WNOHANG) == 0) {
        if (stat(socket, &current) < 0 || current.st_dev != original.st_dev || current.st_ino != original.st_ino)
            break;
        if (staging) {
            if (access(config, F_OK) < 0) staging = false;
            else if (monotonic_ms() >= staged_until) break;
        }
        if (!staging) {
            FILE *file = fopen(profile, "r");
            if (!file) break;
            AudioKind kind;
            char name[512];
            unsigned channels;
            Eq eq;
            bool enabled = read_profile(file, &kind, name, &channels, &eq) && eq.enabled;
            fclose(file);
            if (!enabled) break;
        }
        pause_ms(150);
    }
    /* A returned child may already have been reaped. Only signal our own child. */
    if (waitpid(pid, NULL, WNOHANG) == 0) {
        kill(pid, SIGTERM);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    return 0;
}

static pid_t
start_filter(const char *config, const char *profile, int lock)
{
    pid_t pid = fork();
    if (!pid) {
        close(lock);
        if (setsid() < 0) _exit(126);
        silence(-1);
        execl("/proc/self/exe", "sound", "--eq-engine", config, profile, (char *)NULL);
        _exit(127);
    }
    return pid;
}

static bool
wait_filter(pid_t pid, const char *name)
{
    int64_t deadline = monotonic_ms() + 1800;
    do {
        if (waitpid(pid, NULL, WNOHANG) == pid) return false;
        if (find_node(name).id) return true;
        pause_ms(30);
    } while (monotonic_ms() < deadline);
    kill(pid, SIGTERM);
    return false;
}

static int
lock_profiles(const char *dir)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/.lock", dir) >= (int)sizeof(path)) return -1;
    int lock = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock >= 0 && flock(lock, LOCK_EX) < 0) { close(lock); return -1; }
    return lock;
}

bool
eq_apply(AudioKind kind, const AudioItem *item, const Eq *requested, bool keep_gains, char *error)
{
    *error = 0;
    if ((kind != OUTPUT && kind != INPUT) || !eq_device(item) || !valid_name(item->name))
        return fail(error, "Equalizer requires a connected mono or stereo device");
    for (size_t i = 0; i < EQ_BANDS; i++)
        if (requested->gain[i] < -120 || requested->gain[i] > 120)
            return fail(error, "Equalizer gains must be between −12 and +12 dB");
    char dir[PATH_MAX], path[PATH_MAX], staged[PATH_MAX], id[32], filter[64];
    key(id, kind, item->name);
    filter_name(filter, id);
    if (!paths(dir, true) || !profile_path(path, dir, id)) return fail(error, "Could not create the equalizer settings directory");
    int lock = lock_profiles(dir);
    if (lock < 0) return fail(error, "Could not lock the equalizer settings");
    Eq previous;
    unsigned channels;
    bool ok = load_profile(path, kind, item->name, &previous, &channels, error);
    pid_t started = -1;
    bool wrote = false, changed = false;
    Node current = {0};
    if (!ok) goto done;
    Eq eq = *requested;
    if (keep_gains) memcpy(eq.gain, previous.gain, sizeof(eq.gain));
    Node target = find_node(item->name);
    if (!target.id || target.serial != item->id || !has_filters()) {
        ok = fail(error, "Equalizer needs local PipeWire and WirePlumber 0.5 or later");
        goto done;
    }
    current = find_node(filter);
    if (eq.enabled && current.id && channels && channels != item->channels.channels) {
        ok = fail(error, "Device channels changed. Bypass and re-enable the equalizer");
        goto done;
    }
    wrote = write_profile(staged, path, id, kind, item->name, item->channels.channels, &eq);
    if (!wrote) { ok = fail(error, "Could not write the equalizer settings"); goto done; }
    if (current.id) {
        changed = true;
        ok = (!eq.enabled || set_controls(current, &eq)) && bypass(current, eq.enabled);
        if (!ok) fail(error, "PipeWire could not update the equalizer");
    } else if (eq.enabled) {
        started = start_filter(staged, path, lock);
        ok = started > 0 && wait_filter(started, filter);
        if (!ok) {
            started = -1;
            fail(error, "Could not start the PipeWire filter chain. Check the built-in filter-graph plugin");
        }
    }
    if (ok && rename(staged, path) < 0) ok = fail(error, "Could not save the equalizer settings");
    if (ok && current.id && !eq.enabled) {
        int64_t deadline = monotonic_ms() + 500;
        while (find_node(filter).id && monotonic_ms() < deadline) pause_ms(30);
    }
done:
    if (!ok && started > 0) { kill(started, SIGTERM); waitpid(started, NULL, WNOHANG); }
    if (!ok && changed) { set_controls(current, &previous); bypass(current, previous.enabled); }
    if (!ok && wrote) unlink(staged);
    close(lock);
    return ok;
}

bool
eq_restore(const Audio *audio, char *error)
{
    *error = 0;
    char dir[PATH_MAX], path[PATH_MAX];
    if (!paths(dir, false)) return fail(error, "Could not locate the equalizer settings");
    DIR *files = opendir(dir);
    if (!files) return errno == ENOENT || fail(error, "Could not open the equalizer settings");
    int lock = lock_profiles(dir);
    if (lock < 0) { closedir(files); return fail(error, "Could not lock the equalizer settings"); }
    bool ok = true, checked = false;
    struct dirent *entry;
    while ((entry = readdir(files))) {
        size_t length = strlen(entry->d_name);
        bool output = length == 25 && !strncmp(entry->d_name, "out-", 4);
        bool input = length == 24 && !strncmp(entry->d_name, "in-", 3);
        if (!output && !input) continue;
        if (strcmp(entry->d_name + length - 5, ".conf")) continue;
        int n = snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        if (n < 0 || n >= (int)sizeof(path)) continue;
        FILE *file = fopen(path, "r");
        if (!file) { ok = false; continue; }
        Eq eq;
        AudioKind kind;
        unsigned channels;
        char name[512], id[32], expected[40], filter[64];
        bool read = read_profile(file, &kind, name, &channels, &eq);
        fclose(file);
        if (!read) { ok = false; continue; }
        if (!eq.enabled) continue;
        key(id, kind, name);
        snprintf(expected, sizeof(expected), "%s.conf", id);
        if (strcmp(entry->d_name, expected)) continue;
        if (!checked) {
            bool filters = false;
            if (eq_pipewire(audio)) {
                int64_t deadline = monotonic_ms() + 3000;
                while (!(filters = has_filters()) && monotonic_ms() < deadline) pause_ms(100);
            }
            if (!filters) {
                ok = false;
                fail(error, "Equalizer needs local PipeWire and WirePlumber 0.5 or later");
                break;
            }
            checked = true;
        }
        filter_name(filter, id);
        if (find_node(filter).id) continue;
        pid_t pid = start_filter(path, path, lock);
        if (pid <= 0 || !wait_filter(pid, filter)) ok = false;
    }
    close(lock);
    closedir(files);
    return ok || (*error ? false : fail(error, "Could not restore one or more equalizers"));
}
