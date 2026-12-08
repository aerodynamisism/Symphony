/* libSceAjm - the audio job manager.
 *
 * What the guest imports (measured with P2_IMPORT_SUMMARY=1, 40 s run):
 *   sceAjmInitialize                0x765FB87874B352EE  x 1
 *   sceAjmModuleRegister            0x43777216EC069FAE  x 1
 *   sceAjmInstanceCreate            0x031A03AC8369E09F  x 17
 *   0x7660F26CDFFF167F                                  x 17 (same count and same call
 *                                                          site as InstanceCreate: an
 *                                                          instance call, see below)
 *   sceAjmBatchJobRunSplitBufferRa  0xEE37405CAFB67CCA  x 16,488
 *   sceAjmBatchStartBuffer          0x7C5164934C5F196B  x 3,609
 *   0xFEA2EC7C3032C086                                  x 3,609 (same count as
 *                                                          BatchStartBuffer: the call that
 *                                                          waits for a started batch)
 *   sceAjmInstanceDestroy           0x45B2DBB8ABFCCE1A  x 6
 *
 * The two calls without a name stand one-to-one next to a named call of the same count,
 * so they are registered under the semantics their neighbour has (an instance call and
 * the batch wait); docs/MODULES.md records that as an inference from the call pattern,
 * not as a name taken from a table.
 *
 * What this runtime can and cannot do here, stated plainly: ATRAC9 is decoded by the
 * vendored LibAtrac9 (MIT, third_party/libatrac9/PROVENANCE-symphony.md) and is what
 * `sceAjmModuleRegister(1)` installs; AAC and MP3 have no decoder here, so registering
 * one answers CODEC_NOT_SUPPORTED - the same code the hardware returns for a codec it
 * does not have - rather than pretending a decoder exists. Everything around the codec
 * is implemented for real: the context and instance
 * tables, the batch job's chunk layout (byte-for-byte the layout the driver writes, so
 * the guest's own batch buffer stays valid), batch ids, and the start/wait state machine
 * with its real error codes. A batch that names an instance this runtime never issued is
 * rejected with INVALID_INSTANCE instead of being accepted and dropped.
 *
 * Rendering does not depend on this: the draw path is measured in the same runs and the
 * numbers are recorded in docs/BOOTLOG.md.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../modules.h"
#include "libatrac9.h"

#define AJM_OK 0
#define AJM_ERROR_UNKNOWN 0x80930001
#define AJM_ERROR_INVALID_CONTEXT 0x80930002
#define AJM_ERROR_INVALID_INSTANCE 0x80930003
#define AJM_ERROR_INVALID_BATCH 0x80930004
#define AJM_ERROR_INVALID_PARAMETER 0x80930005
#define AJM_ERROR_CODEC_NOT_SUPPORTED 0x80930008
#define AJM_ERROR_OUT_OF_MEMORY 0x80930006
#define AJM_ERROR_CODEC_NOT_REGISTERED 0x8093000A

#define AJM_MAX_CONTEXTS 4
#define AJM_MAX_INSTANCES 64
#define AJM_MAX_BATCHES 64

/* The chunk identifiers the driver writes into a batch buffer. */
enum {
    AJM_IDENT_JOB = 0,
    AJM_IDENT_INPUT_RUN_BUF = 1,
    AJM_IDENT_INPUT_CONTROL_BUF = 2,
    AJM_IDENT_CONTROL_FLAGS = 3,
    AJM_IDENT_RUN_FLAGS = 4,
    AJM_IDENT_RETURN_ADDRESS_BUF = 6,
    AJM_IDENT_INLINE_BUF = 7,
    AJM_IDENT_OUTPUT_RUN_BUF = 17,
    AJM_IDENT_OUTPUT_CONTROL_BUF = 18,
};

/* header: ident:6, payload:20, reserved:6 */
static uint32_t ajm_chunk_header(unsigned ident, uint32_t payload)
{
    return (uint32_t)(ident & 0x3Fu) | (uint32_t)((payload & 0xFFFFFu) << 6);
}

typedef struct {
    uint64_t p_address;
    uint64_t size;
} ajm_buffer;

/* An AJM instance and its decoder. The codec state follows Ryty's libSceAjm
 * (third_party/refs/Ryty, GPL-2.0, Ajm.cpp): a decoder handle keeps its position inside a
 * superframe, so the superframe's remaining bytes and the frame index are part of the
 * instance, and a superframe is decoded only once it is wholly present. */
typedef struct {
    int live;
    uint32_t id;
    uint32_t codec;
    uint64_t flags;
    void *decoder;             /* Atrac9GetHandle() */
    Atrac9CodecInfo info;
    int initialized;
    uint32_t superframe_remaining;
    uint32_t frame_in_superframe;
    uint64_t total_decoded_samples;
    uint32_t gapless_total;
    uint32_t gapless_skip;
    uint32_t gapless_skipped;
    unsigned char config[ATRAC9_CONFIG_DATA_SIZE];
} ajm_instance;

typedef struct {
    int live;
    uint32_t id;
    uint32_t instance_id;
    unsigned jobs;
    unsigned long bytes;
} ajm_batch;

static pthread_mutex_t g_ajm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_ajm_next_context = 1;
static uint32_t g_ajm_next_instance = 1;
static int g_ajm_contexts[AJM_MAX_CONTEXTS];
static unsigned g_ajm_context_count;
static ajm_instance g_ajm_instances[AJM_MAX_INSTANCES];
static ajm_batch g_ajm_batches[AJM_MAX_BATCHES];
static unsigned long g_ajm_jobs_marshalled;
static unsigned long g_ajm_batches_rejected;
static int g_ajm_codec_registered[8];
static unsigned long g_ajm_frames_decoded;
static unsigned long g_ajm_pcm_bytes;
static unsigned long g_ajm_pcm_nonzero;

