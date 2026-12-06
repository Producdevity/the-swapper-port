/*
 * Audio regression test for the macOS FMOD engine.
 *
 * Renders through SDL's disk driver so every assertion is a measurement rather
 * than a listening test. Covers the failures that cost real debugging time:
 * multi-layer mixing, panning, pitch, looping, buses, callbacks, and NaN
 * hardening (a single non-finite value used to mute the whole mix).
 *
 * Build/run with "make macos-selftest" from the repository root.
 */

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int32_t R;
typedef struct { float x, y, z; } V;

/* Mirrors FMOD.REVERB_PROPERTIES: kept in the exact field order the game uses. */
typedef struct {
    int32_t instance, environment;
    float env_diffusion;
    int32_t room, room_hf, room_lf;
    float decay_time, decay_hf_ratio, decay_lf_ratio;
    int32_t reflections;
    float reflections_delay;
    int32_t reverb;
    float reverb_delay, modulation_time, modulation_depth;
    float hf_reference, lf_reference, diffusion, density;
    uint32_t flags;
} ReverbProps;

static R (*System_Create)(void **);
static R (*System_Init)(void *, int32_t, int32_t, void *);
static R (*System_Update)(void *);
static R (*System_GetChannelsPlaying)(void *, int32_t *);
static R (*System_CreateStream)(void *, const char *, int32_t, const void *, void **);
static R (*System_CreateSound)(void *, const char *, int32_t, const void *, void **);
static R (*System_PlaySound)(void *, int32_t, void *, int32_t, void **);
static R (*System_CreateChannelGroup)(void *, const char *, void **);
static R (*System_CreateReverb)(void *, void **);
static R (*System_SetReverbProperties)(void *, const void *);
static R (*Channel_SetVolume)(void *, float);
static R (*Channel_SetPan)(void *, float);
static R (*Channel_SetFrequency)(void *, float);
static R (*Channel_IsPlaying)(void *, int32_t *);
static R (*Channel_SetLoopCount)(void *, int32_t);
static R (*Channel_SetChannelGroup)(void *, void *);
static R (*Channel_SetCallback)(void *, void *);
static R (*Channel_Set3DAttributes)(void *, V *, V *);
static R (*Channel_Stop)(void *);
static R (*ChannelGroup_Stop)(void *);
static R (*System_GetMasterChannelGroup)(void *, void **);
static R (*ChannelGroup_SetVolume)(void *, float);
static R (*ChannelGroup_SetPaused)(void *, int32_t);
static R (*Sound_GetLength)(void *, uint32_t *, int32_t);
static R (*Sound_SetDefaults)(void *, float, float, float, int32_t);
static R (*Reverb_SetProperties)(void *, const void *);
static R (*Reverb_Set3DAttributes)(void *, V *, float, float);

static void *system_handle;
static const char *asset_root;
static int callback_hits;
static int failures;

