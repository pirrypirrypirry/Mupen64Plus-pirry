/* Vulkan recording in its own thread. The thread never touches RDRAM, the uploads are already in
 * the mapped ring. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include "vk_faden_namen.h"
#include "vk_renderer.h"
extern int pthread_setname_np(pthread_t, const char *);

#undef vkr_create_lent
#undef vkr_destroy
#undef vkr_destroy_taking_cache
#undef vkr_get_caps
#undef vkr_set_window
#undef vkr_window_discard
#undef vkr_present
#undef vkr_presented_size
#undef vkr_upscaler_init
#undef vkr_present_upscaled
#undef vkr_present_nach
#undef vkr_present_dupe
#undef vkr_jitter
#undef vkr_get_viewport
#undef vkr_draw_fbo
#undef vkr_draw_state
#undef vkr_enable
#undef vkr_is_enabled
#undef vkr_set_clamp
#undef vkr_cull
#undef vkr_depth_write
#undef vkr_depth_compare
#undef vkr_viewport
#undef vkr_scissor
#undef vkr_blend
#undef vkr_blend_color
#undef vkr_polygon_offset
#undef vkr_clear_color
#undef vkr_clear_depth
#undef vkr_tiefe_tex
#undef vkr_lesebereit
#undef vkr_clear_masked
#undef vkr_color_mask
#undef vkr_texture_new
#undef vkr_texture_delete
#undef vkr_texture_init
#undef vkr_texture_lend
#undef vkr_texture_update
#undef vkr_texture_params
#undef vkr_bind
#undef vkr_bind_image
#undef vkr_fbo_new
#undef vkr_fbo_delete
#undef vkr_fbo_bind
#undef vkr_fbo_color
#undef vkr_fbo_depth
#undef vkr_blit
#undef vkr_readback_new
#undef vkr_readback_delete
#undef vkr_readback_fbo
#undef vkr_readback_tex
#undef vkr_readback_ready
#undef vkr_readback_data
#undef vkr_combiner_new
#undef vkr_special_new
#undef vkr_program_delete
#undef vkr_use
#undef vkr_values
#undef vkr_special_params
#undef vkr_client_new
#undef vkr_client_prewarm
#undef vkr_client_prewarm_wait
#undef vkr_client_prewarm_ahead
#undef vkr_client_prewarm_ahead_wait_for_test
#undef vkr_client_push
#undef vkr_values_raw
#undef vkr_tri_reserve
#undef vkr_rect_reserve
#undef vkr_index_reserve
#undef vkr_vertex_reserve
#undef vkr_vertex_open
#undef vkr_vertex_close
#undef vkr_draw_tris
#undef vkr_draw_rects
#undef vkr_draw_line
#undef vkr_vf_set_modus
#undef vkr_vf_ring_bytes
#undef vkr_vf_ubo_align
#undef vkr_vf_frame_begin
#undef vkr_vf_umlauf
#undef vkr_vf_vb
#undef vkr_vf_ib
#undef vkr_vf_values_at
#undef vkr_vf_values_off
#undef vkr_vf_use_at
vkr_renderer *vkr_create_lent(const struct retro_hw_render_interface_vulkan *vk, const vkr_shader_config *cfg,
                              const void *cache, size_t cache_size);
void vkr_destroy(vkr_renderer *r);
void * vkr_destroy_taking_cache(vkr_renderer *r, size_t *size, int *changed);
const vkr_caps * vkr_get_caps(const vkr_renderer *r);
void vkr_set_window(vkr_renderer *r, unsigned w, unsigned h);
void vkr_window_discard(vkr_renderer *r);
void vkr_present(vkr_renderer *r);
void vkr_presented_size(const vkr_renderer *r, unsigned *w, unsigned *h);
int vkr_upscaler_init(vkr_renderer *r);
void vkr_present_upscaled(vkr_renderer *r, const vkr_upscaler_frame *u);
void vkr_present_nach(vkr_renderer *r);
int vkr_present_dupe(vkr_renderer *r);
void vkr_jitter(vkr_renderer *r, float x, float y);
void vkr_get_viewport(const vkr_renderer *r, float *xywh);
unsigned vkr_draw_fbo(const vkr_renderer *r);
unsigned vkr_draw_state(const vkr_renderer *r, int *cull);
void vkr_enable(vkr_renderer *r, int cap, int on);
int vkr_is_enabled(const vkr_renderer *r, int cap);
void vkr_set_clamp(vkr_renderer *r, int depth_clamp, int clip);
void vkr_cull(vkr_renderer *r, int mode);
void vkr_depth_write(vkr_renderer *r, int on);
void vkr_depth_compare(vkr_renderer *r, int cmp);
void vkr_viewport(vkr_renderer *r, int x, int y, int w, int h);
void vkr_scissor(vkr_renderer *r, int x, int y, int w, int h);
void vkr_blend(vkr_renderer *r, int src, int dst, int src_a, int dst_a);
void vkr_blend_color(vkr_renderer *r, float cr, float g, float b, float a);
void vkr_polygon_offset(vkr_renderer *r, float factor, float units);
void vkr_clear_color(vkr_renderer *r, float cr, float g, float b, float a);
void vkr_clear_depth(vkr_renderer *r);
void vkr_tiefe_tex(vkr_renderer *r, unsigned t, int x, int y, int b, int l);
void vkr_lesebereit(vkr_renderer *r, unsigned h);
void vkr_clear_masked(vkr_renderer *r, const float *rgba, int depth, float z);
void vkr_color_mask(vkr_renderer *r, int rgb, int alpha);
unsigned vkr_texture_new(vkr_renderer *r);
void vkr_texture_delete(vkr_renderer *r, unsigned h);
void vkr_texture_init(vkr_renderer *r, unsigned h, int fmt, unsigned samples, unsigned w, unsigned hgt,
                      unsigned level, unsigned levels, const void *data, size_t data_bytes);
void * vkr_texture_lend(vkr_renderer *r, size_t bytes);
void vkr_texture_update(vkr_renderer *r, unsigned h, unsigned level, unsigned x, unsigned y, unsigned w,
                        unsigned hgt, const void *data, size_t data_bytes);
void vkr_texture_params(vkr_renderer *r, unsigned h, int mag, int min, int mip_linear, int wrap_s, int wrap_t,
                        float max_lod, float anisotropy);
void vkr_bind(vkr_renderer *r, unsigned unit, unsigned h);
void vkr_bind_image(vkr_renderer *r, unsigned unit, unsigned h);
unsigned vkr_fbo_new(vkr_renderer *r);
void vkr_fbo_delete(vkr_renderer *r, unsigned h);
void vkr_fbo_bind(vkr_renderer *r, int read, int draw, unsigned h);
void vkr_fbo_color(vkr_renderer *r, unsigned fbo, unsigned tex);
void vkr_fbo_depth(vkr_renderer *r, unsigned fbo, unsigned tex);
int vkr_blit(vkr_renderer *r, unsigned read, unsigned draw, int sx0, int sy0, int sx1, int sy1, int dx0,
             int dy0, int dx1, int dy1, int color, int depth, int linear);
vkr_readback * vkr_readback_new(vkr_renderer *r, size_t bytes);
void vkr_readback_delete(vkr_renderer *r, vkr_readback *rb);
void vkr_readback_fbo(vkr_renderer *r, vkr_readback *rb, int x, int y, unsigned w, unsigned hgt, int depth);
void vkr_readback_tex(vkr_renderer *r, vkr_readback *rb, unsigned tex, int x, int y, unsigned w, unsigned hgt);
int vkr_readback_ready(vkr_renderer *r, vkr_readback *rb, int wait);
const void * vkr_readback_data(vkr_readback *rb);
vkr_program * vkr_combiner_new(vkr_renderer *r, const vkr_combiner_desc *desc, int rect);
vkr_program * vkr_special_new(vkr_renderer *r, int vs_kind, int fs_kind);
void vkr_program_delete(vkr_renderer *r, vkr_program *p);
void vkr_use(vkr_renderer *r, vkr_program *p);
void vkr_values(vkr_renderer *r, vkr_program *p, const CombinerValues *v);
void vkr_special_params(vkr_renderer *r, vkr_program *p, float a, float b, float c, float d);
vkr_program * vkr_client_new(vkr_renderer *r, const vkr_client_desc *desc);
void vkr_client_prewarm(vkr_renderer *r, vkr_program *p);
void vkr_client_prewarm_wait(vkr_renderer *r);
int vkr_client_prewarm_ahead(vkr_renderer *r, vkr_program *p);
void vkr_client_prewarm_ahead_wait_for_test(vkr_renderer *r);
void vkr_client_push(vkr_renderer *r, vkr_program *p, const int ops[16], int flags, const float special[4]);
void vkr_values_raw(vkr_renderer *r, vkr_program *p, const void *v, size_t bytes);
vkr_tri_vertex * vkr_tri_reserve(vkr_renderer *r, unsigned count);
vkr_rect_vertex * vkr_rect_reserve(vkr_renderer *r, unsigned count);
uint16_t * vkr_index_reserve(vkr_renderer *r, unsigned count);
void * vkr_vertex_reserve(vkr_renderer *r, size_t bytes);
void * vkr_vertex_open(vkr_renderer *r, size_t bytes);
void vkr_vertex_close(vkr_renderer *r, size_t used);
void vkr_draw_tris(vkr_renderer *r, int topology, unsigned vertices, unsigned indices);
void vkr_draw_rects(vkr_renderer *r, int topology, unsigned vertices);
void vkr_draw_line(vkr_renderer *r, unsigned vertices, float width);
void vkr_vf_set_modus(vkr_renderer *r, int an);
unsigned long vkr_vf_ring_bytes(vkr_renderer *r);
unsigned long vkr_vf_ubo_align(vkr_renderer *r);
void * vkr_vf_frame_begin(vkr_renderer *r);
void vkr_vf_umlauf(vkr_renderer *r);
void vkr_vf_vb(vkr_renderer *r, unsigned long off);
void vkr_vf_ib(vkr_renderer *r, unsigned long off);
void vkr_vf_values_at(vkr_renderer *r, vkr_program *p, unsigned long off);
void vkr_vf_values_off(vkr_renderer *r, unsigned long off);
void vkr_vf_use_at(vkr_renderer *r, vkr_program *p, unsigned long off, int has);

#define VF_N 4096u                 /* entries, power of two */
#define VF_ARGBYTES 112u
typedef struct {
   uint32_t op;
   uint32_t sync;
   uint8_t a[VF_ARGBYTES];
} vf_eintrag;
static vf_eintrag *vf_ring;
/* Read and write pointer have their own cache lines. The worker publishes vf_r only every 16
 * entries (at once for a sync, an empty ring or a waiting main thread), and the main thread reads
 * it only if the last known value isn't enough. */
typedef struct {
   atomic_uint v;
   char pad[60];
} __attribute__((aligned(64))) vf_zeile;
static vf_zeile vf_W_, vf_R_, vf_S_;
#define vf_w (vf_W_.v)
#define vf_r (vf_R_.v)
#define vf_schlaf (vf_S_.v)
/* own cache lines for these too */
static vf_zeile vf_F_, vf_H_;
#define vf_fertig (vf_F_.v)
#define vf_hf_wartet (vf_H_.v)   /* main thread waits for vf_r */
static unsigned vf_r_hf;   /* vf_r_hf: last value read by the main thread */
static const struct timespec vf_2ms = {0, 2000000};
static int vf_an = -1;
static pthread_t vf_faden;
static vkr_renderer *vf_r_r;
static uint8_t *hf_map;
static unsigned long hf_at, hf_half, hf_ubo = 256;
static uint32_t hf_gen = 1;
static int hf_open;
/* sync calls, async calls, wait in us, wakeups, ring full, wait for a full ring in us, wakeups of
 * the main thread, those from idle */
