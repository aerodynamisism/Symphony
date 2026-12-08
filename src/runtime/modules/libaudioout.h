/* libSceAudioOut testable pieces.
 *
 * The audio-out module owns a port model and a host sink. Two parts of that are pure and
 * worth pinning from a test rather than from a run: the mapping from the guest's Orbis data
 * format to (channels, bits), and the canonical WAV header the sink writes. Both are here so
 * tests/test_audioout.c can check them without a guest and without touching the sink's file.
 */
#ifndef P2_RUNTIME_MODULES_LIBAUDIOOUT_H
#define P2_RUNTIME_MODULES_LIBAUDIOOUT_H

#include <stdint.h>

/* Byte offset the sink resumes at after the header; 44 is the canonical WAVE header size. */
#define P2_AUDIO_WAV_HEADER_SIZE 44u

/* OrbisAudioOut data format -> interleaved channel count and sample width in bits.
 * The public list: 0 S16 mono, 1 S16 stereo, 2 S16 8ch, 3 float mono, 4 float stereo,
 * 5 float 8ch, 6 S16 8ch std, 7 float 8ch std. A format outside that list is reported as
 * 0 channels so a caller can reject it instead of guessing. */
void p2_audio_out_format_info(unsigned format, unsigned *channels, unsigned *bits);

/* Converts one guest buffer to interleaved stereo signed 16-bit for the host device.
 * `channels`/`bits` come from p2_audio_out_format_info, i.e. the guest's own container:
 *   - 1 channel  -> both output channels carry it
 *   - 2 channels -> copied through
 *   - 8 channels -> channels 0 and 1 (the Orbis front pair; 2..7 are not folded in)
 *   - 0/other    -> silence, so a format outside the public list cannot emit noise
 * 32-bit input is IEEE float and is clamped to [-1, 1] before scaling; 16-bit input is
 * taken as-is. `dst` receives `frames * 2` samples. */
void p2_audio_downmix_stereo(const void *src, unsigned channels, unsigned bits, int16_t *dst,
                             unsigned frames);

/* Drains and closes the host device and finalises the WAV artifact. The runner ends with
 * _exit(), so atexit is not enough and every exit path calls this explicitly. */
void p2_audio_out_shutdown(void);

/* Writes the 44-byte canonical WAVE header for `data_bytes` of interleaved samples.
 * `bits` selects IEEE float (32, format tag 3) or signed 16-bit PCM (16, tag 1); anything
 * else is written as 16-bit PCM. Little-endian, as every platform this port targets uses. */
void p2_audio_wav_header(unsigned char *out, unsigned rate, unsigned channels, unsigned bits,
                         unsigned data_bytes);

#endif
