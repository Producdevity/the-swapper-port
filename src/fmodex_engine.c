/*
 * The Swapper - FMOD Ex compatibility engine.
 *
 * The game was written against FMOD Ex 4.44 and drives it hard: ~490k calls in
 * 30 seconds, mostly 3D attributes, frequency, channel-group volumes and DSP
 * parameters. A thin translate-to-SDL_mixer shim cannot represent that (one
 * music slot, no buses, no pitch), so this file implements the parts of FMOD Ex
 * the game actually uses on top of a software mixer:
 *
 *   - per-voice decoders (stb_vorbis for .ogg streams, in-memory .wav),
 *   - N simultaneous voices, seamless looping handled by the feeder thread,
 *   - channel groups as real buses (volume / pitch / pause / mute / overrides),
 *   - FMOD Ex pitch (channel frequency / sound default frequency),
 *   - 3D: panning from listener space and doppler from relative velocity,
 *   - end-of-sound callbacks, dispatched from FMOD_System_Update,
 *   - reverb zones with a feedback delay network,
 *   - a master DSP chain (lowpass / compressor / normalize).
 *
 * Distance attenuation is deliberately NOT applied here: the game computes it
 * itself (TE.AudioSettings.GetAttenuatedVolume) and feeds it in via
 * Channel_SetVolume, so attenuating again would double it.
 *
 * Audio output goes through SDL (dlopen'd, same approach as the old shim) so
 * this file stays portable between the macOS build and the handheld port.
 */

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#undef STB_VORBIS_HEADER_ONLY

typedef int32_t FMOD_RESULT;
typedef struct FmodVector { float x, y, z; } FmodVector;
typedef struct FmodReverbProperties {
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
} FmodReverbProperties;

#define FMOD_OK 0
#define FMOD_ERR_INVALID_HANDLE 30
#define FMOD_ERR_INVALID_PARAM 31
#define FMOD_ERR_NOTREADY 56

#define FMOD_MODE_LOOP_OFF 0x00000001
#define FMOD_MODE_LOOP_NORMAL 0x00000002
#define FMOD_MODE_LOOP_BIDI 0x00000004
#define FMOD_MODE_3D 0x00000010
#define FMOD_MODE_CREATESTREAM 0x00000080

#define FMOD_TIMEUNIT_MS 0x00000001
#define FMOD_TIMEUNIT_PCM 0x00000002

#define DEVICE_RATE 44100
#define DEVICE_CHANNELS 2
#define MAX_VOICES 48
#define MAX_GROUPS 32
#define MAX_DSP 12
#define REVERB_SLOTS 3
#define RING_FRAMES 16384 /* ~370 ms of lookahead per streamed voice */
#define MAX_SOUNDS 512

#define SOUND_MAGIC 0x534e4453u
#define CHANNEL_MAGIC 0x43484e4cu
#define GROUP_MAGIC 0x4752504fu
#define DSP_MAGIC 0x44535000u
#define REVERB_MAGIC 0x52564252u

typedef struct Group Group;
typedef struct Dsp Dsp;
typedef struct Sound Sound;
typedef struct Voice Voice;

typedef enum { DSP_NONE, DSP_LOWPASS, DSP_LOWPASS_SIMPLE, DSP_COMPRESSOR, DSP_NORMALIZE } DspKind;

struct Dsp {
    uint32_t magic;
    DspKind kind;
    int active;
    int bypass;
    float param[8];
    /* state is duplicated per output channel (0 = left, 1 = right) */
    float lp_low[2], lp_band[2];
    float sp_state[2];
    float comp_env[2];
    float norm_gain[2], norm_peak[2];
};

struct Group {
    uint32_t magic;
    char name[64];
    float volume, volume_override;
    float pitch, pitch_override;
    int paused, paused_override;
    int mute, mute_override;
    Group *parent;
    Group *child[MAX_GROUPS];
    int child_count;
    Dsp *dsp[MAX_DSP];
    int dsp_count;
};

typedef enum { SRC_SILENT, SRC_WAV, SRC_OGG } SourceKind;

struct Sound {
    uint32_t magic;
    SourceKind kind;
    char path[1024];
    int streamed;
    /* decoded wav payload, shared by every voice playing this sound */
    float *pcm;      /* interleaved stereo, native rate */
    int frames;
    int rate;
    /* defaults */
    float def_freq, def_volume, def_pan;
    int def_priority;
    int mode;
    int loop_count;
    int has_loop_points;
    uint32_t loop_start, loop_end; /* in frames */
    float min_distance, max_distance;
    float doppler_level;
    float cone_inside, cone_outside_volume;
    int length_pcm;
};

struct Voice {
    uint32_t magic;
    int active;
    int id;
    Sound *sound;
    Group *group;

    double pos;         /* source frame position (feeder for ogg, mixer for wav) */
    float freq_hz;      /* requested frequency; 0 = native */
    float volume, volume_override;
    float pan, pan_override;
    int pan_explicit;
    int has_loop_points;
    uint32_t loop_start, loop_end;
    int paused, paused_override;
    int mute, mute_override;
    int priority;
    int loop_remaining;
    int finished;       /* source exhausted; drain then deactivate */
    int started;
    int is3d;
    float px, py, pz, vx, vy, vz;
    float min_distance, max_distance;
    float doppler_level, pan_level, spread;
    float send[REVERB_SLOTS];
    float lowpass_gain;
    float lowpass_l, lowpass_r;
    int (*end_callback)(void *channel, int type, void *data1, void *data2);
    void *callback_user;
    int callback_pending;

    /* streamed decoding */
    stb_vorbis *vb;
    int vb_rate;
    float *ring;      /* RING_FRAMES * 2 floats */
    _Atomic int ring_read, ring_count;
    int ring_base_hint;
    double dec_pos;   /* decoder position in frames */
    int loops_done;
    int underrun;

    /* playback state used by the mixer */
    float cur_l, cur_r, next_l, next_r;
    double phase;
};

typedef struct {
    int active;
    int configured;
    int ambient;
    uint32_t magic;
    float px, py, pz;
    float min_distance, max_distance;
    float send_default;
    FmodReverbProperties props;
    /* feedback delay network */
    float *line[4];
    int length[4];
    int write[4];
    float damp[4];
    int room_ready;
} Reverb;

typedef struct {
    int initialized;
    void *sdl;
    void *mixer_lib;
    uint32_t device;
    int opened;
    pthread_mutex_t lock;
    pthread_mutex_t decode_lock; /* guards stream decoders and ring memory */
    Group *master;
    Voice voices[MAX_VOICES];
    int next_voice_id;
    Sound *sounds[MAX_SOUNDS];
    int sound_count;
    Group *groups[MAX_GROUPS];
    int group_count;
    Dsp *dsps[MAX_DSP];
    int dsp_count;
    Reverb reverbs[REVERB_SLOTS];
    /* listener */
    FmodVector listen_pos, listen_vel, listen_forward, listen_up;
    float doppler_scale, distance_factor, rolloff_scale;
    int speaker_mode;
    /* master output state */
    float master_lowpass_l, master_lowpass_r;
    /* deck */
    int running;
    pthread_t feeder;
    int feeder_started;
    float *mix_l;
    float *mix_r;
    float *send_l[REVERB_SLOTS];
    float *send_r[REVERB_SLOTS];
    int buffer_frames;
} Engine;

static Engine engine;
static float stage_dry_peak, stage_wet_peak[REVERB_SLOTS];
static int trace_enabled;
static int nan_reported; /* bounded stage-level NaN diagnostics */
static FILE *trace_file;

/* ------------------------------------------------------------------ utils */

static void trace_note(const char *event, const char *detail) {
    if (!trace_enabled)
        return;
    if (trace_file == NULL)
        trace_file = fopen("fmodex-diag.log", "a");
    if (trace_file == NULL)
        return;
    if (event != NULL && detail != NULL)
        fprintf(trace_file, "%s\t%s\n", event, detail);
    else if (event != NULL)
        fprintf(trace_file, "%s\n", event);
    fflush(trace_file);
}

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static int finitef(float v) { return isfinite((double)v) != 0; }

/* NaN reaching the mix bus silently mutes everything downstream (int16
 * conversion of NaN is 0), so reject non-finite values at every entry point. */
static float sane(float value, float fallback) { return finitef(value) ? value : fallback; }

static float sane_clamp(float value, float fallback, float lo, float hi) {
    return clampf(sane(value, fallback), lo, hi);
}

/* FMOD Ex reverb presets arrive as a big struct of mixed ints and floats; a
 * single bad field turns the feedback network into a NaN generator. */
static void reverb_sanitize(FmodReverbProperties *props) {
    props->env_diffusion = sane_clamp(props->env_diffusion, 1000.0f, 0.0f, 1000.0f);
    props->room = (int32_t)sane_clamp((float)props->room, -1000.0f, -10000.0f, 0.0f);
    props->room_hf = (int32_t)sane_clamp((float)props->room_hf, -100.0f, -10000.0f, 0.0f);
    props->room_lf = (int32_t)sane_clamp((float)props->room_lf, 0.0f, -10000.0f, 0.0f);
    props->decay_time = sane_clamp(props->decay_time, 1.5f, 0.1f, 20.0f);
    props->decay_hf_ratio = sane_clamp(props->decay_hf_ratio, 0.8f, 0.05f, 2.0f);
    props->decay_lf_ratio = sane_clamp(props->decay_lf_ratio, 1.0f, 0.05f, 4.0f);
    props->reflections = (int32_t)sane_clamp((float)props->reflections, -1000.0f, -10000.0f, 1000.0f);
    props->reflections_delay = sane_clamp(props->reflections_delay, 0.02f, 0.0f, 0.3f);
    props->reverb = (int32_t)sane_clamp((float)props->reverb, -1000.0f, -10000.0f, 2000.0f);
    props->reverb_delay = sane_clamp(props->reverb_delay, 0.04f, 0.0f, 0.3f);
    props->modulation_time = sane_clamp(props->modulation_time, 0.25f, 0.01f, 10.0f);
    props->modulation_depth = sane_clamp(props->modulation_depth, 0.0f, 0.0f, 100.0f);
    props->hf_reference = sane_clamp(props->hf_reference, 5000.0f, 200.0f, 20000.0f);
    props->lf_reference = sane_clamp(props->lf_reference, 250.0f, 20.0f, 1000.0f);
    /* FMOD Ex documents these as percentages (0..100), not 0..1. */
    props->diffusion = sane_clamp(props->diffusion, 100.0f, 0.0f, 100.0f);
    props->density = sane_clamp(props->density, 100.0f, 0.0f, 100.0f);
}

static uint32_t make_handle(void) {
    static uint32_t counter = 0x1000;
    return ++counter;
}

/* ------------------------------------------------------------------- SDL */

typedef struct SDL_AudioSpec {
    int freq;
    uint16_t format;
    uint8_t channels;
    uint8_t silence;
    uint16_t samples;
    uint16_t padding;
    uint32_t size;
    void (*callback)(void *userdata, uint8_t *stream, int len);
    void *userdata;
} SDL_AudioSpec;

typedef uint32_t (*SDL_InitSubSystemFn)(uint32_t);
static SDL_InitSubSystemFn p_SDL_InitSubSystem;
typedef uint32_t (*SDL_OpenAudioDeviceFn)(const char *, int, const SDL_AudioSpec *, SDL_AudioSpec *,
                                          int);
typedef void (*SDL_CloseAudioDeviceFn)(uint32_t);
typedef void (*SDL_PauseAudioDeviceFn)(uint32_t, int);
typedef void (*SDL_LockAudioDeviceFn)(uint32_t);
typedef void (*SDL_UnlockAudioDeviceFn)(uint32_t);
typedef const char *(*SDL_GetErrorFn)(void);
typedef void (*SDL_DelayFn)(uint32_t);
typedef int (*SDL_GetNumAudioDevicesFn)(int);
typedef const char *(*SDL_GetAudioDeviceNameFn)(int, int);

static SDL_OpenAudioDeviceFn p_SDL_OpenAudioDevice;
static SDL_CloseAudioDeviceFn p_SDL_CloseAudioDevice;
static SDL_PauseAudioDeviceFn p_SDL_PauseAudioDevice;
static SDL_LockAudioDeviceFn p_SDL_LockAudioDevice;
static SDL_UnlockAudioDeviceFn p_SDL_UnlockAudioDevice;
static SDL_GetErrorFn p_SDL_GetError;
static SDL_DelayFn p_SDL_Delay;

static void mixer_callback(void *userdata, uint8_t *stream, int len);

/* The game itself loads SDL2 for video, so the audio symbols are usually
 * already resolvable in the global namespace. Prefer those over opening a
 * second copy, then fall back to Homebrew paths and finally bare names. */
static void *sdl_sym(const char *name) {
    void *symbol = dlsym(RTLD_DEFAULT, name);
    if (symbol != NULL)
        return symbol;
    if (engine.sdl != NULL)
        return dlsym(engine.sdl, name);
    return NULL;
}

static void *dl_first(const char *const *names) {
    for (int i = 0; names[i] != NULL; i++) {
        void *library = dlopen(names[i], RTLD_LAZY | RTLD_GLOBAL);
        if (library != NULL)
            return library;
    }
    return NULL;
}