static struct {
   unsigned long long v[4];
   char pad[32];
} __attribute__((aligned(64))) vf_D_;
#define vf_dreh (vf_D_.v)
static void vf_wecke(atomic_uint *a) { syscall(SYS_futex, (uint32_t *)a, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }

typedef struct {
   const struct retro_hw_render_interface_vulkan *vk;
   const vkr_shader_config *cfg;
   const void *cache;
   size_t cache_size;
   vkr_renderer *ret;
} vfa_create_lent;
typedef struct { vkr_renderer * r; } vfa_destroy;
typedef struct {
   vkr_renderer *r;
   size_t *size;
   int *changed;
   void *ret;
} vfa_destroy_taking_cache;
typedef struct {
   const vkr_renderer *r;
   const vkr_caps *ret;
} vfa_get_caps;
typedef struct {
   vkr_renderer *r;
   unsigned w;
   unsigned h;
} vfa_set_window;
typedef struct { vkr_renderer * r; } vfa_window_discard;
typedef struct { vkr_renderer * r; } vfa_present;
typedef struct {
   const vkr_renderer *r;
   unsigned *w;
   unsigned *h;
} vfa_presented_size;
typedef struct {
   vkr_renderer *r;
   int ret;
} vfa_upscaler_init;
typedef struct {
   vkr_renderer *r;
   const vkr_upscaler_frame *u;
} vfa_present_upscaled;
typedef struct { vkr_renderer * r; } vfa_present_nach;
typedef struct {
   vkr_renderer *r;
   int ret;
} vfa_present_dupe;
typedef struct {
   vkr_renderer *r;
   float x;
   float y;
} vfa_jitter;
typedef struct {
   const vkr_renderer *r;
   float *xywh;
} vfa_get_viewport;
typedef struct {
   const vkr_renderer *r;
   unsigned ret;
} vfa_draw_fbo;
typedef struct {
   const vkr_renderer *r;
   int *cull;
   unsigned ret;
} vfa_draw_state;
typedef struct {
   vkr_renderer *r;
   int cap;
   int on;
} vfa_enable;
typedef struct {
   const vkr_renderer *r;
   int cap;
   int ret;
} vfa_is_enabled;
typedef struct {
   vkr_renderer *r;
   int depth_clamp;
   int clip;
} vfa_set_clamp;
typedef struct {
   vkr_renderer *r;
   int mode;
} vfa_cull;
typedef struct {
   vkr_renderer *r;
   int on;
} vfa_depth_write;
typedef struct {
   vkr_renderer *r;
   int cmp;
} vfa_depth_compare;
typedef struct {
   vkr_renderer *r;
   int x;
   int y;
   int w;
   int h;
} vfa_viewport;
typedef struct {
   vkr_renderer *r;
   int x;
   int y;
   int w;
   int h;
} vfa_scissor;
typedef struct {
   vkr_renderer *r;
   int src;
   int dst;
   int src_a;
   int dst_a;
} vfa_blend;
typedef struct {
   vkr_renderer *r;
   float cr;
   float g;
   float b;
   float a;
} vfa_blend_color;
typedef struct {
   vkr_renderer *r;
   float factor;
   float units;
} vfa_polygon_offset;
typedef struct {
   vkr_renderer *r;
   float cr;
   float g;
   float b;
   float a;
} vfa_clear_color;
typedef struct { vkr_renderer * r; } vfa_clear_depth;
typedef struct {
   vkr_renderer *r;
   unsigned t;
   int x, y, b, l;
} vfa_tiefe_tex;
typedef struct {
   vkr_renderer *r;
   unsigned h;
} vfa_lesebereit;
typedef struct {
   vkr_renderer *r;
   const float *rgba;
   int depth;
   float z;
} vfa_clear_masked;
typedef struct {
   vkr_renderer *r;
   int rgb;
   int alpha;
} vfa_color_mask;
typedef struct {
   vkr_renderer *r;
   unsigned ret;
} vfa_texture_new;
typedef struct {
   vkr_renderer *r;
   unsigned h;
} vfa_texture_delete;
typedef struct {
   vkr_renderer *r;
   unsigned h;
} vfa_tv_new_at;
extern int pow2_tv_an;
unsigned vkri_tv_max(void);
unsigned vkri_tv_kopie(vkr_renderer *r, uint32_t *st, unsigned char *live);
void vkri_tv_zurueck(vkr_renderer *r, const uint32_t *st, unsigned n);
void vkri_tv_new_at(vkr_renderer *r, unsigned h);
static int tv_an;
static unsigned tv_n, tv_max;
static uint32_t *tv_st;
static unsigned char *tv_live;
typedef struct {
   vkr_renderer *r;
   unsigned h;
   int fmt;
   unsigned samples;
   unsigned w;
   unsigned hgt;
   unsigned level;
   unsigned levels;
   const void *data;
   size_t data_bytes;
} vfa_texture_init;
typedef struct {
   vkr_renderer *r;
   size_t bytes;
   void *ret;
} vfa_texture_lend;
typedef struct {
   vkr_renderer *r;
   unsigned h;
   unsigned level;
   unsigned x;
   unsigned y;
   unsigned w;
   unsigned hgt;
   const void *data;
   size_t data_bytes;
} vfa_texture_update;
typedef struct {
   vkr_renderer *r;
   unsigned h;
   int mag;
   int min;
   int mip_linear;
   int wrap_s;
   int wrap_t;
   float max_lod;
   float anisotropy;
} vfa_texture_params;
typedef struct {
   vkr_renderer *r;
   unsigned unit;
   unsigned h;
} vfa_bind;
typedef struct {
   vkr_renderer *r;
   unsigned unit;
   unsigned h;
} vfa_bind_image;
typedef struct {
   vkr_renderer *r;
   unsigned ret;
} vfa_fbo_new;
typedef struct {
   vkr_renderer *r;
   unsigned h;
} vfa_fbo_delete;
typedef struct {
   vkr_renderer *r;
   int read;
   int draw;
   unsigned h;
} vfa_fbo_bind;
typedef struct {
   vkr_renderer *r;
   unsigned fbo;
   unsigned tex;
} vfa_fbo_color;
typedef struct {
   vkr_renderer *r;
   unsigned fbo;
   unsigned tex;
} vfa_fbo_depth;
typedef struct {
   vkr_renderer *r;
   unsigned read;
   unsigned draw;
   int sx0;
   int sy0;
   int sx1;
   int sy1;
   int dx0;
   int dy0;
   int dx1;
   int dy1;
   int color;
   int depth;
   int linear;
   int ret;
} vfa_blit;
typedef struct {
   vkr_renderer *r;
   size_t bytes;
   vkr_readback *ret;
} vfa_readback_new;
typedef struct {
   vkr_renderer *r;
   vkr_readback *rb;
} vfa_readback_delete;
typedef struct {
   vkr_renderer *r;
   vkr_readback *rb;
   int x;
   int y;
   unsigned w;
   unsigned hgt;
   int depth;
} vfa_readback_fbo;
typedef struct {
   vkr_renderer *r;
   vkr_readback *rb;
   unsigned tex;
   int x;
   int y;
   unsigned w;
   unsigned hgt;
} vfa_readback_tex;
typedef struct {
   vkr_renderer *r;
   vkr_readback *rb;
   int wait;
   int ret;
} vfa_readback_ready;
typedef struct {
   vkr_readback *rb;
   const void *ret;
} vfa_readback_data;
typedef struct {
   vkr_renderer *r;
   const vkr_combiner_desc *desc;
   int rect;
   vkr_program *ret;
} vfa_combiner_new;
typedef struct {
   vkr_renderer *r;
   int vs_kind;
   int fs_kind;
   vkr_program *ret;
} vfa_special_new;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
} vfa_program_delete;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
} vfa_use;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   const CombinerValues *v;
} vfa_values;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   float a;
   float b;
   float c;
   float d;
} vfa_special_params;
typedef struct {
   vkr_renderer *r;
   const vkr_client_desc *desc;
   vkr_program *ret;
} vfa_client_new;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
} vfa_client_prewarm;
typedef struct { vkr_renderer * r; } vfa_client_prewarm_wait;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   int ret;
} vfa_client_prewarm_ahead;
typedef struct { vkr_renderer * r; } vfa_client_prewarm_ahead_wait_for_test;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   const int *ops;
   int flags;
   const float *special;
} vfa_client_push;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   const void *v;
   size_t bytes;
} vfa_values_raw;
typedef struct {
   vkr_renderer *r;
   unsigned count;
   vkr_tri_vertex *ret;
} vfa_tri_reserve;
typedef struct {
   vkr_renderer *r;
   unsigned count;
   vkr_rect_vertex *ret;
} vfa_rect_reserve;
typedef struct {
   vkr_renderer *r;
   unsigned count;
   uint16_t *ret;
} vfa_index_reserve;
typedef struct {
   vkr_renderer *r;
   size_t bytes;
   void *ret;
} vfa_vertex_reserve;
typedef struct {
   vkr_renderer *r;
   size_t bytes;
   void *ret;
} vfa_vertex_open;
typedef struct {
   vkr_renderer *r;
   size_t used;
} vfa_vertex_close;
typedef struct {
   vkr_renderer *r;
   int topology;
   unsigned vertices;
   unsigned indices;
} vfa_draw_tris;
typedef struct {
   vkr_renderer *r;
   int topology;
   unsigned vertices;
} vfa_draw_rects;
typedef struct {
   vkr_renderer *r;
   unsigned vertices;
   float width;
} vfa_draw_line;
typedef struct {
   vkr_renderer *r;
   int an;
} vfa_vf_set_modus;
typedef struct {
   vkr_renderer *r;
   unsigned long ret;
} vfa_vf_ring_bytes;
typedef struct {
   vkr_renderer *r;
   unsigned long ret;
} vfa_vf_ubo_align;
typedef struct {
   vkr_renderer *r;
   void *ret;
} vfa_vf_frame_begin;
typedef struct { vkr_renderer * r; } vfa_vf_umlauf;
typedef struct {
   vkr_renderer *r;
   unsigned long off;
} vfa_vf_vb;
typedef struct {
   vkr_renderer *r;
   unsigned long off;
} vfa_vf_ib;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   unsigned long off;
   const void *src;
} vfa_vf_values_at;
void vkr_vf_values_atq(vkr_renderer *r, vkr_program *p, unsigned long off, const void *src);   /* vk_renderer.c */
typedef struct {
   vkr_renderer *r;
   unsigned long off;
} vfa_vf_values_off;
typedef struct {
   vkr_renderer *r;
   vkr_program *p;
   unsigned long off;
   int has;
} vfa_vf_use_at;
_Static_assert(1, "");
_Static_assert(sizeof(vfa_create_lent) <= VF_ARGBYTES, "vfa_create_lent too big");
_Static_assert(sizeof(vfa_destroy) <= VF_ARGBYTES, "vfa_destroy too big");
_Static_assert(sizeof(vfa_destroy_taking_cache) <= VF_ARGBYTES, "vfa_destroy_taking_cache too big");
_Static_assert(sizeof(vfa_get_caps) <= VF_ARGBYTES, "vfa_get_caps too big");
_Static_assert(sizeof(vfa_set_window) <= VF_ARGBYTES, "vfa_set_window too big");
_Static_assert(sizeof(vfa_window_discard) <= VF_ARGBYTES, "vfa_window_discard too big");
_Static_assert(sizeof(vfa_present) <= VF_ARGBYTES, "vfa_present too big");
_Static_assert(sizeof(vfa_presented_size) <= VF_ARGBYTES, "vfa_presented_size too big");
_Static_assert(sizeof(vfa_upscaler_init) <= VF_ARGBYTES, "vfa_upscaler_init too big");
_Static_assert(sizeof(vfa_present_upscaled) <= VF_ARGBYTES, "vfa_present_upscaled too big");
_Static_assert(sizeof(vfa_present_nach) <= VF_ARGBYTES, "vfa_present_nach too big");
_Static_assert(sizeof(vfa_present_dupe) <= VF_ARGBYTES, "vfa_present_dupe too big");
_Static_assert(sizeof(vfa_jitter) <= VF_ARGBYTES, "vfa_jitter too big");
_Static_assert(sizeof(vfa_get_viewport) <= VF_ARGBYTES, "vfa_get_viewport too big");
_Static_assert(sizeof(vfa_draw_fbo) <= VF_ARGBYTES, "vfa_draw_fbo too big");
_Static_assert(sizeof(vfa_draw_state) <= VF_ARGBYTES, "vfa_draw_state too big");
_Static_assert(sizeof(vfa_enable) <= VF_ARGBYTES, "vfa_enable too big");
_Static_assert(sizeof(vfa_is_enabled) <= VF_ARGBYTES, "vfa_is_enabled too big");
_Static_assert(sizeof(vfa_set_clamp) <= VF_ARGBYTES, "vfa_set_clamp too big");
_Static_assert(sizeof(vfa_cull) <= VF_ARGBYTES, "vfa_cull too big");
_Static_assert(sizeof(vfa_depth_write) <= VF_ARGBYTES, "vfa_depth_write too big");
_Static_assert(sizeof(vfa_depth_compare) <= VF_ARGBYTES, "vfa_depth_compare too big");
_Static_assert(sizeof(vfa_viewport) <= VF_ARGBYTES, "vfa_viewport too big");
_Static_assert(sizeof(vfa_scissor) <= VF_ARGBYTES, "vfa_scissor too big");
_Static_assert(sizeof(vfa_blend) <= VF_ARGBYTES, "vfa_blend too big");
_Static_assert(sizeof(vfa_blend_color) <= VF_ARGBYTES, "vfa_blend_color too big");
_Static_assert(sizeof(vfa_polygon_offset) <= VF_ARGBYTES, "vfa_polygon_offset too big");
_Static_assert(sizeof(vfa_clear_color) <= VF_ARGBYTES, "vfa_clear_color too big");
_Static_assert(sizeof(vfa_clear_depth) <= VF_ARGBYTES, "vfa_clear_depth too big");
_Static_assert(sizeof(vfa_clear_masked) <= VF_ARGBYTES, "vfa_clear_masked too big");
_Static_assert(sizeof(vfa_color_mask) <= VF_ARGBYTES, "vfa_color_mask too big");
_Static_assert(sizeof(vfa_texture_new) <= VF_ARGBYTES, "vfa_texture_new too big");
_Static_assert(sizeof(vfa_texture_delete) <= VF_ARGBYTES, "vfa_texture_delete too big");
_Static_assert(sizeof(vfa_texture_init) <= VF_ARGBYTES, "vfa_texture_init too big");
_Static_assert(sizeof(vfa_texture_lend) <= VF_ARGBYTES, "vfa_texture_lend too big");
_Static_assert(sizeof(vfa_texture_update) <= VF_ARGBYTES, "vfa_texture_update too big");
_Static_assert(sizeof(vfa_texture_params) <= VF_ARGBYTES, "vfa_texture_params too big");
_Static_assert(sizeof(vfa_bind) <= VF_ARGBYTES, "vfa_bind too big");
_Static_assert(sizeof(vfa_bind_image) <= VF_ARGBYTES, "vfa_bind_image too big");
_Static_assert(sizeof(vfa_fbo_new) <= VF_ARGBYTES, "vfa_fbo_new too big");
_Static_assert(sizeof(vfa_fbo_delete) <= VF_ARGBYTES, "vfa_fbo_delete too big");
_Static_assert(sizeof(vfa_fbo_bind) <= VF_ARGBYTES, "vfa_fbo_bind too big");
_Static_assert(sizeof(vfa_fbo_color) <= VF_ARGBYTES, "vfa_fbo_color too big");
_Static_assert(sizeof(vfa_fbo_depth) <= VF_ARGBYTES, "vfa_fbo_depth too big");
_Static_assert(sizeof(vfa_blit) <= VF_ARGBYTES, "vfa_blit too big");
_Static_assert(sizeof(vfa_readback_new) <= VF_ARGBYTES, "vfa_readback_new too big");
_Static_assert(sizeof(vfa_readback_delete) <= VF_ARGBYTES, "vfa_readback_delete too big");
_Static_assert(sizeof(vfa_readback_fbo) <= VF_ARGBYTES, "vfa_readback_fbo too big");
_Static_assert(sizeof(vfa_readback_tex) <= VF_ARGBYTES, "vfa_readback_tex too big");
_Static_assert(sizeof(vfa_readback_ready) <= VF_ARGBYTES, "vfa_readback_ready too big");
_Static_assert(sizeof(vfa_readback_data) <= VF_ARGBYTES, "vfa_readback_data too big");
_Static_assert(sizeof(vfa_combiner_new) <= VF_ARGBYTES, "vfa_combiner_new too big");
_Static_assert(sizeof(vfa_special_new) <= VF_ARGBYTES, "vfa_special_new too big");
_Static_assert(sizeof(vfa_program_delete) <= VF_ARGBYTES, "vfa_program_delete too big");
_Static_assert(sizeof(vfa_use) <= VF_ARGBYTES, "vfa_use too big");
_Static_assert(sizeof(vfa_values) <= VF_ARGBYTES, "vfa_values too big");
_Static_assert(sizeof(vfa_special_params) <= VF_ARGBYTES, "vfa_special_params too big");
_Static_assert(sizeof(vfa_client_new) <= VF_ARGBYTES, "vfa_client_new too big");
_Static_assert(sizeof(vfa_client_prewarm) <= VF_ARGBYTES, "vfa_client_prewarm too big");
_Static_assert(sizeof(vfa_client_prewarm_wait) <= VF_ARGBYTES, "vfa_client_prewarm_wait too big");
_Static_assert(sizeof(vfa_client_prewarm_ahead) <= VF_ARGBYTES, "vfa_client_prewarm_ahead too big");
_Static_assert(sizeof(vfa_client_prewarm_ahead_wait_for_test) <= VF_ARGBYTES,
               "vfa_client_prewarm_ahead_wait_for_test too big");