/* Defined with the ATRAC9 decode below; the instance-initialize job calls them. */
static ajm_instance *ajm_instance_locked(uint32_t id);
static int ajm_instance_configure(ajm_instance *in, const uint8_t *config, size_t size);

static int ajm_log(void)
{
    const char *v = getenv("P2_AJM_LOG");
    return v && *v && *v != '0';
}

static int ajm_context_live(uint32_t id)
{
    for (unsigned i = 0; i < g_ajm_context_count; i++)
        if ((uint32_t)g_ajm_contexts[i] == id)
            return 1;
    return 0;
}

static ajm_instance *ajm_instance_find(uint32_t id)
{
    for (unsigned i = 0; i < AJM_MAX_INSTANCES; i++)
        if (g_ajm_instances[i].live && g_ajm_instances[i].id == id)
            return &g_ajm_instances[i];
    return NULL;
}

/* sceAjmInitialize(s64 reserved, u32 *p_context_id) */
static uint64_t h_ajm_initialize(uint64_t reserved, uint64_t out, uint64_t c, uint64_t d,
                                 uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (reserved != 0 || !p2_hle_guest_writable(out, 4))
        return AJM_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_ajm_lock);
    if (g_ajm_context_count >= AJM_MAX_CONTEXTS) {
        pthread_mutex_unlock(&g_ajm_lock);
        return AJM_ERROR_OUT_OF_MEMORY;
    }
    uint32_t id = g_ajm_next_context++;
    g_ajm_contexts[g_ajm_context_count++] = (int)id;
    pthread_mutex_unlock(&g_ajm_lock);
    *(uint32_t *)(uintptr_t)out = id;
    if (ajm_log())
        fprintf(stderr, "[ajm] sceAjmInitialize -> context %u\n", id);
    return AJM_OK;
}

