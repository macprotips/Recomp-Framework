// XAudio2 2.9 (xaudio2_9.dll) for 32-bit guests, on CoreAudio.
//
// An audio thread runs 10 ms processing passes at 48 kHz, paced by what the host's audio stream consumes. Each
// pass: OnProcessingPassStart (engine callbacks), OnVoiceProcessingPassStart(bytes still needed) for every running
// source voice, then source voices consume their queued buffers (play region, loops, frequency ratio, linear
// resampling), apply volume / channel volumes / output matrix and add into their outputs; submix voices run in
// processing-stage order into theirs; the mastering voice's mix goes to the device (downmixed to stereo). Buffer
// and stream events are collected under the engine lock and delivered after it is released, on the audio thread's
// own guest CPU, as XAudio2 calls them on its thread.
// Formats: PCM 8/16/24/32-bit, IEEE float (WAVEFORMATEX / EXTENSIBLE); others (ADPCM, xWMA) play silence and log.
// Effects: effect objects (CreateAudioReverb & co.) are accepted and pass audio through.
// Every structure is #pragma pack(1) in xaudio2.h; with 32-bit pointers that is also the natural layout.
#include "com32.h"
#include <time.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <unistd.h>
#include "host/time.h"
#include "host/audio.h"

#define S_OK 0
#define E_INVALIDARG 0x80070057u
#define E_NOINTERFACE 0x80004002u
#define XAUDIO2_E_INVALID_CALL 0x88960001u
#define XAUDIO2_END_OF_STREAM 0x40
#define XAUDIO2_LOOP_INFINITE 255
#define XAUDIO2_VOICE_NOSAMPLESPLAYED 0x100
#define RATE 48000
#define PASS 480   // frames per 10 ms pass
#define MAXQ 64
#define MAXSEND 8
#define MAXCH 8
#define MAXFX 8
// WAVEFORMATEX / WAVEFORMATEXTENSIBLE / ADPCMWAVEFORMAT
#define WAVEFORMAT_TAG 0
#define WAVEFORMAT_CHANNELS 2
#define WAVEFORMAT_RATE 4
#define WAVEFORMAT_BLOCK_ALIGN 12
#define WAVEFORMAT_BITS 14
#define WAVEFORMAT_EXTRA_SIZE 16
#define WAVEFORMAT_SUBFORMAT 24   // a GUID whose first 32 bits are the format tag
#define WAVEFORMATEXTENSIBLE_EXTRA 22
#define ADPCM_SAMPLES_PER_BLOCK 18
#define ADPCM_NUM_COEF 20
#define ADPCM_COEF 22   // { iCoef1, iCoef2 } pairs
#define ADPCM_MAX_COEF 32
#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_ADPCM 2
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

typedef struct {
    uint32_t flags;
    uint32_t bytes;
    uint32_t data;
    uint32_t play_begin;
    uint32_t play_len;
    uint32_t loop_begin;
    uint32_t loop_len;
    uint32_t loop_count;
    uint32_t context;
    uint64_t frames;
    int16_t *pcm;
} Buf;
enum { V_SOURCE, V_SUBMIX, V_MASTER };
typedef struct Voice {
    ComObj base;
    int kind;
    int dead;
    uint32_t flags;
    uint32_t channels;
    uint32_t rate;
    uint32_t stage;
    // source format
    uint32_t tag;
    uint32_t bits;
    uint32_t block_align;
    uint32_t is_float;
    // MS ADPCM
    uint32_t adpcm_samples_per_block;
    int16_t adpcm_coef[2][32];
    int adpcm_coef_count;
    float volume;
    float ratio;
    float max_ratio;
    float channel_volumes[MAXCH];
    uint32_t callback;   // IXAudio2VoiceCallback* (guest)
    int started;
    Buf queue[MAXQ];
    int queued_count;
    int current_started;   // queue[0] has begun playing (OnBufferStart was sent)
    double position;   // in source frames, within queue[0]
    double carry;   // overshoot past the last buffer's end, carried into the next
    uint64_t lap_start;   // first frame of the current pass through queue[0]
    int lap_changed;      // a loop or buffer just ended
    // the current frame and the one before it in play order, read once: games overwrite frames already played
    double cur_sample[MAXCH], prev_sample[MAXCH];
    uint64_t cur_frame;
    int cur_valid;
    uint32_t loops_left;
    uint64_t played;          // output frames rendered (statistics)
    double samples_played;    // GetState's SamplesPlayed, in source samples
    struct Voice *sends[MAXSEND];
    int send_count;
    int to_master;
    float matrix[MAXSEND][MAXCH * MAXCH];
    int matrix_set[MAXSEND];
    // gains at the end of the last pass (gains_this_pass)
    float gain_applied[MAXCH];   // volume x channel volume
    int gain_ready;
    float matrix_applied[MAXSEND][MAXCH * MAXCH];
    int matrix_ready[MAXSEND];
    float bus[PASS * MAXCH];   // submix/master input for this pass
    int bus_valid;   // received sound this pass
    int warned;
    int v27;   // XAudio2 2.7 structure layouts
    // effect chain (RT_F2_XAPO): the game's IXAPO objects, run in order on the voice's output
    int fx_count;
    uint32_t fx[MAXFX];   // IXAPO* (guest)
    uint32_t fx_channels[MAXFX];   // each effect's output channels
    int fx_inplace[MAXFX];
    int fx_enabled[MAXFX];
    uint32_t fx_memory;   // guest memory, laid out as FX_* below
    int stream_ended;   // played an END_OF_STREAM buffer; cleared by the next submit
    int starving;   // out of data mid-stream
} Voice;
typedef struct {
    ComObj base;
    int v27;   // created through COM (rt_xaudio27_create)
} Engine;

static pthread_mutex_t voices_mutex = PTHREAD_MUTEX_INITIALIZER;
static Voice **voices;   // every live voice
static int voice_count, voice_capacity;
static Voice *master;
static uint32_t engine_callbacks[16];
static int engine_callback_count;
static int engine_running = 1;
static int audio_started;

// ---------------- format and buffers ----------------
static double sample_at(const Voice *voice, const Buf *buffer, uint64_t frame, uint32_t ch) {
    if (buffer->pcm)
        return buffer->pcm[frame * voice->channels + ch] / 32768.0;
    const uint8_t *bytes = (const uint8_t *)G2H(buffer->data) + frame * voice->block_align + ch * (voice->bits / 8);
    if (voice->is_float) {
        float value;
        memcpy(&value, bytes, 4);
        return value;
    }
    switch (voice->bits) {
    case 8:
        return ((int)bytes[0] - 128) / 128.0;
    case 16: {
        int16_t sample;
        memcpy(&sample, bytes, 2);
        return sample / 32768.0;
    }
    case 24: {
        int32_t sample = (int32_t)((uint32_t)bytes[0] << 8 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 24);
        return sample / 2147483648.0;
    }
    case 32: {
        int32_t sample;
        memcpy(&sample, bytes, 4);
        return sample / 2147483648.0;
    }
    }
    return 0;
}
static int pcm_ok(const Voice *voice) {
    return (voice->tag == WAVE_FORMAT_PCM || voice->tag == WAVE_FORMAT_ADPCM || voice->is_float) && voice->block_align;
}
static uint64_t play_end(const Buf *buffer) {
    return buffer->play_len ? (uint64_t)buffer->play_begin + buffer->play_len : buffer->frames;
}
static uint64_t loop_end(const Buf *buffer) {
    return buffer->loop_len ? (uint64_t)buffer->loop_begin + buffer->loop_len : play_end(buffer);
}

typedef struct {
    uint32_t callback;
    int kind;
    uint32_t arg;
} Event;   // kind: 2 StreamEnd, 3 BufferStart, 4 BufferEnd, 5 LoopEnd
static Event *events;   // this pass's callbacks, sent after voices_mutex is released
static int event_count, event_capacity;
static void queue_event(Voice *voice, int kind, uint32_t arg) {
    if (!voice->callback)
        return;
    if (event_count == event_capacity) {
        event_capacity = event_capacity ? event_capacity * 2 : 4096;
        events = realloc(events, sizeof *events * (size_t)event_capacity);
    }
    events[event_count++] = (Event){ voice->callback, kind, arg };
}

