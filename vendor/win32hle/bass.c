/*
 * bass.c - BASS.dll, the 1.x API, on SDL2 audio.
 *
 * The game links BASS 1.x (BASS_StreamPlay / BASS_ChannelSetAttributes /
 * BASS_SamplePlayEx are the 1.x names; 2.x replaced them). Its sounds are
 * 16-bit PCM .wav under Data/Sfx and its music is Ogg Vorbis under Music/, so
 * both formats are decoded once at load time: a RIFF chunk walker for the
 * waves and stb_vorbis (a single public-domain file, no external library to
 * cross-build) for the oggs. A small mixer, driven by SDL's audio callback,
 * sums the active channels into the device.
 *
 * Why not stay silent: the first version of this file accepted every call and
 * retired it immediately (the same shape winmm.c uses for waveOut). That keeps
 * the game's own state machine turning -- it polls BASS_ChannelIsActive to know
 * when to start the next piece -- but the game is then silent, which for a
 * match-3 with a soundtrack and a hit sound per swap is most of the experience.
 *
 * Handles are opaque to the guest, so they are simply indices+1 into g_smp:
 * BASS answers "failure" with 0, and nothing else depends on their value.
 *
 * Signatures are the 1.x ones. The purge counts in RET() are the callee's own:
 * BASS is stdcall, so argc is the number of stack arguments.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>
#include "win32hle.h"

/* Vendored Vorbis decoder. Kept as a .h so CMake's source glob does not build
 * it into a second translation unit: it is a whole implementation, included
 * once, here. Its own warning level is not ours to fix. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#endif
#include "stb_vorbis_impl.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define BASS_ACTIVE_STOPPED 0u
#define BASS_ACTIVE_PLAYING 1u

#define MAX_SAMPLES  256
#define MAX_CHANNELS 32
#define OUT_RATE     44100

/* BASS_CTYPE / BASS_SAMPLE / BASS_CHANNELINFO layouts (1.x). A caller passes a
 * pointer to its own struct, so writing them is what the real DLL does; the
 * sizes below are the 1.x ones and are the smallest any caller can have. */
#define BASS_SAMPLE_SIZE      28u   /* freq,volume,pan,flags,length,max,origres */
#define BASS_CHANNELINFO_SIZE 16u   /* freq,chans,flags,ctype */

/* BASS_SAMPLE flags (1.x) */
#define BASS_SAMPLE_LOOP 0x4u

typedef struct {
    int16_t *pcm;          /* interleaved L,R at `rate` */
    uint32_t frames;       /* sample frames (not bytes) */
    uint32_t rate;
    uint32_t loop;
    uint32_t max;          /* max simultaneous playbacks (0 = unlimited) */
    uint32_t handle;
    int freed;             /* slot recycled by StreamFree */
    float vol;             /* set before the first play, inherited by each channel */
    float pan;
} sample_t;

static sample_t g_smp[MAX_SAMPLES];
static int g_nsmp;

typedef struct {
    int active;
    sample_t *s;
    uint32_t handle;       /* HCHANNEL handed to the guest; unique per playback */
    uint32_t seq;          /* start order, for voice stealing */
    int is_stream;         /* started by StreamPlay (don't steal while SFX exist) */
    double pos;            /* fractional source frame */
    double step;           /* source rate / output rate */
    float vol;             /* 0..1 */
    float pan;             /* -1 left .. +1 right */
    int loop;
} chan_t;

static chan_t g_ch[MAX_CHANNELS];
static uint32_t g_chan_seq;
static uint32_t g_chan_handle = 0x00100001u;   /* above the sample handles (0x0001xxxx) */
static SDL_AudioDeviceID g_dev;
static int g_out_rate = OUT_RATE;

static int bass_trace(void) {
    static int t = -1;
    if (t < 0) t = getenv("BASS_TRACE") != NULL;
    return t;
}

/* ---------------------------------------------------------------- WAV decode */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* Decode a RIFF/WAVE image into interleaved stereo s16. Accepts 8- and 16-bit
 * PCM, mono or stereo, and the WAVE_FORMAT_EXTENSIBLE wrapper around either
 * (its sub-format is PCM when the first two bytes are 1). Every file in this
 * game's Data/Sfx is 16-bit stereo; the rest is here so a stray mono click does
 * not come out as noise. */