static int open_device(void) {
    if (engine.sdl == NULL) {
        const char *override = getenv("SWAPPER_SDL2_LIB");
        if (override != NULL && override[0] != '\0')
            engine.sdl = dlopen(override, RTLD_LAZY | RTLD_GLOBAL);
        if (engine.sdl == NULL) {
#ifdef __APPLE__
            static const char *const names[] = {"/opt/homebrew/lib/libSDL2-2.0.0.dylib",
                                               "/usr/local/lib/libSDL2-2.0.0.dylib",
                                               "libSDL2-2.0.0.dylib", "libSDL2.dylib", NULL};
#else
            static const char *const names[] = {"libSDL2-2.0.0.so.0", "libSDL2-2.0.so",
                                                "libSDL2.so", NULL};
#endif
            engine.sdl = dl_first(names);
        }
    }
    p_SDL_InitSubSystem = (SDL_InitSubSystemFn)sdl_sym("SDL_InitSubSystem");
    p_SDL_OpenAudioDevice = (SDL_OpenAudioDeviceFn)sdl_sym("SDL_OpenAudioDevice");
    p_SDL_CloseAudioDevice = (SDL_CloseAudioDeviceFn)sdl_sym("SDL_CloseAudioDevice");
    p_SDL_PauseAudioDevice = (SDL_PauseAudioDeviceFn)sdl_sym("SDL_PauseAudioDevice");
    p_SDL_LockAudioDevice = (SDL_LockAudioDeviceFn)sdl_sym("SDL_LockAudioDevice");
    p_SDL_UnlockAudioDevice = (SDL_UnlockAudioDeviceFn)sdl_sym("SDL_UnlockAudioDevice");
    p_SDL_GetError = (SDL_GetErrorFn)sdl_sym("SDL_GetError");
    p_SDL_Delay = (SDL_DelayFn)sdl_sym("SDL_Delay");

    if (p_SDL_OpenAudioDevice == NULL) {
        trace_note("SDL_MISSING", "could not load SDL2");
        return 0;
    }

    if (p_SDL_OpenAudioDevice == NULL) {
        trace_note("SDL_MISSING", "no SDL_OpenAudioDevice");
        return 0;
    }

    if (p_SDL_InitSubSystem != NULL)
        p_SDL_InitSubSystem(0x00000010u); /* SDL_INIT_AUDIO */

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq = DEVICE_RATE;
    want.format = 0x8010; /* AUDIO_S16LSB */
    want.channels = DEVICE_CHANNELS;
    want.samples = 1024;
    want.callback = mixer_callback;
    want.userdata = NULL;

    engine.device = p_SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (engine.device == 0) {
        if (p_SDL_GetError != NULL)
            trace_note("SDL_AUDIO_FAILED", p_SDL_GetError());
        return 0;
    }
    engine.buffer_frames = have.samples > 0 ? have.samples : 1024;
    engine.opened = 1;
    if (p_SDL_PauseAudioDevice != NULL)
        p_SDL_PauseAudioDevice(engine.device, 0);
    trace_note("SDL_AUDIO_OPEN", "44100 S16 stereo");
    return 1;
}

/* --------------------------------------------------------------- decoding */

typedef struct {
    uint16_t format;
    uint16_t channels;
    uint32_t rate;
    uint16_t bits;
    const uint8_t *data;
    uint32_t data_size;
    uint32_t loop_start;
    uint32_t loop_end;
    int has_loop;
} WavInfo;

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static int wav_parse(const uint8_t *bytes, size_t size, WavInfo *info) {
    if (size < 12 || memcmp(bytes, "RIFF", 4) != 0 || memcmp(bytes + 8, "WAVE", 4) != 0)
        return 0;

    memset(info, 0, sizeof(*info));
    size_t offset = 12;
    while (offset + 8 <= size) {
        const uint8_t *chunk = bytes + offset;
        uint32_t chunk_size = rd32(chunk + 4);
        size_t body = offset + 8;
        if (body + chunk_size > size)
            chunk_size = (uint32_t)(size - body);

        if (memcmp(chunk, "fmt ", 4) == 0 && chunk_size >= 16) {
            info->format = rd16(bytes + body);
            info->channels = rd16(bytes + body + 2);
            info->rate = rd32(bytes + body + 4);
            info->bits = rd16(bytes + body + 14);
        } else if (memcmp(chunk, "data", 4) == 0) {
            info->data = bytes + body;
            info->data_size = chunk_size;
        } else if (memcmp(chunk, "smpl", 4) == 0 && chunk_size >= 60) {
            /* smpl: manufacturer, product, sample period, unity note, pitch
             * fraction, smpte format, smpte offset, num loops, sampler data */
            uint32_t loops = rd32(bytes + body + 28);
            if (loops > 0 && chunk_size >= 60) {
                const uint8_t *loop = bytes + body + 36;
                info->loop_start = rd32(loop + 8);
                info->loop_end = rd32(loop + 12);
                info->has_loop = info->loop_end > info->loop_start;
            }
        } else if (memcmp(chunk, "cue ", 4) == 0) {
            /* not needed */
        }

        offset = body + chunk_size + (chunk_size & 1u);
    }

    return info->data != NULL && info->rate > 0 && info->channels > 0;
}

static float *wav_decode(const uint8_t *bytes, size_t size, int *out_frames, int *out_rate,
                         uint32_t *loop_start, uint32_t *loop_end, int *has_loop) {
    WavInfo info;
    if (!wav_parse(bytes, size, &info))
        return NULL;

    int channels = info.channels;
    int bytes_per_sample = info.bits / 8;
    if (bytes_per_sample <= 0)
        return NULL;

    int frames = (int)(info.data_size / (size_t)(bytes_per_sample * channels));
    if (frames <= 0)
        return NULL;

    float *out = calloc((size_t)frames * 2, sizeof(float));
    if (out == NULL)
        return NULL;

    for (int i = 0; i < frames; i++) {
        float left = 0.0f, right = 0.0f;
        for (int c = 0; c < channels && c < 2; c++) {
            const uint8_t *sample = info.data + (size_t)(i * channels + c) * bytes_per_sample;
            float value = 0.0f;
            if (info.format == 3 && info.bits == 32) {
                float raw;
                memcpy(&raw, sample, sizeof(raw));
                value = raw;
            } else if (info.bits == 16) {
                value = (float)(int16_t)rd16(sample) / 32768.0f;
            } else if (info.bits == 8) {
                value = ((float)sample[0] - 128.0f) / 128.0f;
            } else if (info.bits == 24) {
                int32_t raw = (int32_t)((uint32_t)sample[0] << 8 | (uint32_t)sample[1] << 16 |
                                        (uint32_t)sample[2] << 24) >> 8;
                value = (float)raw / 8388608.0f;
            } else if (info.bits == 32) {
                value = (float)(int32_t)rd32(sample) / 2147483648.0f;
            }
            if (c == 0)
                left = value;
            else
                right = value;
        }
        if (channels == 1)
            right = left;
        out[i * 2] = left;
        out[i * 2 + 1] = right;
    }

    *out_frames = frames;
    *out_rate = (int)info.rate;
    if (has_loop != NULL)
        *has_loop = info.has_loop;
    if (loop_start != NULL)
        *loop_start = info.loop_start;
    if (loop_end != NULL)
        *loop_end = info.loop_end > (uint32_t)frames ? (uint32_t)frames : info.loop_end;
    return out;
}

static uint8_t *read_file(const char *path, size_t *size_out) {
    FILE *file = fopen(path, "rb");
    if (file == NULL)
        return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size <= 0) {
        fclose(file);
        return NULL;
    }
    uint8_t *bytes = malloc((size_t)size);
    if (bytes == NULL) {
        fclose(file);
        return NULL;
    }
    if (fread(bytes, 1, (size_t)size, file) != (size_t)size) {
        free(bytes);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size_out = (size_t)size;
    return bytes;
}

/* --------------------------------------------------------------- reverb */

static void reverb_reset(Reverb *reverb) {
    for (int i = 0; i < 4; i++) {
        if (reverb->line[i] != NULL)
            memset(reverb->line[i], 0, sizeof(float) * (size_t)reverb->length[i]);
        reverb->write[i] = 0;
        reverb->damp[i] = 0.0f;
    }
}

static void reverb_build(Reverb *reverb) {
    /* Scale a fixed prime-ish delay set by the zone's decay time so a big
     * corridor sounds bigger than a small room. */
    float decay = clampf(reverb->props.decay_time, 0.2f, 20.0f);
    float scale = 0.55f + decay * 0.18f;
    int base[4] = {557, 827, 1181, 1523};
    for (int i = 0; i < 4; i++) {
        int length = (int)(base[i] * scale);
        if (length < 64)
            length = 64;
        if (length > 48000)
            length = 48000;
        if (reverb->line[i] != NULL && reverb->length[i] == length)
            continue;
        free(reverb->line[i]);
        reverb->line[i] = calloc((size_t)length, sizeof(float));
        reverb->length[i] = length;
        reverb->write[i] = 0;
    }

    if (reverb->props.hf_reference <= 0.0f)
        reverb->props.hf_reference = 5000.0f;
    if (reverb->props.hf_reference > (float)DEVICE_RATE * 0.45f)
        reverb->props.hf_reference = (float)DEVICE_RATE * 0.45f;
    if (reverb->props.hf_reference < 200.0f)
        reverb->props.hf_reference = 200.0f;
    reverb->room_ready = 1;
}

static void reverb_process(Reverb *reverb, float in_l, float in_r, float *out_l, float *out_r) {
    *out_l = 0.0f;
    *out_r = 0.0f;
    if (!reverb->active || !reverb->room_ready)
        return;

    float decay = clampf(reverb->props.decay_time, 0.1f, 20.0f);
    float hf_ratio = clampf(reverb->props.decay_hf_ratio, 0.05f, 2.0f);
    float diffusion = clampf(reverb->props.diffusion / 100.0f, 0.0f, 1.0f);
    float density = clampf(reverb->props.density / 100.0f, 0.0f, 1.0f);
    float damping = clampf(1.0f - hf_ratio * 0.85f, 0.02f, 0.94f);

    float delayed[4];
    for (int i = 0; i < 4; i++) {
        delayed[i] = reverb->line[i][reverb->write[i]];
        reverb->damp[i] = delayed[i] * (1.0f - damping) + reverb->damp[i] * damping;
    }

    /* Householder-style orthogonal mix (Hadamard / 2). Orthogonal mixing keeps the
     * spectral radius at 1, so the loop gain is bounded by the per-line decay
     * gain alone. The previous version summed neighbours at 0.5 each, which with
     * a 16 s decay pushed the loop gain above 1 and made the reverb run away. */
    float m0 = 0.5f * (reverb->damp[0] + reverb->damp[1] + reverb->damp[2] + reverb->damp[3]);
    float m1 = 0.5f * (reverb->damp[0] - reverb->damp[1] + reverb->damp[2] - reverb->damp[3]);
    float m2 = 0.5f * (reverb->damp[0] + reverb->damp[1] - reverb->damp[2] - reverb->damp[3]);
    float m3 = 0.5f * (reverb->damp[0] - reverb->damp[1] - reverb->damp[2] + reverb->damp[3]);
    float mixed[4] = {m0, m1, m2, m3};

    float injection = 0.3f + 0.7f * diffusion;
    float gain_scale = 0.98f; /* margin: the loop must decay even at maximum decay time */
    float input[4] = {in_l * 0.5f, in_r * 0.5f, in_l * 0.5f, in_r * 0.5f};
    for (int i = 0; i < 4; i++) {
        float g = powf(10.0f, -3.0f * (float)reverb->length[i] / (decay * (float)DEVICE_RATE));
        g = clampf(g, 0.0f, 0.985f) * gain_scale;
        /* saturating the feedback path makes residual instability impossible */
        float written = tanhf(input[i] * injection + g * mixed[i]);
        reverb->line[i][reverb->write[i]] = written;
        reverb->write[i] = (reverb->write[i] + 1) % reverb->length[i];
    }

    float wet_gain = 0.45f + 0.55f * density;
    float l = (delayed[0] + delayed[2]) * 0.5f * wet_gain;
    float r = (delayed[1] + delayed[3]) * 0.5f * wet_gain;

    /* Watchdog: a preset must never be able to drive the master. */
    float magnitude = fmaxf(fabsf(l), fabsf(r));
    if (!finitef(l) || !finitef(r)) {
        reverb_reset(reverb);
        *out_l = *out_r = 0.0f;
        return;
    }
    if (magnitude > 4.0f) {
        float scale = 4.0f / magnitude;
        l *= scale;
        r *= scale;
    }

    *out_l = l;
    *out_r = r;
}

/* ------------------------------------------------------------------- DSP */

static float dsp_lowpass_ch(Dsp *dsp, int ch, float input) {
    float cutoff = clampf(dsp->param[0] > 0.0f ? dsp->param[0] : 22000.0f, 20.0f,
                          (float)DEVICE_RATE * 0.49f);
    float resonance = clampf(dsp->param[1] > 0.0f ? dsp->param[1] : 1.0f, 0.5f, 8.0f);
    float f = 2.0f * sinf(3.14159265f * cutoff / (float)DEVICE_RATE);
    float q = 1.0f / resonance;
    dsp->lp_low[ch] += f * dsp->lp_band[ch];
    float high = input - dsp->lp_low[ch] - q * dsp->lp_band[ch];
    dsp->lp_band[ch] += f * high;
    return dsp->lp_low[ch];
}

static float dsp_lowpass_simple_ch(Dsp *dsp, int ch, float input) {
    float cutoff = clampf(dsp->param[0] > 0.0f ? dsp->param[0] : 22000.0f, 20.0f,
                          (float)DEVICE_RATE * 0.49f);
    float coeff = 1.0f - expf(-2.0f * 3.14159265f * cutoff / (float)DEVICE_RATE);
    dsp->sp_state[ch] += coeff * (input - dsp->sp_state[ch]);
    return dsp->sp_state[ch];
}

static float dsp_compressor_ch(Dsp *dsp, int ch, float input) {
    float threshold = dsp->param[0] != 0.0f ? dsp->param[0] : -20000.0f; /* millibels */
    float attack_ms = dsp->param[1] > 0.0f ? dsp->param[1] : 50.0f;
    float release_ms = dsp->param[2] > 0.0f ? dsp->param[2] : 50.0f;
    float makeup_db = dsp->param[3];

    float threshold_lin = powf(10.0f, threshold / 2000.0f);
    float level = fabsf(input);
    float coeff = level > dsp->comp_env[ch]
                      ? 1.0f - expf(-1.0f / (attack_ms * 0.001f * (float)DEVICE_RATE))
                      : 1.0f - expf(-1.0f / (release_ms * 0.001f * (float)DEVICE_RATE));
    dsp->comp_env[ch] += coeff * (level - dsp->comp_env[ch]);

    float gain = 1.0f;
    if (dsp->comp_env[ch] > threshold_lin && dsp->comp_env[ch] > 0.0f)
        gain = threshold_lin / dsp->comp_env[ch];
    return input * gain * powf(10.0f, makeup_db / 20.0f);
}

static float dsp_normalize_ch(Dsp *dsp, int ch, float input) {
    float threshold = dsp->param[1] > 0.0f ? dsp->param[1] : 0.1f;
    float max_amp = dsp->param[2] > 0.0f ? dsp->param[2] : 20.0f;
    float level = fabsf(input);
    if (level > dsp->norm_peak[ch])
        dsp->norm_peak[ch] = level;
    else
        dsp->norm_peak[ch] *= 0.99995f;
    float target = dsp->norm_peak[ch] > threshold
                       ? clampf(threshold / dsp->norm_peak[ch], 1.0f / max_amp, 1.0f)
                       : 1.0f;
    dsp->norm_gain[ch] += (target - dsp->norm_gain[ch]) * 0.0005f;
    return input * dsp->norm_gain[ch];
}

