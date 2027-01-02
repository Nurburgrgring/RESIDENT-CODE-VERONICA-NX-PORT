/*
 * Audio output (SDL3) with one-time automatic WAV disk caching.
 * Each ADX stream is hashed by (path, base, size). On first playback, it decodes
 * ADX frames once and saves a full PCM WAV + loop metadata into "audio_cache/".
 * On all subsequent plays, the port streams raw PCM directly from the cached WAV
 * on SD via hardware audren/SDL3, bypassing ISO seeks and ADX CPU decoding.
 */
#include "../ps2_platform.h"
#include "audio.h"
#include "snd.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_VOICES 8
#define SECTOR 2048
#define ADX_READ_BUF_SIZE (64 * 1024)
#define WAV_CACHE_DIR "audio_cache"

typedef struct {
    int used;
    SDL_AudioStream* stream;
    FILE* f;
    uint64_t base;               // byte offset of the ADX file in the image
    uint32_t size;
    // header
    uint32_t channels, rate, total, data_ofs, frame_bytes;
    int loop;
    uint32_t loop_start_sample, loop_start_byte, loop_end_sample;
    int16_t coef1, coef2;
    // decoder state
    uint32_t pos_byte, decoded;  // next frame offset (relative to file), samples decoded
    int32_t hist1[8], hist2[8];
    int ended;
    int vol_cdb;
    // WAV cache state
    int is_cached_wav;           // 1 if playing directly from a pre-cached .wav file
    FILE* cache_tmp_f;           // temp .wav file written once during first playback
    uint32_t cache_bytes_written;
    int cache_wrapped;           // 1 once full track is captured
    char cache_tmp_path[512];
    char cache_final_path[512];
    char cache_loop_path[512];
} AdxVoice;

static SDL_AudioDeviceID dev;
static AdxVoice voices[MAX_VOICES];
static int mono_out;
static int cache_dir_ready;
static SDL_Mutex* lock;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]); }
static uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static uint64_t hash_adx_key(const char* path, uint64_t base, uint32_t size)
{
    uint64_t h = 0xCBF29CE484222325ull;
    const char* name = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    for (const char* p = name; *p; p++) {
        h ^= (uint8_t)(*p);
        h *= 0x100000001B3ull;
    }
    for (int i = 0; i < 8; i++) {
        h ^= (uint8_t)((base >> (i * 8)) & 0xFF);
        h *= 0x100000001B3ull;
    }
    for (int i = 0; i < 4; i++) {
        h ^= (uint8_t)((size >> (i * 8)) & 0xFF);
        h *= 0x100000001B3ull;
    }
    return h;
}

static void write_wav_header(FILE* f, uint32_t rate, uint32_t data_bytes)
{
    uint8_t hdr[44];
    uint32_t riff_size = 36 + data_bytes;
    uint32_t byte_rate = rate * 4;
    memcpy(hdr + 0, "RIFF", 4);
    hdr[4] = (uint8_t)(riff_size); hdr[5] = (uint8_t)(riff_size >> 8);
    hdr[6] = (uint8_t)(riff_size >> 16); hdr[7] = (uint8_t)(riff_size >> 24);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0;
    hdr[20] = 1;  hdr[21] = 0;
    hdr[22] = 2;  hdr[23] = 0;
    hdr[24] = (uint8_t)(rate); hdr[25] = (uint8_t)(rate >> 8);
    hdr[26] = (uint8_t)(rate >> 16); hdr[27] = (uint8_t)(rate >> 24);
    hdr[28] = (uint8_t)(byte_rate); hdr[29] = (uint8_t)(byte_rate >> 8);
    hdr[30] = (uint8_t)(byte_rate >> 16); hdr[31] = (uint8_t)(byte_rate >> 24);
    hdr[32] = 4;  hdr[33] = 0;
    hdr[34] = 16; hdr[35] = 0;
    memcpy(hdr + 36, "data", 4);
    hdr[40] = (uint8_t)(data_bytes); hdr[41] = (uint8_t)(data_bytes >> 8);
    hdr[42] = (uint8_t)(data_bytes >> 16); hdr[43] = (uint8_t)(data_bytes >> 24);
    fseeko(f, 0, SEEK_SET);
    fwrite(hdr, 1, 44, f);
}