static int wav_decode(const uint8_t *d, size_t n, int16_t **out, uint32_t *frames_out, uint32_t *rate_out) {
    if (n < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return 0;
    const uint8_t *fmt = NULL, *data = NULL;
    uint32_t fmt_n = 0, data_n = 0;
    size_t p = 12;
    while (p + 8 <= n) {
        uint32_t sz = rd32(d + p + 4);
        const uint8_t *body = d + p + 8;
        if (p + 8 + sz > n) sz = (uint32_t)(n - p - 8);      /* truncated file: take what is there */
        if (!memcmp(d + p, "fmt ", 4)) { fmt = body; fmt_n = sz; }
        else if (!memcmp(d + p, "data", 4)) { data = body; data_n = sz; }
        p += 8 + ((sz + 1u) & ~1u);
    }
    if (!fmt || fmt_n < 16 || !data) return 0;

    uint32_t tag = rd16(fmt), chans = rd16(fmt + 2), rate = rd32(fmt + 4), bits = rd16(fmt + 14);
    if (tag == 0xFFFE && fmt_n >= 26) tag = rd16(fmt + 24);   /* WAVE_FORMAT_EXTENSIBLE sub-format */
    if (tag != 1 || !chans || !rate || (bits != 8 && bits != 16)) return 0;

    uint32_t bytes_per = bits / 8u;
    uint32_t frames = data_n / (bytes_per * chans);
    if (!frames) return 0;

    int16_t *o = (int16_t *)malloc((size_t)frames * 4);
    if (!o) return 0;
    for (uint32_t i = 0; i < frames; i++) {
        const uint8_t *f = data + (size_t)i * bytes_per * chans;
        int16_t l, r;
        if (bits == 16) {
            l = (int16_t)rd16(f);
            r = (chans > 1) ? (int16_t)rd16(f + 2) : l;
        } else {
            l = (int16_t)((int)f[0] - 128) << 8;             /* unsigned 8-bit */
            r = (chans > 1) ? (int16_t)(((int)f[1] - 128) << 8) : l;
        }
        o[i * 2] = l;
        o[i * 2 + 1] = r;
    }
    *out = o;
    *frames_out = frames;
    *rate_out = rate;
    return 1;
}

/* Decode a WAV or Ogg Vorbis image into interleaved stereo s16. The game keeps
 * both kinds in Data: effect files are 16-bit PCM .wav, the six pieces of music
 * under Music/ are .ogg. */
static int audio_decode(const uint8_t *d, size_t n, int16_t **out, uint32_t *frames_out, uint32_t *rate_out) {
    if (n >= 4 && !memcmp(d, "OggS", 4)) {
        int chans = 0, sr = 0;
        short *pcm = NULL;
        int got = stb_vorbis_decode_memory((const unsigned char *)d, (int)n, &chans, &sr, &pcm);
        if (got <= 0 || !pcm || chans <= 0 || sr <= 0) { free(pcm); return 0; }
        uint32_t frames = (uint32_t)got;
        int16_t *o = (int16_t *)malloc((size_t)frames * 4);
        if (!o) { free(pcm); return 0; }
        for (uint32_t i = 0; i < frames; i++) {
            int16_t l = pcm[(size_t)i * chans];
            int16_t r = chans > 1 ? pcm[(size_t)i * chans + 1] : l;
            o[i * 2] = l;
            o[i * 2 + 1] = r;
        }
        free(pcm);
        *out = o;
        *frames_out = frames;
        *rate_out = (uint32_t)sr;
        return 1;
    }
    return wav_decode(d, n, out, frames_out, rate_out);
}

/* ------------------------------------------------------------------- mixer */
/* --------------------------------------------------------- offline capture
 * BASS_DUMP=<path> writes the mixer's output to a wav file. The WSL box this
 * was developed on has no sound card, so the audio path is verified there by
 * capturing it -- with SDL_AUDIODRIVER=dummy the callback still runs at real
 * time. Capped at a minute so a forgotten run cannot fill the disk. */
static FILE *g_dump;
static uint32_t g_dump_frames;
#define DUMP_MAX_FRAMES (OUT_RATE * 60u)

static void dump_close(void);
static void dump_open(void) {
    const char *p = getenv("BASS_DUMP");
    if (!p || !*p || g_dump) return;
    g_dump = fopen(p, "wb");
    if (!g_dump) { fprintf(stderr, "[bass] cannot write %s\n", p); return; }
    uint8_t h[44];
    memset(h, 0, sizeof h);
    memcpy(h, "RIFF", 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    h[16] = 16; h[20] = 1; h[22] = 2;                       /* PCM, stereo */
    uint32_t rate = (uint32_t)g_out_rate, byterate = (uint32_t)g_out_rate * 4u;
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byterate, 4);
    h[32] = 4; h[34] = 16;                                  /* block align, bits */
    memcpy(h + 36, "data", 4);
    fwrite(h, 1, 44, g_dump);
    atexit(dump_close);
    fprintf(stderr, "[bass] dumping the mix to %s\n", p);
}
static void dump_write(const int16_t *p, int nf) {
    if (!g_dump || g_dump_frames >= DUMP_MAX_FRAMES) return;
    if ((uint32_t)nf > DUMP_MAX_FRAMES - g_dump_frames) nf = (int)(DUMP_MAX_FRAMES - g_dump_frames);
    fwrite(p, 4, (size_t)nf, g_dump);
    g_dump_frames += (uint32_t)nf;
    /* Keep the header honest as we go: the test harness kills the process, so
     * the atexit handler below may never get to run. */
    static int tick;
    if (++tick >= 43) {                              /* ~1 s of 1024-frame callbacks */
        tick = 0;
        uint32_t data = g_dump_frames * 4, riff = data + 36;
        long at = ftell(g_dump);
        fseek(g_dump, 4, SEEK_SET);  fwrite(&riff, 4, 1, g_dump);
        fseek(g_dump, 40, SEEK_SET); fwrite(&data, 4, 1, g_dump);
        fseek(g_dump, at, SEEK_SET);
    }
}
static void dump_close(void) {
    if (!g_dump) return;
    uint32_t data = g_dump_frames * 4, riff = data + 36;
    fseek(g_dump, 4, SEEK_SET);  fwrite(&riff, 4, 1, g_dump);
    fseek(g_dump, 40, SEEK_SET); fwrite(&data, 4, 1, g_dump);
    fclose(g_dump);
    g_dump = NULL;
    fprintf(stderr, "[bass] capture closed: %u frames\n", g_dump_frames);
}

static void mix_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    int16_t *out = (int16_t *)stream;
    int nf = len / 4;                       /* stereo s16 frames */
    memset(out, 0, (size_t)len);

    for (int c = 0; c < MAX_CHANNELS; c++) {
        chan_t *ch = &g_ch[c];
        if (!ch->active || !ch->s) continue;
        sample_t *s = ch->s;
        double pos = ch->pos;
        float pl = ch->pan > 0 ? 1.0f - ch->pan : 1.0f;
        float pr = ch->pan < 0 ? 1.0f + ch->pan : 1.0f;
        int done = 0;

        for (int i = 0; i < nf; i++) {
            if (pos >= (double)s->frames) {
                if (ch->loop) pos -= (double)s->frames;
                else { done = 1; break; }
            }
            uint32_t f = (uint32_t)pos;
            int32_t l = out[i * 2]     + (int32_t)(s->pcm[f * 2]     * ch->vol * pl);
            int32_t r = out[i * 2 + 1] + (int32_t)(s->pcm[f * 2 + 1] * ch->vol * pr);
            if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
            if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
            out[i * 2] = (int16_t)l;
            out[i * 2 + 1] = (int16_t)r;
            pos += ch->step;
        }
        ch->pos = pos;
        if (done) { ch->active = 0; ch->s = NULL; }
    }
    dump_write(out, nf);
}