static float dsp_run_ch(Dsp *dsp, int ch, float input) {
    if (!dsp->active || dsp->bypass)
        return input;
    switch (dsp->kind) {
    case DSP_LOWPASS:
        return dsp_lowpass_ch(dsp, ch, input);
    case DSP_LOWPASS_SIMPLE:
        return dsp_lowpass_simple_ch(dsp, ch, input);
    case DSP_COMPRESSOR:
        return dsp_compressor_ch(dsp, ch, input);
    case DSP_NORMALIZE:
        return dsp_normalize_ch(dsp, ch, input);
    default:
        return input;
    }
}

static float group_gain(const Group *group) {
    float gain = 1.0f;
    for (const Group *g = group; g != NULL; g = g->parent) {
        gain *= g->volume_override >= 0.0f ? g->volume_override : g->volume;
        if (g->mute_override >= 0 ? g->mute_override : g->mute)
            gain = 0.0f;
    }
    return gain;
}

static float group_pitch(const Group *group) {
    float pitch = 1.0f;
    for (const Group *g = group; g != NULL; g = g->parent) {
        pitch *= g->pitch_override > 0.0f ? g->pitch_override : g->pitch;
    }
    return pitch;
}

static int group_paused(const Group *group) {
    for (const Group *g = group; g != NULL; g = g->parent) {
        int paused = g->paused_override >= 0 ? g->paused_override : g->paused;
        if (paused)
            return 1;
    }
    return 0;
}

static void dsp_chain_stereo(Group *group, float *l, float *r) {
    for (Group *g = group; g != NULL; g = g->parent) {
        for (int i = 0; i < g->dsp_count; i++) {
            *l = dsp_run_ch(g->dsp[i], 0, *l);
            *r = dsp_run_ch(g->dsp[i], 1, *r);
        }
    }
}

/* ---------------------------------------------------------------- voices */

static Sound *as_sound(const void *handle) {
    Sound *sound = (Sound *)handle;
    if (sound != NULL && sound->magic == SOUND_MAGIC)
        return sound;
    return NULL;
}

static Voice *as_voice(const void *handle) {
    Voice *voice = (Voice *)handle;
    if (voice != NULL && voice->magic == CHANNEL_MAGIC)
        return voice;
    return NULL;
}

static Group *as_group(const void *handle) {
    Group *group = (Group *)handle;
    if (group != NULL && group->magic == GROUP_MAGIC)
        return group;
    return NULL;
}

static Dsp *as_dsp(const void *handle) {
    Dsp *dsp = (Dsp *)handle;
    if (dsp != NULL && dsp->magic == DSP_MAGIC)
        return dsp;
    return NULL;
}

static void lock_audio(void) {
    if (engine.opened && p_SDL_LockAudioDevice != NULL)
        p_SDL_LockAudioDevice(engine.device);
    else
        pthread_mutex_lock(&engine.lock);
}

static void unlock_audio(void) {
    if (engine.opened && p_SDL_UnlockAudioDevice != NULL)
        p_SDL_UnlockAudioDevice(engine.device);
    else
        pthread_mutex_unlock(&engine.lock);
}

static float voice_base_rate(const Voice *voice) {
    if (voice->sound != NULL && voice->sound->rate > 0)
        return (float)voice->sound->rate;
    return (float)DEVICE_RATE;
}

static float voice_frequency(const Voice *voice) {
    if (voice->freq_hz > 0.0f)
        return voice->freq_hz;
    return voice_base_rate(voice);
}

static void voice_close_stream_locked(Voice *voice) {
    pthread_mutex_lock(&engine.decode_lock);
    if (voice->vb != NULL) {
        stb_vorbis_close(voice->vb);
        voice->vb = NULL;
    }
    free(voice->ring);
    voice->ring = NULL;
    atomic_store(&voice->ring_read, 0);
    atomic_store(&voice->ring_count, 0);
    pthread_mutex_unlock(&engine.decode_lock);
}

static void voice_close_stream(Voice *voice) { voice_close_stream_locked(voice); }

static void feeder_step(Voice *voice);

static int voice_open_stream(Voice *voice) {
    if (voice->sound == NULL || voice->sound->kind != SRC_OGG)
        return 0;
    int error = 0;
    voice->vb = stb_vorbis_open_filename(voice->sound->path, &error, NULL);
    if (voice->vb == NULL) {
        trace_note("OGG_OPEN_FAILED", voice->sound->path);
        voice->finished = 1;
        return 0;
    }
    stb_vorbis_info info = stb_vorbis_get_info(voice->vb);
    voice->vb_rate = (int)info.sample_rate;
    if (voice->ring == NULL)
        voice->ring = malloc(sizeof(float) * 2 * RING_FRAMES);
    atomic_store(&voice->ring_read, 0);
    atomic_store(&voice->ring_count, 0);
    voice->loops_done = 0;
    voice->dec_pos = 0.0;
    if (voice->ring != NULL) {
        pthread_mutex_lock(&engine.decode_lock);
        feeder_step(voice); /* prefill: no leading silence, no first-block underrun */
        pthread_mutex_unlock(&engine.decode_lock);
    }
    return voice->ring != NULL;
}

static int voice_seek(Voice *voice, double frame) {
    if (voice->sound == NULL)
        return 0;
    if (voice->sound->kind == SRC_WAV) {
        if (frame < 0)
            frame = 0;
        if (frame > voice->sound->frames)
            frame = voice->sound->frames;
        voice->pos = frame;
        voice->phase = 0.0;
        voice->cur_l = voice->cur_r = voice->next_l = voice->next_r = 0.0f;
        voice->finished = 0;
        return 1;
    }
    if (voice->vb == NULL && !voice_open_stream(voice))
        return 0;
    if (frame < 0)
        frame = 0;
    pthread_mutex_lock(&engine.decode_lock);
    stb_vorbis_seek_frame(voice->vb, (unsigned int)frame);
    atomic_store(&voice->ring_read, 0);
    atomic_store(&voice->ring_count, 0);
    pthread_mutex_unlock(&engine.decode_lock);
    voice->phase = 0.0;
    voice->cur_l = voice->cur_r = voice->next_l = voice->next_r = 0.0f;
    voice->dec_pos = frame;
    voice->finished = 0;
    return 1;
}

static int voice_loop_start(const Voice *voice) {
    if (voice->has_loop_points)
        return (int)voice->loop_start;
    if (voice->sound != NULL && voice->sound->has_loop_points)
        return (int)voice->sound->loop_start;
    return 0;
}

static int voice_loop_end(const Voice *voice) {
    if (voice->has_loop_points && voice->loop_end > 0)
        return (int)voice->loop_end;
    if (voice->sound != NULL && voice->sound->has_loop_points && voice->sound->loop_end > 0)
        return (int)voice->sound->loop_end;
    if (voice->sound != NULL && voice->sound->kind == SRC_WAV)
        return voice->sound->frames;
    /* Never ask the live decoder for its length: that seeks the file and wrecks
     * the playback position. The length was measured once when the sound was
     * created. */
    if (voice->sound != NULL && voice->sound->length_pcm > 0)
        return voice->sound->length_pcm;
    return 0;
}

/* loop_remaining: -1 = forever, 0 = no loop, n > 0 = n loops left after this one */
static int voice_wants_loop(const Voice *voice) {
    return voice->loop_remaining != 0;
}

static void voice_loop_advanced(Voice *voice) {
    if (voice->loop_remaining > 0)
        voice->loop_remaining--;
}

/* ---------------------------------------------------------- feeder thread */

static void feeder_seek_loop(Voice *voice) {
    int start = voice_loop_start(voice);
    if (trace_enabled) {
        char detail[512];
        snprintf(detail, sizeof(detail), "%s	loop_start=%d	loop_end=%d	dec_pos=%.0f	left=%d",
                 voice->sound ? voice->sound->path : "?", start, voice_loop_end(voice),
                 voice->dec_pos, voice->loop_remaining);
        trace_note("FEEDER_LOOP", detail);
    }
    if (voice->vb != NULL)
        stb_vorbis_seek_frame(voice->vb, (unsigned int)start);
    voice->dec_pos = (double)start;
}

static void feeder_step(Voice *voice) {
    if (voice->vb == NULL || voice->finished)
        return;

    int count = atomic_load_explicit(&voice->ring_count, memory_order_acquire);
    while (count < RING_FRAMES - 1024) {
        if (!voice_wants_loop(voice)) {
            /* straight decode to the end */
        }
        float buffer[2048];
        int want = RING_FRAMES - 1024 - count;
        if (want > 1024)
            want = 1024;
        int got = stb_vorbis_get_samples_float_interleaved(voice->vb, 2, buffer, want * 2);
        if (got <= 0) {
            if (trace_enabled) {
                char detail[512];
                snprintf(detail, sizeof(detail), "%s	dec_pos=%.0f	wants_loop=%d	left=%d",
                         voice->sound ? voice->sound->path : "?", voice->dec_pos,
                         voice_wants_loop(voice), voice->loop_remaining);
                trace_note("FEEDER_EOF", detail);
            }
            if (voice_wants_loop(voice)) {
                feeder_seek_loop(voice);
                continue;
            }
            voice->finished = 1;
            return;
        }

        int loop_end = voice_loop_end(voice);
        int write = 0;
        int read = atomic_load_explicit(&voice->ring_read, memory_order_acquire);
        for (int i = 0; i < got; i++) {
            if (voice_wants_loop(voice) && loop_end > 0 && voice->dec_pos >= (double)loop_end) {
                feeder_seek_loop(voice);
                /* remaining frames are dropped; they belong past the loop point */
                break;
            }
            int slot = (read + count) % RING_FRAMES;
            voice->ring[slot * 2] = buffer[i * 2];
            voice->ring[slot * 2 + 1] = buffer[i * 2 + 1];
            count++;
            voice->dec_pos += 1.0;
            write++;
        }
        atomic_store_explicit(&voice->ring_count, count, memory_order_release);
        if (write == 0 && !voice_wants_loop(voice))
            return;
        if (write == 0 && voice_wants_loop(voice))
            continue;
    }
}

static void *feeder_main(void *arg) {
    (void)arg;
    while (engine.running) {
        int work = 0;
        pthread_mutex_lock(&engine.decode_lock);
        for (int i = 0; i < MAX_VOICES; i++) {
            Voice *voice = &engine.voices[i];
            if (voice->active && voice->sound != NULL && voice->sound->kind == SRC_OGG) {
                feeder_step(voice);
                work = 1;
            }
        }
        pthread_mutex_unlock(&engine.decode_lock);
        /* Sleep only when there is nothing left to top up, so a busy scene keeps
         * the rings ahead of the callback instead of underrunning. */
        usleep(work ? 1000 : 6000);
    }
    return NULL;
}

/* ----------------------------------------------------------------- mixer */

static int voice_take_frame(Voice *voice, float *l, float *r) {
    *l = 0.0f;
    *r = 0.0f;
    if (voice->sound == NULL)
        return 0;

    if (voice->sound->kind == SRC_WAV) {
        int frames = voice->sound->frames;
        if (frames <= 0)
            return 0;
        if (voice->pos >= (double)frames) {
            if (voice_wants_loop(voice)) {
                voice_loop_advanced(voice);
                voice->pos = (double)voice_loop_start(voice);
            } else {
                voice->finished = 1;
                return 0;
            }
        }
        int index = (int)voice->pos;
        *l = voice->sound->pcm[index * 2];
        *r = voice->sound->pcm[index * 2 + 1];
        voice->pos += 1.0;
        return 1;
    }

    int count = atomic_load_explicit(&voice->ring_count, memory_order_acquire);
    if (count <= 0) {
        voice->underrun++;
        return 0;
    }
    int read = atomic_load_explicit(&voice->ring_read, memory_order_relaxed);
    *l = voice->ring[read * 2];
    *r = voice->ring[read * 2 + 1];
    atomic_store_explicit(&voice->ring_read, (read + 1) % RING_FRAMES, memory_order_relaxed);
    atomic_store_explicit(&voice->ring_count, count - 1, memory_order_release);
    return 1;
}

/* --------------------------------------------------------------- mixing */

