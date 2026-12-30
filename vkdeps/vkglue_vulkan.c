#include <time.h>
/* Connects the Vulkan path of GLideN64 to RetroArch (based on the libretro.c of parallel-n64). The
 * core already starts the emulator in retro_load_game, so RomOpen of GLideN64 waits for the first
 * context_reset (PluginAPI.c) and is called here. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <libretro.h>
#include <vulkan/vulkan.h>
#include <libretro_vulkan.h>
#include "vk_device.h"

extern void gliden64_vulkan_present(void);
extern void gliden64_vulkan_enable(int on);
extern int  gliden64RomOpen(void);
extern void gliden64RomClosed(void);
extern unsigned int screen_width, screen_height;

static retro_environment_t s_env;
static struct retro_hw_render_callback s_hw;
static struct retro_hw_render_context_negotiation_interface_vulkan s_neg;
static bool s_bereit;

static void vk_ctx_reset(void)
{
   const struct retro_hw_render_interface_vulkan *vk = NULL;
   if (s_env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &vk) && vk)
      gliden64_vulkan_set_interface(vk);
   gliden64RomClosed();
   gliden64RomOpen();
   s_bereit = vk != NULL;
}

static void vk_ctx_destroy(void)
{
   s_bereit = false;
   gliden64RomClosed();
}

bool pow2_vk_init(retro_environment_t env)
{
   struct retro_hw_render_context_negotiation_interface support;
   s_env = env;
   memset(&s_hw, 0, sizeof(s_hw));
   s_hw.context_type    = RETRO_HW_CONTEXT_VULKAN;
   s_hw.version_major   = VK_API_VERSION_1_1;
   s_hw.context_reset   = vk_ctx_reset;
   s_hw.context_destroy = vk_ctx_destroy;
   if (!env(RETRO_ENVIRONMENT_SET_HW_RENDER, &s_hw))
   {
      return false;
   }
   memset(&s_neg, 0, sizeof(s_neg));
   s_neg.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   support.interface_type    = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   support.interface_version = 0;
   if (!env(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support))
      support.interface_version = 0;
   s_neg.interface_version    = support.interface_version >= 2 ? 2 : 1;
   s_neg.get_application_info = gliden64_vulkan_get_application_info;
   s_neg.create_device        = gliden64_vulkan_create_device;
   s_neg.create_device2       = support.interface_version >= 2 ? gliden64_vulkan_create_device2 : NULL;
   if (!env(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &s_neg))
   {
      return false;
   }
   gliden64_vulkan_enable(1);   /* otherwise gli_context_init uses the OpenGL context and crashes */
   return true;
}

/* hand a finished frame to RetroArch, false = no context yet */
/* time spent in this part (gliden64_vulkan_present) and in RetroArch (video_cb) */
unsigned long long pow2_z3_eigen_us, pow2_z3_ra_us, pow2_z3_n;
static unsigned long long z3_jetzt(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
}
bool pow2_vk_present(retro_video_refresh_t video_cb)
{
   if (!s_bereit)
      return false;
   unsigned long long t0 = z3_jetzt(), t1, t2;
   gliden64_vulkan_present();
   t1 = z3_jetzt();
   video_cb(RETRO_HW_FRAME_BUFFER_VALID, screen_width, screen_height, 0);
   t2 = z3_jetzt();
   { extern void gliden64_vulkan_present_nach(void); gliden64_vulkan_present_nach(); }   /* submit after video_cb */
   pow2_z3_eigen_us += t1 - t0;
   pow2_z3_ra_us += t2 - t1;
   pow2_z3_n++;
   return true;
}