static void chan_lock(void)   { if (g_dev) SDL_LockAudioDevice(g_dev); }
static void chan_unlock(void) { if (g_dev) SDL_UnlockAudioDevice(g_dev); }

static int dev_open(void) {
    if (g_dev) return 1;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "[bass] SDL audio init: %s\n", SDL_GetError());
        return 0;
    }
    SDL_AudioSpec want, have;
    SDL_memset(&want, 0, sizeof want);
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = mix_cb;
    g_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!g_dev) {
        fprintf(stderr, "[bass] no audio device: %s\n", SDL_GetError());
        return 0;
    }
    g_out_rate = have.freq;
    SDL_PauseAudioDevice(g_dev, 0);
    fprintf(stderr, "[bass] output %d Hz, %d ch\n", have.freq, have.channels);
    return 1;
}

/* ------------------------------------------------------------- handle table */
static sample_t *by_handle(uint32_t h) {
    if (!h) return NULL;
    for (int i = 0; i < g_nsmp; i++)
        if (!g_smp[i].freed && g_smp[i].handle == h) return &g_smp[i];
    return NULL;
}

static uint32_t add_sample(int16_t *pcm, uint32_t frames, uint32_t rate, uint32_t loop, uint32_t max) {
    /* Streams are created and freed as the music changes; recycle their slots
     * instead of leaking them, or the menu would run out of the 256 slots
     * after enough track switches and silently lose all sound. */
    int idx = -1;
    for (int i = 0; i < g_nsmp; i++) if (g_smp[i].freed) { idx = i; break; }
    if (idx < 0) {
        if (g_nsmp >= MAX_SAMPLES) { free(pcm); return 0; }
        idx = g_nsmp++;
    }
    sample_t *s = &g_smp[idx];
    memset(s, 0, sizeof *s);
    s->pcm = pcm;
    s->frames = frames;
    s->rate = rate ? rate : OUT_RATE;
    s->loop = loop;
    s->max = max;
    s->vol = 1.0f;
    s->pan = 0.0f;
    s->handle = 0x00010001u + (uint32_t)idx * 4u;
    return s->handle;
}

