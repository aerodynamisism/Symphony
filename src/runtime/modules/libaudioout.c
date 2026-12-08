/* libSceAudioOut: the port Wwise opens before it will run the sound engine.
 *
 * Why this file exists, measured rather than assumed: the guest's platform audio
 * layer (guest 0x701e30) calls `sceAudioOutInit` and then
 *
 *   0x701f02  mov 0x48(%rbx),%edi    ; user id
 *   0x701eff  mov 0x44(%rbx),%esi    ; port type
 *   0x701f05  xor %edx,%edx          ; index
 *   0x701f07  mov $0x400,%ecx        ; length, 1024 samples
 *   0x701f0c  mov $0xbb80,%r8d       ; 48000 Hz
 *   0x701f12  call sceAudioOutOpen
 *   0x701f17  mov %eax,0x40(%rbx)    ; the handle it keeps
 *   0x701f1a  test %eax,%eax
 *   0x701f1c  jle  0x7020ad          ; <= 0 is a failure: init is abandoned
 *
 * With this port answering the unimplemented-import 0 the `jle` was taken, the
 * audio backend was never constructed, and Wwise later used a NULL engine base
 * (the fault at guest 0x6b7e95, address 0x8c0, recorded in BOOTLOG (v)). So the
 * handle must be a positive value that this file can decode again, and the rest
 * of the surface must behave like a real port instead of a stub.
 *
 * Handle layout and error numbers follow the public library behaviour (the
 * OrbisAudioOut port model): handle = 0x20000000 | (port_type << 16) | port_id,
 * with port_id in the low byte and port_type in bits 16..23, exactly as
 * shadPS4's audioout.cpp encodes it (`handle = (_type << 16) | port_id |
 * 0x20000000`). Nothing beyond what the guest passes is invented: the length and
 * sample rate are the engine's own (1024 @ 48000), and the output call paces
 * itself with that length so the engine's audio thread runs at the rate the
 * hardware would, instead of spinning.
 */
#include "runtime/modules.h"
#include "runtime/modules/libaudioout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#define P2_AUDIO_OUT_HANDLE_TAG 0x20000000u
#define P2_AUDIO_OUT_MAX_PORTS 8
#define P2_AUDIO_OUT_SAMPLE_RATE 48000u

/* Orbis audio-out error numbers, as the public library defines them. */
#define P2_AUDIO_OUT_OK 0u
#define P2_AUDIO_OUT_ERROR_INVALID_PORT 0x80260003u
#define P2_AUDIO_OUT_ERROR_PORT_FULL 0x80260005u
#define P2_AUDIO_OUT_ERROR_INVALID_SIZE 0x80260006u
#define P2_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ 0x80260008u
#define P2_AUDIO_OUT_ERROR_INVALID_PORT_TYPE 0x8026000Au
#define P2_AUDIO_OUT_ERROR_ALREADY_INIT 0x8026000Eu
#define P2_AUDIO_OUT_ERROR_NOT_INIT 0x8026000Fu
#define P2_AUDIO_OUT_ERROR_INVALID_POINTER 0x80260004u

typedef struct {
    int used;
    unsigned port_type;
    unsigned length; /* samples, the value the guest gave sceAudioOutOpen */
    unsigned rate;   /* Hz */
    unsigned format; /* the data format the guest asked for, bits 0..7 of param */
    double deadline; /* when the last buffer handed to the device finishes playing */
} p2_audio_out_port;

static p2_audio_out_port g_ports[P2_AUDIO_OUT_MAX_PORTS];
static int g_audio_out_initialized;

/* The host sink, behind P2_AUDIO_WAV=<path>. The guest's submitted buffers are the only
 * input: every buffer handed to sceAudioOutOutput/sceAudioOutOutputs is measured (peak and
 * RMS, in the sample domain the guest used) and written to the path as canonical WAV, with
 * the port's own rate and channel count. Nothing is synthesized -- if the guest submits
 * silence the file is silent and the measured peak says so.
 *
 * The port's pacing (audio_out_pace) is untouched, so guest timing is identical whether or
 * not the sink is on: the sink only copies bytes the port already accepted. */
static void p2_audio_sink_write(const p2_audio_out_port *p, uint64_t ptr);
static void p2_audio_sink_finish(void);

/* The host output device, behind P2_AUDIO_DEVICE=alsa. Opened through dlopen so the port keeps
 * no new link dependency and still runs on a host without ALSA (the flag then reports exactly
 * what could not be opened instead of failing the run). The guest's buffers are downmixed to
 * interleaved stereo S16_LE and handed to the device with the normal blocking write path; the
 * port pacing above is untouched. */
static void p2_audio_device_write(const p2_audio_out_port *p, uint64_t ptr);
static void p2_audio_device_finish(void);

