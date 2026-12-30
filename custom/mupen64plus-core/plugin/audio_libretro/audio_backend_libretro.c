/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - audio_backend_compat.c                                  *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "api/m64p_types.h"
#include <libretro.h>
#include "device/rcp/ai/ai_controller.h"
#include "../../../../mupen64plus-core/src/main/main.h"
#include "../../../../mupen64plus-core/src/device/device.h"
#include "../../../../mupen64plus-core/src/main/rom.h"
#include "plugin/plugin.h"
#include "device/rcp/ri/ri_controller.h"
#include "device/rcp/vi/vi_controller.h"

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#else
#include <audio/conversion/float_to_s16.h>
#include <audio/conversion/s16_to_float.h>
#include <audio/audio_resampler.h>
#endif

extern retro_audio_sample_batch_t audio_batch_cb;

static unsigned MAX_AUDIO_FRAMES = 2048;

#define VI_INTR_TIME 500000
#define OUTPUT_RATE 44100

/* Read header for type definition */
static int GameFreq = 33600;
static unsigned CountsPerSecond;
static unsigned BytesPerSecond;
static unsigned CountsPerByte;

#ifdef __APPLE__
/* Apple AudioConverter - resamples int16 to 44100 Hz.
 * No float intermediates needed (unlike sinc resampler path). */
static AudioConverterRef audio_converter;
static unsigned converter_input_rate;
static int16_t *audio_out_buffer_s16;

/* Input accumulation buffer - keeps data between calls so the converter
 * never sees end-of-stream (which would clear its filter state and
 * cause audio pops at buffer boundaries). */
static int16_t *converter_input_buf;
static size_t input_buf_frames;

/* Margin of input frames to always keep buffered. Ensures the
 * converter's input callback never returns 0 (end-of-stream). */
#define CONVERTER_MARGIN 64

/* Context for AudioConverter input callback */
typedef struct
{
   const int16_t *data;
   size_t frames_left;
} converter_ctx_t;

static OSStatus converter_input_cb(
      AudioConverterRef converter,
      UInt32 *ioNumberDataPackets,
      AudioBufferList *ioData,
      AudioStreamPacketDescription **outDataPacketDescription,
      void *inUserData)
{
   converter_ctx_t *ctx = (converter_ctx_t *)inUserData;
   UInt32 frames_to_provide;

   if (ctx->frames_left == 0)
   {
      *ioNumberDataPackets = 0;
      return noErr;
   }

   frames_to_provide = *ioNumberDataPackets;
   if (frames_to_provide > ctx->frames_left)
      frames_to_provide = (UInt32)ctx->frames_left;

   ioData->mBuffers[0].mData           = (void *)ctx->data;
   ioData->mBuffers[0].mDataByteSize   = frames_to_provide * 4; /* stereo int16 */
   ioData->mBuffers[0].mNumberChannels = 2;

   ctx->data        += frames_to_provide * 2; /* advance by samples */
   ctx->frames_left -= frames_to_provide;
   *ioNumberDataPackets = frames_to_provide;

   return noErr;
}