/* Load a file the guest names, honouring BASS's offset/length window. */
static uint32_t load_file(const char *guest_path, uint32_t off, uint32_t len, uint32_t loop, uint32_t max, const char *what) {
    char host[1024];
    if (!guest_path || !guest_path[0] || !hle_host_path(guest_path, host, sizeof host)) {
        if (bass_trace() || guest_path) fprintf(stderr, "[bass] %s: cannot open %s\n", what, guest_path ? guest_path : "(null)");
        return 0;
    }
    FILE *f = fopen(host, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long fsz = ftell(f);
    if (fsz <= 0) { fclose(f); return 0; }

    long start = (long)off, end = fsz;
    if (len && start + (long)len < end) end = start + (long)len;
    if (start >= fsz || end <= start) { fclose(f); return 0; }

    size_t n = (size_t)(end - start);
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) { fclose(f); return 0; }
    if (fseek(f, start, SEEK_SET) != 0 || fread(buf, 1, n, f) != n) { free(buf); fclose(f); return 0; }
    fclose(f);

    int16_t *pcm = NULL;
    uint32_t frames = 0, rate = 0;
    int ok = audio_decode(buf, n, &pcm, &frames, &rate);
    free(buf);
    if (!ok) {
        if (bass_trace()) fprintf(stderr, "[bass] %s: %s is neither PCM wav nor ogg vorbis\n", what, guest_path);
        return 0;
    }
    uint32_t h = add_sample(pcm, frames, rate, loop, max);
    if (bass_trace())
        fprintf(stderr, "[bass] %s(%s) -> %08X  %u frames @%u Hz %.2fs%s\n",
                what, guest_path, h, frames, rate, (double)frames / rate, loop ? " loop" : "");
    return h;
}

static uint32_t next_chan_handle(void) {
    uint32_t h = g_chan_handle;
    g_chan_handle += 4u;
    if ((g_chan_handle & 0xFFF00000u) != 0x00100000u) g_chan_handle = 0x00100001u;
    return h;
}

/* Start a channel for `s` and return its new HCHANNEL (0 when it could not
 * start). BASS 1.x hands back a channel handle distinct from the sample
 * handle, and the game is built around that: SamplePlay/SamplePlayEx return
 * values are stored in a per-bank slot table and later passed to
 * ChannelSetAttributes / ChannelStop / ChannelIsActive. Returning a constant
 * (or the sample handle) made every volume update and stop a no-op, so
 * looping/long sounds could never be turned off. */