static int audio_out_trace(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_TRIE_DBG");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

/* Decodes a handle this file produced. Returns NULL for anything else, which is
 * how a bad handle turns into an error instead of a guess. */
static p2_audio_out_port *port_of(uint64_t handle)
{
    if ((handle & ~0xFFFFFFFFull) != 0 || (uint32_t)handle >> 24 != P2_AUDIO_OUT_HANDLE_TAG >> 24)
        return NULL;
    unsigned port_id = (unsigned)(handle & 0xFF);
    if (port_id >= P2_AUDIO_OUT_MAX_PORTS)
        return NULL;
    p2_audio_out_port *p = &g_ports[port_id];
    if (!p->used || p->port_type != ((handle >> 16) & 0xFF))
        return NULL;
    return p;
}

/* sceAudioOutInit() -> 0, or 0x8026000e when it is already initialised. The
 * guest treats both as success (guest 0x701e55..0x701e6e). */
static uint64_t h_audio_out_init(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (g_audio_out_initialized)
        return P2_AUDIO_OUT_ERROR_ALREADY_INIT;
    g_audio_out_initialized = 1;
    if (audio_out_trace())
        fprintf(stderr, "[audio] sceAudioOutInit -> 0\n");
    return P2_AUDIO_OUT_OK;
}

/* sceAudioOutOpen(user_id, port_type, index, length, sample_rate, param) -> handle */
static uint64_t h_audio_out_open(uint64_t user_id, uint64_t port_type, uint64_t index,
                                 uint64_t length, uint64_t sample_rate, uint64_t param)
{
    (void)user_id;
    (void)index;
    if (audio_out_trace())
        fprintf(stderr,
                "[audio] sceAudioOutOpen(user 0x%llx, type 0x%llx, index %llu, len %llu, rate %llu, "
                "param 0x%llx)\n",
                (unsigned long long)user_id, (unsigned long long)port_type,
                (unsigned long long)index, (unsigned long long)length,
                (unsigned long long)sample_rate, (unsigned long long)param);
    if (!g_audio_out_initialized)
        return P2_AUDIO_OUT_ERROR_NOT_INIT;
    if (length == 0 || length > 2048 || (length & 0xFF) != 0)
        return P2_AUDIO_OUT_ERROR_INVALID_SIZE;
    if (sample_rate != P2_AUDIO_OUT_SAMPLE_RATE)
        return P2_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ;
    if (port_type > 0xFF)
        return P2_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;

    for (unsigned i = 0; i < P2_AUDIO_OUT_MAX_PORTS; i++) {
        p2_audio_out_port *p = &g_ports[i];
        if (p->used)
            continue;
        p->used = 1;
        p->port_type = (unsigned)port_type;
        p->length = (unsigned)length;
        p->rate = (unsigned)sample_rate;
        p->format = (unsigned)(param & 0xFF);
        uint32_t handle = P2_AUDIO_OUT_HANDLE_TAG | ((uint32_t)port_type << 16) | i;
        if (audio_out_trace())
            fprintf(stderr, "[audio] sceAudioOutOpen -> handle 0x%x (port %u, %u samples @ %u Hz)\n",
                    handle, i, p->length, p->rate);
        return handle;
    }
    return P2_AUDIO_OUT_ERROR_PORT_FULL;
}

/* One output call hands the port `length` samples. The port has no device, so
 * the samples are consumed and the call is paced by the port's own length and
 * rate: that is what keeps the engine's audio thread from spinning while the
 * rest of the game runs. */
/* A real port has a queue depth: sceAudioOutOutput hands a buffer to the device
 * and returns, and only the *next* call waits when the queue is full. Sleeping
 * for the whole buffer inside the call is not that: the guest calls it while
 * holding the port's own mutex (0x70263c lock, output, 0x70266b unlock), so a
 * 21 ms sleep there blocks the thread that sets the port's completion event and
 * the engine stalls in the matching wait (sceKernelWaitEventFlag(0x2, 1, 0x12)
 * from guest 0x7016bf, 2026-12-05). Two buffers of look-ahead is the depth this
 * paces to: the audio thread may run that far ahead of the sample clock and then
 * sleeps the difference. */
static void audio_out_pace(p2_audio_out_port *p)
{
    if (!p->rate)
        return;
    double seconds = (double)p->length / (double)p->rate;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double now_s = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
    if (p->deadline < now_s)
        p->deadline = now_s;
    p->deadline += seconds;
    double ahead = p->deadline - now_s;
    if (ahead <= 2.0 * seconds)
        return;
    double wait = ahead - 2.0 * seconds;
    struct timespec ts;
    ts.tv_sec = (time_t)wait;
    ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) == -1) {
        /* interrupted by a signal: finish the remaining time */
    }
}

/* sceAudioOutOutput(handle, const void *ptr) -> 0 */
static uint64_t h_audio_out_output(uint64_t handle, uint64_t buffer, uint64_t c, uint64_t d,
                                   uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_audio_out_port *p = port_of(handle);
    if (!p)
        return P2_AUDIO_OUT_ERROR_INVALID_PORT;
    if (!buffer || !p2_hle_guest_pointer(buffer, 1))
        return P2_AUDIO_OUT_ERROR_INVALID_POINTER;
    p2_audio_sink_write(p, buffer);
    audio_out_pace(p);
    p2_audio_device_write(p, buffer);
    if (audio_out_trace()) {
        static unsigned calls;
        if (calls++ < 4)
            fputs("[audio] sceAudioOutOutput -> 0\n", stderr);
    }
    return P2_AUDIO_OUT_OK;
}