// Like XAudio2, gain changes ramp over the next pass; a step at each pass join is heard as crackle.
// Gain at frame f: from + step * (f + 1).
static void gains_this_pass(float *applied, int *ready, const float *target, int count, int frames, float *from,
                            float *step) {
    for (int i = 0; i < count; i++) {
        from[i] = *ready ? applied[i] : target[i];
        step[i] = (target[i] - from[i]) / (float)frames;
        applied[i] = target[i];
    }
    *ready = 1;
}
// moves to `frame` of queue[0], keeping the frame before it
static void enter_frame(Voice *voice, const Buf *buffer, uint64_t frame) {
    int follows = voice->cur_valid && (voice->lap_changed ? frame == voice->lap_start : frame == voice->cur_frame + 1);
    for (uint32_t ch = 0; ch < voice->channels && ch < MAXCH; ch++) {
        double sample = sample_at(voice, buffer, frame, ch);
        voice->prev_sample[ch] = follows                     ? voice->cur_sample[ch]
                                 : frame > voice->lap_start ? sample_at(voice, buffer, frame - 1, ch)   // skipped to
                                                            : sample;
        voice->cur_sample[ch] = sample;
    }
    voice->cur_frame = frame;
    voice->cur_valid = 1;
    voice->lap_changed = 0;
}
static uint64_t starved_frames;   // sources out of data mid-stream, for log_dropouts
static int starved_voices;
static void note_starvation(Voice *voice, int frame_count) {
    if (voice->started && !voice->queued_count && voice->played && !voice->stream_ended) {
        starved_frames += (uint64_t)frame_count;
        starved_voices += !voice->starving;
        voice->starving = 1;
    } else if (voice->queued_count)
        voice->starving = 0;
}
// renders frame_count output frames of a source voice into out (its own channel count), consuming buffers
static void render_source(Voice *voice, float *out, int frame_count) {
    note_starvation(voice, frame_count);
    memset(out, 0, sizeof(float) * (size_t)frame_count * voice->channels);
    if (!voice->started || !voice->queued_count)
        return;
    if (!pcm_ok(voice)) {
        if (!voice->warned++)
            rt_log("[xaudio2] format tag 0x%x (%u bits) not supported yet: silence", voice->tag, voice->bits);
        // still consume buffers in real time so streams progress
    }
    double step = (double)voice->rate * voice->ratio / RATE;
    float gain_target[MAXCH], gain_from[MAXCH], gain_step[MAXCH];
    uint32_t gain_channels = voice->channels < MAXCH ? voice->channels : MAXCH;
    for (uint32_t ch = 0; ch < gain_channels; ch++)
        gain_target[ch] = voice->volume * voice->channel_volumes[ch];
    gains_this_pass(voice->gain_applied, &voice->gain_ready, gain_target, (int)gain_channels, frame_count, gain_from,
                    gain_step);
    for (int i = 0; i < frame_count && voice->queued_count; i++) {
        Buf *buffer = &voice->queue[0];
        if (!voice->current_started) {
            voice->current_started = 1;
            voice->lap_start = buffer->play_begin;
            voice->position = (double)buffer->play_begin + voice->carry;
            voice->carry = 0;
            voice->loops_left = buffer->loop_count;
            queue_event(voice, 3, buffer->context);
        }
        uint64_t frame = (uint64_t)voice->position;
        if (pcm_ok(voice) && frame < buffer->frames) {
            double frac = voice->position - (double)frame;
            // blend with the previous frame, never the next: a game streaming into a looping buffer may not have
            // written that one yet
            if (!voice->cur_valid || voice->lap_changed || frame != voice->cur_frame)
                enter_frame(voice, buffer, frame);
            for (uint32_t ch = 0; ch < voice->channels; ch++) {
                uint32_t gain_ch = ch < MAXCH ? ch : 0;
                double sample = voice->cur_sample[gain_ch], previous = voice->prev_sample[gain_ch];
                out[i * (int)voice->channels + (int)ch] = (float)(previous + (sample - previous) * frac) *
                                                          (gain_from[gain_ch] + gain_step[gain_ch] * (float)(i + 1));
            }
        }
        voice->position += step;
        voice->played++;
        voice->samples_played += step;   // games time lip sync by it
        // loop / end of the play region
        if (buffer->loop_count && voice->loops_left && voice->position >= (double)loop_end(buffer)) {
            voice->lap_changed = 1;
            voice->lap_start = buffer->loop_begin;
            voice->position -= (double)(loop_end(buffer) - buffer->loop_begin);
            if (voice->loops_left != XAUDIO2_LOOP_INFINITE)
                voice->loops_left--;
            queue_event(voice, 5, buffer->context);
        } else if (voice->position >= (double)play_end(buffer)) {
            voice->lap_changed = 1;
            voice->carry = voice->position - (double)play_end(buffer);
            queue_event(voice, 4, buffer->context);
            if (buffer->flags & XAUDIO2_END_OF_STREAM) {
                queue_event(voice, 2, 0);
                voice->stream_ended = 1;
                voice->samples_played = 0;
                voice->cur_valid = 0;
            }
            free(buffer->pcm);
            memmove(&voice->queue[0], &voice->queue[1], sizeof(Buf) * (size_t)(voice->queued_count - 1));
            voice->queued_count--;
            voice->current_started = 0;
        }
    }
}

// XAudio2's default matrices: identity for equal layouts, mono to the front pair, and standard downmixes
// (channel order FL FR C LFE BL BR SL SR; the LFE is dropped when downmixing)
static void default_matrix(uint32_t source_channels, uint32_t dest_channels, float *matrix) {
    memset(matrix, 0, sizeof(float) * MAXCH * MAXCH);
#define GAIN(out, in, gain) matrix[(out) * source_channels + (in)] = (gain)
    if (source_channels == dest_channels) {
        for (uint32_t i = 0; i < source_channels; i++)
            GAIN(i, i, 1.0f);
        return;
    }
    if (source_channels == 1) {
        GAIN(0, 0, 1.0f);
        if (dest_channels > 1)
            GAIN(1, 0, 1.0f);
        return;
    }
    if (dest_channels == 1) {
        for (uint32_t i = 0; i < source_channels; i++)
            if (i != 3 || source_channels < 4)
                GAIN(0, i, 1.0f / source_channels);
        return;
    }
    if (dest_channels == 2) {
        GAIN(0, 0, 1.0f);
        GAIN(1, 1, 1.0f);
        if (source_channels >= 3) {   // center
            GAIN(0, 2, 0.7071f);
            GAIN(1, 2, 0.7071f);
        }
        if (source_channels >= 6) {   // back / side pair
            GAIN(0, 4, 0.7071f);
            GAIN(1, 5, 0.7071f);
        }
        if (source_channels >= 8) {
            GAIN(0, 6, 0.7071f);
            GAIN(1, 7, 0.7071f);
        }
        if (source_channels == 4) {   // quad (FL FR BL BR): channel 2 is the back left, not the center set above
            GAIN(0, 2, 0.7071f);
            GAIN(1, 3, 0.7071f);
            GAIN(1, 2, 0);
        }
        return;
    }
    for (uint32_t i = 0; i < source_channels && i < dest_channels; i++)
        GAIN(i, i, 1.0f);
#undef GAIN
}
static uint32_t out_channels(const Voice *voice) {   // after its effects
    return voice->fx_count ? voice->fx_channels[voice->fx_count - 1] : voice->channels;
}
static void route(Voice *voice, const float *in, int frame_count) {
    int output_count = voice->send_count ? voice->send_count : 1;
    for (int k = 0; k < output_count; k++) {
        Voice *dest = voice->send_count ? voice->sends[k] : master;
        if (!dest || dest->dead)
            continue;
        dest->bus_valid = 1;
        float default_gains[MAXCH * MAXCH];
        const float *matrix = default_gains;
        if (voice->matrix_set[k])
            matrix = voice->matrix[k];
        else
            default_matrix(out_channels(voice), dest->channels, default_gains);
        uint32_t source_channels = out_channels(voice);
        uint32_t dest_channels = dest->channels;
        int gains = (int)(source_channels * dest_channels);
        float from[MAXCH * MAXCH], step[MAXCH * MAXCH];
        gains_this_pass(voice->matrix_applied[k], &voice->matrix_ready[k], matrix, gains, frame_count, from, step);
        for (int i = 0; i < frame_count; i++)
            for (uint32_t out_channel = 0; out_channel < dest_channels; out_channel++) {
                float acc = 0;
                for (uint32_t in_channel = 0; in_channel < source_channels; in_channel++) {
                    uint32_t g = out_channel * source_channels + in_channel;
                    acc += in[i * (int)source_channels + (int)in_channel] * (from[g] + step[g] * (float)(i + 1));
                }
                dest->bus[i * (int)dest_channels + (int)out_channel] += acc;
            }
    }
}

// ---------------- device output ----------------
#define RING (RATE / 2)   // 0.5 s of stereo frames
static float ring[RING * 2];
static _Atomic uint64_t ring_write, ring_read;
static HostAudioStream *stream;
static _Atomic uint64_t underrun_frames;   // frames the device wanted before they were mixed
static uint64_t clipped_samples;   // samples past full scale
static void out_cb(void *context, float *const *channels, uint32_t frame_count) {
    float *out = channels[0];
    uint64_t read_pos = ring_read;
    uint64_t write_pos = ring_write;
    for (uint32_t i = 0; i < frame_count; i++) {
        if (read_pos < write_pos) {
            out[2 * i] = ring[(read_pos % RING) * 2];
            out[2 * i + 1] = ring[(read_pos % RING) * 2 + 1];
            read_pos++;
        } else {
            out[2 * i] = out[2 * i + 1] = 0;
            underrun_frames++;
        }
    }
    ring_read = read_pos;
}
static int out_open(void) {
    stream = host_audio_stream_open(RATE, HOST_AUDIO_INTERLEAVED, out_cb, NULL);
    return stream && host_audio_stream_start(stream);
}

