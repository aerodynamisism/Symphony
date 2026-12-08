/* libSceAudioOut port lifetime, including sceAudioOutClose.
 *
 * `sceAudioOutClose` (NID 0xB35FFFB84F66045C) was the last unimplemented import in a normal
 * run (docs/BOOTLOG.md (kz)); it is called too rarely to observe in a short run, so the
 * semantics are pinned here instead of inferred from a sample. The module's own export table
 * is driven directly, which is the same entry point the import boundary calls.
 *
 * What is checked: a handle this runtime never produced is INVALID_PORT (never a silent 0);
 * Open fails before Init; a good Open returns the tagged handle; Close returns 0 and releases
 * the slot so the next Open reuses that same port id; closing the same handle twice answers
 * INVALID_PORT rather than succeeding twice; and a handle whose port-type bits do not match
 * the closed port is rejected, so the tag is validated and not just the index.
 */
#include "runtime/modules.h"
#include "runtime/modules/libaudioout.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern const p2_hle_export p2_hle_libaudioout[];

#define NID_INIT 0x25F10F5D5C6116A0ull
#define NID_OPEN 0x7A436FB13DB6AEC6ull
#define NID_CLOSE 0xB35FFFB84F66045Cull
#define NID_OUTPUT 0x40E42D6DE0EAB13Eull

#define AUDIO_OK 0u
#define AUDIO_INVALID_PORT 0x80260003u
#define AUDIO_NOT_INIT 0x8026000Fu

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static uint64_t call_nid(uint64_t nid, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                         uint64_t f)
{
    for (const p2_hle_export *e2 = p2_hle_libaudioout; e2->name; e2++) {
        if (e2->nid == nid)
            return e2->fn(a, b, c, d, e, f);
    }
    printf("FAIL export 0x%016llx is not registered\n", (unsigned long long)nid);
    failures++;
    return 0xFFFFFFFFu;
}