/* sceAudioOutOutputs(handle, const void *const *ptrs, unsigned count) -> 0 */
/* sceAudioOutOutputs(const SceAudioOutOutputParam *params, uint32_t num):
 * `params` is an array of { int32_t handle; const void *ptr; } entries (16 bytes
 * each), and `num` is how many. The guest passes exactly that shape --
 * `sceAudioOutOutputs(0x7fa5a2133da0, 0x1)` from guest 0x702402, a heap pointer
 * and a count -- and reading slot 1 as a handle made every call answer
 * 0x80260003 (invalid port), i.e. an audio path that was never served. */
static uint64_t h_audio_out_outputs(uint64_t params, uint64_t count, uint64_t c, uint64_t d,
                                    uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!count || count > 16 || !p2_hle_guest_pointer(params, count * 16))
        return P2_AUDIO_OUT_ERROR_INVALID_POINTER;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t entry = params + i * 16;
        uint32_t handle = *(const uint32_t *)(uintptr_t)entry;
        uint64_t ptr = *(const uint64_t *)(uintptr_t)(entry + 8);
        p2_audio_out_port *p = port_of(handle);
        if (!p)
            return P2_AUDIO_OUT_ERROR_INVALID_PORT;
        if (ptr && !p2_hle_guest_pointer(ptr, p->length * 4))
            return P2_AUDIO_OUT_ERROR_INVALID_POINTER;
        if (ptr)
            p2_audio_sink_write(p, ptr);
        if (ptr)
            p2_audio_device_write(p, ptr);
        if (audio_out_trace())
            fprintf(stderr, "[audio] sceAudioOutOutputs[%llu]: handle 0x%x, %u sample(s) at 0x%llx\n",
                    (unsigned long long)i, handle, p->length, (unsigned long long)ptr);
        audio_out_pace(p);
    }
    return P2_AUDIO_OUT_OK;
}

/* sceAudioOutClose(int handle) -> 0, NID 0xB35FFFB84F66045C.
 *
 * Measured 2026-12-08 (kz): this was the **only** unimplemented import left in a normal run --
 * `[boot] unimplemented 1 call(s): libSceAudioOut NID 0xb35fffb84f66045c, first from guest
 * 0x8e4db8`, with a second call site returning to guest 0x702402 inside the Wwise audio thread
 * `AK::LibAudioOut` (0x407023fd: `rdi=[rbp-0x38]`, `esi=ebx`, guarded by `test ebx,ebx`).
 *
 * The pair is fixed here from two references that agree: fpPS4 `ps4libdoc.pas:54808`
 * (`(i:$B35FFFB84F66045C;n:'sceAudioOutClose')`) and GPCS4 `sce_audioout_export.cpp:11`
 * (`{ 0xB35FFFB84F66045C, "sceAudioOutClose", ... }`). The name this runtime printed for it before
 * (`sceAudioOutOutputs`) came from the fallback name table, not from the guest, and was wrong:
 * `sceAudioOutOutputs` is 0xC373DD6924D2C061 and has its own implementation below. shadPS4 names
 * the same pair `w3PdaSTSwGE` and GPCS4's export table is byte-identical on the NID.
 *
 * Semantics: the port stops accepting output. The buffers already handed to this runtime are
 * still being paced by `audio_out_pace`, so the close waits for the port's outstanding
 * look-ahead to finish before releasing the slot -- that is what "close" means to the caller,
 * which reuses the port id afterwards -- and then clears the slot so a later sceAudioOutOpen
 * can take it. A handle this file did not produce is INVALID_PORT, the same error every other
 * entry point gives.
 */
static uint64_t h_audio_out_close(uint64_t handle, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_audio_out_port *p = port_of(handle);
    if (!p)
        return P2_AUDIO_OUT_ERROR_INVALID_PORT;
    /* Let what is already queued finish: the deadline is when the last buffer handed over
     * ends. Without this a close that follows a burst of output cuts the tail of the sound
     * that was already accepted, which no caller can detect. */
    if (p->rate) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double now_s = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        double wait = p->deadline - now_s;
        /* Bounded by two buffers: a close must not stall shutdown on a clock that stopped. */
        double cap = 2.0 * (double)p->length / (double)p->rate;
        if (wait > cap)
            wait = cap;
        if (wait > 0.0) {
            struct timespec ts;
            ts.tv_sec = (time_t)wait;
            ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
            while (nanosleep(&ts, &ts) == -1) {
                /* interrupted by a signal: finish the remaining time */
            }
        }
    }
    if (audio_out_trace())
        fprintf(stderr, "[audio] sceAudioOutClose(0x%x) -> 0\n", (unsigned)(uint32_t)handle);
    p->used = 0;
    p->port_type = 0;
    p->length = 0;
    p->rate = 0;
    p->format = 0;
    p->deadline = 0.0;
    return P2_AUDIO_OUT_OK;
}