static uint32_t chan_start(sample_t *s, int is_stream, double start_frame,
                           int have_vol, float vol, int have_pan, float pan, int loop) {
    if (!s || !g_dev) return 0;
    int slot = -1;
    chan_lock();
    /* BASS_SampleLoad(..., max, ...): at most `max` simultaneous voices of
     * one sample; a new play replaces the oldest one. Without this, repeated
     * triggers of the same effect pile up when the game never stops them. */
    if (s->max > 0u) {
        int n = 0, oldest = -1;
        uint32_t oldest_seq = 0xFFFFFFFFu;
        for (int i = 0; i < MAX_CHANNELS; i++)
            if (g_ch[i].active && g_ch[i].s == s) {
                n++;
                if (g_ch[i].seq < oldest_seq) { oldest_seq = g_ch[i].seq; oldest = i; }
            }
        if (n >= (int)s->max && oldest >= 0) slot = oldest;
    }
    if (slot < 0)
        for (int i = 0; i < MAX_CHANNELS; i++) if (!g_ch[i].active) { slot = i; break; }
    if (slot < 0) {
        /* Steal the oldest non-stream voice; only fall back to a stream when
         * every slot is one (the game polls ChannelIsActive on the music
         * stream to drive its track switch, so dropping it ends the score). */
        uint32_t best = 0xFFFFFFFFu;
        for (int i = 0; i < MAX_CHANNELS; i++)
            if (!g_ch[i].is_stream && g_ch[i].seq < best) { best = g_ch[i].seq; slot = i; }
        if (slot < 0) {
            for (int i = 0; i < MAX_CHANNELS; i++)
                if (g_ch[i].seq < best) { best = g_ch[i].seq; slot = i; }
            if (slot < 0) slot = 0;
        }
    }
    chan_t *ch = &g_ch[slot];
    ch->s = s;
    ch->handle = next_chan_handle();
    ch->seq = ++g_chan_seq;
    ch->is_stream = is_stream;
    ch->pos = start_frame > 0.0 ? start_frame : 0.0;
    ch->step = (double)s->rate / (double)g_out_rate;
    ch->vol = have_vol ? vol : s->vol;     /* a volume set before the first play */
    ch->pan = have_pan ? pan : s->pan;
    ch->loop = loop;
    ch->active = 1;
    uint32_t handle = ch->handle;
    float shown_vol = ch->vol, shown_pan = ch->pan;
    int shown_loop = ch->loop;
    chan_unlock();
    if (bass_trace())
        fprintf(stderr, "[bass] play %08X ch=%08X  %u frames %.2fs vol=%.2f pan=%.2f%s%s\n",
                s->handle, handle, s->frames, (double)s->frames / s->rate,
                shown_vol, shown_pan, shown_loop ? " loop" : "",
                is_stream ? " stream" : "");
    return handle;
}

static chan_t *chan_by_handle(uint32_t handle) {
    if (!handle) return NULL;
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (g_ch[i].active && g_ch[i].handle == handle) return &g_ch[i];
    return NULL;
}

static int chan_stop_handle(uint32_t handle) {
    int n = 0;
    if (!handle) return 0;
    chan_lock();
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (g_ch[i].active && g_ch[i].handle == handle) {
            g_ch[i].active = 0;
            g_ch[i].s = NULL;
            n++;
        }
    chan_unlock();
    return n;
}

static int chan_stop_sample(uint32_t handle) {
    int n = 0;
    if (!handle) return 0;
    chan_lock();
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (g_ch[i].active && g_ch[i].s && g_ch[i].s->handle == handle) {
            g_ch[i].active = 0;
            g_ch[i].s = NULL;
            n++;
        }
    chan_unlock();
    return n;
}

/* Active check for a handle: a playback channel handle (what SamplePlay /
 * SamplePlayEx / StreamPlay returned) or a sample/stream handle (the stream
 * functions identify their channel by the stream handle). */
static int sample_playing(uint32_t handle) {
    int playing = 0;
    if (!handle) return 0;
    chan_lock();
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (g_ch[i].active && g_ch[i].s &&
            (g_ch[i].handle == handle || g_ch[i].s->handle == handle)) { playing = 1; break; }
    chan_unlock();
    return playing;
}

/* Resolve a channel handle to its sample when the caller may still be holding
 * the sample/stream handle (channel queries accept both in BASS 1.x). */
static sample_t *sample_of_handle(uint32_t handle) {
    sample_t *s = by_handle(handle);
    if (s) return s;
    sample_t *r = NULL;
    chan_lock();
    chan_t *ch = chan_by_handle(handle);
    if (ch) r = ch->s;
    chan_unlock();
    return r;
}

/* --------------------------------------------------------------- the shims */
static void b_Init(void) {              /* (device, freq, flags, win, clsid) */
    memset(g_ch, 0, sizeof g_ch);
    int ok = dev_open();
    if (ok) dump_open();
    if (bass_trace())
        fprintf(stderr, "[bass] Init(dev=%d freq=%u flags=%u) -> %d\n",
                (int)A32(0), A32(1), A32(2), ok);
    RET(ok ? 1u : 0u, 5);
}
static void b_Free(void) {
    chan_lock();
    memset(g_ch, 0, sizeof g_ch);
    g_nsmp = 0;                          /* handles are dead; the PCM below is leaked with them */
    chan_unlock();
    dump_close();
    RET(1, 0);
}
static void b_Start(void)  { if (g_dev) SDL_PauseAudioDevice(g_dev, 0); RET(1, 0); }
static void b_Pause(void)  { if (g_dev) SDL_PauseAudioDevice(g_dev, 1); RET(1, 0); }

