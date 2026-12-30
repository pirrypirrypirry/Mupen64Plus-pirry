// C wrapper for audio_backend_libretro.c
#include "SoundTouch.h"
using namespace soundtouch;
static SoundTouch *st;
extern "C" {
void pow2_st_init(int rate)
{
   if (st) return;
   st = new SoundTouch();
   st->setSampleRate(rate); st->setChannels(2); st->setTempo(1.0);
   st->setSetting(SETTING_USE_QUICKSEEK, 1);      // faster on the A35
   st->setSetting(SETTING_USE_AA_FILTER, 0);      // tempo only, no rate change, so no AA filter needed
   st->setSetting(SETTING_SEQUENCE_MS, 40); st->setSetting(SETTING_SEEKWINDOW_MS, 15); st->setSetting(SETTING_OVERLAP_MS, 8);
}
void pow2_st_tempo(double t) { if (st) st->setTempo(t); }
void pow2_st_put(const short *p, unsigned n) { if (st) st->putSamples(p, n); }
unsigned pow2_st_get(short *p, unsigned max) { return st ? st->receiveSamples(p, max) : 0; }
void pow2_st_clear(void) { if (st) st->clear(); }
unsigned pow2_st_anzahl(void) { return st ? st->numSamples() : 0; }   // output frames ready in the stretcher
}