/* Channels a data format carries, from the public OrbisAudioOut format list:
 * 0 S16 mono, 1 S16 stereo, 2 S16 8ch, 3 float mono, 4 float stereo, 5 float 8ch,
 * 6 S16 8ch std, 7 float 8ch std. */
static unsigned format_channels(unsigned format)
{
    switch (format) {
    case 0:
    case 3:
        return 1;
    case 1:
    case 4:
        return 2;
    default:
        return 8;
    }
}

void p2_audio_out_format_info(unsigned format, unsigned *channels, unsigned *bits)
{
    unsigned ch;
    switch (format) {
    case 0:
    case 3:
        ch = 1;
        break;
    case 1:
    case 4:
        ch = 2;
        break;
    case 2:
    case 5:
    case 6:
    case 7:
        ch = 8;
        break;
    default:
        ch = 0; /* outside the public list: the caller rejects it instead of guessing */
        break;
    }
    if (channels)
        *channels = ch;
    /* Width is not "format >= 3": format 6 (S16 8ch std) is 16-bit even though it sits above
     * the float formats in the list. 3, 4, 5 and 7 are the IEEE float ones. */
    if (bits) {
        int is_float = (format == 3 || format == 4 || format == 5 || format == 7);
        *bits = ch ? (is_float ? 32u : 16u) : 0u;
    }
}

static void wav_put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void wav_put16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

void p2_audio_wav_header(unsigned char *out, unsigned rate, unsigned channels, unsigned bits,
                         unsigned data_bytes)
{
    unsigned width = bits == 32 ? 4u : 2u;
    unsigned block = channels * width;
    memcpy(out + 0, "RIFF", 4);
    wav_put32(out + 4, 36u + data_bytes);
    memcpy(out + 8, "WAVEfmt ", 8);
    wav_put32(out + 16, 16u);
    wav_put16(out + 20, bits == 32 ? 3u : 1u); /* 3 = IEEE float, 1 = PCM */
    wav_put16(out + 22, (uint16_t)channels);
    wav_put32(out + 24, rate);
    wav_put32(out + 28, rate * block);
    wav_put16(out + 32, (uint16_t)block);
    wav_put16(out + 34, (uint16_t)bits);
    memcpy(out + 36, "data", 4);
    wav_put32(out + 40, data_bytes);
}

/* The sink's own state. `state` is -1 until the environment is read once, so the getenv is
 * not on the per-buffer path after the first call. */
typedef struct {
    int state;
    int reported;
    FILE *f;
    char path[512];
    unsigned rate;
    unsigned channels;
    unsigned bits;
    unsigned long long bytes;
    unsigned long long cap_bytes;
    unsigned long long frames;
    unsigned long long buffers;
    double peak;
    double sumsq;
} p2_audio_sink;

static p2_audio_sink g_sink = {-1, 0, NULL, {0}, 0, 0, 0, 0, 0, 0, 0, 0.0, 0.0};

/* Guest audio threads and the runner's shutdown both reach the sink. Without this, the shutdown could
 * close the file while a writer held it, and the writer would then see a NULL stream, reopen the path
 * with "wb" and truncate the artifact it had just finished (measured: a 30 MB capture left at 458 KB). */
static pthread_mutex_t g_sink_lock = PTHREAD_MUTEX_INITIALIZER;

/* Set by p2_audio_out_shutdown before either consumer finalises, so both stop at the same buffer and
 * the submitted count, the device count and the artifact describe the same set of buffers. */
static int g_audio_closing;

static void p2_audio_sink_close(void)
{
    if (!g_sink.f)
        return;
    unsigned char hdr[P2_AUDIO_WAV_HEADER_SIZE];
    p2_audio_wav_header(hdr, g_sink.rate, g_sink.channels, g_sink.bits,
                        (unsigned)g_sink.bytes);
    if (fseek(g_sink.f, 0, SEEK_SET) == 0)
        fwrite(hdr, 1, sizeof hdr, g_sink.f);
    fclose(g_sink.f);
    g_sink.f = NULL;
}

static void p2_audio_sink_finish(void)
{
    pthread_mutex_lock(&g_sink_lock);
    int was_on = g_sink.state == 1 && !g_sink.reported;
    g_sink.state = 0; /* a writer still queued on the lock returns instead of reopening the path */
    p2_audio_sink_close();
    if (!was_on) {
        pthread_mutex_unlock(&g_sink_lock);
        return;
    }
    g_sink.reported = 1;
    double rms = g_sink.frames ? sqrt(g_sink.sumsq / (double)g_sink.frames) : 0.0;
    fprintf(stderr,
            "[audio] sink %s: %llu buffer(s), %llu frame(s), %u Hz, %u channel(s), %u-bit, "
            "peak %.6f, rms %.6f, %llu data byte(s)\n",
            g_sink.path, g_sink.buffers, g_sink.frames, g_sink.rate, g_sink.channels,
            g_sink.bits, g_sink.peak, rms, g_sink.bytes);
    pthread_mutex_unlock(&g_sink_lock);
}