static void finalize_wav_cache(AdxVoice* v, int commit)
{
    if (!v->cache_tmp_f) return;
    if (commit && v->cache_bytes_written > 0) {
        write_wav_header(v->cache_tmp_f, v->rate, v->cache_bytes_written);
        fflush(v->cache_tmp_f);
        fclose(v->cache_tmp_f);
        v->cache_tmp_f = NULL;
        remove(v->cache_final_path);
        if (rename(v->cache_tmp_path, v->cache_final_path) == 0) {
            FILE* lf = fopen(v->cache_loop_path, "wb");
            if (lf) {
                uint32_t meta[4];
                meta[0] = (uint32_t)v->loop;
                meta[1] = v->loop_start_sample;
                meta[2] = v->loop_end_sample;
                meta[3] = v->total;
                fwrite(meta, sizeof(uint32_t), 4, lf);
                fclose(lf);
            }
            host_log("adx-cache: saved %s (%u bytes)\n", v->cache_final_path, v->cache_bytes_written);
        } else {
            remove(v->cache_tmp_path);
        }
    } else {
        fclose(v->cache_tmp_f);
        v->cache_tmp_f = NULL;
        remove(v->cache_tmp_path);
    }
}

void audio_init(void)
{
    SDL_AudioSpec spec = { SDL_AUDIO_S16, 2, 48000 };

    // Use a larger hardware sample buffer (4096 frames ~85ms at 48kHz) via string hint
    // to prevent audio crackling and buffer underruns on Nintendo Switch handheld clocks.
    SDL_SetHint("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "4096");

    mkdir(WAV_CACHE_DIR, 0777);
    cache_dir_ready = 1;

    lock = SDL_CreateMutex();
    dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (!dev) host_log("audio: cannot open output device: %s (continuing silently)\n", SDL_GetError());
    snd_synth_init(dev);
    audio_apply_volumes();
}

void audio_set_mono(int mono) { mono_out = mono; }

static float gain_of(int vol_cdb)
{
    return vol_cdb <= -999 ? 0.0f : powf(10.0f, (float)vol_cdb / 200.0f) * g_config.music_volume / 100.0f;
}

static SDL_AudioStream* movie_stream;
static float movie_gain = 1.0f;

int audio_movie_open(int rate)
{
    SDL_AudioSpec src = { SDL_AUDIO_S16, 2, rate }, dst = { SDL_AUDIO_S16, 2, 48000 };
    SDL_AudioStream* s;
    if (!dev) return 0;
    s = SDL_CreateAudioStream(&src, &dst);
    SDL_LockMutex(lock);
    movie_stream = s;
    if (s) SDL_SetAudioStreamGain(s, movie_gain * g_config.music_volume / 100.0f);
    SDL_UnlockMutex(lock);
    return s != NULL;
}
void audio_movie_put(const int16_t* s, size_t frames) { if (movie_stream) SDL_PutAudioStreamData(movie_stream, s, (int)(frames * 4)); }
int audio_movie_queued(void) { return movie_stream ? SDL_GetAudioStreamQueued(movie_stream) : 0; }
void audio_movie_pause(int paused)
{
    if (!movie_stream) return;
    if (paused) SDL_UnbindAudioStream(movie_stream); else SDL_BindAudioStream(dev, movie_stream);
}
void audio_movie_volume(float gain)
{
    SDL_LockMutex(lock);
    movie_gain = gain;
    if (movie_stream) SDL_SetAudioStreamGain(movie_stream, movie_gain * g_config.music_volume / 100.0f);
    SDL_UnlockMutex(lock);
}
float audio_movie_gain(void) { return movie_gain * g_config.music_volume / 100.0f; }
void audio_movie_close(void)
{
    SDL_AudioStream* s;
    SDL_LockMutex(lock);
    s = movie_stream;
    movie_stream = NULL;
    SDL_UnlockMutex(lock);
    if (!s) return;
    SDL_UnbindAudioStream(s);
    SDL_DestroyAudioStream(s);
}

void audio_apply_volumes(void)
{
    SDL_LockMutex(lock);
    if (movie_stream) SDL_SetAudioStreamGain(movie_stream, movie_gain * g_config.music_volume / 100.0f);
    for (int i = 0; i < MAX_VOICES; i++) if (voices[i].used) SDL_SetAudioStreamGain(voices[i].stream, gain_of(voices[i].vol_cdb));
    SDL_UnlockMutex(lock);
    snd_synth_set_volume(g_config.sfx_volume / 100.0f);
}

static int read_cached_wav_frames(AdxVoice* v, int16_t* out, int max_samples)
{
    if (v->loop && v->decoded >= v->loop_end_sample) {
        v->decoded = v->loop_start_sample;
        fseeko(v->f, (off_t)(44 + (uint64_t)v->loop_start_sample * 4), SEEK_SET);
    }
    uint32_t limit = v->loop ? v->loop_end_sample : v->total;
    if (v->decoded >= limit) return 0;
    uint32_t rem = limit - v->decoded;
    int want = (int)(rem < (uint32_t)max_samples ? rem : (uint32_t)max_samples);
    size_t got = fread(out, 4, (size_t)want, v->f);
    if (got == 0) return 0;
    v->decoded += (uint32_t)got;
    if (mono_out) {
        for (size_t i = 0; i < got; i++) {
            int16_t m = (int16_t)((out[i * 2] + out[i * 2 + 1]) / 2);
            out[i * 2] = out[i * 2 + 1] = m;
        }
    }
    return (int)got;
}
// decode one frame per channel (32 samples) into out (interleaved s16)
static int decode_frames(AdxVoice* v, int16_t* out)
{
    uint8_t buf[8 * 18];
    uint32_t n = v->channels * v->frame_bytes;
    if (v->loop && v->decoded >= v->loop_end_sample) {
        if (v->cache_tmp_f && !v->cache_wrapped) {
            v->cache_wrapped = 1;
            finalize_wav_cache(v, 1);
        }
        v->pos_byte = v->loop_start_byte;
        v->decoded = v->loop_start_sample;
        fseeko(v->f, (off_t)(v->base + v->pos_byte), SEEK_SET);
    }
    if (!v->loop && v->decoded >= v->total) return 0;
    if (v->pos_byte + n > v->size) return 0;
    if (fread(buf, 1, n, v->f) != n) return 0;
    v->pos_byte += n;
    for (uint32_t ch = 0; ch < v->channels; ch++) {
        const uint8_t* fr = buf + ch * v->frame_bytes;
        int32_t scale = (int16_t)be16(fr) + 1;
        for (int i = 0; i < 32; i++) {
            int nib = (fr[2 + i / 2] >> ((i & 1) ? 0 : 4)) & 15;
            int32_t s;
            if (nib & 8) nib -= 16;
            s = nib * scale + ((v->coef1 * v->hist1[ch]) >> 12) + ((v->coef2 * v->hist2[ch]) >> 12);
            if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
            v->hist2[ch] = v->hist1[ch]; v->hist1[ch] = s;
            out[i * 2 + 0 + (v->channels > 1 ? ch : 0)] = (int16_t)s;
            if (v->channels == 1) out[i * 2 + 1] = (int16_t)s;
        }
    }
    {   // clip the last frame at the end of the file
        int samples = 32;
        if (!v->loop && v->decoded + 32 > v->total) samples = (int)(v->total - v->decoded);
        if (v->loop && v->decoded + 32 > v->loop_end_sample) samples = (int)(v->loop_end_sample - v->decoded);
        v->decoded += (uint32_t)samples;
        if (v->cache_tmp_f && !v->cache_wrapped && samples > 0) {
            fwrite(out, 4, (size_t)samples, v->cache_tmp_f);
            v->cache_bytes_written += (uint32_t)(samples * 4);
        }
        if (mono_out) for (int i = 0; i < samples; i++) { int16_t m = (int16_t)((out[i * 2] + out[i * 2 + 1]) / 2); out[i * 2] = out[i * 2 + 1] = m; }
        return samples;
    }
}

static void SDLCALL feed(void* userdata, SDL_AudioStream* stream, int additional, int total)
{
    AdxVoice* v = userdata;
    int16_t pcm[128 * 32 * 2];
    (void)total;
    while (additional > 0 && !v->ended) {
        int got = 0;
        if (v->is_cached_wav) {
            got = read_cached_wav_frames(v, pcm, 128 * 32);
            if (got <= 0) v->ended = 1;
        } else {
            while (got < 128 * 32 - 32) {
                int n = decode_frames(v, pcm + got * 2);
                if (n <= 0) {
                    v->ended = 1;
                    if (v->cache_tmp_f && !v->cache_wrapped) {
                        v->cache_wrapped = 1;
                        finalize_wav_cache(v, 1);
                    }
                    break;
                }
                got += n;
            }
        }
        if (got) SDL_PutAudioStreamData(stream, pcm, got * 4);
        additional -= got * 4;
    }
    if (v->ended) SDL_FlushAudioStream(stream);
}

int audio_stream_start_adx(const char* path, uint64_t base, uint32_t size, int vol_cdb)
{
    uint8_t hdr[SECTOR] = { 0 };
    AdxVoice* v = NULL;
    int id = -1;
    uint64_t h;
    for (int i = 0; i < MAX_VOICES; i++) if (!voices[i].used) { v = &voices[i]; id = i; break; }
    if (!v || !dev) { host_log("adx: no free voice or no device\n"); return -1; }
    memset(v, 0, sizeof(*v));

    h = hash_adx_key(path, base, size);
    snprintf(v->cache_final_path, sizeof(v->cache_final_path), "%s/%016llx.wav", WAV_CACHE_DIR, (unsigned long long)h);
    snprintf(v->cache_tmp_path,   sizeof(v->cache_tmp_path),   "%s/%016llx.wav.tmp", WAV_CACHE_DIR, (unsigned long long)h);
    snprintf(v->cache_loop_path,  sizeof(v->cache_loop_path),  "%s/%016llx.loop", WAV_CACHE_DIR, (unsigned long long)h);

    // Fast path: check if a full WAV cache already exists on SD card
    FILE* wf = fopen(v->cache_final_path, "rb");
    if (wf) {
        uint8_t whdr[44];
        if (fread(whdr, 1, 44, wf) == 44 && memcmp(whdr, "RIFF", 4) == 0 && memcmp(whdr + 8, "WAVE", 4) == 0) {
            uint32_t data_bytes = le32(whdr + 40);
            v->rate = le32(whdr + 24);
            v->channels = 2;
            v->total = data_bytes / 4;
            v->is_cached_wav = 1;
            v->f = wf;
            setvbuf(v->f, NULL, _IOFBF, ADX_READ_BUF_SIZE);

            FILE* lf = fopen(v->cache_loop_path, "rb");
            if (lf) {
                uint32_t meta[4];
                if (fread(meta, sizeof(uint32_t), 4, lf) == 4) {
                    v->loop = (int)meta[0];
                    v->loop_start_sample = meta[1];
                    v->loop_end_sample = meta[2];
                    if (meta[3] > 0) v->total = meta[3];
                }
                fclose(lf);
            }

            SDL_AudioSpec src = { SDL_AUDIO_S16, 2, (int)v->rate };
            SDL_AudioSpec dst = { SDL_AUDIO_S16, 2, 48000 };
            v->stream = SDL_CreateAudioStream(&src, &dst);
            if (v->stream) {
                host_log("adx-cache: hit %s (rate=%u, loop=%d)\n", v->cache_final_path, v->rate, v->loop);
                v->vol_cdb = vol_cdb;
                SDL_SetAudioStreamGetCallback(v->stream, feed, v);
                SDL_LockMutex(lock);
                SDL_SetAudioStreamGain(v->stream, gain_of(vol_cdb));
                v->used = 1;
                SDL_UnlockMutex(lock);
                SDL_BindAudioStream(dev, v->stream);
                return id;
            }
        }
        fclose(wf);
        v->f = NULL;
        v->is_cached_wav = 0;
    }

    // Cache miss: open source ADX from ISO and record full PCM WAV once
    host_log("adx: start %s @%llu (%u bytes)\n", path, (unsigned long long)base, size);
    v->f = pc_fopen(path, "rb");
    if (!v->f) { host_log("adx: cannot open %s\n", path); return -1; }
    setvbuf(v->f, NULL, _IOFBF, ADX_READ_BUF_SIZE);

    v->base = base; v->size = size;
    if (fseeko(v->f, (off_t)v->base, SEEK_SET) != 0 || fread(hdr, 1, SECTOR, v->f) < 0x34 || hdr[0] != 0x80) { host_log("adx: bad header in %s\n", path); fclose(v->f); return -1; }
    v->data_ofs = be16(hdr + 2) + 4;
    v->frame_bytes = hdr[5] ? hdr[5] : 18;
    v->channels = hdr[7] ? hdr[7] : 1;
    v->rate = be32(hdr + 8);
    v->total = be32(hdr + 12);
    {
        double cutoff = be16(hdr + 16), a, b, c;
        a = M_SQRT2 - cos(2.0 * M_PI * cutoff / v->rate);
        b = M_SQRT2 - 1.0;
        c = (a - sqrt((a + b) * (a - b))) / b;
        v->coef1 = (int16_t)(c * 8192.0);
        v->coef2 = (int16_t)(c * c * -4096.0);
    }
    if (hdr[0x12] == 3 && be32(hdr + 0x18)) {
        v->loop = 1; v->loop_start_sample = be32(hdr + 0x1C); v->loop_start_byte = be32(hdr + 0x20); v->loop_end_sample = be32(hdr + 0x24);
    } else if (hdr[0x12] == 4 && be32(hdr + 0x24)) {
        v->loop = 1; v->loop_start_sample = be32(hdr + 0x28); v->loop_start_byte = be32(hdr + 0x2C); v->loop_end_sample = be32(hdr + 0x30);
    }
    if (v->channels > 2 || v->frame_bytes != 18) {
        host_log("adx: %u channels of %u-byte frames not supported\n", v->channels, v->frame_bytes);
        fclose(v->f);
        return -1;
    }
    v->pos_byte = v->data_ofs;
    if (fseeko(v->f, (off_t)(v->base + v->pos_byte), SEEK_SET) != 0) {
        fclose(v->f);
        return -1;
    }

    if (cache_dir_ready) {
        v->cache_tmp_f = fopen(v->cache_tmp_path, "wb");
        if (v->cache_tmp_f) {
            setvbuf(v->cache_tmp_f, NULL, _IOFBF, ADX_READ_BUF_SIZE);
            write_wav_header(v->cache_tmp_f, v->rate, 0);
        }
    }

    {
        SDL_AudioSpec src = { SDL_AUDIO_S16, 2, (int)v->rate };
        SDL_AudioSpec dst = { SDL_AUDIO_S16, 2, 48000 };
        v->stream = SDL_CreateAudioStream(&src, &dst);
    }
    if (!v->stream) {
        host_log("adx: no stream: %s\n", SDL_GetError());
        finalize_wav_cache(v, 0);
        fclose(v->f);
        return -1;
    }
    v->vol_cdb = vol_cdb;
    SDL_SetAudioStreamGetCallback(v->stream, feed, v);
    SDL_LockMutex(lock);
    SDL_SetAudioStreamGain(v->stream, gain_of(vol_cdb));
    v->used = 1;
    SDL_UnlockMutex(lock);
    SDL_BindAudioStream(dev, v->stream);
    return id;
}

void audio_stream_stop(int id)
{
    AdxVoice* v = &voices[id];
    if (id < 0 || id >= MAX_VOICES || !v->used) return;
    SDL_LockMutex(lock);
    v->used = 0;
    SDL_UnlockMutex(lock);
    SDL_UnbindAudioStream(v->stream);
    SDL_DestroyAudioStream(v->stream);
    finalize_wav_cache(v, 0);
    fclose(v->f);
}

void audio_stream_pause(int id, int paused) { (void)id; (void)paused; }

void audio_stream_volume(int id, int vol_cdb)
{
    if (id < 0 || id >= MAX_VOICES || !voices[id].used) return;
    SDL_LockMutex(lock);
    voices[id].vol_cdb = vol_cdb;
    SDL_SetAudioStreamGain(voices[id].stream, gain_of(vol_cdb));
    SDL_UnlockMutex(lock);
}

// samples actually played = decoded - still queued (converted back to the source rate)
uint64_t audio_stream_position(int id)
{
    AdxVoice* v = &voices[id];
    int queued;
    uint64_t pos;
    if (id < 0 || id >= MAX_VOICES || !v->used) return 0;
    SDL_LockAudioStream(v->stream);
    queued = SDL_GetAudioStreamQueued(v->stream) / 4;
    pos = v->decoded > (uint32_t)queued ? v->decoded - (uint32_t)queued : 0;
    SDL_UnlockAudioStream(v->stream);
    return pos;
}

int audio_stream_finished(int id)
{
    AdxVoice* v = &voices[id];
    int done;
    if (id < 0 || id >= MAX_VOICES || !v->used) return 1;
    SDL_LockAudioStream(v->stream);
    done = v->ended && SDL_GetAudioStreamAvailable(v->stream) == 0;
    SDL_UnlockAudioStream(v->stream);
    return done;
}