_Static_assert(sizeof(vfa_client_push) <= VF_ARGBYTES, "vfa_client_push too big");
_Static_assert(sizeof(vfa_values_raw) <= VF_ARGBYTES, "vfa_values_raw too big");
_Static_assert(sizeof(vfa_tri_reserve) <= VF_ARGBYTES, "vfa_tri_reserve too big");
_Static_assert(sizeof(vfa_rect_reserve) <= VF_ARGBYTES, "vfa_rect_reserve too big");
_Static_assert(sizeof(vfa_index_reserve) <= VF_ARGBYTES, "vfa_index_reserve too big");
_Static_assert(sizeof(vfa_vertex_reserve) <= VF_ARGBYTES, "vfa_vertex_reserve too big");
_Static_assert(sizeof(vfa_vertex_open) <= VF_ARGBYTES, "vfa_vertex_open too big");
_Static_assert(sizeof(vfa_vertex_close) <= VF_ARGBYTES, "vfa_vertex_close too big");
_Static_assert(sizeof(vfa_draw_tris) <= VF_ARGBYTES, "vfa_draw_tris too big");
_Static_assert(sizeof(vfa_draw_rects) <= VF_ARGBYTES, "vfa_draw_rects too big");
_Static_assert(sizeof(vfa_draw_line) <= VF_ARGBYTES, "vfa_draw_line too big");
_Static_assert(sizeof(vfa_vf_set_modus) <= VF_ARGBYTES, "vfa_vf_set_modus too big");
_Static_assert(sizeof(vfa_vf_ring_bytes) <= VF_ARGBYTES, "vfa_vf_ring_bytes too big");
_Static_assert(sizeof(vfa_vf_ubo_align) <= VF_ARGBYTES, "vfa_vf_ubo_align too big");
_Static_assert(sizeof(vfa_vf_frame_begin) <= VF_ARGBYTES, "vfa_vf_frame_begin too big");
_Static_assert(sizeof(vfa_vf_umlauf) <= VF_ARGBYTES, "vfa_vf_umlauf too big");
_Static_assert(sizeof(vfa_vf_vb) <= VF_ARGBYTES, "vfa_vf_vb too big");
_Static_assert(sizeof(vfa_vf_ib) <= VF_ARGBYTES, "vfa_vf_ib too big");
_Static_assert(sizeof(vfa_vf_values_at) <= VF_ARGBYTES, "vfa_vf_values_at too big");
_Static_assert(sizeof(vfa_vf_values_off) <= VF_ARGBYTES, "vfa_vf_values_off too big");
_Static_assert(sizeof(vfa_vf_use_at) <= VF_ARGBYTES, "vfa_vf_use_at too big");