static int create_audio_converter(unsigned input_rate)
{
   AudioStreamBasicDescription input_desc, output_desc;
   OSStatus err;

   if (audio_converter)
   {
      AudioConverterDispose(audio_converter);
      audio_converter = NULL;
   }

   /* Input: native-endian int16 stereo at game's sample rate
    * (byte swap is done before calling AudioConverter) */
   memset(&input_desc, 0, sizeof(input_desc));
   input_desc.mSampleRate       = input_rate;
   input_desc.mFormatID         = kAudioFormatLinearPCM;
   input_desc.mFormatFlags      = kAudioFormatFlagIsSignedInteger
                                | kAudioFormatFlagIsPacked;
   input_desc.mBytesPerPacket   = 4;
   input_desc.mFramesPerPacket  = 1;
   input_desc.mBytesPerFrame    = 4;
   input_desc.mChannelsPerFrame = 2;
   input_desc.mBitsPerChannel   = 16;

   /* Output: little-endian int16 stereo at 44100 Hz */
   memset(&output_desc, 0, sizeof(output_desc));
   output_desc.mSampleRate       = OUTPUT_RATE;
   output_desc.mFormatID         = kAudioFormatLinearPCM;
   output_desc.mFormatFlags      = kAudioFormatFlagIsSignedInteger
                                 | kAudioFormatFlagIsPacked;
   output_desc.mBytesPerPacket   = 4;
   output_desc.mFramesPerPacket  = 1;
   output_desc.mBytesPerFrame    = 4;
   output_desc.mChannelsPerFrame = 2;
   output_desc.mBitsPerChannel   = 16;

   err = AudioConverterNew(&input_desc, &output_desc, &audio_converter);
   if (err != noErr)
      return -1;

   /* Set high quality resampling */
   UInt32 quality = kAudioConverterQuality_High;
   AudioConverterSetProperty(audio_converter,
         kAudioConverterSampleRateConverterQuality,
         sizeof(quality), &quality);

   /* Disable priming - avoids initial silence/transient when the
    * filter pipeline is empty at stream start or after rate change. */
   UInt32 primeMethod = kConverterPrimeMethod_None;
   AudioConverterSetProperty(audio_converter,
         kAudioConverterPrimeMethod,
         sizeof(primeMethod), &primeMethod);

   converter_input_rate = input_rate;
   return 0;
}

#else
/* Non-Apple: use libretro-common sinc resampler */
static const retro_resampler_t *resampler;
static void *resampler_audio_data;
static float *audio_in_buffer_float;
static float *audio_out_buffer_float;
static int16_t *audio_out_buffer_s16;

void (*audio_convert_s16_to_float_arm)(float *out,
      const int16_t *in, size_t samples, float gain);
void (*audio_convert_float_to_s16_arm)(int16_t *out,
      const float *in, size_t samples);
#endif

void pow2_ta_stopp(void);
void deinit_audio_libretro(void)
{
   pow2_ta_stopp();   /* stop the audio thread and close ALSA before unloading */
#ifdef __APPLE__
   if (audio_converter)
   {
      AudioConverterDispose(audio_converter);
      audio_converter = NULL;
   }
   free(audio_out_buffer_s16);
   audio_out_buffer_s16 = NULL;
   free(converter_input_buf);
   converter_input_buf = NULL;
   input_buf_frames = 0;
#else
   if (resampler && resampler_audio_data)
   {
      resampler->free(resampler_audio_data);
      resampler = NULL;
      resampler_audio_data = NULL;
      free(audio_in_buffer_float);
      free(audio_out_buffer_float);
      free(audio_out_buffer_s16);
   }
#endif
}

void init_audio_libretro(unsigned max_audio_frames)
{
   MAX_AUDIO_FRAMES = max_audio_frames;

#ifdef __APPLE__
   /* Allocate output buffer - sized for maximum expansion ratio */
   audio_out_buffer_s16 = malloc(2 * MAX_AUDIO_FRAMES * 2 * sizeof(int16_t));
   /* Allocate input accumulation buffer */
   converter_input_buf = malloc(2 * MAX_AUDIO_FRAMES * 2 * sizeof(int16_t));
   input_buf_frames = 0;
   /* Converter will be created on first use when we know the input rate */
   audio_converter = NULL;
   converter_input_rate = 0;
#else
   retro_resampler_realloc(&resampler_audio_data, &resampler, "sinc", RESAMPLER_QUALITY_DONTCARE, 1.0);

   audio_in_buffer_float  = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_float = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_s16   = malloc(2 * MAX_AUDIO_FRAMES * sizeof(int16_t));

   convert_s16_to_float_init_simd();
   convert_float_to_s16_init_simd();
#endif
}

static void aiDacrateChanged(void *user_data, unsigned int frequency)
{
   {  /* report changes of the game's sample rate */
      static int n;
      if (frequency != (unsigned)GameFreq && n < 30) { n++; }
   }
   GameFreq        = frequency;
   BytesPerSecond  = frequency * 4;
   CountsPerSecond = VI_INTR_TIME * 60 /* TODO/FIXME - dehardcode */;
   CountsPerByte   = CountsPerSecond / BytesPerSecond;

#if 0
   printf("CountsPerByte: %d, GameFreq: %d\n", CountsPerByte, GameFreq);
#endif
}