/* Consumes one buffer the port accepted: measures it in the guest's own sample domain and
 * appends it to the WAV. Returns silently when P2_AUDIO_WAV is unset, so a normal run is
 * unchanged, and stops growing the file past a 60 s ceiling. */
static void p2_audio_sink_write_locked(const p2_audio_out_port *p, uint64_t ptr);

static void p2_audio_sink_write(const p2_audio_out_port *p, uint64_t ptr)
{
    pthread_mutex_lock(&g_sink_lock);
    p2_audio_sink_write_locked(p, ptr);
    pthread_mutex_unlock(&g_sink_lock);
}

static void p2_audio_sink_write_locked(const p2_audio_out_port *p, uint64_t ptr)
{
    if (g_audio_closing)
        return;
    if (g_sink.state < 0) {
        const char *path = getenv("P2_AUDIO_WAV");
        g_sink.state = (path && *path) ? 1 : 0;
        if (g_sink.state == 1) {
            snprintf(g_sink.path, sizeof g_sink.path, "%s", path);
            atexit(p2_audio_sink_finish);
        }
    }
    if (g_sink.state != 1)
        return;

    unsigned channels = 0, bits = 0;
    p2_audio_out_format_info(p->format, &channels, &bits);
    if (!channels || !bits || !p->length || !p->rate)
        return;
    unsigned long long bytes = (unsigned long long)p->length * channels * (bits / 8);
    if (!p2_hle_guest_pointer(ptr, bytes))
        return;

    if (!g_sink.f) {
        g_sink.f = fopen(g_sink.path, "wb");
        if (!g_sink.f) {
            g_sink.state = 0;
            fprintf(stderr, "[audio] sink: cannot open %s\n", g_sink.path);
            return;
        }
        g_sink.rate = p->rate;
        g_sink.channels = channels;
        g_sink.bits = bits;
        g_sink.cap_bytes = (unsigned long long)p->rate * channels * (bits / 8) * 60ull;
        unsigned char hdr[P2_AUDIO_WAV_HEADER_SIZE];
        p2_audio_wav_header(hdr, g_sink.rate, g_sink.channels, g_sink.bits, 0);
        fwrite(hdr, 1, sizeof hdr, g_sink.f);
    }
    if (bytes > g_sink.cap_bytes - g_sink.bytes)
        return;

    unsigned long long n = (unsigned long long)p->length * channels;
    double peak = 0.0;
    double sumsq = 0.0;
    if (bits == 32) {
        const float *s = (const float *)(uintptr_t)ptr;
        for (unsigned long long i = 0; i < n; i++) {
            double v = (double)s[i];
            double a = v < 0.0 ? -v : v;
            if (a > peak)
                peak = a;
            sumsq += v * v;
        }
    } else {
        const int16_t *s = (const int16_t *)(uintptr_t)ptr;
        for (unsigned long long i = 0; i < n; i++) {
            double v = (double)s[i] / 32768.0;
            double a = v < 0.0 ? -v : v;
            if (a > peak)
                peak = a;
            sumsq += v * v;
        }
    }
    if (peak > g_sink.peak)
        g_sink.peak = peak;
    g_sink.sumsq += sumsq;
    g_sink.frames += p->length;
    fwrite((const void *)(uintptr_t)ptr, 1, (size_t)bytes, g_sink.f);
    g_sink.bytes += bytes;
    g_sink.buffers++;

    /* Patch the sizes after every buffer and emit a running level line, so the artifact is a
     * valid WAV and the measured levels reach the log even when the runner ends the process
     * without running atexit (the harness stops at its timeout). 44 bytes per buffer against
     * 21 ms of audio is nothing, and it keeps the file honest if the run is killed. */
    unsigned char hdr[P2_AUDIO_WAV_HEADER_SIZE];
    p2_audio_wav_header(hdr, g_sink.rate, g_sink.channels, g_sink.bits,
                        (unsigned)g_sink.bytes);
    if (fseek(g_sink.f, 0, SEEK_SET) == 0) {
        fwrite(hdr, 1, sizeof hdr, g_sink.f);
        fseek(g_sink.f, 0, SEEK_END);
    }
    if (g_sink.buffers == 1 || g_sink.buffers % 250 == 0) {
        double rms = g_sink.frames ? sqrt(g_sink.sumsq / (double)g_sink.frames) : 0.0;
        fprintf(stderr,
                "[audio] sink: %llu buffer(s), %llu frame(s), %u Hz, %u ch, %u-bit, peak "
                "%.6f, rms %.6f, %llu byte(s)\n",
                g_sink.buffers, g_sink.frames, g_sink.rate, g_sink.channels, g_sink.bits,
                g_sink.peak, rms, g_sink.bytes);
    }
}

