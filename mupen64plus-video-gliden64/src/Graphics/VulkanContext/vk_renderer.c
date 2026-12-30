#define P2D(...)
static int zustmerk(void);   /* defined below */
#define VK_NO_PROTOTYPES
#include "vk_faden_namen.h"   /* the public vkr_* functions are called vkri_* here, the wrappers are in vk_faden.c */
/* draws, without FragDepth, with alpha test, with noise, special program, cheap blend without noise */
#include <unistd.h>   /* sysconf */
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>
#include <libretro_vulkan.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>   /* mkdir */
#include <pthread.h>    /* thread that writes the screenshots */
#include <fcntl.h>   /* open, O_WRONLY */

#include <boolean.h>
#include <retro_atomic.h>
#include <queues/mpsc_stack.h>
#include <encodings/xxh3.h>
#include <rdp_worker.h>

#include "vk_device.h"
#include "vk_renderer.h"
static unsigned long long zeit_jetzt(void);
#define UPSCALER_SHADERS_MOTION_ONLY
#include <upscaler_shaders.h>

/* ---- capacity: every pool is fixed at creation, exhaustion is defined ---- */
#define MAX_IMAGES      8192
#define MAX_FBOS        4096
#define MAX_RPS         16
#define MAX_SAMPLERS    1024   /* if this is full, sampler 0 is used (clamp, no mipmaps) */
#define MAX_PIPELINES   (1 << 14)
#define MAX_JOBS        512
#define MAX_PROGRAMS    4096
#define MAX_FRAMES      16
#define MAX_SUBMITS     64
#define MAX_GARBAGE     4096
#define MAX_DESC_SETS   4096
#define DESC_CACHE      (1 << 13)
/* smaller ring and memory blocks with less than 2 GB of RAM */
static unsigned vkmali3_bytes(int ring)
{
   static unsigned rb, bb;
   if (!rb)
   {
      long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
      int klein = pages > 0 && psz > 0 && (double)pages * (double)psz < 2.0 * 1024.0 * 1024.0 * 1024.0;
      const char *e1 = getenv("GLIDEN64_VULKAN_RING_MB"), *e2 = getenv("GLIDEN64_VULKAN_BLOCK_MB");
      /* 16 MB: the worker's half has to hold several full screen uploads */
      rb = (unsigned)(e1 && *e1 ? atoi(e1) : (klein ? 16 : 32)) * 1024u * 1024u;
      bb = (unsigned)(e2 && *e2 ? atoi(e2) : (klein ? 16 : 128)) * 1024u * 1024u;
   }
   return ring ? rb : bb;
}
#define RING_BYTES      (vkmali3_bytes(1))
#define BLOCK_BYTES     (vkmali3_bytes(0))
#define MAX_BLOCKS      16
#define MAX_SPANS       2048

#define VKR_DEVICE_FUNCS(X) \
   X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) \
   X(GetImageMemoryRequirements) X(BindImageMemory) X(AllocateMemory) X(FreeMemory) \
   X(MapMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
   X(CreateSampler) X(DestroySampler) X(CreateRenderPass) X(DestroyRenderPass) \
   X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule) \
   X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) \
   X(CreatePipelineCache) X(DestroyPipelineCache) X(GetPipelineCacheData) \
   X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) \
   X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
   X(CreateCommandPool) X(DestroyCommandPool) X(ResetCommandPool) X(AllocateCommandBuffers) \
   X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) \
   X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(GetFenceStatus) X(DeviceWaitIdle) \
   X(InvalidateMappedMemoryRanges) \
   X(CmdPipelineBarrier) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) \
   X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdPushConstants) \
   X(CmdSetViewport) X(CmdSetScissor) X(CmdSetDepthBias) X(CmdSetBlendConstants) X(CmdSetLineWidth) \
   X(CmdDraw) X(CmdDrawIndexed) X(CmdClearAttachments) X(CmdClearColorImage) X(CmdClearDepthStencilImage) \
   X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdBlitImage) X(CmdResolveImage) \
   X(CreateQueryPool) X(DestroyQueryPool) X(CmdWriteTimestamp) X(CmdResetQueryPool) X(GetQueryPoolResults)

#define VKR_EDS_FUNCS(X) \
   X(CmdSetCullModeEXT) X(CmdSetFrontFaceEXT) X(CmdSetDepthTestEnableEXT) X(CmdSetDepthWriteEnableEXT) \
   X(CmdSetDepthCompareOpEXT) X(CmdSetPrimitiveTopologyEXT) \
   X(CmdSetColorBlendEnableEXT) X(CmdSetColorBlendEquationEXT) X(CmdSetDepthClampEnableEXT)

typedef struct vkr_fn
{
#define X(N) PFN_vk##N N;
   VKR_DEVICE_FUNCS(X)
   VKR_EDS_FUNCS(X)
#undef X
} vkr_fn;

/* ---- device memory: first fit over a few big blocks ---- */
typedef struct vkr_span { VkDeviceSize offset, size; } vkr_span;

typedef struct vkr_block
{
   VkDeviceMemory mem;
   VkDeviceSize   size;
   uint32_t       type;
   vkr_span      *free_spans;
   unsigned       n_free;
} vkr_block;

typedef struct vkr_alloc {
   int block;
   VkDeviceSize offset, size;
} vkr_alloc;

typedef struct vkr_image
{
   VkImage     image;
   VkImageView view;
   VkFormat    format;
   VkImageLayout layout;
   vkr_alloc   alloc;
   uint32_t    used_serial;
   uint16_t    gen;
   uint16_t    w, h;
   uint8_t     samples, levels, is_depth, live, attached;
   uint8_t     frisch;   /* new color target, still has to be cleared (layout is UNDEFINED) */
   int         fmt;
   VkSampler   sampler;
   int         mag, min, mip, wrap_s, wrap_t;
   float       max_lod, aniso;
} vkr_image;

typedef struct vkr_fbo
{
   unsigned    color, depth;
   VkFramebuffer fb;
   VkRenderPass  rp;
   uint32_t      rp_index;
   uint16_t      w, h;
   uint8_t       live;
   VkFramebuffer resolve_fb;  /* its depth resolved into resolve_dst's */
   unsigned      resolve_dst;
} vkr_fbo;

/* rp_ro: the same pass with its depth read only, for draws that sample it */
/* rp_tc: depth loadOp CLEAR */
typedef struct vkr_rp {
   VkFormat color, depth;
   uint32_t samples;
   VkRenderPass rp, rp_ro, rp_tc, rp_fc;
} vkr_rp; /* rp_fc: color loadOp CLEAR */

typedef struct vkr_sampler_entry {
   uint32_t key;
   float max_lod;
   float aniso;
   VkSampler s;
} vkr_sampler_entry;

enum { G_IMAGE = 0, G_VIEW, G_FB, G_BUFFER, G_MEMORY };
typedef struct vkr_garbage {
   int kind;
   uint64_t handle;
   vkr_alloc alloc;
} vkr_garbage;

typedef struct desc_entry {
   uint32_t key[VKR_BIND_COUNT];
   VkDescriptorSet set;
   uint32_t stamp;
} desc_entry;

typedef struct vkr_frame
{
   VkCommandPool   pool;
   VkCommandBuffer cmd[MAX_SUBMITS];
   VkCommandBuffer xfer[MAX_SUBMITS];
   unsigned        n_cmd;
   VkBuffer        ring;
   VkDeviceMemory  ring_mem;
   uint8_t        *ring_map;
   VkDeviceSize    ring_at;
   VkDescriptorPool dpool;
   unsigned        n_sets;
   uint32_t        last_serial;
   vkr_garbage     garbage[MAX_GARBAGE];
   unsigned        n_garbage;
   VkImage         win_image;
   VkImageView     win_view;
   VkDeviceMemory  win_mem;
   VkFramebuffer   win_fb;
   unsigned        win_w, win_h;
   VkImageLayout   win_layout;
   /* beside the window, for a temporal upscaler: motion vectors, the
    * translucency mask and depth, of its size */
   VkImage         up_image[3];
   VkImageView     up_view[3];
   VkDeviceMemory  up_mem[3];
   VkFramebuffer   up_fb;
   unsigned        up_w, up_h;
} vkr_frame;

struct vkr_program
{
   vkr_renderer *r;
   vkr_combiner_desc desc;
   int  rect;
   int  vs_kind, fs_kind;
   int  is_special;
   /* the user's own shaders and vertices (vkr_client_new) */
   int  is_client;
   VkShaderModule client_vs;
   int  owns_vs;
   vkr_client_layout layout;
   /* a client's own shader, written by the worker from its key; until its
    * pipeline is built the fallback (prewarmed) draws in its place */
   vkr_client_writer write_fs;
   int  client_key[VKR_CLIENT_KEY];
   vkr_program *fallback;
   uint32_t id;
   uint64_t ckey; int has_ckey;   /* stable 64-bit combiner key, p->id is only a counter */
   float special[4];
   /* only the worker reads and writes this once it is queued */
   VkShaderModule fs;
   VkShaderModule fs_nofd;   /* same combiner without FragDepth */
   VkShaderModule fs_k[16];   /* variants by kind bits (2 = without noise and dither, 3 = also without FragDepth) */
   /* the values last written to the ring this frame */
   const CombinerValues *slot;
   CombinerValues shadow;   /* copy in cached RAM for comparing, reading the ring is slow (uncached) */
   uint32_t   slot_stamp;
   uint32_t   slot_offset;
   int        has_slot;
};

enum { PS_EMPTY = 0, PS_PENDING, PS_READY, PS_FAILED };

typedef struct pipe_entry
{
   uint64_t key;
   uint32_t prog;
   VkPipeline pipeline;
   retro_atomic_int_t status;
   uint8_t used;
} pipe_entry;

typedef struct pipe_job
{
   mpsc_stack_node_t node;
   pipe_entry *entry;
   vkr_program *program;       /* NULL: vs and fs below are all it needs */
   VkShaderModule vs, fs;
   uint64_t key;
} pipe_job;

struct vkr_readback
{
   VkBuffer buffer;
   VkDeviceMemory mem;
   void *map;
   size_t bytes;
   uint32_t serial;
   uint32_t frame_nr;     /* recorded in this frame */
   int nonkoh;            /* memory without HOST_COHERENT, invalidate before reading */
   vkr_renderer *r;
};

/* the fixed part of a pipeline: everything else is dynamic state */
typedef struct pipe_state
{
   unsigned blend_en : 1, src : 4, dst : 4, src_a : 4, dst_a : 4;
   unsigned rp : 5;
   unsigned rect : 1, kind : 4;   /* bit 8 = without discard */
   unsigned depth_clamp : 1, lines : 1;
   unsigned cull : 2, depth_test : 1, depth_write : 1, depth_cmp : 2, strip : 1;
   /* the colour or the alpha not written (vkr_color_mask) */
   unsigned no_rgb : 1, no_alpha : 1;
} pipe_state;

struct vkr_renderer
{
   const struct retro_hw_render_interface_vulkan *vk;
   VkDevice device;
   VkPhysicalDeviceProperties props;
   VkPhysicalDeviceMemoryProperties mem;
   vkr_fn fn;
   vkr_shader_config cfg;
   vkr_caps caps;
   int eds;
   int bound_topo;   /* last topology sent, -1 = unknown */
   int eds_sent[5];   /* front face, cull, depth test, depth write, compare; -1 = unknown */
   int eds3; /* blending and depth clamp are dynamic state */
   VkFormat depth_format;

   VkPipelineCache cache;
   VkDescriptorSetLayout set_layout;
   VkPipelineLayout layout;
   VkShaderModule vs[VKR_VS_COUNT];
   VkShaderModule generic_fs;
   VkShaderModule generic_fs_rect;
   VkShaderModule special_fs[VKR_FS_COUNT];
   VkBuffer unused;

   vkr_image *images;
   uint32_t *image_free;
   unsigned n_image_free;
   vkr_fbo *fbos;
   uint32_t *fbo_free;
   unsigned n_fbo_free;
   vkr_rp rps[MAX_RPS];
   unsigned n_rps;
   vkr_sampler_entry samplers[MAX_SAMPLERS];
   unsigned n_samplers;
   vkr_block blocks[MAX_BLOCKS];
   unsigned n_blocks;
   unsigned dummy_color, dummy_ms, dummy_uint, dummy_depth, dummy_storage;

   vkr_frame frames[MAX_FRAMES];
   unsigned n_frames;
   vkr_frame *f;
   unsigned sync_index;
   int frame_open;
   VkCommandBuffer cmd, xfer;
   int xfer_open;
   int pass_open;
   unsigned pass_fbo;         /* FBO of the open pass */
   int pass_frisch;           /* nothing drawn in the open pass yet */
   unsigned pass_px, pass_draws;   /* size and draws of the open pass */
   int win_discard;           /* don't load the old content in the next window pass */
   VkRenderPass win_rp_discard;
   VkQueryPool tsq;           /* timestamps at the start and end of each command buffer */
#define PS_MAX 64   /* Mario Tennis has up to ~30 passes per command buffer */
   /* timestamps per render pass */
   unsigned char ts_benutzt[64];   /* MAX_SUBMITS */
   unsigned ts_q;   /* slot of the start timestamp of this command buffer */
   int depth_ro;              /* the next pass reads its depth attachment as a texture */
   int pass_depth_ro;         /* the open pass does */
   VkClearRect tief_teil[8]; unsigned tief_teil_n;   /* rectangles of the pending clear, 0 = whole image */
   unsigned tief_offen;       /* image with a pending depth clear, 0 = none */
   VkRenderPass depth_resolve_rp;  /* MSAA depth into single sampled, sample zero */
   PFN_vkCreateRenderPass2KHR CreateRenderPass2;
   int storage_written;       /* N64 depth compare: a draw since the last barrier wrote the depth images */
   uint32_t serial;           /* of the commands being recorded */
   VkFence fences[MAX_SUBMITS];
   uint32_t fence_serial[MAX_SUBMITS];
   unsigned window_w, window_h;

   desc_entry *desc_cache;
   uint32_t desc_stamp;
   /* Generation of the uniform slots in the ring. When the ring wraps, all old slots are invalid.
    * Otherwise programs with unchanged values would read from a slot that was already overwritten. */
   uint32_t slot_gen;
   int ringfix;
   /* The render passes have no external dependency, so nothing protects an image that is drawn
    * in pass A and loaded again in pass C. On the Mali this shows up as squares (Rogue Squadron,
    * Battle for Naboo). Put a memory barrier in front of every render pass. */
   int passbar;
   int vf_modus;   /* the lower half of the ring belongs to the main thread */
   unsigned long passbar_n;
   unsigned long ring_umlauf, pool_im_draw;

   /* pipelines */
   pipe_entry *pipes;
   rdp_worker_t *worker;
   pipe_job *jobs;
   mpsc_stack_t job_free_returned;
   mpsc_stack_node_t *job_free;
   retro_atomic_int_t job_count;
   spv_module worker_spv;
   uint32_t next_program;
   vkr_program *programs;
   unsigned n_programs;

   /* state */
   pipe_state st;
   int enable[5];
   int depth_clamp, clip;
   int fdvar, nofd, killvar, nokill;   /* setting (-1 = not read yet) and state for the current draw */
   int blendbillig, ohnerausch;   /* setting (-1 = not read yet) and state for the current draw */
   int punktprobe, punktprobe_jetzt;   /* setting (-1 = not read yet) and state for the current draw */
   int depth_write_on, cull_mode, depth_cmp;
   VkViewport viewport;
   VkRect2D scissor;
   float blend_color[4];
   float bias_factor, bias_units;
   float line_width;
   unsigned bound[VKR_BIND_COUNT];
   unsigned read_fbo, draw_fbo;
   vkr_program *current;
   uint32_t values_offset;
   uint32_t dirty;
   VkPipeline bound_pipe;
   VkDescriptorSet bound_set;
   uint32_t bound_set_offset;
   int push_clip_sent;
   /* the next triangles' jitter in pixels, and what the shader has */
   float jitter[2];
   float push_jitter[2];
   int push_jitter_sent;
   int cur_rect;
   int force_generic;
   int strict; /* tools/ci: a pipeline prewarm did not build is a failure */
   int wait_client; /* tools: a client's own pipelines waited for */
   int strict_own;  /* tools/ci: a client's own pipeline not built ahead is a failure */
   int prewarmed;
   /* the pipeline cache it was lent, to tell whether it changed */
   size_t cache_size;
   uint64_t cache_hash;
   VkDeviceSize vb_offset, ib_offset;
   int vb_valid, ib_valid;
   /* vkr_vertex_open's room: where it ends, in which frame's ring */
   VkDeviceSize open_at, open_end;
   const void *open_frame;

   /* the temporal upscaler's motion pass */
   VkRenderPass up_rp;
   VkPipelineLayout up_layout;
   VkPipeline up_pipe[4]; /* depth test, depth write */
   VkFormat up_depth_format;
   int up_ready;
   struct retro_hw_upscaler_inputs up_inputs;
   /* RetroArch keeps the pointer from set_image until video_cb, so this can't be on the stack */
   struct retro_vulkan_image present_image;
   unsigned presented_w, presented_h;
   /* RetroArch gets the previous output image, which is already submitted. The new one is submitted
    * after video_cb (vkr_present_nach), so the GPU renders frame N while the CPU emulates N+1. */
   int vs_offen;                       /* the output image isn't submitted yet */
   int vs_gueltig, vs_ungezeigt;       /* there is a submitted output image / it wasn't handed over yet */
   unsigned vs_slot, vs_w, vs_h;
   VkImage vs_image;
   VkImageView vs_view;
   uint32_t frame_nr;                  /* counts frame_begin, needed for the readbacks */
};

enum { D_VIEWPORT = 1, D_SCISSOR = 2, D_BIAS = 4, D_BLEND = 8, D_LINE = 16, D_EDS = 32, D_EDS3 = 64, D_ALL = 127 };

#define F(N) (r->fn.N)


/* ---- formats ---- */
static VkFormat to_vk_format(vkr_renderer *r, int fmt)
{
   switch (fmt)
   {
      case VKR_FMT_RGBA8:  return VK_FORMAT_R8G8B8A8_UNORM;
      case VKR_FMT_RGB8:   return VK_FORMAT_R8G8B8A8_UNORM;
      case VKR_FMT_RGBA4:  return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
      case VKR_FMT_RGB5A1: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
      case VKR_FMT_R8:     return VK_FORMAT_R8_UNORM;
      case VKR_FMT_R16F:   return VK_FORMAT_R16_SFLOAT;
      case VKR_FMT_R32F:   return VK_FORMAT_R32_SFLOAT;
      case VKR_FMT_R32UI:  return VK_FORMAT_R32_UINT;
      case VKR_FMT_R16UI:  return VK_FORMAT_R16_UINT;
      case VKR_FMT_DEPTH:  return r->depth_format;
      /* all of these sampled and filtered on every device */
      case VKR_FMT_L8:
      case VKR_FMT_I8:     return VK_FORMAT_R8_UNORM;
      case VKR_FMT_LA8:    return VK_FORMAT_R8G8_UNORM;
      case VKR_FMT_RGB565: return VK_FORMAT_R5G6B5_UNORM_PACK16;
      case VKR_FMT_ARGB1555: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
      case VKR_FMT_ARGB4444: return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
      case VKR_FMT_BGRA8:  return VK_FORMAT_B8G8R8A8_UNORM;
      default: break;
   }
   return VK_FORMAT_R8G8B8A8_UNORM;
}

/* ---- layouts ---- */
static void layout_info(VkImageLayout l, VkPipelineStageFlags *stage, VkAccessFlags *access)
{
   switch (l)
   {
      case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
         *stage  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
         *access = VK_ACCESS_SHADER_READ_BIT;
         break;
      case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
         *stage  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
         *access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
         break;
      case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
         *stage  = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
         *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
         break;
      case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
         /* tested by the pass and sampled by its draws */
         *stage  = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
            | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
         *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
         break;
      case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
         *stage  = VK_PIPELINE_STAGE_TRANSFER_BIT;
         *access = VK_ACCESS_TRANSFER_WRITE_BIT;
         break;
      case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
         *stage  = VK_PIPELINE_STAGE_TRANSFER_BIT;
         *access = VK_ACCESS_TRANSFER_READ_BIT;
         break;
      case VK_IMAGE_LAYOUT_GENERAL:
         *stage  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
         *access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
         break;
      default:
         *stage  = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
         *access = 0;
         break;
   }
}