/* A fully compliant implementation is not really possible with just the zilmar spec.
 * We assume bits == 16 (assumption compatible with audio-sdl plugin implementation)
 */
void set_audio_format_via_libretro(void* user_data,
      unsigned int frequency)
{
   struct ai_controller* ai = (struct ai_controller*)user_data;
   uint32_t saved_ai_dacrate = ai->regs[AI_DACRATE_REG];

   /* notify plugin of the new frequency (can't do the same for bits) */
   ai->regs[AI_DACRATE_REG] = ai->vi->clock / frequency - 1;

   aiDacrateChanged(user_data, frequency);

   /* restore original registers values */
   ai->regs[AI_DACRATE_REG] = saved_ai_dacrate;
}


#ifndef __APPLE__
#include <math.h>
/* Audio output thread. The emulation writes into a ring buffer and RetroArch gets the same amount
 * of silence, so its timing stays the same. The thread plays the ring through ALSA (dmix, next to
 * RetroArch) and time-stretches with SoundTouch when the game runs too slow. ALSA is loaded with
 * dlopen. */
#include <pthread.h>
#include <unistd.h>
#include <dlfcn.h>
#include <time.h>
#include <alsa/asoundlib.h>
#define TA_KAP 32768   /* 743 ms */
/* atomic, set by the emulation thread */
static volatile int ta_an = -1;
static volatile int ta_lauf, ta_leeren;
static pthread_t ta_th;
static pthread_mutex_t ta_mu = PTHREAD_MUTEX_INITIALIZER;
static int16_t ta_ring[TA_KAP * 2], ta_null[2048 * 2];
static size_t ta_r, ta_w, ta_fill;
static double ta_max = 0.15;
static const char *ta_geraet = "default";
unsigned long long pow2_ta_dehn_ges, pow2_ta_k_ges;   /* stretch amount, read by the regulator */
static unsigned long long ta_z_ein, ta_z_stille, ta_z_aus, ta_z_xrun, ta_z_fehl, ta_z_vorfuell;
static int ta_voll;
static double ta_neu_ms;
static unsigned long long ta_lk_lauf, ta_lk_max5, ta_lk_max, ta_lk_n100;   /* longest silence in frames */
/* Smooth tempo: base tempo is inflow / wall clock over 2 s, the fill level only corrects it by +-5
 * % and the tempo changes slowly. Only when the buffer is almost empty it drops at once. */
static int ta_glatt;
static int ta_lk_werten;
static unsigned long long ta_t_start;
static int ta_ein(void);
void pow2_ton_reset(void) { extern void pow2_st_clear(void);
   if (ta_an > 0) ta_leeren = 1; else pow2_st_clear(); }   /* otherwise the stretcher belongs to the thread */