int main(void)
{
    /* A handle nothing produced: the close must say so, not succeed. */
    check(call_nid(NID_CLOSE, 0xDEADBEEFull, 0, 0, 0, 0, 0) == AUDIO_INVALID_PORT,
          "close of a foreign handle -> INVALID_PORT");

    /* Open before Init is not served. */
    check(call_nid(NID_OPEN, 0, 0, 0, 0x400, 0xBB80, 0) == AUDIO_NOT_INIT,
          "open before init -> NOT_INIT");

    check(call_nid(NID_INIT, 0, 0, 0, 0, 0, 0) == AUDIO_OK, "init -> 0");

    uint64_t h1 = call_nid(NID_OPEN, 0, 0, 0, 0x400, 0xBB80, 0);
    check((h1 >> 24) == 0x20 && (h1 & 0xFF) == 0, "open -> tagged handle on port 0");

    /* A close releases the port and succeeds exactly once. */
    check(call_nid(NID_CLOSE, h1, 0, 0, 0, 0, 0) == AUDIO_OK, "close -> 0");
    check(call_nid(NID_CLOSE, h1, 0, 0, 0, 0, 0) == AUDIO_INVALID_PORT,
          "close twice -> INVALID_PORT");

    /* The released slot is reusable, and the handle is the same one: the port id was freed,
     * not merely marked so that Open skips it. */
    uint64_t h2 = call_nid(NID_OPEN, 0, 0, 0, 0x400, 0xBB80, 0);
    check(h2 == h1, "reopen reuses the released port id");

    /* The port-type bits are part of the handle's identity. */
    check(call_nid(NID_CLOSE, h2 | (1ull << 16), 0, 0, 0, 0, 0) == AUDIO_INVALID_PORT,
          "close with a mismatched port type -> INVALID_PORT");

    /* Output on a closed port is refused, which is what "closed" has to mean to the guest. */
    check(call_nid(NID_CLOSE, h2, 0, 0, 0, 0, 0) == AUDIO_OK, "second close -> 0");
    check(call_nid(NID_OUTPUT, h2, 0, 0, 0, 0, 0) == AUDIO_INVALID_PORT,
          "output on a closed port -> INVALID_PORT");

    /* The guest's data format -> channel count and sample width. The run that produced the
     * captured WAV used format 5/7 (8-channel float), so these are the values the sink has to
     * agree with or the artifact's rate/channel fields are wrong. */
    struct {
        unsigned format, channels, bits;
    } const formats[] = {{0, 1, 16}, {1, 2, 16}, {2, 8, 16}, {3, 1, 32},
                         {4, 2, 32}, {5, 8, 32}, {6, 8, 16}, {7, 8, 32}, {8, 0, 0}};
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        unsigned ch = 99, bits = 99;
        p2_audio_out_format_info(formats[i].format, &ch, &bits);
        if (ch != formats[i].channels || bits != formats[i].bits) {
            printf("FAIL format %u -> %u ch / %u bits\n", formats[i].format, ch, bits);
            failures++;
        }
    }

    /* The canonical WAV header, byte for byte, in both sample widths. */
    unsigned char hdr[P2_AUDIO_WAV_HEADER_SIZE];
    p2_audio_wav_header(hdr, 48000, 8, 32, 0x1000);
    check(memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVEfmt ", 8) == 0,
          "wav header RIFF/WAVE/fmt");
    check(memcmp(hdr + 36, "data", 4) == 0, "wav header data chunk");
    check(hdr[20] == 3 && hdr[21] == 0, "32-bit header is IEEE float (tag 3)");
    check(hdr[22] == 8, "header channels = 8");
    check(hdr[24] == 0x80 && hdr[25] == 0xBB, "header rate = 48000 LE");
    check(hdr[32] == 32 && hdr[34] == 32 && hdr[35] == 0, "block align 32, bits 32");
    check(hdr[40] == 0x00 && hdr[41] == 0x10, "data size = 0x1000 LE");
    check(hdr[4] == 0x24 && hdr[5] == 0x10, "riff size = 36 + data");

    p2_audio_wav_header(hdr, 48000, 2, 16, 0x1000);
    check(hdr[20] == 1 && hdr[22] == 2 && hdr[32] == 4 && hdr[34] == 16,
          "16-bit header is PCM stereo with block align 4");

    /* Downmix to the host's interleaved stereo S16. The 8-channel float case is the one the
     * guest actually sends (format 5/7): channels 0/1 must come through, 2..7 must not leak. */
    {
        float in8[8 * 2] = {0.5f, -0.25f, 0.9f, 0.9f, 0.9f, 0.9f, 0.9f, 0.9f,
                            1.0f, -1.0f, 0.9f, 0.9f, 0.9f, 0.9f, 0.9f, 0.9f};
        int16_t out[4] = {0, 0, 0, 0};
        p2_audio_downmix_stereo(in8, 8, 32, out, 2);
        check(out[0] == 16383 && out[1] == -8191, "8ch float frame 0 -> ch0/ch1 only");
        check(out[2] == 32767 && out[3] == -32767, "8ch float frame 1 -> full scale");

        /* Out-of-range floats clamp instead of wrapping, and NaN cannot leak through. */
        float hot[4] = {2.0f, -2.0f, 0.0f, 0.0f};
        p2_audio_downmix_stereo(hot, 2, 32, out, 2);
        check(out[0] == 32767 && out[1] == -32767, "float input clamps to +-1.0");

        float nan_in[2] = {0.0f / 0.0f, 0.5f};
        p2_audio_downmix_stereo(nan_in, 2, 32, out, 1);
        check(out[0] == 0 && out[1] == 16383, "NaN becomes silence, neighbour survives");

        /* Format 6 (S16 8ch std) is 16-bit: the same channel take, no float interpretation. */
        int16_t in8s[8 * 2] = {1000, -1000, 7, 7, 7, 7, 7, 7, 32767, -32768, 7, 7, 7, 7, 7, 7};
        p2_audio_downmix_stereo(in8s, 8, 16, out, 2);
        check(out[0] == 1000 && out[1] == -1000 && out[2] == 32767 && out[3] == -32768,
              "8ch S16 frame passthrough");

        /* Mono is duplicated to both channels; an unknown format is silence, not noise. */
        int16_t mono[2] = {1234, -1234};
        p2_audio_downmix_stereo(mono, 1, 16, out, 2);
        check(out[0] == 1234 && out[1] == 1234 && out[2] == -1234 && out[3] == -1234,
              "mono duplicates to L/R");
        out[0] = out[1] = 1;
        p2_audio_downmix_stereo(mono, 0, 0, out, 1);
        check(out[0] == 0 && out[1] == 0, "unknown format downmixes to silence");
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("audioout: all checks passed\n");
    return 0;
}