/* --- samples and streams --- */
static void b_SampleLoad(void) {        /* (mem, file, offset, length, max, flags) */
    uint32_t mem = A32(0), off = A32(2), len = A32(3), flags = A32(5);
    if (mem) {
        int16_t *pcm = NULL;
        uint32_t frames = 0, rate = 0;
        if (audio_decode((const uint8_t *)hle_ptr(A32(1)), len, &pcm, &frames, &rate)) {
            RET(add_sample(pcm, frames, rate, flags & BASS_SAMPLE_LOOP, A32(4)), 6);
            return;
        }
        RET(0, 6);
        return;
    }
    uint32_t h = load_file(ASTR(1), off, len, flags & BASS_SAMPLE_LOOP, A32(4), "SampleLoad");
    RET(h, 6);
}
static void b_SamplePlay(void) {        /* (handle) -> HCHANNEL */
    sample_t *s = by_handle(A32(0));
    uint32_t h = chan_start(s, 0, 0.0, 0, 0.0f, 0, 0.0f, s && s->loop);
    RET(h, 1);
}
static void b_SamplePlayEx(void) {      /* (handle, start, loop, max, pan/vol..., ...) - 6 args in BASS 1.x */
    uint32_t sh = A32(0);
    int32_t start = (int32_t)A32(1);
    int32_t a2 = (int32_t)A32(2), a3 = (int32_t)A32(3), a4 = (int32_t)A32(4), a5 = (int32_t)A32(5);
    sample_t *s = by_handle(sh);
    if (bass_trace())
        fprintf(stderr, "[bass] SamplePlayEx(%08X start=%d a2=%d a3=%d a4=%d a5=%d)\n",
                sh, start, a2, a3, a4, a5);
    /* BASS 1.x pushes six dwords: a stdcall callee pops all of them (with 4
     * the guest stack drifted 8 bytes per call, shifting sub_004FFDC0's
     * epilogue and crashing the caller on its next ebx deref).
     * The game passes a2 = -1 for every one-shot cue while its soundtrack is
     * played through StreamPlay, so only a positive loop count or the
     * sample's own BASS_SAMPLE_LOOP flag loops. Reading -1 as "loop forever"
     * left each cue (red-totem blast, no-moves shuffle) looping for the rest
     * of the level and stacking on every trigger. */
    int loop = (s && s->loop) || a2 > 0;
    uint32_t h = chan_start(s, 0, start > 0 ? (double)start : 0.0, 0, 0.0f, 0, 0.0f, loop);
    RET(h, 6);
}
static void b_StreamCreateFile(void) {  /* (mem, file, offset, length, flags) */
    uint32_t mem = A32(0), off = A32(2), len = A32(3);
    if (mem) {
        int16_t *pcm = NULL;
        uint32_t frames = 0, rate = 0;
        if (audio_decode((const uint8_t *)hle_ptr(A32(1)), len, &pcm, &frames, &rate)) {
            RET(add_sample(pcm, frames, rate, 0, 0), 5);
            return;
        }
        RET(0, 5);
        return;
    }
    RET(load_file(ASTR(1), off, len, 0, 0, "StreamCreateFile"), 5);
}
static void b_StreamPlay(void) {        /* (handle, restart, flags) */
    uint32_t h = A32(0);
    sample_t *s = by_handle(h);
    if (A32(1) || !sample_playing(h)) {
        if (A32(1)) chan_stop_sample(h);
        /* BASS_StreamPlay's flags carry the loop request: the game passes
         * BASS_SAMPLE_LOOP (4) for its soundtrack, which previously stopped
         * after one pass. */
        chan_start(s, 1, 0.0, 0, 0.0f, 0, 0.0f, (s && s->loop) || (A32(2) & BASS_SAMPLE_LOOP));
    }
    RET(1, 3);
}
static void b_StreamFree(void) {
    uint32_t h = A32(0);
    chan_stop_sample(h);
    sample_t *s = by_handle(h);
    if (s) {
        chan_lock();
        int in_use = 0;
        for (int i = 0; i < MAX_CHANNELS; i++)
            if (g_ch[i].active && g_ch[i].s == s) in_use = 1;
        sample_t *pcm_owner = s;
        if (!in_use) {
            free(pcm_owner->pcm);
            pcm_owner->pcm = NULL;
            pcm_owner->frames = 0;
            pcm_owner->freed = 1;
        }
        chan_unlock();
        if (bass_trace() && !in_use)
            fprintf(stderr, "[bass] StreamFree(%08X) recycled slot\n", h);
    }
    RET(1, 1);
}

/* --- channel queries --- */
/* BASS_SAMPLE* out: the 1.x structure has plain DWORD volume (0..100) and
 * LONG pan (-100..100) after freq; the game reads the volume back as an int
 * (sub_004FF8F0 writes fistp(float*100) into field 1) and edits it with
 * SampleSetInfo, so floats here would hand it 0x3F800000 as a volume. */