static void vf_ausfuehren(vf_eintrag *e)
{
   switch (e->op) {
   case 0: {
      vfa_create_lent *x = (vfa_create_lent *)e->a;
      x->ret = vkri_create_lent(x->vk, x->cfg, x->cache, x->cache_size);
      break;
   }
   case 1: {
      vfa_destroy *x = (vfa_destroy *)e->a;
      (void)x;
      vkri_destroy(x->r);
      break;
   }
   case 2: {
      vfa_destroy_taking_cache *x = (vfa_destroy_taking_cache *)e->a;
      x->ret = vkri_destroy_taking_cache(x->r, x->size, x->changed);
      break;
   }
   case 3: {
      vfa_get_caps *x = (vfa_get_caps *)e->a;
      x->ret = vkri_get_caps(x->r);
      break;
   }
   case 4: {
      vfa_set_window *x = (vfa_set_window *)e->a;
      (void)x;
      vkri_set_window(x->r, x->w, x->h);
      break;
   }
   case 5: {
      vfa_window_discard *x = (vfa_window_discard *)e->a;
      (void)x;
      vkri_window_discard(x->r);
      break;
   }
   case 8: {
      vfa_present *x = (vfa_present *)e->a;
      (void)x;
      vkri_present(x->r);
      break;
   }
   case 9: {
      vfa_presented_size *x = (vfa_presented_size *)e->a;
      (void)x;
      vkri_presented_size(x->r, x->w, x->h);
      break;
   }
   case 10: {
      vfa_upscaler_init *x = (vfa_upscaler_init *)e->a;
      x->ret = vkri_upscaler_init(x->r);
      break;
   }
   case 11: {
      vfa_present_upscaled *x = (vfa_present_upscaled *)e->a;
      (void)x;
      vkri_present_upscaled(x->r, x->u);
      break;
   }
   case 12: {
      vfa_present_nach *x = (vfa_present_nach *)e->a;
      (void)x;
      vkri_present_nach(x->r);
      break;
   }
   case 13: {
      vfa_present_dupe *x = (vfa_present_dupe *)e->a;
      x->ret = vkri_present_dupe(x->r);
      break;
   }
   case 14: {
      vfa_jitter *x = (vfa_jitter *)e->a;
      (void)x;
      vkri_jitter(x->r, x->x, x->y);
      break;
   }
   case 15: {
      vfa_get_viewport *x = (vfa_get_viewport *)e->a;
      (void)x;
      vkri_get_viewport(x->r, x->xywh);
      break;
   }
   case 16: {
      vfa_draw_fbo *x = (vfa_draw_fbo *)e->a;
      x->ret = vkri_draw_fbo(x->r);
      break;
   }
   case 17: {
      vfa_draw_state *x = (vfa_draw_state *)e->a;
      x->ret = vkri_draw_state(x->r, x->cull);
      break;
   }
   case 18: {
      vfa_enable *x = (vfa_enable *)e->a;
      (void)x;
      vkri_enable(x->r, x->cap, x->on);
      break;
   }
   case 19: {
      vfa_is_enabled *x = (vfa_is_enabled *)e->a;
      x->ret = vkri_is_enabled(x->r, x->cap);
      break;
   }
   case 20: {
      vfa_set_clamp *x = (vfa_set_clamp *)e->a;
      (void)x;
      vkri_set_clamp(x->r, x->depth_clamp, x->clip);
      break;
   }
   case 21: {
      vfa_cull *x = (vfa_cull *)e->a;
      (void)x;
      vkri_cull(x->r, x->mode);
      break;
   }
   case 22: {
      vfa_depth_write *x = (vfa_depth_write *)e->a;
      (void)x;
      vkri_depth_write(x->r, x->on);
      break;
   }
   case 23: {
      vfa_depth_compare *x = (vfa_depth_compare *)e->a;
      (void)x;
      vkri_depth_compare(x->r, x->cmp);
      break;
   }
   case 24: {
      vfa_viewport *x = (vfa_viewport *)e->a;
      (void)x;
      vkri_viewport(x->r, x->x, x->y, x->w, x->h);
      break;
   }
   case 25: {
      vfa_scissor *x = (vfa_scissor *)e->a;
      (void)x;
      vkri_scissor(x->r, x->x, x->y, x->w, x->h);
      break;
   }
   case 26: {
      vfa_blend *x = (vfa_blend *)e->a;
      (void)x;
      vkri_blend(x->r, x->src, x->dst, x->src_a, x->dst_a);
      break;
   }
   case 27: {
      vfa_blend_color *x = (vfa_blend_color *)e->a;
      (void)x;
      vkri_blend_color(x->r, x->cr, x->g, x->b, x->a);
      break;
   }
   case 28: {
      vfa_polygon_offset *x = (vfa_polygon_offset *)e->a;
      (void)x;
      vkri_polygon_offset(x->r, x->factor, x->units);
      break;
   }
   case 29: {
      vfa_clear_color *x = (vfa_clear_color *)e->a;
      (void)x;
      vkri_clear_color(x->r, x->cr, x->g, x->b, x->a);
      break;
   }
   case 30: {
      vfa_clear_depth *x = (vfa_clear_depth *)e->a;
      (void)x;
      vkri_clear_depth(x->r);
      break;
   }
   case 31: {
      vfa_clear_masked *x = (vfa_clear_masked *)e->a;
      (void)x;
      vkri_clear_masked(x->r, x->rgba, x->depth, x->z);
      break;
   }
   case 32: {
      vfa_color_mask *x = (vfa_color_mask *)e->a;
      (void)x;
      vkri_color_mask(x->r, x->rgb, x->alpha);
      break;
   }
   case 33: {
      vfa_texture_new *x = (vfa_texture_new *)e->a;
      x->ret = vkri_texture_new(x->r);
      break;
   }
   case 34: {
      vfa_texture_delete *x = (vfa_texture_delete *)e->a;
      (void)x;
      vkri_texture_delete(x->r, x->h);
      break;
   }
   case 35: {
      vfa_texture_init *x = (vfa_texture_init *)e->a;
      (void)x;
      vkri_texture_init(x->r, x->h, x->fmt, x->samples, x->w, x->hgt, x->level, x->levels, x->data,
                        x->data_bytes);
      break;
   }
   case 36: {
      vfa_texture_lend *x = (vfa_texture_lend *)e->a;
      x->ret = vkri_texture_lend(x->r, x->bytes);
      break;
   }
   case 37: {
      vfa_texture_update *x = (vfa_texture_update *)e->a;
      (void)x;
      vkri_texture_update(x->r, x->h, x->level, x->x, x->y, x->w, x->hgt, x->data, x->data_bytes);
      break;
   }
   case 38: {
      vfa_texture_params *x = (vfa_texture_params *)e->a;
      (void)x;
      vkri_texture_params(x->r, x->h, x->mag, x->min, x->mip_linear, x->wrap_s, x->wrap_t, x->max_lod,
                          x->anisotropy);
      break;
   }
   case 39: {
      vfa_bind *x = (vfa_bind *)e->a;
      (void)x;
      vkri_bind(x->r, x->unit, x->h);
      break;
   }
   case 40: {
      vfa_bind_image *x = (vfa_bind_image *)e->a;
      (void)x;
      vkri_bind_image(x->r, x->unit, x->h);
      break;
   }
   case 41: {
      vfa_fbo_new *x = (vfa_fbo_new *)e->a;
      x->ret = vkri_fbo_new(x->r);
      break;
   }
   case 42: {
      vfa_fbo_delete *x = (vfa_fbo_delete *)e->a;
      (void)x;
      vkri_fbo_delete(x->r, x->h);
      break;
   }
   case 43: {
      vfa_fbo_bind *x = (vfa_fbo_bind *)e->a;
      (void)x;
      vkri_fbo_bind(x->r, x->read, x->draw, x->h);
      break;
   }
   case 44: {
      vfa_fbo_color *x = (vfa_fbo_color *)e->a;
      (void)x;
      vkri_fbo_color(x->r, x->fbo, x->tex);
      break;
   }
   case 45: {
      vfa_fbo_depth *x = (vfa_fbo_depth *)e->a;
      (void)x;
      vkri_fbo_depth(x->r, x->fbo, x->tex);
      break;
   }
   case 46: {
      vfa_blit *x = (vfa_blit *)e->a;
      x->ret = vkri_blit(x->r, x->read, x->draw, x->sx0, x->sy0, x->sx1, x->sy1, x->dx0, x->dy0, x->dx1,
                         x->dy1, x->color, x->depth, x->linear);
      break;
   }
   case 47: {
      vfa_readback_new *x = (vfa_readback_new *)e->a;
      x->ret = vkri_readback_new(x->r, x->bytes);
      break;
   }
   case 48: {
      vfa_readback_delete *x = (vfa_readback_delete *)e->a;
      (void)x;
      vkri_readback_delete(x->r, x->rb);
      break;
   }
   case 49: {
      vfa_readback_fbo *x = (vfa_readback_fbo *)e->a;
      (void)x;
      vkri_readback_fbo(x->r, x->rb, x->x, x->y, x->w, x->hgt, x->depth);
      break;
   }
   case 50: {
      vfa_readback_tex *x = (vfa_readback_tex *)e->a;
      (void)x;
      vkri_readback_tex(x->r, x->rb, x->tex, x->x, x->y, x->w, x->hgt);
      break;
   }
   case 51: {
      vfa_readback_ready *x = (vfa_readback_ready *)e->a;
      x->ret = vkri_readback_ready(x->r, x->rb, x->wait);
      break;
   }
   case 52: {
      vfa_readback_data *x = (vfa_readback_data *)e->a;
      x->ret = vkri_readback_data(x->rb);
      break;
   }
   case 53: {
      vfa_combiner_new *x = (vfa_combiner_new *)e->a;
      x->ret = vkri_combiner_new(x->r, x->desc, x->rect);
      break;
   }
   case 54: {
      vfa_special_new *x = (vfa_special_new *)e->a;
      x->ret = vkri_special_new(x->r, x->vs_kind, x->fs_kind);
      break;
   }
   case 55: {
      vfa_program_delete *x = (vfa_program_delete *)e->a;
      (void)x;
      vkri_program_delete(x->r, x->p);
      break;
   }
   case 56: {
      vfa_use *x = (vfa_use *)e->a;
      (void)x;
      vkri_use(x->r, x->p);
      break;
   }
   case 57: {
      vfa_values *x = (vfa_values *)e->a;
      (void)x;
      vkri_values(x->r, x->p, x->v);
      break;
   }
   case 58: {
      vfa_special_params *x = (vfa_special_params *)e->a;
      (void)x;
      vkri_special_params(x->r, x->p, x->a, x->b, x->c, x->d);
      break;
   }
   case 59: {
      vfa_client_new *x = (vfa_client_new *)e->a;
      x->ret = vkri_client_new(x->r, x->desc);
      break;
   }
   case 60: {
      vfa_client_prewarm *x = (vfa_client_prewarm *)e->a;
      (void)x;
      vkri_client_prewarm(x->r, x->p);
      break;
   }
   case 61: {
      vfa_client_prewarm_wait *x = (vfa_client_prewarm_wait *)e->a;
      (void)x;
      vkri_client_prewarm_wait(x->r);
      break;
   }
   case 62: {
      vfa_client_prewarm_ahead *x = (vfa_client_prewarm_ahead *)e->a;
      x->ret = vkri_client_prewarm_ahead(x->r, x->p);
      break;
   }
   case 63: {
      vfa_client_prewarm_ahead_wait_for_test *x = (vfa_client_prewarm_ahead_wait_for_test *)e->a;
      (void)x;
      vkri_client_prewarm_ahead_wait_for_test(x->r);
      break;
   }
   case 64: {
      vfa_client_push *x = (vfa_client_push *)e->a;
      (void)x;
      vkri_client_push(x->r, x->p, x->ops, x->flags, x->special);
      break;
   }
   case 65: {
      vfa_values_raw *x = (vfa_values_raw *)e->a;
      (void)x;
      vkri_values_raw(x->r, x->p, x->v, x->bytes);
      break;
   }
   case 66: {
      vfa_tri_reserve *x = (vfa_tri_reserve *)e->a;
      x->ret = vkri_tri_reserve(x->r, x->count);
      break;
   }
   case 67: {
      vfa_rect_reserve *x = (vfa_rect_reserve *)e->a;
      x->ret = vkri_rect_reserve(x->r, x->count);
      break;
   }
   case 68: {
      vfa_index_reserve *x = (vfa_index_reserve *)e->a;
      x->ret = vkri_index_reserve(x->r, x->count);
      break;
   }
   case 69: {
      vfa_vertex_reserve *x = (vfa_vertex_reserve *)e->a;
      x->ret = vkri_vertex_reserve(x->r, x->bytes);
      break;
   }
   case 70: {
      vfa_vertex_open *x = (vfa_vertex_open *)e->a;
      x->ret = vkri_vertex_open(x->r, x->bytes);
      break;
   }
   case 71: {
      vfa_vertex_close *x = (vfa_vertex_close *)e->a;
      (void)x;
      vkri_vertex_close(x->r, x->used);
      break;
   }
   case 72: {
      vfa_draw_tris *x = (vfa_draw_tris *)e->a;
      (void)x;
      vkri_draw_tris(x->r, x->topology, x->vertices, x->indices);
      break;
   }
   case 73: {
      vfa_draw_rects *x = (vfa_draw_rects *)e->a;
      (void)x;
      vkri_draw_rects(x->r, x->topology, x->vertices);
      break;
   }
   case 74: {
      vfa_draw_line *x = (vfa_draw_line *)e->a;
      (void)x;
      vkri_draw_line(x->r, x->vertices, x->width);
      break;
   }
   case 75: {
      vfa_vf_set_modus *x = (vfa_vf_set_modus *)e->a;
      (void)x;
      vkri_vf_set_modus(x->r, x->an);
      break;
   }
   case 76: {
      vfa_vf_ring_bytes *x = (vfa_vf_ring_bytes *)e->a;
      x->ret = vkri_vf_ring_bytes(x->r);
      break;
   }
   case 77: {
      vfa_vf_ubo_align *x = (vfa_vf_ubo_align *)e->a;
      x->ret = vkri_vf_ubo_align(x->r);
      break;
   }
   case 78: {
      vfa_vf_frame_begin *x = (vfa_vf_frame_begin *)e->a;
      x->ret = vkri_vf_frame_begin(x->r);
      break;
   }
   case 79: {
      vfa_vf_umlauf *x = (vfa_vf_umlauf *)e->a;
      (void)x;
      vkri_vf_umlauf(x->r);
      break;
   }
   case 80: {
      vfa_vf_vb *x = (vfa_vf_vb *)e->a;
      (void)x;
      vkri_vf_vb(x->r, x->off);
      break;
   }
   case 81: {
      vfa_vf_ib *x = (vfa_vf_ib *)e->a;
      (void)x;
      vkri_vf_ib(x->r, x->off);
      break;
   }
   case 82: {
      vfa_vf_values_at *x = (vfa_vf_values_at *)e->a;
      (void)x;
      vkr_vf_values_atq(x->r, x->p, x->off, x->src);
      break;
   }
   case 83: {
      vfa_vf_values_off *x = (vfa_vf_values_off *)e->a;
      (void)x;
      vkri_vf_values_off(x->r, x->off);
      break;
   }
   case 84: {
      vfa_vf_use_at *x = (vfa_vf_use_at *)e->a;
      (void)x;
      vkri_vf_use_at(x->r, x->p, x->off, x->has);
      break;
   }
   case 88: {
      vfa_tiefe_tex *x = (vfa_tiefe_tex *)e->a;
      vkri_tiefe_tex(x->r, x->t, x->x, x->y, x->b, x->l);
      break;
   }
   case 90: {
      vfa_lesebereit *x = (vfa_lesebereit *)e->a;
      vkri_lesebereit(x->r, x->h);
      break;
   }
   case 89: {
      vfa_tv_new_at *x = (vfa_tv_new_at *)e->a;
      vkri_tv_new_at(x->r, x->h);
      break;
   }
   default: abort();
   }
}


/* Only one thread may write to the ring, so present_nach is only a flag. The worker submits the
 * open frame between two entries. If the next frame has already started, vs_offen is 0 and nothing
 * happens. */