#define CHECK(cond, fmt, ...)                                                                      \
    do {                                                                                           \
        if (cond) {                                                                                \
            printf("ok   " fmt "\n", ##__VA_ARGS__);                                               \
        } else {                                                                                   \
            printf("FAIL " fmt "\n", ##__VA_ARGS__);                                               \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static char asset[2048];

static const char *path(const char *relative) {
    snprintf(asset, sizeof(asset), "%s/%s", asset_root, relative);
    return asset;
}

static void pump(int milliseconds);

/* Each case must start from silence, otherwise the previous case's streams are
 * still in the measurement window. */
static void stop_all(void) {
    void *master = NULL;
    System_GetMasterChannelGroup(system_handle, &master);
    if (master != NULL)
        ChannelGroup_Stop(master);
    pump(200);
}

static void pump(int milliseconds) {
    for (int i = 0; i < milliseconds / 10; i++) {
        System_Update(system_handle);
        usleep(10000);
    }
}

static double worst_prepeak(const char *file) {
    FILE *handle = fopen(file, "r");
    if (handle == NULL)
        return -1.0;
    char line[2048];
    double worst = 0.0;
    while (fgets(line, sizeof(line), handle) != NULL) {
        const char *marker = strstr(line, "prepeak=");
        if (marker != NULL) {
            double value = atof(marker + 8);
            if (value > worst)
                worst = value;
        }
    }
    fclose(handle);
    return worst;
}

static void *play_stream(const char *relative, float volume, float pan, void **channel_out) {
    void *sound = NULL;
    void *channel = NULL;
    System_CreateStream(system_handle, path(relative), 0x00000080, NULL, &sound);
    System_PlaySound(system_handle, -1, sound, 0, &channel);
    if (channel != NULL) {
        Channel_SetVolume(channel, volume);
        Channel_SetPan(channel, pan);
    }
    if (channel_out != NULL)
        *channel_out = channel;
    return sound;
}

/* Peak and per-channel RMS of an SDL disk-audio dump. */
typedef struct { double peak, rms_l, rms_r; int frames, nonfinite_like; } Stats;

static Stats measure(const char *file) {
    Stats stats;
    memset(&stats, 0, sizeof(stats));
    static long offset;
    FILE *handle = fopen(file, "rb");
    if (handle == NULL)
        return stats;
    fseek(handle, offset, SEEK_SET);
    int16_t pair[2];
    double sum_l = 0.0, sum_r = 0.0;
    while (fread(pair, sizeof(pair), 1, handle) == 1) {
        double l = pair[0], r = pair[1];
        if (fabs(l) > stats.peak)
            stats.peak = fabs(l);
        if (fabs(r) > stats.peak)
            stats.peak = fabs(r);
        sum_l += l * l;
        sum_r += r * r;
        stats.frames++;
    }
    offset = ftell(handle);
    fclose(handle);
    if (stats.frames > 0) {
        stats.rms_l = sqrt(sum_l / stats.frames);
        stats.rms_r = sqrt(sum_r / stats.frames);
    }
    return stats;
}

static int end_callback(void *channel, int type, void *data1, void *data2) {
    (void)channel;
    (void)type;
    (void)data1;
    (void)data2;
    callback_hits++;
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) {
        printf("usage: %s <libfmodex.dylib> <gamedata/data/audio>\n", argv[0]);
        return 2;
    }
    asset_root = argv[2];

    void *lib = dlopen(argv[1], RTLD_LAZY);
    if (lib == NULL) {
        printf("dlopen failed: %s\n", dlerror());
        return 2;
    }
#define BIND(n) *(void **)(&n) = dlsym(lib, "FMOD_" #n)
    BIND(System_Create);
    BIND(System_Init);
    BIND(System_Update);
    BIND(System_GetChannelsPlaying);
    BIND(System_CreateStream);
    BIND(System_CreateSound);
    BIND(System_PlaySound);
    BIND(System_CreateChannelGroup);
    BIND(System_CreateReverb);
    BIND(System_SetReverbProperties);
    BIND(Channel_SetVolume);
    BIND(Channel_SetPan);
    BIND(Channel_SetFrequency);
    BIND(Channel_IsPlaying);
    BIND(Channel_SetLoopCount);
    BIND(Channel_SetChannelGroup);
    BIND(Channel_SetCallback);
    BIND(Channel_Set3DAttributes);
    BIND(Sound_GetLength);
    BIND(Sound_SetDefaults);
    BIND(ChannelGroup_SetVolume);
    BIND(ChannelGroup_SetPaused);
    BIND(Reverb_SetProperties);
    BIND(Reverb_Set3DAttributes);
    BIND(Channel_Stop);
    BIND(ChannelGroup_Stop);
    BIND(System_GetMasterChannelGroup);
#undef BIND

    System_Create(&system_handle);
    System_Init(system_handle, 32, 0, NULL);

    const char *theme0 = "music_ambience/#sp#/drones/menu_theme0.ogg";
    const char *theme1 = "music_ambience/#sp#/drones/menu_theme1.ogg";
    const char *cave = "music_ambience/ambience/ambience_cave.ogg";
    const char *footstep = "fx/character/softwet/footstep_softwet1.wav";

    /* 1. multi-layer: three streams must sum, not replace each other. */
    {
        void *channel = NULL;
        play_stream(theme0, 0.5f, 0.0f, &channel);
        pump(1200);
        Stats one = measure(getenv("SDL_DISKAUDIOFILE"));
        play_stream(theme1, 0.5f, -1.0f, NULL);
        play_stream(cave, 0.5f, 1.0f, NULL);
        pump(1200);
        int playing = 0;
        System_GetChannelsPlaying(system_handle, &playing);
        Stats three = measure(getenv("SDL_DISKAUDIOFILE"));
        CHECK(playing >= 3, "three streams play simultaneously (playing=%d)", playing);
        CHECK(three.rms_l > one.rms_l * 1.2, "layers sum instead of replacing (rms %.0f -> %.0f)",
              one.rms_l, three.rms_l);
    }

    /* 2. panning: hard left must silence the right channel. */
    stop_all();
    {
        void *channel = NULL;
        void *sound = NULL;
        System_CreateStream(system_handle, path(theme0), 0x80, NULL, &sound);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetVolume(channel, 0.6f);
        Channel_SetPan(channel, -1.0f);
        pump(1200);
        Stats stats = measure(getenv("SDL_DISKAUDIOFILE"));
        CHECK(stats.rms_l > 50.0 && stats.rms_r < stats.rms_l * 0.05,
              "pan -1 puts signal left (l=%.0f r=%.0f)", stats.rms_l, stats.rms_r);
    }

    /* 3. bus volume: muting the group silences its channels. */
    stop_all();
    {
        void *group = NULL;
        System_CreateChannelGroup(system_handle, "Effect", &group);
        void *sound = NULL, *channel = NULL;
        System_CreateStream(system_handle, path(cave), 0x80, NULL, &sound);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetChannelGroup(channel, group);
        Channel_SetVolume(channel, 0.8f);
        pump(800);
        double with_bus = measure(getenv("SDL_DISKAUDIOFILE")).rms_l;
        ChannelGroup_SetVolume(group, 0.0f);
        pump(800);
        double muted = measure(getenv("SDL_DISKAUDIOFILE")).rms_l;
        CHECK(with_bus > 50.0 && muted < with_bus * 0.05, "group volume is a real bus (%.0f -> %.0f)",
              with_bus, muted);
        ChannelGroup_SetPaused(group, 1);
        ChannelGroup_SetVolume(group, 1.0f);
        pump(600);
        double paused = measure(getenv("SDL_DISKAUDIOFILE")).rms_l;
        CHECK(paused < 50.0, "group pause silences the bus (%.0f)", paused);
        ChannelGroup_SetPaused(group, 0);
    }

    /* 4. pitch: half frequency must take about twice as long. */
    stop_all();
    {
        void *sound = NULL, *channel = NULL;
        uint32_t length_ms = 0;
        System_CreateSound(system_handle, path(footstep), 0x40, NULL, &sound);
        Sound_GetLength(sound, &length_ms, 1);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetFrequency(channel, 22050.0f);
        int32_t playing = 1;
        int waited = 0;
        while (playing && waited < 8000) {
            pump(50);
            waited += 50;
            Channel_IsPlaying(channel, &playing);
        }
        CHECK(waited > (int)(length_ms * 1.5), "half frequency stretches %.0f ms to ~%d ms",
              (double)length_ms, waited);
    }

    /* 5. loop count: a looping one-shot must keep playing past its length. */
    stop_all();
    {
        void *sound = NULL, *channel = NULL;
        uint32_t length_ms = 0;
        System_CreateSound(system_handle, path(footstep), 0x42, NULL, &sound);
        Sound_GetLength(sound, &length_ms, 1);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetLoopCount(channel, -1);
        pump((int)length_ms + 1200);
        int32_t playing = 0;
        Channel_IsPlaying(channel, &playing);
        CHECK(playing != 0, "looped sound still playing after %.0f ms", (double)length_ms);
        Channel_Stop(channel);
    }

    /* 6. end callback: fires for a one-shot, from the update thread. */
    stop_all();
    {
        void *sound = NULL, *channel = NULL;
        uint32_t length_ms = 0;
        callback_hits = 0;
        System_CreateSound(system_handle, path(footstep), 0x40, NULL, &sound);
        Sound_GetLength(sound, &length_ms, 1);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetCallback(channel, (void *)end_callback);
        pump((int)length_ms + 800);
        CHECK(callback_hits >= 1, "end callback fired (%d hits)", callback_hits);
    }

    /* 7. NaN hardening: garbage from the game must not mute the mix. */
    stop_all();
    {
        void *sound = NULL, *channel = NULL;
        V nan_vector = {NAN, NAN, NAN};
        System_CreateStream(system_handle, path(theme1), 0x80, NULL, &sound);
        Sound_SetDefaults(sound, NAN, NAN, NAN, 128);
        System_PlaySound(system_handle, -1, sound, 0, &channel);
        Channel_SetVolume(channel, NAN);
        Channel_SetPan(channel, NAN);
        Channel_SetFrequency(channel, NAN);
        Channel_Set3DAttributes(channel, &nan_vector, &nan_vector);
        Channel_SetVolume(channel, 0.7f); /* the game keeps updating volume every frame */
        pump(1500);
        Stats stats = measure(getenv("SDL_DISKAUDIOFILE"));
        CHECK(stats.peak > 50.0, "NaN parameters cannot mute the mix (peak %.0f)", stats.peak);
    }

    /* 8. reverb with a hostile preset must stay finite and not kill the dry mix. */
    stop_all();
    {
        void *reverb = NULL;
        float hostile[20];
        memset(hostile, 0xff, sizeof(hostile)); /* NaNs everywhere */
        System_CreateReverb(system_handle, &reverb);
        Reverb_SetProperties(reverb, hostile);
        V origin = {0.0f, 0.0f, 0.0f};
        Reverb_Set3DAttributes(reverb, &origin, 0.0f, 10000.0f);
        System_SetReverbProperties(system_handle, hostile);
        void *channel = NULL;
        play_stream(cave, 0.6f, 0.0f, &channel);
        pump(1500);
        Stats stats = measure(getenv("SDL_DISKAUDIOFILE"));
        CHECK(stats.peak > 50.0 && stats.peak <= 32767.0,
              "hostile reverb preset keeps output finite (peak %.0f)", stats.peak);
    }

    /* 9. the exact zone preset that used to make the reverb run away. */
    stop_all();
    {
        void *reverb = NULL;
        ReverbProps preset;
        memset(&preset, 0, sizeof(preset));
        preset.env_diffusion = 1000.0f;
        preset.room = -350;
        preset.decay_time = 16.0f;
        preset.decay_hf_ratio = 0.35f;
        preset.decay_lf_ratio = 1.0f;
        preset.reflections = -1000;
        preset.reflections_delay = 0.02f;
        preset.reverb = 100;
        preset.reverb_delay = 0.04f;
        preset.modulation_time = 0.25f;
        preset.hf_reference = 2854.0f;
        preset.lf_reference = 250.0f;
        preset.diffusion = 80.0f; /* percent, as FMOD Ex documents it */
        preset.density = 50.0f;
        System_CreateReverb(system_handle, &reverb);
        Reverb_SetProperties(reverb, &preset);
        V origin = {0.0f, 0.0f, 0.0f};
        Reverb_Set3DAttributes(reverb, &origin, 0.0f, 10000.0f);

        void *channel = NULL;
        play_stream(cave, 0.6f, 0.0f, &channel);
        double first = 0.0, last = 0.0;
        for (int second = 0; second < 10; second++) {
            pump(1000);
            Stats window = measure(getenv("SDL_DISKAUDIOFILE"));
            if (second == 0)
                first = window.rms_l;
            last = window.rms_l;
            if (window.peak >= 32700.0)
                printf("     second %d: peak pinned at %.0f\n", second, window.peak);
        }
        CHECK(last <= first * 2.0 + 100.0,
              "16 s / diffusion 80 preset does not grow the mix (%.0f -> %.0f)", first, last);
    }

    /* 9b. game-like load: three max-diffusion zones plus a dozen 3D voices. */
    stop_all();
    {
        ReverbProps preset;
        memset(&preset, 0, sizeof(preset));
        preset.env_diffusion = 1000.0f;
        preset.room = -350;
        preset.decay_time = 16.0f;
        preset.decay_hf_ratio = 0.35f;
        preset.decay_lf_ratio = 1.0f;
        preset.reflections = -1000;
        preset.reflections_delay = 0.02f;
        preset.reverb = 100;
        preset.reverb_delay = 0.04f;
        preset.modulation_time = 0.25f;
        preset.hf_reference = 2854.0f;
        preset.lf_reference = 250.0f;
        preset.diffusion = 80.0f;
        preset.density = 50.0f;

        for (int slot = 0; slot < 3; slot++) {
            void *reverb = NULL;
            System_CreateReverb(system_handle, &reverb);
            Reverb_SetProperties(reverb, &preset);
            V where = {(float)slot * 400.0f, 0.0f, 0.0f};
            Reverb_Set3DAttributes(reverb, &where, 0.0f, 10000.0f);
        }

        for (int i = 0; i < 12; i++) {
            void *channel = NULL;
            play_stream(i % 2 ? cave : theme1, 0.35f, (float)((i % 3) - 1), &channel);
            if (channel != NULL) {
                V position = {(float)(i * 120), 0.0f, (float)((i % 4) * 80)};
                V velocity = {30.0f, 0.0f, -20.0f};
                Channel_Set3DAttributes(channel, &position, &velocity);
            }
        }

        double first = 0.0, last = 0.0;
        for (int second = 0; second < 10; second++) {
            pump(1000);
            Stats window = measure(getenv("SDL_DISKAUDIOFILE"));
            if (second == 0)
                first = window.rms_l;
            last = window.rms_l;
        }
        CHECK(last <= first * 2.0 + 100.0,
              "three zones + 12 voices stay bounded (%.0f -> %.0f)", first, last);
    }

    /* 9c. zone churn: reconfiguring reverbs while audio plays used to free delay
     * lines under the audio callback's feet. */
    stop_all();
    {
        void *reverb = NULL;
        System_CreateReverb(system_handle, &reverb);
        void *channel = NULL;
        play_stream(cave, 0.5f, 0.0f, &channel);
        for (int step = 0; step < 40; step++) {
            ReverbProps preset;
            memset(&preset, 0, sizeof(preset));
            preset.env_diffusion = 1000.0f;
            preset.room = -350;
            preset.decay_time = 1.0f + (float)(step % 16);
            preset.decay_hf_ratio = 0.35f;
            preset.decay_lf_ratio = 1.0f;
            preset.reflections = -1000;
            preset.reflections_delay = 0.02f;
            preset.reverb = 100;
            preset.reverb_delay = 0.04f;
            preset.modulation_time = 0.25f;
            preset.hf_reference = 2854.0f;
            preset.lf_reference = 250.0f;
            preset.diffusion = 80.0f;
            preset.density = 50.0f;
            Reverb_SetProperties(reverb, &preset);
            V where = {(float)(step * 10), 0.0f, 0.0f};
            Reverb_Set3DAttributes(reverb, &where, 0.0f, 10000.0f);
            pump(100);
        }
        Stats stats = measure(getenv("SDL_DISKAUDIOFILE"));
        CHECK(stats.peak > 50.0 && stats.peak < 32767.0,
              "zone churn while playing stays clean (peak %.0f)", stats.peak);
    }

    /* 9d. the reverb return has to be audible, not just stable. */
    {
        FILE *handle = fopen("fmodex-diag.log", "r");
        double best_ratio = 0.0;
        if (handle != NULL) {
            char line[2048];
            while (fgets(line, sizeof(line), handle) != NULL) {
                const char *d = strstr(line, "dry=");
                const char *w = strstr(line, "wet0=");
                if (d != NULL && w != NULL) {
                    double dry = atof(d + 4);
                    double wet = atof(w + 5);
                    if (dry > 0.05 && wet / dry > best_ratio)
                        best_ratio = wet / dry;
                }
            }
            fclose(handle);
        }
        CHECK(best_ratio > 0.05, "reverb return is audible (wet/dry peak %.2f)", best_ratio);
    }

    /* 10. nothing anywhere in the run may have hit the limiter ceiling. */
    {
        double worst = worst_prepeak("fmodex-diag.log");
        CHECK(worst >= 0.0 && worst < 4.0, "pre-limiter mix stayed bounded (worst=%.2f)", worst);
    }

    printf(failures == 0 ? "AUDIO SELFTEST PASSED\n" : "AUDIO SELFTEST FAILED (%d)\n", failures);
    return failures == 0 ? 0 : 1;
}