static void voice_mix(Voice *voice, Engine *e, float *out_l, float *out_r) {
    if (voice->sound == NULL)
        return;

    float gain = voice->volume_override >= 0.0f ? voice->volume_override : voice->volume;
    gain *= group_gain(voice->group);
    if (voice->mute_override >= 0 ? voice->mute_override : voice->mute)
        gain = 0.0f;
    gain = sane(clampf(gain, 0.0f, 4.0f), 0.0f);

    /* Reverb sends: explicit channel sends win, otherwise the ambient reverb and
     * the 3D zones the game places around the level decide. */
    float send[REVERB_SLOTS];
    for (int slot = 0; slot < REVERB_SLOTS; slot++) {
        Reverb *reverb = &e->reverbs[slot];
        float level = voice->send[slot];
        if (reverb->magic == REVERB_MAGIC && reverb->configured && reverb->room_ready) {
            if (reverb->ambient) {
                if (level < 0.30f)
                    level = 0.30f;
            } else {
                float dx = voice->px - reverb->px;
                float dy = voice->py - reverb->py;
                float dz = voice->pz - reverb->pz;
                float distance = sqrtf(dx * dx + dy * dy + dz * dz);
                float zone = 0.0f;
                if (reverb->max_distance <= reverb->min_distance || distance <= reverb->min_distance)
                    zone = 1.0f;
                else if (distance < reverb->max_distance)
                    zone = (reverb->max_distance - distance) /
                           (reverb->max_distance - reverb->min_distance);
                zone *= 1.0f;
                if (zone > level)
                    level = zone;
            }
        }
        send[slot] = clampf(level, 0.0f, 1.0f);
    }

    /* Lowpass gain muffles occluded/submerged sounds (1 = open). */
    float lp = voice->lowpass_gain > 0.0f ? clampf(voice->lowpass_gain, 0.0f, 1.0f) : 1.0f;
    float lp_coeff = lp >= 0.999f ? 0.0f
                                  : 1.0f - expf(-2.0f * 3.14159265f * (150.0f + lp * 6000.0f) /
                                                (float)DEVICE_RATE);

    float pan = voice->pan;
    if (voice->is3d && !voice->pan_explicit) {
        float dx = voice->px - e->listen_pos.x;
        float dy = voice->py - e->listen_pos.y;
        float dz = voice->pz - e->listen_pos.z;
        /* right = forward x up */
        float rx = e->listen_forward.y * e->listen_up.z - e->listen_forward.z * e->listen_up.y;
        float ry = e->listen_forward.z * e->listen_up.x - e->listen_forward.x * e->listen_up.z;
        float rz = e->listen_forward.x * e->listen_up.y - e->listen_forward.y * e->listen_up.x;
        float right_len = sqrtf(rx * rx + ry * ry + rz * rz);
        float distance = sqrtf(dx * dx + dy * dy + dz * dz);
        if (right_len > 1e-4f && distance > 1e-3f) {
            float projected = (dx * rx + dy * ry + dz * rz) / right_len;
            float pan_level = voice->pan_level > 0.0f ? clampf(voice->pan_level, 0.0f, 1.0f) : 1.0f;
            pan = clampf((projected / distance) * pan_level, -1.0f, 1.0f);
        } else {
            pan = 0.0f;
        }
    }
    pan = clampf(pan, -1.0f, 1.0f);

    float angle = (pan + 1.0f) * 0.25f * 3.14159265f;
    float pan_l = cosf(angle);
    float pan_r = sinf(angle);

    float base_rate = voice_base_rate(voice);
    float pitch = base_rate > 0.0f ? voice_frequency(voice) / base_rate : 1.0f;
    pitch *= group_pitch(voice->group);
    pitch = sane(pitch, 1.0f);

    if (voice->is3d && e->doppler_scale > 0.0f) {
        float dx = voice->px - e->listen_pos.x;
        float dy = voice->py - e->listen_pos.y;
        float dz = voice->pz - e->listen_pos.z;
        float distance = sqrtf(dx * dx + dy * dy + dz * dz);
        if (distance > 1.0f) {
            float rel = ((voice->vx - e->listen_vel.x) * dx + (voice->vy - e->listen_vel.y) * dy +
                         (voice->vz - e->listen_vel.z) * dz) /
                        distance;
            float doppler_level = voice->doppler_level > 0.0f ? voice->doppler_level : 1.0f;
            const float speed_of_sound = 340.0f;
            float doppler = speed_of_sound / (speed_of_sound + rel * e->doppler_scale * doppler_level);
            pitch *= clampf(doppler, 0.5f, 2.0f);
        }
    }

    pitch = clampf(pitch, 0.05f, 8.0f);
    double ratio = (double)pitch * (double)base_rate / (double)DEVICE_RATE;
    if (!(ratio > 0.0) || !isfinite(ratio))
        ratio = 1.0;
    int budget = (int)(1.0 / ratio) + 2;
    if (budget < 2)
        budget = 2;
    if (budget > 64)
        budget = 64;

    for (int n = 0; n < e->buffer_frames; n++) {
        voice->phase += ratio;
        int guard = 0;
        while (voice->phase >= 1.0 && guard < budget) {
            voice->cur_l = voice->next_l;
            voice->cur_r = voice->next_r;
            voice_take_frame(voice, &voice->next_l, &voice->next_r);
            voice->phase -= 1.0;
            guard++;
        }
        if (voice->finished && voice->sound->kind == SRC_OGG && voice->ring_count <= 1)
            break;
        if (voice->finished && voice->sound->kind == SRC_WAV && !voice_wants_loop(voice))
            break;

        float t = (float)voice->phase;
        float l = voice->cur_l + (voice->next_l - voice->cur_l) * t;
        float r = voice->cur_r + (voice->next_r - voice->cur_r) * t;
        if (!finitef(l) || !finitef(r)) {
            if (trace_enabled) {
                static int reported;
                if (reported < 5) {
                    char vd[512];
                    snprintf(vd, sizeof(vd),
                             "cur=%.4f/%.4f next=%.4f/%.4f phase=%.3f pos=%.1f %s", voice->cur_l,
                             voice->cur_r, voice->next_l, voice->next_r, voice->phase, voice->pos,
                             voice->sound ? voice->sound->path : "?");
                    trace_note("NAN_VOICE", vd);
                    reported++;
                }
            }
            l = 0.0f;
            r = 0.0f;
            voice->cur_l = voice->cur_r = voice->next_l = voice->next_r = 0.0f;
        }

        if (lp_coeff > 0.0f) {
            voice->lowpass_l += lp_coeff * (l - voice->lowpass_l);
            voice->lowpass_r += lp_coeff * (r - voice->lowpass_r);
            l = voice->lowpass_l;
            r = voice->lowpass_r;
        }

        float cl = l * gain * pan_l;
        float cr = r * gain * pan_r;
        if (!finitef(cl) || !finitef(cr)) {
            if (trace_enabled && nan_reported < 12) {
                char vd[512];
                snprintf(vd, sizeof(vd),
                         "contribution l=%.4f r=%.4f gain=%.4f pan=%.4f panl=%.4f panr=%.4f "
                         "send=%.3f/%.3f/%.3f pitch=%.3f %s",
                         l, r, gain, pan, pan_l, pan_r, send[0], send[1], send[2], pitch,
                         voice->sound ? voice->sound->path : "?");
                trace_note("NAN_STAGE", vd);
                nan_reported++;
            }
            cl = 0.0f;
            cr = 0.0f;
        }
        out_l[n] += cl;
        out_r[n] += cr;

        for (int slot = 0; slot < REVERB_SLOTS; slot++) {
            if (send[slot] > 0.0f && e->reverbs[slot].active) {
                float wet = gain * send[slot];
                e->send_l[slot][n] += l * wet * pan_l;
                e->send_r[slot][n] += r * wet * pan_r;
            }
        }
    }
}

static void mixer_callback(void *userdata, uint8_t *stream, int len) {
    (void)userdata;
    Engine *e = &engine;
    int frames = len / (DEVICE_CHANNELS * (int)sizeof(int16_t));
    int16_t *out = (int16_t *)stream;

    if (frames > e->buffer_frames)
        frames = e->buffer_frames;
    if (e->mix_l == NULL || e->mix_r == NULL) {
        memset(stream, 0, (size_t)len);
        return;
    }

    memset(e->mix_l, 0, sizeof(float) * (size_t)frames);
    memset(e->mix_r, 0, sizeof(float) * (size_t)frames);
    for (int slot = 0; slot < REVERB_SLOTS; slot++) {
        if (e->send_l[slot] != NULL)
            memset(e->send_l[slot], 0, sizeof(float) * (size_t)frames);
        if (e->send_r[slot] != NULL)
            memset(e->send_r[slot], 0, sizeof(float) * (size_t)frames);
    }

    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &e->voices[i];
        if (!voice->active || voice->sound == NULL)
            continue;
        if (group_paused(voice->group))
            continue;
        if (voice->paused_override >= 0 ? voice->paused_override : voice->paused)
            continue;
        voice_mix(voice, e, e->mix_l, e->mix_r);
    }

    stage_dry_peak = 0.0f;
    for (int slot = 0; slot < REVERB_SLOTS; slot++)
        stage_wet_peak[slot] = 0.0f;
    if (trace_enabled) {
        for (int n = 0; n < frames; n++) {
            float al = fabsf(e->mix_l[n]), ar = fabsf(e->mix_r[n]);
            if (al > stage_dry_peak) stage_dry_peak = al;
            if (ar > stage_dry_peak) stage_dry_peak = ar;
        }
    }

    for (int slot = 0; slot < REVERB_SLOTS; slot++) {
        Reverb *reverb = &e->reverbs[slot];
        if (!reverb->active || !reverb->room_ready || e->send_l[slot] == NULL)
            continue;
        for (int n = 0; n < frames; n++) {
            float wet_l, wet_r;
            reverb_process(reverb, e->send_l[slot][n], e->send_r[slot][n], &wet_l, &wet_r);
            if (trace_enabled && nan_reported < 8 && (!finitef(wet_l) || !finitef(wet_r))) {
                char d[256];
                snprintf(d, sizeof(d),
                         "reverb slot=%d wet=%.4f/%.4f props: decay=%.3f diff=%.3f room=%d hf=%.0f",
                         slot, wet_l, wet_r, reverb->props.decay_time, reverb->props.diffusion,
                         reverb->props.room, reverb->props.hf_reference);
                trace_note("NAN_STAGE", d);
                nan_reported++;
                wet_l = wet_r = 0.0f;
            }
            if (trace_enabled) {
                float wl = fabsf(wet_l), wr = fabsf(wet_r);
                if (wl > stage_wet_peak[slot]) stage_wet_peak[slot] = wl;
                if (wr > stage_wet_peak[slot]) stage_wet_peak[slot] = wr;
            }
            e->mix_l[n] += wet_l;
            e->mix_r[n] += wet_r;
        }
    }

    if (trace_enabled && nan_reported < 4) {
        for (int n = 0; n < frames; n++) {
            if (!finitef(e->mix_l[n]) || !finitef(e->mix_r[n])) {
                char d[128];
                snprintf(d, sizeof(d), "after_voices at frame %d: %.4f/%.4f", n, e->mix_l[n],
                         e->mix_r[n]);
                trace_note("NAN_STAGE", d);
                nan_reported++;
                break;
            }
        }
    }

    float master_gain = group_gain(e->master);
    static int bypass_master = -1;
    if (bypass_master < 0) {
        const char *flag = getenv("SWAPPER_AUDIO_BYPASS");
        bypass_master = flag != NULL && flag[0] == '1';
    }
    for (int n = 0; n < frames; n++) {
        float l = e->mix_l[n] * master_gain;
        float r = e->mix_r[n] * master_gain;
        if (!bypass_master) {
            dsp_chain_stereo(e->master, &l, &r);
            l = tanhf(l * 1.05f) * 0.98f;
            r = tanhf(r * 1.05f) * 0.98f;
        }
        out[n * 2] = (int16_t)(clampf(l, -1.0f, 1.0f) * 32767.0f);
        out[n * 2 + 1] = (int16_t)(clampf(r, -1.0f, 1.0f) * 32767.0f);
    }

    if (trace_enabled) {
        static int blocks;
        static float peak;
        static unsigned long nonfinite;
        for (int n = 0; n < frames; n++) {
            if (!isfinite(e->mix_l[n]) || !isfinite(e->mix_r[n]))
                nonfinite++;
        }
        if (nonfinite && blocks % 40 == 0) {
            char nd[64];
            snprintf(nd, sizeof(nd), "nonfinite=%lu", nonfinite);
            trace_note("NAN", nd);
        }
        for (int n = 0; n < frames; n++) {
            float l = fabsf((float)out[n * 2]);
            float r = fabsf((float)out[n * 2 + 1]);
            if (l > peak) peak = l;
            if (r > peak) peak = r;
        }
        blocks++;
        if (blocks % 40 == 0) {
            unsigned long underruns = 0;
            for (int i = 0; i < MAX_VOICES; i++)
                underruns += (unsigned long)e->voices[i].underrun;
            int active = 0, paused = 0, muted = 0, zero_gain = 0;
            float gain_sum = 0.0f;
            for (int i = 0; i < MAX_VOICES; i++) {
                Voice *v = &e->voices[i];
                if (!v->active)
                    continue;
                active++;
                int p = v->paused_override >= 0 ? v->paused_override : v->paused;
                int m = v->mute_override >= 0 ? v->mute_override : v->mute;
                if (p || group_paused(v->group))
                    paused++;
                if (m)
                    muted++;
                float g = (v->volume_override >= 0.0f ? v->volume_override : v->volume) *
                          group_gain(v->group);
                gain_sum += g;
                if (g <= 0.0001f)
                    zero_gain++;
            }
            char detail[768];;
            float rms = 0.0f;
            float pre_peak = 0.0f;
            for (int n = 0; n < frames; n++) {
                rms += e->mix_l[n] * e->mix_l[n] + e->mix_r[n] * e->mix_r[n];
                float al = fabsf(e->mix_l[n]), ar = fabsf(e->mix_r[n]);
                if (al > pre_peak) pre_peak = al;
                if (ar > pre_peak) pre_peak = ar;
            }
            rms = sqrtf(rms / (float)(frames > 0 ? frames * 2 : 1));

            int looping = 0, deep_chain = 0, max_chain = 0;
            float wet_mean = 0.0f;
            for (int i = 0; i < MAX_VOICES; i++) {
                Voice *v = &e->voices[i];
                if (!v->active)
                    continue;
                if (v->loop_remaining != 0)
                    looping++;
                int depth = 0;
                for (Group *g = v->group; g != NULL; g = g->parent)
                    depth++;
                if (depth > max_chain)
                    max_chain = depth;
                if (depth > 1)
                    deep_chain++;
                wet_mean += v->send[0] + v->send[1] + v->send[2];
            }
            if (active > 0)
                wet_mean /= (float)active;
            float max_send = 0.0f;
            for (int i = 0; i < MAX_VOICES; i++) {
                Voice *v = &e->voices[i];
                if (!v->active)
                    continue;
                for (int slot = 0; slot < REVERB_SLOTS; slot++)
                    if (v->send[slot] > max_send)
                        max_send = v->send[slot];
            }
            int active_reverbs = 0;
            for (int slot = 0; slot < REVERB_SLOTS; slot++)
                if (e->reverbs[slot].active && e->reverbs[slot].room_ready)
                    active_reverbs++;
            snprintf(detail, sizeof(detail),
                     "active=%d paused=%d muted=%d zerogain=%d gainsum=%.3f master_vol=%.3f "
                     "master_paused=%d master_ovr_paused=%d peak=%.0f underruns=%lu mixrms=%.5f "
                     "prepeak=%.3f groups=%d dsps=%d master_dsps=%d chain_max=%d looping=%d "
                     "deep_chain=%d reverbs=%d wet=%.3f dry=%.3f wet0=%.3f wet1=%.3f wet2=%.3f "
                     "sendmax=%.3f",
                     active, paused, muted, zero_gain, gain_sum, e->master->volume,
                     e->master->paused, e->master->paused_override, peak, underruns, rms, pre_peak,
                     e->group_count, e->dsp_count, e->master->dsp_count, max_chain, looping,
                     deep_chain, active_reverbs, wet_mean, stage_dry_peak, stage_wet_peak[0],
                     stage_wet_peak[1], stage_wet_peak[2], (float)max_send);
            trace_note("STATE", detail);
            if (e->group_count > 8 && blocks % 200 == 0) {
                for (int g = 0; g < e->group_count; g++) {
                    Group *group = e->groups[g];
                    char gd[256];
                    snprintf(gd, sizeof(gd), "name=%.24s vol=%.3f pitch=%.3f paused=%d mute=%d "
                                             "dsp=%d parent=%s",
                             group->name, group->volume, group->pitch, group->paused, group->mute,
                             group->dsp_count, group->parent ? "yes" : "no");
                    trace_note("GROUP", gd);
                }
            }
            /* detail for the two loudest voices: are samples arriving, and at what gain? */
            for (int pass = 0; pass < 2; pass++) {
                Voice *best = NULL;
                float best_gain = -1.0f;
                for (int i = 0; i < MAX_VOICES; i++) {
                    Voice *v = &e->voices[i];
                    if (!v->active || v->sound == NULL)
                        continue;
                    float g = (v->volume_override >= 0.0f ? v->volume_override : v->volume) *
                              group_gain(v->group);
                    if (g > best_gain && (pass == 0 || v != (Voice *)detail)) {
                        best_gain = g;
                        best = v;
                    }
                }
                if (best == NULL)
                    break;
                char vd[512];
                snprintf(vd, sizeof(vd),
                         "gain=%.3f ring=%d finished=%d phase=%.3f cur=%.4f/%.4f next=%.4f/%.4f "
                         "vol=%.3f grp=%.3f freq=%.1f base=%.1f paused=%d lp=%.2f %s",
                         best_gain, atomic_load(&best->ring_count), best->finished, best->phase,
                         best->cur_l, best->cur_r, best->next_l, best->next_r, best->volume,
                         group_gain(best->group), voice_frequency(best), voice_base_rate(best),
                         best->paused, best->lowpass_gain,
                         best->sound ? best->sound->path : "?");
                trace_note("VOICE_DIAG", vd);
                (void)detail;
                break;
            }
            trace_note("MIX", "block");
            peak = 0.0f;
        }
    }

    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &e->voices[i];
        if (!voice->active || voice->sound == NULL)
            continue;
        int drained = voice->sound->kind == SRC_OGG ? voice->ring_count <= 1
                                                    : (voice->pos >= (double)voice->sound->frames &&
                                                       !voice_wants_loop(voice));
        if (voice->finished && drained) {
            if (trace_enabled)
                trace_note("VOICE_RETIRE", voice->sound ? voice->sound->path : "?");
            voice->callback_pending = voice->end_callback != NULL;
            voice->active = 0;
            voice_close_stream(voice);
        }
    }
}