static atomic_uint vf_nach_bitte; static vkr_renderer *vf_nach_r;
void vkr_nach_bitte(vkr_renderer *r)
{
   if (vf_an != 1) return;
   vf_nach_r = r; atomic_store(&vf_nach_bitte, 1);
   if (atomic_exchange(&vf_schlaf, 0)) vf_wecke(&vf_w);
}
static void *vf_lauf(void *arg)
{
   (void)arg;
   unsigned r = atomic_load_explicit(&vf_r, memory_order_relaxed), pub = r;   /* only the worker writes vf_r */
   for (;;) {
      unsigned w = atomic_load_explicit(&vf_w, memory_order_acquire);
      if (atomic_load_explicit(&vf_nach_bitte, memory_order_relaxed) && atomic_exchange(&vf_nach_bitte, 0)) {
         vkri_present_nach(vf_nach_r);
      }
      if (r != w) {
         vf_eintrag *e = &vf_ring[r % VF_N];
         int sy = (int)e->sync;
         if (e->op == 0xffffffffu) {
            atomic_store(&vf_r, r + 1);
            vf_wecke(&vf_r);
            return NULL;
         }
         vf_ausfuehren(e);
         r++;
         /* The main thread always waits for its own sync entry, so publish and wake it only there.
          * Worker: store vf_r, load hf_wartet. Main thread: store hf_wartet, load vf_r (both
          * seq_cst). */
         if (sy || (r & 15u) == 0 || r == w) {
            atomic_store(&vf_r, r); pub = r;   /* the read pointer is the only signal */
            if (atomic_load(&vf_hf_wartet) && sy) { vf_wecke(&vf_r); }
         }
         continue;
      }
      if (pub != r) {
         atomic_store(&vf_r, r);
         pub = r;
         if (atomic_load(&vf_hf_wartet)) {
            vf_wecke(&vf_r);
         }
      }
      {
         int i;
         for (i = 0; i < 4000 && atomic_load_explicit(&vf_w, memory_order_relaxed) == r; i++)
            __asm__ volatile("yield");
         vf_dreh[0]++;
         vf_dreh[2] += (unsigned)i;
      }
      if (atomic_load_explicit(&vf_w, memory_order_acquire) != r) { vf_dreh[1]++; continue; }
      atomic_store(&vf_schlaf, 1); vf_dreh[3]++;
      /* 2 ms at most */
      if (atomic_load(&vf_w) == r) syscall(SYS_futex, (uint32_t *)&vf_w, FUTEX_WAIT_PRIVATE, r, &vf_2ms, NULL, 0);
      atomic_store(&vf_schlaf, 0);
   }
}

/* Pending draw_rects (GL thread only). A rectangle is added if it directly follows in the ring and
 * there was no other entry in between. Sent before any other entry. */
#define RBF_MAX (6u * 256u)
/* n* is set by the reserve and becomes valid with the draw */
static int rbf_halt, rbf_contig;
static vfa_draw_rects rbf_a;
static unsigned long rbf_end, rbf_cur, rbf_nend;
static uint32_t rbf_gen, rbf_ngen;
static void vf_senden_roh(uint32_t op, const void *args, size_t n, int sync, void *ret_args);
static void rbf_abgeben(void)
{
   rbf_halt = 0;
   vf_senden_roh(73, &rbf_a, sizeof rbf_a, 0, NULL);
}
static void vf_senden(uint32_t op, const void *args, size_t n, int sync, void *ret_args)
{
   if (rbf_halt) rbf_abgeben();
   vf_senden_roh(op, args, n, sync, ret_args);
}
/* add an entry, sync = wait until it was executed */
static void vf_senden_roh(uint32_t op, const void *args, size_t n, int sync, void *ret_args)
{
   unsigned w = atomic_load_explicit(&vf_w, memory_order_relaxed);
   vf_eintrag *e;
   if (w - vf_r_hf >= VF_N - 64u) vf_r_hf = atomic_load_explicit(&vf_r, memory_order_acquire);
   if (w - vf_r_hf >= VF_N) {
      while (w - atomic_load_explicit(&vf_r, memory_order_acquire) >= VF_N) {
         if (atomic_exchange(&vf_schlaf, 0))
            vf_wecke(&vf_w);
         sched_yield();
      }
   }
   e = &vf_ring[w % VF_N];
   e->op = op; e->sync = (uint32_t)sync;
   memcpy(e->a, args, n);
   atomic_store(&vf_w, w + 1);
   /* last known value */
   if (sync || (w + 1) - vf_r_hf >= 32u) {
      if (atomic_load(&vf_schlaf) && atomic_exchange(&vf_schlaf, 0)) { vf_wecke(&vf_w); }
   }
   if (sync) {
      unsigned ziel = w + 1, i;
      for (i = 0; ; i++) {   /* wait until the worker is past this entry */
         unsigned rr = atomic_load(&vf_r);
         if (rr - ziel <= 0x80000000u) break;
         if (i < 2000) { continue; }
         atomic_store(&vf_hf_wartet, 1);
         rr = atomic_load(&vf_r);
         if (rr - ziel <= 0x80000000u) { atomic_store(&vf_hf_wartet, 0); break; }
         if (atomic_exchange(&vf_schlaf, 0)) vf_wecke(&vf_w);   /* wake the worker, just to be safe */
         syscall(SYS_futex, (uint32_t *)&vf_r, FUTEX_WAIT_PRIVATE, rr, &vf_2ms, NULL, 0);
         atomic_store(&vf_hf_wartet, 0);
      }
      if (ret_args) memcpy(ret_args, e->a, n);
   }
}

static int sch2_tp_an, sch2_vp_ok;
static const void *sch2_r;
static void sch2_reset(void); /* declared early */
static const void *sch_r;   /* defined below */
static void vf_start(vkr_renderer *r)
{
   vf_an = 1;
   sch2_r = NULL; if (sch2_tp_an >= 0) sch2_reset();
   sch_r = NULL;   /* forget the known state */
   if (!vf_an || !r) return;
   vf_ring = (vf_eintrag *)calloc(VF_N, sizeof(vf_eintrag));
   atomic_store(&vf_nach_bitte, 0);
   atomic_store(&vf_w, 0);
   atomic_store(&vf_r, 0);
   atomic_store(&vf_fertig, 0);
   atomic_store(&vf_schlaf, 0);
   atomic_store(&vf_hf_wartet, 0);
   vf_r_hf = 0;   /* before the worker starts, it reads vf_buendel */
   hf_open = 0;   /* new renderer, the old ring pointer is invalid */
   vf_r_r = r;
   { /* take over the free list before the worker starts, no sync needed. Only from level 4 on (asynchronous
        delete). */
      tv_an = 0; pow2_tv_an = 0;
      if (vf_ring) {
         tv_max = vkri_tv_max();
         free(tv_st); free(tv_live);
         tv_st = (uint32_t *)malloc(tv_max * sizeof(uint32_t)); tv_live = (unsigned char *)malloc(tv_max);
         if (tv_st && tv_live) {
            tv_n = vkri_tv_kopie(r, tv_st, tv_live);
            tv_an = 1;
            pow2_tv_an = 1;
         }
      }
   }
   if (!vf_ring || pthread_create(&vf_faden, NULL, vf_lauf, NULL) != 0) {
      if (tv_an && vf_ring)
         vkri_tv_zurueck(r, tv_st, tv_n);
      tv_an = 0;
      pow2_tv_an = 0;
      vf_an = 0;
      return;
   }
   pthread_setname_np(vf_faden, "vkfaden");
   vkr_vf_set_modus(r, 1);
   hf_half = vkr_vf_ring_bytes(r) / 2;
   hf_ubo = vkr_vf_ubo_align(r);
   if (hf_ubo < 16) hf_ubo = 16;
}

static void vf_stopp(void)
{
   uint32_t dummy = 0;
   if (vf_an != 1) return;
   vf_senden(0xffffffffu, &dummy, sizeof dummy, 1, NULL);
   pthread_join(vf_faden, NULL);
   /* give the list back to the renderer after the join */
   if (tv_an) {
      vkri_tv_zurueck(vf_r_r, tv_st, tv_n);
      tv_an = 0;
      pow2_tv_an = 0;
   }
   free(vf_ring);
   vf_ring = NULL;
   vf_an = 0;
   sch2_r = NULL; if (sch2_tp_an >= 0) sch2_reset();
   sch_r = NULL;   /* forget the known state */
}


/* reserve space in the ring from the main thread */
static vkr_tri_vertex *hf_tri_reserve(vkr_renderer *r, unsigned count);
static vkr_rect_vertex *hf_rect_reserve(vkr_renderer *r, unsigned count);
static uint16_t *hf_index_reserve(vkr_renderer *r, unsigned count);
static void *hf_texture_lend(vkr_renderer *r, size_t bytes);
static void hf_values(vkr_renderer *r, vkr_program *p, const CombinerValues *v);
static void hf_use(vkr_renderer *r, vkr_program *p);
static void ug_weg(void);
static const void *hf_ringkopie(vkr_renderer *r, const void *data, size_t bytes);

vkr_renderer *vkr_create_lent(const struct retro_hw_render_interface_vulkan *vk, const vkr_shader_config *cfg,
                              const void *cache, size_t cache_size)
{
   vkr_renderer *r = vkri_create_lent(vk, cfg, cache, cache_size);
   vf_start(r);
   return r;
}

void vkr_destroy(vkr_renderer *r)
{
   vf_stopp();
   vkri_destroy(r);
}

void * vkr_destroy_taking_cache(vkr_renderer *r, size_t *size, int *changed)
{
   vf_stopp();
   return vkri_destroy_taking_cache(r, size, changed);
}

const vkr_caps * vkr_get_caps(const vkr_renderer *r)
{
   return vkri_get_caps(r);
}

