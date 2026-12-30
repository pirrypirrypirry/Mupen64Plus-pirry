/* Glue between GLideN64 (C89 port from parallel-n64 31858da) and this core: everything that
 * libretro.c provides in parallel-n64 (options, screen size, DMEM/IMEM), with defaults for the
 * handheld. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <unistd.h>

typedef uint8_t u8;

/* RSP-Speicher: GLideN64 setzt sie in gliden64InitiateGFX (PluginAPI.c:61-62) */
u8 *DMEM = NULL;
u8 *IMEM = NULL;

/* screen size (DisplayWindow.c) */
uint32_t screen_width  = 640;
uint32_t screen_height = 480;

/* VR, not used */
uint32_t VRMode = 0;
float VRSeparation = 0.03f, VRDepthBoost = 0.0f, VRImmersiveDistance = 0.0f, VRImmersiveWorldScale = 1.0f,
      VRImmersiveHudScale = 1.0f;
int libretro_vr_immersive_pose(float rotation[2][9], float tangents[2][4])
{
    (void)rotation;
    (void)tangents;
    return 0;
}
void libretro_vr_immersive_present(int pose) { (void)pose; }

/* GLideN64 options, same names as in the libretro.c of parallel-n64 */
uint32_t bilinearMode = 0;
uint32_t EnableHWLighting = 0;
uint32_t CorrectTexrectCoords = 0;
uint32_t enableNativeResTexrects = 0;
uint32_t enableLegacyBlending = 1;          /* default for GLES, faster on slow GPUs */
/* Off by default, it costs speed. Games that need the copy turn it on in GLideN64.custom.ini.h,
 * which is applied after this. */
uint32_t EnableCopyColorToRDRAM = 0;
uint32_t EnableCopyColorFromRDRAM = 0;
uint32_t EnableCopyDepthToRDRAM = 2;        /* cdSoftwareRender */
uint32_t AspectRatio = 0;
uint32_t txFilterMode = 0, txEnhancementMode = 0, txHiresEnable = 0, txHiresFullAlphaChannel = 0, txFilterIgnoreBG = 0;
uint32_t EnableFXAA = 0;
uint32_t MultiSampling = 0;
uint32_t EnableFragmentDepthWrite = 1;
uint32_t EnableShadersStorage = 1;           /* save the shader keys */
uint32_t EnableTextureCache = 0;
uint32_t EnableFBEmulation = 1;
uint32_t EnableLODEmulation = 1;
uint32_t BackgroundMode = 0;                /* bgOnePiece */
uint32_t EnableHiResAltCRC = 0;
uint32_t EnableTxCacheCompression = 0;
uint32_t EnableNativeResFactor = 0;
uint32_t EnableN64DepthCompare = 0;
uint32_t EnableCopyAuxToRDRAM = 0;
uint32_t GLideN64IniBehaviour = 0;
uint32_t EnableOverscan = 0, OverscanTop = 0, OverscanLeft = 0, OverscanRight = 0, OverscanBottom = 0;
uint32_t LegacySm64ToolsHacks = 0;
uint32_t RemoveFBBlackBars = 0;

/* helper from newer libretro-common versions */
void retro_cpu_relax(void) { __asm__ __volatile__("yield" ::: "memory"); }
uint32_t compat_ctz_u64(uint64_t x) { return x ? (uint32_t)__builtin_ctzll(x) : 64u; }
unsigned cpu_features_get_core_amount_physical(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 1u;
}
const void *filestream_get_mapped_ptr(void *stream) { (void)stream; return NULL; }

/* rpng is only needed for hi-res texture packs */
void *rpng_alloc(void) { return NULL; }
void  rpng_free(void *r) { (void)r; }
bool  rpng_start(void *r) { (void)r; return false; }
bool  rpng_iterate_image(void *r) { (void)r; return false; }
int rpng_process_image(void *r, void **d, size_t s, unsigned *w, unsigned *h)
{
    (void)r;
    (void)d;
    (void)s;
    (void)w;
    (void)h;
    return -1;
}
bool rpng_set_buf_ptr(void *r, void *d, size_t l)
{
    (void)r;
    (void)d;
    (void)l;
    return false;
}
bool rpng_save_image_rgba(const char *p, const uint8_t *d, unsigned w, unsigned h, unsigned pitch)
{
    (void)p;
    (void)d;
    (void)w;
    (void)h;
    (void)pitch;
    return false;
}