/* ------------------------------------------------------------------ init */

static int engine_init(void) {
    if (engine.initialized)
        return engine.opened;

    memset(&engine, 0, sizeof(engine));
    pthread_mutex_init(&engine.lock, NULL);
    pthread_mutex_init(&engine.decode_lock, NULL);
    for (int i = 0; i < MAX_VOICES; i++)
        engine.voices[i].magic = CHANNEL_MAGIC;

    engine.master = calloc(1, sizeof(Group));
    engine.master->magic = GROUP_MAGIC;
    engine.master->volume = 1.0f;
    engine.master->volume_override = -1.0f;
    engine.master->pitch = 1.0f;
    engine.master->pitch_override = -1.0f;
    engine.master->paused_override = -1;
    engine.master->mute_override = -1;
    engine.groups[engine.group_count++] = engine.master;

    engine.listen_forward.x = 0.0f;
    engine.listen_forward.y = 0.0f;
    engine.listen_forward.z = 1.0f;
    engine.listen_up.x = 0.0f;
    engine.listen_up.y = 1.0f;
    engine.listen_up.z = 0.0f;
    engine.doppler_scale = 1.0f;
    engine.distance_factor = 1.0f;
    engine.rolloff_scale = 1.0f;
    engine.speaker_mode = 2;

    const char *trace = getenv("SWAPPER_TRACE_NATIVE");
    trace_enabled = trace != NULL && (strcmp(trace, "1") == 0 || strcmp(trace, "verbose") == 0);

    engine.initialized = 1;
    engine.opened = open_device();
    if (engine.buffer_frames <= 0)
        engine.buffer_frames = 1024;
    engine.mix_l = calloc((size_t)engine.buffer_frames, sizeof(float));
    engine.mix_r = calloc((size_t)engine.buffer_frames, sizeof(float));
    for (int slot = 0; slot < REVERB_SLOTS; slot++) {
        engine.send_l[slot] = calloc((size_t)engine.buffer_frames, sizeof(float));
        engine.send_r[slot] = calloc((size_t)engine.buffer_frames, sizeof(float));
    }

    if (engine.opened) {
        engine.running = 1;
        if (pthread_create(&engine.feeder, NULL, feeder_main, NULL) == 0)
            engine.feeder_started = 1;
    }

    trace_note("ENGINE_INIT", engine.opened ? "device open" : "no device");
    return engine.opened;
}

/* --------------------------------------------------------------- objects */

static Sound *sound_create(const char *path, int mode, const void *exinfo, int streamed) {
    Sound *sound = calloc(1, sizeof(Sound));
    if (sound == NULL)
        return NULL;
    sound->magic = SOUND_MAGIC;
    sound->mode = mode;
    sound->streamed = streamed;
    sound->def_volume = 1.0f;
    sound->def_pan = 0.0f;
    sound->def_priority = 128;
    sound->min_distance = 1.0f;
    sound->max_distance = 10000.0f;
    sound->doppler_level = 1.0f;
    sound->cone_inside = 1.0f;
    sound->cone_outside_volume = 1.0f;
    sound->loop_count = (mode & FMOD_MODE_LOOP_NORMAL) ? -1 : 0;
    if (path != NULL)
        snprintf(sound->path, sizeof(sound->path), "%s", path);

    if (path == NULL || path[0] == '\0') {
        sound->kind = SRC_SILENT;
        return sound;
    }

    const char *extension = strrchr(path, '.');
    int is_ogg = extension != NULL && (strcasecmp(extension, ".ogg") == 0);
    int is_wav = extension != NULL && strcasecmp(extension, ".wav") == 0;

    if (is_wav) {
        size_t size = 0;
        uint8_t *bytes = read_file(path, &size);
        if (bytes != NULL) {
            uint32_t loop_start = 0, loop_end = 0;
            int has_loop = 0;
            int frames = 0, rate = 0;
            sound->pcm = wav_decode(bytes, size, &frames, &rate, &loop_start, &loop_end, &has_loop);
            free(bytes);
            if (sound->pcm != NULL) {
                sound->kind = SRC_WAV;
                sound->frames = frames;
                sound->rate = rate;
                sound->length_pcm = frames;
                if (has_loop) {
                    sound->has_loop_points = has_loop;
                    sound->loop_start = loop_start;
                    sound->loop_end = loop_end;
                }
            }
        }
        if (sound->kind != SRC_WAV) {
            sound->kind = SRC_SILENT;
            trace_note("WAV_DECODE_FAILED", path);
        }
    } else if (is_ogg) {
        sound->kind = SRC_OGG;
        int error = 0;
        stb_vorbis *probe = stb_vorbis_open_filename(path, &error, NULL);
        if (probe != NULL) {
            stb_vorbis_info info = stb_vorbis_get_info(probe);
            sound->rate = (int)info.sample_rate;
            sound->length_pcm = (int)stb_vorbis_stream_length_in_samples(probe);
            stb_vorbis_close(probe);
        } else {
            trace_note("OGG_DECODE_FAILED", path);
            sound->kind = SRC_SILENT;
        }
    } else {
        sound->kind = SRC_SILENT;
    }

    sound->def_freq = (float)(sound->rate > 0 ? sound->rate : DEVICE_RATE);
    if (exinfo != NULL) {
        /* CREATESOUNDEXINFO: cbsize, length, fileoffset, numchannels, defaultfrequency */
        const int32_t *ints = (const int32_t *)exinfo;
        if (ints[0] >= 20 && ints[4] > 0)
            sound->def_freq = (float)ints[4];
    }

    if (engine.sound_count < MAX_SOUNDS)
        engine.sounds[engine.sound_count++] = sound;
    return sound;
}

static void sound_destroy(Sound *sound) {
    if (sound == NULL)
        return;
    for (int i = 0; i < engine.sound_count; i++) {
        if (engine.sounds[i] == sound) {
            engine.sounds[i] = engine.sounds[engine.sound_count - 1];
            engine.sound_count--;
            break;
        }
    }
    free(sound->pcm);
    sound->magic = 0;
    free(sound);
}

static Group *group_create(const char *name) {
    Group *group = calloc(1, sizeof(Group));
    if (group == NULL)
        return NULL;
    group->magic = GROUP_MAGIC;
    group->volume = 1.0f;
    group->volume_override = -1.0f;
    group->pitch = 1.0f;
    group->pitch_override = -1.0f;
    group->paused_override = -1;
    group->mute_override = -1;
    if (name != NULL)
        snprintf(group->name, sizeof(group->name), "%s", name);
    if (engine.group_count < MAX_GROUPS)
        engine.groups[engine.group_count++] = group;
    return group;
}

static Voice *voice_allocate(void) {
    Voice *fallback = NULL;
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &engine.voices[i];
        if (!voice->active)
            return voice;
        if (fallback == NULL || voice->priority > fallback->priority)
            fallback = voice;
    }
    if (fallback != NULL) {
        voice_close_stream(fallback);
        memset(fallback, 0, sizeof(*fallback));
        fallback->magic = CHANNEL_MAGIC;
        return fallback;
    }
    return NULL;
}

static Voice *voice_start(Sound *sound, int paused, void **channel_out) {
    if (sound == NULL)
        return NULL;
    engine_init();

    lock_audio();
    Voice *voice = voice_allocate();
    if (voice == NULL) {
        unlock_audio();
        return NULL;
    }

    memset(voice, 0, sizeof(*voice));
    voice->magic = CHANNEL_MAGIC;
    voice->id = ++engine.next_voice_id;
    voice->sound = sound;
    voice->group = engine.master;
    voice->volume = sound->def_volume;
    voice->volume_override = -1.0f;
    voice->pan = sound->def_pan;
    voice->pan_override = -2.0f;
    voice->paused_override = -1;
    voice->mute_override = -1;
    voice->priority = sound->def_priority;
    voice->freq_hz = sound->def_freq;
    voice->min_distance = sound->min_distance;
    voice->max_distance = sound->max_distance;
    voice->doppler_level = sound->doppler_level;
    voice->pan_level = 1.0f;
    voice->spread = 1.0f;
    voice->loop_remaining = sound->loop_count;
    voice->is3d = (sound->mode & FMOD_MODE_3D) != 0;
    voice->active = 1;
    voice->paused = paused ? 1 : 0;
    voice->pos = 0.0;

    if (trace_enabled) {
        char detail[600];
        snprintf(detail, sizeof(detail),
                 "%s	kind=%d	loop=%d	pts=%d:%u-%u	rate=%d	len=%d	mode=0x%x	3d=%d", sound->path,
                 (int)sound->kind, voice->loop_remaining, sound->has_loop_points, sound->loop_start,
                 sound->loop_end, sound->rate, sound->length_pcm, sound->mode, voice->is3d);
        trace_note("VOICE_START", detail);
    }

    if (sound->kind == SRC_OGG) {
        if (!voice_open_stream(voice)) {
            voice->active = 0;
            unlock_audio();
            return NULL;
        }
    } else if (sound->kind == SRC_WAV) {
        voice->cur_l = voice->cur_r = voice->next_l = voice->next_r = 0.0f;
        voice_take_frame(voice, &voice->cur_l, &voice->cur_r);
        voice_take_frame(voice, &voice->next_l, &voice->next_r);
    }

    unlock_audio();
    if (channel_out != NULL)
        *channel_out = voice;
    return voice;
}

/* ------------------------------------------------------- deferred events */

static void dispatch_callbacks(void) {
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &engine.voices[i];
        if (!voice->callback_pending)
            continue;
        voice->callback_pending = 0;
        if (voice->end_callback != NULL)
            voice->end_callback((void *)voice, 0 /* FMOD_CHANNEL_CALLBACKTYPE_END */, NULL, NULL);
    }
}

/* ---------------------------------------------------------------- FMOD API */

#define API_EXPORT __attribute__((visibility("default")))