static void ta_rein(const int16_t *p, size_t n)
{
   pthread_mutex_lock(&ta_mu);
   /* ring full, drop the newest frames */
   if (n > TA_KAP - ta_fill) { n = TA_KAP - ta_fill; }
   ta_z_ein += n; ta_fill += n;
   while (n) {
      size_t k = TA_KAP - ta_w;
      if (k > n)
         k = n;
      memcpy(ta_ring + ta_w * 2, p, k * 4);
      ta_w = (ta_w + k) % TA_KAP;
      p += k * 2;
      n -= k;
   }
   pthread_mutex_unlock(&ta_mu);
}
static size_t ta_raus(int16_t *q, size_t max)
{
   size_t n, k, g;
   pthread_mutex_lock(&ta_mu);
   n = ta_fill < max ? ta_fill : max; g = n;
   while (n) {
      k = TA_KAP - ta_r;
      if (k > n)
         k = n;
      memcpy(q, ta_ring + ta_r * 2, k * 4);
      ta_r = (ta_r + k) % TA_KAP;
      q += k * 2;
      n -= k;
   }
   ta_fill -= g;
   pthread_mutex_unlock(&ta_mu);
   return g;
}
static unsigned long long ta_us(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (unsigned long long)t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}
static void *ta_faden(void *u)
{
   extern void pow2_st_init(int);
   extern void pow2_st_tempo(double);
   extern void pow2_st_put(const short *, unsigned);
   extern unsigned pow2_st_get(short *, unsigned);
   extern void pow2_st_clear(void); extern unsigned pow2_st_anzahl(void);
   int (*a_open)(snd_pcm_t **, const char *, snd_pcm_stream_t, int);
   int (*a_set)(snd_pcm_t *, snd_pcm_format_t, snd_pcm_access_t, unsigned, unsigned, int, unsigned);
   snd_pcm_sframes_t (*a_writei)(snd_pcm_t *, const void *, snd_pcm_uframes_t);
   int (*a_recover)(snd_pcm_t *, int, int);
   int (*a_delay)(snd_pcm_t *, snd_pcm_sframes_t *);
   int (*a_close)(snd_pcm_t *) = NULL; int (*a_drop)(snd_pcm_t *) = NULL;
   snd_pcm_t *pcm = NULL;
   void *h = dlopen("libasound.so.2", RTLD_NOW);
   int bereit = 0, e = 0;
   static int16_t ein[441 * 2], aus[2048 * 2];
   /* za = current target in ms */
   double tf = 1.0;
   unsigned long long t_ber = ta_us(), t_leer = 0;
   double za = 180.0;
   double gl_g = 1.0; unsigned long long gl_t0 = 0, gl_ein0 = 0, gl_tl = 0;   /* base tempo from the inflow */
   ta_t_start = ta_us(); ta_lk_werten = !ta_glatt;
   (void)u;
   { extern int pthread_setname_np(pthread_t, const char *); pthread_setname_np(pthread_self(), "tonaus"); }
   if (h) {
      a_open = dlsym(h, "snd_pcm_open");
      a_set = dlsym(h, "snd_pcm_set_params");
      a_writei = dlsym(h, "snd_pcm_writei");
      a_recover = dlsym(h, "snd_pcm_recover");
      a_delay = dlsym(h, "snd_pcm_delay");
      a_close = dlsym(h, "snd_pcm_close"); a_drop = dlsym(h, "snd_pcm_drop");
      /* The system volume or bluetooth may sit in the default device. plug:dmix is the fallback, it
       * works without an .asoundrc. */
      for (int i = 0; i < 2 && !bereit && a_open && a_set && a_writei && a_recover && a_delay; i++) {
         if (i) ta_geraet = "plug:dmix";
         if ((e = a_open(&pcm, ta_geraet, SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
            pcm = NULL;
            continue;
         }
         if ((e = a_set(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 44100, 1, 60000)) >= 0)
            bereit = 1;
         else {
            if (a_close) a_close(pcm);
            pcm = NULL;
         }
      }
   }
   if (!bereit) { ta_an = 0; return NULL; }
   pow2_st_init(44100);
#define TA_SCHREIB(buf, cnt, zaehler) do { const int16_t *sp_ = (buf); snd_pcm_uframes_t rest_ = (cnt); \
      while (rest_ && ta_lauf) { snd_pcm_sframes_t w_ = a_writei(pcm, sp_, rest_); \
         if (w_ < 0) { ta_z_xrun++; if (a_recover(pcm, (int)w_, 1) < 0) { ta_z_fehl++; usleep(10000); break; } continue; } \
         zaehler += (unsigned long long)w_; sp_ += w_ * 2; rest_ -= (snd_pcm_uframes_t)w_; \
         if (sp_ - (const int16_t *)(buf) > 0 && (const int16_t *)(buf) == ta_null) ta_lk_lauf += (unsigned long long)w_; \
         else if (ta_lk_lauf) { if (ta_lk_lauf > ta_lk_max5) ta_lk_max5 = ta_lk_lauf; if (ta_lk_lauf > ta_lk_max) ta_lk_max = ta_lk_lauf; if (ta_lk_lauf >= 4410 && ta_lk_werten) ta_lk_n100++; ta_lk_lauf = 0; } } } while (0)   /* don't count gaps in the first 5 s */
   while (ta_lauf) {
      snd_pcm_sframes_t d = 0;
      size_t fill, k;
      unsigned got;
      double v, ziel_t;
      if (__atomic_exchange_n(&ta_leeren, 0, __ATOMIC_ACQ_REL)) {
         pthread_mutex_lock(&ta_mu);
         ta_r = ta_w = ta_fill = 0;
         pthread_mutex_unlock(&ta_mu);
         pow2_st_clear();
      }
      if (a_delay(pcm, &d) < 0) d = 0;
      pthread_mutex_lock(&ta_mu);
      fill = ta_fill;
      pthread_mutex_unlock(&ta_mu);
      v = (fill + (d > 0 ? d : 0) + pow2_st_anzahl()) / 44.1;
      {  /* trim the surplus after loading a state */
      }
      if (ta_glatt) {
         unsigned long long jetzt = ta_us(); double korr, schritt, dt;
         if (!ta_lk_werten && jetzt - ta_t_start >= 5000000ull) ta_lk_werten = 1;
         if (!gl_t0) { gl_t0 = gl_tl = jetzt; gl_ein0 = ta_z_ein; }
         if (jetzt - gl_t0 >= 2000000ull) {   /* inflow of the last 2 s, averaged with the previous value */
            double zu = (double)(ta_z_ein - gl_ein0) / ((jetzt - gl_t0) / 1e6 * 44100.0);
            if (zu < 1.0 - ta_max) zu = 1.0 - ta_max; if (zu > 1.0) zu = 1.0;
            gl_g = 0.5 * gl_g + 0.5 * zu;
            gl_t0 = jetzt;
            gl_ein0 = ta_z_ein;
         }
         korr = (v - za) / za * 0.25;
         if (korr > 0.05)
            korr = 0.05;
         if (korr < -0.05)
            korr = -0.05;
         ziel_t = gl_g * (1.0 + korr);
         if (ziel_t < 1.0 - ta_max)
            ziel_t = 1.0 - ta_max;
         if (ziel_t > 1.015)
            ziel_t = 1.015;
         dt = (jetzt - gl_tl) / 1e6;
         gl_tl = jetzt;
         schritt = 0.05 * dt;
         if (v < 40.0) { schritt = 1.0; }   /* almost empty */
         if (ziel_t > tf + schritt)
            tf += schritt;
         else if (ziel_t < tf - schritt)
            tf -= schritt;
         else
            tf = ziel_t;
         /* snap to 1.0, but only if the target is there too */
         if (tf > 0.997 && tf < 1.003 && ziel_t > 0.997 && ziel_t < 1.003) tf = 1.0;
      } else {
         ziel_t = v / za;
         if (ziel_t < 1.0 - ta_max)
            ziel_t = 1.0 - ta_max;
         if (ziel_t > 1.015)
            ziel_t = 1.015;
         tf += (ziel_t - tf) * 0.1;
         if (tf > 0.995 && tf < 1.005 && ziel_t >= 0.995 && ziel_t <= 1.005)
            tf = 1.0;
      }
      /* Start playing at 80 % of the target, and refill after running dry. One pause is better than
       * many short dropouts. */
      if (!ta_voll) {
         /* short refill after the first time */
         if (fill >= ((ta_neu_ms > 0 && ta_z_vorfuell > 0) ? ta_neu_ms : za * 0.8) * 44.1) {
            ta_voll = 1;
            ta_z_vorfuell++;
         } else {
            TA_SCHREIB(ta_null, 441, ta_z_stille);
            continue;
         }
      }
      k = ta_raus(ein, 441);
      if (!k && !pow2_st_anzahl()) {   /* empty, prefill again */
         unsigned long long jetzt_ = ta_us();
         /* ran dry again, use a bigger buffer */
         if (t_leer && jetzt_ - t_leer < 3000000ull && za < 500.0 &&
             !(ta_glatt && jetzt_ - ta_t_start < 5000000ull)) {
            za *= 1.5;
            if (za > 500.0)
               za = 500.0;
         }
         t_leer = jetzt_; ta_voll = 0; }
      if (k) { pow2_st_tempo(tf); pow2_st_put(ein, (unsigned)k);
         __atomic_add_fetch(&pow2_ta_k_ges, (unsigned long long)k, __ATOMIC_RELAXED);
         if (tf < 0.999)
            __atomic_add_fetch(&pow2_ta_dehn_ges, (unsigned long long)((1.0 - tf) * k * 1000.0),
                               __ATOMIC_RELAXED);
      }
      got = 0;
      while ((got = pow2_st_get(aus, 2048)) > 0) TA_SCHREIB(aus, got, ta_z_aus);
      if (!k && !pow2_st_anzahl())
         TA_SCHREIB(ta_null, 441, ta_z_stille); /* 10 ms of silence instead of an underrun */
      if (ta_us() - t_ber >= 5000000ull) {
         ta_lk_max5 = 0;
         /* quiet for a while, go back to the normal target */
         if (za > 180.0 && ta_us() - t_leer > 20000000ull) { za *= 0.8; if (za < 180.0) za = 180.0; }
         t_ber = ta_us();
      }
   }
#undef TA_SCHREIB
   if (a_drop) a_drop(pcm);
   if (a_close) a_close(pcm);   /* free the dmix slot */
   return NULL;
}
void pow2_ta_stopp(void)
{
   if (ta_an > 0 && ta_lauf) { ta_lauf = 0; pthread_join(ta_th, NULL); }
   ta_an = -1;
}
static int ta_ein(void)
{
   if (ta_an < 0) {
      ta_an = 1;
      { ta_neu_ms = 60; }
      ta_max = 0.30;
      { ta_glatt = 1; }
      if (ta_an) {
         ta_lauf = 1;
         if (pthread_create(&ta_th, NULL, ta_faden, NULL) != 0) {
            ta_an = 0;
            ta_lauf = 0;
         }
      }
   }
   return ta_an > 0;
}
/* peak and silent frames */
/* clipped / checked samples */
static void td_batch(const int16_t *p, size_t n)
{
   size_t r;
   /* left and right of every 4th frame */
   {
      size_t i;
      int s = 0;
      for (i = 0; i < n * 2; i += (i & 1) ? 7 : 1) {
         int a = p[i] < 0 ? -p[i] : p[i];
         if (a > s)
            s = a;
      }
   }
   int ta = ta_ein();   /* real audio goes to the ring, RetroArch gets silence */
   if (ta) ta_rein(p, n);
   extern unsigned long long pow2_ton_ges;
   for (; n; n -= r, p += r * 2) { r = ta ? audio_batch_cb(ta_null, n > 2048 ? 2048 : n) : audio_batch_cb(p, n);
      pow2_ton_ges += r; if (!r) break; }
}
static void td_ausgabe(const int16_t *in, size_t n) { td_batch(in, n); }
#endif

static void aiLenChanged(void* user_data, const void* buffer, size_t size)
{
   uint32_t i;
   int16_t *out      = NULL;
   int16_t *raw_data = (int16_t*)buffer;
   size_t frames     = size / 4;
   uint8_t *p        = (uint8_t*)buffer;

   /* Byte swap - handles endianness and channel order from N64 format */
   for (i = 0; i < size; i += 4)
   {
      p[i ] ^= p[i + 2];
      p[i + 2] ^= p[i ];
      p[i ] ^= p[i + 2];
      p[i + 1] ^= p[i + 3];
      p[i + 3] ^= p[i + 1];
      p[i + 1] ^= p[i + 3];
   }

#ifdef __APPLE__
   /* Create or recreate converter if sample rate changed */
   if (!audio_converter || converter_input_rate != (unsigned)GameFreq)
   {
      if (create_audio_converter(GameFreq) != 0)
         return;
      /* Discard any data buffered at the old sample rate */
      input_buf_frames = 0;
   }

   /* Append byte-swapped input to accumulation buffer */
   if (input_buf_frames + frames > MAX_AUDIO_FRAMES * 2)
   {
      size_t to_drop = (input_buf_frames + frames) - MAX_AUDIO_FRAMES * 2;
      if (to_drop > input_buf_frames)
         to_drop = input_buf_frames;
      memmove(converter_input_buf,
              converter_input_buf + to_drop * 2,
              (input_buf_frames - to_drop) * 4);
      input_buf_frames -= to_drop;
   }
   memcpy(converter_input_buf + input_buf_frames * 2, raw_data, frames * 4);
   input_buf_frames += frames;

   /* Wait until we have enough data for the resampling filter margin */
   if (input_buf_frames <= CONVERTER_MARGIN)
      return;

   {
      converter_ctx_t ctx;
      AudioBufferList output_buffer;
      UInt32 output_frames;
      OSStatus err;
      size_t convertible = input_buf_frames - CONVERTER_MARGIN;

      /* Request output for the convertible portion, leaving
       * CONVERTER_MARGIN frames so the input callback never
       * returns 0 (which would signal end-of-stream). */
      output_frames = (UInt32)((convertible * OUTPUT_RATE) / GameFreq + 1);
      if (output_frames > MAX_AUDIO_FRAMES * 2)
         output_frames = MAX_AUDIO_FRAMES * 2;

      ctx.data        = converter_input_buf;
      ctx.frames_left = input_buf_frames;

      output_buffer.mNumberBuffers = 1;
      output_buffer.mBuffers[0].mNumberChannels = 2;
      output_buffer.mBuffers[0].mDataByteSize   = output_frames * 4;
      output_buffer.mBuffers[0].mData           = audio_out_buffer_s16;

      err = AudioConverterFillComplexBuffer(audio_converter,
            converter_input_cb, &ctx,
            &output_frames, &output_buffer, NULL);

      if (err != noErr && err != 1)
         return;

      /* Remove consumed frames from accumulation buffer */
      if (ctx.frames_left < input_buf_frames)
      {
         input_buf_frames = ctx.frames_left;
         if (input_buf_frames > 0)
            memmove(converter_input_buf, ctx.data,
                    input_buf_frames * 4);
      }

      out = audio_out_buffer_s16;
      while (output_frames)
      {
         size_t ret     = audio_batch_cb(out, output_frames);
         output_frames -= ret;
         out           += ret * 2;
      }
   }

#else
   /* Non-Apple path: sinc resampler with float conversion */
   size_t max_frames, remain_frames;
   double ratio;
   struct resampler_data data = {0};

audio_batch:
   out               = NULL;
   ratio             = 44100.0 / GameFreq;
   max_frames        = (GameFreq > 44100) ? MAX_AUDIO_FRAMES : (size_t)(MAX_AUDIO_FRAMES / ratio - 1);
   remain_frames     = 0;

   if (frames > max_frames)
   {
      remain_frames = frames - max_frames;
      frames = max_frames;
   }

   data.data_in      = audio_in_buffer_float;
   data.data_out     = audio_out_buffer_float;
   data.input_frames = frames;
   data.ratio        = ratio;

   convert_s16_to_float(audio_in_buffer_float, raw_data, frames * 2, 1.0f);
   resampler->process(resampler_audio_data, &data);
   convert_float_to_s16(audio_out_buffer_s16, audio_out_buffer_float, data.output_frames * 2);

   out                    = audio_out_buffer_s16;

   td_ausgabe(out, data.output_frames);
   if (remain_frames)
   {
      raw_data = raw_data + frames * 2;
      frames   = remain_frames;
      goto audio_batch;
   }
#endif
}

/* Abuse core & audio plugin implementation details to obtain the desired effect. */
void push_audio_samples_via_libretro(void* user_data, const void* buffer, size_t size)
{
   struct ai_controller* ai = (struct ai_controller*)user_data;
   uint32_t saved_ai_length = ai->regs[AI_LEN_REG];
   uint32_t saved_ai_dram = ai->regs[AI_DRAM_ADDR_REG];

   /* notify plugin of new samples to play.
    * Exploit the fact that buffer points in ai->ri->rdram.dram to retrieve dram_addr_reg value */
   ai->regs[AI_DRAM_ADDR_REG] = (uint8_t*)buffer - (uint8_t*)g_dev.ri.rdram->dram;
   ai->regs[AI_LEN_REG] = size;

   aiLenChanged(user_data, buffer, size);

   /* restore original registers vlaues */
   ai->regs[AI_LEN_REG]       = saved_ai_length;
   ai->regs[AI_DRAM_ADDR_REG] = saved_ai_dram;
}