void p2_audio_downmix_stereo(const void *src, unsigned channels, unsigned bits, int16_t *dst,
                             unsigned frames)
{
    if (!dst || !src || !frames)
        return;
    if (channels == 0 || bits == 0) {
        memset(dst, 0, (size_t)frames * 2u * sizeof(int16_t));
        return;
    }
    const unsigned left = 0;
    const unsigned right = channels >= 2 ? 1 : 0;
    if (bits == 32) {
        const float *s = (const float *)src;
        for (unsigned i = 0; i < frames; i++) {
            for (unsigned c = 0; c < 2; c++) {
                float v = s[(size_t)i * channels + (c ? right : left)];
                if (!(v == v)) /* NaN would poison the clamp */
                    v = 0.0f;
                if (v > 1.0f)
                    v = 1.0f;
                else if (v < -1.0f)
                    v = -1.0f;
                dst[(size_t)i * 2 + c] = (int16_t)(v * 32767.0f);
            }
        }
    } else {
        const int16_t *s = (const int16_t *)src;
        for (unsigned i = 0; i < frames; i++) {
            dst[(size_t)i * 2 + 0] = s[(size_t)i * channels + left];
            dst[(size_t)i * 2 + 1] = s[(size_t)i * channels + right];
        }
    }
}

/* --- ALSA output device, resolved with dlopen -------------------------------------------------
 * Only the handful of entry points the sink needs are declared, with the type values ALSA's ABI
 * has kept stable (playback = 0, RW interleaved = 3, S16_LE = 2). Everything is optional at run
 * time: if libasound or a device is missing the flag reports it once and the run continues. */
typedef struct snd_pcm snd_pcm_t;
typedef long snd_pcm_sframes_t;
typedef unsigned long snd_pcm_uframes_t;

enum { P2_PCM_STREAM_PLAYBACK = 0, P2_PCM_ACCESS_RW_INTERLEAVED = 3, P2_PCM_FORMAT_S16_LE = 2 };

typedef struct {
    void *lib;
    int (*open)(snd_pcm_t **pcm, const char *name, int stream, int mode);
    int (*set_params)(snd_pcm_t *pcm, int format, int access, unsigned channels, unsigned rate,
                      int soft_resample, unsigned latency_us);
    int (*get_params)(snd_pcm_t *pcm, snd_pcm_uframes_t *buffer_size,
                      snd_pcm_uframes_t *period_size);
    snd_pcm_sframes_t (*writei)(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t frames);
    int (*recover)(snd_pcm_t *pcm, int err, int silent);
    int (*drain)(snd_pcm_t *pcm);
    int (*pcm_close)(snd_pcm_t *pcm);
    const char *(*strerror)(int err);
} p2_alsa;

typedef struct {
    int state; /* -1 unread, 0 off/unavailable, 1 open */
    int reported;
    p2_alsa api;
    snd_pcm_t *pcm;
    char backend[32];
    char name[128];
    unsigned rate;
    unsigned channels;
    unsigned buffer_frames;
    unsigned period_frames;
    unsigned long long frames;
    unsigned long long writes;
    unsigned long long recoveries;
    unsigned long long errors;
} p2_audio_device;

static p2_audio_device g_dev = {-1, 0, {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL},
                                NULL, {0}, {0}, 0, 0, 0, 0, 0, 0, 0, 0};

#define P2_DEV_MAX_FRAMES 4096u
static int16_t g_dev_pcm[P2_DEV_MAX_FRAMES * 2];

/* The device is driven by whichever guest thread calls Outputs while the harness shutdown drains it
 * from another; without this the drain-and-close can race a writer and produce a late EIO on a closed
 * handle. The frame buffer is shared for the same reason (it is only ever filled under the lock). */
static pthread_mutex_t g_dev_lock = PTHREAD_MUTEX_INITIALIZER;

static int p2_alsa_load(p2_alsa *a)
{
    a->lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!a->lib)
        return -1;
    a->open = (int (*)(snd_pcm_t **, const char *, int, int))dlsym(a->lib, "snd_pcm_open");
    a->set_params = (int (*)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned))dlsym(
        a->lib, "snd_pcm_set_params");
    a->get_params = (int (*)(snd_pcm_t *, snd_pcm_uframes_t *, snd_pcm_uframes_t *))dlsym(
        a->lib, "snd_pcm_get_params");
    a->writei = (snd_pcm_sframes_t(*)(snd_pcm_t *, const void *, snd_pcm_uframes_t))dlsym(
        a->lib, "snd_pcm_writei");
    a->recover = (int (*)(snd_pcm_t *, int, int))dlsym(a->lib, "snd_pcm_recover");
    a->drain = (int (*)(snd_pcm_t *))dlsym(a->lib, "snd_pcm_drain");
    a->pcm_close = (int (*)(snd_pcm_t *))dlsym(a->lib, "snd_pcm_close");
    a->strerror = (const char *(*)(int))dlsym(a->lib, "snd_strerror");
    if (!a->open || !a->set_params || !a->writei || !a->recover || !a->drain || !a->pcm_close)
        return -1;
    return 0;
}

/* Opens the device once, on the first buffer, from the guest's own rate. Names the device it
 * really opened in the log so the claim is checkable rather than asserted. */