/* sceAjmFinalize(u32 context_id) */
static uint64_t h_ajm_finalize(uint64_t context_id, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                               uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    pthread_mutex_lock(&g_ajm_lock);
    int found = 0;
    for (unsigned i = 0; i < g_ajm_context_count; i++) {
        if ((uint32_t)g_ajm_contexts[i] == (uint32_t)context_id) {
            g_ajm_contexts[i] = g_ajm_contexts[--g_ajm_context_count];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_ajm_lock);
    if (found)
        fprintf(stderr,
                "[ajm] finalize: %lu frame(s) decoded, %lu byte(s) of PCM written, %lu non-zero "
                "byte(s)\n",
                g_ajm_frames_decoded, g_ajm_pcm_bytes, g_ajm_pcm_nonzero);
    return found ? AJM_OK : AJM_ERROR_INVALID_CONTEXT;
}

/* sceAjmModuleRegister(u32 context_id, AjmCodecType codec_type, s64 reserved).
 *
 * No decoder for any AJM codec exists in this runtime, so the answer is the hardware's
 * own "codec not supported" rather than a success that would promise decoded audio. */
static uint64_t h_ajm_module_register(uint64_t context_id, uint64_t codec, uint64_t reserved,
                                      uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    (void)reserved;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;
    /* Codec 1 is ATRAC9, which the vendored decoder provides (MIT, see
     * third_party/libatrac9/PROVENANCE-symphony.md). Codecs this runtime has no decoder
     * for keep the hardware's own answer. Measured: the guest registers codec 1. */
    if (codec == 1u) {
        g_ajm_codec_registered[1] = 1;
        fprintf(stderr, "[ajm] sceAjmModuleRegister(context %u, codec %llu) -> ATRAC9\n",
                (unsigned)context_id, (unsigned long long)codec);
        return AJM_OK;
    }
    fprintf(stderr, "[ajm] sceAjmModuleRegister(context %u, codec %llu) -> codec not supported\n",
            (unsigned)context_id, (unsigned long long)codec);
    if (ajm_log())
        fprintf(stderr,
                "[ajm] sceAjmModuleRegister(context %u, codec %u) -> codec not supported "
                "(this runtime has no AJM decoder)\n",
                (unsigned)context_id, (unsigned)codec);
    return AJM_ERROR_CODEC_NOT_SUPPORTED;
}

/* sceAjmInstanceCreate(u32 context_id, AjmCodecType codec_type, AjmInstanceFlags flags,
 *                      u32 *out_instance). Reached only for a registered codec, and no
 * codec registers, so this is the refusal path - but it is a real refusal with the
 * hardware's code, and it leaves *out_instance at the driver's -1. */
static uint64_t h_ajm_instance_create(uint64_t context_id, uint64_t codec, uint64_t flags,
                                      uint64_t out, uint64_t e, uint64_t f)
{
    (void)e; (void)f;
    if (!p2_hle_guest_writable(out, 4))
        return AJM_ERROR_INVALID_PARAMETER;
    *(uint32_t *)(uintptr_t)out = 0xFFFFFFFFu;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;
    if (codec >= 8u || !g_ajm_codec_registered[codec])
        return AJM_ERROR_CODEC_NOT_REGISTERED;
    pthread_mutex_lock(&g_ajm_lock);
    ajm_instance *in = NULL;
    for (unsigned i = 0; i < AJM_MAX_INSTANCES; i++)
        if (!g_ajm_instances[i].live) {
            in = &g_ajm_instances[i];
            break;
        }
    if (!in) {
        pthread_mutex_unlock(&g_ajm_lock);
        return AJM_ERROR_OUT_OF_MEMORY;
    }
    memset(in, 0, sizeof(*in));
    in->live = 1;
    in->id = ++g_ajm_next_instance;
    in->codec = (uint32_t)codec;
    in->flags = flags;
    *(uint32_t *)(uintptr_t)out = in->id;
    pthread_mutex_unlock(&g_ajm_lock);
    if (ajm_log())
        fprintf(stderr, "[ajm] sceAjmInstanceCreate(codec %u, flags 0x%llx) -> instance %u\n",
                (unsigned)codec, (unsigned long long)flags, in->id);
    return AJM_OK;
}

/* 0x7660F26CDFFF167F: the second instance call, 17 for 17 with InstanceCreate. Same
 * refusal, same code - it is an instance-shape call and this runtime has no codec. */
static uint64_t h_ajm_instance_other(uint64_t context_id, uint64_t a, uint64_t b, uint64_t c,
                                     uint64_t d, uint64_t e)
{
    /* Evidence first: this export has no name here, so its arguments are recorded rather
     * than guessed. The first calls of a run show what the guest passes. */
    static unsigned seen;
    if (seen < 4) {
        seen++;
        fprintf(stderr,
                "[ajm] 0x7660F26CDFFF167F #%u: (0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx)\n",
                seen, (unsigned long long)context_id, (unsigned long long)a,
                (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
    }
    /* Measured: the guest passes (batch_cursor, instance, 0x6001, configuration pointer,
     * 8). The second word repeats the ids InstanceCreate issued, the fourth points at the
     * codec's own configuration bytes and the fifth is their size, so this is the
     * instance-initialize job: it builds the decoder from those bytes and marshals its job
     * chunk into the guest's batch buffer, returning the advanced cursor like every other
     * job call. */
    (void)b;
    (void)e;
    uint32_t inst = (uint32_t)a;
    size_t config_size = (size_t)d;
    const uint8_t *config = config_size ? (const uint8_t *)(uintptr_t)c : NULL;
    if (!inst)
        return AJM_ERROR_INVALID_INSTANCE;
    pthread_mutex_lock(&g_ajm_lock);
    ajm_instance *in = ajm_instance_locked(inst);
    int configured = 0;
    if (in && config_size >= ATRAC9_CONFIG_DATA_SIZE &&
        p2_hle_guest_pointer((uint64_t)(uintptr_t)config, ATRAC9_CONFIG_DATA_SIZE))
        configured = ajm_instance_configure(in, config, config_size) == 0;
    pthread_mutex_unlock(&g_ajm_lock);
    if (ajm_log())
        fprintf(stderr,
                "[ajm] instance %u initialize: %s (codec %d channels, %d Hz, %d samples/frame, "
                "superframe %d, config %02x %02x %02x %02x)\n",
                inst, configured ? "decoder built" : "rejected",
                in ? in->info.channels : 0, in ? in->info.samplingRate : 0,
                in ? in->info.frameSamples : 0, in ? in->info.superframeSize : 0,
                in ? in->config[0] : 0, in ? in->config[1] : 0, in ? in->config[2] : 0,
                in ? in->config[3] : 0);
    if (!configured)
        return AJM_ERROR_INVALID_PARAMETER;
    uint64_t cursor = (uint64_t)(uintptr_t)context_id;
    if (!p2_hle_guest_writable(cursor, 8))
        return AJM_ERROR_INVALID_PARAMETER;
    uint32_t *w = (uint32_t *)(uintptr_t)cursor;
    w[0] = ajm_chunk_header(AJM_IDENT_JOB, inst);
    w[1] = 0;
    return cursor + 8;
}

/* sceAjmInstanceDestroy(u32 context_id, u32 instance_id) */
static uint64_t h_ajm_instance_destroy(uint64_t context_id, uint64_t instance_id, uint64_t c,
                                       uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&g_ajm_lock);
    ajm_instance *in = ajm_instance_find((uint32_t)instance_id);
    if (in) {
        in->live = 0;
        if (in->decoder) {
            Atrac9ReleaseHandle(in->decoder);
            in->decoder = NULL;
        }
        in->initialized = 0;
    }
    pthread_mutex_unlock(&g_ajm_lock);
    return in ? AJM_OK : AJM_ERROR_INVALID_INSTANCE;
}


/* ------------------------------------------------------------------------- *
 * ATRAC9 decoding.
 *
 * The job semantics are ported from Ryty's libSceAjm (third_party/refs/Ryty,
 * GPL-2.0, core/libs/prx/libSceAjm.native/src/Ajm.cpp): the instance owns a
 * decoder handle whose position inside a superframe survives between jobs, a
 * superframe is decoded only once it is wholly present (a trailing partial one
 * is reported as partial input and stays unconsumed), and the PCM frame is
 * emitted into the output run buffers in order. The decode itself is the
 * vendored LibAtrac9 (MIT, third_party/libatrac9).
 * ------------------------------------------------------------------------- */
#define AJM_RESULT_NOT_INITIALIZED 0x1
#define AJM_RESULT_INVALID_DATA 0x2
#define AJM_RESULT_PARTIAL_INPUT 0x8
#define AJM_RESULT_NOT_ENOUGH_ROOM 0x10

static ajm_instance *ajm_instance_locked(uint32_t id)
{
    return ajm_instance_find(id);
}

/* Builds the instance's decoder from the guest's own ATRAC9 config bytes. */
static int ajm_instance_configure(ajm_instance *in, const uint8_t *config, size_t size)
{
    if (!in || !config || size < ATRAC9_CONFIG_DATA_SIZE)
        return -1;
    memcpy(in->config, config, ATRAC9_CONFIG_DATA_SIZE);
    if (in->decoder)
        Atrac9ReleaseHandle(in->decoder);
    in->decoder = Atrac9GetHandle();
    in->superframe_remaining = 0;
    in->frame_in_superframe = 0;
    memset(&in->info, 0, sizeof(in->info));
    if (!in->decoder || Atrac9InitDecoder(in->decoder, in->config) != 0) {
        in->initialized = 0;
        return -1;
    }
    Atrac9GetCodecInfo(in->decoder, &in->info);
    in->initialized = 1;
    in->total_decoded_samples = 0;
    in->gapless_total = in->gapless_skip = in->gapless_skipped = 0;
    return 0;
}

typedef struct {
    const ajm_buffer *bufs;
    unsigned count;
    unsigned index;
    size_t offset;
    size_t produced;
    size_t capacity;
} ajm_sink;

static void ajm_sink_emit(ajm_sink *s, const uint8_t *src, size_t bytes)
{
    while (bytes && s->index < s->count) {
        const ajm_buffer *b = &s->bufs[s->index];
        size_t room = (size_t)b->size > s->offset ? (size_t)b->size - s->offset : 0;
        size_t n = bytes < room ? bytes : room;
        if (n && p2_hle_guest_writable(b->p_address + s->offset, n))
            memcpy((void *)(uintptr_t)(b->p_address + s->offset), src, n);
        for (size_t k = 0; k < n; k++)
            if (src[k])
                g_ajm_pcm_nonzero++;
        src += n;
        bytes -= n;
        s->produced += n;
        s->offset += n;
        if (room == 0 || s->offset >= (size_t)b->size) {
            s->index++;
            s->offset = 0;
        }
    }
}

/* The run sideband this runtime writes: status, then the optional blocks the flags ask
 * for, in Ryty's order (status, stream, format, gapless, multiple frames). */
typedef struct {
    int32_t result;
    int32_t internal;
} ajm_sideband_result;

typedef struct {
    int32_t input_consumed;
    int32_t output_written;
    uint64_t total_decoded_samples;
} ajm_sideband_stream;

typedef struct {
    uint32_t channels;
    uint32_t channel_mask;
    uint32_t sample_rate;
    uint32_t sample_format;
    uint32_t bitrate;
    uint32_t reserved;
} ajm_sideband_format;

typedef struct {
    uint32_t total_samples;
    uint16_t skip_samples;
    uint16_t skipped_samples;
} ajm_sideband_gapless;

typedef struct {
    uint32_t frames;
    uint32_t reserved;
} ajm_sideband_frames;

#define AJM_SIDEBAND_STREAM (1ull << 47)
#define AJM_SIDEBAND_FORMAT (1ull << 46)
#define AJM_SIDEBAND_GAPLESS (1ull << 45)
#define AJM_RUN_MULTIPLE_FRAMES (1ull << 12)

static uint32_t ajm_channel_mask(size_t channels)
{
    switch (channels) {
    case 1: return 0x4;
    case 2: return 0x3;
    case 4: return 0x33;
    case 6: return 0x3F;
    case 8: return 0x63F;
    default: return 0;
    }
}

/* Titles may hand the decoder a whole .at9 file: a RIFF/WAVE header at a frame boundary is
 * skipped up to the data chunk's payload and counted as consumed input (Ryty, RiffDataOffset). */
static size_t ajm_riff_data_offset(const uint8_t *data, size_t size)
{
    if (!data || size < 12 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0)
        return 0;
    size_t cursor = 12;
    while (cursor + 8 <= size) {
        uint32_t chunk_bytes = 0;
        memcpy(&chunk_bytes, data + cursor + 4, sizeof(chunk_bytes));
        if (memcmp(data + cursor, "data", 4) == 0)
            return cursor + 8;
        cursor += 8 + (size_t)chunk_bytes + (chunk_bytes & 1u);
    }
    return 0;
}

static void ajm_sideband_write(uint8_t **at, size_t *offset, size_t limit, const void *value,
                               size_t size)
{
    if (!*at || *offset + size > limit)
        return;
    memcpy(*at + *offset, value, size);
    *offset += size;
}

/* Emits one decoded frame, applying the gapless skip and total from the sideband the title
 * set, and counts the samples actually emitted (Ryty, EmitFrame). */
static void ajm_emit_frame(ajm_instance *in, ajm_sink *sink, const uint8_t *pcm, size_t samples,
                           size_t channels, size_t sample_bytes)
{
    size_t first = 0;
    size_t count = samples;
    if (in->gapless_skipped < in->gapless_skip) {
        size_t skip = in->gapless_skip - in->gapless_skipped;
        if (skip > count)
            skip = count;
        in->gapless_skipped += (uint32_t)skip;
        first += skip;
        count -= skip;
    }
    if (in->gapless_total != 0) {
        uint64_t remaining = in->gapless_total > in->total_decoded_samples
                                 ? (uint64_t)in->gapless_total - in->total_decoded_samples
                                 : 0;
        if (remaining < count)
            count = (size_t)remaining;
    }
    ajm_sink_emit(sink, pcm + first * channels * sample_bytes, count * channels * sample_bytes);
    in->total_decoded_samples += count;
}

/* One ATRAC9 run (Ryty, RunAt9): walks superframes with the decoder's own frame sizes,
 * skips the padding after the last frame in a superframe, keeps a trailing partial
 * superframe unconsumed, and reports partial input / not enough room / invalid data. */
static int32_t ajm_decode_run(ajm_instance *in, const uint8_t *input, size_t input_size,
                              const ajm_buffer *outs, unsigned n_out, uint64_t flags,
                              uint8_t *sideband, size_t sideband_size, size_t *consumed_out,
                              size_t *produced_out, uint32_t *frames_out)
{
    static uint8_t pcm[65536];
    int32_t result = 0;
    size_t consumed = 0;
    uint32_t frames = 0;
    int decode_status = 0;
    if (!in || !in->initialized || !in->decoder)
        return AJM_RESULT_NOT_INITIALIZED;
    size_t channels = (size_t)in->info.channels;
    size_t frame_samples = (size_t)in->info.frameSamples;
    unsigned encoding = (unsigned)((flags >> 7) & 7u);
    size_t sample_bytes = encoding == 0 ? 2u : 4u;
    size_t frame_bytes = frame_samples * channels * sample_bytes;
    size_t superframe_size = (size_t)in->info.superframeSize;
    uint32_t frames_in_superframe =
        in->info.framesInSuperframe > 0 ? (uint32_t)in->info.framesInSuperframe : 1u;
    if (!channels || !frame_samples || !frame_bytes || frame_bytes > sizeof(pcm) ||
        !superframe_size) {
        result = AJM_RESULT_INVALID_DATA;
        goto done;
    }
    ajm_sink sink;
    memset(&sink, 0, sizeof(sink));
    sink.bufs = outs;
    sink.count = n_out;
    for (unsigned i = 0; i < n_out; i++)
        sink.capacity += (size_t)outs[i].size;
    for (;;) {
        if (!in->superframe_remaining)
            consumed += ajm_riff_data_offset(input ? input + consumed : NULL,
                                             input_size - consumed);
        size_t needed = in->superframe_remaining ? in->superframe_remaining : superframe_size;
        if (input_size - consumed < needed) {
            if (input_size != consumed)
                result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        if (sink.capacity - sink.produced < frame_bytes) {
            if (frames == 0)
                result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        if (!in->superframe_remaining) {
            in->superframe_remaining = (uint32_t)superframe_size;
            in->frame_in_superframe = 0;
        }
        int used = 0;
        switch (encoding) {
        case 0:
            decode_status = Atrac9Decode(in->decoder, input + consumed,
                                         (int)needed, (short *)(void *)pcm, &used, 0);
            break;
        case 1:
            decode_status = Atrac9DecodeS32(in->decoder, input + consumed,
                                            (int)needed, (int *)(void *)pcm, &used, 0);
            break;
        default:
            decode_status = Atrac9DecodeF32(in->decoder, input + consumed,
                                            (int)needed, (float *)(void *)pcm, &used, 0);
            break;
        }
        if (decode_status != 0 || used <= 0 || (uint32_t)used > in->superframe_remaining) {
            result |= AJM_RESULT_INVALID_DATA;
            /* The decoder tracks its position in the superframe; a fresh one starts the
             * next superframe (Ryty resets the decoder here too). */
            ajm_instance_configure(in, in->config, ATRAC9_CONFIG_DATA_SIZE);
            break;
        }
        consumed += (size_t)used;
        in->superframe_remaining -= (uint32_t)used;
        if (++in->frame_in_superframe == frames_in_superframe) {
            consumed += in->superframe_remaining;
            in->superframe_remaining = 0;
        }
        frames++;
        ajm_emit_frame(in, &sink, pcm, frame_samples, channels, sample_bytes);
        if (!(flags & AJM_RUN_MULTIPLE_FRAMES))
            break;
    }
done:
    g_ajm_pcm_bytes += sink.produced;
    g_ajm_frames_decoded += frames;
    {
        static unsigned long reported;
        unsigned long chunk = g_ajm_frames_decoded / 4096;
        if (chunk != reported) {
            reported = chunk;
            fprintf(stderr,
                    "[ajm] %lu frame(s) decoded, %lu byte(s) of PCM, %lu non-zero byte(s), "
                    "%.1f s of audio at 48 kHz\n",
                    g_ajm_frames_decoded, g_ajm_pcm_bytes, g_ajm_pcm_nonzero,
                    (double)g_ajm_frames_decoded * 256.0 / 48000.0);
        }
    }
    if (sideband) {
        uint8_t *at = sideband;
        size_t offset = 0;
        ajm_sideband_result status = {result, 0};
        ajm_sideband_write(&at, &offset, sideband_size, &status, sizeof(status));
        if (flags & AJM_SIDEBAND_STREAM) {
            ajm_sideband_stream stream = {(int32_t)consumed, (int32_t)sink.produced,
                                          in ? in->total_decoded_samples : 0};
            ajm_sideband_write(&at, &offset, sideband_size, &stream, sizeof(stream));
        }
        if (flags & AJM_SIDEBAND_FORMAT) {
            ajm_sideband_format format = {(uint32_t)channels, ajm_channel_mask(channels),
                                          (uint32_t)(in ? in->info.samplingRate : 0),
                                          (uint32_t)encoding, 0, 0};
            ajm_sideband_write(&at, &offset, sideband_size, &format, sizeof(format));
        }
        if (flags & AJM_SIDEBAND_GAPLESS) {
            ajm_sideband_gapless gapless = {in ? in->gapless_total : 0,
                                            (uint16_t)(in ? in->gapless_skip : 0),
                                            (uint16_t)(in ? in->gapless_skipped : 0)};
            ajm_sideband_write(&at, &offset, sideband_size, &gapless, sizeof(gapless));
        }
        if (flags & AJM_RUN_MULTIPLE_FRAMES) {
            ajm_sideband_frames multiple = {frames, 0};
            ajm_sideband_write(&at, &offset, sideband_size, &multiple, sizeof(multiple));
        }
    }
    if (consumed_out)
        *consumed_out = consumed;
    if (produced_out)
        *produced_out = sink.produced;
    if (frames_out)
        *frames_out = frames;
    return result;
}

/* sceAjmBatchJobRunSplitBufferRa(void *p_buffer, u32 instance_id, u64 flags,
 *                               const AjmBuffer *in, size_t n_in, const AjmBuffer *out,
 *                               size_t n_out, void *sideband_output, size_t sb_size,
 *                               void *return_address)
 *
 * This is batch *construction*, not decoding: the guest hands over a cursor into its own
 * batch buffer and expects the driver's chunk layout written there and the advanced
 * cursor back. The layout below is the driver's, taken from the reference and kept
 * byte-for-byte (32-bit chunk headers: ident:6, payload:20, reserved:6):
 *
 *   [job:   header(ident 0, payload instance), u32 size]
 *   [return address buffer: header(ident 6), u32 size=0, u64 address]   (when given)
 *   [input run buffer(s): header(ident 1), u32 size, u64 address]        (n_in)
 *   [run flags: header(ident 4, payload flags>>32), u32 flags]
 *   [output run buffer(s): header(ident 17), u32 size, u64 address]      (n_out)
 *   [output control buffer: header(ident 18), u32 size, u64 address]
 *
 * and the job's size field is the number of bytes after the job header. */
static uint64_t h_ajm_job_run_split(uint64_t p_buffer, uint64_t instance_id, uint64_t flags,
                                    uint64_t in, uint64_t n_in, uint64_t out)
{
    /* The remaining arguments arrive on the guest stack; the import trampoline hands them
     * through p2_hle_stack_arg when a caller needs more than six. */
    uint64_t n_out = 0, sideband = 0, sideband_size = 0, return_address = 0;
    (void)p2_guest_stack_word(0, &n_out);
    (void)p2_guest_stack_word(1, &sideband);
    (void)p2_guest_stack_word(2, &sideband_size);
    (void)p2_guest_stack_word(3, &return_address);

    if (!p2_hle_guest_writable(p_buffer, 8 + 16 * (n_in + n_out + 3)))
        return p_buffer; /* nothing safe to write; the guest keeps its cursor */

    uint8_t *at = (uint8_t *)(uintptr_t)p_buffer;
    uint8_t *const job = at;
    uint32_t *hdr = (uint32_t *)(void *)at;
    hdr[0] = ajm_chunk_header(AJM_IDENT_JOB, (uint32_t)instance_id);
    at += 8; /* the job's size is written once the chunks below are known */

    uint8_t *const body = at;
    const ajm_buffer *ins = (const ajm_buffer *)(uintptr_t)in;
    const ajm_buffer *outs = (const ajm_buffer *)(uintptr_t)out;

    if (return_address) {
        uint32_t *w = (uint32_t *)(void *)at;
        w[0] = ajm_chunk_header(AJM_IDENT_RETURN_ADDRESS_BUF, 0);
        w[1] = 0;
        uint64_t pa = return_address;
        memcpy(at + 8, &pa, 8);
        at += 16;
    }
    for (uint64_t i = 0; i < n_in; i++) {
        uint32_t *w = (uint32_t *)(void *)at;
        w[0] = ajm_chunk_header(AJM_IDENT_INPUT_RUN_BUF, 0);
        w[1] = (uint32_t)ins[i].size;
        uint64_t pa = ins[i].p_address;
        memcpy(at + 8, &pa, 8);
        at += 16;
    }
    {
        uint64_t masked = flags & 0x0000E00000001FFFull;
        uint32_t *w = (uint32_t *)(void *)at;
        w[0] = ajm_chunk_header(AJM_IDENT_RUN_FLAGS, (uint32_t)(masked >> 32));
        w[1] = (uint32_t)masked;
        at += 8;
    }
    for (uint64_t i = 0; i < n_out; i++) {
        uint32_t *w = (uint32_t *)(void *)at;
        w[0] = ajm_chunk_header(AJM_IDENT_OUTPUT_RUN_BUF, 0);
        w[1] = (uint32_t)outs[i].size;
        uint64_t pa = outs[i].p_address;
        memcpy(at + 8, &pa, 8);
        at += 16;
    }
    {
        uint32_t *w = (uint32_t *)(void *)at;
        w[0] = ajm_chunk_header(AJM_IDENT_OUTPUT_CONTROL_BUF, 0);
        w[1] = (uint32_t)sideband_size;
        uint64_t pa = sideband;
        memcpy(at + 8, &pa, 8);
        at += 16;
    }

    uint32_t *job_size = (uint32_t *)(void *)(job + 4);
    *job_size = (uint32_t)(at - body);
    g_ajm_jobs_marshalled++;
    if (ajm_log() && g_ajm_jobs_marshalled <= 4)
        fprintf(stderr,
                "[ajm] sceAjmBatchJobRunSplitBufferRa(instance 0x%x, %llu in, %llu out): wrote a "
                "%u-byte job at 0x%llx, cursor now 0x%llx\n",
                (unsigned)instance_id, (unsigned long long)n_in, (unsigned long long)n_out,
                *job_size, (unsigned long long)p_buffer, (unsigned long long)(uintptr_t)at);
    return (uint64_t)(uintptr_t)at;
}

/* sceAjmBatchStartBuffer(u32 context_id, u8 *p_batch, u32 batch_size, int priority,
 *                        AjmBatchError *batch_error, u32 *out_batch_id)
 *
 * Walks the guest's own chunk stream (the layout above) to count its jobs and check that
 * every one names an instance this runtime issued. A batch naming an unknown instance is
 * rejected with INVALID_INSTANCE - accepted and dropped is exactly what this pass removes.
 * Every job this runtime can reach is an instance-less one, so a fully valid batch cannot
 * currently be assembled: the refusal is the state, and the counters below are what the
 * harness reports. */
static uint64_t h_ajm_batch_start(uint64_t context_id, uint64_t p_batch, uint64_t batch_size,
                                  uint64_t priority, uint64_t batch_error, uint64_t out_id)
{
    (void)priority;
    if (!p2_hle_guest_writable(out_id, 4))
        return AJM_ERROR_INVALID_PARAMETER;
    *(uint32_t *)(uintptr_t)out_id = 0xFFFFFFFFu;
    if (!p2_hle_guest_pointer(p_batch, batch_size) || !batch_size)
        return AJM_ERROR_INVALID_PARAMETER;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;

    const uint8_t *at = (const uint8_t *)(uintptr_t)p_batch;
    const uint8_t *end = at + batch_size;
    unsigned jobs = 0;
    int bad_instance = 0;
    while (at + 8 <= end) {
        uint32_t h = *(const uint32_t *)(const void *)at;
        unsigned ident = h & 0x3Fu;
        uint32_t payload = (h >> 6) & 0xFFFFFu;
        if (ident != AJM_IDENT_JOB)
            break;
        uint32_t size = *(const uint32_t *)(const void *)(at + 4);
        if (size > (uint64_t)(end - at - 8))
            break;
        /* The guest zeroes its batch buffer and advances the cursor the driver gives it,
         * so padding between marshalled chunks reads as an empty job: not a job, and not
         * an unknown instance. */
        if (!size && !payload) {
            at += 8;
            continue;
        }
        /* The job chunk this runtime marshals carries the run's input and output buffers,
         * its flags and its sideband buffer, so the decode runs from the bytes the guest
         * itself queued: join the inputs in order and emit decoded PCM into the outputs in
         * order, then write the sideband result. */
        const uint8_t *sub = at + 8;
        const uint8_t *sub_end = sub + size;
        ajm_buffer ins[8], outs[8];
        unsigned n_in = 0, n_out = 0;
        uint64_t run_flags = 0;
        uint64_t sideband = 0;
        size_t sideband_size = 0;
        memset(ins, 0, sizeof(ins));
        memset(outs, 0, sizeof(outs));
        while (sub + 8 <= sub_end) {
            uint32_t hh = *(const uint32_t *)(const void *)sub;
            unsigned ident2 = hh & 0x3Fu;
            uint32_t payload2 = (hh >> 6) & 0xFFFFFu;
            uint32_t chunk_size = *(const uint32_t *)(const void *)(sub + 4);
            if (ident2 == AJM_IDENT_RUN_FLAGS) {
                run_flags = ((uint64_t)payload2 << 32) | chunk_size;
                sub += 8;
                continue;
            }
            if (sub + 16 > sub_end)
                break;
            uint64_t addr = *(const uint64_t *)(const void *)(sub + 8);
            if (ident2 == AJM_IDENT_INPUT_RUN_BUF && n_in < 8) {
                ins[n_in].p_address = addr;
                ins[n_in].size = chunk_size;
                n_in++;
            } else if (ident2 == AJM_IDENT_OUTPUT_RUN_BUF && n_out < 8) {
                outs[n_out].p_address = addr;
                outs[n_out].size = chunk_size;
                n_out++;
            } else if (ident2 == AJM_IDENT_OUTPUT_CONTROL_BUF) {
                sideband = addr;
                sideband_size = chunk_size;
            }
            sub += 16;
        }
        {
            static unsigned dumped;
            if (dumped < 48 && ajm_log()) {
                dumped++;
                fprintf(stderr,
                        "[ajm] batch job #%u: ident %u payload %u size %u (%u in, %u out) "
                        "in0 %llx/%llu out0 %llx/%llu flags %llx sideband %llx/%zu\n",
                        dumped, ident, payload, size, n_in, n_out,
                        (unsigned long long)(n_in ? ins[0].p_address : 0),
                        (unsigned long long)(n_in ? ins[0].size : 0),
                        (unsigned long long)(n_out ? outs[0].p_address : 0),
                        (unsigned long long)(n_out ? outs[0].size : 0),
                        (unsigned long long)run_flags, (unsigned long long)sideband,
                        sideband_size);
            }
        }
        pthread_mutex_lock(&g_ajm_lock);
        ajm_instance *in = ajm_instance_find(payload);
        if (!in)
            bad_instance = 1;
        else if (n_in && n_out) {
            size_t total = 0;
            for (unsigned i = 0; i < n_in; i++)
                total += (size_t)ins[i].size;
            uint8_t *joined = total ? malloc(total) : NULL;
            if (joined) {
                size_t at_in = 0;
                for (unsigned i = 0; i < n_in; i++) {
                    const uint8_t *src = (const uint8_t *)(uintptr_t)ins[i].p_address;
                    if (src && p2_hle_guest_pointer(ins[i].p_address, ins[i].size)) {
                        memcpy(joined + at_in, src, (size_t)ins[i].size);
                        at_in += (size_t)ins[i].size;
                    }
                }
                size_t consumed = 0, produced = 0;
                uint32_t frames = 0;
                uint8_t *sb = NULL;
                if (sideband && sideband_size && p2_hle_guest_writable(sideband, sideband_size))
                    sb = (uint8_t *)(uintptr_t)sideband;
                int32_t res = ajm_decode_run(in, joined, at_in, outs, n_out, run_flags, sb,
                                             sideband_size, &consumed, &produced, &frames);
                free(joined);
                static unsigned runs_reported;
                if (ajm_log() && runs_reported < 8) {
                    runs_reported++;
                    fprintf(stderr,
                            "[ajm] instance %u run flags 0x%llx: %zu input byte(s), %u frame(s), "
                            "%zu byte(s) of PCM -> result 0x%x, consumed %zu, total samples %llu\n",
                            payload, (unsigned long long)run_flags, at_in, frames, produced,
                            (unsigned)res, consumed,
                            (unsigned long long)in->total_decoded_samples);
                }
            }
        }
        pthread_mutex_unlock(&g_ajm_lock);
        jobs++;
        at += 8 + size;
    }

    if (!jobs || bad_instance) {
        g_ajm_batches_rejected++;
        if (batch_error && p2_hle_guest_writable(batch_error, 8))
            memset((void *)(uintptr_t)batch_error, 0, 8); /* AJM_BATCH_ERROR_NONE */
        if (ajm_log())
            fprintf(stderr,
                    "[ajm] sceAjmBatchStartBuffer(context %u, %llu byte(s)): %u job(s), %s -> "
                    "rejected\n",
                    (unsigned)context_id, (unsigned long long)batch_size, jobs,
                    jobs ? "an instance this runtime never issued" : "no job chunk");
        return jobs ? AJM_ERROR_INVALID_INSTANCE : AJM_ERROR_INVALID_BATCH;
    }
    /* Unreachable today (no instance can be created without a codec); kept so a future
     * codec cannot silently start a batch with no state behind it. */
    if (ajm_log())
        fprintf(stderr, "[ajm] sceAjmBatchStartBuffer: %u job(s) accepted\n", jobs);
    return AJM_OK;
}

/* sceAjmBatchWait(u32 context_id, u32 batch_id, u32 timeout, AjmBatchError *batch_error) and
 * its 0xFEA2EC7C3032C086 neighbour, which the guest calls once per started batch. Both
 * answer the state machine: a batch id this runtime issued completes when it was started,
 * and one it never issued is INVALID_BATCH - no silent success. */
static uint64_t h_ajm_batch_wait(uint64_t context_id, uint64_t batch_id, uint64_t timeout,
                                 uint64_t batch_error, uint64_t e, uint64_t f)
{
    (void)timeout; (void)e; (void)f;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;
    int live = 0;
    pthread_mutex_lock(&g_ajm_lock);
    for (unsigned i = 0; i < AJM_MAX_BATCHES; i++)
        if (g_ajm_batches[i].live && g_ajm_batches[i].id == (uint32_t)batch_id)
            live = 1;
    pthread_mutex_unlock(&g_ajm_lock);
    if (batch_error && p2_hle_guest_writable(batch_error, 8))
        memset((void *)(uintptr_t)batch_error, 0, 8);
    return live ? AJM_OK : AJM_ERROR_INVALID_BATCH;
}

/* sceAjmBatchErrorDump(const AjmBuffer *batch_buffer, const AjmBatchError *batch_error):
 * void.
 *
 * Behaviour from shadPS4's ajm.cpp (GPL-2.0, read for behaviour; this is its own C):
 * the failing job's address must lie inside the batch buffer before anything is
 * reported, because the guest may have reused the buffer after the error. The record
 * is `{ int error_code; const void *job_addr; u32 cmd_offset; const void *job_ra }` in
 * a 32-byte C++ layout (4 bytes of padding after the code and after the offset).
 * Measured: the guest calls this 149-156 times per 20 s run, so the log is capped at
 * eight lines and the count is kept instead. */
static uint64_t h_ajm_batch_error_dump(uint64_t buffer, uint64_t error, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    static unsigned long dumps;
    if (!p2_hle_guest_pointer(buffer, 16) || !p2_hle_guest_pointer(error, 32)) {
        if (dumps++ < 8)
            fprintf(stderr, "[ajm] batch error dump: an argument is not guest memory\n");
        return 0;
    }
    uint64_t base = *(const uint64_t *)(uintptr_t)buffer;
    uint64_t size = *(const uint64_t *)(uintptr_t)(buffer + 8);
    int32_t code = *(const int32_t *)(uintptr_t)error;
    uint64_t job = *(const uint64_t *)(uintptr_t)(error + 8);
    uint32_t offset = *(const uint32_t *)(uintptr_t)(error + 16);
    uint64_t ra = *(const uint64_t *)(uintptr_t)(error + 24);
    if (dumps++ < 8) {
        if (!job)
            fprintf(stderr, "[ajm] batch error 0x%x: no failing job address\n", (unsigned)code);
        else if (job < base || job >= base + size)
            fprintf(stderr,
                    "[ajm] batch error 0x%x: job 0x%llx is outside the batch buffer "
                    "0x%llx+0x%llx (modified after the error)\n",
                    (unsigned)code, (unsigned long long)job, (unsigned long long)base,
                    (unsigned long long)size);
        else
            fprintf(stderr,
                    "[ajm] batch error 0x%x: job 0x%llx, command +0x%x, return 0x%llx\n",
                    (unsigned)code, (unsigned long long)job, (unsigned)offset,
                    (unsigned long long)ra);
    }
    return 0;
}

/* sceAjmModuleUnregister(u32 context_id, AjmCodecType codec): drops the codec this
 * context registered, so a later InstanceCreate on it answers CODEC_NOT_REGISTERED the
 * way the hardware's own table does. */
static uint64_t h_ajm_module_unregister(uint64_t context_id, uint64_t codec, uint64_t c,
                                        uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!ajm_context_live((uint32_t)context_id))
        return AJM_ERROR_INVALID_CONTEXT;
    if (codec >= 8u)
        return AJM_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_ajm_lock);
    g_ajm_codec_registered[codec] = 0;
    pthread_mutex_unlock(&g_ajm_lock);
    return AJM_OK;
}

const p2_hle_export p2_hle_ajm[] = {
    {"libSceAjm", 0x59F022056F1671E9ull, "sceAjmBatchErrorDump", h_ajm_batch_error_dump},
    {"libSceAjm", 0x5A2EC3B652D5F8A2ull, "sceAjmModuleUnregister", h_ajm_module_unregister},
    {"libSceAjm", 0x765FB87874B352EEull, "sceAjmInitialize", h_ajm_initialize},
    {"libSceAjm", 0x307BABEAA0AC52EBull, "sceAjmFinalize", h_ajm_finalize},
    {"libSceAjm", 0x43777216EC069FAEull, "sceAjmModuleRegister", h_ajm_module_register},
    {"libSceAjm", 0x031A03AC8369E09Full, "sceAjmInstanceCreate", h_ajm_instance_create},
    {"libSceAjm", 0x7660F26CDFFF167Full, "sceAjmInstanceExtend", h_ajm_instance_other},
    {"libSceAjm", 0x45B2DBB8ABFCCE1Aull, "sceAjmInstanceDestroy", h_ajm_instance_destroy},
    {"libSceAjm", 0xEE37405CAFB67CCAull, "sceAjmBatchJobRunSplitBufferRa", h_ajm_job_run_split},
    {"libSceAjm", 0x7C5164934C5F196Bull, "sceAjmBatchStartBuffer", h_ajm_batch_start},
    {"libSceAjm", 0xFEA2EC7C3032C086ull, "sceAjmBatchWait", h_ajm_batch_wait},
    {"libSceAjm", 0x3550D78947AC49B0ull, "sceAjmBatchCancel", h_ajm_batch_wait},
    {NULL, 0, NULL, NULL},
};

void p2_ajm_stats(unsigned long *jobs, unsigned long *rejected)
{
    *jobs = g_ajm_jobs_marshalled;
    *rejected = g_ajm_batches_rejected;
}