static void b_SampleGetInfo(void) {     /* (handle, info) */
    uint32_t p = A32(1);
    sample_t *s = by_handle(A32(0));
    if (p) {
        memset(hle_ptr(p), 0, BASS_SAMPLE_SIZE);
        MEM32(p)      = s ? s->rate : OUT_RATE;      /* freq */
        MEM32(p + 4)  = s ? (uint32_t)(s->vol * 100.0f + 0.5f) : 100u;   /* volume 0..100 */
        MEM32(p + 8)  = s ? (uint32_t)(int32_t)(s->pan * 100.0f) : 0u;   /* pan -100..100 */
        MEM32(p + 12) = s ? s->loop : 0;             /* flags */
        MEM32(p + 16) = s ? s->frames : 1;           /* length: samples */
        MEM32(p + 20) = 8;                           /* max: simultaneous */
        MEM32(p + 24) = 16;                          /* origres: 16 bit */
    }
    RET(1, 2);
}
static void b_SampleSetInfo(void) {     /* (handle, info) */
    uint32_t p = A32(1);
    sample_t *s = by_handle(A32(0));
    if (s && p) {
        int32_t vol = (int32_t)MEM32(p + 4), pan = (int32_t)MEM32(p + 8);
        s->loop = MEM32(p + 12) & BASS_SAMPLE_LOOP;
        if (vol >= 0) s->vol = vol > 100 ? 1.0f : (float)vol / 100.0f;
        if (pan >= -100 && pan <= 100) s->pan = (float)pan / 100.0f;
    }
    RET(1, 2);
}

/* BASS_CHANNELINFO* out: the sample's own rate, so the game's duration maths
 * matches what is playing. A zeroed struct would make it compute a negative
 * playback rate. */
static void b_ChannelGetInfo(void) {    /* (handle, info) */
    uint32_t p = A32(1);
    sample_t *s = sample_of_handle(A32(0));
    if (p) {
        memset(hle_ptr(p), 0, BASS_CHANNELINFO_SIZE);
        MEM32(p)      = s ? s->rate : OUT_RATE;      /* freq */
        MEM32(p + 4)  = 2;                           /* chans */
        MEM32(p + 8)  = 0;                           /* flags */
        MEM32(p + 12) = 0x10000u;                    /* ctype: BASS_CTYPE_STREAM_WAV */
    }
    RET(1, 2);
}
/* The game polls this to decide when the current piece is over and the next
 * one starts, so it has to report what the mixer really is doing. Accepts a
 * playback channel handle as well as a sample/stream handle. */
static void b_ChannelIsActive(void) {   /* (handle) */
    uint32_t h = A32(0);
    RET(sample_playing(h) ? BASS_ACTIVE_PLAYING : BASS_ACTIVE_STOPPED, 1);
}
/* A playback channel handle stops just that voice; a sample/stream handle
 * stops every active channel of that sample (how the game stops/frees its
 * music stream, whose handle doubles as its channel handle). */
static void b_ChannelStop(void) {
    uint32_t h = A32(0);
    if (!chan_stop_handle(h)) chan_stop_sample(h);
    RET(1, 1);
}

/* (handle, freq, volume, pan). BASS 1.x takes volume 0..100 and pan -100..100;
 * some callers pass the 2.x fixed-point scale (0..10000) instead, so anything
 * above 100 is read that way rather than clamped to full volume. Both accept
 * -101 for "leave unchanged" (the game passes pan = -101 on every volume
 * update). A channel handle from SamplePlay/SamplePlayEx addresses that one
 * voice; a sample/stream handle addresses the sample defaults and all of its
 * active voices. */