static void p2_audio_device_open(const p2_audio_out_port *p)
{
    const char *want = getenv("P2_AUDIO_DEVICE");
    if (!want || !*want) {
        g_dev.state = 0;
        return;
    }
    if (strcmp(want, "alsa") != 0) {
        g_dev.state = 0;
        fprintf(stderr, "[audio] device: unknown backend \"%s\" (supported: alsa)\n", want);
        return;
    }
    snprintf(g_dev.backend, sizeof g_dev.backend, "alsa");
    if (p2_alsa_load(&g_dev.api) != 0) {
        g_dev.state = 0;
        fprintf(stderr, "[audio] device: dlopen libasound.so.2 failed -- no ALSA on this host\n");
        return;
    }
    const char *pcm_name = getenv("P2_AUDIO_DEV_PCM");
    if (!pcm_name || !*pcm_name)
        pcm_name = "default";
    snprintf(g_dev.name, sizeof g_dev.name, "%s", pcm_name);
    int err = g_dev.api.open(&g_dev.pcm, pcm_name, P2_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        g_dev.state = 0;
        fprintf(stderr, "[audio] device: snd_pcm_open(\"%s\") failed: %s\n", pcm_name,
                g_dev.api.strerror ? g_dev.api.strerror(err) : "error");
        return;
    }
    /* 100 ms device buffer: a 21 ms guest buffer is written without blocking in steady state,
     * so the port pacing stays the only thing governing guest timing. */
    g_dev.rate = p->rate ? p->rate : 48000u;
    g_dev.channels = 2;
    err = g_dev.api.set_params(g_dev.pcm, P2_PCM_FORMAT_S16_LE, P2_PCM_ACCESS_RW_INTERLEAVED, 2,
                               g_dev.rate, 1, 100000);
    if (err < 0) {
        g_dev.state = 0;
        fprintf(stderr, "[audio] device: snd_pcm_set_params(%u Hz, 2 ch, S16_LE) failed: %s\n",
                g_dev.rate, g_dev.api.strerror ? g_dev.api.strerror(err) : "error");
        g_dev.api.pcm_close(g_dev.pcm);
        g_dev.pcm = NULL;
        return;
    }
    snd_pcm_uframes_t buf = 0, per = 0;
    if (g_dev.api.get_params && g_dev.api.get_params(g_dev.pcm, &buf, &per) == 0) {
        g_dev.buffer_frames = (unsigned)buf;
        g_dev.period_frames = (unsigned)per;
    }
    g_dev.state = 1;
    atexit(p2_audio_device_finish);
    fprintf(stderr,
            "[audio] device: %s \"%s\" opened, %u Hz, %u ch, S16_LE, buffer %u frame(s), "
            "period %u frame(s)\n",
            g_dev.backend, g_dev.name, g_dev.rate, g_dev.channels, g_dev.buffer_frames,
            g_dev.period_frames);
}

static void p2_audio_device_write_locked(const p2_audio_out_port *p, uint64_t ptr);

static void p2_audio_device_write(const p2_audio_out_port *p, uint64_t ptr)
{
    pthread_mutex_lock(&g_dev_lock);
    p2_audio_device_write_locked(p, ptr);
    pthread_mutex_unlock(&g_dev_lock);
}

static void p2_audio_device_write_locked(const p2_audio_out_port *p, uint64_t ptr)
{
    if (g_audio_closing)
        return;
    if (g_dev.state < 0)
        p2_audio_device_open(p);
    if (g_dev.state != 1)
        return;
    unsigned channels = 0, bits = 0;
    p2_audio_out_format_info(p->format, &channels, &bits);
    if (!channels || !bits || !p->length)
        return;
    unsigned frames = p->length;
    if (frames > P2_DEV_MAX_FRAMES)
        frames = P2_DEV_MAX_FRAMES;
    if (!p2_hle_guest_pointer(ptr, (uint64_t)frames * channels * (bits / 8)))
        return;
    p2_audio_downmix_stereo((const void *)(uintptr_t)ptr, channels, bits, g_dev_pcm, frames);

    unsigned done = 0;
    while (done < frames) {
        snd_pcm_sframes_t n = g_dev.api.writei(g_dev.pcm, g_dev_pcm + (size_t)done * 2,
                                               (snd_pcm_uframes_t)(frames - done));
        if (n > 0) {
            done += (unsigned)n;
            g_dev.frames += (unsigned long long)n;
            g_dev.writes++;
            continue;
        }
        /* EAGAIN is not an error for a blocking handle; anything else is recovered once, and a
         * recovery that itself fails is counted rather than hidden. */
        if (n == -11)
            continue;
        g_dev.errors++;
        g_dev.recoveries++;
        int err = g_dev.api.recover(g_dev.pcm, (int)n, 1);
        if (err < 0) {
            fprintf(stderr, "[audio] device: write failed unrecoverably: %s\n",
                    g_dev.api.strerror ? g_dev.api.strerror(err) : "error");
            g_dev.state = 0;
            return;
        }
    }
}

/* Called from the runner's exit paths, which end with _exit() and therefore never run atexit:
 * this is what drains the device and prints the final sink/device lines. */
void p2_audio_out_shutdown(void)
{
    /* Both consumers stop accepting first, then each finalises. With only one flag, the surviving
     * consumer kept taking the guest's buffers while the other was draining and the two counts drifted
     * (measured: 1,000,704 device frames against 959,744 submitted). */
    g_audio_closing = 1;
    p2_audio_sink_finish();
    p2_audio_device_finish();
}