API_EXPORT FMOD_RESULT FMOD_System_Create(void **system) {
    engine_init();
    *system = (void *)(uintptr_t)make_handle();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Init(void *system, int32_t max_channels, int32_t flags,
                                        void *extra) {
    (void)system;
    (void)max_channels;
    (void)flags;
    (void)extra;
    engine_init();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Update(void *system) {
    (void)system;
    dispatch_callbacks();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Release(void *system) {
    (void)system;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Close(void *system) {
    (void)system;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetVersion(void *system, uint32_t *version) {
    (void)system;
    if (version != NULL)
        *version = 0x00044429u;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetSoftwareFormat(void *system, int32_t *sample_rate,
                                                     int32_t *format, int32_t *output_channels,
                                                     int32_t *input_channels, int32_t *resampler,
                                                     int32_t *bits) {
    (void)system;
    if (sample_rate != NULL)
        *sample_rate = DEVICE_RATE;
    if (format != NULL)
        *format = 2; /* FMOD_SOUND_FORMAT_PCM16 */
    if (output_channels != NULL)
        *output_channels = DEVICE_CHANNELS;
    if (input_channels != NULL)
        *input_channels = DEVICE_CHANNELS;
    if (resampler != NULL)
        *resampler = 0; /* FMOD_DSP_RESAMPLER_NOINTERP */
    if (bits != NULL)
        *bits = 16;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_SetSpeakerMode(void *system, int32_t mode) {
    (void)system;
    engine.speaker_mode = mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetSpeakerMode(void *system, int32_t *mode) {
    (void)system;
    if (mode != NULL)
        *mode = engine.speaker_mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetNumDrivers(void *system, int32_t *count) {
    (void)system;
    if (count != NULL)
        *count = 1;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetDriverInfoW(void *system, int32_t driver, uint16_t *name,
                                                  int32_t length, void *guid) {
    (void)system;
    (void)driver;
    if (name != NULL && length > 0)
        name[0] = 0;
    if (guid != NULL)
        memset(guid, 0, 16);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetDriverInfo(void *system, int32_t driver, char *name,
                                                 int32_t length, void *guid) {
    (void)system;
    (void)driver;
    if (name != NULL && length > 0)
        name[0] = '\0';
    if (guid != NULL)
        memset(guid, 0, 16);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetDriverCaps(void *system, int32_t driver, int32_t *caps,
                                                  int32_t *control_panel_output_rate,
                                                  int32_t *control_panel_speaker_mode) {
    (void)system;
    (void)driver;
    if (caps != NULL)
        *caps = 0;
    if (control_panel_output_rate != NULL)
        *control_panel_output_rate = 0;
    if (control_panel_speaker_mode != NULL)
        *control_panel_speaker_mode = engine.speaker_mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Set3DSettings(void *system, float doppler,
                                                 float distance_factor, float rolloff) {
    (void)system;
    engine.doppler_scale = finitef(doppler) && doppler > 0.0f ? doppler : 1.0f;
    engine.distance_factor = finitef(distance_factor) && distance_factor > 0.0f ? distance_factor : 1.0f;
    engine.rolloff_scale = finitef(rolloff) && rolloff > 0.0f ? rolloff : 1.0f;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Get3DSettings(void *system, float *doppler,
                                                  float *distance_factor, float *rolloff) {
    (void)system;
    if (doppler != NULL)
        *doppler = engine.doppler_scale;
    if (distance_factor != NULL)
        *distance_factor = engine.distance_factor;
    if (rolloff != NULL)
        *rolloff = engine.rolloff_scale;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Set3DListenerAttributes(void *system, int32_t listener,
                                                            const FmodVector *pos,
                                                            const FmodVector *vel,
                                                            const FmodVector *forward,
                                                            const FmodVector *up) {
    (void)system;
    (void)listener;
    if (pos != NULL && finitef(pos->x) && finitef(pos->y) && finitef(pos->z))
        engine.listen_pos = *pos;
    if (vel != NULL && finitef(vel->x) && finitef(vel->y) && finitef(vel->z))
        engine.listen_vel = *vel;
    if (forward != NULL && (finitef(forward->x) && finitef(forward->y) && finitef(forward->z)) &&
        (forward->x != 0.0f || forward->y != 0.0f || forward->z != 0.0f))
        engine.listen_forward = *forward;
    if (up != NULL && (finitef(up->x) && finitef(up->y) && finitef(up->z)) &&
        (up->x != 0.0f || up->y != 0.0f || up->z != 0.0f))
        engine.listen_up = *up;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Get3DListenerAttributes(void *system, int32_t listener,
                                                            FmodVector *pos, FmodVector *vel,
                                                            FmodVector *forward, FmodVector *up) {
    (void)system;
    (void)listener;
    if (pos != NULL)
        *pos = engine.listen_pos;
    if (vel != NULL)
        *vel = engine.listen_vel;
    if (forward != NULL)
        *forward = engine.listen_forward;
    if (up != NULL)
        *up = engine.listen_up;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_Set3DNumListeners(void *system, int32_t count) {
    (void)system;
    (void)count;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetMasterChannelGroup(void *system, void **group) {
    (void)system;
    if (group != NULL)
        *group = engine.master;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetMasterSoundGroup(void *system, void **group) {
    (void)system;
    if (group != NULL)
        *group = engine.master;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_CreateChannelGroup(void *system, const char *name,
                                                       void **group) {
    (void)system;
    Group *created = group_create(name);
    if (group != NULL)
        *group = created;
    return created != NULL ? FMOD_OK : FMOD_ERR_INVALID_PARAM;
}

API_EXPORT FMOD_RESULT FMOD_System_CreateSound(void *system, const char *path, int32_t mode,
                                                const void *exinfo, void **sound) {
    (void)system;
    engine_init();
    Sound *created = sound_create(path, mode, exinfo, 0);
    if (sound != NULL)
        *sound = created;
    return created != NULL ? FMOD_OK : FMOD_ERR_INVALID_PARAM;
}

API_EXPORT FMOD_RESULT FMOD_System_CreateStream(void *system, const char *path, int32_t mode,
                                                 const void *exinfo, void **sound) {
    (void)system;
    engine_init();
    Sound *created = sound_create(path, mode | FMOD_MODE_CREATESTREAM, exinfo, 1);
    if (sound != NULL)
        *sound = created;
    return created != NULL ? FMOD_OK : FMOD_ERR_INVALID_PARAM;
}

API_EXPORT FMOD_RESULT FMOD_System_PlaySound(void *system, int32_t channel_id, void *sound_handle,
                                              int32_t paused, void **channel) {
    (void)system;
    (void)channel_id;
    Sound *sound = as_sound(sound_handle);
    Voice *voice = voice_start(sound, paused, channel);
    return voice != NULL ? FMOD_OK : FMOD_ERR_INVALID_HANDLE;
}

/* --------------------------------------------------------------- channel */

API_EXPORT FMOD_RESULT FMOD_Channel_SetVolume(void *channel, float volume) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (finitef(volume))
        voice->volume = volume;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetVolume(void *channel, float *volume) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || volume == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *volume = voice->volume_override >= 0.0f ? voice->volume_override : voice->volume;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetFrequency(void *channel, float frequency) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (finitef(frequency) && frequency > 0.0f)
        voice->freq_hz = frequency;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetFrequency(void *channel, float *frequency) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || frequency == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *frequency = voice_frequency(voice) * group_pitch(voice->group);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetPan(void *channel, float pan) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (finitef(pan)) {
        voice->pan = clampf(pan, -1.0f, 1.0f);
        voice->pan_explicit = 1;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetPan(void *channel, float *pan) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || pan == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *pan = voice->pan;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DAttributes(void *channel, const FmodVector *pos,
                                                     const FmodVector *vel) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->is3d = 1;
    if (pos != NULL && finitef(pos->x) && finitef(pos->y) && finitef(pos->z)) {
        voice->px = pos->x;
        voice->py = pos->y;
        voice->pz = pos->z;
    }
    if (vel != NULL && finitef(vel->x) && finitef(vel->y) && finitef(vel->z)) {
        voice->vx = vel->x;
        voice->vy = vel->y;
        voice->vz = vel->z;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Get3DAttributes(void *channel, FmodVector *pos,
                                                     FmodVector *vel) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (pos != NULL) {
        pos->x = voice->px;
        pos->y = voice->py;
        pos->z = voice->pz;
    }
    if (vel != NULL) {
        vel->x = voice->vx;
        vel->y = voice->vy;
        vel->z = voice->vz;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DMinMaxDistance(void *channel, float min_distance,
                                                         float max_distance) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->min_distance = sane(min_distance, voice->min_distance);
    voice->max_distance = sane(max_distance, voice->max_distance);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Get3DMinMaxDistance(void *channel, float *min_distance,
                                                         float *max_distance) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (min_distance != NULL)
        *min_distance = voice->min_distance;
    if (max_distance != NULL)
        *max_distance = voice->max_distance;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DDopplerLevel(void *channel, float level) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->doppler_level = sane(level, 1.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DPanLevel(void *channel, float level) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->pan_level = sane(level, 1.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DSpread(void *channel, float spread) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->spread = sane(spread, 1.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Set3DOcclusion(void *channel, float direct,
                                                    float reverb) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->send[0] = sane_clamp(reverb, 0.0f, 0.0f, 1.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetChannelGroup(void *channel, void *group) {
    Voice *voice = as_voice(channel);
    Group *target = as_group(group);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->group = target != NULL ? target : engine.master;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetChannelGroup(void *channel, void **group) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (group != NULL)
        *group = voice->group;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetPaused(void *channel, int32_t paused) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->paused = paused;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetPaused(void *channel, int32_t *paused) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || paused == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *paused = voice->paused_override >= 0 ? voice->paused_override : voice->paused;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetMute(void *channel, int32_t mute) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->mute = mute;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetMute(void *channel, int32_t *mute) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || mute == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *mute = voice->mute_override >= 0 ? voice->mute_override : voice->mute;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetPriority(void *channel, int32_t priority) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->priority = priority;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetPriority(void *channel, int32_t *priority) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || priority == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *priority = voice->priority;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetLoopCount(void *channel, int32_t count) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->loop_remaining = count;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetLoopCount(void *channel, int32_t *count) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || count == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *count = voice->loop_remaining;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetLoopPoints(void *channel, uint32_t start,
                                                   int32_t start_type, uint32_t end,
                                                   int32_t end_type) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || voice->sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    float rate = (float)(voice->sound->rate > 0 ? voice->sound->rate : DEVICE_RATE);
    uint32_t start_frames = (start_type & FMOD_TIMEUNIT_MS) ? (uint32_t)(start * rate / 1000.0f)
                                                            : start;
    uint32_t end_frames = (end_type & FMOD_TIMEUNIT_MS) ? (uint32_t)(end * rate / 1000.0f) : end;
    if (end_frames > start_frames) {
        voice->loop_start = start_frames;
        voice->loop_end = end_frames;
        voice->has_loop_points = 1;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetPosition(void *channel, uint32_t position, int32_t type) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    double frame = position;
    if (type & FMOD_TIMEUNIT_MS) {
        float rate = (float)(voice->sound != NULL && voice->sound->rate > 0 ? voice->sound->rate
                                                                            : DEVICE_RATE);
        frame = (double)(position * rate / 1000.0f);
    }
    lock_audio();
    voice_seek(voice, frame);
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetPosition(void *channel, uint32_t *position, int32_t type) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || position == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    double frame = voice->pos;
    if (voice->sound != NULL && voice->sound->kind == SRC_OGG)
        frame = voice->dec_pos - (double)voice->ring_count;
    if (frame < 0.0)
        frame = 0.0;
    if (type & FMOD_TIMEUNIT_MS) {
        float rate = (float)(voice->sound != NULL && voice->sound->rate > 0 ? voice->sound->rate
                                                                            : DEVICE_RATE);
        *position = (uint32_t)(frame * 1000.0 / rate);
    } else {
        *position = (uint32_t)frame;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_IsPlaying(void *channel, int32_t *playing) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || playing == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *playing = voice->active && !voice->finished;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_Stop(void *channel) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    voice->active = 0;
    voice->callback_pending = 0;
    voice_close_stream(voice);
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetCallback(void *channel, void *callback) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->end_callback = (int (*)(void *, int, void *, void *))callback;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetMode(void *channel, int32_t mode) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || voice->sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->sound->mode = mode;
    if (mode & FMOD_MODE_LOOP_NORMAL) {
        if (voice->loop_remaining == 0)
            voice->loop_remaining = -1;
    } else if (mode & FMOD_MODE_LOOP_OFF) {
        voice->loop_remaining = 0;
    }
    if (mode & FMOD_MODE_3D)
        voice->is3d = 1;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetMode(void *channel, int32_t *mode) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || mode == NULL || voice->sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *mode = voice->sound->mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetCurrentSound(void *channel, void **sound) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (sound != NULL)
        *sound = voice->sound;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetAudibility(void *channel, float *audibility) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || audibility == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    float gain = voice->volume_override >= 0.0f ? voice->volume_override : voice->volume;
    *audibility = gain * group_gain(voice->group);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetLowPassGain(void *channel, float gain) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->lowpass_gain = sane(gain, 1.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetLowPassGain(void *channel, float *gain) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || gain == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *gain = voice->lowpass_gain;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_SetUserData(void *channel, void *userdata) {
    Voice *voice = as_voice(channel);
    if (voice == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    voice->callback_user = userdata;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetSystemObject(void *channel, void **system) {
    (void)channel;
    if (system != NULL)
        *system = (void *)(uintptr_t)make_handle();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Channel_GetIndex(void *channel, int32_t *index) {
    Voice *voice = as_voice(channel);
    if (voice == NULL || index == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *index = (int32_t)(voice - engine.voices);
    return FMOD_OK;
}

/* ---------------------------------------------------------- channel group */

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_SetVolume(void *group_handle, float volume) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->volume = sane_clamp(volume, 1.0f, 0.0f, 8.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_GetVolume(void *group_handle, float *volume) {
    Group *group = as_group(group_handle);
    if (group == NULL || volume == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *volume = group->volume_override >= 0.0f ? group->volume_override : group->volume;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_SetPitch(void *group_handle, float pitch) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->pitch = sane_clamp(pitch, 1.0f, 0.01f, 8.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_SetPaused(void *group_handle, int32_t paused) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->paused = paused;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_SetMute(void *group_handle, int32_t mute) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->mute = mute;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_Stop(void *group_handle) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &engine.voices[i];
        int belongs = 0;
        for (Group *g = voice->group; g != NULL; g = g->parent) {
            if (g == group) {
                belongs = 1;
                break;
            }
        }
        if (belongs && voice->active) {
            voice->active = 0;
            voice_close_stream(voice);
        }
    }
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_OverrideVolume(void *group_handle, float volume) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->volume_override = sane_clamp(volume, 1.0f, 0.0f, 8.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_OverridePaused(void *group_handle, int32_t paused) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->paused_override = paused;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_OverrideMute(void *group_handle, int32_t mute) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    group->mute_override = mute;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_AddGroup(void *group_handle, void *child_handle) {
    Group *group = as_group(group_handle);
    Group *child = as_group(child_handle);
    if (group == NULL || child == NULL || group == child)
        return FMOD_ERR_INVALID_HANDLE;
    for (Group *g = group; g != NULL; g = g->parent) {
        if (g == child)
            return FMOD_ERR_INVALID_PARAM;
    }
    child->parent = group;
    if (group->child_count < MAX_GROUPS)
        group->child[group->child_count++] = child;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_AddDSP(void *group_handle, int32_t index, void *dsp_handle) {
    (void)index;
    Group *group = as_group(group_handle);
    Dsp *dsp = as_dsp(dsp_handle);
    if (group == NULL || dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    if (group->dsp_count < MAX_DSP)
        group->dsp[group->dsp_count++] = dsp;
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_GetDSPHead(void *group_handle, void **dsp) {
    Group *group = as_group(group_handle);
    if (group == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (dsp != NULL)
        *dsp = group->dsp_count > 0 ? group->dsp[0] : NULL;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_ChannelGroup_GetSystemObject(void *group_handle, void **system) {
    (void)group_handle;
    if (system != NULL)
        *system = (void *)(uintptr_t)make_handle();
    return FMOD_OK;
}

/* ----------------------------------------------------------------- sound */

API_EXPORT FMOD_RESULT FMOD_Sound_SetDefaults(void *sound_handle, float frequency, float volume,
                                               float pan, int32_t priority) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (finitef(frequency) && frequency > 0.0f)
        sound->def_freq = frequency;
    sound->def_volume = sane_clamp(volume, 1.0f, 0.0f, 8.0f);
    sound->def_pan = sane_clamp(pan, 0.0f, -1.0f, 1.0f);
    sound->def_priority = priority;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetDefaults(void *sound_handle, float *frequency, float *volume,
                                               float *pan, int32_t *priority) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (frequency != NULL)
        *frequency = sound->def_freq;
    if (volume != NULL)
        *volume = sound->def_volume;
    if (pan != NULL)
        *pan = sound->def_pan;
    if (priority != NULL)
        *priority = sound->def_priority;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_SetLoopCount(void *sound_handle, int32_t count) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    sound->loop_count = count;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetLoopCount(void *sound_handle, int32_t *count) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL || count == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *count = sound->loop_count;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_SetLoopPoints(void *sound_handle, uint32_t start,
                                                 int32_t start_type, uint32_t end,
                                                 int32_t end_type) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    float rate = (float)(sound->rate > 0 ? sound->rate : DEVICE_RATE);
    uint32_t start_frames = (start_type & FMOD_TIMEUNIT_MS) ? (uint32_t)(start * rate / 1000.0f)
                                                            : start;
    uint32_t end_frames = (end_type & FMOD_TIMEUNIT_MS) ? (uint32_t)(end * rate / 1000.0f) : end;
    if (end_frames > start_frames) {
        sound->loop_start = start_frames;
        sound->loop_end = end_frames;
        sound->has_loop_points = 1;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetLength(void *sound_handle, uint32_t *length, int32_t type) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL || length == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    int frames = sound->length_pcm;
    if (type & FMOD_TIMEUNIT_MS) {
        float rate = (float)(sound->rate > 0 ? sound->rate : DEVICE_RATE);
        *length = (uint32_t)(frames * 1000.0f / rate);
    } else {
        *length = (uint32_t)frames;
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetFormat(void *sound_handle, int32_t *type, int32_t *format,
                                             int32_t *channels, int32_t *bits) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (type != NULL)
        *type = sound->streamed ? 1 : 0;
    if (format != NULL)
        *format = 2;
    if (channels != NULL)
        *channels = 2;
    if (bits != NULL)
        *bits = 16;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_Set3DMinMaxDistance(void *sound_handle, float min_distance,
                                                       float max_distance) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    sound->min_distance = sane(min_distance, 1.0f);
    sound->max_distance = sane(max_distance, 10000.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_SetMode(void *sound_handle, int32_t mode) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    sound->mode = mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetMode(void *sound_handle, int32_t *mode) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL || mode == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *mode = sound->mode;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_Release(void *sound_handle) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice *voice = &engine.voices[i];
        if (voice->active && voice->sound == sound) {
            voice->active = 0;
            voice_close_stream(voice);
        }
    }
    sound_destroy(sound);
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Sound_GetName(void *sound_handle, char *name, int32_t length) {
    Sound *sound = as_sound(sound_handle);
    if (sound == NULL || name == NULL || length <= 0)
        return FMOD_ERR_INVALID_HANDLE;
    snprintf(name, (size_t)length, "%s", sound->path);
    return FMOD_OK;
}

/* ------------------------------------------------------------------- DSP */

static Dsp *dsp_create(int32_t type) {
    DspKind kind = DSP_NONE;
    switch (type) {
    case 3: /* FMOD_DSP_TYPE_LOWPASS */
        kind = DSP_LOWPASS;
        break;
    case 0x12: /* FMOD_DSP_TYPE_LOWPASS_SIMPLE */
        kind = DSP_LOWPASS_SIMPLE;
        break;
    case 0x10: /* FMOD_DSP_TYPE_COMPRESSOR */
        kind = DSP_COMPRESSOR;
        break;
    case 9: /* FMOD_DSP_TYPE_NORMALIZE */
        kind = DSP_NORMALIZE;
        break;
    default:
        kind = DSP_NONE;
        break;
    }
    if (trace_enabled) {
        char detail[64];
        snprintf(detail, sizeof(detail), "type=%d kind=%d", type, (int)kind);
        trace_note("DSP_CREATE", detail);
    }
    Dsp *dsp = calloc(1, sizeof(Dsp));
    if (dsp == NULL)
        return NULL;
    dsp->magic = DSP_MAGIC;
    dsp->kind = kind;
    dsp->active = 1;
    dsp->norm_gain[0] = dsp->norm_gain[1] = 1.0f;
    if (engine.dsp_count < MAX_DSP)
        engine.dsps[engine.dsp_count++] = dsp;
    return dsp;
}

API_EXPORT FMOD_RESULT FMOD_System_CreateDSPByType(void *system, int32_t type, void **dsp) {
    (void)system;
    Dsp *created = dsp_create(type);
    if (dsp != NULL)
        *dsp = created;
    return created != NULL ? FMOD_OK : FMOD_ERR_INVALID_PARAM;
}

API_EXPORT FMOD_RESULT FMOD_System_CreateDSP(void *system, void *description, void **dsp) {
    (void)system;
    (void)description;
    if (dsp != NULL)
        *dsp = NULL;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_AddDSP(void *system, void *dsp_handle, void *connection) {
    (void)system;
    (void)connection;
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    if (engine.master->dsp_count < MAX_DSP)
        engine.master->dsp[engine.master->dsp_count++] = dsp;
    unlock_audio();
    if (trace_enabled) {
        char detail[64];
        snprintf(detail, sizeof(detail), "kind=%d on=master", (int)dsp->kind);
        trace_note("DSP_ADD", detail);
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_DSP_SetParameter(void *dsp_handle, int32_t index, float value) {
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (index >= 0 && index < 8)
        dsp->param[index] = sane(value, 0.0f);
    if (trace_enabled) {
        char detail[96];
        snprintf(detail, sizeof(detail), "kind=%d index=%d value=%.4f", (int)dsp->kind, index, value);
        trace_note("DSP_PARAM", detail);
    }
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_DSP_GetParameter(void *dsp_handle, int32_t index, float *value,
                                              char *value_string, int32_t length) {
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    if (value != NULL && index >= 0 && index < 8)
        *value = dsp->param[index];
    if (value_string != NULL && length > 0)
        value_string[0] = '\0';
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_DSP_SetActive(void *dsp_handle, int32_t active) {
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    dsp->active = active;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_DSP_SetBypass(void *dsp_handle, int32_t bypass) {
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    dsp->bypass = bypass;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_DSP_Remove(void *dsp_handle) {
    Dsp *dsp = as_dsp(dsp_handle);
    if (dsp == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    /* The callback walks these arrays, so detach under the device lock before free. */
    lock_audio();
    for (int i = 0; i < engine.dsp_count; i++) {
        if (engine.dsps[i] == dsp) {
            engine.dsps[i] = engine.dsps[engine.dsp_count - 1];
            engine.dsp_count--;
            break;
        }
    }
    for (int g = 0; g < engine.group_count; g++) {
        Group *group = engine.groups[g];
        for (int i = 0; i < group->dsp_count; i++) {
            if (group->dsp[i] == dsp) {
                group->dsp[i] = group->dsp[group->dsp_count - 1];
                group->dsp_count--;
                break;
            }
        }
    }
    dsp->magic = 0;
    unlock_audio();
    free(dsp);
    return FMOD_OK;
}

/* ---------------------------------------------------------------- reverb */

API_EXPORT FMOD_RESULT FMOD_System_CreateReverb(void *system, void **reverb) {
    (void)system;
    Reverb *target = NULL;
    for (int i = 0; i < REVERB_SLOTS; i++) {
        if (engine.reverbs[i].magic != REVERB_MAGIC) {
            target = &engine.reverbs[i];
            memset(target, 0, sizeof(*target));
            target->magic = REVERB_MAGIC;
            target->props.decay_time = 1.5f;
            target->props.decay_hf_ratio = 0.8f;
            target->props.diffusion = 1.0f;
            target->props.density = 1.0f;
            target->props.hf_reference = 5000.0f;
            target->min_distance = 0.0f;
            target->max_distance = 10000.0f;
            break;
        }
    }
    if (reverb != NULL)
        *reverb = target;
    return target != NULL ? FMOD_OK : FMOD_ERR_INVALID_PARAM;
}

static void reverb_apply_properties(Reverb *reverb, const FmodReverbProperties *props) {
    reverb->props = *props;
    reverb_sanitize(&reverb->props);
    reverb->configured = 1;
    reverb->active = 1; /* FMOD Ex zones are live once configured; the game never calls SetActive */
    reverb_build(reverb);
    reverb_reset(reverb);
    if (trace_enabled) {
        char d[256];
        snprintf(d, sizeof(d), "decay=%.3f hf_ratio=%.3f diffusion=%.1f density=%.1f room=%d "
                               "reverb=%d hf_ref=%.0f",
                 reverb->props.decay_time, reverb->props.decay_hf_ratio, reverb->props.diffusion,
                 reverb->props.density, reverb->props.room, reverb->props.reverb,
                 reverb->props.hf_reference);
        trace_note("REVERB_PROPS", d);
    }
}

API_EXPORT FMOD_RESULT FMOD_Reverb_SetProperties(void *reverb_handle,
                                                  const FmodReverbProperties *props) {
    Reverb *reverb = (Reverb *)(uintptr_t)reverb_handle;
    if (reverb == NULL || reverb->magic != REVERB_MAGIC || props == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    /* The delay lines are reallocated here and read by the audio callback, so the
     * device must be locked or the callback can read freed memory mid-frame. */
    lock_audio();
    reverb_apply_properties(reverb, props);
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Reverb_GetProperties(void *reverb_handle,
                                                  FmodReverbProperties *props) {
    Reverb *reverb = (Reverb *)(uintptr_t)reverb_handle;
    if (reverb == NULL || reverb->magic != REVERB_MAGIC || props == NULL)
        return FMOD_ERR_INVALID_HANDLE;
    *props = reverb->props;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Reverb_Set3DAttributes(void *reverb_handle, const FmodVector *pos,
                                                    float min_distance, float max_distance) {
    Reverb *reverb = (Reverb *)(uintptr_t)reverb_handle;
    if (reverb == NULL || reverb->magic != REVERB_MAGIC)
        return FMOD_ERR_INVALID_HANDLE;
    if (pos != NULL && finitef(pos->x) && finitef(pos->y) && finitef(pos->z)) {
        reverb->px = pos->x;
        reverb->py = pos->y;
        reverb->pz = pos->z;
    }
    reverb->min_distance = sane(min_distance, 0.0f);
    reverb->max_distance = sane(max_distance, 10000.0f);
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Reverb_SetActive(void *reverb_handle, int32_t active) {
    Reverb *reverb = (Reverb *)(uintptr_t)reverb_handle;
    if (reverb == NULL || reverb->magic != REVERB_MAGIC)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    reverb->active = active;
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Reverb_Release(void *reverb_handle) {
    Reverb *reverb = (Reverb *)(uintptr_t)reverb_handle;
    if (reverb == NULL || reverb->magic != REVERB_MAGIC)
        return FMOD_ERR_INVALID_HANDLE;
    lock_audio();
    reverb->active = 0;
    for (int i = 0; i < 4; i++) {
        free(reverb->line[i]);
        reverb->line[i] = NULL;
        reverb->length[i] = 0;
    }
    reverb->magic = 0;
    reverb->room_ready = 0;
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_SetReverbProperties(void *system,
                                                        const FmodReverbProperties *props) {
    (void)system;
    if (props == NULL)
        return FMOD_ERR_INVALID_PARAM;
    Reverb *reverb = &engine.reverbs[0];
    lock_audio();
    if (reverb->magic != REVERB_MAGIC) {
        memset(reverb, 0, sizeof(*reverb));
        reverb->magic = REVERB_MAGIC;
    }
    reverb->ambient = 1;
    reverb_apply_properties(reverb, props);
    unlock_audio();
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_SetReverbAmbientProperties(void *system,
                                                               const FmodReverbProperties *props) {
    return FMOD_System_SetReverbProperties(system, props);
}

API_EXPORT FMOD_RESULT FMOD_System_GetReverbProperties(void *system,
                                                        FmodReverbProperties *props) {
    (void)system;
    if (props == NULL)
        return FMOD_ERR_INVALID_PARAM;
    *props = engine.reverbs[0].props;
    return FMOD_OK;
}

/* ------------------------------------------------------------ misc system */

API_EXPORT FMOD_RESULT FMOD_System_GetChannelsPlaying(void *system, int32_t *channels) {
    (void)system;
    int count = 0;
    for (int i = 0; i < MAX_VOICES; i++)
        if (engine.voices[i].active)
            count++;
    if (channels != NULL)
        *channels = count;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetCPUUsage(void *system, float *dsp, float *stream,
                                                float *geometry, float *update, float *total) {
    (void)system;
    if (dsp != NULL)
        *dsp = 1.0f;
    if (stream != NULL)
        *stream = 1.0f;
    if (geometry != NULL)
        *geometry = 0.0f;
    if (update != NULL)
        *update = 1.0f;
    if (total != NULL)
        *total = 3.0f;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_LockDSP(void *system) {
    (void)system;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_UnlockDSP(void *system) {
    (void)system;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetDSPBufferSize(void *system, uint32_t *buffer_length,
                                                     int32_t *num_buffers) {
    (void)system;
    if (buffer_length != NULL)
        *buffer_length = (uint32_t)(engine.buffer_frames > 0 ? engine.buffer_frames : 1024);
    if (num_buffers != NULL)
        *num_buffers = 4;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_SetDSPBufferSize(void *system, uint32_t buffer_length,
                                                     int32_t num_buffers) {
    (void)system;
    (void)buffer_length;
    (void)num_buffers;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetDSPClock(void *system, uint32_t *hi, uint32_t *lo) {
    (void)system;
    static uint32_t frame;
    frame += (uint32_t)engine.buffer_frames;
    if (hi != NULL)
        *hi = 0;
    if (lo != NULL)
        *lo = frame;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_SetOutput(void *system, int32_t output) {
    (void)system;
    (void)output;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_System_GetOutput(void *system, int32_t *output) {
    (void)system;
    if (output != NULL)
        *output = 3;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Debug_SetLevel(int32_t level) {
    (void)level;
    return FMOD_OK;
}

API_EXPORT FMOD_RESULT FMOD_Memory_GetStats(int32_t *current, int32_t *max, int32_t blocking) {
    (void)blocking;
    if (current != NULL)
        *current = 0;
    if (max != NULL)
        *max = 0;
    return FMOD_OK;
}

/* Everything the game never touches still has to exist so that a P/Invoke
 * never turns into an EntryPointNotFoundException. */
#define FMOD_STUB(name)                                                                            \
    API_EXPORT FMOD_RESULT name() { return FMOD_OK; }

/* 229 entry points the game never calls, kept for ABI completeness. */
FMOD_STUB(FMOD_Channel_AddDSP)
FMOD_STUB(FMOD_Channel_Get3DConeOrientation)
FMOD_STUB(FMOD_Channel_Get3DConeSettings)
FMOD_STUB(FMOD_Channel_Get3DCustomRolloff)
FMOD_STUB(FMOD_Channel_Get3DDopplerLevel)
FMOD_STUB(FMOD_Channel_Get3DOcclusion)
FMOD_STUB(FMOD_Channel_Get3DPanLevel)
FMOD_STUB(FMOD_Channel_Get3DSpread)
FMOD_STUB(FMOD_Channel_GetDelay)
FMOD_STUB(FMOD_Channel_GetDSPHead)
FMOD_STUB(FMOD_Channel_GetInputChannelMix)
FMOD_STUB(FMOD_Channel_GetLoopPoints)
FMOD_STUB(FMOD_Channel_GetMemoryInfo)
FMOD_STUB(FMOD_Channel_GetReverbProperties)
FMOD_STUB(FMOD_Channel_GetSpeakerLevels)
FMOD_STUB(FMOD_Channel_GetSpeakerMix)
FMOD_STUB(FMOD_Channel_GetSpectrum)
FMOD_STUB(FMOD_Channel_GetUserData)
FMOD_STUB(FMOD_Channel_GetWaveData)
FMOD_STUB(FMOD_Channel_IsVirtual)
FMOD_STUB(FMOD_Channel_Set3DConeOrientation)
FMOD_STUB(FMOD_Channel_Set3DConeSettings)
FMOD_STUB(FMOD_Channel_Set3DCustomRolloff)
FMOD_STUB(FMOD_Channel_SetDelay)
FMOD_STUB(FMOD_Channel_SetInputChannelMix)
FMOD_STUB(FMOD_Channel_SetReverbProperties)
FMOD_STUB(FMOD_Channel_SetSpeakerLevels)
FMOD_STUB(FMOD_Channel_SetSpeakerMix)
FMOD_STUB(FMOD_ChannelGroup_Get3DOcclusion)
FMOD_STUB(FMOD_ChannelGroup_GetChannel)
FMOD_STUB(FMOD_ChannelGroup_GetGroup)
FMOD_STUB(FMOD_ChannelGroup_GetMemoryInfo)
FMOD_STUB(FMOD_ChannelGroup_GetMute)
FMOD_STUB(FMOD_ChannelGroup_GetName)
FMOD_STUB(FMOD_ChannelGroup_GetNumChannels)
FMOD_STUB(FMOD_ChannelGroup_GetNumGroups)
FMOD_STUB(FMOD_ChannelGroup_GetParentGroup)
FMOD_STUB(FMOD_ChannelGroup_GetPaused)
FMOD_STUB(FMOD_ChannelGroup_GetPitch)
FMOD_STUB(FMOD_ChannelGroup_GetSpectrum)
FMOD_STUB(FMOD_ChannelGroup_GetUserData)
FMOD_STUB(FMOD_ChannelGroup_GetWaveData)
FMOD_STUB(FMOD_ChannelGroup_Override3DAttributes)
FMOD_STUB(FMOD_ChannelGroup_OverrideFrequency)
FMOD_STUB(FMOD_ChannelGroup_OverridePan)
FMOD_STUB(FMOD_ChannelGroup_OverrideReverbProperties)
FMOD_STUB(FMOD_ChannelGroup_OverrideSpeakerMix)
FMOD_STUB(FMOD_ChannelGroup_Release)
FMOD_STUB(FMOD_ChannelGroup_Set3DOcclusion)
FMOD_STUB(FMOD_ChannelGroup_SetUserData)
FMOD_STUB(FMOD_DSP_AddInput)
FMOD_STUB(FMOD_DSP_DisconnectAll)
FMOD_STUB(FMOD_DSP_DisconnectFrom)
FMOD_STUB(FMOD_DSP_GetActive)
FMOD_STUB(FMOD_DSP_GetBypass)
FMOD_STUB(FMOD_DSP_GetDefaults)
FMOD_STUB(FMOD_DSP_GetInfo)
FMOD_STUB(FMOD_DSP_GetInput)
FMOD_STUB(FMOD_DSP_GetMemoryInfo)
FMOD_STUB(FMOD_DSP_GetNumInputs)
FMOD_STUB(FMOD_DSP_GetNumOutputs)
FMOD_STUB(FMOD_DSP_GetNumParameters)
FMOD_STUB(FMOD_DSP_GetOutput)
FMOD_STUB(FMOD_DSP_GetParameterInfo)
FMOD_STUB(FMOD_DSP_GetSpeakerActive)
FMOD_STUB(FMOD_DSP_GetSystemObject)
FMOD_STUB(FMOD_DSP_GetType)
FMOD_STUB(FMOD_DSP_GetUserData)
FMOD_STUB(FMOD_DSP_Release)
FMOD_STUB(FMOD_DSP_Reset)
FMOD_STUB(FMOD_DSP_SetDefaults)
FMOD_STUB(FMOD_DSP_SetSpeakerActive)
FMOD_STUB(FMOD_DSP_SetUserData)
FMOD_STUB(FMOD_DSP_ShowConfigDialog)
FMOD_STUB(FMOD_DSPConnection_GetInput)
FMOD_STUB(FMOD_DSPConnection_GetLevels)
FMOD_STUB(FMOD_DSPConnection_GetMemoryInfo)
FMOD_STUB(FMOD_DSPConnection_GetMix)
FMOD_STUB(FMOD_DSPConnection_GetOutput)
FMOD_STUB(FMOD_DSPConnection_GetUserData)
FMOD_STUB(FMOD_DSPConnection_SetLevels)
FMOD_STUB(FMOD_DSPConnection_SetMix)
FMOD_STUB(FMOD_DSPConnection_SetUserData)
FMOD_STUB(FMOD_Geometry_AddPolygon)
FMOD_STUB(FMOD_Geometry_Flush)
FMOD_STUB(FMOD_Geometry_GetActive)
FMOD_STUB(FMOD_Geometry_GetMaxPolygons)
FMOD_STUB(FMOD_Geometry_GetMemoryInfo)
FMOD_STUB(FMOD_Geometry_GetNumPolygons)
FMOD_STUB(FMOD_Geometry_GetPolygonAttributes)
FMOD_STUB(FMOD_Geometry_GetPolygonNumVertices)
FMOD_STUB(FMOD_Geometry_GetPolygonVertex)
FMOD_STUB(FMOD_Geometry_GetPosition)
FMOD_STUB(FMOD_Geometry_GetRotation)
FMOD_STUB(FMOD_Geometry_GetScale)
FMOD_STUB(FMOD_Geometry_GetUserData)
FMOD_STUB(FMOD_Geometry_Release)
FMOD_STUB(FMOD_Geometry_Save)
FMOD_STUB(FMOD_Geometry_SetActive)
FMOD_STUB(FMOD_Geometry_SetPolygonAttributes)
FMOD_STUB(FMOD_Geometry_SetPolygonVertex)
FMOD_STUB(FMOD_Geometry_SetPosition)
FMOD_STUB(FMOD_Geometry_SetRotation)
FMOD_STUB(FMOD_Geometry_SetScale)
FMOD_STUB(FMOD_Geometry_SetUserData)
FMOD_STUB(FMOD_Reverb_Get3DAttributes)
FMOD_STUB(FMOD_Reverb_GetActive)
FMOD_STUB(FMOD_Reverb_GetMemoryInfo)
FMOD_STUB(FMOD_Reverb_GetUserData)
FMOD_STUB(FMOD_Reverb_SetUserData)
FMOD_STUB(FMOD_Sound_AddSyncPoint)
FMOD_STUB(FMOD_Sound_DeleteSyncPoint)
FMOD_STUB(FMOD_Sound_Get3DConeSettings)
FMOD_STUB(FMOD_Sound_Get3DCustomRolloff)
FMOD_STUB(FMOD_Sound_Get3DMinMaxDistance)
FMOD_STUB(FMOD_Sound_GetLoopPoints)
FMOD_STUB(FMOD_Sound_GetMemoryInfo)
FMOD_STUB(FMOD_Sound_GetMusicChannelVolume)
FMOD_STUB(FMOD_Sound_GetMusicNumChannels)
FMOD_STUB(FMOD_Sound_GetMusicSpeed)
FMOD_STUB(FMOD_Sound_GetNumSubSounds)
FMOD_STUB(FMOD_Sound_GetNumSyncPoints)
FMOD_STUB(FMOD_Sound_GetNumTags)
FMOD_STUB(FMOD_Sound_GetOpenState)
FMOD_STUB(FMOD_Sound_GetSoundGroup)
FMOD_STUB(FMOD_Sound_GetSubSound)
FMOD_STUB(FMOD_Sound_GetSyncPoint)
FMOD_STUB(FMOD_Sound_GetSyncPointInfo)
FMOD_STUB(FMOD_Sound_GetSystemObject)
FMOD_STUB(FMOD_Sound_GetTag)
FMOD_STUB(FMOD_Sound_GetUserData)
FMOD_STUB(FMOD_Sound_GetVariations)
FMOD_STUB(FMOD_Sound_Lock)
FMOD_STUB(FMOD_Sound_ReadData)
FMOD_STUB(FMOD_Sound_SeekData)
FMOD_STUB(FMOD_Sound_Set3DConeSettings)
FMOD_STUB(FMOD_Sound_Set3DCustomRolloff)
FMOD_STUB(FMOD_Sound_SetMusicChannelVolume)
FMOD_STUB(FMOD_Sound_SetMusicSpeed)
FMOD_STUB(FMOD_Sound_SetSoundGroup)
FMOD_STUB(FMOD_Sound_SetSubSound)
FMOD_STUB(FMOD_Sound_SetSubSoundSentence)
FMOD_STUB(FMOD_Sound_SetUserData)
FMOD_STUB(FMOD_Sound_SetVariations)
FMOD_STUB(FMOD_Sound_Unlock)
FMOD_STUB(FMOD_SoundGroup_GetMaxAudible)
FMOD_STUB(FMOD_SoundGroup_GetMaxAudibleBehavior)
FMOD_STUB(FMOD_SoundGroup_GetMemoryInfo)
FMOD_STUB(FMOD_SoundGroup_GetMuteFadeSpeed)
FMOD_STUB(FMOD_SoundGroup_GetName)
FMOD_STUB(FMOD_SoundGroup_GetNumPlaying)
FMOD_STUB(FMOD_SoundGroup_GetNumSounds)
FMOD_STUB(FMOD_SoundGroup_GetSound)
FMOD_STUB(FMOD_SoundGroup_GetSystemObject)
FMOD_STUB(FMOD_SoundGroup_GetUserData)
FMOD_STUB(FMOD_SoundGroup_GetVolume)
FMOD_STUB(FMOD_SoundGroup_Release)
FMOD_STUB(FMOD_SoundGroup_SetMaxAudible)
FMOD_STUB(FMOD_SoundGroup_SetMaxAudibleBehavior)
FMOD_STUB(FMOD_SoundGroup_SetMuteFadeSpeed)
FMOD_STUB(FMOD_SoundGroup_SetUserData)
FMOD_STUB(FMOD_SoundGroup_SetVolume)
FMOD_STUB(FMOD_SoundGroup_Stop)
FMOD_STUB(FMOD_System_AttachFileSystem)
FMOD_STUB(FMOD_System_CreateCodec)
FMOD_STUB(FMOD_System_CreateDSPByPlugin)
FMOD_STUB(FMOD_System_CreateGeometry)
FMOD_STUB(FMOD_System_CreateSoundGroup)
FMOD_STUB(FMOD_System_Get3DNumListeners)
FMOD_STUB(FMOD_System_Get3DSpeakerPosition)
FMOD_STUB(FMOD_System_GetAdvancedSettings)
FMOD_STUB(FMOD_System_GetCDROMDriveName)
FMOD_STUB(FMOD_System_GetChannel)
FMOD_STUB(FMOD_System_GetDriver)
FMOD_STUB(FMOD_System_GetDSPHead)
FMOD_STUB(FMOD_System_GetFileBufferSize)
FMOD_STUB(FMOD_System_GetGeometryOcclusion)
FMOD_STUB(FMOD_System_GetGeometrySettings)
FMOD_STUB(FMOD_System_GetHardwareChannels)
FMOD_STUB(FMOD_System_GetMemoryInfo)
FMOD_STUB(FMOD_System_GetNetworkProxy)
FMOD_STUB(FMOD_System_GetNetworkTimeout)
FMOD_STUB(FMOD_System_GetNumCDROMDrives)
FMOD_STUB(FMOD_System_GetNumPlugins)
FMOD_STUB(FMOD_System_GetOutputByPlugin)
FMOD_STUB(FMOD_System_GetOutputHandle)
FMOD_STUB(FMOD_System_GetPluginHandle)
FMOD_STUB(FMOD_System_GetPluginInfo)
FMOD_STUB(FMOD_System_GetRecordDriverCaps)
FMOD_STUB(FMOD_System_GetRecordDriverInfo)
FMOD_STUB(FMOD_System_GetRecordDriverInfoW)
FMOD_STUB(FMOD_System_GetRecordNumDrivers)
FMOD_STUB(FMOD_System_GetRecordPosition)
FMOD_STUB(FMOD_System_GetReverbAmbientProperties)
FMOD_STUB(FMOD_System_GetSoftwareChannels)
FMOD_STUB(FMOD_System_GetSoundRAM)
FMOD_STUB(FMOD_System_GetSpectrum)
FMOD_STUB(FMOD_System_GetStreamBufferSize)
FMOD_STUB(FMOD_System_GetUserData)
FMOD_STUB(FMOD_System_GetWaveData)
FMOD_STUB(FMOD_System_IsRecording)
FMOD_STUB(FMOD_System_LoadGeometry)
FMOD_STUB(FMOD_System_LoadPlugin)
FMOD_STUB(FMOD_System_PlayDSP)
FMOD_STUB(FMOD_System_RecordStart)
FMOD_STUB(FMOD_System_RecordStop)
FMOD_STUB(FMOD_System_RegisterCodec)
FMOD_STUB(FMOD_System_RegisterDSP)
FMOD_STUB(FMOD_System_RegisterOutput)
FMOD_STUB(FMOD_System_Set3DRolloffCallback)
FMOD_STUB(FMOD_System_Set3DSpeakerPosition)
FMOD_STUB(FMOD_System_SetAdvancedSettings)
FMOD_STUB(FMOD_System_SetCallback)
FMOD_STUB(FMOD_System_SetDriver)
FMOD_STUB(FMOD_System_SetFileBufferSize)
FMOD_STUB(FMOD_System_SetFileSystem)
FMOD_STUB(FMOD_System_SetGeometrySettings)
FMOD_STUB(FMOD_System_SetHardwareChannels)
FMOD_STUB(FMOD_System_SetNetworkProxy)
FMOD_STUB(FMOD_System_SetNetworkTimeout)
FMOD_STUB(FMOD_System_SetOutputByPlugin)
FMOD_STUB(FMOD_System_SetPluginPath)
FMOD_STUB(FMOD_System_SetRecordDriver)
FMOD_STUB(FMOD_System_SetSoftwareChannels)
FMOD_STUB(FMOD_System_SetSoftwareFormat)
FMOD_STUB(FMOD_System_SetStreamBufferSize)
FMOD_STUB(FMOD_System_SetUserData)
FMOD_STUB(FMOD_System_UnloadPlugin)
FMOD_STUB(FMOD_System_UpdateFinished)