static void image_barrier(vkr_renderer *r, VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
      VkImageLayout from, VkImageLayout to)
{
   VkImageMemoryBarrier b;
   VkPipelineStageFlags src, dst;
   VkAccessFlags sa, da;

   layout_info(from, &src, &sa);
   layout_info(to, &dst, &da);
   memset(&b, 0, sizeof(b));
   b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
   b.srcAccessMask = sa;
   b.dstAccessMask = da;
   b.oldLayout = from;
   b.newLayout = to;
   b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = image;
   b.subresourceRange.aspectMask = aspect;
   b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
   b.subresourceRange.layerCount = 1;
   F(CmdPipelineBarrier)(cmd, src, dst, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkImageAspectFlags aspect_of(const vkr_image *i)
{
   return i->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

/* ---- memory ---- */
static int find_memory_type(vkr_renderer *r, uint32_t bits, VkMemoryPropertyFlags want)
{
   uint32_t i;
   for (i = 0; i < r->mem.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (r->mem.memoryTypes[i].propertyFlags & want) == want)
         return (int)i;
   return -1;
}

static int block_add(vkr_renderer *r, uint32_t type, VkDeviceSize size)
{
   VkMemoryAllocateInfo info;
   vkr_block *b;

   if (r->n_blocks >= MAX_BLOCKS)
      return -1;
   b = &r->blocks[r->n_blocks];
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   info.allocationSize = size;
   info.memoryTypeIndex = type;
   if (F(AllocateMemory)(r->device, &info, NULL, &b->mem) != VK_SUCCESS)
      return -1;
   b->size = size;
   b->type = type;
   b->free_spans = (vkr_span*)malloc(MAX_SPANS * sizeof(vkr_span));
   if (!b->free_spans)
      return -1;
   b->free_spans[0].offset = 0;
   b->free_spans[0].size = size;
   b->n_free = 1;
   return (int)r->n_blocks++;
}

static int block_take(vkr_block *b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *out)
{
   unsigned i;
   for (i = 0; i < b->n_free; i++)
   {
      vkr_span *s = &b->free_spans[i];
      VkDeviceSize at = (s->offset + align - 1) & ~(align - 1);
      VkDeviceSize pad = at - s->offset;
      if (s->size < pad + size)
         continue;
      {
         VkDeviceSize after = s->size - pad - size;
         VkDeviceSize orig = s->offset;
         if (pad == 0 && after == 0)
         {
            memmove(s, s + 1, (b->n_free - i - 1) * sizeof(*s));
            b->n_free--;
         }
         else if (pad == 0)
         {
            s->offset = at + size;
            s->size = after;
         }
         else
         {
            s->size = pad;
            (void)orig;
            if (after)
            {
               if (b->n_free >= MAX_SPANS)
                  return 0;
               memmove(s + 2, s + 1, (b->n_free - i - 1) * sizeof(*s));
               b->n_free++;
               s[1].offset = at + size;
               s[1].size = after;
            }
         }
      }
      *out = at;
      return 1;
   }
   return 0;
}

static void block_give(vkr_block *b, VkDeviceSize offset, VkDeviceSize size)
{
   unsigned i = 0;
   while (i < b->n_free && b->free_spans[i].offset < offset)
      i++;
   if (i > 0 && b->free_spans[i - 1].offset + b->free_spans[i - 1].size == offset)
   {
      b->free_spans[i - 1].size += size;
      if (i < b->n_free && b->free_spans[i - 1].offset + b->free_spans[i - 1].size == b->free_spans[i].offset)
      {
         b->free_spans[i - 1].size += b->free_spans[i].size;
         memmove(&b->free_spans[i], &b->free_spans[i + 1], (b->n_free - i - 1) * sizeof(vkr_span));
         b->n_free--;
      }
      return;
   }
   if (i < b->n_free && offset + size == b->free_spans[i].offset)
   {
      b->free_spans[i].offset = offset;
      b->free_spans[i].size += size;
      return;
   }
   if (b->n_free >= MAX_SPANS)
      return; /* lost until the context goes: the list cannot hold it */
   memmove(&b->free_spans[i + 1], &b->free_spans[i], (b->n_free - i) * sizeof(vkr_span));
   b->free_spans[i].offset = offset;
   b->free_spans[i].size = size;
   b->n_free++;
}

static int mem_alloc(vkr_renderer *r, const VkMemoryRequirements *req, VkMemoryPropertyFlags want, vkr_alloc *a)
{
   int type = find_memory_type(r, req->memoryTypeBits, want);
   unsigned i;
   VkDeviceSize block_size = BLOCK_BYTES;

   if (type < 0)
      return 0;
   for (i = 0; i < r->n_blocks; i++)
   {
      if (r->blocks[i].type != (uint32_t)type)
         continue;
      if (block_take(&r->blocks[i], req->size, req->alignment, &a->offset))
      {
         a->block = (int)i;
         a->size = req->size;
         return 1;
      }
   }
   if (req->size > block_size)
      block_size = req->size;
   i = (unsigned)block_add(r, (uint32_t)type, block_size);
   if ((int)i < 0 || !block_take(&r->blocks[i], req->size, req->alignment, &a->offset))
      return 0;
   a->block = (int)i;
   a->size = req->size;
   return 1;
}

/* ---- the frame ---- */
unsigned long long pow2_rz[5];   /* new descriptor sets, real texture_params, values_at, values_at in ns, values_off */
P2D(static inline unsigned long long rz_ns(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
})

static unsigned long long zeit_jetzt(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000000ULL + (unsigned long long)ts.tv_nsec / 1000ULL;
}

static void wait_serial(vkr_renderer *r, uint32_t serial)
{
   unsigned i;
   if (!serial)
      return;
   i = serial % MAX_SUBMITS;
   if (r->fence_serial[i] != serial)
      return; /* that fence has been reused, so it has signalled */
   F(WaitForFences)(r->device, 1, &r->fences[i], VK_TRUE, ~(uint64_t)0);
}

static void retire(vkr_renderer *r, vkr_frame *f, unsigned i)
{
   vkr_garbage *g = &f->garbage[i];
   switch (g->kind)
   {
      case G_IMAGE:  F(DestroyImage)(r->device, (VkImage)(uintptr_t)g->handle, NULL); break;
      case G_VIEW:   F(DestroyImageView)(r->device, (VkImageView)(uintptr_t)g->handle, NULL); break;
      case G_FB:     F(DestroyFramebuffer)(r->device, (VkFramebuffer)(uintptr_t)g->handle, NULL); break;
      case G_BUFFER: F(DestroyBuffer)(r->device, (VkBuffer)(uintptr_t)g->handle, NULL); break;
      case G_MEMORY: F(FreeMemory)(r->device, (VkDeviceMemory)(uintptr_t)g->handle, NULL); break;
      default: break;
   }
   if (g->alloc.block >= 0)
      block_give(&r->blocks[g->alloc.block], g->alloc.offset, g->alloc.size);
}

static void trash(vkr_renderer *r, int kind, uint64_t handle, const vkr_alloc *alloc)
{
   vkr_frame *f = r->f;
   vkr_garbage *g;

   if (!f)
      f = &r->frames[0];
   if (f->n_garbage >= MAX_GARBAGE)
   {
      /* the list is full: what it holds retires now, once the GPU is done */
      unsigned i;
      F(DeviceWaitIdle)(r->device);
      for (i = 0; i < f->n_garbage; i++)
         retire(r, f, i);
      f->n_garbage = 0;
   }
   g = &f->garbage[f->n_garbage++];
   g->kind = kind;
   g->handle = handle;
   if (alloc)
      g->alloc = *alloc;
   else
      g->alloc.block = -1;
}

static void begin_cmds(vkr_renderer *r)
{
   VkCommandBufferBeginInfo info;
   vkr_frame *f = r->f;

   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   r->cmd  = f->cmd[f->n_cmd];
   r->xfer = f->xfer[f->n_cmd];
   F(BeginCommandBuffer)(r->cmd, &info);
   F(BeginCommandBuffer)(r->xfer, &info);
   r->xfer_open = 0;
   r->dirty = D_ALL;
   r->bound_pipe = VK_NULL_HANDLE;
   r->bound_topo = -1;
   r->eds_sent[0] = r->eds_sent[1] = r->eds_sent[2] = r->eds_sent[3] = r->eds_sent[4] = -1;
   r->bound_set = VK_NULL_HANDLE;
   r->push_clip_sent = -1;
   r->push_jitter_sent = 0;
   r->vb_valid = r->ib_valid = 0;
   f->n_cmd++;
}

static int vs_an(void)
{
   return 1;
}
void vkr_present_nach(vkr_renderer *r);
static void frame_begin(vkr_renderer *r)
{
   vkr_frame *f;
   unsigned i;

   /* in case there is a new task before the last frame was submitted */
   if (r->vs_offen) { vkr_present_nach(r); }
   if (r->frame_open)
      return;
   { r->vk->wait_sync_index(r->vk->handle); }
   r->sync_index = r->vk->get_sync_index(r->vk->handle);
   if (r->sync_index >= r->n_frames)
      r->sync_index = 0;
   /* sync_index only changes with video_cb. With the graphics thread frame N+1 often starts before
    * N is shown and would have to wait for the GPU to finish it. So go round instead, N+1 takes the
    * slot of N-2. This is safe because its fence is still waited for, and RetroArch has already
    * moved on to N-1. */
   {
      extern int pow2_glf_frei4(void) __attribute__((weak)); static unsigned pr_letzt;
      if (pow2_glf_frei4 && pow2_glf_frei4() && r->n_frames >= 3) { r->sync_index = (pr_letzt + 1) % r->n_frames; }
      pr_letzt = r->sync_index;
   }
   f = &r->frames[r->sync_index];
   wait_serial(r, f->last_serial);
   for (i = 0; i < f->n_garbage; i++)
      retire(r, f, i);
   f->n_garbage = 0;
   F(ResetCommandPool)(r->device, f->pool, 0);
   F(ResetDescriptorPool)(r->device, f->dpool, 0);
   f->n_cmd = 0;
   f->n_sets = 0;
   f->ring_at = r->vf_modus ? RING_BYTES / 2 : 0;
   r->desc_stamp++;
   r->slot_gen++;
   r->f = f;
   r->frame_open = 1;
   r->frame_nr++;
   begin_cmds(r);
   r->serial++;
}

/* outputs, window passes, those covered later, outputs without a window pass, with 1, 2, 3-4, 5 or
 * more */
static void end_pass(vkr_renderer *r)
{
   if (!r->pass_open)
   {
      return;
   }
   /* passes by size: large (250000 pixels or more), small, large with at most 1 draw, small with at
    * most 1 draw, kpx large, kpx small */
   F(CmdEndRenderPass)(r->cmd);
   /* mark passes with at most one draw */
   r->pass_open = 0;
}

/* Sends what is recorded. Returns its fence's serial. */
/* how busy the GPU still is with the previous frame, 0..256 */
volatile unsigned pow2_gpu_rueck;
static uint32_t submit(vkr_renderer *r)
{
   vkr_frame *f = r->f;
   VkSubmitInfo si;
   VkCommandBuffer cmds[2];
   unsigned idx = r->serial % MAX_SUBMITS;
   uint32_t done = r->serial;

   { end_pass(r); }
   F(EndCommandBuffer)(r->cmd);
   F(EndCommandBuffer)(r->xfer);
   cmds[0] = r->xfer;
   cmds[1] = r->cmd;

   static uint32_t gr_vor;   /* number of the previous submit (serial goes up twice per frame) */
   if (gr_vor)
   {  /* Is the GPU still busy with the previous frame? Average over ~16 submits, 0..256, used by GlFaden.c. */
      const unsigned vi_ = gr_vor % MAX_SUBMITS; unsigned q_ = pow2_gpu_rueck;
      q_ -= (q_ + 8) >> 4;
      if (r->fence_serial[vi_] == gr_vor && F(GetFenceStatus)(r->device, r->fences[vi_]) == VK_NOT_READY)
         q_ += 16;
      pow2_gpu_rueck = q_ > 256 ? 256 : q_;
   }
   /* The Mali kernel driver keeps 64-80 MB of address space per open submit and only has 1 GB,
    * more than about 16 at once can hang it. Wait for the submit 8 before this one. */
   {
      static unsigned fl_warte, fl_log;
      if (r->serial > (uint32_t)8)
      {
         const uint32_t alt = r->serial - (uint32_t)8; const unsigned ai = alt % MAX_SUBMITS;
         if (r->fence_serial[ai] == alt && F(GetFenceStatus)(r->device, r->fences[ai]) == VK_NOT_READY)
         {
            F(WaitForFences)(r->device, 1, &r->fences[ai], VK_TRUE, ~(uint64_t)0);
            if ((++fl_warte & (fl_warte - 1)) == 0 || fl_warte - fl_log >= 600) { fl_log = fl_warte; }
         }
      }
   }
   if (r->fence_serial[idx])
   {
      F(WaitForFences)(r->device, 1, &r->fences[idx], VK_TRUE, ~(uint64_t)0);
   }
   F(ResetFences)(r->device, 1, &r->fences[idx]);
   r->fence_serial[idx] = r->serial; gr_vor = r->serial;

   memset(&si, 0, sizeof(si));
   si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
   si.commandBufferCount = r->xfer_open ? 2 : 1;
   si.pCommandBuffers = r->xfer_open ? cmds : &cmds[1];
   { extern unsigned pow2_fs_draws; pow2_fs_draws = 0; }
   r->vk->lock_queue(r->vk->handle);
   F(QueueSubmit)(r->vk->queue, 1, &si, r->fences[idx]);
   r->vk->unlock_queue(r->vk->handle);
   f->last_serial = r->serial;
   r->serial++;
   return done;
}

static void flush(vkr_renderer *r)
{
   submit(r);
   if (r->f->n_cmd >= MAX_SUBMITS)
   {
      /* out of command buffers for this frame: the GPU catches up */
      uint32_t last = r->f->last_serial;
      wait_serial(r, last);
      F(ResetCommandPool)(r->device, r->f->pool, 0);
      r->f->n_cmd = 0;
   }
   begin_cmds(r);
}

static VkCommandBuffer xfer_cmd(vkr_renderer *r)
{
   r->xfer_open = 1;
   return r->xfer;
}

/* ---- ring ---- */
static void ringfix_lesen(vkr_renderer *r)
{
   if (r->ringfix < 0)
   {
      r->ringfix = 1;
   }
}

static void *ring_reserve(vkr_renderer *r, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *offset)
{
   vkr_frame *f;
   VkDeviceSize at;

   frame_begin(r);
   f = r->f;
   at = (f->ring_at + align - 1) & ~(align - 1);
   if (at + bytes > RING_BYTES)
   {
      /* more than a frame's worth: everything recorded runs first */
      uint32_t last;
      flush(r);
      last = f->last_serial;
      wait_serial(r, last);
      at = r->vf_modus ? RING_BYTES / 2 : 0;
      ringfix_lesen(r);
      if (r->ringfix)
         r->slot_gen++;   /* the old uniform slots may be overwritten from now on */
      r->ring_umlauf++;
   }
   f->ring_at = at + bytes;
   *offset = at;
   return f->ring_map + at;
}

/* ---- images ---- */
static void tief_transfer_loeschen(vkr_renderer *r, vkr_image *i)
{  /* do the pending clear outside of a pass (the image is about to be read or copied) */
   VkImageSubresourceRange range; VkClearDepthStencilValue v;
   if (r->tief_offen && i == &r->images[r->tief_offen] && r->tief_teil_n)
   {  /* only the whole image can be cleared outside of a pass */
   }
   r->tief_offen = 0; r->tief_teil_n = 0;
   { end_pass(r); }
   image_barrier(r, r->cmd, i->image, aspect_of(i), i->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   i->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   memset(&range, 0, sizeof(range));
   range.aspectMask = aspect_of(i);
   range.levelCount = VK_REMAINING_MIP_LEVELS;
   range.layerCount = 1;
   v.depth = 1.f; v.stencil = 0;
   F(CmdClearDepthStencilImage)(r->cmd, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
}
/* New color targets aren't cleared at once, only marked as fresh. The first pass clears them with
 * loadOp CLEAR or ClearAttachments, any other first use does the clear before. Saves a transfer
 * clear and a load per new target. Counters: new, by loadOp, by ClearAttachments, by transfer, kpx. */
static int s_fl_pass;   /* begin_pass has a fresh color target, it still has to be cleared in the pass */
static void frisch_nullen(vkr_renderer *r, VkCommandBuffer cmd, vkr_image *i)
{  /* clear like image_create does, the caller has ended the pass */
   VkImageSubresourceRange range; VkClearColorValue c;
   i->frisch = 0;
   memset(&range, 0, sizeof(range));
   range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   range.levelCount = VK_REMAINING_MIP_LEVELS;
   range.layerCount = 1;
   memset(&c, 0, sizeof(c));
   image_barrier(r, cmd, i->image, VK_IMAGE_ASPECT_COLOR_BIT, i->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   F(CmdClearColorImage)(cmd, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
   /* like image_create, the caller does the next barrier */
   image_barrier(r, cmd, i->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   i->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}
static void ensure_layout(vkr_renderer *r, vkr_image *i, VkImageLayout l)
{
   if (r->tief_offen && i == &r->images[r->tief_offen] && l != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
      tief_transfer_loeschen(r, i);
   if (i->frisch) { { end_pass(r); } frisch_nullen(r, r->cmd, i); }   /* the first use isn't a draw pass */
   if (i->layout == l)
      return;
   { end_pass(r); }
   image_barrier(r, r->cmd, i->image, aspect_of(i), i->layout, l);
   i->layout = l;
}

static void fbo_reset(vkr_renderer *r, vkr_fbo *f);
static void end_pass(vkr_renderer *r);

/* A framebuffer object holds the image's view: it has to be built again */
static void forget_framebuffers_of(vkr_renderer *r, const vkr_image *i)
{
   unsigned h = (unsigned)(i - r->images);
   unsigned f;
   if (!i->attached)
      return;
   for (f = 1; f < MAX_FBOS; f++)
      if (r->fbos[f].live && (r->fbos[f].color == h || r->fbos[f].depth == h || r->fbos[f].resolve_dst == h))
      {
         if (f == r->draw_fbo || (r->pass_open && f == r->pass_fbo))
            { end_pass(r); }
         fbo_reset(r, &r->fbos[f]);
      }
}

static void destroy_image_now(vkr_renderer *r, vkr_image *i)
{
   i->frisch = 0;
   forget_framebuffers_of(r, i);
   if (i->view != VK_NULL_HANDLE)
      trash(r, G_VIEW, (uint64_t)(uintptr_t)i->view, NULL);
   if (i->image != VK_NULL_HANDLE)
      trash(r, G_IMAGE, (uint64_t)(uintptr_t)i->image, &i->alloc);
   i->view = VK_NULL_HANDLE;
   i->image = VK_NULL_HANDLE;
}

/* The formats drawn into; the others are cleared as transfers */
static int color_attachable(int fmt)
{
   return fmt == VKR_FMT_RGBA8 || fmt == VKR_FMT_RGB8 || fmt == VKR_FMT_R8;
}

/* clears of new images: number, kpx */
static int s_fl_ok;   /* image_create may mark the image as fresh */
static int s_fl_dummy;   /* never for the dummy images, they are sampled without ensure_layout */
static int image_create(vkr_renderer *r, vkr_image *i, int fmt, unsigned samples,
      unsigned w, unsigned h, unsigned levels)
{
   VkImageCreateInfo info;
   VkImageViewCreateInfo view;
   VkMemoryRequirements req;
   VkFormat format = to_vk_format(r, fmt);
   int depth = fmt == VKR_FMT_DEPTH;

   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.imageType = VK_IMAGE_TYPE_2D;
   info.format = format;
   info.extent.width = w;
   info.extent.height = h;
   info.extent.depth = 1;
   info.mipLevels = levels;
   info.arrayLayers = 1;
   info.samples = (VkSampleCountFlagBits)(samples ? samples : 1);
   info.tiling = VK_IMAGE_TILING_OPTIMAL;
   info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (depth)
      info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   else if (color_attachable(fmt))
      info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   if (fmt == VKR_FMT_R32F && r->caps.storage_images)
      info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
   info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
   info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

   if (F(CreateImage)(r->device, &info, NULL, &i->image) != VK_SUCCESS)
   {
      i->image = VK_NULL_HANDLE;
      return 0;
   }
   F(GetImageMemoryRequirements)(r->device, i->image, &req);
   if (!mem_alloc(r, &req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &i->alloc)
         || F(BindImageMemory)(r->device, i->image, r->blocks[i->alloc.block].mem, i->alloc.offset) != VK_SUCCESS)
   {
      F(DestroyImage)(r->device, i->image, NULL);
      i->image = VK_NULL_HANDLE;
      return 0;
   }

   memset(&view, 0, sizeof(view));
   view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   view.image = i->image;
   view.viewType = VK_IMAGE_VIEW_TYPE_2D;
   view.format = format;
   view.components.r = VK_COMPONENT_SWIZZLE_R;
   view.components.g = VK_COMPONENT_SWIZZLE_G;
   view.components.b = VK_COMPONENT_SWIZZLE_B;
   view.components.a = VK_COMPONENT_SWIZZLE_A;
   if (fmt == VKR_FMT_RGB8)
      view.components.a = VK_COMPONENT_SWIZZLE_ONE;
   if (fmt == VKR_FMT_RGBA4)
   {
      /* R4G4B4A4 is not mandatory; this one is, and swizzling it reads
       * the same bits */
      view.components.r = VK_COMPONENT_SWIZZLE_B;
      view.components.b = VK_COMPONENT_SWIZZLE_R;
   }
   switch (fmt)
   {
      case VKR_FMT_L8:
         view.components.g = view.components.b = VK_COMPONENT_SWIZZLE_R;
         view.components.a = VK_COMPONENT_SWIZZLE_ONE;
         break;
      case VKR_FMT_I8:
         view.components.g = view.components.b = view.components.a = VK_COMPONENT_SWIZZLE_R;
         break;
      case VKR_FMT_LA8:
         view.components.g = view.components.b = VK_COMPONENT_SWIZZLE_R;
         view.components.a = VK_COMPONENT_SWIZZLE_G;
         break;
      case VKR_FMT_ARGB4444:
         /* A R G B from the top nibble down: the format's B G R A */
         view.components.r = VK_COMPONENT_SWIZZLE_G;
         view.components.g = VK_COMPONENT_SWIZZLE_R;
         view.components.b = VK_COMPONENT_SWIZZLE_A;
         view.components.a = VK_COMPONENT_SWIZZLE_B;
         break;
      default:
         break;
   }
   view.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
   view.subresourceRange.levelCount = levels;
   view.subresourceRange.layerCount = 1;
   if (F(CreateImageView)(r->device, &view, NULL, &i->view) != VK_SUCCESS)
   {
      i->view = VK_NULL_HANDLE;
      return 0;
   }

   i->format = format;
   i->w = (uint16_t)w;
   i->h = (uint16_t)h;
   i->samples = (uint8_t)(samples ? samples : 1);
   i->levels = (uint8_t)levels;
   i->is_depth = (uint8_t)depth;
   i->fmt = fmt;
   i->layout = VK_IMAGE_LAYOUT_UNDEFINED;
   i->used_serial = 0;

   /* a texture is never garbage until written: zero it, on the side */
   i->frisch = 0;
   {
      int fl = s_fl_ok; s_fl_ok = 0;
      if (fl && !depth && i->samples <= 1 && levels <= 1 && color_attachable(fmt))
         /* cleared with the first pass or use */
         { i->frisch = 1; return 1; }
      }
   frame_begin(r);
   image_barrier(r, xfer_cmd(r), i->image, aspect_of(i), VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   {
      VkImageSubresourceRange range;
      memset(&range, 0, sizeof(range));
      range.aspectMask = aspect_of(i);
      range.levelCount = VK_REMAINING_MIP_LEVELS;
      range.layerCount = 1;
      if (depth)
      {
         VkClearDepthStencilValue v;
         v.depth = 0.f;
         v.stencil = 0;
         F(CmdClearDepthStencilImage)(r->xfer, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
      }
      else if (samples <= 1)
      {
         VkClearColorValue c;
         memset(&c, 0, sizeof(c));
         F(CmdClearColorImage)(r->xfer, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
      }
   }
   image_barrier(r, r->xfer, i->image, aspect_of(i), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   i->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   return 1;
}

unsigned vkr_texture_new(vkr_renderer *r)
{
   unsigned h;
   vkr_image *i;
   if (!r->n_image_free)
      return 0;
   h = r->image_free[--r->n_image_free];
   i = &r->images[h];
   i->live = 1;
   i->attached = 0;
   i->gen++;
   i->sampler = VK_NULL_HANDLE;
   i->mag = i->min = i->mip = VKR_FILTER_NEAREST;
   i->wrap_s = i->wrap_t = VKR_WRAP_CLAMP;
   i->max_lod = 1000.f;
   i->aniso = 0.f;
   return h;
}


void vkr_texture_delete(vkr_renderer *r, unsigned h)
{
   vkr_image *i;
   unsigned u;
   if (!r || !h || h >= MAX_IMAGES || !r->images[h].live)   /* g_r is NULL after destroy */
      return;
   if (r->tief_offen == h) r->tief_offen = 0;
   i = &r->images[h];
   destroy_image_now(r, i);
   if (i->attached)
   {
      unsigned f;
      for (f = 1; f < MAX_FBOS; f++)
      {
         if (r->fbos[f].color == h)
            r->fbos[f].color = 0;
         if (r->fbos[f].depth == h)
            r->fbos[f].depth = 0;
      }
   }
   i->live = 0;
   {  extern int pow2_tv_an;   /* the GL thread manages the free list now */
      if (!pow2_tv_an) r->image_free[r->n_image_free++] = h; }
   for (u = 0; u < VKR_BIND_COUNT; u++)
      if (r->bound[u] == h)
         r->bound[u] = 0;
}

/* The GL thread hands out texture handles itself instead of waiting for texture_new. vf_start
 * copies the free list before the worker starts, the worker activates the handles in order
 * (vkri_tv_new_at), and vf_stopp writes the list back. */
int pow2_tv_an;
unsigned vkri_tv_max(void) { return MAX_IMAGES; }
unsigned vkri_tv_kopie(vkr_renderer *r, uint32_t *st, unsigned char *live)
{
   unsigned k;
   for (k = 0; k < r->n_image_free; k++) st[k] = r->image_free[k];
   for (k = 0; k < MAX_IMAGES; k++) live[k] = r->images[k].live ? 1 : 0;
   return r->n_image_free;
}
void vkri_tv_zurueck(vkr_renderer *r, const uint32_t *st, unsigned n)
{
   unsigned k;
   for (k = 0; k < n; k++) r->image_free[k] = st[k];
   r->n_image_free = n;
}
void vkri_tv_new_at(vkr_renderer *r, unsigned h)
{
   vkr_image *i = &r->images[h];
   i->live = 1;
   i->attached = 0;
   i->gen++;
   i->sampler = VK_NULL_HANDLE;
   i->mag = i->min = i->mip = VKR_FILTER_NEAREST;
   i->wrap_s = i->wrap_t = VKR_WRAP_CLAMP;
   i->max_lod = 1000.f;
   i->aniso = 0.f;
}

static void upload(vkr_renderer *r, vkr_image *i, unsigned level, unsigned x, unsigned y,
      unsigned w, unsigned h, const void *data, size_t bytes)
{
   VkDeviceSize offset;
   VkBufferImageCopy c;
   VkCommandBuffer cmd;
   int in_this_cmd = i->used_serial == r->serial;
   const uint8_t *from = (const uint8_t*)data;

   /* decoded in place: it is in the ring already */
   if (from >= r->f->ring_map && from < r->f->ring_map + RING_BYTES)
      offset = (VkDeviceSize)(from - r->f->ring_map);
   else
      memcpy(ring_reserve(r, bytes, 16, &offset), data, bytes);

   memset(&c, 0, sizeof(c));
   c.bufferOffset = offset;
   c.imageSubresource.aspectMask = aspect_of(i);
   c.imageSubresource.mipLevel = level;
   c.imageSubresource.layerCount = 1;
   c.imageOffset.x = (int)x;
   c.imageOffset.y = (int)y;
   c.imageExtent.width = w;
   c.imageExtent.height = h;
   c.imageExtent.depth = 1;

   /* Not read yet by what is being recorded: it goes ahead of it, and the
    * render pass stays open. */
   if (in_this_cmd)
   {
      { end_pass(r); }
      cmd = r->cmd;
   }
   else
      cmd = xfer_cmd(r);
   if (i->frisch) frisch_nullen(r, cmd, i);   /* partial upload, the rest has to be 0 */
   image_barrier(r, cmd, i->image, aspect_of(i), i->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   F(CmdCopyBufferToImage)(cmd, r->f->ring, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
   image_barrier(r, cmd, i->image, aspect_of(i), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   i->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}


void vkr_texture_init(vkr_renderer *r, unsigned h, int fmt, unsigned samples,
      unsigned w, unsigned hgt, unsigned level, unsigned levels, const void *data, size_t data_bytes)
{
   vkr_image *i;

   if (!r || !h || h >= MAX_IMAGES)
      return;
   if (r->tief_offen == h && data && data_bytes) r->tief_offen = 0;   /* the content is overwritten anyway */
   i = &r->images[h];
   frame_begin(r);
   if (samples > 1)
      samples = r->cfg.msaa > 1 ? (unsigned)r->cfg.msaa : 1;
   if (level == 0 && (i->image == VK_NULL_HANDLE || i->w != w || i->h != hgt
            || i->fmt != fmt || i->samples != (samples ? samples : 1) || i->levels != levels))
   {
      if (r->tief_offen == h) r->tief_offen = 0;   /* only drop it for a new image */
      destroy_image_now(r, i);
      s_fl_ok = !(data && data_bytes) && !s_fl_dummy;   /* only for pure targets */
      if (!image_create(r, i, fmt, samples, w, hgt, levels ? levels : 1))
         { s_fl_ok = 0; return; }
      /* new VkImage, new generation. Otherwise the descriptor cache would return the old view. */
      i->gen++;
   }
   if (data && data_bytes)
      upload(r, i, level, 0, 0, w, hgt, data, data_bytes);
}

void *vkr_texture_lend(vkr_renderer *r, size_t bytes)
{
   VkDeviceSize offset;
   /* one texture must not be able to end the frame's ring early */
   if (bytes > RING_BYTES / 4)
      return NULL;
   frame_begin(r);
   return ring_reserve(r, bytes, 16, &offset);
}

void vkr_texture_update(vkr_renderer *r, unsigned h, unsigned level,
      unsigned x, unsigned y, unsigned w, unsigned hgt, const void *data, size_t data_bytes)
{
   vkr_image *i;
   if (!h || h >= MAX_IMAGES)
      return;
   i = &r->images[h];
   if (i->image == VK_NULL_HANDLE || !data)
      return;
   frame_begin(r);
   upload(r, i, level, x, y, w, hgt, data, data_bytes);
}

static VkSampler get_sampler(vkr_renderer *r, int mag, int min, int mip_linear, int wrap_s, int wrap_t,
      float max_lod, float aniso)
{
   uint32_t key = (uint32_t)(mag | min << 1 | mip_linear << 2 | wrap_s << 3 | wrap_t << 5);
   VkSamplerCreateInfo info;
   vkr_sampler_entry *e;
   unsigned i;
   static const VkSamplerAddressMode modes[3] = {
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
   };

   for (i = 0; i < r->n_samplers; i++)
      if (r->samplers[i].key == key && r->samplers[i].max_lod == max_lod && r->samplers[i].aniso == aniso)
         return r->samplers[i].s;
   if (r->n_samplers >= MAX_SAMPLERS) {
      return r->samplers[0].s; }
   e = &r->samplers[r->n_samplers];
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
   info.magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
   info.minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
   info.mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
   info.addressModeU = modes[wrap_s];
   info.addressModeV = modes[wrap_t];
   info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   info.anisotropyEnable = aniso > 1.f ? VK_TRUE : VK_FALSE;
   info.maxAnisotropy = aniso > 1.f ? aniso : 1.f;
   info.maxLod = max_lod;
   if (F(CreateSampler)(r->device, &info, NULL, &e->s) != VK_SUCCESS)
      return r->samplers[0].s;
   e->key = key;
   e->max_lod = max_lod;
   e->aniso = aniso;
   r->n_samplers++;
   return e->s;
}

/* What is passed as VKR_KEEP, or a negative limit, stays as it was. */
void vkr_texture_params(vkr_renderer *r, unsigned h, int mag, int min, int mip_linear,
      int wrap_s, int wrap_t, float max_lod, float anisotropy)
{
   vkr_image *i;
   if (!h || h >= MAX_IMAGES)
      return;
   i = &r->images[h];
   /* GLideN64 calls this on every texture activation. If nothing has changed, return at once and
    * keep the descriptor cache valid. */
   {
      static int an = 1;
      if (an && i->sampler != VK_NULL_HANDLE
            && (mag == VKR_KEEP || i->mag == mag) && (min == VKR_KEEP || i->min == min)
            && (mip_linear == VKR_KEEP || i->mip == mip_linear) && (wrap_s == VKR_KEEP || i->wrap_s == wrap_s)
            && (wrap_t == VKR_KEEP || i->wrap_t == wrap_t) && (max_lod < 0.f || i->max_lod == max_lod)
            && (anisotropy < 0.f || i->aniso == anisotropy))
      {
         return;
      }
   }
   if (mag != VKR_KEEP)
      i->mag = mag;
   if (min != VKR_KEEP)
      i->min = min;
   if (mip_linear != VKR_KEEP)
      i->mip = mip_linear;
   if (wrap_s != VKR_KEEP)
      i->wrap_s = wrap_s;
   if (wrap_t != VKR_KEEP)
      i->wrap_t = wrap_t;
   if (max_lod >= 0.f)
      i->max_lod = max_lod;
   if (anisotropy >= 0.f)
      i->aniso = anisotropy;
   i->sampler = get_sampler(r, i->mag, i->min, i->mip, i->wrap_s, i->wrap_t, i->max_lod, i->aniso);
   i->gen++;
}

void vkr_bind(vkr_renderer *r, unsigned unit, unsigned h)
{
   if (unit < VKR_BIND_COUNT)
      r->bound[unit] = h;
}

void vkr_bind_image(vkr_renderer *r, unsigned unit, unsigned h)
{
   vkr_bind(r, unit, h);
}

/* ---- framebuffers ---- */
unsigned vkr_fbo_new(vkr_renderer *r)
{
   unsigned h;
   if (!r->n_fbo_free)
      return 0;
   h = r->fbo_free[--r->n_fbo_free];
   memset(&r->fbos[h], 0, sizeof(vkr_fbo));
   r->fbos[h].live = 1;
   return h;
}

static void fbo_reset(vkr_renderer *r, vkr_fbo *f)
{
   if (f->fb != VK_NULL_HANDLE)
      trash(r, G_FB, (uint64_t)(uintptr_t)f->fb, NULL);
   f->fb = VK_NULL_HANDLE;
   if (f->resolve_fb != VK_NULL_HANDLE)
      trash(r, G_FB, (uint64_t)(uintptr_t)f->resolve_fb, NULL);
   f->resolve_fb = VK_NULL_HANDLE;
   f->resolve_dst = 0;
}

void vkr_fbo_delete(vkr_renderer *r, unsigned h)
{
   if (!h || h >= MAX_FBOS || !r->fbos[h].live)
      return;
   if (r->pass_open && r->pass_fbo == h)   /* only end the pass of the deleted target */
      { end_pass(r); }
   if (r->draw_fbo == h)
      r->draw_fbo = 0;   /* the pass of this target was ended above, a pass of another target stays open */
   fbo_reset(r, &r->fbos[h]);
   r->fbos[h].live = 0;
   r->fbo_free[r->n_fbo_free++] = h;
}

void vkr_fbo_bind(vkr_renderer *r, int read, int draw, unsigned h)
{
   if (read)
      r->read_fbo = h;
   if (draw && r->draw_fbo != h)
   {
      if (!r->pass_open) { end_pass(r); }
      /* Submit early on a target change if there are enough draws since the last submit, so the
       * GPU can start while the CPU is still working on the list. Not if the command buffers run
       * low, flush would have to wait then. */
      {
         static int fs = -1;
         extern unsigned pow2_fs_draws;
         static unsigned long long fz;
         /* off when the output image is handed over late, 50 otherwise */
         if (fs < 0) { fs = (vs_an() ? 0 : 50);   /* an early submit would remove the overlap of CPU and GPU */ }
         if (fs > 0 && r->f && r->frame_open && pow2_fs_draws >= (unsigned)fs && r->f->n_cmd + 8 < MAX_SUBMITS) {
            flush(r); pow2_fs_draws = 0;
            fz++;
         }
      }
      r->draw_fbo = h;
      r->dirty |= D_VIEWPORT | D_SCISSOR;
   }
}

void vkr_fbo_color(vkr_renderer *r, unsigned fbo, unsigned tex)
{
   if (!fbo || fbo >= MAX_FBOS || r->fbos[fbo].color == tex)
      return;
   if (fbo == r->draw_fbo || (r->pass_open && fbo == r->pass_fbo))
      { end_pass(r); }
   r->fbos[fbo].color = tex;
   if (tex && tex < MAX_IMAGES)
      r->images[tex].attached = 1;
   fbo_reset(r, &r->fbos[fbo]);
}

void vkr_fbo_depth(vkr_renderer *r, unsigned fbo, unsigned tex)
{
   if (!fbo || fbo >= MAX_FBOS || r->fbos[fbo].depth == tex)
      return;
   if (fbo == r->draw_fbo || (r->pass_open && fbo == r->pass_fbo))
      { end_pass(r); }
   r->fbos[fbo].depth = tex;
   if (tex && tex < MAX_IMAGES)
      r->images[tex].attached = 1;
   fbo_reset(r, &r->fbos[fbo]);
}

/* do a pending full depth clear with loadOp CLEAR instead of loading and clearing */
static int get_render_pass(vkr_renderer *r, VkFormat color, VkFormat depth, uint32_t samples)
{
   VkAttachmentDescription att[2];
   VkAttachmentReference cref, dref;
   VkSubpassDescription sub;
   VkRenderPassCreateInfo info;
   unsigned i;
   unsigned n = 0;

   for (i = 0; i < r->n_rps; i++)
      if (r->rps[i].color == color && r->rps[i].depth == depth && r->rps[i].samples == samples)
         return (int)i;
   if (r->strict && r->prewarmed)
      abort(); /* tools/ci: a format prewarm does not cover */
   if (r->n_rps >= MAX_RPS)
      return -1;

   memset(att, 0, sizeof(att));
   memset(&sub, 0, sizeof(sub));
   memset(&info, 0, sizeof(info));
   cref.attachment = VK_ATTACHMENT_UNUSED;
   cref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   dref.attachment = VK_ATTACHMENT_UNUSED;
   dref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   if (color != VK_FORMAT_UNDEFINED)
   {
      att[n].format = color;
      att[n].samples = (VkSampleCountFlagBits)samples;
      att[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      att[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[n].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      att[n].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      cref.attachment = n++;
      sub.colorAttachmentCount = 1;
      sub.pColorAttachments = &cref;
   }
   if (depth != VK_FORMAT_UNDEFINED)
   {
      att[n].format = depth;
      att[n].samples = (VkSampleCountFlagBits)samples;
      att[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      att[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[n].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      att[n].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      dref.attachment = n++;
      sub.pDepthStencilAttachment = &dref;
   }
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
   info.attachmentCount = n;
   info.pAttachments = att;
   info.subpassCount = 1;
   info.pSubpasses = &sub;
   if (r->cfg.n64_depth_compare)
   {
      /* each draw reads the depth images the draws before it wrote */
      static VkSubpassDependency self;
      self.srcSubpass = 0;
      self.dstSubpass = 0;
      self.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      self.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      self.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      self.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      self.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
      info.dependencyCount = 1;
      info.pDependencies = &self;
   }
   if (F(CreateRenderPass)(r->device, &info, NULL, &r->rps[r->n_rps].rp) != VK_SUCCESS)
      return -1;
   r->rps[r->n_rps].rp_ro = VK_NULL_HANDLE;
   r->rps[r->n_rps].rp_tc = VK_NULL_HANDLE;
   r->rps[r->n_rps].rp_fc = VK_NULL_HANDLE;
   if (color != VK_FORMAT_UNDEFINED)
   {  /* compatible pass for the first use of a fresh target (only the color loadOp differs) */
      att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      if (F(CreateRenderPass)(r->device, &info, NULL, &r->rps[r->n_rps].rp_fc) != VK_SUCCESS)
         r->rps[r->n_rps].rp_fc = VK_NULL_HANDLE;
      att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   }
   if (depth != VK_FORMAT_UNDEFINED)
   {  /* compatible pass that clears the depth at the start (only the depth loadOp differs) */
      att[n - 1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      if (F(CreateRenderPass)(r->device, &info, NULL, &r->rps[r->n_rps].rp_tc) != VK_SUCCESS)
         r->rps[r->n_rps].rp_tc = VK_NULL_HANDLE;
      att[n - 1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   }
   if (depth != VK_FORMAT_UNDEFINED)
   {
      /* compatible with the pass above: the same framebuffers and pipelines */
      att[n - 1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      att[n - 1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      dref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      if (gliden64_vulkan_has_store_none())
         att[n - 1].storeOp = VK_ATTACHMENT_STORE_OP_NONE_KHR;
      if (F(CreateRenderPass)(r->device, &info, NULL, &r->rps[r->n_rps].rp_ro) != VK_SUCCESS)
      {
         F(DestroyRenderPass)(r->device, r->rps[r->n_rps].rp, NULL);
         if (r->rps[r->n_rps].rp_tc != VK_NULL_HANDLE) {
            F(DestroyRenderPass)(r->device, r->rps[r->n_rps].rp_tc, NULL);
            r->rps[r->n_rps].rp_tc = VK_NULL_HANDLE;
         }
         if (r->rps[r->n_rps].rp_fc != VK_NULL_HANDLE) {
            F(DestroyRenderPass)(r->device, r->rps[r->n_rps].rp_fc, NULL);
            r->rps[r->n_rps].rp_fc = VK_NULL_HANDLE;
         }
         return -1;
      }
   }
   r->rps[r->n_rps].color = color;
   r->rps[r->n_rps].depth = depth;
   r->rps[r->n_rps].samples = samples;
   return (int)r->n_rps++;
}

static void window_image(vkr_renderer *r, vkr_frame *f)
{
   VkImageCreateInfo info;
   VkImageViewCreateInfo view;
   VkMemoryRequirements req;
   VkMemoryAllocateInfo ma;
   int rp;

   if (f->win_image != VK_NULL_HANDLE && f->win_w == r->window_w && f->win_h == r->window_h)
      return;
   if (f->win_fb != VK_NULL_HANDLE)
      trash(r, G_FB, (uint64_t)(uintptr_t)f->win_fb, NULL);
   if (f->win_view != VK_NULL_HANDLE)
      trash(r, G_VIEW, (uint64_t)(uintptr_t)f->win_view, NULL);
   if (f->win_image != VK_NULL_HANDLE)
      trash(r, G_IMAGE, (uint64_t)(uintptr_t)f->win_image, NULL);
   if (f->win_mem != VK_NULL_HANDLE)
      trash(r, G_MEMORY, (uint64_t)(uintptr_t)f->win_mem, NULL);

   if (!r->window_w || !r->window_h)
   {
      r->window_w = 320;
      r->window_h = 240;
   }
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.imageType = VK_IMAGE_TYPE_2D;
   info.format = VK_FORMAT_R8G8B8A8_UNORM;
   info.extent.width = r->window_w ? r->window_w : 1;
   info.extent.height = r->window_h ? r->window_h : 1;
   info.extent.depth = 1;
   info.mipLevels = 1;
   info.arrayLayers = 1;
   info.samples = VK_SAMPLE_COUNT_1_BIT;
   info.tiling = VK_IMAGE_TILING_OPTIMAL;
   info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   F(CreateImage)(r->device, &info, NULL, &f->win_image);
   F(GetImageMemoryRequirements)(r->device, f->win_image, &req);
   memset(&ma, 0, sizeof(ma));
   ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   ma.allocationSize = req.size;
   ma.memoryTypeIndex = (uint32_t)find_memory_type(r, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   F(AllocateMemory)(r->device, &ma, NULL, &f->win_mem);
   F(BindImageMemory)(r->device, f->win_image, f->win_mem, 0);
   memset(&view, 0, sizeof(view));
   view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   view.image = f->win_image;
   view.viewType = VK_IMAGE_VIEW_TYPE_2D;
   view.format = info.format;
   view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   view.subresourceRange.levelCount = 1;
   view.subresourceRange.layerCount = 1;
   F(CreateImageView)(r->device, &view, NULL, &f->win_view);
   rp = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, 1);
   {
      VkFramebufferCreateInfo fbi;
      memset(&fbi, 0, sizeof(fbi));
      fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fbi.renderPass = r->rps[rp].rp;
      fbi.attachmentCount = 1;
      fbi.pAttachments = &f->win_view;
      fbi.width = info.extent.width;
      fbi.height = info.extent.height;
      fbi.layers = 1;
      F(CreateFramebuffer)(r->device, &fbi, NULL, &f->win_fb);
   }
   f->win_w = r->window_w;
   f->win_h = r->window_h;
   f->win_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

/* An image the draw also reads and writes as a storage image: it stays in
 * the general layout, which sampling it takes too */
static int storage_bound(const vkr_renderer *r, unsigned h)
{
   return r->cfg.n64_depth_compare && h
      && (r->bound[VKR_BIND_DEPTH_Z] == h || r->bound[VKR_BIND_DEPTH_DZ] == h);
}

/* A draw that samples its own depth attachment. The N64 read that image
 * through TMEM, as it was before the draw: the attachment stays read only
 * for it, and the draw does not write depth. */
static int samples_depth_attachment(const vkr_renderer *r)
{
   unsigned u, d;
   if (!r->draw_fbo)
      return 0;
   d = r->fbos[r->draw_fbo].depth;
   if (!d)
      return 0;
   for (u = VKR_BIND_TEX0; u < VKR_BIND_COUNT; u++)
      if (r->bound[u] == d && u != VKR_BIND_DEPTH_Z && u != VKR_BIND_DEPTH_DZ)
         return 1;
   return 0;
}

static void end_pass(vkr_renderer *r);

/* does an area of w x h cover the whole depth image d? */
static int tc2_deckt(unsigned w, unsigned h, const vkr_image *d, int idx)
{
   if (!d || ((!d->w || w >= d->w) && (!d->h || h >= d->h))) return 1;
   return 0;
}

/* do all pending rectangles fit into w x h? / clear exactly these in the open pass */
static int tief_teil_passt(const vkr_renderer *r, unsigned w, unsigned h)
{
   unsigned k;
   for (k = 0; k < r->tief_teil_n; k++)
   {
      const VkRect2D *t = &r->tief_teil[k].rect;
      if ((unsigned)t->offset.x + t->extent.width > w || (unsigned)t->offset.y + t->extent.height > h) return 0;
   }
   return 1;
}
static void tief_teil_jetzt(vkr_renderer *r, const VkClearRect *t, unsigned n)
{
   VkClearAttachment a;
   memset(&a, 0, sizeof(a));
   a.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   a.clearValue.depthStencil.depth = 1.f;
   F(CmdClearAttachments)(r->cmd, 1, &a, n, t);
}

/* The next pass reads its depth or not: an open pass of the other kind ends */
static void want_depth_ro(vkr_renderer *r, int ro)
{
   if (r->pass_open && r->pass_depth_ro != ro)
      { end_pass(r); }
   if (r->depth_ro != ro)
      r->dirty |= D_EDS;
   r->depth_ro = ro;
}

/* Everything the draw reads, in the layouts it reads them in. */
static void prepare_textures(vkr_renderer *r)
{
   unsigned u;
   for (u = VKR_BIND_TEX0; u < VKR_BIND_COUNT; u++)
   {
      vkr_image *i;
      unsigned h = r->bound[u];
      if (!h || h >= MAX_IMAGES)
         continue;
      i = &r->images[h];
      if (i->image == VK_NULL_HANDLE)
         continue;
      if (u == VKR_BIND_DEPTH_Z || u == VKR_BIND_DEPTH_DZ || storage_bound(r, h))
         ensure_layout(r, i, VK_IMAGE_LAYOUT_GENERAL);
      else if (r->depth_ro && h == r->fbos[r->draw_fbo].depth)
         ensure_layout(r, i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
      else
         ensure_layout(r, i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      i->used_serial = r->serial;
   }
}

/* N64 depth compare reads and writes its depth images in the fragment
 * shader: a draw sees what the draws before it wrote */
static void storage_barrier(vkr_renderer *r, int in_pass)
{
   VkMemoryBarrier mb;
   if (!r->storage_written)
      return;
   memset(&mb, 0, sizeof(mb));
   mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
   mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
   mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
   F(CmdPipelineBarrier)(r->cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
         in_pass ? VK_DEPENDENCY_BY_REGION_BIT : 0, 1, &mb, 0, NULL, 0, NULL);
   r->storage_written = 0;
}

static void clear_attachment(vkr_renderer *r, VkImageAspectFlags aspect, const VkClearValue *v, unsigned w, unsigned h);
static int begin_pass(vkr_renderer *r)
{
   VkRenderPassBeginInfo info;
   VkRenderPass rp;
   VkFramebuffer fb;
   unsigned w, h;
   vkr_frame *f = r->f;

   if (r->pass_open)
   {
      if (r->pass_fbo == r->draw_fbo)
         return 1;
      end_pass(r);   /* the new target is really used now */
   }
   memset(&info, 0, sizeof(info));
   if (r->draw_fbo == 0)
   {
      int idx;
      window_image(r, f);
      if (f->win_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
      {
         image_barrier(r, r->cmd, f->win_image, VK_IMAGE_ASPECT_COLOR_BIT, f->win_layout,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         f->win_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      }
      idx = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, 1);
      r->st.rp = (unsigned)idx;
      rp = r->rps[idx].rp;
      if (r->win_discard)
      /* Everything is covered, so don't load the old window content. The pass is compatible (only
       * the loadOp differs), framebuffer and pipelines stay valid. */
      {
         r->win_discard = 0;
         if (r->win_rp_discard == VK_NULL_HANDLE)
         {
            VkAttachmentDescription a;
            VkAttachmentReference c;
            VkSubpassDescription sp;
            VkRenderPassCreateInfo ci;
            memset(&a, 0, sizeof(a));
            memset(&sp, 0, sizeof(sp));
            memset(&ci, 0, sizeof(ci));
            a.format = VK_FORMAT_R8G8B8A8_UNORM; a.samples = VK_SAMPLE_COUNT_1_BIT;
            a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            c.attachment = 0; c.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sp.colorAttachmentCount = 1;
            sp.pColorAttachments = &c;
            ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            ci.attachmentCount = 1;
            ci.pAttachments = &a;
            ci.subpassCount = 1;
            ci.pSubpasses = &sp;
            if (r->cfg.n64_depth_compare)
            {  /* same self dependency as in get_render_pass, so it is compatible */
               static VkSubpassDependency self;
               self.srcSubpass = 0; self.dstSubpass = 0;
               self.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
               self.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
               self.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
               self.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
               self.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
               ci.dependencyCount = 1; ci.pDependencies = &self;
            }
            if (F(CreateRenderPass)(r->device, &ci, NULL, &r->win_rp_discard) != VK_SUCCESS)
               r->win_rp_discard = VK_NULL_HANDLE;
         }
         if (r->win_rp_discard != VK_NULL_HANDLE)
         {
            rp = r->win_rp_discard;
         }
      }
      fb = f->win_fb;
      w = f->win_w;
      h = f->win_h;
   }
   else
   {
      vkr_fbo *o = &r->fbos[r->draw_fbo];
      vkr_image *c = o->color ? &r->images[o->color] : NULL;
      vkr_image *d = o->depth ? &r->images[o->depth] : NULL;
      if (c && c->image == VK_NULL_HANDLE)
         c = NULL;
      if (d && d->image == VK_NULL_HANDLE)
         d = NULL;
      if (!c && !d)
         return 0;
      if (c && c->frisch && (o->fb == VK_NULL_HANDLE || (o->w == c->w && o->h == c->h)))
      /* The first pass on a fresh target clears it. If the framebuffer is smaller than the image,
       * ensure_layout does it by transfer. */
      {
         s_fl_pass = 1; c->frisch = 0;
      }
      if (c)
      {
         ensure_layout(r, c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         c->used_serial = r->serial;
      }
      if (d && r->tief_offen && o->depth == r->tief_offen)
      /* pending clear for this depth image: a read-only pass can't clear, so do it by transfer now.
       * Otherwise force a pass with depth. */
      {
         /* the pass is smaller than the depth image, clear all of it */
         if (r->depth_ro ||
             (c && !(r->tief_teil_n ? tief_teil_passt(r, c->w, c->h) : tc2_deckt(c->w, c->h, d, 1))))
            tief_transfer_loeschen(r, d);
      }
      if (d)
      {
         ensure_layout(r, d, r->depth_ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
               : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
         d->used_serial = r->serial;
      }
      if (o->fb == VK_NULL_HANDLE)
      {
         VkFramebufferCreateInfo fbi;
         VkImageView views[2];
         uint32_t n = 0;
         int idx = get_render_pass(r, c ? c->format : VK_FORMAT_UNDEFINED,
                                   d ? d->format : VK_FORMAT_UNDEFINED, c ? c->samples : d->samples);
         if (idx < 0)
         {  if (s_fl_pass) { s_fl_pass = 0; c->frisch = 1; }   /* no pass, the clear stays pending */
            return 0; }
         if (c)
            views[n++] = c->view;
         if (d)
            views[n++] = d->view;
         memset(&fbi, 0, sizeof(fbi));
         fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
         fbi.renderPass = r->rps[idx].rp;
         fbi.attachmentCount = n;
         fbi.pAttachments = views;
         fbi.width = c ? c->w : d->w;
         fbi.height = c ? c->h : d->h;
         fbi.layers = 1;
         if (F(CreateFramebuffer)(r->device, &fbi, NULL, &o->fb) != VK_SUCCESS)
         {  if (s_fl_pass) { s_fl_pass = 0; c->frisch = 1; }
            return 0; }
         o->rp = r->rps[idx].rp;
         o->rp_index = (uint32_t)idx;
         o->w = (uint16_t)fbi.width;
         o->h = (uint16_t)fbi.height;
      }
      r->st.rp = o->rp_index;
      rp = o->rp;
      if (r->depth_ro && d && r->rps[o->rp_index].rp_ro != VK_NULL_HANDLE)
         rp = r->rps[o->rp_index].rp_ro;
      fb = o->fb;
      w = o->w;
      h = o->h;
   }
   storage_barrier(r, 0);
   if (r->passbar < 0)
   {
      r->passbar = 1;
   }
   if (r->passbar)
   {
      VkMemoryBarrier pb;
      memset(&pb, 0, sizeof(pb));
      pb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
      pb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      pb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
      F(CmdPipelineBarrier)(
          r->cmd,
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          0, 1, &pb, 0, NULL, 0, NULL);
      r->passbar_n++;
   }
   info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   {  /* full pending depth clear for this target, use the pass with depth loadOp CLEAR (1.0) */
      static VkClearValue tc_cv[2];
      if (r->draw_fbo && r->draw_fbo < MAX_FBOS && r->tief_offen && !r->tief_teil_n && !r->depth_ro
            && r->fbos[r->draw_fbo].depth == r->tief_offen && rp == r->rps[r->fbos[r->draw_fbo].rp_index].rp
            && r->rps[r->fbos[r->draw_fbo].rp_index].rp_tc != VK_NULL_HANDLE
            && r->images[r->tief_offen].w >= w && r->images[r->tief_offen].h >= h)   /* too small, use the other path */
      {
         const vkr_rp *q = &r->rps[r->fbos[r->draw_fbo].rp_index];
         memset(tc_cv, 0, sizeof(tc_cv));
         tc_cv[q->color != VK_FORMAT_UNDEFINED ? 1 : 0].depthStencil.depth = 1.f;
         info.clearValueCount = q->color != VK_FORMAT_UNDEFINED ? 2 : 1;
         info.pClearValues = tc_cv;
         rp = q->rp_tc;
         r->tief_offen = 0;
      }
   }
   if (s_fl_pass)
   {  /* normal pass: use the one with color loadOp CLEAR, otherwise ClearAttachments after the start */
      static VkClearValue fl_cv[2];
      const vkr_rp *q = &r->rps[r->fbos[r->draw_fbo].rp_index];
      const vkr_image *c = &r->images[r->fbos[r->draw_fbo].color];
      if (rp == q->rp && q->rp_fc != VK_NULL_HANDLE && w == c->w && h == c->h)
      {
         memset(fl_cv, 0, sizeof(fl_cv));
         info.clearValueCount = 1;
         info.pClearValues = fl_cv;
         rp = q->rp_fc; s_fl_pass = 0;
      }
   }
   info.renderPass = rp;
   info.framebuffer = fb;
   info.renderArea.extent.width = w;
   info.renderArea.extent.height = h;
   F(CmdBeginRenderPass)(r->cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
   r->pass_open = 1;
   r->pass_fbo = r->draw_fbo;
   r->pass_frisch = 1;
   if (s_fl_pass)
   {  /* clear the whole color target with ClearAttachments, renderArea covers all of it */
      VkClearValue cv; memset(&cv, 0, sizeof(cv));
      clear_attachment(r, VK_IMAGE_ASPECT_COLOR_BIT, &cv, w, h);
      s_fl_pass = 0;
   }
   r->pass_px = w * h; r->pass_draws = 0;
   r->pass_depth_ro = r->depth_ro;
   if (r->tief_offen && r->draw_fbo && r->draw_fbo < MAX_FBOS &&
       r->fbos[r->draw_fbo].depth == r->tief_offen &&
       !r->pass_depth_ro) { /* do the pending depth clear as the first command of the new pass */
      VkClearValue cv;
      memset(&cv, 0, sizeof(cv));
      cv.depthStencil.depth = 1.f;
      if (r->tief_teil_n) { tief_teil_jetzt(r, r->tief_teil, r->tief_teil_n); r->tief_teil_n = 0; }
      else clear_attachment(r, VK_IMAGE_ASPECT_DEPTH_BIT, &cv, w, h);
      r->tief_offen = 0;
   }
   r->dirty |= D_VIEWPORT | D_SCISSOR;
   return 1;
}

static void framebuffer_height(const vkr_renderer *r, int *h)
{
   *h = (int)r->f->win_h;
}

static const VkBlendFactor blend_factors[12] = {
   VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
   VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
   VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_ALPHA,
   VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR
};


static void flush_dynamic(vkr_renderer *r)
{
   if (r->dirty & D_VIEWPORT)
   {
      VkViewport v = r->viewport;
      if (r->draw_fbo == 0)
      {
         /* the window is presented top-down: the N64's image is drawn with
          * GL's bottom-left origin everywhere else */
         int h;
         framebuffer_height(r, &h);
         v.y = (float)h - v.y;
         v.height = -v.height;
      }
      /* zero-sized in GL draws nothing: the scissor keeps that */
      if (v.width <= 0.f)
         v.width = 1.f;
      if (v.height == 0.f)
         v.height = 1.f;
      F(CmdSetViewport)(r->cmd, 0, 1, &v);
   }
   if (r->dirty & D_SCISSOR)
   {
      VkRect2D s = r->scissor;
      if (r->viewport.width <= 0.f || r->viewport.height <= 0.f)
      {
         s.offset.x = 0;
         s.offset.y = 0;
         s.extent.width = 0;
         s.extent.height = 0;
         F(CmdSetScissor)(r->cmd, 0, 1, &s);
         goto scissor_done;
      }
      if (!r->enable[VKR_CAP_SCISSOR])
      {
         s.offset.x = 0;
         s.offset.y = 0;
         s.extent.width = 32767;
         s.extent.height = 32767;
      }
      else if (r->draw_fbo == 0)
      {
         int h;
         framebuffer_height(r, &h);
         s.offset.y = h - (int)s.offset.y - (int)s.extent.height;
      }
      if (s.offset.x < 0)
      {
         if ((int)s.extent.width + s.offset.x < 0)
            s.extent.width = 0;
         else
            s.extent.width = (uint32_t)((int)s.extent.width + s.offset.x);
         s.offset.x = 0;
      }
      if (s.offset.y < 0)
      {
         if ((int)s.extent.height + s.offset.y < 0)
            s.extent.height = 0;
         else
            s.extent.height = (uint32_t)((int)s.extent.height + s.offset.y);
         s.offset.y = 0;
      }
      F(CmdSetScissor)(r->cmd, 0, 1, &s);
   }
scissor_done:
   if (r->dirty & D_BIAS)
   {
      int on = r->enable[VKR_CAP_POLY_OFFSET];
      static float db_mult = -1.f;   /* depth bias of decals (-3/-3) */
      static float du_mult = -1.f;   /* the constant part of it */
      if (db_mult < 0.f) { db_mult = 1.f;
                           du_mult = db_mult; }
      F(CmdSetDepthBias)(r->cmd, on ? r->bias_units * du_mult : 0.f, 0.f, on ? r->bias_factor * db_mult : 0.f);
   }
   if (r->dirty & D_BLEND)
      F(CmdSetBlendConstants)(r->cmd, r->blend_color);
   if (r->dirty & D_LINE)
      F(CmdSetLineWidth)(r->cmd, r->line_width);
   if ((r->dirty & D_EDS) && r->eds)
   {
      static const VkCullModeFlags cull[4] = {VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT,
                                              VK_CULL_MODE_BACK_BIT, VK_CULL_MODE_FRONT_AND_BACK};
      static const VkCompareOp cmp[4] = {VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_LESS,
                                         VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_GREATER_OR_EQUAL};
      int w_[5], m_ = zustmerk() & 2, j_;   /* only send the fields that have changed */
      w_[0] = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      w_[1] = (int)cull[r->enable[VKR_CAP_CULL] ? r->cull_mode : 0];
      w_[2] = r->enable[VKR_CAP_DEPTH_TEST] ? VK_TRUE : VK_FALSE;
      w_[3] = r->depth_write_on && !r->depth_ro ? VK_TRUE : VK_FALSE;
      w_[4] = (int)cmp[r->depth_cmp];
      for (j_ = 0; j_ < 5; j_++) { if (m_ && w_[j_] == r->eds_sent[j_]) { continue; } r->eds_sent[j_] = w_[j_];
         switch (j_) {
         case 0: F(CmdSetFrontFaceEXT)(r->cmd, (VkFrontFace)w_[0]); break;
         case 1: F(CmdSetCullModeEXT)(r->cmd, (VkCullModeFlags)w_[1]); break;
         case 2: F(CmdSetDepthTestEnableEXT)(r->cmd, (VkBool32)w_[2]); break;
         case 3: F(CmdSetDepthWriteEnableEXT)(r->cmd, (VkBool32)w_[3]); break;
         default: F(CmdSetDepthCompareOpEXT)(r->cmd, (VkCompareOp)w_[4]); break; } }
   }
   if ((r->dirty & D_EDS3) && r->eds3)
   {
      VkBool32 on = r->enable[VKR_CAP_BLEND] ? VK_TRUE : VK_FALSE;
      VkColorBlendEquationEXT eq;
      eq.srcColorBlendFactor = blend_factors[r->st.src];
      eq.dstColorBlendFactor = blend_factors[r->st.dst];
      eq.colorBlendOp = VK_BLEND_OP_ADD;
      eq.srcAlphaBlendFactor = blend_factors[r->st.src_a];
      eq.dstAlphaBlendFactor = blend_factors[r->st.dst_a];
      eq.alphaBlendOp = VK_BLEND_OP_ADD;
      F(CmdSetColorBlendEnableEXT)(r->cmd, 0, 1, &on);
      F(CmdSetColorBlendEquationEXT)(r->cmd, 0, 1, &eq);
      F(CmdSetDepthClampEnableEXT)(r->cmd, r->depth_clamp ? VK_TRUE : VK_FALSE);
   }
   r->dirty = 0;
}

/* ---- pipelines ---- */
static uint64_t state_key(const vkr_renderer *r, int rect, int lines, int strip)
{
   pipe_state s = r->st;
   uint64_t k = 0;

   s.blend_en    = r->enable[VKR_CAP_BLEND] ? 1 : 0;
   if (!s.blend_en)
      s.src = s.dst = s.src_a = s.dst_a = 0;
   s.depth_clamp = (r->depth_clamp && gliden64_vulkan_has_depth_clamp()) ? 1 : 0;
   if (r->eds3)
   {
      s.blend_en = s.src = s.dst = s.src_a = s.dst_a = 0;
      s.depth_clamp = 0;
   }
   s.rect        = rect ? 1 : 0;
   s.lines       = lines ? 1 : 0;
   s.kind        = 0;
   if (r->eds)
   {
      s.cull = s.depth_test = s.depth_write = s.depth_cmp = 0;
      s.strip = 0;
   }
   else
   {
      s.cull        = r->enable[VKR_CAP_CULL] ? (unsigned)r->cull_mode : 0;
      s.depth_test  = r->enable[VKR_CAP_DEPTH_TEST] ? 1 : 0;
      s.depth_write = r->depth_write_on && !r->depth_ro ? 1 : 0;
      s.depth_cmp   = (unsigned)r->depth_cmp;
      s.strip       = strip ? 1 : 0;
      /* no test, no write: one pipeline whatever they were set to */
      if (!s.depth_test)
         s.depth_write = s.depth_cmp = 0;
   }
   memcpy(&k, &s, sizeof(s) < sizeof(k) ? sizeof(s) : sizeof(k));
   return k;
}

static VkPipeline build_pipeline_for(vkr_renderer *r, VkShaderModule vs, VkShaderModule fs, uint64_t key,
      const vkr_client_layout *layout);

static VkPipeline build_pipeline(vkr_renderer *r, VkShaderModule vs, VkShaderModule fs, uint64_t key)
{
   return build_pipeline_for(r, vs, fs, key, NULL);
}

/* @layout: a client program's vertices, else the renderer's own */
static VkPipeline build_pipeline_for(vkr_renderer *r, VkShaderModule vs, VkShaderModule fs, uint64_t key,
      const vkr_client_layout *layout)
{
   static const VkCullModeFlags cull[4] = {VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT,
                                           VK_CULL_MODE_FRONT_AND_BACK};
   static const VkCompareOp cmp[4] = {VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_ALWAYS,
                                      VK_COMPARE_OP_GREATER_OR_EQUAL};
   static const VkDynamicState base_dyn[5] = {
      VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
      VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_LINE_WIDTH
   };
   static const VkDynamicState eds_dyn[6] = {
       VK_DYNAMIC_STATE_CULL_MODE_EXT,         VK_DYNAMIC_STATE_FRONT_FACE_EXT,
       VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
       VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,  VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT};
   VkDynamicState dyn[14];
   pipe_state s;
   VkPipelineShaderStageCreateInfo stages[2];
   VkVertexInputBindingDescription vb;
   VkVertexInputAttributeDescription va[VKR_CLIENT_ATTRS];
   VkPipelineVertexInputStateCreateInfo vi;
   VkPipelineInputAssemblyStateCreateInfo ia;
   VkPipelineViewportStateCreateInfo vp;
   VkPipelineRasterizationStateCreateInfo rs;
   VkPipelineMultisampleStateCreateInfo ms;
   VkPipelineDepthStencilStateCreateInfo ds;
   VkPipelineColorBlendAttachmentState cba;
   VkPipelineColorBlendStateCreateInfo cb;
   VkPipelineDynamicStateCreateInfo dy;
   VkGraphicsPipelineCreateInfo info;
   VkPipeline pipe = VK_NULL_HANDLE;
   const vkr_rp *rp;
   unsigned n = 5;
   unsigned i;

   memcpy(&s, &key, sizeof(s) < sizeof(key) ? sizeof(s) : sizeof(key));
   rp = &r->rps[s.rp];
   memcpy(dyn, base_dyn, sizeof(base_dyn));
   if (r->eds)
   {
      for (i = 0; i < 6; i++)
         dyn[n++] = eds_dyn[i];
   }

   memset(stages, 0, sizeof(stages));
   for (i = 0; i < 2; i++)
   {
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].pName = "main";
   }
   stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
   stages[0].module = vs;
   stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
   stages[1].module = fs;

   memset(&vi, 0, sizeof(vi));
   memset(va, 0, sizeof(va));
   vb.binding = 0;
   vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
   vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
   vi.vertexBindingDescriptionCount = 1;
   vi.pVertexBindingDescriptions = &vb;
   vi.pVertexAttributeDescriptions = va;
   if (layout)
   {
      vb.stride = layout->stride;
      for (i = 0; i < layout->count; i++)
      {
         va[i].location = layout->attrs[i].location;
         va[i].format = (VkFormat)layout->attrs[i].format;
         va[i].offset = layout->attrs[i].offset;
      }
      vi.vertexAttributeDescriptionCount = layout->count;
   }
   else if (s.rect)
   {
      vb.stride = sizeof(vkr_rect_vertex);
      va[0].location = 0;
      va[0].format = VK_FORMAT_R32G32B32A32_SFLOAT;
      va[0].offset = offsetof(vkr_rect_vertex, x);
      va[1].location = 1;
      va[1].format = VK_FORMAT_R32G32_SFLOAT;
      va[1].offset = offsetof(vkr_rect_vertex, s0);
      va[2].location = 2;
      va[2].format = VK_FORMAT_R32G32_SFLOAT;
      va[2].offset = offsetof(vkr_rect_vertex, s1);
      va[3].location = 3;
      va[3].format = VK_FORMAT_R32G32B32A32_SFLOAT;
      va[3].offset = offsetof(vkr_rect_vertex, pr);
      va[4].location = 4;
      va[4].format = VK_FORMAT_R32_SFLOAT;
      va[4].offset = offsetof(vkr_rect_vertex, pz);
      vi.vertexAttributeDescriptionCount = 5;
   }
   else
   {
      vb.stride = sizeof(vkr_tri_vertex);
      va[0].location = 0;
      va[0].format = VK_FORMAT_R32G32B32A32_SFLOAT;
      va[0].offset = offsetof(vkr_tri_vertex, x);
      va[1].location = 1;
      va[1].format = VK_FORMAT_R32G32B32A32_SFLOAT;
      va[1].offset = offsetof(vkr_tri_vertex, r);
      va[2].location = 2;
      va[2].format = VK_FORMAT_R32G32_SFLOAT;
      va[2].offset = offsetof(vkr_tri_vertex, s);
      va[3].location = 3;
      va[3].format = VK_FORMAT_R8G8B8A8_SNORM;
      va[3].offset = offsetof(vkr_tri_vertex, modify);
      va[4].location = 4;
      va[4].format = VK_FORMAT_R32_SFLOAT;
      va[4].offset = offsetof(vkr_tri_vertex, num_lights);
      vi.vertexAttributeDescriptionCount = 5;
   }

   memset(&ia, 0, sizeof(ia));
   ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
   ia.topology = s.lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
      : (s.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

   memset(&vp, 0, sizeof(vp));
   vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
   vp.viewportCount = 1;
   vp.scissorCount = 1;

   memset(&rs, 0, sizeof(rs));
   rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   rs.depthClampEnable = s.depth_clamp ? VK_TRUE : VK_FALSE;
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = cull[s.cull];
   rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
   rs.depthBiasEnable = VK_TRUE; /* off is zero: one pipeline less each way */
   rs.lineWidth = 1.f;

   memset(&ms, 0, sizeof(ms));
   ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
   ms.rasterizationSamples = (VkSampleCountFlagBits)rp->samples;

   memset(&ds, 0, sizeof(ds));
   ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
   ds.depthTestEnable = s.depth_test ? VK_TRUE : VK_FALSE;
   ds.depthWriteEnable = s.depth_write ? VK_TRUE : VK_FALSE;
   ds.depthCompareOp = cmp[s.depth_cmp];

   memset(&cba, 0, sizeof(cba));
   cba.blendEnable = s.blend_en ? VK_TRUE : VK_FALSE;
   cba.srcColorBlendFactor = blend_factors[s.src];
   cba.dstColorBlendFactor = blend_factors[s.dst];
   cba.colorBlendOp = VK_BLEND_OP_ADD;
   cba.srcAlphaBlendFactor = blend_factors[s.src_a];
   cba.dstAlphaBlendFactor = blend_factors[s.dst_a];
   cba.alphaBlendOp = VK_BLEND_OP_ADD;
   cba.colorWriteMask =
       (s.no_rgb ? 0u : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT)) |
       (s.no_alpha ? 0u : VK_COLOR_COMPONENT_A_BIT);

   memset(&cb, 0, sizeof(cb));
   cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
   cb.attachmentCount = rp->color != VK_FORMAT_UNDEFINED ? 1 : 0;
   cb.pAttachments = &cba;

   memset(&dy, 0, sizeof(dy));
   if (r->eds3)
   {
      dyn[n++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
      dyn[n++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
      dyn[n++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
   }
   dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
   dy.dynamicStateCount = n;
   dy.pDynamicStates = dyn;

   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
   info.stageCount = 2;
   info.pStages = stages;
   info.pVertexInputState = &vi;
   info.pInputAssemblyState = &ia;
   info.pViewportState = &vp;
   info.pRasterizationState = &rs;
   info.pMultisampleState = &ms;
   info.pDepthStencilState = rp->depth != VK_FORMAT_UNDEFINED ? &ds : NULL;
   info.pColorBlendState = &cb;
   info.pDynamicState = &dy;
   info.layout = r->layout;
   info.renderPass = rp->rp;

   if (F(CreateGraphicsPipelines)(r->device, r->cache, 1, &info, NULL, &pipe) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return pipe;
}

static VkShaderModule make_module(vkr_renderer *r, const uint32_t *words, unsigned count)
{
   VkShaderModuleCreateInfo info;
   VkShaderModule mod = VK_NULL_HANDLE;
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
   info.codeSize = count * sizeof(uint32_t);
   info.pCode = words;
   if (F(CreateShaderModule)(r->device, &info, NULL, &mod) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   return mod;
}

/* The worker: a combiner's module once, then its pipelines. */
static void pipeline_work(void *user, mpsc_stack_node_t *node)
{
   vkr_renderer *r = (vkr_renderer*)user;
   pipe_job *job = (pipe_job*)node;
   vkr_program *p = job->program;
   VkPipeline pipe = VK_NULL_HANDLE;

   if (!p)
      pipe = build_pipeline(r, job->vs, job->fs, job->key);
   else if (p->is_client)
   {
      if (p->fs == VK_NULL_HANDLE && p->write_fs)
      {
         unsigned count = 0;
         const uint32_t *words = p->write_fs(&r->worker_spv, p->client_key, &count);
         if (words)
            p->fs = make_module(r, words, count);
      }
      if (p->fs != VK_NULL_HANDLE)
         pipe = build_pipeline_for(r, p->client_vs, p->fs, job->key, &p->layout);
   }
   else
   {
      pipe_state ks;
      memset(&ks, 0, sizeof(ks));
      memcpy(&ks, &job->key, sizeof(ks) < sizeof(job->key) ? sizeof(ks) : sizeof(job->key));
      if (ks.kind)
      /* Bit 1 = shader without FragDepth (no prim depth and no depth image as target), keeps early
       * Z. Bit 2 = without noise and dither. */
      {
         VkShaderModule *mod = (ks.kind == 1) ? &p->fs_nofd : &p->fs_k[ks.kind & 15];
         if (*mod == VK_NULL_HANDLE)
         {
            unsigned count = 0;
            vkr_shader_config c = r->cfg;
            const uint32_t *words;
            if (ks.kind & 1) c.fragment_depth_write = 0;
            if (ks.kind & 2) c.noise = 0;
            if (ks.kind & 4) c.filter_mode |= 8;
            if (ks.kind & 8) c.no_kill = 1;
            c.rect_prim = r->cfg.rect_prim && p->rect;
            words = vkr_write_combiner(&r->worker_spv, &c, &p->desc, 0, &count);
            if (words)
               *mod = make_module(r, words, count);
         }
         if (*mod != VK_NULL_HANDLE)
            pipe = build_pipeline(r, r->vs[p->rect ? VKR_VS_RECT : VKR_VS_TRIANGLE], *mod, job->key);
      }
      else
      {
      if (p->fs == VK_NULL_HANDLE)
      {
         unsigned count = 0;
         vkr_shader_config c0 = r->cfg;
         const uint32_t *words;
         c0.rect_prim = r->cfg.rect_prim && p->rect;
         words = vkr_write_combiner(&r->worker_spv, &c0, &p->desc, 0, &count);
         if (words)
            p->fs = make_module(r, words, count);
      }
      if (p->fs != VK_NULL_HANDLE)
         pipe = build_pipeline(r, r->vs[p->rect ? VKR_VS_RECT : VKR_VS_TRIANGLE], p->fs, job->key);
      }
   }

   /* published in its own entry, the moment it exists */
   job->entry->pipeline = pipe;
   retro_atomic_store_release_int(&job->entry->status, pipe != VK_NULL_HANDLE ? PS_READY : PS_FAILED);
   retro_atomic_fetch_sub_int(&r->job_count, 1);
   mpsc_stack_push(&r->job_free_returned, &job->node);
}

static pipe_job *job_take(vkr_renderer *r)
{
   mpsc_stack_node_t *n = r->job_free;
   if (!n)
      n = mpsc_stack_drain(&r->job_free_returned);
   if (!n)
      return NULL;
   r->job_free = n->next;
   return (pipe_job*)n;
}

static pipe_entry *pipe_lookup(vkr_renderer *r, uint32_t prog, uint64_t key)
{
   uint64_t h = (key ^ ((uint64_t)prog * (((uint64_t)0x9E3779B9u << 32) | 0x7F4A7C15u)));
   unsigned i;
   unsigned at;
   h ^= h >> 29;
   at = (unsigned)h & (MAX_PIPELINES - 1);
   for (i = 0; i < 64; i++)
   {
      pipe_entry *e = &r->pipes[(at + i) & (MAX_PIPELINES - 1)];
      if (!e->used)
      {
         e->used = 1;
         e->prog = prog;
         e->key = key;
         return e;
      }
      if (e->key == key && e->prog == prog)
         return e;
   }
   return NULL; /* a run this long: this state stays on the generic pipeline */
}

/* Hands a pipeline to the worker; a full queue leaves it for next time. */
static int pipe_queue(vkr_renderer *r, pipe_entry *e, vkr_program *p,
      VkShaderModule vs, VkShaderModule fs, uint64_t key)
{
   pipe_job *job = job_take(r);
   if (!job)
      return 0;
   job->entry = e;
   job->program = p;
   job->vs = vs;
   job->fs = fs;
   job->key = key;
   retro_atomic_store_release_int(&e->status, PS_PENDING);
   retro_atomic_fetch_add_int(&r->job_count, 1);
   rdp_worker_push(r->worker, &job->node);
   return 1;
}

static uint32_t special_id(int vs, int fs)
{
   return 0x80000000u | ((uint32_t)vs << 8) | (uint32_t)fs;
}

/* A generic or special pipeline. prewarm built every one the renderer can
 * ask for, so this finds it. Should a state ever be missed, the draw thread
 * still never compiles: the worker builds it for the next frame. */
static VkPipeline fixed_pipeline(vkr_renderer *r, uint32_t prog, VkShaderModule vs, VkShaderModule fs, uint64_t key)
{
   pipe_entry *e = pipe_lookup(r, prog, key);
   int status = e ? retro_atomic_load_acquire_int(&e->status) : PS_FAILED;

   if (status == PS_READY)
      return e->pipeline;
   if (r->strict)
      abort(); /* tools/ci: prewarm no longer covers what the renderer draws */
   if (status == PS_EMPTY)
      pipe_queue(r, e, NULL, vs, fs, key);
   return VK_NULL_HANDLE;
}

static bool jobs_done(void *ctx);

/* A draw without a finished pipeline would be left out. Wait for the worker instead, a short delay
 * is better than a hole. Counters: draws that would be missing, drawn after waiting, us waited,
 * failed pipelines. */
static int bind_for_draw_innen(vkr_renderer *r, int rect, int lines, int strip);

/* Every pipeline needed in the game is saved to <cache>/GLideN64.<rom>.Vulkan.pipes. On the next
 * start all of them are built in advance, the generic replacements first. From the second start
 * on they come from the VkPipelineCache. While this is running draws don't wait for their
 * pipeline. */
static void prewarm_one(vkr_renderer *r, uint32_t prog, VkShaderModule vs, VkShaderModule fs, uint64_t key);
typedef struct {
   uint64_t ckey, key;
   uint32_t color, depth, samples, pad;
} pv_satz;
static pv_satz *pv_s;
static unsigned pv_n, pv_cap, pv_neu;
static char pv_pfad[1024];
static volatile int pv_anfrage;
unsigned pow2_pv_gesamt; volatile int pow2_pv_aktiv;
static uint64_t pv_rp_setzen(uint64_t key, unsigned rp, int kind_null)
{
   pipe_state s; memset(&s, 0, sizeof(s));
   memcpy(&s, &key, sizeof(s) < sizeof(key) ? sizeof(s) : sizeof(key));
   s.rp = rp; if (kind_null) s.kind = 0;
   key = 0; memcpy(&key, &s, sizeof(s) < sizeof(key) ? sizeof(s) : sizeof(key));
   return key;
}
static void pv_dazu(uint64_t ckey, uint64_t key0, uint32_t c, uint32_t d, uint32_t sm, int neu)
{
   unsigned i;
   for (i = 0; i < pv_n; i++)
      if (pv_s[i].ckey == ckey && pv_s[i].key == key0 && pv_s[i].color == c && pv_s[i].depth == d &&
          pv_s[i].samples == sm)
         return;
   if (pv_n >= 20000) return;
   if (pv_n == pv_cap) {
      unsigned nc = pv_cap ? pv_cap * 2 : 256;
      pv_satz *ns = (pv_satz *)realloc(pv_s, nc * sizeof(*ns));
      if (!ns)
         return;
      pv_s = ns;
      pv_cap = nc;
   }
   pv_s[pv_n].ckey = ckey;
   pv_s[pv_n].key = key0;
   pv_s[pv_n].color = c;
   pv_s[pv_n].depth = d;
   pv_s[pv_n].samples = sm;
   pv_s[pv_n].pad = 0;
   pv_n++;
   if (neu) pv_neu++;
}
static void pv_merke(vkr_renderer *r, vkr_program *p, uint64_t pkey)
{
   pipe_state s; memset(&s, 0, sizeof(s));
   if (!p || !p->has_ckey || p->is_client || p->is_special) return;
   memcpy(&s, &pkey, sizeof(s) < sizeof(pkey) ? sizeof(s) : sizeof(pkey));
   if (s.rp >= r->n_rps) return;
   pv_dazu(p->ckey, pv_rp_setzen(pkey, 0, 0), (uint32_t)r->rps[s.rp].color, (uint32_t)r->rps[s.rp].depth,
           r->rps[s.rp].samples, 1);
}
void pow2_pv_ckey(vkr_program *p, uint64_t ckey) { if (p) { p->ckey = ckey; p->has_ckey = 1; } }
/* called by the emulation thread, only stores the path. The Vulkan thread loads it. */
void pow2_pv_anfordern(const char *pfad)
{
   if (!pfad) return;
   snprintf(pv_pfad, sizeof(pv_pfad), "%s", pfad);
   pv_anfrage = 1;
}
static uint32_t pv_kopf[6];
static void pv_kopf_bauen(vkr_renderer *r)
{
   /* settings, not the state of the last draw */
   pv_kopf[0] = 0x56503250u; /* "P2PV" */
   pv_kopf[1] = 1;
   pv_kopf[2] = (uint32_t)r->eds | ((uint32_t)r->eds3 << 1) | ((uint32_t)(r->fdvar > 0) << 2);
   pv_kopf[3] = gliden64_vulkan_has_depth_clamp() ? 1 : 0;
   pv_kopf[4] = (uint32_t)r->cfg.msaa;
   pv_kopf[5] = (uint32_t)sizeof(pipe_state);
}
static void pv_laden_und_einreihen(vkr_renderer *r)
{
   FILE *f;
   uint32_t kopf[6];
   pv_satz z;
   unsigned n_gen = 0, n_eig = 0, durchgang, i;
   pv_anfrage = 0;
   if (r->killvar < 0) { r->killvar = !r->cfg.n64_depth_compare ? 1 : 0; }
   pv_kopf_bauen(r);
   f = fopen(pv_pfad, "rb");
   if (!f) { return; }
   if (fread(kopf, sizeof(kopf), 1, f) != 1 || memcmp(kopf, pv_kopf, sizeof(kopf)) != 0) { fclose(f); return; }
   while (fread(&z, sizeof(z), 1, f) == 1) pv_dazu(z.ckey, z.key, z.color, z.depth, z.samples, 0);
   fclose(f);
   /* Without a matching VkPipelineCache don't build everything in advance, only what is needed.
    * The list is still loaded and saved. */
   {
      if (!r->cache_size) {
         pow2_pv_aktiv = 0;
         pow2_pv_gesamt = 0;
         return;
      }
   }
   for (durchgang = 0; durchgang < 2; durchgang++)   /* 0: generic replacements first, 1: the real ones */
      for (i = 0; i < pv_n; i++)
      {
         vkr_program *p = NULL;
         unsigned j;
         int rp;
         uint64_t key;
         pipe_state s;
         pipe_entry *e;
         rp = get_render_pass(r, (VkFormat)pv_s[i].color, (VkFormat)pv_s[i].depth, pv_s[i].samples);
         if (rp < 0) continue;
         key = pv_rp_setzen(pv_s[i].key, (unsigned)rp, durchgang == 0);
         memset(&s, 0, sizeof(s)); memcpy(&s, &key, sizeof(s) < sizeof(key) ? sizeof(s) : sizeof(key));
         if (durchgang == 0)
         {
            e = pipe_lookup(r, 0, key);
            if (e && retro_atomic_load_acquire_int(&e->status) == PS_EMPTY) {
               prewarm_one(r, 0, r->vs[s.rect ? VKR_VS_RECT : VKR_VS_TRIANGLE],
                           s.rect ? r->generic_fs_rect : r->generic_fs, key);
               n_gen++;
            }
            continue;
         }
         for (j = 0; j < r->n_programs; j++)
            if (r->programs[j].has_ckey && r->programs[j].ckey == pv_s[i].ckey) {
               p = &r->programs[j];
               break;
            }
         if (!p) continue;
         e = pipe_lookup(r, p->id, key);
         if (!e || retro_atomic_load_acquire_int(&e->status) != PS_EMPTY) continue;
         while (!pipe_queue(r, e, p, VK_NULL_HANDLE, VK_NULL_HANDLE, key))
            rdp_worker_wait(r->worker, jobs_done, r);
         n_eig++;
         if (r->killvar == 1 && !(s.kind & 8))
         {  /* build the variant without discard too */
            pipe_state s8 = s;
            uint64_t k8 = 0;
            pipe_entry *e8;
            memcpy(&k8, &s8, sizeof(s8) < sizeof(k8) ? sizeof(s8) : sizeof(k8));
            e8 = pipe_lookup(r, p->id, k8);
            if (e8 && retro_atomic_load_acquire_int(&e8->status) == PS_EMPTY)
            {
               while (!pipe_queue(r, e8, p, VK_NULL_HANDLE, VK_NULL_HANDLE, k8))
                  rdp_worker_wait(r->worker, jobs_done, r);
               n_eig++;
            }
         }
      }
   pow2_pv_gesamt = n_gen + n_eig;
   pow2_pv_aktiv = pow2_pv_gesamt > 0;
}
static volatile int pv_zw_laeuft;   /* the list is being written */
struct pv_zw_auftrag {
   char pfad[1024];
   size_t n;
   unsigned char daten[];
};
static void *pv_zw_faden(void *arg)
{
   struct pv_zw_auftrag *a = (struct pv_zw_auftrag *)arg;
   char tmp[1100];
   FILE *f;
   snprintf(tmp, sizeof(tmp), "%s.zw", a->pfad);
   if ((f = fopen(tmp, "wb"))) {
      int ok = fwrite(a->daten, 1, a->n, f) == a->n;
      if (fclose(f) == 0 && ok)
         rename(tmp, a->pfad);
   }
   free(a);
   __atomic_store_n(&pv_zw_laeuft, 0, __ATOMIC_RELEASE);
   return NULL;
}
static void pv_sichern(vkr_renderer *r)
{
   FILE *f; char tmp[1100];
   { int i; for (i = 0; i < 200 && __atomic_load_n(&pv_zw_laeuft, __ATOMIC_ACQUIRE); i++) usleep(10000); }
   if (!pv_pfad[0] || !pv_n || !pv_neu) return;
   pv_kopf_bauen(r);
   snprintf(tmp, sizeof(tmp), "%s.tmp", pv_pfad);
   f = fopen(tmp, "wb");
   if (!f) return;
   fwrite(pv_kopf, sizeof(pv_kopf), 1, f); fwrite(pv_s, sizeof(pv_satz), pv_n, f);
   if (fclose(f) == 0) rename(tmp, pv_pfad);
   pv_neu = 0;
}
/* save the list during the game too, in case it crashes */
static void pv_zwischen(vkr_renderer *r)
{
   static unsigned long long t_erst, t_letzt; unsigned long long t;
   if (!pv_neu || !pv_pfad[0]) return;
   t = zeit_jetzt();
   if (!t_erst) { t_erst = t; return; }
   if (t - t_erst < 15000000ULL || (t_letzt && t - t_letzt < 30000000ULL)) return;
   if (!pv_n || __atomic_load_n(&pv_zw_laeuft, __ATOMIC_ACQUIRE)) return;
   t_letzt = t;
   {  /* not in the Vulkan thread */
      const size_t nk = sizeof(pv_kopf), ns = (size_t)pv_n * sizeof(pv_satz);
      struct pv_zw_auftrag *a;
      pthread_t th;
      pthread_attr_t at;
      pv_kopf_bauen(r);
      a = (struct pv_zw_auftrag *)malloc(sizeof(*a) + nk + ns); if (!a) return;
      snprintf(a->pfad, sizeof(a->pfad), "%s", pv_pfad); a->n = nk + ns;
      memcpy(a->daten, pv_kopf, nk); memcpy(a->daten + nk, pv_s, ns);
      __atomic_store_n(&pv_zw_laeuft, 1, __ATOMIC_RELEASE);
      pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
      if (pthread_create(&th, &at, pv_zw_faden, a) != 0) {
         __atomic_store_n(&pv_zw_laeuft, 0, __ATOMIC_RELEASE);
         free(a);
         pthread_attr_destroy(&at);
         return;
      }
      pthread_attr_destroy(&at);
      pv_neu = 0;
   }
}
/* open jobs for the progress display (libretro.c), 0 if nothing is running */
int pow2_pipevorab_offen(unsigned *gesamt, vkr_renderer *r_unused)
{
   extern vkr_renderer *pow2_pv_r;
   (void)r_unused;
   if (gesamt) *gesamt = pow2_pv_gesamt;
   if (!pow2_pv_aktiv || !pow2_pv_r) return 0;
   {
      int o = retro_atomic_load_acquire_int(&pow2_pv_r->job_count);
      if (o <= 0) { pow2_pv_aktiv = 0; return 0; }
      return o;
   }
}
vkr_renderer *pow2_pv_r;
static int bind_for_draw(vkr_renderer *r, int rect, int lines, int strip)
{
   int ok;
   if (pv_anfrage) { pow2_pv_r = r; pv_laden_und_einreihen(r); }
   ok = bind_for_draw_innen(r, rect, lines, strip);
   if (!ok && r->current)
   {
      if (pow2_pv_aktiv && r->worker)
      /* Only wait for this pipeline, the others are built in the meantime. Something that is drawn
       * only once would be missing forever. */
      {
         struct timespec t0, t1, ms = { 0, 1000000L };
         clock_gettime(CLOCK_MONOTONIC, &t0);
         while (!ok && retro_atomic_load_acquire_int(&r->job_count) > 0) {
            nanosleep(&ms, NULL);
            ok = bind_for_draw_innen(r, rect, lines, strip);
         }
         if (!ok) ok = bind_for_draw_innen(r, rect, lines, strip);
         clock_gettime(CLOCK_MONOTONIC, &t1);
      }
      if (!ok && !pow2_pv_aktiv && r->worker && retro_atomic_load_acquire_int(&r->job_count) > 0)
      {
         struct timespec t0, t1;
         clock_gettime(CLOCK_MONOTONIC, &t0);
         rdp_worker_wait(r->worker, jobs_done, r);
         clock_gettime(CLOCK_MONOTONIC, &t1);
         ok = bind_for_draw_innen(r, rect, lines, strip);
      }
   }
   return ok;
}

static int bind_for_draw_innen(vkr_renderer *r, int rect, int lines, int strip)
{
   vkr_program *p = r->current;
   VkPipeline pipe = VK_NULL_HANDLE;
   vkr_push push;
   uint64_t key;
   int generic = 0;

   if (!p)
      return 0;
   key = state_key(r, rect, lines, strip);

   if (p->is_special)
      pipe = fixed_pipeline(r, special_id(p->vs_kind, p->fs_kind), r->vs[p->vs_kind], r->special_fs[p->fs_kind], key);
   else if (p->is_client)
   {
      /* vkr_client_prewarm built every state the client can ask for;
       * should one be missed, the draw is left out and the worker builds
       * it for the next: the draw thread never compiles */
      pipe_entry *e = pipe_lookup(r, p->id, key);
      int status = e ? retro_atomic_load_acquire_int(&e->status) : PS_FAILED;
      if (status != PS_READY && p->fallback && !r->force_generic)
      {
         if (r->strict_own)
            abort(); /* tools/ci: what an earlier session met was not built at load */
         /* its own pipeline, built behind; the fallback draws the same */
         if (status == PS_EMPTY)
            pipe_queue(r, e, p, VK_NULL_HANDLE, VK_NULL_HANDLE, key);
         if (r->wait_client)
         {
            /* tools: each draw through the program's own pipeline */
            rdp_worker_wait(r->worker, jobs_done, r);
            status = retro_atomic_load_acquire_int(&e->status);
         }
      }
      if (status != PS_READY && p->fallback)
      {
         e = pipe_lookup(r, p->fallback->id, key);
         status = e ? retro_atomic_load_acquire_int(&e->status) : PS_FAILED;
      }
      if (status != PS_READY)
      {
         if (r->strict)
            abort(); /* tools/ci: the client's prewarm does not cover what it draws */
         if (status == PS_EMPTY)
            pipe_queue(r, e, p->fallback ? p->fallback : p, VK_NULL_HANDLE, VK_NULL_HANDLE, key);
         return 0;
      }
      pipe = e->pipeline;
      generic = 1; /* its ops are pushed, as the generic shader's are */
   }
   else
   {
      uint64_t pkey = key;
      pipe_entry *e;
      int status;
      if (r->nofd || r->ohnerausch || r->punktprobe_jetzt || r->nokill)
      {  /* own key bits, the generic replacement has none */
         pipe_state ks;
         uint64_t bit = 0;
         memset(&ks, 0, sizeof(ks));
         ks.kind = (r->nofd ? 1 : 0) | (r->ohnerausch ? 2 : 0) | (r->punktprobe_jetzt ? 4 : 0) | (r->nokill ? 8 : 0);
         memcpy(&bit, &ks, sizeof(ks) < sizeof(bit) ? sizeof(ks) : sizeof(bit));
         pkey = key | bit;
      }
      e = pipe_lookup(r, p->id, pkey);
      status = e ? retro_atomic_load_acquire_int(&e->status) : PS_FAILED;
      if (status == PS_READY && !r->force_generic)
         pipe = e->pipeline;
      else
      {
         if (status == PS_EMPTY)
         {
            pipe_queue(r, e, p, VK_NULL_HANDLE, VK_NULL_HANDLE, pkey);
            pv_merke(r, p, pkey);
         }
         /* draws with a replacement pipeline */
         pipe = fixed_pipeline(r, 0, r->vs[rect ? VKR_VS_RECT : VKR_VS_TRIANGLE],
                               rect ? r->generic_fs_rect : r->generic_fs, key);
         generic = 1;
         if (r->nofd && (r->viewport.minDepth != 0.f || r->viewport.maxDepth != 1.f))
         {  /* the generic replacement writes FragDepth itself, so the depth range has to be 0..1 */
            r->viewport.minDepth = 0.f;
            r->viewport.maxDepth = 1.f;
            r->dirty |= D_VIEWPORT;
            flush_dynamic(r);
         }
      }
   }
   if (pipe == VK_NULL_HANDLE)
      return 0;
   if (pipe != r->bound_pipe)
   {
      F(CmdBindPipeline)(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      r->bound_pipe = pipe;
   }

   if (generic)
   {
      memcpy(push.ops, p->desc.ops, sizeof(push.ops));
      push.flags = p->desc.flags;
      push.clip_enable = r->clip;
      F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, 72, &push);
      if (p->is_client)
      {
         memcpy(push.special, p->special, sizeof(push.special));
         F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
               (uint32_t)offsetof(vkr_push, special), sizeof(push.special), push.special);
      }
      r->push_clip_sent = r->clip;
   }
   else if (p->is_special)
   {
      memcpy(push.special, p->special, sizeof(push.special));
      push.clip_enable = r->clip;
      F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            68, 4, &push.clip_enable);
      F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            80, 16, push.special);
      r->push_clip_sent = r->clip;
   }
   else if (r->push_clip_sent != r->clip)
   {
      push.clip_enable = r->clip;
      F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            68, 4, &push.clip_enable);
      r->push_clip_sent = r->clip;
   }
   if (!rect)
   {
      /* in clip space: twice the pixels over the viewport's */
      float j[2];
      j[0] = r->viewport.width > 0.f ? 2.f * r->jitter[0] / r->viewport.width : 0.f;
      j[1] = r->viewport.height > 0.f ? 2.f * r->jitter[1] / r->viewport.height : 0.f;
      if (r->draw_fbo == 0)
         j[0] = j[1] = 0.f;
      if (!r->push_jitter_sent || j[0] != r->push_jitter[0] || j[1] != r->push_jitter[1])
      {
         F(CmdPushConstants)(r->cmd, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
               (uint32_t)offsetof(vkr_push, jitter), sizeof(j), j);
         r->push_jitter[0] = j[0];
         r->push_jitter[1] = j[1];
         r->push_jitter_sent = 1;
      }
   }
   return 1;
}

static uint32_t image_key(const vkr_renderer *r, unsigned h)
{
   if (!h || h >= MAX_IMAGES)
      return 0;
   return (uint32_t)r->images[h].gen << 16 | h;
}

static VkDescriptorSet descriptors(vkr_renderer *r)
{
   uint32_t key[VKR_BIND_COUNT];
   uint32_t hash = 2166136261u;
   desc_entry *e = NULL;
   VkDescriptorSetAllocateInfo ai;
   VkDescriptorSet set;
   VkDescriptorImageInfo infos[VKR_BIND_COUNT];
   VkDescriptorBufferInfo ubo;
   VkWriteDescriptorSet writes[VKR_BIND_COUNT];
   unsigned u, i, n = 0;
   vkr_frame *f = r->f;

   for (u = 0; u < VKR_BIND_COUNT; u++)
   {
      key[u] = image_key(r, r->bound[u]);
      if (r->depth_ro && r->bound[u] && r->bound[u] == r->fbos[r->draw_fbo].depth)
         key[u] |= 0x8000; /* the read only layout; handles stay below it */
      if (r->punktprobe >= 2 && r->punktprobe_jetzt && (u == VKR_BIND_TEX0 || u == VKR_BIND_TEX1) && key[u])
         key[u] |= 0x4000; /* own descriptor with a linear sampler (handles are below 0x2000) */
      hash = (hash ^ key[u]) * 16777619u;
   }
   for (i = 0; i < 16; i++)
   {
      desc_entry *c = &r->desc_cache[(hash + i) & (DESC_CACHE - 1)];
      if (c->stamp != r->desc_stamp)
      {
         e = c;
         break;
      }
      if (memcmp(c->key, key, sizeof(key)) == 0)
         return c->set;
   }

   if (f->n_sets >= MAX_DESC_SETS)
   {
      /* the pool is spent: the GPU catches up and it starts over */
      uint32_t last;
      flush(r);
      last = f->last_serial;
      wait_serial(r, last);
      F(ResetDescriptorPool)(r->device, f->dpool, 0);
      f->n_sets = 0;
      r->desc_stamp++;
      r->slot_gen++;
      e = NULL;
   }

   memset(&ai, 0, sizeof(ai));
   ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
   ai.descriptorPool = f->dpool;
   ai.descriptorSetCount = 1;
   ai.pSetLayouts = &r->set_layout;
   if (F(AllocateDescriptorSets)(r->device, &ai, &set) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   f->n_sets++;

   ubo.buffer = f->ring;
   ubo.offset = 0;
   ubo.range = sizeof(CombinerValues);
   memset(writes, 0, sizeof(writes));
   writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
   writes[n].dstSet = set;
   writes[n].dstBinding = VKR_BIND_VALUES;
   writes[n].descriptorCount = 1;
   writes[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   writes[n].pBufferInfo = &ubo;
   n++;

   for (u = VKR_BIND_TEX0; u < VKR_BIND_COUNT; u++)
   {
      unsigned h = r->bound[u];
      const vkr_image *im;
      int storage = u == VKR_BIND_DEPTH_Z || u == VKR_BIND_DEPTH_DZ;
      if (storage && !r->cfg.n64_depth_compare)
         continue;
      if (u == VKR_BIND_MS0 || u == VKR_BIND_MS1)
      {
         if (r->cfg.msaa == 0)
            continue;
         if (!h || r->images[h].samples <= 1 || r->images[h].image == VK_NULL_HANDLE)
            h = r->dummy_ms;
      }
      else if (u == VKR_BIND_ZLUT || u == VKR_BIND_TLUT)
      {
         if (!h || r->images[h].image == VK_NULL_HANDLE)
            h = r->dummy_uint;
      }
      else if (storage)
      {
         if (!h || r->images[h].image == VK_NULL_HANDLE)
            h = r->dummy_storage;
      }
      else if (u == VKR_BIND_DEPTH)
      {
         if (!h || r->images[h].image == VK_NULL_HANDLE)
            h = r->dummy_depth;
      }
      else
      {
         if (!h || r->images[h].image == VK_NULL_HANDLE)
            h = r->dummy_color;
      }
      im = &r->images[h];
      infos[u].sampler = im->sampler != VK_NULL_HANDLE ? im->sampler : r->samplers[0].s;
      /* translucent draws use one texel with bilinear filtering instead of three reads in the
       * shader */
      if ((key[u] & 0x4000) && im->sampler != VK_NULL_HANDLE)
         infos[u].sampler = get_sampler(r, 1, 1, im->mip, im->wrap_s, im->wrap_t, im->max_lod, im->aniso);
      infos[u].imageView = im->view;
      infos[u].imageLayout = storage || storage_bound(r, h) ? VK_IMAGE_LAYOUT_GENERAL
                             : (key[u] & 0x8000)            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[n].dstSet = set;
      writes[n].dstBinding = u;
      writes[n].descriptorCount = 1;
      writes[n].descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[n].pImageInfo = &infos[u];
      n++;
   }
   F(UpdateDescriptorSets)(r->device, n, writes, 0, NULL);

   if (e)
   {
      memcpy(e->key, key, sizeof(key));
      e->set = set;
      e->stamp = r->desc_stamp;
   }
   return set;
}

/* Can the alpha ever drop below the threshold? Interval arithmetic over desc.ops (alpha of stage 0
 * = ops[0..3], stage 1 = ops[8..11]). */
typedef struct { float lo, hi; } kv2_iv;
int pow2_rectprim;
static int kv2_ein(const vkr_program *p, int par, kv2_iv comb, int stufe, kv2_iv *o)
{
   const CombinerValues *v = &p->shadow; int fl = p->desc.flags, cyc = (fl >> VKR_CF_CYCLE_SHIFT) & 3;
   int t0 = (v->kv2Opaque & 1) && !(fl & VKR_CF_LOD) && (fl & VKR_CF_BILERP0),
       t1 = (v->kv2Opaque & 2) && !(fl & VKR_CF_LOD) && (fl & VKR_CF_BILERP1);
   (void)cyc; (void)stufe;
   switch (par) {
   case 0: case 8: *o = comb; return 1;                                   /* COMBINED, COMBINED_ALPHA */
   case 1:
   case 9:
      o->lo = t0 ? 1.f : 0.f;
      o->hi = 1.f;
      return 1; /* TEXEL0, TEXEL0_ALPHA */
   case 2:
   case 10:
      o->lo = t1 ? 1.f : 0.f;
      o->hi = 1.f;
      return 1; /* TEXEL1, TEXEL1_ALPHA */
   case 3:
   case 11:
      if (p->rect && pow2_rectprim) {
         o->lo = 0.f;
         o->hi = 1.f;
         return 1;
      }                                                      /* prim comes from the vertex */
      o->lo = o->hi = v->primColor[3]; return 1;             /* PRIM, PRIM_ALPHA */
   case 4:
   case 12:
   case 14:
      o->lo = 0.f;
      o->hi = 1.f;
      return 1; /* SHADE, SHADE_ALPHA, LOD_FRACTION */
   case 5: case 13: o->lo = o->hi = v->envColor[3]; return 1;              /* ENV, ENV_ALPHA */
   case 15: o->lo = o->hi = v->primLod; return 1;                          /* PRIM_LOD_FRAC */
   case 19: o->lo = o->hi = 1.f; return 1;                                 /* ONE */
   case 20: o->lo = o->hi = 0.f; return 1;                                 /* ZERO */
   }
   return 0;   /* everything else (NOISE, K4, K5): not sure */
}
static int kv2_stufe(const vkr_program *p, const int *op, kv2_iv comb, int stufe, kv2_iv *r)
{
   kv2_iv a = { 0.f, 0.f }, b, c; int i;
   if (op[0] < 0) { r->lo = r->hi = 0.f; return 1; }   /* an empty stage gives 0 in the shader */
   if ((op[0] >> 8) == 4) {   /* INTER: mix(in[p2], in[p1], in[p3]), only with p3 in [0,1] */
      if (!kv2_ein(p, op[0] & 255, comb, stufe, &a) || !kv2_ein(p, op[1], comb, stufe, &b) ||
          !kv2_ein(p, op[2], comb, stufe, &c))
         return 0;
      if (c.lo < 0.f || c.hi > 1.f) return 0;
      r->lo = a.lo < b.lo ? a.lo : b.lo;
      r->hi = a.hi > b.hi ? a.hi : b.hi;
      return 1;
   }
   for (i = 0; i < 4 && op[i] >= 0; i++) {
      int o = op[i] >> 8; if (!kv2_ein(p, op[i] & 255, comb, stufe, &b)) return 0;
      if (o == 0) a = b;
      else if (o == 1) { kv2_iv t = { a.lo - b.hi, a.hi - b.lo }; a = t; }
      else if (o == 3) { kv2_iv t = { a.lo + b.lo, a.hi + b.hi }; a = t; }
      else if (o == 2) { float m[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi }, l = m[0], h = m[0]; int k;
         for (k = 1; k < 4; k++) {
            if (m[k] < l)
               l = m[k];
            if (m[k] > h)
               h = m[k];
         }
         a.lo = l;
         a.hi = h;
      } else
         return 0;
   }
   *r = a; return 1;
}
static int kv2_sicher(const vkr_program *p)
{
   const CombinerValues *v = &p->shadow; int fl = p->desc.flags, cyc = (fl >> VKR_CF_CYCLE_SHIFT) & 3;
   kv2_iv null = { 0.f, 0.f }, a1, a2; float T;
   /* only 1 and 2 cycle mode, without noise and LOD */
   if (cyc >= 2 || v->alphaCompareMode == 3 || (fl & VKR_CF_LOD)) return 0;
   if (!kv2_stufe(p, &p->desc.ops[0], null, 0, &a1)) return 0;
   /* sign_extend must not change anything */
   if (cyc == 1 && ((fl & VKR_CF_ALPHA_C) || a1.hi > 1.f || a1.lo < 0.f)) return 0;
   if (v->enableAlphaTest) {
      /* margin for rounding */
      if (v->alphaCvgSel && !v->cvgXAlpha) { if (v->alphaTestValue > 0.125f - 1.f / 1024.f) return 0; }
      else { T = v->alphaTestValue; if (T > 254.f / 255.f || a1.lo < T + 1.f / 1024.f) return 0; }
   }
   if (v->cvgXAlpha) {
      if (cyc == 1) {
         if ((fl & VKR_CF_TWO_STAGES) ? !kv2_stufe(p, &p->desc.ops[8], a1, 1, &a2) : (a2 = a1, 0))
            return 0;
         if (a2.lo < 0.125f + 1.f / 1024.f)
            return 0;
      } else if (a1.lo < 0.125f + 1.f / 1024.f)
         return 0;
   }
   return 1;
}
static int draw_begin(vkr_renderer *r, int rect, int lines, int strip)
{
   VkDescriptorSet set;
   VkBuffer ring;
   r->pass_frisch = 0;

   frame_begin(r);
   if (!r->current)
      return 0;

   want_depth_ro(r, samples_depth_attachment(r));
   prepare_textures(r);
   if (!begin_pass(r))
      return 0;
   r->pass_frisch = 0;   /* has to be reset after begin_pass, which sets it */
   r->pass_draws++;

   storage_barrier(r, 1);
   if (r->cfg.n64_depth_compare)
      r->storage_written = 1;

   /* Only write FragDepth where it is needed (prim depth, or a depth image as target). Without it
    * the Mali G31 keeps early Z and forward pixel kill. The depth is the same, (2z-1)*vscale+vtrans
    * is just the depth range of the viewport. Draws with FragDepth keep 0..1. Depth bias for decals
    * works again without it. */
   if (r->fdvar < 0)
   {
      r->fdvar = (r->cfg.fragment_depth_write && !r->cfg.n64_depth_compare) ? 1 : 0;
   }
   {   /* draws: all, without FragDepth, with alpha test, with noise */
      vkr_program *zp = r->current;
      if (zp && !zp->is_special && !zp->is_client && zp->has_slot) {
         /* [2] = may discard, [3] = needs noise. The NOISE input of the combiner isn't visible
          * here, so [3] is a lower limit. */
      }
   }
   /* no alpha test, no cvgXAlpha, no depth image as target and no N64 depth compare: shader without
    * discard, keeps early Z */
   {
      vkr_program *kp = r->current;
      if (r->killvar < 0) { r->killvar = !r->cfg.n64_depth_compare ? 1 : 0; }
      r->nokill = r->killvar && kp && !kp->is_special && !kp->is_client && kp->has_slot && kp->shadow.renderTarget <= 1
         && ((!kp->shadow.enableAlphaTest && !kp->shadow.cvgXAlpha) || (kv2_sicher(kp)));
      if (kp && (kp->shadow.enableAlphaTest || kp->shadow.cvgXAlpha)) {   /* log every 65536 draws */
         }
   }
   if (r->fdvar)
   {
      vkr_program *cp = r->current;
      float lo = 0.f, hi = 1.f;
      r->nofd = 0;
      if (cp && !cp->is_special && !cp->is_client && cp->has_slot
            && cp->shadow.depthSource == 0 && cp->shadow.renderTarget == 0)
      {
         r->nofd = 1;
         lo = cp->shadow.depthScale[1] - cp->shadow.depthScale[0];
         hi = cp->shadow.depthScale[1] + cp->shadow.depthScale[0];
         lo = lo < 0.f ? 0.f : (lo > 1.f ? 1.f : lo);
         hi = hi < 0.f ? 0.f : (hi > 1.f ? 1.f : hi);
      }
      if (r->viewport.minDepth != lo || r->viewport.maxDepth != hi)
      {
         r->viewport.minDepth = lo;
         r->viewport.maxDepth = hi;
         r->dirty |= D_VIEWPORT;
      }
   }
   /* Translucent draws that don't need noise and don't write depth use a shader without noise
    * and dither. Opaque surfaces keep the grain. */
   {
      vkr_program *bp = r->current;
      if (r->blendbillig < 0) { r->blendbillig = 1; }
      r->ohnerausch = 0;
      if (r->blendbillig && r->cfg.noise && bp && !bp->is_special && !bp->is_client && bp->has_slot
            && r->enable[VKR_CAP_BLEND]
            && !(r->enable[VKR_CAP_DEPTH_TEST] && r->depth_write_on && !r->depth_ro)
            && !(bp->shadow.enableAlphaTest && bp->shadow.alphaCompareMode == 3)
            && !(bp->desc.flags & (1 << 14)))
      {
         r->ohnerausch = 1;
      }
      /* The noise is only used by alpha compare mode 3, dither mode 2 and the combiner input
       * NOISE. If none of them is active, use the variant without it. */
      {
         if (!r->ohnerausch && r->cfg.noise && bp && !bp->is_special && !bp->is_client && bp->has_slot
               && !(bp->shadow.enableAlphaTest && bp->shadow.alphaCompareMode == 3)
               && bp->shadow.colorDitherMode != 2 && bp->shadow.alphaDitherMode != 2
               && !(bp->desc.flags & (1 << 14)))
         {
            r->ohnerausch = 1;
         }
      }
      if (r->punktprobe < 0) { r->punktprobe = 3; }
      r->punktprobe_jetzt = r->punktprobe && bp && !bp->is_special && !bp->is_client && bp->has_slot
            && (r->punktprobe == 3 || (r->enable[VKR_CAP_BLEND]
            /* 3 = also for opaque draws, the 3-point filter needs three texture reads */
            && !(r->enable[VKR_CAP_DEPTH_TEST] && r->depth_write_on && !r->depth_ro)));
   }
   if (r->dirty)
      flush_dynamic(r);
   if (!bind_for_draw(r, rect, lines, strip))
      return 0;

   {
      VkCommandBuffer vorher = r->cmd;
      set = descriptors(r);
      if (set == VK_NULL_HANDLE)
         return 0;
      if (r->cmd != vorher)
      {
         /* The descriptor pool was full, so flush() has ended the pass and started a new command
          * buffer. Set up everything again, or this draw would run outside of a pass. */
         r->pool_im_draw++;
         if (r->ringfix)
         {
            if (!begin_pass(r))
               return 0;
            if (r->dirty)
               flush_dynamic(r);
            if (!bind_for_draw(r, rect, lines, strip))
               return 0;
         }
      }
   }
   if (set != r->bound_set || r->values_offset != r->bound_set_offset)
   {
      uint32_t off = r->values_offset;
      F(CmdBindDescriptorSets)(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->layout, 0, 1, &set, 1, &off);
      r->bound_set = set;
      r->bound_set_offset = off;
   }
   /* a flush since the reserve lost the bindings */
   if (!r->vb_valid)
   {
      ring = r->f->ring;
      F(CmdBindVertexBuffers)(r->cmd, 0, 1, &ring, &r->vb_offset);
      r->vb_valid = 1;
   }
   if (!r->ib_valid)
   {
      F(CmdBindIndexBuffer)(r->cmd, r->f->ring, r->ib_offset, VK_INDEX_TYPE_UINT16);
      r->ib_valid = 1;
   }
   return 1;
}

vkr_tri_vertex *vkr_tri_reserve(vkr_renderer *r, unsigned count)
{
   VkDeviceSize offset;
   vkr_tri_vertex *v = (vkr_tri_vertex*)ring_reserve(r, count * sizeof(vkr_tri_vertex), sizeof(float), &offset);
   r->vb_offset = offset;
   r->vb_valid = 1;
   F(CmdBindVertexBuffers)(r->cmd, 0, 1, &r->f->ring, &r->vb_offset);
   return v;
}

void *vkr_vertex_reserve(vkr_renderer *r, size_t bytes)
{
   VkDeviceSize offset;
   void *v = ring_reserve(r, bytes, sizeof(float), &offset);
   r->vb_offset = offset;
   r->vb_valid = 1;
   F(CmdBindVertexBuffers)(r->cmd, 0, 1, &r->f->ring, &r->vb_offset);
   return v;
}

void *vkr_vertex_open(vkr_renderer *r, size_t bytes)
{
   void *v = vkr_vertex_reserve(r, bytes);
   r->open_at = r->vb_offset;
   r->open_end = r->vb_offset + bytes;
   r->open_frame = r->f;
   return v;
}

void vkr_vertex_close(vkr_renderer *r, size_t used)
{
   /* the rest given back while nothing was reserved after it */
   if (r->open_frame == r->f && r->f->ring_at == r->open_end && used <= r->open_end - r->open_at)
      r->f->ring_at = r->open_at + used;
   r->open_frame = NULL;
}

vkr_rect_vertex *vkr_rect_reserve(vkr_renderer *r, unsigned count)
{
   VkDeviceSize offset;
   vkr_rect_vertex *v = (vkr_rect_vertex*)ring_reserve(r, count * sizeof(vkr_rect_vertex), sizeof(float), &offset);
   r->vb_offset = offset;
   r->vb_valid = 1;
   F(CmdBindVertexBuffers)(r->cmd, 0, 1, &r->f->ring, &r->vb_offset);
   return v;
}

uint16_t *vkr_index_reserve(vkr_renderer *r, unsigned count)
{
   VkDeviceSize offset;
   uint16_t *i = (uint16_t*)ring_reserve(r, count * sizeof(uint16_t), 2, &offset);
   r->ib_offset = offset;
   r->ib_valid = 1;
   F(CmdBindIndexBuffer)(r->cmd, r->f->ring, offset, VK_INDEX_TYPE_UINT16);
   return i;
}

static int zustmerk(void)   /* bit 1 = topology, bit 2 = dynamic state per field */
{
   return 1;
}
static void set_topology(vkr_renderer *r, int topology)
{
   VkPrimitiveTopology t = topology == VKR_TOPO_STRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
      : (topology == VKR_TOPO_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   int topomerk = zustmerk() & 1;   /* only send it if it has changed */
   if (!r->eds)
      return;
   if (topomerk && (int)t == r->bound_topo) { return; }
   F(CmdSetPrimitiveTopologyEXT)(r->cmd, t);
   r->bound_topo = (int)t;
}

unsigned pow2_fs_draws;   /* draws since the last submit */
void vkr_draw_tris(vkr_renderer *r, int topology, unsigned vertices, unsigned indices)
{
   pow2_fs_draws++;
   if (!draw_begin(r, 0, topology == VKR_TOPO_LINES, topology == VKR_TOPO_STRIP))
      return;
   set_topology(r, topology);
   if (indices)
      F(CmdDrawIndexed)(r->cmd, indices, 1, 0, 0, 0);
   else
      F(CmdDraw)(r->cmd, vertices, 1, 0, 0);
}

void vkr_jitter(vkr_renderer *r, float x, float y)
{
   r->jitter[0] = x;
   r->jitter[1] = y;
}

void vkr_get_viewport(const vkr_renderer *r, float *xywh)
{
   xywh[0] = r->viewport.x;
   xywh[1] = r->viewport.y;
   xywh[2] = r->viewport.width;
   xywh[3] = r->viewport.height;
}

unsigned vkr_draw_fbo(const vkr_renderer *r)
{
   return r->draw_fbo;
}

unsigned vkr_draw_state(const vkr_renderer *r, int *cull)
{
   unsigned state = 0;
   if (r->enable[VKR_CAP_DEPTH_TEST])
   {
      if (r->depth_cmp != VKR_CMP_ALWAYS)
         state |= 1;
      if (r->depth_write_on)
         state |= 2;
   }
   if (r->enable[VKR_CAP_BLEND])
      state |= 4;
   *cull = r->enable[VKR_CAP_CULL] ? r->cull_mode : VKR_CULL_NONE;
   return state;
}

void vkr_draw_rects(vkr_renderer *r, int topology, unsigned vertices)
{
   if (!draw_begin(r, 1, 0, topology == VKR_TOPO_STRIP))
      return;
   set_topology(r, topology);
   F(CmdDraw)(r->cmd, vertices, 1, 0, 0);
}

void vkr_draw_line(vkr_renderer *r, unsigned vertices, float width)
{
   if (!draw_begin(r, 0, 1, 0))
      return;
   if (r->line_width != width)
   {
      r->line_width = width;
      F(CmdSetLineWidth)(r->cmd, width);
   }
   set_topology(r, VKR_TOPO_LINES);
   F(CmdDraw)(r->cmd, vertices, 1, 0, 0);
}

/* ---- state setters ---- */
void vkr_enable(vkr_renderer *r, int cap, int on)
{
   if (r->enable[cap] == on)
      return;
   r->enable[cap] = on;
   if (cap == VKR_CAP_SCISSOR)
      r->dirty |= D_SCISSOR;
   else if (cap == VKR_CAP_CULL || cap == VKR_CAP_DEPTH_TEST)
      r->dirty |= D_EDS;
   else if (cap == VKR_CAP_POLY_OFFSET)
      r->dirty |= D_BIAS;
   else if (cap == VKR_CAP_BLEND)
      r->dirty |= D_EDS3;
}

int vkr_is_enabled(const vkr_renderer *r, int cap) { return r->enable[cap]; }

void vkr_set_clamp(vkr_renderer *r, int depth_clamp, int clip)
{
   r->depth_clamp = depth_clamp;
   r->dirty |= D_EDS3;
   r->clip = clip;
   {  /* no depthClamp on this GPU (Mali-G31), clamp in the vertex shader (bit 2 in clip_enable) */
      if (depth_clamp && !gliden64_vulkan_has_depth_clamp()) r->clip |= 2;
   }
}

void vkr_cull(vkr_renderer *r, int mode)
{
   if (r->cull_mode != mode)
   {
      r->cull_mode = mode;
      r->dirty |= D_EDS;
   }
}

void vkr_depth_write(vkr_renderer *r, int on)
{
   if (r->depth_write_on != on)
   {
      r->depth_write_on = on;
      r->dirty |= D_EDS;
   }
}

void vkr_depth_compare(vkr_renderer *r, int cmp)
{
   if (r->depth_cmp != cmp)
   {
      r->depth_cmp = cmp;
      r->dirty |= D_EDS;
   }
}

void vkr_viewport(vkr_renderer *r, int x, int y, int w, int h)
{
   /* same viewport and the depth range is 0..1 already, nothing to do */
   if (r->viewport.x == (float)x && r->viewport.y == (float)y && r->viewport.width == (float)w &&
       r->viewport.height == (float)h && r->viewport.minDepth == 0.f && r->viewport.maxDepth == 1.f) {
      return;
   }
   r->viewport.x = (float)x;
   r->viewport.y = (float)y;
   r->viewport.width = (float)w;
   r->viewport.height = (float)h;
   r->viewport.minDepth = 0.f;
   r->viewport.maxDepth = 1.f;
   r->dirty |= D_VIEWPORT;
}

void vkr_scissor(vkr_renderer *r, int x, int y, int w, int h)
{
   r->scissor.offset.x = x;
   r->scissor.offset.y = y;
   r->scissor.extent.width = (uint32_t)(w < 0 ? 0 : w);
   r->scissor.extent.height = (uint32_t)(h < 0 ? 0 : h);
   r->dirty |= D_SCISSOR;
}

void vkr_blend(vkr_renderer *r, int src, int dst, int src_a, int dst_a)
{
   r->st.src = (unsigned)src;
   r->st.dst = (unsigned)dst;
   r->dirty |= D_EDS3;
   r->st.src_a = (unsigned)src_a;
   r->st.dst_a = (unsigned)dst_a;
}

void vkr_color_mask(vkr_renderer *r, int rgb, int alpha)
{
   r->st.no_rgb = rgb ? 0 : 1;
   r->st.no_alpha = alpha ? 0 : 1;
}

void vkr_blend_color(vkr_renderer *r, float cr, float g, float b, float a)
{
   r->blend_color[0] = cr;
   r->blend_color[1] = g;
   r->blend_color[2] = b;
   r->blend_color[3] = a;
   r->dirty |= D_BLEND;
}

void vkr_polygon_offset(vkr_renderer *r, float factor, float units)
{
   r->bias_factor = factor;
   r->bias_units = units;
   r->dirty |= D_BIAS;
}

/* how many passes start with a full clear? color at the start, depth at the start, other clears,
 * new passes */
static void clear_attachment(vkr_renderer *r, VkImageAspectFlags aspect, const VkClearValue *v, unsigned w, unsigned h)
{
   VkClearAttachment a;
   VkClearRect rect;
   memset(&a, 0, sizeof(a));
   memset(&rect, 0, sizeof(rect));
   a.aspectMask = aspect;
   a.clearValue = *v;
   if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
   {  /* the depth image can be smaller than the pass, so limit the rectangle to it */
      unsigned f = r->pass_fbo ? r->pass_fbo : r->draw_fbo;
      if (f && f < MAX_FBOS && r->fbos[f].depth && r->fbos[f].depth < MAX_IMAGES)
      {
         const vkr_image *d = &r->images[r->fbos[f].depth];
         if (d->w && w > d->w) { w = d->w; }
         if (d->h && h > d->h) { h = d->h; }
      }
      if (!w || !h) return;
   }
   rect.rect.extent.width = w;
   rect.rect.extent.height = h;
   rect.layerCount = 1;
   F(CmdClearAttachments)(r->cmd, 1, &a, 1, &rect);
}

int vkr_clear_depth_tex(vkr_renderer *r, unsigned t)
{  /* clear the depth image t, not the one of draw_fbo: at once in an open pass, otherwise it stays pending */
   VkClearValue v;
   frame_begin(r);
   if (!t || t >= MAX_IMAGES || r->images[t].image == VK_NULL_HANDLE)
      return 0;
   memset(&v, 0, sizeof(v)); v.depthStencil.depth = 1.f;
   if (r->pass_open && r->pass_fbo && r->pass_fbo < MAX_FBOS && r->fbos[r->pass_fbo].depth == t && !r->pass_depth_ro
       && tc2_deckt(r->fbos[r->pass_fbo].w, r->fbos[r->pass_fbo].h, &r->images[t], 0))
   {
      clear_attachment(r, VK_IMAGE_ASPECT_DEPTH_BIT, &v, r->fbos[r->pass_fbo].w, r->fbos[r->pass_fbo].h);
      return 1;
   }
   /* the whole image includes the pending rectangles */
   r->tief_teil_n = r->tief_offen && r->tief_offen != t ? r->tief_teil_n : 0;
   if (r->tief_offen && r->tief_offen != t)
   {  /* another image is still pending, clear that one now */
      vkr_image *alt = &r->images[r->tief_offen];
      if (alt->image != VK_NULL_HANDLE) tief_transfer_loeschen(r, alt); else r->tief_offen = 0;
   }
   if (r->pass_open && r->pass_fbo && r->pass_fbo < MAX_FBOS && r->fbos[r->pass_fbo].depth == t && !r->pass_depth_ro)
   /* t is bound in the open pass, which is too small. A pending clear would come after the next
    * draws, so end the pass and clear the whole image by transfer. */
   {
      tief_transfer_loeschen(r, &r->images[t]);
      return 1;
   }
   r->tief_offen = t; r->tief_teil_n = 0;
   return 1;
}

static int vkr_clear_depth_teil(vkr_renderer *r, unsigned t, int x, int y, int b, int l)
/* Only a rectangle. At once in an open pass with this depth, otherwise keep up to 8 rectangles for
 * the start of the next pass. */
{
   VkClearRect c; const vkr_image *d;
   frame_begin(r);
   if (!t || t >= MAX_IMAGES || r->images[t].image == VK_NULL_HANDLE)
      return 0;
   d = &r->images[t];
   if (d->w && (unsigned)(x + b) > d->w) b = (int)d->w - x;
   if (d->h && (unsigned)(y + l) > d->h) l = (int)d->h - y;
   if (b <= 0 || l <= 0)
      return 1;
   if (d->w && d->h && !x && !y && (unsigned)b == d->w && (unsigned)l == d->h)
      return vkr_clear_depth_tex(r, t);
   memset(&c, 0, sizeof(c));
   c.rect.offset.x = x;
   c.rect.offset.y = y;
   c.rect.extent.width = (unsigned)b;
   c.rect.extent.height = (unsigned)l;
   c.layerCount = 1;
   if (r->pass_open && r->pass_fbo && r->pass_fbo < MAX_FBOS && r->fbos[r->pass_fbo].depth == t && !r->pass_depth_ro)
   {
      if ((unsigned)(x + b) <= r->fbos[r->pass_fbo].w && (unsigned)(y + l) <= r->fbos[r->pass_fbo].h)
      { tief_teil_jetzt(r, &c, 1); return 1; }
      /* the rectangle is larger than the pass, end it or the clear would come after the next draws */
      end_pass(r);
   }
   if (r->tief_offen && r->tief_offen != t)
   {
      vkr_image *alt = &r->images[r->tief_offen];
      if (alt->image != VK_NULL_HANDLE) tief_transfer_loeschen(r, alt); else r->tief_offen = 0;
   }
   if (r->tief_offen == t && !r->tief_teil_n) { return 1; }
   if (!r->tief_offen) r->tief_teil_n = 0;
   if (r->tief_teil_n >= 8) { return 0; }
   r->tief_teil[r->tief_teil_n++] = c; r->tief_offen = t;
   return 1;
}

void vkr_tiefe_tex(vkr_renderer *r, unsigned t, int x, int y, int b, int l)
/* Runs in the worker, so only one thread uses the command buffer and the pass. Falls back to a
 * normal depth clear if the image isn't valid. */
{
   if (b > 0 && l > 0 ? !vkr_clear_depth_teil(r, t, x, y, b, l) : !vkr_clear_depth_tex(r, t))
      vkr_clear_depth(r);
}
/* Make the source of the window copy readable before the window is cleared, otherwise
 * ensure_layout would end the pass that was just opened. Not for depth, MSAA and storage images. */
void vkr_lesebereit(vkr_renderer *r, unsigned h)
{
   vkr_image *i;
   if (!h || h >= MAX_IMAGES) return;
   i = &r->images[h];
   if (i->image == VK_NULL_HANDLE || i->is_depth || i->samples > 1 || storage_bound(r, h)) return;
   if (i->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return;
   frame_begin(r);
   ensure_layout(r, i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   i->used_serial = r->serial;
}

static void target_size(vkr_renderer *r, unsigned *w, unsigned *h)
{
   if (r->draw_fbo)
   {
      *w = r->fbos[r->draw_fbo].w;
      *h = r->fbos[r->draw_fbo].h;
   }
   else
   {
      *w = r->f->win_w;
      *h = r->f->win_h;
   }
}

void vkr_clear_color(vkr_renderer *r, float cr, float g, float b, float a)
{
   VkClearValue v;
   unsigned w, h;
   frame_begin(r);
   if (r->draw_fbo && !r->fbos[r->draw_fbo].color)
      return;
   if (r->draw_fbo)
   {
      /* N64 depth compare's depth images: storage, cleared outside a pass */
      vkr_image *c = &r->images[r->fbos[r->draw_fbo].color];
      if (c->image == VK_NULL_HANDLE)
         return;
      if (!color_attachable(c->fmt))
      {
         VkClearColorValue cv;
         VkImageSubresourceRange range;
         cv.float32[0] = cr;
         cv.float32[1] = g;
         cv.float32[2] = b;
         cv.float32[3] = a;
         memset(&range, 0, sizeof(range));
         range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
         range.levelCount = VK_REMAINING_MIP_LEVELS;
         range.layerCount = 1;
         /* never do a transfer within an open pass, the one of the old target may still be open */
         { end_pass(r); }
         ensure_layout(r, c, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         F(CmdClearColorImage)(r->cmd, c->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
         c->used_serial = r->serial;
         return;
      }
   }
   want_depth_ro(r, (r->pass_open && r->pass_fbo == r->draw_fbo) ? r->pass_depth_ro : 0);
   if (!begin_pass(r))
      return;
   v.color.float32[0] = cr;
   v.color.float32[1] = g;
   v.color.float32[2] = b;
   v.color.float32[3] = a;
   target_size(r, &w, &h);
   clear_attachment(r, VK_IMAGE_ASPECT_COLOR_BIT, &v, w, h);
}

/* Does the open pass cover the whole depth image and is the depth bound? Otherwise
 * CmdClearAttachments would only clear a part of it (Excitebike gets black frames). */
static int tc_pass_deckt(vkr_renderer *r)
{
   const vkr_fbo *p = &r->fbos[r->pass_fbo];
   const vkr_image *d;
   d = (p->depth && p->depth < MAX_IMAGES) ? &r->images[p->depth] : NULL;
   if (d && (!d->w || p->w >= d->w) && (!d->h || p->h >= d->h)) { return 1; }
   return 0;
}

void vkr_clear_depth(vkr_renderer *r)
{
   VkClearValue v;
   unsigned w, h;
   frame_begin(r);
   if (r->pass_open && r->pass_fbo && r->pass_fbo != r->draw_fbo && r->draw_fbo && r->pass_fbo < MAX_FBOS &&
       r->draw_fbo < MAX_FBOS && r->fbos[r->draw_fbo].depth &&
       r->fbos[r->draw_fbo].depth == r->fbos[r->pass_fbo].depth && !r->pass_depth_ro &&
       tc_pass_deckt(r)) { /* same depth as in the current pass, clear it there without changing the target */
      v.depthStencil.depth = 1.f; v.depthStencil.stencil = 0;
      clear_attachment(r, VK_IMAGE_ASPECT_DEPTH_BIT, &v, r->fbos[r->pass_fbo].w, r->fbos[r->pass_fbo].h);
      return;
   }
   if (!r->draw_fbo || !r->fbos[r->draw_fbo].depth)
   {  /* dropped, only count it */
      return;
   }
   want_depth_ro(r, 0);
   if (!begin_pass(r))
      return;
   v.depthStencil.depth = 1.f;
   v.depthStencil.stencil = 0;
   target_size(r, &w, &h);
   clear_attachment(r, VK_IMAGE_ASPECT_DEPTH_BIT, &v, w, h);
}

/* As glClear: inside the scissor while it is on, and only what the colour
 * mask writes. */
void vkr_clear_masked(vkr_renderer *r, const float *rgba, int depth, float z)
{
   VkClearAttachment a[2];
   VkClearRect rect;
   unsigned w, h, n = 0;
   int x0 = 0, y0 = 0, x1, y1;

   frame_begin(r);
   if (!r->draw_fbo)
      return;
   if (!rgba || (r->st.no_rgb && r->st.no_alpha) || !r->fbos[r->draw_fbo].color)
      rgba = NULL;
   if (!r->fbos[r->draw_fbo].depth)
      depth = 0;
   if (!rgba && !depth)
      return;
   want_depth_ro(r, 0);
   if (!begin_pass(r))
      return;
   target_size(r, &w, &h);
   x1 = (int)w;
   y1 = (int)h;
   if (r->enable[VKR_CAP_SCISSOR])
   {
      if (r->scissor.offset.x > x0) x0 = r->scissor.offset.x;
      if (r->scissor.offset.y > y0) y0 = r->scissor.offset.y;
      if (r->scissor.offset.x + (int)r->scissor.extent.width < x1)
         x1 = r->scissor.offset.x + (int)r->scissor.extent.width;
      if (r->scissor.offset.y + (int)r->scissor.extent.height < y1)
         y1 = r->scissor.offset.y + (int)r->scissor.extent.height;
   }
   if (x1 <= x0 || y1 <= y0)
      return;
   memset(a, 0, sizeof(a));
   memset(&rect, 0, sizeof(rect));
   if (rgba)
   {
      if (r->st.no_rgb || r->st.no_alpha)
      {
         /* a partly masked colour: a clear attachment writes it all */
         rgba = NULL;
         if (!depth)
            return;
      }
      else
      {
         a[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
         a[n].clearValue.color.float32[0] = rgba[0];
         a[n].clearValue.color.float32[1] = rgba[1];
         a[n].clearValue.color.float32[2] = rgba[2];
         a[n].clearValue.color.float32[3] = rgba[3];
         n++;
      }
   }
   if (depth)
   {
      a[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
      a[n].clearValue.depthStencil.depth = z;
      n++;
   }
   rect.rect.offset.x = x0;
   rect.rect.offset.y = y0;
   rect.rect.extent.width = (uint32_t)(x1 - x0);
   rect.rect.extent.height = (uint32_t)(y1 - y0);
   {  /* count glClear too, full area only */
      unsigned k;
      for (k = 0; k < n; k++)
         ;
   }
   rect.layerCount = 1;
   F(CmdClearAttachments)(r->cmd, n, a, 1, &rect);
}

/* ---- blit ---- */

static int resolve_depth(vkr_renderer *r, unsigned read, unsigned draw, vkr_image *src, vkr_image *dst);

/* GL clips the source rectangle, scaling the destination with it. */
static void blit_clip_axis(int size, int *s0, int *s1, int *d0, int *d1)
{
   int sa = *s0, sb = *s1, da = *d0, db = *d1;
   int lo = sa < sb ? sa : sb, hi = sa < sb ? sb : sa;
   float scale;
   int len = hi - lo;

   if (lo >= 0 && hi <= size)
      return;
   scale = len ? (float)(db - da) / (float)(sb - sa) : 0.f;
   if (lo < 0)
      lo = 0;
   if (hi > size)
      hi = size;
   if (sa < sb)
   {
      *d0 = da + (int)((float)(lo - sa) * scale);
      *d1 = da + (int)((float)(hi - sa) * scale);
      *s0 = lo;
      *s1 = hi;
   }
   else
   {
      *d0 = da + (int)((float)(hi - sa) * scale);
      *d1 = da + (int)((float)(lo - sa) * scale);
      *s0 = hi;
      *s1 = lo;
   }
}

static void blit_clip(unsigned w, unsigned h, int *sx0, int *sy0, int *sx1, int *sy1,
      int *dx0, int *dy0, int *dx1, int *dy1)
{
   blit_clip_axis((int)w, sx0, sx1, dx0, dx1);
   blit_clip_axis((int)h, sy0, sy1, dy0, dy1);
}

int vkr_blit(vkr_renderer *r, unsigned read, unsigned draw,
      int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1,
      int color, int depth, int linear)
{
   vkr_image *src, *dst;
   vkr_image dst_window;
   int window = draw == 0;
   VkImageBlit b;
   VkImageResolve rv;

   frame_begin(r);
   { end_pass(r); }

   if (color)
   {
      if (!read || !r->fbos[read].color)
         return 0;
      src = &r->images[r->fbos[read].color];
      if (src->image == VK_NULL_HANDLE)
         return 0;
      blit_clip(src->w, src->h, &sx0, &sy0, &sx1, &sy1, &dx0, &dy0, &dx1, &dy1);
      if (window)
      {
         window_image(r, r->f);
         memset(&dst_window, 0, sizeof(dst_window));
         dst_window.image = r->f->win_image;
         dst_window.layout = r->f->win_layout;
         dst_window.w = (uint16_t)r->f->win_w;
         dst_window.h = (uint16_t)r->f->win_h;
         dst_window.samples = 1;
         dst = &dst_window;
         /* GL's window is bottom-up, this one is top-down */
         dy0 = dst_window.h - dy0;
         dy1 = dst_window.h - dy1;
      }
      else
      {
         if (!r->fbos[draw].color)
            return 0;
         dst = &r->images[r->fbos[draw].color];
      }
      if (src->image == VK_NULL_HANDLE || dst->image == VK_NULL_HANDLE)
         return 0;
      ensure_layout(r, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      src->used_serial = r->serial;
      if (dst->frisch) { { end_pass(r); } frisch_nullen(r, r->cmd, dst); }   /* blit into a fresh target */
      if (dst->layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
      {
         image_barrier(r, r->cmd, dst->image, VK_IMAGE_ASPECT_COLOR_BIT, dst->layout,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         dst->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      }
      dst->used_serial = r->serial;
      if (window)
         r->f->win_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

      if (src->samples > 1)
      {
         memset(&rv, 0, sizeof(rv));
         rv.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
         rv.srcSubresource.layerCount = 1;
         rv.dstSubresource = rv.srcSubresource;
         rv.srcOffset.x = sx0 < sx1 ? sx0 : sx1;
         rv.srcOffset.y = sy0 < sy1 ? sy0 : sy1;
         rv.dstOffset.x = dx0 < dx1 ? dx0 : dx1;
         rv.dstOffset.y = dy0 < dy1 ? dy0 : dy1;
         rv.extent.width = (uint32_t)abs(sx1 - sx0);
         rv.extent.height = (uint32_t)abs(sy1 - sy0);
         rv.extent.depth = 1;
         F(CmdResolveImage)(r->cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
      }
      else
      {
         memset(&b, 0, sizeof(b));
         b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
         b.srcSubresource.layerCount = 1;
         b.dstSubresource = b.srcSubresource;
         b.srcOffsets[0].x = sx0;
         b.srcOffsets[0].y = sy0;
         b.srcOffsets[1].x = sx1;
         b.srcOffsets[1].y = sy1;
         b.srcOffsets[1].z = 1;
         b.dstOffsets[0].x = dx0;
         b.dstOffsets[0].y = dy0;
         b.dstOffsets[1].x = dx1;
         b.dstOffsets[1].y = dy1;
         b.dstOffsets[1].z = 1;
         F(CmdBlitImage)(r->cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
      }
   }

   if (depth)
   {
      if (!read || !draw || !r->fbos[read].depth || !r->fbos[draw].depth)
         return color;
      src = &r->images[r->fbos[read].depth];
      dst = &r->images[r->fbos[draw].depth];
      if (src->image == VK_NULL_HANDLE || dst->image == VK_NULL_HANDLE)
         return color;
      if (src->samples > 1)
      {
         /* no blit takes a multisampled image: a whole, unscaled resolve */
         if (dst->samples == 1)
            resolve_depth(r, read, draw, src, dst);
         return 1;
      }
      blit_clip(src->w, src->h, &sx0, &sy0, &sx1, &sy1, &dx0, &dy0, &dx1, &dy1);
      ensure_layout(r, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      ensure_layout(r, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      src->used_serial = r->serial;
      dst->used_serial = r->serial;
      memset(&b, 0, sizeof(b));
      b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
      b.srcSubresource.layerCount = 1;
      b.dstSubresource = b.srcSubresource;
      b.srcOffsets[0].x = sx0;
      b.srcOffsets[0].y = sy0;
      b.srcOffsets[1].x = sx1;
      b.srcOffsets[1].y = sy1;
      b.srcOffsets[1].z = 1;
      b.dstOffsets[0].x = dx0;
      b.dstOffsets[0].y = dy0;
      b.dstOffsets[1].x = dx1;
      b.dstOffsets[1].y = dy1;
      b.dstOffsets[1].z = 1;
      F(CmdBlitImage)(r->cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
   }
   return 1;
}

/* ---- readback ---- */
vkr_readback *vkr_readback_new(vkr_renderer *r, size_t bytes)
{
   vkr_readback *rb = (vkr_readback*)calloc(1, sizeof(*rb));
   VkBufferCreateInfo info;
   VkMemoryRequirements req;
   VkMemoryAllocateInfo ma;
   int type;

   if (!rb)
      return NULL;
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   info.size = bytes;
   info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   if (F(CreateBuffer)(r->device, &info, NULL, &rb->buffer) != VK_SUCCESS)
   {
      free(rb);
      return NULL;
   }
   F(GetBufferMemoryRequirements)(r->device, rb->buffer, &req);
   type = find_memory_type(r, req.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
   if (type < 0)
      type = find_memory_type(r, req.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   memset(&ma, 0, sizeof(ma));
   ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   ma.allocationSize = req.size;
   ma.memoryTypeIndex = (uint32_t)type;
   /* HOST_CACHED is preferred. If the memory isn't HOST_COHERENT, it has to be invalidated
    * before every read, or the CPU gets old data. */
   if (type >= 0)
   {
      VkMemoryPropertyFlags fl = r->mem.memoryTypes[type].propertyFlags;
      rb->nonkoh = !(fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      rb->r = r;
   }
   if (type < 0 || F(AllocateMemory)(r->device, &ma, NULL, &rb->mem) != VK_SUCCESS)
   {
      F(DestroyBuffer)(r->device, rb->buffer, NULL);
      free(rb);
      return NULL;
   }
   if (F(BindBufferMemory)(r->device, rb->buffer, rb->mem, 0) != VK_SUCCESS
    || F(MapMemory)(r->device, rb->mem, 0, VK_WHOLE_SIZE, 0, &rb->map) != VK_SUCCESS || !rb->map)
   {
      F(FreeMemory)(r->device, rb->mem, NULL);
      F(DestroyBuffer)(r->device, rb->buffer, NULL);
      free(rb);
      return NULL;
   }
   rb->bytes = bytes;
   return rb;
}

void vkr_readback_delete(vkr_renderer *r, vkr_readback *rb)
{
   if (!rb)
      return;
   trash(r, G_BUFFER, (uint64_t)(uintptr_t)rb->buffer, NULL);
   trash(r, G_MEMORY, (uint64_t)(uintptr_t)rb->mem, NULL);
   free(rb);
}

static unsigned vkrb_bpp(VkFormat f)
{
   switch (f) {
   case VK_FORMAT_D16_UNORM: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
   case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
   case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SFLOAT: return 2;
   case VK_FORMAT_R8_UNORM: return 1;
   default: return 4;
   }
}
static void readback_copy(vkr_renderer *r, vkr_readback *rb, vkr_image *i, int x, int y, unsigned w, unsigned h)
{
   VkBufferImageCopy c;
   {  /* limit the area to the image and the buffer */
      unsigned bpp = vkrb_bpp(i->format);
      if (!rb || rb->buffer == VK_NULL_HANDLE) return;
      if (x < 0) x = 0;
      if (y < 0) y = 0;
      if ((unsigned)x >= i->w || (unsigned)y >= i->h) w = h = 0;
      if (w && (unsigned)x + w > i->w) w = i->w - (unsigned)x;
      if (h && (unsigned)y + h > i->h) h = i->h - (unsigned)y;
      if (w && (size_t)w * h * bpp > rb->bytes) h = (unsigned)(rb->bytes / ((size_t)w * bpp));
      if (!w || !h) return;
   }
   frame_begin(r);
   { end_pass(r); }
   ensure_layout(r, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   i->used_serial = r->serial;
   memset(&c, 0, sizeof(c));
   c.imageSubresource.aspectMask = aspect_of(i);
   c.imageSubresource.layerCount = 1;
   c.imageOffset.x = x;
   c.imageOffset.y = y;
   c.imageExtent.width = w;
   c.imageExtent.height = h;
   c.imageExtent.depth = 1;
   F(CmdCopyImageToBuffer)(r->cmd, i->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb->buffer, 1, &c);
   {  /* make the copy visible for the host */
      VkBufferMemoryBarrier bb;
      memset(&bb, 0, sizeof(bb));
      bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
      bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bb.buffer = rb->buffer;
      bb.offset = 0;
      bb.size = VK_WHOLE_SIZE;
      F(CmdPipelineBarrier)(r->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1,
                            &bb, 0, NULL);
   }
   rb->serial = r->serial;
   rb->frame_nr = r->frame_nr;
}

void vkr_readback_tex(vkr_renderer *r, vkr_readback *rb, unsigned tex, int x, int y, unsigned w, unsigned hgt)
{
   vkr_image *i;
   if (!tex || tex >= MAX_IMAGES)
      return;
   i = &r->images[tex];
   if (i->image == VK_NULL_HANDLE)
      return;
   readback_copy(r, rb, i, x, y, w, hgt);
}

void vkr_readback_fbo(vkr_renderer *r, vkr_readback *rb, int x, int y, unsigned w, unsigned hgt, int depth)
{
   vkr_fbo *o = &r->fbos[r->read_fbo];
   unsigned t = depth ? o->depth : o->color;
   vkr_readback_tex(r, rb, t, x, y, w, hgt);
}

int vkr_readback_ready(vkr_renderer *r, vkr_readback *rb, int wait)
{
   unsigned i;
   if (!rb) return 1;
   if (!rb->serial)
      return 1;
   if (vs_an() && !wait)
   /* The result must not depend on the speed of the GPU, or recordings would drift. Recorded in the
    * current frame means not ready, from an earlier frame means wait for it. */
   {
      /* An asynchronous readback is ready 2 frames later, so the CPU doesn't have to wait for
       * the previous frame, which is still on the GPU. The color buffer reaches RDRAM one frame
       * later. */
      if (rb->frame_nr == r->frame_nr && r->frame_open)
         return 0;
      if (rb->frame_nr + 2 > r->frame_nr)   /* 1 = no extra delay */
         return 0;
      wait = 1;
   }
   if (rb->serial == r->serial && r->frame_open)
   {
      /* still being recorded: a wait is a real CPU reader, so it goes now */
      if (!wait)
         return 0;
      flush(r);
   }
   i = rb->serial % MAX_SUBMITS;
   if (r->fence_serial[i] != rb->serial)
      return 1;
   if (wait)
   {
      F(WaitForFences)(r->device, 1, &r->fences[i], VK_TRUE, ~(uint64_t)0);
      return 1;
   }
   return F(GetFenceStatus)(r->device, r->fences[i]) == VK_SUCCESS;
}

const void *vkr_readback_data(vkr_readback *rb)
{
   if (!rb) return NULL;
   if (rb->nonkoh && rb->r && rb->mem != VK_NULL_HANDLE)
   {
      VkMappedMemoryRange mr;
      memset(&mr, 0, sizeof(mr));
      mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
      mr.memory = rb->mem;
      mr.offset = 0;
      mr.size = VK_WHOLE_SIZE;
      rb->r->fn.InvalidateMappedMemoryRanges(rb->r->device, 1, &mr);
   }
   return rb->map;
}

/* ---- programs ---- */
static bool jobs_done(void *ctx)
{
   vkr_renderer *r = (vkr_renderer*)ctx;
   return retro_atomic_load_acquire_int(&r->job_count) == 0;
}

static vkr_program *program_new(vkr_renderer *r)
{
   vkr_program *p;
   if (r->n_programs < MAX_PROGRAMS)
      p = &r->programs[r->n_programs++];
   else
      p = (vkr_program*)calloc(1, sizeof(*p));
   if (!p)
      return NULL;
   memset(p, 0, sizeof(*p));
   p->r = r;
   p->id = ++r->next_program;
   return p;
}

vkr_program *vkr_combiner_new(vkr_renderer *r, const vkr_combiner_desc *desc, int rect)
{
   vkr_program *p = program_new(r);
   if (!p)
      return NULL;
   p->desc = *desc;
   p->rect = rect;
   return p;
}

vkr_program *vkr_special_new(vkr_renderer *r, int vs_kind, int fs_kind)
{
   vkr_program *p = program_new(r);
   if (!p)
      return NULL;
   p->is_special = 1;
   p->vs_kind = vs_kind;
   p->fs_kind = fs_kind;
   return p;
}

vkr_program *vkr_client_new(vkr_renderer *r, const vkr_client_desc *desc)
{
   vkr_program *p;
   if (desc->layout.count > VKR_CLIENT_ATTRS)
      return NULL;
   p = program_new(r);
   if (!p)
      return NULL;
   p->is_client = 1;
   p->layout = desc->layout;
   p->fallback = desc->fallback;
   if (desc->fallback && !desc->vs)
      p->client_vs = desc->fallback->client_vs; /* its vertex shader is the fallback's */
   else
   {
      p->client_vs = make_module(r, desc->vs, desc->vs_words);
      p->owns_vs = 1;
   }
   if (desc->fs)
      p->fs = make_module(r, desc->fs, desc->fs_words);
   else
   {
      /* written by the worker with its first pipeline */
      p->write_fs = desc->write_fs;
      memcpy(p->client_key, desc->key, sizeof(p->client_key));
   }
   if (p->client_vs == VK_NULL_HANDLE || (p->fs == VK_NULL_HANDLE && !p->write_fs))
   {
      vkr_program_delete(r, p);
      return NULL;
   }
   return p;
}

/* The pipeline of the state set now, given to the worker; where the
 * queue is full, waited for room when @wait, left out where not (0) */
static int client_prewarm(vkr_renderer *r, vkr_program *p, int wait)
{
   const vkr_fbo *o = &r->fbos[r->draw_fbo];
   const vkr_image *c = o->color ? &r->images[o->color] : NULL;
   const vkr_image *d = o->depth ? &r->images[o->depth] : NULL;
   pipe_entry *e;
   uint64_t key;
   int rp;

   if (!r->draw_fbo || (!c && !d))
      return 1;
   rp = get_render_pass(r, c ? c->format : VK_FORMAT_UNDEFINED, d ? d->format : VK_FORMAT_UNDEFINED,
         c ? c->samples : d->samples);
   if (rp < 0)
      return 1;
   r->st.rp = (unsigned)rp;
   key = state_key(r, 0, 0, 0);
   e = pipe_lookup(r, p->id, key);
   if (!e || retro_atomic_load_acquire_int(&e->status) != PS_EMPTY)
      return 1;
   while (!pipe_queue(r, e, p, VK_NULL_HANDLE, VK_NULL_HANDLE, key))
   {
      if (!wait)
         return 0;
      rdp_worker_wait(r->worker, jobs_done, r);
   }
   return 1;
}

void vkr_client_prewarm(vkr_renderer *r, vkr_program *p)
{
   client_prewarm(r, p, 1);
}

int vkr_client_prewarm_ahead(vkr_renderer *r, vkr_program *p)
{
   return client_prewarm(r, p, 0);
}

void vkr_client_prewarm_ahead_wait_for_test(vkr_renderer *r)
{
   if (r->wait_client)
      rdp_worker_wait(r->worker, jobs_done, r);
}

/* At load: what vkr_client_prewarm asked for, built */
void vkr_client_prewarm_wait(vkr_renderer *r)
{
   rdp_worker_wait(r->worker, jobs_done, r);
}

void vkr_client_push(vkr_renderer *r, vkr_program *p, const int ops[16], int flags, const float special[4])
{
   (void)r;
   memcpy(p->desc.ops, ops, sizeof(p->desc.ops));
   p->desc.flags = flags;
   memcpy(p->special, special, sizeof(p->special));
}

void vkr_program_delete(vkr_renderer *r, vkr_program *p)
{
   if (!p)
      return;
   /* its pipelines were published under its id and stay valid; the jobs
    * referring to it must be done first */
   rdp_worker_wait(r->worker, jobs_done, r);
   if (r->current == p)
      r->current = NULL;
   if (p->fs != VK_NULL_HANDLE)
      F(DestroyShaderModule)(r->device, p->fs, NULL);
   if (p->fs_nofd != VK_NULL_HANDLE)
      F(DestroyShaderModule)(r->device, p->fs_nofd, NULL);
   {  unsigned k;
      for (k = 0; k < 16; k++) if (p->fs_k[k] != VK_NULL_HANDLE) F(DestroyShaderModule)(r->device, p->fs_k[k], NULL); }
   if (p->client_vs != VK_NULL_HANDLE && p->owns_vs)
      F(DestroyShaderModule)(r->device, p->client_vs, NULL);
   if (p < r->programs || p >= r->programs + MAX_PROGRAMS)
      free(p);
}

void vkr_use(vkr_renderer *r, vkr_program *p)
{
   r->current = p;
   if (p && p->has_slot && p->slot_stamp == r->slot_gen)
      r->values_offset = p->slot_offset;
}

void vkr_values(vkr_renderer *r, vkr_program *p, const CombinerValues *v)
{
   VkDeviceSize offset;
   void *dst;

   frame_begin(r);
   /* Nothing changed since this frame's slot: the GPU reads that one. */
   if (p->has_slot && p->slot_stamp == r->slot_gen && memcmp(&p->shadow, v, sizeof(*v)) == 0)
   {
      r->values_offset = p->slot_offset;
      return;
   }
   dst = ring_reserve(r, sizeof(*v), r->props.limits.minUniformBufferOffsetAlignment, &offset);
   memcpy(dst, v, sizeof(*v));
   memcpy(&p->shadow, v, sizeof(*v));
   p->slot = (const CombinerValues*)dst;
   p->slot_offset = (uint32_t)offset;
   p->slot_stamp = r->slot_gen;
   p->has_slot = 1;
   r->values_offset = (uint32_t)offset;
}

void vkr_values_raw(vkr_renderer *r, vkr_program *p, const void *v, size_t bytes)
{
   VkDeviceSize offset;
   void *dst;

   if (bytes > sizeof(CombinerValues))
      return;
   frame_begin(r);
   if (p->has_slot && p->slot_stamp == r->slot_gen && memcmp(&p->shadow, v, bytes) == 0)
   {
      r->values_offset = p->slot_offset;
      return;
   }
   /* the block's whole range, as the descriptor has it */
   dst = ring_reserve(r, sizeof(CombinerValues), r->props.limits.minUniformBufferOffsetAlignment, &offset);
   memcpy(dst, v, bytes);
   memcpy(&p->shadow, v, bytes);
   p->slot = (const CombinerValues*)dst;
   p->slot_offset = (uint32_t)offset;
   p->slot_stamp = r->slot_gen;
   p->has_slot = 1;
   r->values_offset = (uint32_t)offset;
}

void vkr_special_params(vkr_renderer *r, vkr_program *p, float a, float b, float c, float d)
{
   (void)r;
   p->special[0] = a;
   p->special[1] = b;
   p->special[2] = c;
   p->special[3] = d;
}

/* ---- present ---- */
void vkr_set_window(vkr_renderer *r, unsigned w, unsigned h)
{
   r->window_w = w;
   r->window_h = h;
   if (r->viewport.width == 1.f && r->viewport.height == 1.f)
   {
      r->viewport.width = (float)w;
      r->viewport.height = (float)h;
   }
}

/* ---- the temporal upscaler's inputs ---- */
#define UP_MV    0
#define UP_MASK  1
#define UP_DEPTH 2

int vkr_upscaler_init(vkr_renderer *r)
{
   VkAttachmentDescription att[3];
   VkAttachmentReference refs[3];
   VkSubpassDescription sub;
   VkRenderPassCreateInfo rpi;
   VkPushConstantRange range;
   VkPipelineLayoutCreateInfo pl;
   VkFormatProperties fp;
   VkShaderModule vs, fs;
   PFN_vkGetPhysicalDeviceFormatProperties get_format;
   unsigned i;
   int ok = 1;

   if (r->up_ready)
      return 1;
   get_format = (PFN_vkGetPhysicalDeviceFormatProperties)r->vk->get_instance_proc_addr(r->vk->instance,
         "vkGetPhysicalDeviceFormatProperties");
   memset(&fp, 0, sizeof(fp));
   if (get_format)
      get_format(r->vk->gpu, VK_FORMAT_D32_SFLOAT, &fp);
   r->up_depth_format = ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
         && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
      ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D16_UNORM;

   memset(att, 0, sizeof(att));
   for (i = 0; i < 3; i++)
   {
      att[i].samples = VK_SAMPLE_COUNT_1_BIT;
      att[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      /* read by the frontend as they leave the pass */
      att[i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      refs[i].attachment = i;
      refs[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   }
   att[UP_MV].format = VK_FORMAT_R16G16_SFLOAT;
   att[UP_MASK].format = VK_FORMAT_R8_UNORM;
   att[UP_DEPTH].format = r->up_depth_format;
   refs[UP_DEPTH].layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   memset(&sub, 0, sizeof(sub));
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 2;
   sub.pColorAttachments = refs;
   sub.pDepthStencilAttachment = &refs[UP_DEPTH];
   memset(&rpi, 0, sizeof(rpi));
   rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
   rpi.attachmentCount = 3;
   rpi.pAttachments = att;
   rpi.subpassCount = 1;
   rpi.pSubpasses = &sub;
   if (F(CreateRenderPass)(r->device, &rpi, NULL, &r->up_rp) != VK_SUCCESS)
      return 0;

   /* upscaler_motion.vert and .frag: inv_resolution, translucent, origin, farthest */
   range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   range.offset = 0;
   range.size = 28;
   memset(&pl, 0, sizeof(pl));
   pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
   pl.pushConstantRangeCount = 1;
   pl.pPushConstantRanges = &range;
   if (F(CreatePipelineLayout)(r->device, &pl, NULL, &r->up_layout) != VK_SUCCESS)
      return 0;

   vs = make_module(r, upscaler_motion_vert, sizeof(upscaler_motion_vert) / sizeof(uint32_t));
   fs = make_module(r, upscaler_motion_frag, sizeof(upscaler_motion_frag) / sizeof(uint32_t));
   for (i = 0; i < 4 && vs != VK_NULL_HANDLE && fs != VK_NULL_HANDLE; i++)
   {
      static const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
      VkPipelineShaderStageCreateInfo stages[2];
      VkVertexInputBindingDescription vb;
      VkVertexInputAttributeDescription va[8];
      VkPipelineVertexInputStateCreateInfo vi;
      VkPipelineInputAssemblyStateCreateInfo ia;
      VkPipelineViewportStateCreateInfo vp;
      VkPipelineRasterizationStateCreateInfo rs;
      VkPipelineMultisampleStateCreateInfo ms;
      VkPipelineDepthStencilStateCreateInfo ds;
      VkPipelineColorBlendAttachmentState cba[2];
      VkPipelineColorBlendStateCreateInfo cb;
      VkPipelineDynamicStateCreateInfo dy;
      VkGraphicsPipelineCreateInfo info;
      unsigned k;

      memset(stages, 0, sizeof(stages));
      stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[0].pName = stages[1].pName = "main";
      stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      stages[0].module = vs;
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = fs;

      memset(&vb, 0, sizeof(vb));
      vb.stride = sizeof(rdp_upscaler_vertex_t);
      vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      memset(va, 0, sizeof(va));
      va[0].location = 0;
      va[0].format = VK_FORMAT_R32G32B32_SFLOAT;
      va[0].offset = offsetof(rdp_upscaler_vertex_t, x);
      va[1].location = 1;
      va[1].format = VK_FORMAT_R32G32_SFLOAT;
      va[1].offset = offsetof(rdp_upscaler_vertex_t, motion_x);
      for (k = 0; k < 6; k++)
      {
         va[2 + k].location = 2 + k;
         va[2 + k].format = VK_FORMAT_R32G32B32_SFLOAT;
         va[2 + k].offset = (uint32_t)(offsetof(rdp_upscaler_vertex_t, plane) + k * 3 * sizeof(float));
      }
      memset(&vi, 0, sizeof(vi));
      vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
      vi.vertexBindingDescriptionCount = 1;
      vi.pVertexBindingDescriptions = &vb;
      vi.vertexAttributeDescriptionCount = 8;
      vi.pVertexAttributeDescriptions = va;

      memset(&ia, 0, sizeof(ia));
      ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      memset(&vp, 0, sizeof(vp));
      vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      memset(&rs, 0, sizeof(rs));
      rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rs.lineWidth = 1.f;
      memset(&ms, 0, sizeof(ms));
      ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
      ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
      memset(&ds, 0, sizeof(ds));
      ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
      ds.depthTestEnable = (i & 1) ? VK_TRUE : VK_FALSE;
      ds.depthWriteEnable = (i & 2) ? VK_TRUE : VK_FALSE;
      /* (writing depth takes the test on: a write without it always passes) */
      if ((i & 2) && !(i & 1))
         ds.depthTestEnable = VK_TRUE;
      ds.depthCompareOp = (i & 1) ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_ALWAYS;
      memset(cba, 0, sizeof(cba));
      cba[0].colorWriteMask = 0xf;
      cba[1].colorWriteMask = 0xf;
      memset(&cb, 0, sizeof(cb));
      cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
      cb.attachmentCount = 2;
      cb.pAttachments = cba;
      memset(&dy, 0, sizeof(dy));
      dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
      dy.dynamicStateCount = 2;
      dy.pDynamicStates = dyn;

      memset(&info, 0, sizeof(info));
      info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
      info.stageCount = 2;
      info.pStages = stages;
      info.pVertexInputState = &vi;
      info.pInputAssemblyState = &ia;
      info.pViewportState = &vp;
      info.pRasterizationState = &rs;
      info.pMultisampleState = &ms;
      info.pDepthStencilState = &ds;
      info.pColorBlendState = &cb;
      info.pDynamicState = &dy;
      info.layout = r->up_layout;
      info.renderPass = r->up_rp;
      if (F(CreateGraphicsPipelines)(r->device, r->cache, 1, &info, NULL, &r->up_pipe[i]) != VK_SUCCESS)
         ok = 0;
   }
   if (vs == VK_NULL_HANDLE || fs == VK_NULL_HANDLE)
      ok = 0;
   if (vs != VK_NULL_HANDLE)
      F(DestroyShaderModule)(r->device, vs, NULL);
   if (fs != VK_NULL_HANDLE)
      F(DestroyShaderModule)(r->device, fs, NULL);
   r->up_ready = ok;
   return ok;
}

static void upscaler_images_free(vkr_renderer *r, vkr_frame *f, int now)
{
   unsigned i;
   if (f->up_fb != VK_NULL_HANDLE)
   {
      if (now)
         F(DestroyFramebuffer)(r->device, f->up_fb, NULL);
      else
         trash(r, G_FB, (uint64_t)(uintptr_t)f->up_fb, NULL);
   }
   f->up_fb = VK_NULL_HANDLE;
   for (i = 0; i < 3; i++)
   {
      if (now)
      {
         if (f->up_view[i] != VK_NULL_HANDLE)
            F(DestroyImageView)(r->device, f->up_view[i], NULL);
         if (f->up_image[i] != VK_NULL_HANDLE)
            F(DestroyImage)(r->device, f->up_image[i], NULL);
         if (f->up_mem[i] != VK_NULL_HANDLE)
            F(FreeMemory)(r->device, f->up_mem[i], NULL);
      }
      else
      {
         if (f->up_view[i] != VK_NULL_HANDLE)
            trash(r, G_VIEW, (uint64_t)(uintptr_t)f->up_view[i], NULL);
         if (f->up_image[i] != VK_NULL_HANDLE)
            trash(r, G_IMAGE, (uint64_t)(uintptr_t)f->up_image[i], NULL);
         if (f->up_mem[i] != VK_NULL_HANDLE)
            trash(r, G_MEMORY, (uint64_t)(uintptr_t)f->up_mem[i], NULL);
      }
      f->up_view[i] = VK_NULL_HANDLE;
      f->up_image[i] = VK_NULL_HANDLE;
      f->up_mem[i] = VK_NULL_HANDLE;
   }
   f->up_w = f->up_h = 0;
}

/* Of the window's size, made when it changes: never while it stands */
static int upscaler_images(vkr_renderer *r, vkr_frame *f)
{
   VkFormat formats[3];
   VkFramebufferCreateInfo fbi;
   unsigned i;

   if (f->up_fb != VK_NULL_HANDLE && f->up_w == f->win_w && f->up_h == f->win_h)
      return 1;
   upscaler_images_free(r, f, 0);
   formats[UP_MV] = VK_FORMAT_R16G16_SFLOAT;
   formats[UP_MASK] = VK_FORMAT_R8_UNORM;
   formats[UP_DEPTH] = r->up_depth_format;
   for (i = 0; i < 3; i++)
   {
      VkImageCreateInfo info;
      VkImageViewCreateInfo view;
      VkMemoryRequirements req;
      VkMemoryAllocateInfo ma;

      memset(&info, 0, sizeof(info));
      info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      info.imageType = VK_IMAGE_TYPE_2D;
      info.format = formats[i];
      info.extent.width = f->win_w;
      info.extent.height = f->win_h;
      info.extent.depth = 1;
      info.mipLevels = 1;
      info.arrayLayers = 1;
      info.samples = VK_SAMPLE_COUNT_1_BIT;
      info.tiling = VK_IMAGE_TILING_OPTIMAL;
      info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
         | (i == UP_DEPTH ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
      if (F(CreateImage)(r->device, &info, NULL, &f->up_image[i]) != VK_SUCCESS)
         goto fail;
      F(GetImageMemoryRequirements)(r->device, f->up_image[i], &req);
      memset(&ma, 0, sizeof(ma));
      ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      ma.allocationSize = req.size;
      ma.memoryTypeIndex = (uint32_t)find_memory_type(r, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (F(AllocateMemory)(r->device, &ma, NULL, &f->up_mem[i]) != VK_SUCCESS)
         goto fail;
      F(BindImageMemory)(r->device, f->up_image[i], f->up_mem[i], 0);
      memset(&view, 0, sizeof(view));
      view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      view.image = f->up_image[i];
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = formats[i];
      view.subresourceRange.aspectMask = i == UP_DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
      view.subresourceRange.levelCount = 1;
      view.subresourceRange.layerCount = 1;
      if (F(CreateImageView)(r->device, &view, NULL, &f->up_view[i]) != VK_SUCCESS)
         goto fail;
   }
   memset(&fbi, 0, sizeof(fbi));
   fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
   fbi.renderPass = r->up_rp;
   fbi.attachmentCount = 3;
   fbi.pAttachments = f->up_view;
   fbi.width = f->win_w;
   fbi.height = f->win_h;
   fbi.layers = 1;
   if (F(CreateFramebuffer)(r->device, &fbi, NULL, &f->up_fb) != VK_SUCCESS)
      goto fail;
   f->up_w = f->win_w;
   f->up_h = f->win_h;
   return 1;

fail:
   upscaler_images_free(r, f, 0);
   return 0;
}

/* The motion pass: the frame's triangles again, each writing how far it
 * moved since the frame before, whether it is translucent, and its depth */
static int upscaler_pass(vkr_renderer *r, vkr_frame *f, const vkr_upscaler_frame *u)
{
   VkRenderPassBeginInfo info;
   VkClearValue clear[3];
   VkViewport v;
   VkRect2D sc;
   float pc[7];
   unsigned i;
   int bound = -1;

   if (!r->up_ready || !upscaler_images(r, f))
      return 0;
   /* (more than the ring holds: a frame without inputs, shown as it is) */
   if ((VkDeviceSize)u->num_vertices * sizeof(rdp_upscaler_vertex_t) > RING_BYTES / 2)
      return 0;

   if (u->num_vertices)
   {
      VkDeviceSize offset;
      rdp_upscaler_vertex_t *dst = (rdp_upscaler_vertex_t*)ring_reserve(r,
            u->num_vertices * sizeof(rdp_upscaler_vertex_t), sizeof(float), &offset);
      /* written once, where the GPU reads them, moved to where the window shows them */
      for (i = 0; i < u->num_vertices; i++)
      {
         const rdp_upscaler_vertex_t *src = &u->vertices[i];
         dst[i].x = src->x * u->scale[0] + u->offset[0];
         dst[i].y = src->y * u->scale[1] + u->offset[1];
         dst[i].z = src->z;
         dst[i].motion_x = src->motion_x * u->scale[0];
         dst[i].motion_y = src->motion_y * u->scale[1];
         /* (its planes are over the framebuffer's pixels: the window's,
          * where it shows them one for one) */
         if (u->scale[0] == 1.f && u->scale[1] == 1.f)
            memcpy(dst[i].plane, src->plane, sizeof(dst[i].plane));
         else
            memset(dst[i].plane, 0, sizeof(dst[i].plane));
      }
      r->vb_valid = 0;
      { end_pass(r); }
      F(CmdBindVertexBuffers)(r->cmd, 0, 1, &f->ring, &offset);
   }
   { end_pass(r); }

   memset(clear, 0, sizeof(clear));
   clear[UP_DEPTH].depthStencil.depth = 1.f;
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   info.renderPass = r->up_rp;
   info.framebuffer = f->up_fb;
   info.renderArea.extent.width = f->up_w;
   info.renderArea.extent.height = f->up_h;
   info.clearValueCount = 3;
   info.pClearValues = clear;
   F(CmdBeginRenderPass)(r->cmd, &info, VK_SUBPASS_CONTENTS_INLINE);

   memset(&v, 0, sizeof(v));
   v.width = (float)f->up_w;
   v.height = (float)f->up_h;
   v.maxDepth = 1.f;
   memset(&sc, 0, sizeof(sc));
   sc.extent.width = f->up_w;
   sc.extent.height = f->up_h;
   F(CmdSetViewport)(r->cmd, 0, 1, &v);
   F(CmdSetScissor)(r->cmd, 0, 1, &sc);

   pc[0] = 1.f / (float)f->up_w;
   pc[1] = 1.f / (float)f->up_h;
   pc[2] = 0.f;
   pc[3] = 0.f;
   pc[4] = u->origin[0];
   pc[5] = u->origin[1];
   pc[6] = u->farthest;
   for (i = 0; i < u->num_draws; i++)
   {
      const rdp_upscaler_draw_t *d = &u->draws[i];
      int which = ((d->flags & RDP_UPSCALER_DEPTH_TEST) ? 1 : 0) | ((d->flags & RDP_UPSCALER_DEPTH_WRITE) ? 2 : 0);
      float translucent = (d->flags & RDP_UPSCALER_TRANSLUCENT) ? 1.f : 0.f;
      if (which != bound)
      {
         F(CmdBindPipeline)(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->up_pipe[which]);
         bound = which;
      }
      if (i == 0 || translucent != pc[2])
      {
         pc[2] = translucent;
         F(CmdPushConstants)(r->cmd, r->up_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
               0, 28, pc);
      }
      F(CmdDraw)(r->cmd, d->count, 1, d->first, 0);
   }
   F(CmdEndRenderPass)(r->cmd);

   /* this command buffer's state is the pass's now */
   r->dirty = D_ALL;
   r->bound_pipe = VK_NULL_HANDLE;
   r->bound_topo = -1;
   r->eds_sent[0] = r->eds_sent[1] = r->eds_sent[2] = r->eds_sent[3] = r->eds_sent[4] = -1;
   r->bound_set = VK_NULL_HANDLE;
   r->push_clip_sent = -1;
   r->push_jitter_sent = 0;
   r->vb_valid = r->ib_valid = 0;
   return 1;
}

static void upscaler_image(struct retro_hw_upscaler_image *out, const vkr_frame *f, unsigned i, VkFormat format)
{
   out->image = (uint64_t)(uintptr_t)f->up_image[i];
   out->view = (uint64_t)(uintptr_t)f->up_view[i];
   out->format = (unsigned)format;
   out->state = (unsigned)VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   out->width = f->up_w;
   out->height = f->up_h;
}


void vkr_window_discard(vkr_renderer *r)
{
   r->win_discard = 1;
}

void vkr_present_upscaled(vkr_renderer *r, const vkr_upscaler_frame *u)
{
   pv_zwischen(r);
   r->win_discard = 0;   /* only valid for this frame */
   vkr_frame *f;
   int inputs = 0;

   /* tools/ci: a client's open vertices are this frame's ring's: drawn
    * after the frame is gone, they would be read from the next one's */
   if (r->strict && r->open_frame)
      abort();

   frame_begin(r);
   f = r->f;
   window_image(r, f);
   { end_pass(r); }
   if (f->win_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
   {
      image_barrier(r, r->cmd, f->win_image, VK_IMAGE_ASPECT_COLOR_BIT, f->win_layout,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      f->win_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   }
   if (vs_an() && !(u && u->iface) && r->vs_gueltig && r->vs_slot != r->sync_index && r->vs_w == f->win_w &&
       r->vs_h == f->win_h) { /* hand over the previous image, which is already submitted. This frame stays
                                 open until vkr_present_nach. */
      memset(&r->present_image, 0, sizeof(r->present_image));
      r->present_image.image_view = r->vs_view;
      r->present_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      r->present_image.create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      r->present_image.create_info.image = r->vs_image;
      r->present_image.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      r->present_image.create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
      r->present_image.create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      r->present_image.create_info.subresourceRange.levelCount = 1;
      r->present_image.create_info.subresourceRange.layerCount = 1;
      r->vk->set_image(r->vk->handle, &r->present_image, 0, NULL, VK_QUEUE_FAMILY_IGNORED);
      r->presented_w = r->vs_w;
      r->presented_h = r->vs_h;
      r->vs_ungezeigt = 0;
      r->vs_offen = 1;
      return;
   }
   if (u && u->iface)
      inputs = upscaler_pass(r, f, u);
   submit(r);
   r->vs_gueltig = 1;
   r->vs_ungezeigt = 0;
   r->vs_slot = r->sync_index;
   r->vs_image = f->win_image;
   r->vs_view = f->win_view;
   r->vs_w = f->win_w; r->vs_h = f->win_h;

   if (inputs)
   {
      /* (valid until the frame is: the frontend reads it in video_refresh) */
      struct retro_hw_upscaler_inputs *in = &r->up_inputs;
      memset(in, 0, sizeof(*in));
      in->flags = u->reset ? RETRO_HW_UPSCALER_RESET : 0;
      upscaler_image(&in->motion_vectors, f, UP_MV, VK_FORMAT_R16G16_SFLOAT);
      upscaler_image(&in->depth, f, UP_DEPTH, r->up_depth_format);
      upscaler_image(&in->transparency_mask, f, UP_MASK, VK_FORMAT_R8_UNORM);
      in->jitter_x = u->jitter[0];
      in->jitter_y = u->jitter[1];
      in->mv_scale_x = 1.f;
      in->mv_scale_y = 1.f;
      in->pre_exposure = 1.f;
      in->exposure_scale = 1.f;
      u->iface->set_inputs(u->iface->handle, in);
   }

   memset(&r->present_image, 0, sizeof(r->present_image));
   r->present_image.image_view = f->win_view;
   r->present_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   r->present_image.create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   r->present_image.create_info.image = f->win_image;
   r->present_image.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
   r->present_image.create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
   r->present_image.create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   r->present_image.create_info.subresourceRange.levelCount = 1;
   r->present_image.create_info.subresourceRange.layerCount = 1;
   r->vk->set_image(r->vk->handle, &r->present_image, 0, NULL, VK_QUEUE_FAMILY_IGNORED);
   r->presented_w = f->win_w;
   r->presented_h = f->win_h;

   r->frame_open = 0;
   r->f = NULL;
}

/* submit what vkr_present_upscaled has left open, called after video_cb */
void vkr_present_nach(vkr_renderer *r)
{
   vkr_frame *f = r->f;
   if (!r->vs_offen || !f)
      return;
   r->vs_offen = 0;
   submit(r);
   r->vs_gueltig = 1;
   r->vs_ungezeigt = 1;
   r->vs_slot = r->sync_index;
   r->vs_image = f->win_image;
   r->vs_view = f->win_view;
   r->vs_w = f->win_w; r->vs_h = f->win_h;
   r->frame_open = 0;
   r->f = NULL;
}

/* Dupe (no new frame): if there is a submitted image that wasn't shown yet, hand over that one */
int vkr_present_dupe(vkr_renderer *r)
{
   if (!vs_an() || r->vs_offen || !r->vs_gueltig || !r->vs_ungezeigt)
      return 0;
   memset(&r->present_image, 0, sizeof(r->present_image));
   r->present_image.image_view = r->vs_view;
   r->present_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   r->present_image.create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   r->present_image.create_info.image = r->vs_image;
   r->present_image.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
   r->present_image.create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
   r->present_image.create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   r->present_image.create_info.subresourceRange.levelCount = 1;
   r->present_image.create_info.subresourceRange.layerCount = 1;
   r->vk->set_image(r->vk->handle, &r->present_image, 0, NULL, VK_QUEUE_FAMILY_IGNORED);
   r->presented_w = r->vs_w;
   r->presented_h = r->vs_h;
   r->vs_ungezeigt = 0;
   return 1;
}

void vkr_presented_size(const vkr_renderer *r, unsigned *w, unsigned *h)
{
   *w = r->presented_w;
   *h = r->presented_h;
}

void vkr_present(vkr_renderer *r)
{
   vkr_present_upscaled(r, NULL);
}

const vkr_caps *vkr_get_caps(const vkr_renderer *r) { return &r->caps; }

/* ---- the driver's pipeline cache, across sessions ---- */

/* Whether @blob, @size bytes, is a pipeline cache of this GPU and driver:
 * one of another, or a damaged one, is a miss. */
static int cache_fits(const vkr_renderer *r, const void *blob, size_t size)
{
   uint32_t h[4];
   if (!blob || size < 16 + VK_UUID_SIZE || size > 256u * 1024u * 1024u)
      return 0;
   memcpy(h, blob, sizeof(h));
   return h[0] >= 16 + VK_UUID_SIZE && h[0] <= size && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE
         && h[2] == r->props.vendorID && h[3] == r->props.deviceID
         && memcmp((const uint8_t*)blob + 16, r->props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

/* The pipeline cache as it is now, in a buffer taken here; NULL where
 * there is none. @changed set when it is not what the renderer was lent. */
static void *take_cache(vkr_renderer *r, size_t *size, int *changed)
{
   void *data;
   *size = 0;
   *changed = 0;
   if (r->cache == VK_NULL_HANDLE
         || F(GetPipelineCacheData)(r->device, r->cache, size, NULL) != VK_SUCCESS || !*size
         || !(data = malloc(*size)))
      return NULL;
   if (F(GetPipelineCacheData)(r->device, r->cache, size, data) != VK_SUCCESS)
   {
      free(data);
      *size = 0;
      return NULL;
   }
   *changed = *size != r->cache_size || xxh3_64(data, *size, 0) != r->cache_hash;
   return data;
}

/* ---- creation ---- */
static int create_frame(vkr_renderer *r, vkr_frame *f)
{
   VkCommandPoolCreateInfo cpi;
   VkCommandBufferAllocateInfo cai;
   VkBufferCreateInfo bi;
   VkMemoryRequirements req;
   VkMemoryAllocateInfo ma;
   VkDescriptorPoolCreateInfo dpi;
   VkDescriptorPoolSize sizes[3];
   int type;

   memset(&cpi, 0, sizeof(cpi));
   cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
   cpi.queueFamilyIndex = r->vk->queue_index;
   if (F(CreateCommandPool)(r->device, &cpi, NULL, &f->pool) != VK_SUCCESS)
      return 0;
   memset(&cai, 0, sizeof(cai));
   cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
   cai.commandPool = f->pool;
   cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   cai.commandBufferCount = MAX_SUBMITS;
   if (F(AllocateCommandBuffers)(r->device, &cai, f->cmd) != VK_SUCCESS
         || F(AllocateCommandBuffers)(r->device, &cai, f->xfer) != VK_SUCCESS)
      return 0;

   memset(&bi, 0, sizeof(bi));
   bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   bi.size = RING_BYTES;
   bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
      | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   if (F(CreateBuffer)(r->device, &bi, NULL, &f->ring) != VK_SUCCESS)
      return 0;
   F(GetBufferMemoryRequirements)(r->device, f->ring, &req);
   type = find_memory_type(r, req.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (type < 0)
      return 0;
   memset(&ma, 0, sizeof(ma));
   ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   ma.allocationSize = req.size;
   ma.memoryTypeIndex = (uint32_t)type;
   if (F(AllocateMemory)(r->device, &ma, NULL, &f->ring_mem) != VK_SUCCESS)
      return 0;
   F(BindBufferMemory)(r->device, f->ring, f->ring_mem, 0);
   if (F(MapMemory)(r->device, f->ring_mem, 0, VK_WHOLE_SIZE, 0, (void**)&f->ring_map) != VK_SUCCESS)
      return 0;

   memset(&dpi, 0, sizeof(dpi));
   sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   sizes[0].descriptorCount = MAX_DESC_SETS;
   sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   sizes[1].descriptorCount = MAX_DESC_SETS * 8;
   sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
   sizes[2].descriptorCount = MAX_DESC_SETS * 2;
   dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   dpi.maxSets = MAX_DESC_SETS;
   dpi.poolSizeCount = r->cfg.n64_depth_compare ? 3 : 2;
   dpi.pPoolSizes = sizes;
   if (F(CreateDescriptorPool)(r->device, &dpi, NULL, &f->dpool) != VK_SUCCESS)
      return 0;
   return 1;
}

static int create_layouts(vkr_renderer *r)
{
   VkDescriptorSetLayoutBinding b[VKR_BIND_COUNT];
   VkDescriptorSetLayoutCreateInfo dsl;
   VkPipelineLayoutCreateInfo pl;
   VkPushConstantRange range;
   unsigned u, n = 0;

   memset(b, 0, sizeof(b));
   b[n].binding = VKR_BIND_VALUES;
   b[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   b[n].descriptorCount = 1;
   b[n].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   n++;
   for (u = VKR_BIND_TEX0; u < VKR_BIND_COUNT; u++)
   {
      int storage = u == VKR_BIND_DEPTH_Z || u == VKR_BIND_DEPTH_DZ;
      if (storage && !r->cfg.n64_depth_compare)
         continue;
      if ((u == VKR_BIND_MS0 || u == VKR_BIND_MS1) && r->cfg.msaa == 0)
         continue;
      b[n].binding = u;
      b[n].descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      b[n].descriptorCount = 1;
      b[n].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      n++;
   }
   memset(&dsl, 0, sizeof(dsl));
   dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
   dsl.bindingCount = n;
   dsl.pBindings = b;
   if (F(CreateDescriptorSetLayout)(r->device, &dsl, NULL, &r->set_layout) != VK_SUCCESS)
      return 0;

   range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   range.offset = 0;
   range.size = sizeof(vkr_push);
   memset(&pl, 0, sizeof(pl));
   pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
   pl.setLayoutCount = 1;
   pl.pSetLayouts = &r->set_layout;
   pl.pushConstantRangeCount = 1;
   pl.pPushConstantRanges = &range;
   return F(CreatePipelineLayout)(r->device, &pl, NULL, &r->layout) == VK_SUCCESS;
}

static int create_shaders(vkr_renderer *r)
{
   spv_module *m = &r->worker_spv;
   vkr_combiner_desc none;
   const uint32_t *w;
   unsigned count = 0;
   int k;

   for (k = 0; k < VKR_VS_COUNT; k++)
   {
      w = vkr_write_vertex(m, &r->cfg, k, &count);
      if (!w || (r->vs[k] = make_module(r, w, count)) == VK_NULL_HANDLE)
         return 0;
   }
   for (k = 0; k < VKR_FS_COUNT; k++)
   {
      w = vkr_write_special(m, &r->cfg, k, &count);
      if (!w || (r->special_fs[k] = make_module(r, w, count)) == VK_NULL_HANDLE)
         return 0;
   }
   memset(&none, 0, sizeof(none));
   {  /* generic replacement, for triangles without and for rectangles with the prim varying */
      vkr_shader_config c0 = r->cfg;
      c0.rect_prim = 0;
      w = vkr_write_combiner(m, &c0, &none, 1, &count);
      if (!w || (r->generic_fs = make_module(r, w, count)) == VK_NULL_HANDLE)
         return 0;
      if (!r->cfg.rect_prim) { r->generic_fs_rect = r->generic_fs; return 1; }
      c0.rect_prim = 1;
      w = vkr_write_combiner(m, &c0, &none, 1, &count);
      return w && (r->generic_fs_rect = make_module(r, w, count)) != VK_NULL_HANDLE;
   }
}

static void load_functions(vkr_renderer *r)
{
   PFN_vkGetDeviceProcAddr get = r->vk->get_device_proc_addr;
#define X(N) r->fn.N = (PFN_vk##N)get(r->device, "vk" #N);
   VKR_DEVICE_FUNCS(X)
   VKR_EDS_FUNCS(X)
#undef X
   r->CreateRenderPass2 = gliden64_vulkan_has_depth_resolve()
      ? (PFN_vkCreateRenderPass2KHR)get(r->device, "vkCreateRenderPass2KHR") : NULL;
}

/* A pass with no draws whose end resolves the MSAA depth attachment into the
 * single sampled one, as GL's depth blit from a multisampled framebuffer */
static void create_depth_resolve_pass(vkr_renderer *r)
{
   VkAttachmentDescription2 att[2];
   VkAttachmentReference2 ms, single;
   VkSubpassDescriptionDepthStencilResolve dsr;
   VkSubpassDescription2 sub;
   VkSubpassDependency2 dep[2];
   VkRenderPassCreateInfo2 info;
   unsigned k;

   r->depth_resolve_rp = VK_NULL_HANDLE;
   if (!r->cfg.msaa || !r->CreateRenderPass2)
      return;
   memset(att, 0, sizeof(att));
   for (k = 0; k < 2; k++)
   {
      att[k].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
      att[k].format = r->depth_format;
      att[k].samples = k ? VK_SAMPLE_COUNT_1_BIT : (VkSampleCountFlagBits)r->cfg.msaa;
      att[k].loadOp = k ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
      att[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att[k].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[k].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[k].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      att[k].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   }
   memset(&ms, 0, sizeof(ms));
   ms.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
   ms.attachment = 0;
   ms.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   ms.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   single = ms;
   single.attachment = 1;
   memset(&dsr, 0, sizeof(dsr));
   dsr.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
   dsr.depthResolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
   dsr.stencilResolveMode = VK_RESOLVE_MODE_NONE;
   dsr.pDepthStencilResolveAttachment = &single;
   memset(&sub, 0, sizeof(sub));
   sub.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
   sub.pNext = &dsr;
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.pDepthStencilAttachment = &ms;
   /* the resolve writes in the colour output stage */
   memset(dep, 0, sizeof(dep));
   dep[0].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
   dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
   dep[0].dstSubpass = 0;
   dep[0].srcStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
      | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
   dep[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
   dep[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
      | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   dep[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
      | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
   dep[1].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
   dep[1].srcSubpass = 0;
   dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
   dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   dep[1].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
      | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
   dep[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
      | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
   info.attachmentCount = 2;
   info.pAttachments = att;
   info.subpassCount = 1;
   info.pSubpasses = &sub;
   info.dependencyCount = 2;
   info.pDependencies = dep;
   if (r->CreateRenderPass2(r->device, &info, NULL, &r->depth_resolve_rp) != VK_SUCCESS)
      r->depth_resolve_rp = VK_NULL_HANDLE;
}

/* Resolves the multisampled depth of the read framebuffer into the draw one's */
static int resolve_depth(vkr_renderer *r, unsigned read, unsigned draw, vkr_image *src, vkr_image *dst)
{
   vkr_fbo *o = &r->fbos[read];
   VkRenderPassBeginInfo info;

   if (r->depth_resolve_rp == VK_NULL_HANDLE || src->w != dst->w || src->h != dst->h)
      return 0;
   if (o->resolve_fb != VK_NULL_HANDLE && o->resolve_dst != r->fbos[draw].depth)
   {
      trash(r, G_FB, (uint64_t)(uintptr_t)o->resolve_fb, NULL);
      o->resolve_fb = VK_NULL_HANDLE;
   }
   if (o->resolve_fb == VK_NULL_HANDLE)
   {
      VkFramebufferCreateInfo fbi;
      VkImageView views[2];
      views[0] = src->view;
      views[1] = dst->view;
      memset(&fbi, 0, sizeof(fbi));
      fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fbi.renderPass = r->depth_resolve_rp;
      fbi.attachmentCount = 2;
      fbi.pAttachments = views;
      fbi.width = src->w;
      fbi.height = src->h;
      fbi.layers = 1;
      if (F(CreateFramebuffer)(r->device, &fbi, NULL, &o->resolve_fb) != VK_SUCCESS)
      {
         o->resolve_fb = VK_NULL_HANDLE;
         return 0;
      }
      o->resolve_dst = r->fbos[draw].depth;
      dst->attached = 1;
   }
   /* do the pending clear before the MSAA resolve */
   if (r->tief_offen && src == &r->images[r->tief_offen]) tief_transfer_loeschen(r, src);
   if (r->tief_offen && dst == &r->images[r->tief_offen])
      r->tief_offen = 0; /* the target is overwritten completely */
   ensure_layout(r, src, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
   ensure_layout(r, dst, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
   src->used_serial = r->serial;
   dst->used_serial = r->serial;
   memset(&info, 0, sizeof(info));
   info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   info.renderPass = r->depth_resolve_rp;
   info.framebuffer = o->resolve_fb;
   info.renderArea.extent.width = src->w;
   info.renderArea.extent.height = src->h;
   F(CmdBeginRenderPass)(r->cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
   F(CmdEndRenderPass)(r->cmd);
   return 1;
}

/* Queues one pipeline; at load, and only here, waits for room. */
static void prewarm_one(vkr_renderer *r, uint32_t prog, VkShaderModule vs, VkShaderModule fs, uint64_t key)
{
   pipe_entry *e = pipe_lookup(r, prog, key);
   if (!e || retro_atomic_load_acquire_int(&e->status) != PS_EMPTY)
      return;
   while (!pipe_queue(r, e, NULL, vs, fs, key))
      rdp_worker_wait(r->worker, jobs_done, r);
}

/* Every generic and special pipeline the renderer can ask for, before the
 * first frame, so no draw ever compiles or waits. The pairs are all the ones
 * _setBlendMode and _legacySetBlendMode can set. */
static void prewarm(vkr_renderer *r)
{
   static const unsigned char pairs[20][2] = {
      { VKR_BLEND_ONE, VKR_BLEND_ZERO },
      { VKR_BLEND_ONE, VKR_BLEND_ONE },
      { VKR_BLEND_ONE, VKR_BLEND_SRC_ALPHA },
      { VKR_BLEND_ONE, VKR_BLEND_INV_SRC_ALPHA },
      { VKR_BLEND_ONE, VKR_BLEND_DST_ALPHA },
      { VKR_BLEND_ONE, VKR_BLEND_CONST_ALPHA },
      { VKR_BLEND_ONE, VKR_BLEND_INV_CONST_ALPHA },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_ZERO },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_ONE },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_SRC_ALPHA },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_INV_SRC_ALPHA },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_DST_ALPHA },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_CONST_ALPHA },
      { VKR_BLEND_DST_ALPHA, VKR_BLEND_INV_CONST_ALPHA },
      { VKR_BLEND_ZERO, VKR_BLEND_ONE },
      { VKR_BLEND_ZERO, VKR_BLEND_INV_SRC_ALPHA },
      { VKR_BLEND_SRC_ALPHA, VKR_BLEND_INV_SRC_ALPHA },
      { VKR_BLEND_SRC_ALPHA, VKR_BLEND_ONE },
      { VKR_BLEND_SRC_ALPHA, VKR_BLEND_DST_ALPHA },
      { VKR_BLEND_INV_SRC_ALPHA, VKR_BLEND_SRC_ALPHA }
   };
   /* the fs of every special, and the vs each goes with */
   static const unsigned char specials[VKR_FS_COUNT][2] = {
      { VKR_VS_SPECIAL, VKR_FS_SHADOW_MAP },
      { VKR_VS_SPECIAL, VKR_FS_TEXRECT_DRAW },
      { VKR_VS_SPECIAL, VKR_FS_TEXRECT_CLEAR },
      { VKR_VS_SPECIAL, VKR_FS_TEXRECT_COPY },
      { VKR_VS_SPECIAL, VKR_FS_GAMMA },
      { VKR_VS_FXAA, VKR_FS_FXAA }
   };
   int rps[6];
   unsigned n_rps = 0, n_full, p, clampf, shape, k, i;
   int depth;

   rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, 1);
   rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, r->depth_format, 1);
   if (r->cfg.msaa)
   {
      rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, r->depth_format, (uint32_t)r->cfg.msaa);
      rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, (uint32_t)r->cfg.msaa);
   }
   n_full = n_rps;
   /* the monochrome targets: every render pass exists before the first draw */
   rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8_UNORM, VK_FORMAT_UNDEFINED, 1);
   rps[n_rps++] = get_render_pass(r, VK_FORMAT_R8_UNORM, r->depth_format, 1);

   for (k = 0; k < n_rps; k++)
   {
      if (rps[k] < 0)
         continue;
      /* each state of its own would be a lot of pipelines for targets this rare */
      if (k >= n_full && !r->eds3)
         continue;
      r->st.rp = (unsigned)rps[k];
      for (depth = 0; depth < (r->eds ? 1 : 2); depth++)
      for (p = 0; p <= 20; p++)
      for (clampf = 0; clampf < (gliden64_vulkan_has_depth_clamp() ? 2u : 1u); clampf++)
      for (shape = 0; shape < 3; shape++) /* triangles, rects, lines */
      {
         r->enable[VKR_CAP_BLEND] = p != 0;
         if (p)
         {
            r->st.src = r->st.src_a = pairs[p - 1][0];
            r->st.dst = r->st.dst_a = pairs[p - 1][1];
         }
         r->depth_clamp = (int)clampf;
         r->enable[VKR_CAP_DEPTH_TEST] = depth;
         prewarm_one(r, 0, r->vs[shape == 1 ? VKR_VS_RECT : VKR_VS_TRIANGLE],
                     shape == 1 ? r->generic_fs_rect : r->generic_fs,
                     state_key(r, shape == 1, shape == 2, 0));
         if (shape == 2)
            continue;
         for (i = 0; i < VKR_FS_COUNT; i++)
            /* only the shadow map is drawn blended: the rest turn it off */
            if (p == 0 || specials[i][1] == VKR_FS_SHADOW_MAP)
               prewarm_one(r, special_id(specials[i][0], specials[i][1]), r->vs[specials[i][0]],
                     r->special_fs[specials[i][1]], state_key(r, shape == 1, 0, 0));
      }
   }
   r->enable[VKR_CAP_BLEND] = 0;
   r->enable[VKR_CAP_DEPTH_TEST] = 0;
   r->depth_clamp = 0;
   r->st.src = r->st.dst = r->st.src_a = r->st.dst_a = 0;
   rdp_worker_wait(r->worker, jobs_done, r);
   r->prewarmed = 1;
}

static unsigned make_dummy(vkr_renderer *r, int fmt, unsigned samples)
{
   unsigned h = vkr_texture_new(r);
   s_fl_dummy = 1;   /* dummy images are never fresh */
   vkr_texture_init(r, h, fmt, samples, 1, 1, 0, 1, NULL, 0);
   s_fl_dummy = 0;
   return h;
}

vkr_renderer *vkr_create_lent(const struct retro_hw_render_interface_vulkan *vk, const vkr_shader_config *cfg,
      const void *cache, size_t cache_size)
{
   vkr_renderer *r = (vkr_renderer*)calloc(1, sizeof(*r));
   PFN_vkGetPhysicalDeviceProperties get_props;
   PFN_vkGetPhysicalDeviceMemoryProperties get_mem;
   PFN_vkGetPhysicalDeviceFormatProperties get_format;
   PFN_vkGetPhysicalDeviceFeatures get_features;
   VkPhysicalDeviceFeatures feats;
   VkFormatProperties fp;
   VkFenceCreateInfo fi;
   VkPipelineCacheCreateInfo pc;
   VkSamplerCreateInfo sci;
   unsigned i;

   if (!r)
      return NULL;
   r->fdvar = -1;   /* read with the first draw, cfg is final then */
   r->blendbillig = -1;
   r->killvar = -1;
   r->punktprobe = -1;
   r->ringfix = -1;
   r->passbar = -1;
   ringfix_lesen(r);
   r->vk = vk;
   r->device = vk->device;
   r->cfg = *cfg;
   {  /* rectangle programs with prim as a varying */
      extern int pow2_rectprim;
      r->cfg.rect_prim = 1;
      pow2_rectprim = r->cfg.rect_prim;
   }
   load_functions(r);
   get_props = (PFN_vkGetPhysicalDeviceProperties)vk->get_instance_proc_addr(vk->instance,
                                                                             "vkGetPhysicalDeviceProperties");
   get_mem = (PFN_vkGetPhysicalDeviceMemoryProperties)vk->get_instance_proc_addr(
       vk->instance, "vkGetPhysicalDeviceMemoryProperties");
   get_format = (PFN_vkGetPhysicalDeviceFormatProperties)vk->get_instance_proc_addr(
       vk->instance, "vkGetPhysicalDeviceFormatProperties");
   get_features = (PFN_vkGetPhysicalDeviceFeatures)vk->get_instance_proc_addr(vk->instance,
                                                                              "vkGetPhysicalDeviceFeatures");
   get_props(vk->gpu, &r->props);
   get_mem(vk->gpu, &r->mem);
   get_features(vk->gpu, &feats);

   r->eds = r->fn.CmdSetCullModeEXT != NULL && r->fn.CmdSetDepthCompareOpEXT != NULL;
   /* for tools/ci: every combiner through the generic shader */
   r->force_generic = getenv("GLIDEN64_VULKAN") != NULL && strcmp(getenv("GLIDEN64_VULKAN"), "generic") == 0;
   r->strict = getenv("GLIDEN64_VULKAN_STRICT") != NULL;
   r->wait_client = getenv("PARALLEL_RDP_TEST_WAIT_PIPELINES") != NULL;
   r->strict_own = r->strict && strcmp(getenv("GLIDEN64_VULKAN_STRICT"), "own") == 0;
   /* tools/ci: GPUs without it take the other path, and it stays tested */
   r->eds3 = r->eds && r->fn.CmdSetColorBlendEnableEXT != NULL && gliden64_vulkan_has_dynamic_blend()
         && getenv("GLIDEN64_VULKAN_NO_EDS3") == NULL;
   get_format(vk->gpu, VK_FORMAT_D32_SFLOAT, &fp);
   r->depth_format = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
      ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_X8_D24_UNORM_PACK32;

   r->caps.max_texture_size = (int)r->props.limits.maxImageDimension2D;
   r->caps.max_anisotropy = feats.samplerAnisotropy ? r->props.limits.maxSamplerAnisotropy : 1.f;
   {
      /* the highest level below 16 every attachment kind supports */
      VkSampleCountFlags have = r->props.limits.framebufferColorSampleCounts
         & r->props.limits.framebufferDepthSampleCounts
         & r->props.limits.sampledImageColorSampleCounts;
      unsigned count;
      r->caps.max_samples = 1;
      for (count = 16; count > 1; count >>= 1)
         if (have & count)
         {
            r->caps.max_samples = (int)count;
            break;
         }
      /* a level the device lacks: the nearest one above, or the highest */
      if (r->cfg.msaa > 0 && !(have & (unsigned)r->cfg.msaa))
      {
         unsigned want = 2;
         while (want < 16 && (!(have & want) || want < (unsigned)r->cfg.msaa))
            want <<= 1;
         r->cfg.msaa = (have & want) ? (int)want : r->caps.max_samples;
         if (r->cfg.msaa <= 1)
            r->cfg.msaa = 0;
      }
   }
   r->caps.max_line_width = feats.wideLines ? r->props.limits.lineWidthRange[1] : 1.f;
   r->caps.storage_images = feats.fragmentStoresAndAtomics != 0;

   if (cfg->n64_depth_compare && !r->caps.storage_images)
      r->cfg.n64_depth_compare = 0;

   r->images = (vkr_image*)calloc(MAX_IMAGES, sizeof(vkr_image));
   r->image_free = (uint32_t*)malloc(MAX_IMAGES * sizeof(uint32_t));
   r->fbos = (vkr_fbo*)calloc(MAX_FBOS, sizeof(vkr_fbo));
   r->fbo_free = (uint32_t*)malloc(MAX_FBOS * sizeof(uint32_t));
   r->pipes = (pipe_entry*)calloc(MAX_PIPELINES, sizeof(pipe_entry));
   r->desc_cache = (desc_entry*)calloc(DESC_CACHE, sizeof(desc_entry));
   r->jobs = (pipe_job*)calloc(MAX_JOBS, sizeof(pipe_job));
   r->programs = (vkr_program*)calloc(MAX_PROGRAMS, sizeof(vkr_program));
   if (!r->images || !r->image_free || !r->fbos || !r->fbo_free || !r->pipes || !r->desc_cache || !r->jobs ||
       !r->programs)
      goto fail;
   for (i = MAX_IMAGES - 1; i > 0; i--)
      r->image_free[r->n_image_free++] = i;
   for (i = MAX_FBOS - 1; i > 0; i--)
      r->fbo_free[r->n_fbo_free++] = i;
   for (i = 0; i < MAX_PIPELINES; i++)
      retro_atomic_int_init(&r->pipes[i].status, PS_EMPTY);

   mpsc_stack_init(&r->job_free_returned);
   retro_atomic_int_init(&r->job_count, 0);
   for (i = 0; i < MAX_JOBS; i++)
   {
      r->jobs[i].node.next = r->job_free;
      r->job_free = &r->jobs[i].node;
   }

   if (!spv_init(&r->worker_spv))
      goto fail;

   /* get_sync_index_mask is a bit mask, so mask + 1 would give 8 slots instead of 3 and waste 50
    * MB */
   {
      uint32_t m = vk->get_sync_index_mask(vk->handle);
      r->n_frames = m ? 32u - (unsigned)__builtin_clz(m) : 1u;
   }
   if (r->n_frames > MAX_FRAMES)
      r->n_frames = MAX_FRAMES;
   /* GL's defaults, which GLideN64 relies on until it sets its own */
   r->enable[VKR_CAP_SCISSOR] = 0;
   r->scissor.extent.width = 32767;
   r->scissor.extent.height = 32767;
   r->viewport.width = 1.f;
   r->viewport.height = 1.f;
   r->viewport.maxDepth = 1.f;
   r->depth_write_on = 1;
   r->line_width = 1.f;
   r->serial = 0;

   memset(&fi, 0, sizeof(fi));
   fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
   for (i = 0; i < MAX_SUBMITS; i++)
      if (F(CreateFence)(r->device, &fi, NULL, &r->fences[i]) != VK_SUCCESS)
         goto fail;

   memset(&pc, 0, sizeof(pc));
   pc.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
   /* the driver takes its own copy of what it is lent */
   if (cache_fits(r, cache, cache_size))
   {
      pc.initialDataSize = cache_size;
      pc.pInitialData = cache;
      r->cache_size = cache_size;
      r->cache_hash = xxh3_64(cache, cache_size, 0);
   }
   F(CreatePipelineCache)(r->device, &pc, NULL, &r->cache);

   memset(&sci, 0, sizeof(sci));
   sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
   sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   sci.maxLod = 0.f;
   if (F(CreateSampler)(r->device, &sci, NULL, &r->samplers[0].s) != VK_SUCCESS)
      goto fail;
   r->samplers[0].key = 0xffffffffu;
   r->n_samplers = 1;

   if (!create_layouts(r) || !create_shaders(r))
      goto fail;
   for (i = 0; i < r->n_frames; i++)
      if (!create_frame(r, &r->frames[i]))
         goto fail;

   r->dummy_color = make_dummy(r, VKR_FMT_RGBA8, 1);
   r->dummy_uint = make_dummy(r, VKR_FMT_R32UI, 1);
   r->dummy_depth = make_dummy(r, VKR_FMT_R32F, 1);
   r->dummy_storage = make_dummy(r, VKR_FMT_R32F, 1);
   r->dummy_ms = r->cfg.msaa ? make_dummy(r, VKR_FMT_RGBA8, (unsigned)r->cfg.msaa) : 0;
   /* storage images live in GENERAL */
   if (r->cfg.n64_depth_compare)
   {
      vkr_image *d = &r->images[r->dummy_storage];
      image_barrier(r, r->xfer, d->image, VK_IMAGE_ASPECT_COLOR_BIT, d->layout, VK_IMAGE_LAYOUT_GENERAL);
      d->layout = VK_IMAGE_LAYOUT_GENERAL;
   }

   r->worker = rdp_worker_new(NULL, pipeline_work, r);
   if (!r->worker)
      goto fail;
   create_depth_resolve_pass(r);
   {  /* low on RAM, build the pipelines when they are needed */
      const char *pw = getenv("GLIDEN64_VULKAN_PREWARM");
      long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
      int klein = pages > 0 && psz > 0 && (double)pages * (double)psz < 2.0 * 1024.0 * 1024.0 * 1024.0;
      int an = pw && *pw ? atoi(pw) != 0 : !klein;
      if (an)
         prewarm(r);
   }
   return r;

fail:
   vkr_destroy(r);
   return NULL;
}

/* stop admitting, join, drain, then destroy, the pipeline cache handed
 * back when @cache, or saved at its path */
static void destroy(vkr_renderer *r, void **cache, size_t *size, int *changed)
{
   unsigned i;

   if (!r)
      return;
   if (r->worker)
      rdp_worker_free(r->worker);
   if (r->device)
   {
      F(DeviceWaitIdle)(r->device);
      if (cache)
         *cache = take_cache(r, size, changed);
   }

   for (i = 0; i < r->n_frames; i++)
   {
      vkr_frame *f = &r->frames[i];
      unsigned g;
      for (g = 0; g < f->n_garbage; g++)
         retire(r, f, g);
      f->n_garbage = 0;
      if (f->win_fb != VK_NULL_HANDLE)
         F(DestroyFramebuffer)(r->device, f->win_fb, NULL);
      if (f->win_view != VK_NULL_HANDLE)
         F(DestroyImageView)(r->device, f->win_view, NULL);
      if (f->win_image != VK_NULL_HANDLE)
         F(DestroyImage)(r->device, f->win_image, NULL);
      if (f->win_mem != VK_NULL_HANDLE)
         F(FreeMemory)(r->device, f->win_mem, NULL);
      upscaler_images_free(r, f, 1);
      if (f->dpool != VK_NULL_HANDLE)
         F(DestroyDescriptorPool)(r->device, f->dpool, NULL);
      if (f->pool != VK_NULL_HANDLE)
         F(DestroyCommandPool)(r->device, f->pool, NULL);
      if (f->ring != VK_NULL_HANDLE)
         F(DestroyBuffer)(r->device, f->ring, NULL);
      if (f->ring_mem != VK_NULL_HANDLE)
         F(FreeMemory)(r->device, f->ring_mem, NULL);
   }

   if (r->images)
      for (i = 1; i < MAX_IMAGES; i++)
         if (r->images[i].live)
         {
            if (r->images[i].view != VK_NULL_HANDLE)
               F(DestroyImageView)(r->device, r->images[i].view, NULL);
            if (r->images[i].image != VK_NULL_HANDLE)
               F(DestroyImage)(r->device, r->images[i].image, NULL);
         }
   if (r->fbos)
      for (i = 1; i < MAX_FBOS; i++)
      {
         if (r->fbos[i].live && r->fbos[i].fb != VK_NULL_HANDLE)
            F(DestroyFramebuffer)(r->device, r->fbos[i].fb, NULL);
         if (r->fbos[i].live && r->fbos[i].resolve_fb != VK_NULL_HANDLE)
            F(DestroyFramebuffer)(r->device, r->fbos[i].resolve_fb, NULL);
      }
   if (r->pipes)
      for (i = 0; i < MAX_PIPELINES; i++)
         if (r->pipes[i].pipeline != VK_NULL_HANDLE)
            F(DestroyPipeline)(r->device, r->pipes[i].pipeline, NULL);
   if (r->depth_resolve_rp != VK_NULL_HANDLE)
      F(DestroyRenderPass)(r->device, r->depth_resolve_rp, NULL);
   for (i = 0; i < 4; i++)
      if (r->up_pipe[i] != VK_NULL_HANDLE)
         F(DestroyPipeline)(r->device, r->up_pipe[i], NULL);
   if (r->up_layout != VK_NULL_HANDLE)
      F(DestroyPipelineLayout)(r->device, r->up_layout, NULL);
   if (r->up_rp != VK_NULL_HANDLE)
      F(DestroyRenderPass)(r->device, r->up_rp, NULL);
   if (r->win_rp_discard != VK_NULL_HANDLE) {
      F(DestroyRenderPass)(r->device, r->win_rp_discard, NULL);
      r->win_rp_discard = VK_NULL_HANDLE;
   }
   for (i = 0; i < r->n_rps; i++)
   {
      F(DestroyRenderPass)(r->device, r->rps[i].rp, NULL);
      if (r->rps[i].rp_ro != VK_NULL_HANDLE)
         F(DestroyRenderPass)(r->device, r->rps[i].rp_ro, NULL);
      if (r->rps[i].rp_tc != VK_NULL_HANDLE)
         F(DestroyRenderPass)(r->device, r->rps[i].rp_tc, NULL);
      if (r->rps[i].rp_fc != VK_NULL_HANDLE)
         F(DestroyRenderPass)(r->device, r->rps[i].rp_fc, NULL);
   }
   for (i = 0; i < r->n_samplers; i++)
      F(DestroySampler)(r->device, r->samplers[i].s, NULL);
   for (i = 0; i < VKR_VS_COUNT; i++)
      if (r->vs[i] != VK_NULL_HANDLE)
         F(DestroyShaderModule)(r->device, r->vs[i], NULL);
   for (i = 0; i < VKR_FS_COUNT; i++)
      if (r->special_fs[i] != VK_NULL_HANDLE)
         F(DestroyShaderModule)(r->device, r->special_fs[i], NULL);
   if (r->generic_fs_rect != VK_NULL_HANDLE && r->generic_fs_rect != r->generic_fs)
      F(DestroyShaderModule)(r->device, r->generic_fs_rect, NULL);
   if (r->generic_fs != VK_NULL_HANDLE)
      F(DestroyShaderModule)(r->device, r->generic_fs, NULL);
   if (r->layout != VK_NULL_HANDLE)
      F(DestroyPipelineLayout)(r->device, r->layout, NULL);
   if (r->set_layout != VK_NULL_HANDLE)
      F(DestroyDescriptorSetLayout)(r->device, r->set_layout, NULL);
   if (r->cache != VK_NULL_HANDLE)
      F(DestroyPipelineCache)(r->device, r->cache, NULL);
   for (i = 0; i < MAX_SUBMITS; i++)
      if (r->fences[i] != VK_NULL_HANDLE)
         F(DestroyFence)(r->device, r->fences[i], NULL);
   for (i = 0; i < r->n_blocks; i++)
   {
      F(FreeMemory)(r->device, r->blocks[i].mem, NULL);
      free(r->blocks[i].free_spans);
   }
   spv_free(&r->worker_spv);
   free(r->images);
   free(r->image_free);
   free(r->fbos);
   free(r->fbo_free);
   free(r->pipes);
   free(r->desc_cache);
   free(r->jobs);
   free(r->programs);
   free(r);
}

void vkr_destroy(vkr_renderer *r)
{
   pv_sichern(r); pow2_pv_r = NULL;
   destroy(r, NULL, NULL, NULL);
}

void *vkr_destroy_taking_cache(vkr_renderer *r, size_t *size, int *changed)
{
   void *cache = NULL;
   *size = 0;
   *changed = 0;
   pv_sichern(r); pow2_pv_r = NULL;
   destroy(r, &cache, size, changed);
   return cache;
}


/* Ring space for the main thread. It uses [0, RING/2) itself (vertices, indices, uniforms,
 * textures) and only sends offsets, the worker uses the other half. Only called by the wrappers in
 * vk_faden.c. */
void vkr_vf_set_modus(vkr_renderer *r, int an) { r->vf_modus = an; }
unsigned long vkr_vf_ring_bytes(vkr_renderer *r) { (void)r; return (unsigned long)RING_BYTES; }
unsigned long vkr_vf_ubo_align(vkr_renderer *r)
{
   return (unsigned long)r->props.limits.minUniformBufferOffsetAlignment;
}
void *vkr_vf_frame_begin(vkr_renderer *r)
{
   frame_begin(r);
   if (r->f->ring_at < RING_BYTES / 2)
      r->f->ring_at = RING_BYTES / 2;
   return r->f->ring_map;
}
void vkr_vf_umlauf(vkr_renderer *r)
{
   vkr_frame *f;
   frame_begin(r);
   f = r->f;
   flush(r);
   wait_serial(r, f->last_serial);
   r->ring_umlauf++;
}
void vkr_vf_vb(vkr_renderer *r, unsigned long off)
{
   frame_begin(r);
   r->vb_offset = off;
   r->vb_valid = 1;
   F(CmdBindVertexBuffers)(r->cmd, 0, 1, &r->f->ring, &r->vb_offset);
}
void vkr_vf_ib(vkr_renderer *r, unsigned long off)
{
   frame_begin(r);
   r->ib_offset = off;
   r->ib_valid = 1;
   F(CmdBindIndexBuffer)(r->cmd, r->f->ring, off, VK_INDEX_TYPE_UINT16);
}
/* If src is set, read the values from the cached copy of the GL thread instead of the uncached
 * ring. The content is the same. */
void vkr_vf_values_atq(vkr_renderer *r, vkr_program *p, unsigned long off, const void *src);
void vkr_vf_values_at(vkr_renderer *r, vkr_program *p, unsigned long off) { vkr_vf_values_atq(r, p, off, NULL); }
void vkr_vf_values_atq(vkr_renderer *r, vkr_program *p, unsigned long off, const void *src)
{
   frame_begin(r);
   P2D(unsigned long long rz_t0 = rz_ns();)
   memcpy(&p->shadow, src ? src : (const void *)(r->f->ring_map + off), sizeof(CombinerValues));
   P2D(pow2_rz[3] += rz_ns() - rz_t0; pow2_rz[2]++;)
   p->slot = (const CombinerValues *)(r->f->ring_map + off);
   p->slot_offset = (uint32_t)off;
   p->slot_stamp = r->slot_gen;
   p->has_slot = 1;
   r->values_offset = (uint32_t)off;
}
void vkr_vf_values_off(vkr_renderer *r, unsigned long off) { r->values_offset = (uint32_t)off; }
void vkr_vf_use_at(vkr_renderer *r, vkr_program *p, unsigned long off, int has)
{
   r->current = p;
   if (p && has)
      r->values_offset = (uint32_t)off;
}