static void p2_audio_device_finish(void)
{
    pthread_mutex_lock(&g_dev_lock);
    if (g_dev.state != 1 || g_dev.reported) {
        pthread_mutex_unlock(&g_dev_lock);
        return;
    }
    g_dev.reported = 1;
    g_dev.state = 0; /* any writer still queued on the lock returns without touching the handle */
    int drain = g_dev.api.drain ? g_dev.api.drain(g_dev.pcm) : 0;
    double seconds = g_dev.rate ? (double)g_dev.frames / (double)g_dev.rate : 0.0;
    fprintf(stderr,
            "[audio] device: %s \"%s\", %llu frame(s) written (%.3f s of audio), %llu write(s), "
            "%llu recovered error(s), %llu failed write(s), drain %s\n",
            g_dev.backend, g_dev.name, g_dev.frames, seconds, g_dev.writes, g_dev.recoveries,
            g_dev.errors, drain < 0 ? "failed" : "ok");
    if (g_dev.pcm)
        g_dev.api.pcm_close(g_dev.pcm);
    g_dev.pcm = NULL;
    pthread_mutex_unlock(&g_dev_lock);
}

/* OrbisAudioOutPortState, as the public library documents it: u16 output;
 * u8 channel; u8 reserved; s16 volume; u16 rerouteCounter; u64 flag;
 * u64 reserved64[2]. The guest reads `channel` (state+2) right after this call
 * (guest 0x701f33: `movzbl state+2; lea -1; cmp 7; ja -> abort`) and abandons its
 * audio port when it is 0, which is what an all-zero state from an unimplemented
 * import produced. */
typedef struct {
    uint16_t output;
    uint8_t channel;
    uint8_t reserved8;
    int16_t volume;
    uint16_t reroute_counter;
    uint64_t flag;
    uint64_t reserved64[2];
} p2_audio_out_port_state;

/* sceAudioOutGetPortState(handle, OrbisAudioOutPortState *state) -> 0 */
static uint64_t h_audio_out_get_port_state(uint64_t handle, uint64_t state, uint64_t c, uint64_t d,
                                           uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_audio_out_port *p = port_of(handle);
    if (!p)
        return P2_AUDIO_OUT_ERROR_INVALID_PORT;
    if (!state || !p2_hle_guest_writable(state, sizeof(p2_audio_out_port_state)))
        return P2_AUDIO_OUT_ERROR_INVALID_POINTER;
    p2_audio_out_port_state st;
    memset(&st, 0, sizeof(st));
    /* The port is the main output: connected to the primary device. A format that
     * carries at most two channels reports them; a wider format reports the
     * stereo device this headless port presents. */
    unsigned channels = format_channels(p->format);
    st.output = 0x01; /* ORBIS_AUDIO_OUT_STATE_OUTPUT_CONNECTED_PRIMARY */
    st.channel = (uint8_t)(channels <= 2 ? channels : 2);
    st.volume = -1; /* only meaningful for the pad-speaker port */
    *(p2_audio_out_port_state *)(uintptr_t)state = st;
    if (audio_out_trace())
        fprintf(stderr, "[audio] sceAudioOutGetPortState -> channel %u\n", st.channel);
    return P2_AUDIO_OUT_OK;
}

/* sceAudioOutSetVolume(handle, flag, const int *volumes) -> 0 */
static uint64_t h_audio_out_set_volume(uint64_t handle, uint64_t flag, uint64_t volumes, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!port_of(handle))
        return P2_AUDIO_OUT_ERROR_INVALID_PORT;
    if (volumes && !p2_hle_guest_pointer(volumes, 8 * sizeof(int)))
        return P2_AUDIO_OUT_ERROR_INVALID_POINTER;
    if (audio_out_trace())
        fprintf(stderr, "[audio] sceAudioOutSetVolume(flag 0x%llx) -> 0\n",
                (unsigned long long)flag);
    return P2_AUDIO_OUT_OK;
}

const p2_hle_export p2_hle_libaudioout[] = {
    {"libSceAudioOut", 0x25F10F5D5C6116A0ull, "sceAudioOutInit", h_audio_out_init},
    {"libSceAudioOut", 0x7A436FB13DB6AEC6ull, "sceAudioOutOpen", h_audio_out_open},
    {"libSceAudioOut", 0x40E42D6DE0EAB13Eull, "sceAudioOutOutput", h_audio_out_output},
    {"libSceAudioOut", 0xC373DD6924D2C061ull, "sceAudioOutOutputs", h_audio_out_outputs},
    {"libSceAudioOut", 0xB35FFFB84F66045Cull, "sceAudioOutClose", h_audio_out_close},
    {"libSceAudioOut", 0x6FEB8057CF489711ull, "sceAudioOutSetVolume", h_audio_out_set_volume},
    {"libSceAudioOut", 0x1AB43DB3822B35A4ull, "sceAudioOutGetPortState", h_audio_out_get_port_state},

    {NULL, 0, NULL, NULL},
};