void vkr_set_window(vkr_renderer *r, unsigned w, unsigned h)
{
   if (vf_an != 1) { vkri_set_window(r, w, h); return; }
   sch2_vp_ok = 0;
   {
      vfa_set_window vf__a;
      vf__a.r = r;
      vf__a.w = w;
      vf__a.h = h;
      vf_senden(4, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_window_discard(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_window_discard(r); return; }
   { vfa_window_discard vf__a; vf__a.r = r;
     vf_senden(5, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_present(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_present(r); return; }
   { vfa_present vf__a; vf__a.r = r;
     vf_senden(8, &vf__a, sizeof vf__a, 1, NULL);
   }
   hf_open = 0;
}

void vkr_presented_size(const vkr_renderer *r, unsigned *w, unsigned *h)
{
   if (vf_an != 1) { vkri_presented_size(r, w, h); return; }
   {
      vfa_presented_size vf__a;
      vf__a.r = (void *)r;
      vf__a.w = w;
      vf__a.h = h;
      vf_senden(9, &vf__a, sizeof vf__a, 1, NULL);
   }
}

int vkr_upscaler_init(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_upscaler_init(r);
   { vfa_upscaler_init vf__a; vf__a.r = r;
     vf_senden(10, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

void vkr_present_upscaled(vkr_renderer *r, const vkr_upscaler_frame *u)
{
   if (vf_an != 1) { vkri_present_upscaled(r, u); return; }
   {
      vfa_present_upscaled vf__a;
      vf__a.r = r;
      vf__a.u = (void *)u;
      vf_senden(11, &vf__a, sizeof vf__a, 1, NULL);
   }
   hf_open = 0;
}

void vkr_present_nach(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_present_nach(r); return; }
   { vfa_present_nach vf__a; vf__a.r = r;
     vf_senden(12, &vf__a, sizeof vf__a, 0, NULL);
   }
}

int vkr_present_dupe(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_present_dupe(r);
   { vfa_present_dupe vf__a; vf__a.r = r;
     vf_senden(13, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

/* vkr_enable and vkr_jitter only set a value in the renderer, so don't queue them if it hasn't
 * changed. Reset with a new renderer. */
static int sch_en[5] = { -1, -1, -1, -1, -1 }, sch_jok;
static float sch_jx, sch_jy;
static const void *sch_r;
static int schatten(const void *r)
{
   if (r != sch_r) {
      int i;
      sch_r = r;
      for (i = 0; i < 5; i++)
         sch_en[i] = -1;
      sch_jok = 0;
   }
   return 1;
}

/* Same for texture_params, bind and viewport. Reset by texture_new, texture_delete, set_window and
 * a new renderer. */
#define SCH2_MAXH 8192u
#define SCH2_UNITS 32u
typedef struct {
   int ok, mag, min, mip, ws, wt;
   float lod, an;
} sch2_tp_t;
static sch2_tp_t *sch2_tp;
static int sch2_tp_an = -1, sch2_bind_an = -1, sch2_vp_an = -1, sch2_vp_ok, sch2_vp[4];
static int sch2_bound[SCH2_UNITS];
static const void *sch2_r;
static void sch2_reset(void)
{
   unsigned u;
   if (sch2_tp) memset(sch2_tp, 0, SCH2_MAXH * sizeof *sch2_tp);
   for (u = 0; u < SCH2_UNITS; u++) sch2_bound[u] = -1;
   sch2_vp_ok = 0;
}
static int sch2_init(const void *r)
{
   if (sch2_tp_an < 0) {
      int tpg = 1;
      sch2_tp_an = tpg ? 1 : 0;
      sch2_bind_an = 1;
      sch2_vp_an = 1;
      if (sch2_tp_an) { sch2_tp = calloc(SCH2_MAXH, sizeof *sch2_tp); if (!sch2_tp) sch2_tp_an = 0; }
      sch2_reset();
   }
   if (r != sch2_r) { sch2_r = r; sch2_reset(); }
   return sch2_tp_an | sch2_bind_an | sch2_vp_an;
}
static void sch2_tex_weg(unsigned h)   /* the state of this handle is unknown, the renderer unbinds it from all units */
{
   unsigned u;
   if (sch2_tp && h < SCH2_MAXH) sch2_tp[h].ok = 0;
   for (u = 0; u < SCH2_UNITS; u++) if (sch2_bound[u] == (int)h) sch2_bound[u] = -1;
}

void vkr_jitter(vkr_renderer *r, float x, float y)
{
   if (vf_an != 1) { vkri_jitter(r, x, y); return; }
   if (schatten(r)) {
      if (sch_jok && sch_jx == x && sch_jy == y) { return; }
      sch_jok = 1;
      sch_jx = x;
      sch_jy = y;
   }
   {
      vfa_jitter vf__a;
      vf__a.r = r;
      vf__a.x = x;
      vf__a.y = y;
      vf_senden(14, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_get_viewport(const vkr_renderer *r, float *xywh)
{
   if (vf_an != 1) { vkri_get_viewport(r, xywh); return; }
   {
      vfa_get_viewport vf__a;
      vf__a.r = (void *)r;
      vf__a.xywh = xywh;
      vf_senden(15, &vf__a, sizeof vf__a, 1, NULL);
   }
}

unsigned vkr_draw_fbo(const vkr_renderer *r)
{
   if (vf_an != 1) return vkri_draw_fbo(r);
   { vfa_draw_fbo vf__a; vf__a.r = (void *)r;
     vf_senden(16, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

unsigned vkr_draw_state(const vkr_renderer *r, int *cull)
{
   if (vf_an != 1) return vkri_draw_state(r, cull);
   {
      vfa_draw_state vf__a;
      vf__a.r = (void *)r;
      vf__a.cull = cull;
      vf_senden(17, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_enable(vkr_renderer *r, int cap, int on)
{
   if (vf_an != 1) { vkri_enable(r, cap, on); return; }
   if (schatten(r) && cap >= 0 && cap < 5) {
      if (sch_en[cap] == on) { return; }
      sch_en[cap] = on;
   }
   {
      vfa_enable vf__a;
      vf__a.r = r;
      vf__a.cap = cap;
      vf__a.on = on;
      vf_senden(18, &vf__a, sizeof vf__a, 0, NULL);
   }
}

int vkr_is_enabled(const vkr_renderer *r, int cap)
{
   if (vf_an != 1) return vkri_is_enabled(r, cap);
   {
      vfa_is_enabled vf__a;
      vf__a.r = (void *)r;
      vf__a.cap = cap;
      vf_senden(19, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_set_clamp(vkr_renderer *r, int depth_clamp, int clip)
{
   if (vf_an != 1) { vkri_set_clamp(r, depth_clamp, clip); return; }
   {
      vfa_set_clamp vf__a;
      vf__a.r = r;
      vf__a.depth_clamp = depth_clamp;
      vf__a.clip = clip;
      vf_senden(20, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_cull(vkr_renderer *r, int mode)
{
   if (vf_an != 1) { vkri_cull(r, mode); return; }
   {
      vfa_cull vf__a;
      vf__a.r = r;
      vf__a.mode = mode;
      vf_senden(21, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_depth_write(vkr_renderer *r, int on)
{
   if (vf_an != 1) { vkri_depth_write(r, on); return; }
   {
      vfa_depth_write vf__a;
      vf__a.r = r;
      vf__a.on = on;
      vf_senden(22, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_depth_compare(vkr_renderer *r, int cmp)
{
   if (vf_an != 1) { vkri_depth_compare(r, cmp); return; }
   {
      vfa_depth_compare vf__a;
      vf__a.r = r;
      vf__a.cmp = cmp;
      vf_senden(23, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_viewport(vkr_renderer *r, int x, int y, int w, int h)
{
   if (vf_an != 1) { vkri_viewport(r, x, y, w, h); return; }
   if (sch2_init(r) && sch2_vp_an) {
      if (sch2_vp_ok && sch2_vp[0] == x && sch2_vp[1] == y && sch2_vp[2] == w && sch2_vp[3] == h) { return; }
      sch2_vp_ok = 1;
      sch2_vp[0] = x;
      sch2_vp[1] = y;
      sch2_vp[2] = w;
      sch2_vp[3] = h;
   }
   {
      vfa_viewport vf__a;
      vf__a.r = r;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.w = w;
      vf__a.h = h;
      vf_senden(24, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_scissor(vkr_renderer *r, int x, int y, int w, int h)
{
   if (vf_an != 1) { vkri_scissor(r, x, y, w, h); return; }
   {
      vfa_scissor vf__a;
      vf__a.r = r;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.w = w;
      vf__a.h = h;
      vf_senden(25, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_blend(vkr_renderer *r, int src, int dst, int src_a, int dst_a)
{
   if (vf_an != 1) { vkri_blend(r, src, dst, src_a, dst_a); return; }
   {
      vfa_blend vf__a;
      vf__a.r = r;
      vf__a.src = src;
      vf__a.dst = dst;
      vf__a.src_a = src_a;
      vf__a.dst_a = dst_a;
      vf_senden(26, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_blend_color(vkr_renderer *r, float cr, float g, float b, float a)
{
   if (vf_an != 1) { vkri_blend_color(r, cr, g, b, a); return; }
   {
      vfa_blend_color vf__a;
      vf__a.r = r;
      vf__a.cr = cr;
      vf__a.g = g;
      vf__a.b = b;
      vf__a.a = a;
      vf_senden(27, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_polygon_offset(vkr_renderer *r, float factor, float units)
{
   if (vf_an != 1) { vkri_polygon_offset(r, factor, units); return; }
   {
      vfa_polygon_offset vf__a;
      vf__a.r = r;
      vf__a.factor = factor;
      vf__a.units = units;
      vf_senden(28, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_clear_color(vkr_renderer *r, float cr, float g, float b, float a)
{
   if (vf_an != 1) { vkri_clear_color(r, cr, g, b, a); return; }
   {
      vfa_clear_color vf__a;
      vf__a.r = r;
      vf__a.cr = cr;
      vf__a.g = g;
      vf__a.b = b;
      vf__a.a = a;
      vf_senden(29, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_clear_depth(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_clear_depth(r); return; }
   { vfa_clear_depth vf__a; vf__a.r = r;
     vf_senden(30, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_tiefe_tex(vkr_renderer *r, unsigned t, int x, int y, int b, int l)
{  /* must run in the worker, a direct call from the emulation thread hangs the GPU */
   if (vf_an != 1) { vkri_tiefe_tex(r, t, x, y, b, l); return; }
   {
      vfa_tiefe_tex vf__a;
      vf__a.r = r;
      vf__a.t = t;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.b = b;
      vf__a.l = l;
      vf_senden(88, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_lesebereit(vkr_renderer *r, unsigned h)
{  /* in the worker, in order before the window clear */
   if (vf_an != 1) { vkri_lesebereit(r, h); return; }
   {
      vfa_lesebereit vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf_senden(90, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_clear_masked(vkr_renderer *r, const float *rgba, int depth, float z)
{
   if (vf_an != 1) { vkri_clear_masked(r, rgba, depth, z); return; }
   {
      vfa_clear_masked vf__a;
      vf__a.r = r;
      vf__a.rgba = (void *)rgba;
      vf__a.depth = depth;
      vf__a.z = z;
      vf_senden(31, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_color_mask(vkr_renderer *r, int rgb, int alpha)
{
   if (vf_an != 1) { vkri_color_mask(r, rgb, alpha); return; }
   {
      vfa_color_mask vf__a;
      vf__a.r = r;
      vf__a.rgb = rgb;
      vf__a.alpha = alpha;
      vf_senden(32, &vf__a, sizeof vf__a, 0, NULL);
   }
}

unsigned vkr_texture_new(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_texture_new(r);
   if (tv_an) {   /* take a handle from the pool and activate it in the worker, in order */
      unsigned h; vfa_tv_new_at a;
      if (!tv_n) { return 0; }
      h = tv_st[--tv_n]; tv_live[h] = 1;
      if (sch2_init(r)) sch2_tex_weg(h);
      a.r = r;
      a.h = h;
      vf_senden(89, &a, sizeof a, 0, NULL);
      return h;
   }
   { vfa_texture_new vf__a; vf__a.r = r;
     vf_senden(33, &vf__a, sizeof vf__a, 1, &vf__a);
     if (sch2_init(r)) sch2_tex_weg(vf__a.ret);
     return vf__a.ret; }
}

void vkr_texture_delete(vkr_renderer *r, unsigned h)
{
   if (vf_an != 1) { vkri_texture_delete(r, h); return; }
   if (sch2_init(r)) sch2_tex_weg(h);
   if (tv_an) { /* same !live check as vkr_texture_delete, the handle can be reused at once because the order
                   is kept */
      if (!r || !h || h >= tv_max || !tv_live[h]) return;
      tv_live[h] = 0; tv_st[tv_n++] = h;
   }
   {
      vfa_texture_delete vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf_senden(34, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_texture_init(vkr_renderer *r, unsigned h, int fmt, unsigned samples, unsigned w, unsigned hgt,
                      unsigned level, unsigned levels, const void *data, size_t data_bytes)
{
   if (vf_an != 1) { vkri_texture_init(r, h, fmt, samples, w, hgt, level, levels, data, data_bytes); return; }
   {
      const void *d4 = data ? hf_ringkopie(r, data, data_bytes) : NULL;
      if (!data || d4) {
         vfa_texture_init a4;
         a4.r = r;
         a4.h = h;
         a4.fmt = fmt;
         a4.samples = samples;
         a4.w = w;
         a4.hgt = hgt;
         a4.level = level;
         a4.levels = levels;
         a4.data = (void *)d4;
         a4.data_bytes = data_bytes;
         vf_senden(35, &a4, sizeof a4, 0, NULL);
         return;
      }
   }
   {
      vfa_texture_init vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf__a.fmt = fmt;
      vf__a.samples = samples;
      vf__a.w = w;
      vf__a.hgt = hgt;
      vf__a.level = level;
      vf__a.levels = levels;
      vf__a.data = (void *)data;
      vf__a.data_bytes = data_bytes;
      vf_senden(35, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void * vkr_texture_lend(vkr_renderer *r, size_t bytes)
{
   if (vf_an != 1) return vkri_texture_lend(r, bytes);
   return hf_texture_lend(r, bytes);
}

void vkr_texture_update(vkr_renderer *r, unsigned h, unsigned level, unsigned x, unsigned y, unsigned w,
                        unsigned hgt, const void *data, size_t data_bytes)
{
   if (vf_an != 1) { vkri_texture_update(r, h, level, x, y, w, hgt, data, data_bytes); return; }
   {
      const void *d4 = data ? hf_ringkopie(r, data, data_bytes) : NULL;
      if (!data || d4) {
         vfa_texture_update a4;
         a4.r = r;
         a4.h = h;
         a4.level = level;
         a4.x = x;
         a4.y = y;
         a4.w = w;
         a4.hgt = hgt;
         a4.data = (void *)d4;
         a4.data_bytes = data_bytes;
         vf_senden(37, &a4, sizeof a4, 0, NULL);
         return;
      }
   }
   {
      vfa_texture_update vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf__a.level = level;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.w = w;
      vf__a.hgt = hgt;
      vf__a.data = (void *)data;
      vf__a.data_bytes = data_bytes;
      vf_senden(37, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_texture_params(vkr_renderer *r, unsigned h, int mag, int min, int mip_linear, int wrap_s, int wrap_t,
                        float max_lod, float anisotropy)
{
   if (vf_an != 1) { vkri_texture_params(r, h, mag, min, mip_linear, wrap_s, wrap_t, max_lod, anisotropy); return; }
   if (sch2_init(r) && sch2_tp_an && h && h < SCH2_MAXH) {   /* same condition as in the renderer */
      sch2_tp_t *s = &sch2_tp[h];
      /* s->ok: bit 7 = sampler was set, bits 0-6 = field is known. Only skip if every given field
       * is known and equal, never guess the defaults of texture_new. */
      if ((s->ok & 128) && (mag == -1 || ((s->ok & 1) && s->mag == mag)) &&
          (min == -1 || ((s->ok & 2) && s->min == min)) &&
          (mip_linear == -1 || ((s->ok & 4) && s->mip == mip_linear)) &&
          (wrap_s == -1 || ((s->ok & 8) && s->ws == wrap_s)) &&
          (wrap_t == -1 || ((s->ok & 16) && s->wt == wrap_t)) &&
          (max_lod < 0.f || ((s->ok & 32) && s->lod == max_lod)) &&
          (anisotropy < 0.f || ((s->ok & 64) && s->an == anisotropy))) {
         return;
      }
      if (mag != -1) { s->mag = mag; s->ok |= 1; }
      if (min != -1) { s->min = min; s->ok |= 2; }
      if (mip_linear != -1) { s->mip = mip_linear; s->ok |= 4; }
      if (wrap_s != -1) { s->ws = wrap_s; s->ok |= 8; }
      if (wrap_t != -1) { s->wt = wrap_t; s->ok |= 16; }
      if (max_lod >= 0.f) { s->lod = max_lod; s->ok |= 32; }
      if (anisotropy >= 0.f) { s->an = anisotropy; s->ok |= 64; }
      s->ok |= 128;
   }
   {
      vfa_texture_params vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf__a.mag = mag;
      vf__a.min = min;
      vf__a.mip_linear = mip_linear;
      vf__a.wrap_s = wrap_s;
      vf__a.wrap_t = wrap_t;
      vf__a.max_lod = max_lod;
      vf__a.anisotropy = anisotropy;
      vf_senden(38, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_bind(vkr_renderer *r, unsigned unit, unsigned h)
{
   if (vf_an != 1) { vkri_bind(r, unit, h); return; }
   if (sch2_init(r) && sch2_bind_an && unit < SCH2_UNITS) {
      if (sch2_bound[unit] == (int)h) { return; }
      sch2_bound[unit] = (int)h;
   }
   {
      vfa_bind vf__a;
      vf__a.r = r;
      vf__a.unit = unit;
      vf__a.h = h;
      vf_senden(39, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_bind_image(vkr_renderer *r, unsigned unit, unsigned h)
{
   if (vf_an != 1) { vkri_bind_image(r, unit, h); return; }
   if (sch2_init(r) && sch2_bind_an && unit < SCH2_UNITS) {   /* bind_image calls vkr_bind in the renderer */
      if (sch2_bound[unit] == (int)h) { return; }
      sch2_bound[unit] = (int)h;
   }
   {
      vfa_bind_image vf__a;
      vf__a.r = r;
      vf__a.unit = unit;
      vf__a.h = h;
      vf_senden(40, &vf__a, sizeof vf__a, 0, NULL);
   }
}

unsigned vkr_fbo_new(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_fbo_new(r);
   { vfa_fbo_new vf__a; vf__a.r = r;
     vf_senden(41, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

void vkr_fbo_delete(vkr_renderer *r, unsigned h)
{
   if (vf_an != 1) { vkri_fbo_delete(r, h); return; }
   {
      vfa_fbo_delete vf__a;
      vf__a.r = r;
      vf__a.h = h;
      vf_senden(42, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_fbo_bind(vkr_renderer *r, int read, int draw, unsigned h)
{
   if (vf_an != 1) { vkri_fbo_bind(r, read, draw, h); return; }
   {
      vfa_fbo_bind vf__a;
      vf__a.r = r;
      vf__a.read = read;
      vf__a.draw = draw;
      vf__a.h = h;
      vf_senden(43, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_fbo_color(vkr_renderer *r, unsigned fbo, unsigned tex)
{
   if (vf_an != 1) { vkri_fbo_color(r, fbo, tex); return; }
   {
      vfa_fbo_color vf__a;
      vf__a.r = r;
      vf__a.fbo = fbo;
      vf__a.tex = tex;
      vf_senden(44, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_fbo_depth(vkr_renderer *r, unsigned fbo, unsigned tex)
{
   if (vf_an != 1) { vkri_fbo_depth(r, fbo, tex); return; }
   {
      vfa_fbo_depth vf__a;
      vf__a.r = r;
      vf__a.fbo = fbo;
      vf__a.tex = tex;
      vf_senden(45, &vf__a, sizeof vf__a, 0, NULL);
   }
}

int vkr_blit(vkr_renderer *r, unsigned read, unsigned draw, int sx0, int sy0, int sx1, int sy1, int dx0,
             int dy0, int dx1, int dy1, int color, int depth, int linear)
{
   if (vf_an != 1) return vkri_blit(r, read, draw, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, color, depth, linear);
   {
      vfa_blit vf__a;
      vf__a.r = r;
      vf__a.read = read;
      vf__a.draw = draw;
      vf__a.sx0 = sx0;
      vf__a.sy0 = sy0;
      vf__a.sx1 = sx1;
      vf__a.sy1 = sy1;
      vf__a.dx0 = dx0;
      vf__a.dy0 = dy0;
      vf__a.dx1 = dx1;
      vf__a.dy1 = dy1;
      vf__a.color = color;
      vf__a.depth = depth;
      vf__a.linear = linear;
      { /* Queue the copy instead of waiting for it, returns 1. If it fails later, it is only counted. */
         vf_senden(46, &vf__a, sizeof vf__a, 0, NULL);
         return 1;
      }
      vf_senden(46, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

vkr_readback * vkr_readback_new(vkr_renderer *r, size_t bytes)
{
   return vkri_readback_new(r, bytes);
}

void vkr_readback_delete(vkr_renderer *r, vkr_readback *rb)
{
   if (vf_an != 1) { vkri_readback_delete(r, rb); return; }
   {
      vfa_readback_delete vf__a;
      vf__a.r = r;
      vf__a.rb = rb;
      vf_senden(48, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_readback_fbo(vkr_renderer *r, vkr_readback *rb, int x, int y, unsigned w, unsigned hgt, int depth)
{
   if (vf_an != 1) { vkri_readback_fbo(r, rb, x, y, w, hgt, depth); return; }
   {
      vfa_readback_fbo vf__a;
      vf__a.r = r;
      vf__a.rb = rb;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.w = w;
      vf__a.hgt = hgt;
      vf__a.depth = depth;
      vf_senden(49, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_readback_tex(vkr_renderer *r, vkr_readback *rb, unsigned tex, int x, int y, unsigned w, unsigned hgt)
{
   if (vf_an != 1) { vkri_readback_tex(r, rb, tex, x, y, w, hgt); return; }
   {
      vfa_readback_tex vf__a;
      vf__a.r = r;
      vf__a.rb = rb;
      vf__a.tex = tex;
      vf__a.x = x;
      vf__a.y = y;
      vf__a.w = w;
      vf__a.hgt = hgt;
      vf_senden(50, &vf__a, sizeof vf__a, 1, NULL);
   }
}

int vkr_readback_ready(vkr_renderer *r, vkr_readback *rb, int wait)
{
   if (vf_an != 1) return vkri_readback_ready(r, rb, wait);
   {
      vfa_readback_ready vf__a;
      vf__a.r = r;
      vf__a.rb = rb;
      vf__a.wait = wait;
      vf_senden(51, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

const void * vkr_readback_data(vkr_readback *rb)
{
   return vkri_readback_data(rb);
}

vkr_program * vkr_combiner_new(vkr_renderer *r, const vkr_combiner_desc *desc, int rect)
{
   if (vf_an != 1) return vkri_combiner_new(r, desc, rect);
   {
      vfa_combiner_new vf__a;
      vf__a.r = r;
      vf__a.desc = (void *)desc;
      vf__a.rect = rect;
      vf_senden(53, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

vkr_program * vkr_special_new(vkr_renderer *r, int vs_kind, int fs_kind)
{
   if (vf_an != 1) return vkri_special_new(r, vs_kind, fs_kind);
   {
      vfa_special_new vf__a;
      vf__a.r = r;
      vf__a.vs_kind = vs_kind;
      vf__a.fs_kind = fs_kind;
      vf_senden(54, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_program_delete(vkr_renderer *r, vkr_program *p)
{
   ug_weg();
   if (vf_an != 1) { vkri_program_delete(r, p); return; }
   {
      vfa_program_delete vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf_senden(55, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_use(vkr_renderer *r, vkr_program *p)
{
   if (vf_an != 1) {
      ug_weg();
      vkri_use(r, p);
      return;
   }
   hf_use(r, p); return;
}

void vkr_values(vkr_renderer *r, vkr_program *p, const CombinerValues *v)
{
   if (vf_an != 1) { vkri_values(r, p, v); return; }
   hf_values(r, p, v); return;
}

void vkr_special_params(vkr_renderer *r, vkr_program *p, float a, float b, float c, float d)
{
   if (vf_an != 1) { vkri_special_params(r, p, a, b, c, d); return; }
   {
      vfa_special_params vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.a = a;
      vf__a.b = b;
      vf__a.c = c;
      vf__a.d = d;
      vf_senden(58, &vf__a, sizeof vf__a, 0, NULL);
   }
}

vkr_program * vkr_client_new(vkr_renderer *r, const vkr_client_desc *desc)
{
   if (vf_an != 1) return vkri_client_new(r, desc);
   {
      vfa_client_new vf__a;
      vf__a.r = r;
      vf__a.desc = (void *)desc;
      vf_senden(59, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_client_prewarm(vkr_renderer *r, vkr_program *p)
{
   if (vf_an != 1) { vkri_client_prewarm(r, p); return; }
   {
      vfa_client_prewarm vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf_senden(60, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_client_prewarm_wait(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_client_prewarm_wait(r); return; }
   { vfa_client_prewarm_wait vf__a; vf__a.r = r;
     vf_senden(61, &vf__a, sizeof vf__a, 1, NULL);
   }
}

int vkr_client_prewarm_ahead(vkr_renderer *r, vkr_program *p)
{
   if (vf_an != 1) return vkri_client_prewarm_ahead(r, p);
   {
      vfa_client_prewarm_ahead vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf_senden(62, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_client_prewarm_ahead_wait_for_test(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_client_prewarm_ahead_wait_for_test(r); return; }
   { vfa_client_prewarm_ahead_wait_for_test vf__a; vf__a.r = r;
     vf_senden(63, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_client_push(vkr_renderer *r, vkr_program *p, const int ops[16], int flags, const float special[4])
{
   if (vf_an != 1) { vkri_client_push(r, p, ops, flags, special); return; }
   {
      vfa_client_push vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.ops = (void *)ops;
      vf__a.flags = flags;
      vf__a.special = (void *)special;
      vf_senden(64, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_values_raw(vkr_renderer *r, vkr_program *p, const void *v, size_t bytes)
{
   ug_weg();   /* vkri_values_raw sets r->values_offset */
   if (vf_an != 1) { vkri_values_raw(r, p, v, bytes); return; }
   {
      vfa_values_raw vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.v = (void *)v;
      vf__a.bytes = bytes;
      vf_senden(65, &vf__a, sizeof vf__a, 1, NULL);
   }
}

vkr_tri_vertex * vkr_tri_reserve(vkr_renderer *r, unsigned count)
{
   if (vf_an != 1) return vkri_tri_reserve(r, count);
   return hf_tri_reserve(r, count);
}

vkr_rect_vertex * vkr_rect_reserve(vkr_renderer *r, unsigned count)
{
   if (vf_an != 1) return vkri_rect_reserve(r, count);
   return hf_rect_reserve(r, count);
}

uint16_t * vkr_index_reserve(vkr_renderer *r, unsigned count)
{
   if (vf_an != 1) return vkri_index_reserve(r, count);
   return hf_index_reserve(r, count);
}

void * vkr_vertex_reserve(vkr_renderer *r, size_t bytes)
{
   if (vf_an != 1) return vkri_vertex_reserve(r, bytes);
   {
      vfa_vertex_reserve vf__a;
      vf__a.r = r;
      vf__a.bytes = bytes;
      vf_senden(69, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void * vkr_vertex_open(vkr_renderer *r, size_t bytes)
{
   if (vf_an != 1) return vkri_vertex_open(r, bytes);
   {
      vfa_vertex_open vf__a;
      vf__a.r = r;
      vf__a.bytes = bytes;
      vf_senden(70, &vf__a, sizeof vf__a, 1, &vf__a);
      return vf__a.ret;
   }
}

void vkr_vertex_close(vkr_renderer *r, size_t used)
{
   if (vf_an != 1) { vkri_vertex_close(r, used); return; }
   {
      vfa_vertex_close vf__a;
      vf__a.r = r;
      vf__a.used = used;
      vf_senden(71, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_draw_tris(vkr_renderer *r, int topology, unsigned vertices, unsigned indices)
{
   if (vf_an != 1) { vkri_draw_tris(r, topology, vertices, indices); return; }
   {
      vfa_draw_tris vf__a;
      vf__a.r = r;
      vf__a.topology = topology;
      vf__a.vertices = vertices;
      vf__a.indices = indices;
      vf_senden(72, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_draw_rects(vkr_renderer *r, int topology, unsigned vertices)
{
   if (vf_an != 1) { vkri_draw_rects(r, topology, vertices); return; }
   rbf_end = rbf_nend; rbf_gen = rbf_ngen;   /* the end is only valid after the draw */
   if (rbf_contig) {   /* the vertices follow directly, vf_vb wasn't sent */
      rbf_contig = 0;
      if (rbf_halt && rbf_a.r == r && rbf_a.topology == topology && rbf_a.vertices + vertices <= RBF_MAX) {
         rbf_a.vertices += vertices;
         return;
      }
      vkr_vf_vb(r, rbf_cur);   /* bind now, this sends pending rectangles first */
   }
   if (topology == VKR_TOPO_TRIANGLES) {   /* keep a rectangle from a list */
      if (rbf_halt) rbf_abgeben();
      rbf_a.r = r;
      rbf_a.topology = topology;
      rbf_a.vertices = vertices;
      rbf_halt = 1;
      return;
   }
   {
      vfa_draw_rects vf__a;
      vf__a.r = r;
      vf__a.topology = topology;
      vf__a.vertices = vertices;
      vf_senden(73, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_draw_line(vkr_renderer *r, unsigned vertices, float width)
{
   if (vf_an != 1) { vkri_draw_line(r, vertices, width); return; }
   {
      vfa_draw_line vf__a;
      vf__a.r = r;
      vf__a.vertices = vertices;
      vf__a.width = width;
      vf_senden(74, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_vf_set_modus(vkr_renderer *r, int an)
{
   if (vf_an != 1) { vkri_vf_set_modus(r, an); return; }
   {
      vfa_vf_set_modus vf__a;
      vf__a.r = r;
      vf__a.an = an;
      vf_senden(75, &vf__a, sizeof vf__a, 1, NULL);
   }
}

unsigned long vkr_vf_ring_bytes(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_vf_ring_bytes(r);
   { vfa_vf_ring_bytes vf__a; vf__a.r = r;
     vf_senden(76, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

unsigned long vkr_vf_ubo_align(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_vf_ubo_align(r);
   { vfa_vf_ubo_align vf__a; vf__a.r = r;
     vf_senden(77, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

void * vkr_vf_frame_begin(vkr_renderer *r)
{
   if (vf_an != 1) return vkri_vf_frame_begin(r);
   { vfa_vf_frame_begin vf__a; vf__a.r = r;
     vf_senden(78, &vf__a, sizeof vf__a, 1, &vf__a);
     return vf__a.ret; }
}

void vkr_vf_umlauf(vkr_renderer *r)
{
   if (vf_an != 1) { vkri_vf_umlauf(r); return; }
   { vfa_vf_umlauf vf__a; vf__a.r = r;
     vf_senden(79, &vf__a, sizeof vf__a, 1, NULL);
   }
}

void vkr_vf_vb(vkr_renderer *r, unsigned long off)
{
   if (vf_an != 1) { vkri_vf_vb(r, off); return; }
   {
      vfa_vf_vb vf__a;
      vf__a.r = r;
      vf__a.off = off;
      vf_senden(80, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_vf_ib(vkr_renderer *r, unsigned long off)
{
   if (vf_an != 1) { vkri_vf_ib(r, off); return; }
   {
      vfa_vf_ib vf__a;
      vf__a.r = r;
      vf__a.off = off;
      vf_senden(81, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_vf_values_at(vkr_renderer *r, vkr_program *p, unsigned long off)
{
   if (vf_an != 1) { vkri_vf_values_at(r, p, off); return; }
   {
      vfa_vf_values_at vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.off = off;
      vf__a.src = NULL;
      vf_senden(82, &vf__a, sizeof vf__a, 0, NULL);
   }
}
/* like vkr_vf_values_at, but the worker copies from the cached copy src (only for hf_values) */
static void vf_values_at_spiegel(vkr_renderer *r, vkr_program *p, unsigned long off, const void *src)
{
   if (vf_an != 1) { vkr_vf_values_atq(r, p, off, src); return; }
   {
      vfa_vf_values_at vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.off = off;
      vf__a.src = src;
      vf_senden(82, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_vf_values_off(vkr_renderer *r, unsigned long off)
{
   if (vf_an != 1) { vkri_vf_values_off(r, off); return; }
   {
      vfa_vf_values_off vf__a;
      vf__a.r = r;
      vf__a.off = off;
      vf_senden(83, &vf__a, sizeof vf__a, 0, NULL);
   }
}

void vkr_vf_use_at(vkr_renderer *r, vkr_program *p, unsigned long off, int has)
{
   if (vf_an != 1) { vkri_vf_use_at(r, p, off, has); return; }
   {
      vfa_vf_use_at vf__a;
      vf__a.r = r;
      vf__a.p = p;
      vf__a.off = off;
      vf__a.has = has;
      vf_senden(84, &vf__a, sizeof vf__a, 0, NULL);
   }
}


static void hf_oeffnen(vkr_renderer *r)
{
   if (hf_open) return;
   hf_map = (uint8_t *)vkr_vf_frame_begin(r);
   hf_at = 0;
   hf_gen++;
   {
      extern unsigned long long pow2_hf_epoche;
      pow2_hf_epoche++;
   }
   hf_open = 1;
}
static unsigned long hf_reserve(vkr_renderer *r, unsigned long bytes, unsigned long align)
{
   unsigned long at;
   hf_oeffnen(r);
   at = (hf_at + align - 1) & ~(align - 1);
   if (at + bytes > hf_half) {   /* this half is full, the GPU must have read everything before */
      vkr_vf_umlauf(r);
      at = 0;
      hf_gen++;
      {
         extern unsigned long long pow2_hf_epoche;
         pow2_hf_epoche++;
      }
   }
   hf_at = at + bytes;
   return at;
}
static vkr_tri_vertex *hf_tri_reserve(vkr_renderer *r, unsigned count)
{
   unsigned long off = hf_reserve(r, count * sizeof(vkr_tri_vertex), sizeof(float));
   vkr_vf_vb(r, off);
   return (vkr_tri_vertex *)(hf_map + off);
}
static vkr_rect_vertex *hf_rect_reserve(vkr_renderer *r, unsigned count)
{
   unsigned long bytes = count * sizeof(vkr_rect_vertex);
   unsigned long off = hf_reserve(r, bytes, sizeof(float));
   /* the binding of the pending rectangles is still valid */
   if (rbf_halt && rbf_a.r == r && rbf_gen == hf_gen && off == rbf_end) rbf_contig = 1;
   else { rbf_contig = 0; vkr_vf_vb(r, off); }
   rbf_cur = off;
   rbf_nend = off + bytes;
   rbf_ngen = hf_gen;
   return (vkr_rect_vertex *)(hf_map + off);
}
static uint16_t *hf_index_reserve(vkr_renderer *r, unsigned count)
{
   unsigned long off = hf_reserve(r, count * sizeof(uint16_t), 2);
   vkr_vf_ib(r, off);
   return (uint16_t *)(hf_map + off);
}
static void *hf_texture_lend(vkr_renderer *r, size_t bytes)
{
   if (bytes > hf_half / 2) return NULL;
   return hf_map + hf_reserve(r, bytes, 16);
}
/* last uniforms per program, table by pointer */
typedef struct {
   const void *p;
   CombinerValues sh;
   unsigned long off;
   uint32_t gen;
   int has;
} hf_prog;
#define HF_PN 2048u
static hf_prog hf_tab[HF_PN];
/* state of the worker after all entries sent so far (GL thread only) */
static int ug_an = -1;
static vkr_renderer *ug_r;
static vkr_program *ug_p;
static unsigned long ug_off;
static int ug_off_ok;
static uint32_t ug_gen;
static void ug_weg(void) { ug_r = NULL; ug_off_ok = 0; }
static int ug_aktiv(void)
{
   if (ug_an < 0) { ug_an = 1; }
   return ug_an;
}
static hf_prog *hf_finde(const void *p)
{
   unsigned h = (unsigned)(((uintptr_t)p >> 4) * 2654435761u) & (HF_PN - 1), i;
   for (i = 0; i < 64; i++) {
      hf_prog *e = &hf_tab[(h + i) & (HF_PN - 1)];
      if (e->p == p) return e;
      if (!e->p) {
         e->p = p;
         e->has = 0;
         return e;
      }
   }
   return NULL;
}
static void hf_values(vkr_renderer *r, vkr_program *p, const CombinerValues *v)
{
   hf_prog *e = hf_finde(p);
   unsigned long off;
   hf_oeffnen(r);
   if (e && e->has && e->gen == hf_gen && memcmp(&e->sh, v, sizeof(*v)) == 0) {
      if (ug_aktiv()) {
         if (ug_r == r && ug_gen == hf_gen && ug_off_ok && ug_off == e->off) { return; }
         if (ug_r == r && ug_gen == hf_gen) { ug_off = e->off; ug_off_ok = 1; }
      }
      vkr_vf_values_off(r, e->off); return; }
   if (ug_an > 0 && ug_r == r && ug_gen == hf_gen) { ug_off_ok = 0; }   /* the offset is set again below */
   off = hf_reserve(r, sizeof(*v), hf_ubo);
   memcpy(hf_map + off, v, sizeof(*v));
   if (e) {
      memcpy(&e->sh, v, sizeof(*v));
      e->off = off;
      e->gen = hf_gen;
      e->has = 1;
   }
   /* Ring of copies, 2 * VF_N: a slot is used again after at least VF_N more entries. There are
    * never more than VF_N open entries, so the old one is done by then. */
   {
      static int vs_an = -1;
      static CombinerValues *vs_ring;
      static unsigned vs_k;
      if (vs_an < 0) {
         vs_an = 1;
         if (vs_an > 0 && posix_memalign((void **)&vs_ring, 64, 2u * VF_N * sizeof(CombinerValues)) != 0) {
            vs_ring = NULL;
            vs_an = 0;
         }
      }
      if (vs_an > 0) {
         CombinerValues *z = &vs_ring[vs_k++ & (2u * VF_N - 1u)];
         memcpy(z, v, sizeof(*v));
         vf_values_at_spiegel(r, p, off, z);
         if (ug_an > 0 && ug_r == r && ug_gen == hf_gen) { ug_off = off; ug_off_ok = 1; }
         return;
      }
   }
   vkr_vf_values_at(r, p, off);
   if (ug_an > 0 && ug_r == r && ug_gen == hf_gen) { ug_off = off; ug_off_ok = 1; }
}
/* Copy upload data that isn't in the ring yet into the main thread's half. NULL = too large, upload
 * synchronously. data == NULL (create only) stays NULL and may be asynchronous. */
static const void *hf_ringkopie(vkr_renderer *r, const void *data, size_t bytes)
{
   unsigned long off;
   hf_oeffnen(r);
   if ((const uint8_t *)data >= hf_map && (const uint8_t *)data < hf_map + hf_half) return data;
   if (bytes > hf_half / 4) return NULL;
   off = hf_reserve(r, bytes, 16);
   memcpy(hf_map + off, data, bytes);
   return hf_map + off;
}
static void hf_use(vkr_renderer *r, vkr_program *p)
{
   hf_prog *e = p ? hf_finde(p) : NULL;
   int has = e && e->has && e->gen == hf_gen; unsigned long off = has ? e->off : 0;
   if (ug_aktiv()) {
      if (ug_r == r && ug_gen == hf_gen && ug_p == p && (!has || (ug_off_ok && ug_off == off))) { return; }
      if (ug_r != r || ug_gen != hf_gen) { ug_off_ok = 0; }
      ug_r = r;
      ug_gen = hf_gen;
      ug_p = p;
      if (p && has) { ug_off = off; ug_off_ok = 1; }
   }
   if (has) vkr_vf_use_at(r, p, off, 1);
   else vkr_vf_use_at(r, p, 0, 0);
}