static void b_ChannelSetAttributes(void) {
    uint32_t h = A32(0);
    int32_t vol = (int32_t)A32(2), pan = (int32_t)A32(3);
    int have_vol = vol != -101;
    int have_pan = pan != -101;
    float v = 0.0f, pn = 0.0f;
    if (have_vol) {
        v = vol > 100 ? (float)vol / 10000.0f : (float)vol / 100.0f;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
    }
    if (have_pan) {
        pn = pan > 100 ? (float)pan / 10000.0f : (float)pan / 100.0f;
        if (pn < -1) pn = -1;
        if (pn > 1) pn = 1;
    }

    chan_lock();
    int matched = 0;
    for (int i = 0; i < MAX_CHANNELS; i++) {
        chan_t *ch = &g_ch[i];
        if (ch->active && ch->handle == h) {
            if (have_vol) ch->vol = v;
            if (have_pan) ch->pan = pn;
            matched = 1;
            break;
        }
    }
    if (!matched) {
        sample_t *s = by_handle(h);
        if (s) {                                 /* set before the first play: inherited */
            if (have_vol) s->vol = v;
            if (have_pan) s->pan = pn;
        }
        for (int i = 0; i < MAX_CHANNELS; i++)
            if (g_ch[i].active && g_ch[i].s && g_ch[i].s->handle == h) {
                if (have_vol) g_ch[i].vol = v;
                if (have_pan) g_ch[i].pan = pn;
            }
    }
    chan_unlock();

    if (bass_trace())
        fprintf(stderr, "[bass] SetAttr(%08X freq=%u vol=%d pan=%d) -> %.2f%s%s\n",
                h, A32(1), vol, pan, v, have_vol ? "" : " (vol unchanged)",
                have_pan ? "" : " (pan unchanged)");
    RET(1, 4);
}
static void b_ChannelGetData(void) {    /* (handle, buffer, length) */
    RET(0, 3);                          /* the mixer owns the output; nothing to hand back */
}

/* QWORD results are edx:eax; RET only writes eax, so set edx first. */
static void b_StreamGetLength(void) {   /* (handle) */
    sample_t *s = by_handle(A32(0));
    uint64_t bytes = s ? (uint64_t)s->frames * 4u : 0;   /* stereo s16 */
    g_edx = (uint32_t)(bytes >> 32);
    RET((uint32_t)bytes, 1);
}
static void b_ChannelGetPosition(void) { /* (handle) */
    uint32_t h = A32(0);
    uint64_t bytes = 0;
    chan_lock();
    chan_t *ch = chan_by_handle(h);
    if (ch) {
        bytes = (uint64_t)(ch->pos * 4.0);
    } else {
        for (int i = 0; i < MAX_CHANNELS; i++)
            if (g_ch[i].active && g_ch[i].s && g_ch[i].s->handle == h) {
                bytes = (uint64_t)(g_ch[i].pos * 4.0);
                break;
            }
    }
    chan_unlock();
    g_edx = (uint32_t)(bytes >> 32);
    RET((uint32_t)bytes, 1);
}
/* double in st0. There is no helper outside lifted code for pushing onto the
 * guest's x87 stack, and this build uses the plain array model (g_st[8],
 * g_fp_top) rather than RECOMP_X87_RING, so do the push by hand like
 * fp_push_impl does. pos is a QWORD in edx:eax order on the stack. */
static void b_ChannelBytes2Seconds(void) {   /* (handle, pos:lo, pos:hi) */
    sample_t *s = sample_of_handle(A32(0));
    uint64_t pos = ((uint64_t)A32(2) << 32) | A32(1);
    double secs = s && s->rate ? (double)pos / ((double)s->rate * 4.0) : 0.0;
#ifndef RECOMP_X87_RING
    for (int i = 7; i > 0; --i) g_st[i] = g_st[i - 1];
    g_st[0] = secs;
    g_fp_top++;
#endif
    RET(0, 3);
}

const win32hle_shim win32hle_bass[] = {
    { "BASS_Init",                  b_Init },
    { "BASS_Free",                  b_Free },
    { "BASS_Start",                 b_Start },
    { "BASS_Pause",                 b_Pause },
    { "BASS_SampleLoad",            b_SampleLoad },
    { "BASS_SamplePlay",            b_SamplePlay },
    { "BASS_SamplePlayEx",          b_SamplePlayEx },
    { "BASS_SampleGetInfo",         b_SampleGetInfo },
    { "BASS_SampleSetInfo",         b_SampleSetInfo },
    { "BASS_StreamCreateFile",      b_StreamCreateFile },
    { "BASS_StreamPlay",            b_StreamPlay },
    { "BASS_StreamFree",            b_StreamFree },
    { "BASS_StreamGetLength",       b_StreamGetLength },
    { "BASS_ChannelStop",           b_ChannelStop },
    { "BASS_ChannelSetAttributes",  b_ChannelSetAttributes },
    { "BASS_ChannelGetData",        b_ChannelGetData },
    { "BASS_ChannelGetPosition",    b_ChannelGetPosition },
    { "BASS_ChannelIsActive",       b_ChannelIsActive },
    { "BASS_ChannelGetInfo",        b_ChannelGetInfo },
    { "BASS_ChannelBytes2Seconds",  b_ChannelBytes2Seconds },
    { 0, 0 }
};