// ---------------- MS ADPCM ----------------
// Each block: per channel a predictor index, delta, sample1, sample2 (interleaved for stereo), then 4-bit codes,
// high nibble first. Output: sample2, sample1, then one sample per code.
static const int adpcm_adapt[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
static int16_t *adpcm_decode(const Voice *voice, const uint8_t *src, uint32_t bytes, uint64_t *frames_out) {
    uint32_t channels = voice->channels;
    uint32_t align = voice->block_align;
    uint32_t samples_per_block = voice->adpcm_samples_per_block;
    uint32_t block_count = bytes / align;
    int16_t *out = malloc((size_t)block_count * samples_per_block * channels * 2 + 16);
    uint64_t frame_count = 0;
    for (uint32_t block = 0; block < block_count; block++) {
        const uint8_t *in = src + (size_t)block * align;
        int predictor[2] = { 0, 0 };
        int delta[2];
        int sample1[2];
        int sample2[2];
        for (uint32_t channel = 0; channel < channels; channel++)
            predictor[channel] = in[channel] < voice->adpcm_coef_count ? in[channel] : 0;
        in += channels;
        for (uint32_t channel = 0; channel < channels; channel++) {
            delta[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        for (uint32_t channel = 0; channel < channels; channel++) {
            sample1[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        for (uint32_t channel = 0; channel < channels; channel++) {
            sample2[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        int16_t *block_out = out + frame_count * channels;
        for (uint32_t channel = 0; channel < channels; channel++)
            block_out[channel] = (int16_t)sample2[channel];
        for (uint32_t channel = 0; channel < channels; channel++)
            block_out[channels + channel] = (int16_t)sample1[channel];
        uint32_t sample_index = 2 * channels;
        uint32_t total = samples_per_block * channels;
        const uint8_t *end = src + (size_t)(block + 1) * align;
        for (; sample_index < total && in < end; in++) {
            for (int half = 0; half < 2 && sample_index < total; half++, sample_index++) {
                uint32_t channel = sample_index % channels;
                int nibble = half == 0 ? *in >> 4 : *in & 15;
                int signed_nibble = nibble >= 8 ? nibble - 16 : nibble;
                int predicted = (sample1[channel] * voice->adpcm_coef[0][predictor[channel]] +
                                 sample2[channel] * voice->adpcm_coef[1][predictor[channel]]) /
                                    256 +
                                signed_nibble * delta[channel];
                if (predicted > 32767)
                    predicted = 32767;
                else if (predicted < -32768)
                    predicted = -32768;
                sample2[channel] = sample1[channel];
                sample1[channel] = predicted;
                block_out[sample_index] = (int16_t)predicted;
                delta[channel] = adpcm_adapt[nibble] * delta[channel] / 256;
                if (delta[channel] < 16)
                    delta[channel] = 16;
            }
        }
        frame_count += samples_per_block;
    }
    *frames_out = frame_count;
    return out;
}

// ---------------- effect chains (RT_F2_XAPO) ----------------
// The game's IXAPO objects, locked for float at the mixing rate when the chain is set, then run every pass on the
// voice's output.
enum { XAPO_QUERY_INTERFACE, XAPO_ADDREF, XAPO_RELEASE, XAPO_GET_REGISTRATION, XAPO_LOCK = 8, XAPO_UNLOCK = 9,
       XAPO_PROCESS = 10 };
#define XAPO_FLAG_INPLACE_SUPPORTED 0x10
#define XAPO_REGISTRATION_FLAGS 1048   // XAPO_REGISTRATION_PROPERTIES.Flags
// layout of Voice.fx_memory: two audio buffers, then parameter blocks
#define FX_BUFFER_BYTES (PASS * MAXCH * 4)
#define FX_PARAMS (2 * FX_BUFFER_BYTES)   // XAPO_PROCESS_BUFFER_PARAMETERS in (12) and out (12)
#define FX_FORMATS (FX_PARAMS + 32)   // two WAVEFORMATEXTENSIBLEs (40 each)
#define FX_LOCK (FX_FORMATS + 80)   // XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS in (8) and out (8)
#define FX_SCRATCH (FX_LOCK + 16)
#define FX_MEMORY (FX_SCRATCH + 32)
static const uint8_t IID_IXAPO[16] = { 0x01, 0xC0, 0x0B, 0xA9, 0x97, 0xE8, 0x97, 0xE8,
                                       0x55, 0xE4, 0x9E, 0x47, 0x00, 0x00, 0x00, 0x00 };
static uint32_t fx_call(CPU *c, uint32_t object, int slot, int nargs, const uint32_t *more) {
    uint32_t args[6] = { object };
    for (int i = 0; i < nargs; i++)
        args[1 + i] = more[i];
    return guest_call(c, rd32(rd32(object) + 4u * (uint32_t)slot), nargs + 1, args);
}
static uint32_t channel_mask(uint32_t channels) {
    switch (channels) {
    case 1: return 0x4;
    case 2: return 0x3;
    case 4: return 0x33;
    case 6: return 0x3F;
    case 8: return 0xFF;
    }
    return 0;
}
static void write_float_format(uint32_t at, uint32_t channels) {   // WAVEFORMATEXTENSIBLE, IEEE float, mixing rate
    static const uint8_t float_subtype[16] = { 0x03, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
    wr16(at, 0xFFFE);
    wr16(at + 2, channels);
    wr32(at + 4, RATE);
    wr32(at + 8, RATE * 4 * channels);
    wr16(at + 12, 4 * channels);
    wr16(at + 14, 32);
    wr16(at + 16, 22);
    wr16(at + 18, 32);
    wr32(at + 20, channel_mask(channels));
    memcpy(G2H(at + 24), float_subtype, 16);
}
static void fx_release_all(CPU *c, int count, const uint32_t *effects) {   // a chain no longer on the mixer
    for (int i = 0; i < count; i++) {
        fx_call(c, effects[i], XAPO_UNLOCK, 0, NULL);
        fx_call(c, effects[i], XAPO_RELEASE, 0, NULL);
    }
}
// XAUDIO2_EFFECT_CHAIN { EffectCount, pEffectDescriptors }; descriptor { pEffect, InitialState, OutputChannels }
static uint32_t fx_set_chain(CPU *c, Voice *voice, uint32_t chain) {
    int count = 0;
    uint32_t effects[MAXFX] = { 0 }, channels[MAXFX] = { 0 };
    int inplace[MAXFX] = { 0 }, enabled[MAXFX] = { 0 };
    if (!voice->fx_memory)
        voice->fx_memory = gmalloc(FX_MEMORY);
    uint32_t memory = voice->fx_memory;
    uint32_t in_channels = voice->channels;
    for (uint32_t i = 0; chain && i < rd32(chain) && i < MAXFX; i++) {
        uint32_t descriptor = rd32(chain + 4) + 12 * i;
        uint32_t effect = rd32(descriptor);
        uint32_t out = rd32(descriptor + 8) ? rd32(descriptor + 8) : in_channels;
        memcpy(G2H(memory + FX_SCRATCH), IID_IXAPO, 16);
        uint32_t qi_args[2] = { memory + FX_SCRATCH, memory + FX_SCRATCH + 16 };
        if (!effect || out > MAXCH || fx_call(c, effect, XAPO_QUERY_INTERFACE, 2, qi_args)) {
            rt_log("[xaudio2] effect %u (%08x, %u ch) is not an IXAPO: left out", i, effect, out);
            continue;
        }
        uint32_t xapo = rd32(memory + FX_SCRATCH + 16);
        uint32_t flags = 0;
        uint32_t reg_args[1] = { memory + FX_SCRATCH + 20 };
        if (!fx_call(c, xapo, XAPO_GET_REGISTRATION, 1, reg_args) && rd32(memory + FX_SCRATCH + 20)) {
            uint32_t registration = rd32(memory + FX_SCRATCH + 20);   // ours to free (CoTaskMemAlloc)
            flags = rd32(registration + XAPO_REGISTRATION_FLAGS);
            gfree(registration);
        }
        write_float_format(memory + FX_FORMATS, in_channels);
        write_float_format(memory + FX_FORMATS + 40, out);
        wr32(memory + FX_LOCK, memory + FX_FORMATS);
        wr32(memory + FX_LOCK + 4, PASS);
        wr32(memory + FX_LOCK + 8, memory + FX_FORMATS + 40);
        wr32(memory + FX_LOCK + 12, PASS);
        uint32_t lock_args[4] = { 1, memory + FX_LOCK, 1, memory + FX_LOCK + 8 };
        uint32_t hr = fx_call(c, xapo, XAPO_LOCK, 4, lock_args);
        if (hr) {
            rt_log("[xaudio2] effect %u (%08x) LockForProcess(%u -> %u ch) -> 0x%x: left out", i, effect, in_channels,
                   out, hr);
            fx_call(c, xapo, XAPO_RELEASE, 0, NULL);
            continue;
        }
        effects[count] = xapo;
        channels[count] = out;
        inplace[count] = (flags & XAPO_FLAG_INPLACE_SUPPORTED) && out == in_channels;
        enabled[count] = rd32(descriptor + 4) != 0;
        if (rt_verbose)
            rt_log("[xaudio2] voice %08x effect %d: %08x (Process %08x) %u -> %u ch, flags 0x%x%s", voice->base.guest,
                   count, xapo, rd32(rd32(xapo) + 4 * XAPO_PROCESS), in_channels, out, flags,
                   enabled[count] ? "" : ", off");
        count++;
        in_channels = out;
    }
    pthread_mutex_lock(&voices_mutex);
    int old_count = voice->fx_count;
    uint32_t old[MAXFX];
    memcpy(old, voice->fx, sizeof old);
    voice->fx_count = count;
    memcpy(voice->fx, effects, sizeof effects);
    memcpy(voice->fx_channels, channels, sizeof channels);
    memcpy(voice->fx_inplace, inplace, sizeof inplace);
    memcpy(voice->fx_enabled, enabled, sizeof enabled);
    pthread_mutex_unlock(&voices_mutex);
    fx_release_all(c, old_count, old);
    return S_OK;
}
// Runs the voice's effects on buffer; valid is false for silence, which lets idle effects skip their work. Returns
// whether the output is valid. Called under voices_mutex.
// ponytail: move Process out of the lock if an effect ever calls back into XAudio2
static int fx_run(CPU *c, Voice *voice, float *buffer, int valid) {
    uint32_t memory = voice->fx_memory;
    uint32_t channels = voice->channels;
    memcpy(G2H(memory), buffer, sizeof(float) * PASS * channels);
    uint32_t current = memory;
    for (int i = 0; i < voice->fx_count; i++) {
        uint32_t output = voice->fx_inplace[i] ? current : current == memory ? memory + FX_BUFFER_BYTES : memory;
        uint32_t in_params = memory + FX_PARAMS, out_params = memory + FX_PARAMS + 12;
        wr32(in_params, current);
        wr32(in_params + 4, (uint32_t)valid);   // XAPO_BUFFER_VALID (1) / XAPO_BUFFER_SILENT (0)
        wr32(in_params + 8, PASS);
        wr32(out_params, output);
        wr32(out_params + 4, (uint32_t)valid);
        wr32(out_params + 8, PASS);
        uint32_t args[5] = { 1, in_params, 1, out_params, (uint32_t)voice->fx_enabled[i] };
        fx_call(c, voice->fx[i], XAPO_PROCESS, 5, args);
        valid = rd32(out_params + 4) != 0;
        if (!valid)
            memset(G2H(output), 0, sizeof(float) * PASS * voice->fx_channels[i]);
        current = output;
        channels = voice->fx_channels[i];
    }
    memcpy(buffer, G2H(current), sizeof(float) * PASS * channels);
    return valid;
}

// ---------------- the audio thread ----------------
RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *t);
static void call_method(CPU *c, uint32_t obj, int slot, int nargs, uint32_t arg1, uint32_t arg2) {
    uint32_t args[3] = { obj, arg1, arg2 };
    guest_call(c, rd32(rd32(obj) + 4u * (uint32_t)slot), nargs + 1, args);
}
static uint32_t bytes_needed(Voice *voice) {   // what one pass will consume beyond the queued data
    if (!voice->started || !pcm_ok(voice))
        return 0;
    double need = PASS * (double)voice->rate * voice->ratio / RATE + 2;
    for (int i = 0; i < voice->queued_count && need > 0; i++) {
        const Buf *buffer = &voice->queue[i];
        int current = i == 0 && voice->current_started;
        // count the loops still to come; an endless loop needs nothing
        uint32_t loops = current ? voice->loops_left : buffer->loop_count;
        if (loops == XAUDIO2_LOOP_INFINITE)
            return 0;
        double left = (double)play_end(buffer) - (current ? voice->position : (double)buffer->play_begin);
        if (loops)
            left += (double)loops * (double)(loop_end(buffer) - buffer->loop_begin);
        need -= left > 0 ? left : 0;
    }
    if (need <= 0)
        return 0;
    if (voice->tag == WAVE_FORMAT_ADPCM && voice->adpcm_samples_per_block)
        return (uint32_t)((need + voice->adpcm_samples_per_block - 1) / voice->adpcm_samples_per_block) *
               voice->block_align;   // whole ADPCM blocks
    return (uint32_t)need * voice->block_align;
}
// like CoreAudio's I/O threads: up to 5 ms of work in each 10 ms pass
static void set_realtime_priority(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    double ticks_per_ms = 1e6 * timebase.denom / timebase.numer;
    thread_time_constraint_policy_data_t policy = {
        .period = (uint32_t)(10 * ticks_per_ms),
        .computation = (uint32_t)(5 * ticks_per_ms),
        .constraint = (uint32_t)(10 * ticks_per_ms),
        .preemptible = 1,
    };
    kern_return_t result = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                             (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (result != KERN_SUCCESS)
        rt_log("[xaudio2] no real-time schedule for the mixer (%d)", result);
}
static void log_dropouts(void) {
    if (starved_voices) {
        rt_log("[xaudio2] last 10 s: %d voices ran out of data mid-stream, %.0f ms of gaps in all", starved_voices,
               (double)starved_frames / RATE * 1000);
        starved_voices = 0;
        starved_frames = 0;
    }
    if (underrun_frames || clipped_samples) {
        rt_log("[xaudio2] last 10 s: output ran dry for %llu frames, %llu samples clipped",
               (unsigned long long)underrun_frames, (unsigned long long)clipped_samples);
        underrun_frames = 0;
        clipped_samples = 0;
    }
}
static void clear_buses(void) {
    for (int i = 0; i < voice_count; i++)
        if (voices[i]->kind != V_SOURCE) {
            memset(voices[i]->bus, 0, sizeof voices[i]->bus);
            voices[i]->bus_valid = 0;
        }
}
static void mix_sources(CPU *c) {
    static float source_out[PASS * MAXCH];
    for (int i = 0; i < voice_count; i++) {
        Voice *voice = voices[i];
        if (voice->kind != V_SOURCE || voice->dead)
            continue;
        int valid = voice->started && voice->queued_count;
        render_source(voice, source_out, PASS);
        if (voice->fx_count && voice->started)
            valid = fx_run(c, voice, source_out, valid);
        if (voice->started && valid)
            route(voice, source_out, PASS);
    }
}
// in ascending processing stage
static void mix_submixes(CPU *c) {
    for (int64_t done = -1;;) {
        int64_t stage = INT64_MAX;
        for (int i = 0; i < voice_count; i++)
            if (voices[i]->kind == V_SUBMIX && !voices[i]->dead && voices[i]->stage > done &&
                voices[i]->stage < stage)
                stage = voices[i]->stage;
        if (stage == INT64_MAX)
            break;
        for (int i = 0; i < voice_count; i++) {
            Voice *voice = voices[i];
            if (voice->kind != V_SUBMIX || voice->dead || voice->stage != stage)
                continue;
            int valid = voice->bus_valid;
            if (voice->fx_count)
                valid = fx_run(c, voice, voice->bus, valid);
            if (!valid)
                continue;
            uint32_t bus_channels = out_channels(voice);
            float target[MAXCH], from[MAXCH], step[MAXCH];
            for (uint32_t ch = 0; ch < bus_channels; ch++)
                target[ch] = voice->volume * voice->channel_volumes[ch];
            gains_this_pass(voice->gain_applied, &voice->gain_ready, target, (int)bus_channels, PASS, from, step);
            for (int k = 0; k < PASS * (int)bus_channels; k++) {
                uint32_t ch = (uint32_t)k % bus_channels;
                voice->bus[k] *= from[ch] + step[ch] * (float)(k / (int)bus_channels + 1);
            }
            route(voice, voice->bus, PASS);
        }
        done = stage;
    }
}
// the master bus to the device's ring, folded down to stereo
static void output_master(CPU *c, int have_out) {
    if (master->fx_count)
        fx_run(c, master, master->bus, master->bus_valid);
    if (!have_out)
        return;
    uint32_t master_channels = out_channels(master);
    float master_from, master_step;
    gains_this_pass(master->gain_applied, &master->gain_ready, &master->volume, 1, PASS, &master_from,
                    &master_step);
    for (int i = 0; i < PASS; i++, ring_write++) {
        float master_gain = master_from + master_step * (float)(i + 1);
        float left = master->bus[i * (int)master_channels] * master_gain;
        float right = master_channels > 1 ? master->bus[i * (int)master_channels + 1] * master_gain : left;
        if (master_channels > 2) {   // FL FR FC LFE BL BR: center and rears at -3 dB
            const float *frame = &master->bus[i * (int)master_channels];
            left += 0.707f * master_gain * frame[2];
            right += 0.707f * master_gain * frame[2];
            if (master_channels >= 6) {
                left += 0.707f * master_gain * frame[4];
                right += 0.707f * master_gain * frame[5];
            }
        }
        clipped_samples += (fabsf(left) > 1) + (fabsf(right) > 1);
        ring[(ring_write % RING) * 2] = left > 1 ? 1 : left < -1 ? -1 : left;
        ring[(ring_write % RING) * 2 + 1] = right > 1 ? 1 : right < -1 ? -1 : right;
    }
    static FILE *out_dump;   // RT_AUDIO_OUT=<file>: the output as raw stereo float32
    static int out_dump_tried;
    if (!out_dump_tried++ && getenv("RT_AUDIO_OUT"))
        out_dump = fopen(getenv("RT_AUDIO_OUT"), "wb");
    if (out_dump)
        for (int i = 0; i < PASS; i++)
            fwrite(&ring[((ring_write - PASS + (uint64_t)i) % RING) * 2], sizeof(float), 2, out_dump);
}
static void *audio_main(void *arg) {
    (void)arg;
    set_realtime_priority();
    RtThread *thread = rt_thread_new(0x100000);
    rt_thread_attach(thread);
    CPU *c = thread->cpu;
    int have_out = out_open();
    if (!have_out)
        rt_log("[xaudio2] no CoreAudio output: mixing silently");
    uint64_t start_ns = host_uptime_ns();
    uint64_t passes = 0;
    uint64_t last_pass_ns = 0;
    for (;;) {
        // keep about 6 passes queued, at least 8 ms apart unless the device is about to run dry: games refill their
        // buffers between passes, and back-to-back passes would play what isn't written yet
        if (have_out) {
            while (ring_write - ring_read > 6 * PASS ||
                   (ring_write - ring_read > 3 * PASS && host_uptime_ns() - last_pass_ns < 8000000))
                usleep(1000);
            last_pass_ns = host_uptime_ns();
        } else {
            uint64_t due = start_ns + passes * 10000000ull;
            uint64_t now = host_uptime_ns();
            if (due > now)
                usleep((useconds_t)((due - now) / 1000));
        }
        passes++;
        if (passes % 1000 == 0)   // every 10 s
            log_dropouts();
        if (!engine_running) {
            if (have_out) {
                for (int i = 0; i < PASS; i++, ring_write++)
                    ring[(ring_write % RING) * 2] = ring[(ring_write % RING) * 2 + 1] = 0;
            }
            continue;
        }
        // pass start: engine callbacks, then each source voice's OnVoiceProcessingPassStart(bytes required)
        pthread_mutex_lock(&voices_mutex);
        uint32_t engine_callbacks_copy[16];
        int engine_callbacks_copy_count = engine_callback_count;
        memcpy(engine_callbacks_copy, engine_callbacks, sizeof engine_callbacks_copy);
        static uint32_t *pass_callbacks, *pass_bytes_needed;
        static int pass_capacity;
        if (pass_capacity < voice_count) {
            pass_capacity = voice_capacity;
            pass_callbacks = realloc(pass_callbacks, sizeof *pass_callbacks * (size_t)pass_capacity);
            pass_bytes_needed = realloc(pass_bytes_needed, sizeof *pass_bytes_needed * (size_t)pass_capacity);
        }
        int pass_callback_count = 0;
        for (int i = 0; i < voice_count; i++) {
            Voice *voice = voices[i];
            if (voice->kind == V_SOURCE && !voice->dead && voice->callback && voice->started) {
                pass_callbacks[pass_callback_count] = voice->callback;
                pass_bytes_needed[pass_callback_count++] = bytes_needed(voice);
            }
        }
        pthread_mutex_unlock(&voices_mutex);
        for (int i = 0; i < engine_callbacks_copy_count; i++)
            call_method(c, engine_callbacks_copy[i], 0, 0, 0, 0);   // OnProcessingPassStart
        for (int i = 0; i < pass_callback_count; i++)
            call_method(c, pass_callbacks[i], 0, 1, pass_bytes_needed[i], 0);   // OnVoiceProcessingPassStart
        // mix
        pthread_mutex_lock(&voices_mutex);
        clear_buses();
        mix_sources(c);
        mix_submixes(c);
        if (master)
            output_master(c, have_out);
        static Event *pass_events;
        static int pass_events_capacity;
        if (pass_events_capacity < event_count) {
            pass_events_capacity = event_capacity;
            pass_events = realloc(pass_events, sizeof *pass_events * (size_t)pass_events_capacity);
        }
        int pass_event_count = event_count;
        if (event_count)
            memcpy(pass_events, events, sizeof(Event) * (size_t)event_count);
        event_count = 0;
        pthread_mutex_unlock(&voices_mutex);
        // events, then pass end
        for (int i = 0; i < pass_event_count; i++) {
            switch (pass_events[i].kind) {
            case 2:   // OnStreamEnd
                call_method(c, pass_events[i].callback, 2, 0, 0, 0);
                break;
            case 3:   // OnBufferStart(context)
                call_method(c, pass_events[i].callback, 3, 1, pass_events[i].arg, 0);
                break;
            case 4:   // OnBufferEnd(context)
                call_method(c, pass_events[i].callback, 4, 1, pass_events[i].arg, 0);
                break;
            case 5:   // OnLoopEnd(context)
                call_method(c, pass_events[i].callback, 5, 1, pass_events[i].arg, 0);
                break;
            }
        }
        for (int i = 0; i < pass_callback_count; i++)
            call_method(c, pass_callbacks[i], 1, 0, 0, 0);   // OnVoiceProcessingPassEnd
        for (int i = 0; i < engine_callbacks_copy_count; i++)
            call_method(c, engine_callbacks_copy[i], 1, 0, 0, 0);   // OnProcessingPassEnd
    }
    return NULL;
}
static void start_audio(void) {
    if (audio_started++)
        return;
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16u << 20);
    pthread_create(&thread, &attributes, audio_main, NULL);
}

// ---------------- voices ----------------
#define V ((Voice *)self)
// XAUDIO2_VOICE_SENDS { SendCount +0, pSends +4 }; XAUDIO2_SEND_DESCRIPTOR { Flags +0, pOutputVoice +4 } (8 bytes)
#define SENDS_COUNT 0
#define SENDS_DESCRIPTORS 4
#define SEND_DESCRIPTOR_SIZE 8
#define SEND_OUTPUT_VOICE 4
static void parse_sends(Voice *voice, uint32_t sends) {
    voice->send_count = 0;
    memset(voice->matrix_set, 0, sizeof voice->matrix_set);
    if (!sends)
        return;
    uint32_t count = rd32(sends + SENDS_COUNT);
    uint32_t descriptors = rd32(sends + SENDS_DESCRIPTORS);
    for (uint32_t i = 0; i < count && i < MAXSEND; i++) {
        // 2.4 and later (2.7 included) use send descriptors; only 2.0-2.3 had a plain array of voices
        uint32_t slot = descriptors + SEND_DESCRIPTOR_SIZE * i + SEND_OUTPUT_VOICE;
        Voice *dst = (Voice *)com_host(rd32(slot));
        if (dst)
            voice->sends[voice->send_count++] = dst;
    }
}
static int send_index(Voice *voice, uint32_t dest) {
    if (!voice->send_count)
        return (!dest || com_host(dest) == &master->base) ? 0 : -1;
    for (int i = 0; i < voice->send_count; i++)
        if (&voice->sends[i]->base == com_host(dest))
            return i;
    return !dest ? 0 : -1;
}
// XAUDIO2_VOICE_DETAILS (2.9): CreationFlags, ActiveFlags, InputChannels, InputSampleRate
#define DETAILS_CREATION_FLAGS 0
#define DETAILS_ACTIVE_FLAGS 4
#define DETAILS_INPUT_CHANNELS 8
#define DETAILS_INPUT_RATE 12
static uint32_t v_GetVoiceDetails(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1) && V->v27) {   // 2.7: CreationFlags, InputChannels, InputSampleRate (no ActiveFlags)
        wr32(M(1), V->flags);
        wr32(M(1) + 4, V->channels);
        wr32(M(1) + 8, V->rate);
    } else if (M(1)) {
        wr32(M(1) + DETAILS_CREATION_FLAGS, V->flags);
        wr32(M(1) + DETAILS_ACTIVE_FLAGS, V->flags);
        wr32(M(1) + DETAILS_INPUT_CHANNELS, V->channels);
        wr32(M(1) + DETAILS_INPUT_RATE, V->rate);
    }
    return S_OK;
}
static uint32_t v_SetOutputVoices(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    parse_sends(V, M(1));
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t v_ok(CPU *c, ComObj *self, const ComMethod *m) {
    return S_OK;
}
static uint32_t v_GetEffectState(CPU *c, ComObj *self, const ComMethod *m) {   // (index, BOOL *)
    if (M(2))
        wr32(M(2), M(1) < (uint32_t)V->fx_count ? (uint32_t)V->fx_enabled[M(1)] : 1);
    return S_OK;
}
static uint32_t v_SetEffectChain(CPU *c, ComObj *self, const ComMethod *m) {
    return (rt_game.features2 & RT_F2_XAPO) ? fx_set_chain(c, V, M(1)) : S_OK;
}
static uint32_t v_EnableEffect(CPU *c, ComObj *self, const ComMethod *m) {   // (index, OperationSet)
    if (M(1) < (uint32_t)V->fx_count)
        V->fx_enabled[M(1)] = 1;
    return S_OK;
}
// Set/GetEffectParameters(index, pParameters, size): the effect's IXAPOParameters slot 3 or 4, called on the caller's
// thread as XAudio2 does
static uint32_t fx_parameters(CPU *c, ComObj *self, const ComMethod *m, int slot) {
    pthread_mutex_lock(&voices_mutex);
    uint32_t effect = M(1) < (uint32_t)V->fx_count ? V->fx[M(1)] : 0, memory = V->fx_memory;
    pthread_mutex_unlock(&voices_mutex);
    if (!effect || !M(2))
        return E_INVALIDARG;
    static const uint8_t IID_IXAPOParameters[16] = { 0x01, 0xC0, 0x0B, 0xA9, 0x97, 0xE8, 0x97, 0xE8,
                                                     0x55, 0xE4, 0x9E, 0x47, 0x00, 0x00, 0x00, 0x01 };
    uint32_t scratch = memory + FX_SCRATCH + 24;   // ponytail: races SetEffectChain on the same voice
    memcpy(G2H(memory + FX_SCRATCH), IID_IXAPOParameters, 16);
    uint32_t qi_args[2] = { memory + FX_SCRATCH, scratch };
    if (fx_call(c, effect, XAPO_QUERY_INTERFACE, 2, qi_args))
        return E_NOINTERFACE;
    uint32_t parameters = rd32(scratch);
    uint32_t args[2] = { M(2), M(3) };
    fx_call(c, parameters, slot, 2, args);
    fx_call(c, parameters, XAPO_RELEASE, 0, NULL);
    return S_OK;
}
static uint32_t v_SetEffectParameters(CPU *c, ComObj *self, const ComMethod *m) { return fx_parameters(c, self, m, 3); }
static uint32_t v_GetEffectParameters(CPU *c, ComObj *self, const ComMethod *m) { return fx_parameters(c, self, m, 4); }
static uint32_t v_DisableEffect(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1) < (uint32_t)V->fx_count)
        V->fx_enabled[M(1)] = 0;
    return S_OK;
}
// XAUDIO2_FILTER_PARAMETERS {type, freq, 1/Q}
static uint32_t v_GetFilterParameters(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1)) {
        wr32(M(1), 0);
        wrf(M(1) + 4, 1.0f);
        wrf(M(1) + 8, 1.0f);
    }
    return S_OK;
}
static uint32_t v_GetOutputFilterParameters(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(2)) {
        wr32(M(2), 0);
        wrf(M(2) + 4, 1.0f);
        wrf(M(2) + 8, 1.0f);
    }
    return S_OK;
}
static uint32_t v_SetVolume(CPU *c, ComObj *self, const ComMethod *m) {
    V->volume = MF(1);
    return S_OK;
}
static uint32_t v_GetVolume(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wrf(M(1), V->volume);
    return S_OK;
}
static uint32_t v_SetChannelVolumes(CPU *c, ComObj *self, const ComMethod *m) {
    for (uint32_t i = 0; i < M(1) && i < MAXCH; i++)
        V->channel_volumes[i] = rdf(M(2) + 4 * i);
    return S_OK;
}
static uint32_t v_GetChannelVolumes(CPU *c, ComObj *self, const ComMethod *m) {
    for (uint32_t i = 0; i < M(1) && i < MAXCH; i++)
        wrf(M(2) + 4 * i, V->channel_volumes[i]);
    return S_OK;
}
// SetOutputMatrix(dest, SourceChannels, DestinationChannels, const float *matrix, OperationSet)
static uint32_t v_SetOutputMatrix(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t source_channels = M(2);
    uint32_t dest_channels = M(3);
    if (source_channels > MAXCH || dest_channels > MAXCH || !M(4))
        return E_INVALIDARG;
    pthread_mutex_lock(&voices_mutex);
    int send = send_index(V, M(1));
    if (send >= 0) {
        for (uint32_t i = 0; i < source_channels * dest_channels; i++)
            V->matrix[send][i] = rdf(M(4) + 4 * i);
        V->matrix_set[send] = 1;
    }
    int send_count = V->send_count;
    pthread_mutex_unlock(&voices_mutex);
    if (send < 0)
        rt_log("[xaudio2] SetOutputMatrix: voice %08x does not send to %08x (%d sends)", self->guest, M(1), send_count);
    return send >= 0 ? S_OK : E_INVALIDARG;
}
static uint32_t v_GetOutputMatrix(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t source_channels = M(2);
    uint32_t dest_channels = M(3);
    int send = send_index(V, M(1));
    float default_gains[MAXCH * MAXCH];
    const float *matrix = default_gains;
    if (send >= 0 && V->matrix_set[send])
        matrix = V->matrix[send];
    else
        default_matrix(source_channels, dest_channels, default_gains);
    for (uint32_t i = 0; i < source_channels * dest_channels && i < MAXCH * MAXCH; i++)
        wrf(M(4) + 4 * i, matrix[i]);
    return S_OK;
}
static uint32_t v_DestroyVoice(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    voice->dead = 1;
    for (int i = 0; i < voice_count; i++)
        if (voices[i] == voice) {
            voices[i] = voices[--voice_count];
            break;
        }
    for (int i = 0; i < voice_count; i++)
        for (int k = 0; k < voices[i]->send_count; k++)
            if (voices[i]->sends[k] == voice)
                voices[i]->sends[k] = master;
    if (master == voice)
        master = NULL;
    pthread_mutex_unlock(&voices_mutex);
    fx_release_all(c, voice->fx_count, voice->fx);
    if (voice->fx_memory)
        gfree(voice->fx_memory);
    com_unwrap_free(&voice->base);
    free(voice);
    return S_OK;
}
// source voices
static uint32_t s_Start(CPU *c, ComObj *self, const ComMethod *m) {
    V->started = 1;
    return S_OK;
}
static uint32_t s_Stop(CPU *c, ComObj *self, const ComMethod *m) {
    V->started = 0;
    return S_OK;
}
// XAUDIO2_BUFFER (32-bit)
#define BUFFER_FLAGS 0
#define BUFFER_AUDIO_BYTES 4
#define BUFFER_AUDIO_DATA 8
#define BUFFER_PLAY_BEGIN 12
#define BUFFER_PLAY_LENGTH 16
#define BUFFER_LOOP_BEGIN 20
#define BUFFER_LOOP_LENGTH 24
#define BUFFER_LOOP_COUNT 28
#define BUFFER_CONTEXT 32
// SubmitSourceBuffer(const XAUDIO2_BUFFER *, const XAUDIO2_BUFFER_WMA *)
static uint32_t s_SubmitSourceBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t buffer_addr = M(1);
    if (!buffer_addr)
        return E_INVALIDARG;
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    if (voice->queued_count >= MAXQ) {
        pthread_mutex_unlock(&voices_mutex);
        return XAUDIO2_E_INVALID_CALL;
    }
    Buf *buffer = &voice->queue[voice->queued_count++];
    voice->stream_ended = 0;
    buffer->flags = rd32(buffer_addr + BUFFER_FLAGS);
    buffer->bytes = rd32(buffer_addr + BUFFER_AUDIO_BYTES);
    buffer->data = rd32(buffer_addr + BUFFER_AUDIO_DATA);
    buffer->play_begin = rd32(buffer_addr + BUFFER_PLAY_BEGIN);
    buffer->play_len = rd32(buffer_addr + BUFFER_PLAY_LENGTH);
    buffer->loop_begin = rd32(buffer_addr + BUFFER_LOOP_BEGIN);
    buffer->loop_len = rd32(buffer_addr + BUFFER_LOOP_LENGTH);
    buffer->loop_count = rd32(buffer_addr + BUFFER_LOOP_COUNT);
    buffer->context = rd32(buffer_addr + BUFFER_CONTEXT);
    buffer->frames = voice->block_align ? buffer->bytes / voice->block_align : 0;
    buffer->pcm = NULL;
    {   // RT_AUDIO_DUMP=file: append every PCM buffer submitted to multichannel voices (debugging)
        static FILE *dump;
        static int tried;
        if (!tried) {
            tried = 1;
            const char *path = getenv("RT_AUDIO_DUMP");
            if (path)
                dump = fopen(path, "wb");
        }
        if (dump && voice->tag == WAVE_FORMAT_PCM && voice->channels >= 6)
            fwrite(G2H(buffer->data), 1, buffer->bytes, dump);
    }
    {
        static int traced;
        // RT_AUDIO_TRACE=1: log the first 12 buffers the game submits to its voices
        if (getenv("RT_AUDIO_TRACE") && traced++ < 12)
            rt_log("[xaudio2] submit #%d: flags 0x%x bytes %u data 0x%x play %u+%u loop %u+%u x%u ctx 0x%x (queued %d)",
                   traced, buffer->flags, buffer->bytes, buffer->data, buffer->play_begin, buffer->play_len,
                   buffer->loop_begin, buffer->loop_len, buffer->loop_count, buffer->context, voice->queued_count);
    }
    if (voice->tag == WAVE_FORMAT_ADPCM && voice->adpcm_samples_per_block)
        buffer->pcm = adpcm_decode(voice, G2H(buffer->data), buffer->bytes, &buffer->frames);
    if (!pcm_ok(voice))
        buffer->frames =
            (uint64_t)buffer->bytes * 8 / (voice->bits ? voice->bits : 4) / (voice->channels ? voice->channels : 1);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_FlushSourceBuffers(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    // a started voice finishes its current buffer; a stopped one keeps nothing (games wait for BuffersQueued 0)
    int keep = voice->started && voice->current_started ? 1 : 0;
    for (int i = keep; i < voice->queued_count; i++) {
        queue_event(voice, 4, voice->queue[i].context);
        free(voice->queue[i].pcm);
    }
    voice->queued_count = keep;
    if (!keep) {
        voice->current_started = 0;
        voice->carry = 0;
    }
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_ExitLoop(CPU *c, ComObj *self, const ComMethod *m) {
    V->loops_left = 0;
    return S_OK;
}
// GetState(XAUDIO2_VOICE_STATE *, Flags): {pCurrentBufferContext, BuffersQueued, SamplesPlayed (u64)}
#define STATE_CURRENT_CONTEXT 0
#define STATE_BUFFERS_QUEUED 4
#define STATE_SAMPLES_PLAYED 8
static uint32_t s_GetState(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return S_OK;
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    wr32(M(1) + STATE_CURRENT_CONTEXT, voice->queued_count ? voice->queue[0].context : 0);
    wr32(M(1) + STATE_BUFFERS_QUEUED, (uint32_t)voice->queued_count);
    // 2.7's GetState has no Flags argument: don't read past `this, pVoiceState`
    int no_samples = !voice->v27 && (M(2) & XAUDIO2_VOICE_NOSAMPLESPLAYED);
    wr64(M(1) + STATE_SAMPLES_PLAYED, no_samples ? 0 : (uint64_t)voice->samples_played);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_SetFrequencyRatio(CPU *c, ComObj *self, const ComMethod *m) {
    float ratio = MF(1);
    if (ratio < 1.0f / 1024)
        ratio = 1.0f / 1024;
    if (ratio > V->max_ratio)
        ratio = V->max_ratio;
    V->ratio = ratio;
    return S_OK;
}
static uint32_t s_GetFrequencyRatio(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wrf(M(1), V->ratio);
    return S_OK;
}
static uint32_t s_SetSourceSampleRate(CPU *c, ComObj *self, const ComMethod *m) {
    V->rate = M(1);
    return S_OK;
}
static uint32_t mv_GetChannelMask(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), V->channels >= 6 ? 0x3F : V->channels == 1 ? 4 : 3);
    return S_OK;
}

#define VOICE_METHODS                                                                                                  \
    { "GetVoiceDetails", 2, v_GetVoiceDetails, 0, 0, 0 }, { "SetOutputVoices", 2, v_SetOutputVoices, 0, 0, 0 },        \
        { "SetEffectChain", 2, v_SetEffectChain, 0, 0, 0 }, { "EnableEffect", 3, v_EnableEffect, 0, 0, 0 },            \
        { "DisableEffect", 3, v_DisableEffect, 0, 0, 0 }, { "GetEffectState", 3, v_GetEffectState, 0, 0, 0 },                     \
        { "SetEffectParameters", 5, v_SetEffectParameters, 0, 0, 0 }, { "GetEffectParameters", 4, v_GetEffectParameters, 0, 0, 0 },                      \
        { "SetFilterParameters", 3, v_ok, 0, 0, 0 }, { "GetFilterParameters", 2, v_GetFilterParameters, 0, 0, 0 },     \
        { "SetOutputFilterParameters", 4, v_ok, 0, 0, 0 },                                                             \
        { "GetOutputFilterParameters", 3, v_GetOutputFilterParameters, 0, 0, 0 },                                      \
        { "SetVolume", 3, v_SetVolume, 0, 0, 0 }, { "GetVolume", 2, v_GetVolume, 0, 0, 0 },                            \
        { "SetChannelVolumes", 4, v_SetChannelVolumes, 0, 0, 0 },                                                      \
        { "GetChannelVolumes", 3, v_GetChannelVolumes, 0, 0, 0 },                                                      \
        { "SetOutputMatrix", 6, v_SetOutputMatrix, 0, 0, 0 }, { "GetOutputMatrix", 5, v_GetOutputMatrix, 0, 0, 0 },    \
        { "DestroyVoice", 1, v_DestroyVoice, 0, 0, 0 }
static const ComMethod source_m[] = { VOICE_METHODS,
                                      { "Start", 3, s_Start, 0, 0, 0 },
                                      { "Stop", 3, s_Stop, 0, 0, 0 },
                                      { "SubmitSourceBuffer", 3, s_SubmitSourceBuffer, 0, 0, 0 },
                                      { "FlushSourceBuffers", 1, s_FlushSourceBuffers, 0, 0, 0 },
                                      { "Discontinuity", 1, v_ok, 0, 0, 0 },
                                      { "ExitLoop", 2, s_ExitLoop, 0, 0, 0 },
                                      { "GetState", 3, s_GetState, 0, 0, 0 },
                                      { "SetFrequencyRatio", 3, s_SetFrequencyRatio, 0, 0, 0 },
                                      { "GetFrequencyRatio", 2, s_GetFrequencyRatio, 0, 0, 0 },
                                      { "SetSourceSampleRate", 2, s_SetSourceSampleRate, 0, 0, 0 } };
// 2.7: GetState(pVoiceState) pops one argument fewer (SetSourceSampleRate is there too: Far Cry 3 calls it)
static const ComMethod source27_m[] = { VOICE_METHODS,
                                        { "Start", 3, s_Start, 0, 0, 0 },
                                        { "Stop", 3, s_Stop, 0, 0, 0 },
                                        { "SubmitSourceBuffer", 3, s_SubmitSourceBuffer, 0, 0, 0 },
                                        { "FlushSourceBuffers", 1, s_FlushSourceBuffers, 0, 0, 0 },
                                        { "Discontinuity", 1, v_ok, 0, 0, 0 },
                                        { "ExitLoop", 2, s_ExitLoop, 0, 0, 0 },
                                        { "GetState", 2, s_GetState, 0, 0, 0 },
                                        { "SetFrequencyRatio", 3, s_SetFrequencyRatio, 0, 0, 0 },
                                        { "GetFrequencyRatio", 2, s_GetFrequencyRatio, 0, 0, 0 },
                                        { "SetSourceSampleRate", 2, s_SetSourceSampleRate, 0, 0, 0 } };
static ComClass source27_cls = { "IXAudio2SourceVoice (2.7)", sizeof source27_m / sizeof *source27_m, source27_m, 0,
                                 NULL };
static const ComMethod submix_m[] = { VOICE_METHODS };
static const ComMethod master_m[] = { VOICE_METHODS, { "GetChannelMask", 2, mv_GetChannelMask, 0, 0, 0 } };
static ComClass source_cls = { "IXAudio2SourceVoice", sizeof source_m / sizeof *source_m, source_m, 0, NULL };
static ComClass submix_cls = { "IXAudio2SubmixVoice", sizeof submix_m / sizeof *submix_m, submix_m, 0, NULL };
static ComClass master_cls = { "IXAudio2MasteringVoice", sizeof master_m / sizeof *master_m, master_m, 0, NULL };

static Voice *new_voice(int kind, uint32_t channels, uint32_t rate, uint32_t flags, const ComClass *cls, uint32_t out) {
    Voice *voice = calloc(1, sizeof *voice);
    voice->kind = kind;
    voice->channels = channels ? channels : 2;
    voice->rate = rate ? rate : RATE;
    voice->flags = flags;
    if (voice->channels > MAXCH)
        voice->channels = MAXCH;
    voice->volume = 1;
    voice->ratio = 1;
    voice->max_ratio = 2;
    for (int i = 0; i < MAXCH; i++)
        voice->channel_volumes[i] = 1;
    wr32(out, com_wrap(&voice->base, cls));
    pthread_mutex_lock(&voices_mutex);
    if (voice_count == voice_capacity) {
        voice_capacity = voice_capacity ? voice_capacity * 2 : 512;
        voices = realloc(voices, sizeof *voices * (size_t)voice_capacity);
    }
    voices[voice_count++] = voice;
    pthread_mutex_unlock(&voices_mutex);
    return voice;
}

// ---------------- IXAudio2 ----------------
static uint32_t e_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    com_addref(self);
    if (M(2))
        wr32(M(2), self->guest);
    return S_OK;
}
static uint32_t e_RegisterForCallbacks(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    if (engine_callback_count < 16 && M(1))
        engine_callbacks[engine_callback_count++] = M(1);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t e_UnregisterForCallbacks(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    for (int i = 0; i < engine_callback_count; i++)
        if (engine_callbacks[i] == M(1)) {
            engine_callbacks[i] = engine_callbacks[--engine_callback_count];
            break;
        }
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
// CreateSourceVoice(IXAudio2SourceVoice **, const WAVEFORMATEX *, Flags, float MaxFrequencyRatio,
// callback, sends, effects)
static uint32_t e_CreateSourceVoice(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t format = M(2);
    if (!M(1) || !format)
        return E_INVALIDARG;
    uint32_t tag = rd16(format + WAVEFORMAT_TAG);
    uint32_t channels = rd16(format + WAVEFORMAT_CHANNELS);
    uint32_t rate = rd32(format + WAVEFORMAT_RATE);
    uint32_t align = rd16(format + WAVEFORMAT_BLOCK_ALIGN);
    uint32_t bits = rd16(format + WAVEFORMAT_BITS);
    int is_float = tag == WAVE_FORMAT_IEEE_FLOAT;
    if (tag == WAVE_FORMAT_EXTENSIBLE && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= WAVEFORMATEXTENSIBLE_EXTRA) {
        uint32_t subformat = rd32(format + WAVEFORMAT_SUBFORMAT);
        tag = subformat == WAVE_FORMAT_IEEE_FLOAT ? WAVE_FORMAT_IEEE_FLOAT : subformat;
        is_float = subformat == WAVE_FORMAT_IEEE_FLOAT;
    }
    int v27 = ((Engine *)self)->v27;
    Voice *voice = new_voice(V_SOURCE, channels, rate, M(3), v27 ? &source27_cls : &source_cls, M(1));
    voice->v27 = v27;
    voice->tag = tag;
    voice->bits = bits;
    voice->block_align = align;
    voice->is_float = is_float;
    if (tag == WAVE_FORMAT_ADPCM) {
        voice->adpcm_samples_per_block = rd16(format + ADPCM_SAMPLES_PER_BLOCK);
        voice->adpcm_coef_count =
            rd16(format + ADPCM_NUM_COEF) > ADPCM_MAX_COEF ? ADPCM_MAX_COEF : rd16(format + ADPCM_NUM_COEF);
        for (int i = 0; i < voice->adpcm_coef_count; i++) {
            voice->adpcm_coef[0][i] = (int16_t)rd16(format + ADPCM_COEF + 4 * (uint32_t)i);
            voice->adpcm_coef[1][i] = (int16_t)rd16(format + ADPCM_COEF + 2 + 4 * (uint32_t)i);
        }
    }
    float max_ratio = MF(4);
    voice->max_ratio = max_ratio > 0 ? max_ratio : 2;
    voice->callback = M(5);
    parse_sends(voice, M(6));
    if (M(7) && (rt_game.features2 & RT_F2_XAPO))
        fx_set_chain(c, voice, M(7));
    if (rt_verbose)
        rt_log("[xaudio2] source voice: tag 0x%x %u ch %u Hz %u bits%s", tag, channels, rate, bits,
               M(5) ? " (callback)" : "");
    return S_OK;
}
// CreateSubmixVoice(IXAudio2SubmixVoice **, InputChannels, InputSampleRate, Flags, ProcessingStage, sends, effects)
static uint32_t e_CreateSubmixVoice(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    Voice *voice = new_voice(V_SUBMIX, M(2), M(3), M(4), &submix_cls, M(1));
    voice->v27 = ((Engine *)self)->v27;
    voice->stage = M(5);
    parse_sends(voice, M(6));
    if (M(7) && (rt_game.features2 & RT_F2_XAPO))
        fx_set_chain(c, voice, M(7));
    return S_OK;
}
// CreateMasteringVoice(IXAudio2MasteringVoice **, InputChannels, InputSampleRate, Flags, szDeviceId, effects, category)
static uint32_t e_CreateMasteringVoice(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    Voice *voice = new_voice(V_MASTER, M(2) ? M(2) : 2, M(3) ? M(3) : RATE, M(4), &master_cls, M(1));
    voice->v27 = ((Engine *)self)->v27;
    master = voice;
    if (M(6) && (rt_game.features2 & RT_F2_XAPO))
        fx_set_chain(c, voice, M(6));
    start_audio();
    return S_OK;
}
static uint32_t e_StartEngine(CPU *c, ComObj *self, const ComMethod *m) {
    engine_running = 1;
    return S_OK;
}
static uint32_t e_StopEngine(CPU *c, ComObj *self, const ComMethod *m) {
    engine_running = 0;
    return S_OK;
}
static uint32_t e_GetPerformanceData(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        memset(G2H(M(1)), 0, 64);
    return S_OK;
}
static const ComMethod engine_m[] = {
    { "QueryInterface", 3, e_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    { "RegisterForCallbacks", 2, e_RegisterForCallbacks, 0, 0, 0 },
    { "UnregisterForCallbacks", 2, e_UnregisterForCallbacks, 0, 0, 0 },
    { "CreateSourceVoice", 8, e_CreateSourceVoice, 0, 0, 0 },
    { "CreateSubmixVoice", 8, e_CreateSubmixVoice, 0, 0, 0 },
    { "CreateMasteringVoice", 8, e_CreateMasteringVoice, 0, 0, 0 },
    { "StartEngine", 1, e_StartEngine, 0, 0, 0 },
    { "StopEngine", 1, e_StopEngine, 0, 0, 0 },
    { "CommitChanges", 2, v_ok, 0, 0, 0 },
    { "GetPerformanceData", 2, e_GetPerformanceData, 0, 0, 0 },
    { "SetDebugConfiguration", 3, v_ok, 0, 0, 0 },
};
static ComClass engine_cls = { "IXAudio2", sizeof engine_m / sizeof *engine_m, engine_m, 0, NULL };

// ---------------- IXAudio2 2.7 (DirectX SDK June 2010: a COM server, CoCreateInstance + Initialize) ----------------
// Same engine, different vtable. Reports one stereo device, so games mix for two speakers themselves.
static uint32_t e27_GetDeviceCount(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), 1);
    return S_OK;
}
// XAUDIO2_DEVICE_DETAILS (pack 1): WCHAR DeviceID[256], WCHAR DisplayName[256], Role, WAVEFORMATEXTENSIBLE
#define DEVICE_DISPLAY_NAME 512
#define DEVICE_ROLE 1024
#define DEVICE_FORMAT 1028
#define DEVICE_DETAILS_SIZE 1068
#define GLOBAL_DEFAULT_DEVICE 0xF
static uint32_t e27_GetDeviceDetails(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t details = M(2);
    if (M(1) != 0 || !details)
        return E_INVALIDARG;
    memset(G2H(details), 0, DEVICE_DETAILS_SIZE);
    const char *name = "Mac audio output";
    for (uint32_t i = 0; name[i]; i++) {
        wr16(details + 2 * i, (uint8_t)name[i]);
        wr16(details + DEVICE_DISPLAY_NAME + 2 * i, (uint8_t)name[i]);
    }
    wr32(details + DEVICE_ROLE, GLOBAL_DEFAULT_DEVICE);
    uint32_t f = details + DEVICE_FORMAT;
    wr16(f + WAVEFORMAT_TAG, WAVE_FORMAT_EXTENSIBLE);
    wr16(f + WAVEFORMAT_CHANNELS, 2);
    wr32(f + WAVEFORMAT_RATE, RATE);
    wr32(f + 8, RATE * 8);   // nAvgBytesPerSec
    wr16(f + WAVEFORMAT_BLOCK_ALIGN, 8);
    wr16(f + WAVEFORMAT_BITS, 32);
    wr16(f + WAVEFORMAT_EXTRA_SIZE, WAVEFORMATEXTENSIBLE_EXTRA);
    wr16(f + 18, 32);   // wValidBitsPerSample
    wr32(f + 20, 3);    // dwChannelMask: SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
    // SubFormat KSDATAFORMAT_SUBTYPE_IEEE_FLOAT {00000003-0000-0010-8000-00aa00389b71}
    static const uint8_t ieee_float[16] = { 3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
    memcpy(G2H(f + WAVEFORMAT_SUBFORMAT), ieee_float, 16);
    return S_OK;
}
static const ComMethod engine27_m[] = {
    { "QueryInterface", 3, e_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    { "GetDeviceCount", 2, e27_GetDeviceCount, 0, 0, 0 },
    { "GetDeviceDetails", 3, e27_GetDeviceDetails, 0, 0, 0 },
    { "Initialize", 3, v_ok, 0, 0, 0 },
    { "RegisterForCallbacks", 2, e_RegisterForCallbacks, 0, 0, 0 },
    { "UnregisterForCallbacks", 2, e_UnregisterForCallbacks, 0, 0, 0 },
    { "CreateSourceVoice", 8, e_CreateSourceVoice, 0, 0, 0 },
    { "CreateSubmixVoice", 8, e_CreateSubmixVoice, 0, 0, 0 },
    { "CreateMasteringVoice", 7, e_CreateMasteringVoice, 0, 0, 0 },   // (.., Flags, DeviceIndex, pEffectChain)
    { "StartEngine", 1, e_StartEngine, 0, 0, 0 },
    { "StopEngine", 1, e_StopEngine, 0, 0, 0 },
    { "CommitChanges", 2, v_ok, 0, 0, 0 },
    { "GetPerformanceData", 2, e_GetPerformanceData, 0, 0, 0 },
    { "SetDebugConfiguration", 3, v_ok, 0, 0, 0 },
};
static ComClass engine27_cls = { "IXAudio2 (2.7)", sizeof engine27_m / sizeof *engine27_m, engine27_m, 0, NULL };
// CoCreateInstance(CLSID_XAudio2 2.7) with RT_F2_XAUDIO27 (misc.c)
uint32_t rt_xaudio27_create(void) {
    Engine *engine = calloc(1, sizeof *engine);
    engine->v27 = 1;
    uint32_t guest = com_wrap(&engine->base, &engine27_cls);
    if (rt_verbose)
        rt_log("[xaudio2] XAudio2 2.7 engine -> 0x%x", guest);
    return guest;
}

// effect objects (CreateAudioReverb / CreateAudioVolumeMeter): pass-through, IUnknown only
static const ComMethod fx_m[] = { COM_IUNKNOWN };
static ComClass fx_cls = { "XAPO (pass-through)", 3, fx_m, 0, NULL };

// XAudio2Create(IXAudio2 **, Flags, XAUDIO2_PROCESSOR)
SHIM(xaudio2_9_ord1, 3) {
    if (!ARG(0))
        return E_INVALIDARG;
    Engine *engine = calloc(1, sizeof *engine);
    wr32(ARG(0), com_wrap(&engine->base, &engine_cls));
    if (rt_verbose)
        rt_log("[xaudio2] XAudio2Create -> 0x%x", rd32(ARG(0)));
    return S_OK;
}
// CreateAudioReverb / CreateAudioVolumeMeter (IUnknown **)
SHIM(xaudio2_9_ord2, 1) {
    if (!ARG(0))
        return E_INVALIDARG;
    ComObj *object = calloc(1, sizeof *object);
    wr32(ARG(0), com_wrap(object, &fx_cls));
    return S_OK;
}
