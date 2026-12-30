#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>   /* mkdir */
/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-Next - libretro.c                                         *
 *   Copyright (C) 2020 M4xw <m4x@m4xw.net>                                *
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

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <compat/strl.h>

#include "libretro.h"
static void pow2_audio_status_cb(bool active, unsigned occupancy, bool underrun_likely);
extern volatile int pow2_audio_occ, pow2_audio_underrun, pow2_audio_cb_ok;
extern volatile unsigned pow2_rdplast_q8, pow2_rdplast_n, pow2_rdplast_m; extern unsigned long long pow2_rdplast_schlaf;
extern volatile unsigned pow2_rdplast_modus; extern unsigned pow2_rdplast_basis, pow2_echt_ges;
#include "libretro_private.h"
#include "libretro_core_options.h"

#include "mupen64plus-next_common.h"
#include "pow2/pow2_host.h"

#include <libco.h>

#ifdef HAVE_LIBNX
#include <switch.h>
#endif

#include "api/m64p_frontend.h"
#include "api/m64p_types.h"
#include "device/r4300/r4300_core.h"
#include "device/memory/memory.h"
#include "main/main.h"
#include "api/callbacks.h"
#include "main/cheat.h"
#include "main/version.h"
#include "main/util.h"
#include "main/savestates.h"
#include "main/mupen64plus.ini.h"
#include "api/m64p_config.h"
#include <file/file_path.h>
#include "main/rom.h"
#include "plugin/plugin.h"
#include "device/rcp/pi/pi_controller.h"
#include "device/pif/pif.h"
#include "libretro_memory.h"

#include "audio_plugin.h"

#define PATH_SIZE 2048

#define ISHEXDEC ((codeLine[cursor]>='0') && (codeLine[cursor]<='9')) || ((codeLine[cursor]>='a') && (codeLine[cursor]<='f')) || ((codeLine[cursor]>='A') && (codeLine[cursor]<='F'))

/* Forward declarations */
void inputGetKeys_default_descriptor(void);

struct retro_perf_callback perf_cb;
retro_get_cpu_features_t perf_get_cpu_features_cb = NULL;

retro_log_printf_t log_cb = NULL;
retro_video_refresh_t video_cb = NULL;
retro_input_poll_t poll_cb = NULL;
retro_input_state_t input_cb = NULL;
retro_audio_sample_batch_t audio_batch_cb = NULL;
retro_environment_t environ_cb = NULL;

struct retro_rumble_interface rumble;

save_memory_data saved_memory;

static cothread_t game_thread;
cothread_t retro_thread;

int astick_deadzone;
int astick_sensitivity;
int r_cbutton;
int l_cbutton;
int d_cbutton;
int u_cbutton;
bool alternate_mapping;

static uint8_t* game_data = NULL;
static uint32_t game_size = 0;

static bool     emu_initialized     = false;
static unsigned audio_buffer_size   = 2048;

static bool     initializing         = true;
static bool     load_game_successful = false;

bool libretro_swap_buffer;
#ifdef HAVE_GLIDEN64
/* GLideN64 Vulkan path (vkdeps/vkglue_vulkan.c) */
bool pow2_vk_init(retro_environment_t env);
bool pow2_vk_present(retro_video_refresh_t cb);
extern int pow2_glf_im_faden(void) __attribute__((weak));
extern void pow2_vn_bild_fertig(void) __attribute__((weak));
extern int pow2_vn_bereit(void) __attribute__((weak));
extern int pow2_vn_unterwegs(void) __attribute__((weak));
extern int pow2_vn_nimm(void) __attribute__((weak));
extern void pow2_vn_frei(void) __attribute__((weak));
extern void pow2_vn_ueberholt(void) __attribute__((weak));
int pow2_swap_offen(void) { return libretro_swap_buffer; }
/* time of the last frame */
unsigned long long pow2_vt_ziel, pow2_vt_per; static int pow2_vn_takt_da;
/* skip a frame that would never be shown, the graphics thread has a newer one */
void pow2_vn_alt_weg(void) { libretro_swap_buffer = false; }
/* pow2_fs_leer: the main thread skipped the window draw, so there is nothing to show.
 * pow2_zeig_org: origin of the last frame shown */
static int pow2_fs_leer;
static unsigned pow2_zeig_org = 0xffffffffu, pow2_fs_org;
extern int pow2_glf_frei4(void) __attribute__((weak));
void pow2_gliden64_frame_done(void)
{
    if (pow2_glf_im_faden && pow2_vn_bild_fertig && pow2_glf_im_faden())
        pow2_vn_bild_fertig();
    else if (pow2_fs_leer)
        pow2_fs_leer = 0;
    else
        libretro_swap_buffer = true;
}
/* a new frame is a change of the VI origin, GLideN64 swaps on every VI */
#include "api/m64p_plugin.h"
extern GFX_INFO gfx_info;
/* histogram of the video_cb time: VI with a new display list, without one, dupe */
static int pow2_nb_weg = -1;   /* 0 = nothing shown in this retro_run, 1 = shown directly, 2 = shown late */
static int pow2_gl_neues_bild(void)
{
    static unsigned last = 0xffffffffu;
    unsigned o = gfx_info.VI_ORIGIN_REG ? (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu) : 0;
    extern unsigned pow2_vn_org_zeig __attribute__((weak));
    if (pow2_nb_weg == 0) return 0; if (pow2_nb_weg == 2) o = pow2_vn_org_zeig;
    int neu = o != last;
    last = o;
    return neu;
}
/* A real new frame needs a buffer change and at least one display list since the last change. */
/* Games that swap late (Perfect Dark) finish two lists and then swap twice. Keep a small credit, so
 * the second swap still counts as a new frame. */
static int pow2_gl_echtes_bild(int nb)
{
    extern unsigned long long pow2_dlz_ges __attribute__((weak));
    static unsigned long long gesehen;
    static unsigned guthaben;
    int g = 0;
    if (&pow2_dlz_ges) {   /* add newly finished lists on every check */
        guthaben += (unsigned)(pow2_dlz_ges - gesehen); gesehen = pow2_dlz_ges;
        if (guthaben > 2) { guthaben = 2; }
    }
    if (!nb) return 0;
    if (!&pow2_dlz_ges) return nb;
    if (guthaben) { guthaben--; g = 1; }
    return g;
}
extern unsigned int screen_width, screen_height;   /* vkglue.c */
static unsigned pow2_gl_w(void) { return screen_width; }
static unsigned pow2_gl_h(void) { return screen_height; }
#endif

/* geometry last reported to the frontend */
static unsigned video_width  = 320;
static unsigned video_height = 240;
static float    video_aspect = 4.0f / 3.0f;
static bool     foir_widescreen = false;

// Savestate globals
bool retro_savestate_complete = false;
int  retro_savestate_result = 0;

// 64DD globals
char* retro_dd_path_img = NULL;
char* retro_dd_path_rom = NULL;

// Other Subsystems
char* retro_transferpak_rom_path = NULL;
char* retro_transferpak_ram_path = NULL;

uint32_t EnableFullspeed = 0;
uint32_t CountPerOp = 0;
uint32_t CountPerOpDenomPot = 0;
uint32_t CountPerScanlineOverride = 0;
uint32_t ForceDisableExtraMem = 0;
uint32_t IgnoreTLBExceptions = 0;

extern struct device g_dev;
extern unsigned int r4300_emumode;
extern struct cheat_ctx g_cheat_ctx;

// after the controller's CONTROL* member has been assigned we can update
// them straight from here...
extern struct
{
    CONTROL *control;
    BUTTONS buttons;
} controller[4];
// ...but it won't be at least the first time we're called, in that case set
// these instead for input_plugin to read.
int pad_pak_types[4];
int pad_present[4] = {1, 1, 1, 1};

static void n64DebugCallback(void* aContext, int aLevel, const char* aMessage)
{
    char buffer[1024];
    snprintf(buffer, 1024, CORE_NAME ": %s\n", aMessage);
    if (log_cb)
        log_cb(RETRO_LOG_INFO, buffer);
}

extern m64p_rom_header ROM_HEADER;

static void setup_variables(void)
{
    bool categoriesSupported = false;

    static const struct retro_controller_description port[] = {
        { "Controller", RETRO_DEVICE_JOYPAD },
        { "RetroPad", RETRO_DEVICE_JOYPAD },
    };

    static const struct retro_controller_info ports[] = {
        { port, 2 },
        { port, 2 },
        { port, 2 },
        { port, 2 },
        { 0, 0 }
    };

    libretro_set_core_options(environ_cb, &categoriesSupported);
    environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
}

static void cleanup_global_paths()
{
    // Ensure potential leftovers are cleaned up
    if(retro_dd_path_img)
    {
        free(retro_dd_path_img);
        retro_dd_path_img = NULL;
    }

    if(retro_dd_path_rom)
    {
        free(retro_dd_path_rom);
        retro_dd_path_rom = NULL;
    }

    if(retro_transferpak_rom_path)
    {
        free(retro_transferpak_rom_path);
        retro_transferpak_rom_path = NULL;
    }

    if(retro_transferpak_ram_path)
    {
        free(retro_transferpak_ram_path);
        retro_transferpak_ram_path = NULL;
    }
}

static void n64StateCallback(void *Context, m64p_core_param param_type, int new_value)
{
    if(param_type == M64CORE_STATE_LOADCOMPLETE || param_type == M64CORE_STATE_SAVECOMPLETE)
    {
        retro_savestate_complete = true;
        retro_savestate_result = new_value;
    }
}

/* Games that always gain from the short DP delay have Pow2FskSofort=1 in the ROM database and use
 * it from the first frame. */
int pow2_gpu_satt;
static const char *pow2_db_text(void);   /* merged database (default + mupen64plus-pirry.ini) or the built-in text */
static int pow2_romdb_wert(const char *goodname, const char *key)
{
    char such[300];
    const char *p, *e, *q, *ref;
    size_t kl = strlen(key);
    int stufe;
    const char *inifile = pow2_db_text();
    if (!goodname || !*goodname)
        return -1;
    snprintf(such, sizeof such, "GoodName=%s\n", goodname);
    if (!(p = strstr(inifile, such)))
        return -1;
    {
        const char *g = p; /* search from the section header, the values added for this core come before GoodName= */
        while (p > inifile && !(p[-1] == '\n' && p[0] == '['))
            p--;
        if (p[0] == '[' && strchr(p, '\n') && strchr(p, '\n') < g)
            p = strchr(p, '\n') + 1;
        else
            p = g;
    }
   /* entries with RefMD5= inherit the values of the referenced block */
   for (stufe = 0; stufe < 2; stufe++) {
      for (e = p; *e && !(e[0] == '\n' && e[1] == '\n'); e++) ;   /* a blank line ends the section */
      ref = NULL;
      for (q = p; q < e; q++) {
         if (q[-1] != '\n') continue;
         if (!strncmp(q, key, kl) && q[kl] == '=') return atoi(q + kl + 1);
         if (!strncmp(q, "RefMD5=", 7)) ref = q + 7;
      }
      if (!ref || stufe) return -1;
      snprintf(such, sizeof such, "\n[%.32s]\n", ref);
      if (!(p = strstr(inifile, such))) return -1;
      p += 1;
   }
   return -1;
}

static bool emu_step_load_data()
{
    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_ROM_OPEN\n");

    if(CoreDoCommand(M64CMD_ROM_OPEN, game_size, (void*)game_data))
    {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to load ROM\n");
        goto load_fail;
    }
    {
       /* short DP delay from the first frame */
       { pow2_gpu_satt = 0; }
    }

    free(game_data);
    game_data = NULL;

    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_ROM_GET_HEADER\n");

    if(CoreDoCommand(M64CMD_ROM_GET_HEADER, sizeof(ROM_HEADER), &ROM_HEADER))
    {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to query ROM header information\n");
        goto load_fail;
    }

    return true;

load_fail:
    free(game_data);
    game_data = NULL;
    //stop = 1;

    return false;
}

static void emu_step_initialize(void)
{
    if (emu_initialized)
        return;

    emu_initialized = true;

    plugin_connect_all();
}

static void* EmuThreadFunction(void* param)
{
    uint32_t netplay_port = 0;
    uint16_t netplay_player = 1;

    initializing = false;

#if 0
    if (netplay_port)
    {
        uint32_t version;
        if (CoreDoCommand(M64CMD_NETPLAY_GET_VERSION, 0x010000, &version) == M64ERR_SUCCESS)
        {
            log_cb(RETRO_LOG_INFO, "Netplay: using core version %u\n", version);

            if (CoreDoCommand(M64CMD_NETPLAY_INIT, netplay_port, "") == M64ERR_SUCCESS)
                log_cb(RETRO_LOG_INFO, "Netplay: init success\n");

            uint32_t reg_id = 0;
            while (reg_id == 0)
            {
#ifdef __MINGW32__
                rand_s(&reg_id);
#else
                reg_id = rand();
#endif
            }
            reg_id += netplay_player;

            if (CoreDoCommand(M64CMD_NETPLAY_CONTROL_PLAYER, netplay_player, &reg_id) == M64ERR_SUCCESS)
                log_cb(RETRO_LOG_INFO, "Netplay: registered for player %d\n", netplay_player);
        }
    }
#endif

    log_cb(RETRO_LOG_DEBUG, CORE_NAME ": [EmuThread] M64CMD_EXECUTE\n");

    // Runs until CMD_STOP
    CoreDoCommand(M64CMD_EXECUTE, 0, NULL);

    return NULL;
}

const char* retro_get_system_directory(void)
{
    const char* dir;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir);

    return dir ? dir : ".";
}


void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb)   { }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }

/* Read the pad once per VI. Some games poll it for every joybus command (Body Harvest ~300000/s),
 * which overflows the RetroArch 1.22 movie buffer. RetroArch only updates the pad in
 * input_driver_poll, so the values are the same anyway. */
unsigned pow2_ein_gen = 1;
static unsigned pow2_pc_g[4][256];
static int16_t pow2_pc_v[4][256];
static int16_t pow2_ein_roh(unsigned port, unsigned dev, unsigned idx, unsigned id);
int16_t pow2_ein_cb(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
   unsigned kenn = (dev == RETRO_DEVICE_ANALOG) ? (0x80u | (idx << 4) | (id & 15)) : (id & 0x7f);
   int16_t v;
   if (port > 3)
      return pow2_ein_roh(port, dev, idx, id);
   if (pow2_pc_g[port][kenn] == pow2_ein_gen)
   {
      return pow2_pc_v[port][kenn];
   }
   v = pow2_ein_roh(port, dev, idx, id);
   pow2_pc_g[port][kenn] = pow2_ein_gen;
   pow2_pc_v[port][kenn] = v;
   return v;
}
static int16_t pow2_ein_roh(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
   int16_t v;
   if (port == 0xff)
      return 0;
   v = input_cb(port, dev, idx, id);
   return v;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
    size_t outSize = 0;
    bool result = false;
    void* gameBuffer = NULL;

    cleanup_global_paths();

    switch(game_type)
    {
        case RETRO_GAME_TYPE_DD:
            if(num_info == 1)
            {
                retro_dd_path_img = strdup(info[0].path);
            }
            else if(num_info == 2)
            {
                retro_dd_path_img = strdup(info[0].path);
                retro_dd_path_rom = strdup(info[1].path);
            } else {
                return false;
            }
            
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[0].path);
            
            result = load_file(info[1].path, &gameBuffer, &outSize) == file_ok;
            if(result)
            {
               memcpy(&info[1].data, &gameBuffer, sizeof(void*));
               memcpy(&info[1].size, &outSize, sizeof(size_t));
               result = result && retro_load_game(&info[1]);
               
               if(gameBuffer)
               {
                  free(gameBuffer);
                  gameBuffer = NULL;
                  // To prevent potential double free // TODO: revisit later
                  memcpy(&info[1].data, &gameBuffer, sizeof(void*));
               }
            }
            break;
        case RETRO_GAME_TYPE_TRANSFERPAK:
            if(num_info == 3)
            {
                retro_transferpak_ram_path = strdup(info[0].path);
                retro_transferpak_rom_path = strdup(info[1].path);
            } else {
                return false;
            }
            
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[0].path);
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[1].path);
            log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[2].path);
            result = load_file(info[2].path, &gameBuffer, &outSize) == file_ok;
            if(result)
            {
               memcpy(&info[2].data, &gameBuffer, sizeof(void*));
               memcpy(&info[2].size, &outSize, sizeof(size_t));
               result = result && retro_load_game(&info[2]);
               if(gameBuffer)
               {
                  free(gameBuffer);
                  gameBuffer = NULL;
                  // To prevent potential double free // TODO: revisit later
                  memcpy(&info[2].data, &gameBuffer, sizeof(void*));
               }
            }
            break;
        default:
            return false;
    }

	 return result;
}

void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;

    static const struct retro_subsystem_memory_info memory_info_dd[] = {
        { "srm", RETRO_MEMORY_DD },
        {}
    };

    static const struct retro_subsystem_memory_info memory_info_transferpak[] = {
        { "srm", RETRO_MEMORY_TRANSFERPAK },
        {}
    };

    static const struct retro_subsystem_rom_info dd_roms[] = {
        { "Disk", "ndd", true, false, true, memory_info_dd, 1 },
        { "Cartridge", "n64|v64|z64|bin|u1", true, false, true, NULL, 0 },
        {}
    };

    static const struct retro_subsystem_rom_info transferpak_roms[] = {
        { "Gameboy RAM", "ram|sav", true, false, true, NULL, 0 },
        { "Gameboy ROM", "rom|gb|gbc", true, false, true, NULL, 0 },
        { "Cartridge", "n64|v64|z64|bin|u1", true, false, true, memory_info_transferpak, 1 },
        {}
    };

    static const struct retro_subsystem_info subsystems[] = {
        { "N64 Disk Drive", "ndd", dd_roms, 2, RETRO_GAME_TYPE_DD },
        { "N64 Transferpak", "gb", transferpak_roms, 3, RETRO_GAME_TYPE_TRANSFERPAK },
        {}
    };

    environ_cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)subsystems);
    
    setup_variables();
}

void retro_get_system_info(struct retro_system_info *info)
{
    info->library_name = "Mupen64Plus-pirry";
    info->library_version = PIRRY_VERSION GIT_VERSION;
    info->valid_extensions = "n64|v64|z64|bin|u1";
    {  /* The core loads the ROM itself, this saves RetroArch's 64 MB copy. */
       info->need_fullpath = true;
    }
    info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
    info->geometry.base_width   = video_width;
    info->geometry.base_height  = video_height;
    info->geometry.max_width    = POW2_VIDEO_MAX_WIDTH;
    info->geometry.max_height   = POW2_VIDEO_MAX_HEIGHT;
    info->geometry.aspect_ratio = video_aspect;
    info->timing.fps = vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
    /* period for foir's auto frameskip */
    setenv("FOIR_VI_PERIOD_MS", ROM_PARAMS.systemtype == SYSTEM_PAL ? "20.0" : "16.683", 1);
    info->timing.sample_rate = 44100.0;
}

volatile int pow2_audio_occ = 100, pow2_audio_underrun = 0, pow2_audio_cb_ok = 0;
volatile int pow2_audio_occ_sekmin = 100;
volatile unsigned pow2_rdplast_q8, pow2_rdplast_n, pow2_rdplast_m; unsigned long long pow2_rdplast_schlaf;
/* DP delay mode and base, number of real frames */
volatile unsigned pow2_rdplast_modus; unsigned pow2_rdplast_basis, pow2_echt_ges;
/* audio underruns and fill level per 120 VIs */
unsigned long long pow2_ton_ges;   /* never reset */
static void pow2_audio_status_cb(bool active, unsigned occupancy, bool underrun_likely)
{
    pow2_audio_occ = active ? (int)occupancy : 100;
    /* lowest fill level in the last second */
    if (active && (int)occupancy < pow2_audio_occ_sekmin) pow2_audio_occ_sekmin = (int)occupancy;
    pow2_audio_underrun = active && underrun_likely;
}

unsigned retro_get_region (void)
{
    return ((ROM_PARAMS.systemtype == SYSTEM_PAL) ? RETRO_REGION_PAL : RETRO_REGION_NTSC);
}

void copy_file(char * ininame, char * fileName)
{
    const char* filename = ConfigGetSharedDataFilepath(fileName);
    FILE *fp = fopen(filename, "w");
    if (fp != NULL)    {
        fputs(ininame, fp);
        fclose(fp);
    }
}

/* The database is in the core's config folder. mupen64plus.ini is written on every start, with the
 * user's values merged in. mupen64plus-pirry.ini holds only the user's values and is never
 * overwritten. */
static char pow2_db_ord[450], pow2_db_pf[512], pow2_db_pf_eigen[512];
static char *pow2_db_gemischt;
static void pow2_db_pfade(void)
{
   const char *k = NULL;
   if (pow2_db_pf[0]) return;
   if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_LIBRETRO_PATH, &k) && k && strstr(k, "/cores/")) {
      size_t l = (size_t)(strstr(k, "/cores/") - k); if (l > 380) l = 380;
      memcpy(pow2_db_ord, k, l);
      pow2_db_ord[l] = 0;
      strcat(pow2_db_ord, "/config");
      mkdir(pow2_db_ord, 0755);
      strcat(pow2_db_ord, "/Mupen64Plus-pirry"); mkdir(pow2_db_ord, 0755); }
   else { const char *s = ConfigGetSharedDataFilepath("mupen64plus.ini"); const char *sl;
       if (s && (sl = strrchr(s, '/')) && (size_t)(sl - s) < sizeof pow2_db_ord) {
           memcpy(pow2_db_ord, s, (size_t)(sl - s));
           pow2_db_ord[sl - s] = 0;
       } else
           strcpy(pow2_db_ord, ".");
   }
   snprintf(pow2_db_pf, sizeof pow2_db_pf, "%s/mupen64plus.ini", pow2_db_ord);
   snprintf(pow2_db_pf_eigen, sizeof pow2_db_pf_eigen, "%s/mupen64plus-pirry.ini", pow2_db_ord);
}
const char *pow2_db_dateipfad(void) { pow2_db_pfade(); return pow2_db_pf; }   /* used by rom.c */
/* set or add a value in section [md5] */
static char *pow2_db_setzen(char *t, const char *md5, const char *key, const char *wert, unsigned *n)
{
   char kopf[48], *s, *ende, *z, *neu; size_t kl = strlen(key), lt = strlen(t);
   snprintf(kopf, sizeof kopf, "[%s]\n", md5);
   s = strstr(t, kopf);
   if (!s) { neu = malloc(lt + strlen(kopf) + kl + strlen(wert) + 8); if (!neu) return t;
       sprintf(neu, "%s\n%s%s=%s\n", t, kopf, key, wert);
       free(t);
       (*n)++;
       return neu;
   }
   s += strlen(kopf);
   for (ende = s; *ende && !(ende[0] == '\n' && (ende[1] == '\n' || ende[1] == '[')); ende++) ;
   for (z = s; z < ende; z = strchr(z, '\n') ? strchr(z, '\n') + 1 : ende) {
      if (!strncmp(z, key, kl) && z[kl] == '=') {   /* replace the line */
         char *ze = strchr(z, '\n'); size_t vor = (size_t)(z - t), nach = ze ? strlen(ze) : 0;
         neu = malloc(vor + kl + strlen(wert) + nach + 4); if (!neu) return t;
         memcpy(neu, t, vor);
         sprintf(neu + vor, "%s=%s%s", key, wert, ze ? ze : "\n");
         free(t);
         (*n)++;
         return neu;
      }
   }
   { size_t vor = (size_t)(s - t);   /* new line right after the header */
     neu = malloc(lt + kl + strlen(wert) + 4); if (!neu) return t;
     memcpy(neu, t, vor);
     sprintf(neu + vor, "%s=%s\n%s", key, wert, s);
     free(t);
     (*n)++;
     return neu;
   }
}
static void pow2_db_schreiben(void)
{
    FILE *f;
    char *t, z[600], md5[40] = "";
    unsigned n = 0;
    pow2_db_pfade();
    if (!(f = fopen(pow2_db_pf_eigen, "r")) && (f = fopen(pow2_db_pf_eigen, "w"))) {
        fputs(
            "; mupen64plus-pirry.ini - custom per-game values for Mupen64Plus-pirry. This file is NEVER overwritten and overrides mupen64plus.ini.\n"
            "; Same format as mupen64plus.ini: section [ROM MD5], followed by key=value lines, e.g.\n"
            "; [AD922DAE446A301E1AAFE1DFBAD75A2E]\n; CountPerOp=2\n; Pow2CpoHalbe=3\n",
            f);
        fclose(f);
        f = NULL;
    }
   if (!(t = strdup(inifile))) return;
   if (f || (f = fopen(pow2_db_pf_eigen, "r"))) {
      while (fgets(z, sizeof z, f)) { char *e, *g; z[strcspn(z, "\r\n")] = 0;
         if (!z[0] || z[0] == ';' || z[0] == '#') continue;
         if (z[0] == '[' && (e = strchr(z, ']'))) {
             *e = 0;
             snprintf(md5, sizeof md5, "%s", z + 1);
             continue;
         }
         if (md5[0] && (g = strchr(z, '='))) { *g = 0; t = pow2_db_setzen(t, md5, z, g + 1, &n); } }
      fclose(f); }
   if ((f = fopen(pow2_db_pf, "w"))) { fputs(t, f); fclose(f); }
   pow2_db_gemischt = t;
}
static const char *pow2_db_text(void) { return pow2_db_gemischt ? pow2_db_gemischt : inifile; }

void retro_init(void)
{
    char* sys_pathname;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sys_pathname);
    char pathname[PATH_SIZE];
    strncpy(pathname, sys_pathname, PATH_SIZE);
    if (pathname[(strlen(pathname)-1)] != '/' && pathname[(strlen(pathname)-1)] != '\\')
        strcat(pathname, "/");
    strcat(pathname, "Mupen64plus/");
    if (!path_is_directory(pathname))
        path_mkdir(pathname);
    pow2_db_schreiben();   /* default database + mupen64plus-pirry.ini */

    struct retro_log_callback log;
    unsigned colorMode = RETRO_PIXEL_FORMAT_XRGB8888;

    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
        log_cb = log.log;
    else
        log_cb = NULL;

    if (environ_cb(RETRO_ENVIRONMENT_GET_PERF_INTERFACE, &perf_cb))
        perf_get_cpu_features_cb = perf_cb.get_cpu_features;
    else
        perf_get_cpu_features_cb = NULL;

    environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &colorMode);
    {   /* audio fill level from the frontend, for auto frameskip */
        static struct retro_audio_buffer_status_callback abs_cb = { pow2_audio_status_cb };
        pow2_audio_cb_ok = environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &abs_cb) ? 1 : 0;
    }
    environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble);
    initializing = true;

    retro_thread = co_active();
    game_thread = co_create(65536 * sizeof(void*) * 16, (void (*)(void))EmuThreadFunction);

    m64p_error ret = CoreStartup(FRONTEND_API_VERSION, ".", ".", NULL, n64DebugCallback, 0, n64StateCallback);
    if(ret && log_cb)
        log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to initialize core (err=%i)\n", ret);

    // foir and arMLEt keep their files (arMLEt's ucode cache) next to mupen64plus.ini
    if (!ret && !pow2_plugins_startup(pathname) && log_cb)
        log_cb(RETRO_LOG_ERROR, CORE_NAME ": failed to start the plugins\n");
}

void retro_deinit(void)
{
    // Prevent yield to game_thread on unsuccessful load
    if(load_game_successful)
    {
        /* if RetroArch quits before the first retro_run, don't start the emulation thread without
         * graphics */
        if (!initializing)
        {
            CoreDoCommand(M64CMD_STOP, 0, NULL);
            co_switch(game_thread); /* Let the core thread finish */
        }
        CoreDoCommand(M64CMD_ROM_CLOSE, 0, NULL);
    }

    pow2_plugins_shutdown();
    CoreShutdown();
    deinit_audio_libretro();

    if (perf_cb.perf_log)
        perf_cb.perf_log();
}

void update_controllers()
{
    struct retro_variable var;

    var.key = CORE_NAME "-pak1";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p1_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p1_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p1_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p1_pak = PLUGIN_TRANSFER_PAK;

        // If controller struct is not initialised yet, set pad_pak_types instead
        // which will be looked at when initialising the controllers.
        if (controller[0].control)
            controller[0].control->Plugin = p1_pak;
        else
            pad_pak_types[0] = p1_pak;
    }

    var.key = CORE_NAME "-pak2";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p2_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p2_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p2_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p2_pak = PLUGIN_TRANSFER_PAK;

        if (controller[1].control)
            controller[1].control->Plugin = p2_pak;
        else
            pad_pak_types[1] = p2_pak;
    }

    var.key = CORE_NAME "-pak3";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p3_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p3_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p3_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p3_pak = PLUGIN_TRANSFER_PAK;

        if (controller[2].control)
            controller[2].control->Plugin = p3_pak;
        else
            pad_pak_types[2] = p3_pak;
    }

    var.key = CORE_NAME "-pak4";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        int p4_pak = PLUGIN_NONE;
        if (!strcmp(var.value, "rumble"))
            p4_pak = PLUGIN_RAW;
        else if (!strcmp(var.value, "memory"))
            p4_pak = PLUGIN_MEMPAK;
        else if (!strcmp(var.value, "transfer"))
            p4_pak = PLUGIN_TRANSFER_PAK;

        if (controller[3].control)
            controller[3].control->Plugin = p4_pak;
        else
            pad_pak_types[3] = p4_pak;
    }

    var.key = CORE_NAME "-astick-deadzone";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        astick_deadzone = (int)(atoi(var.value) * 0.01f * 0x8000);

    var.key = CORE_NAME "-astick-sensitivity";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        astick_sensitivity = atoi(var.value);

    var.key = CORE_NAME "-r-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            r_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-l-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            l_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-d-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            d_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-u-cbutton";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        if (!strcmp(var.value, "C1"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_A;
        else if (!strcmp(var.value, "C2"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_Y;
        else if (!strcmp(var.value, "C3"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_B;
        else if (!strcmp(var.value, "C4"))
            u_cbutton = RETRO_DEVICE_ID_JOYPAD_X;
    }

    var.key = CORE_NAME "-alt-map";
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
    {
        bool alternate_mapping_prev = alternate_mapping;
        alternate_mapping = !strcmp(var.value, "False") ? 0 : 1;

        if (alternate_mapping != alternate_mapping_prev)
            inputGetKeys_default_descriptor();
    }
}

static const char *get_variable(const char *key)
{
    struct retro_variable var;

    var.key = key;
    var.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var))
        return var.value;
    return NULL;
}

/* True/False core options and the foir option each one sets */
static const struct
{
    const char *key;
    const char *foir_key;
} foir_bool_options[] = {
    { CORE_NAME "-foir-widescreen",         "Widescreen" },
    { CORE_NAME "-foir-interlace-hack",     "InterlaceHack" },
    { CORE_NAME "-foir-crop-overscan-h",    "CropOverscanH" },
    { CORE_NAME "-foir-crop-overscan-v",    "CropOverscanV" },
    { CORE_NAME "-foir-vi-antialiasing",    "VIAntiAliasing" },
    { CORE_NAME "-foir-vi-divot",           "VIDivot" },
    { CORE_NAME "-foir-vi-dedither",        "VIDedither" },
    { CORE_NAME "-foir-vi-gamma",           "VIGamma" },
    { CORE_NAME "-foir-fast-combiner",      "FastCombiner" },
    { CORE_NAME "-foir-relaxed-precision",  "RelaxedPrecision" },
    { CORE_NAME "-foir-fast-perspective",   "FastPerspective" },
    { CORE_NAME "-foir-specialize",         "Specialize" },
};

/* arMLEt reads these when the ROM is opened */
static const struct
{
    const char *key;
    const char *armlet_key;
} armlet_options[] = {
    { CORE_NAME "-armlet-gfx-mode",     "GfxMode" },
    { CORE_NAME "-armlet-gfx-probe",    "GfxProbe" },
    { CORE_NAME "-armlet-rdp-coalesce", "RdpCoalesce" },
};

static void update_plugin_variables(void)
{
    const char *value;
    size_t i;

    for (i = 0; i < sizeof(foir_bool_options) / sizeof(foir_bool_options[0]); i++)
    {
        value = get_variable(foir_bool_options[i].key);
        if (value)
            pow2_foir_set(foir_bool_options[i].foir_key, !strcmp(value, "True"));
    }

    value = get_variable(CORE_NAME "-foir-widescreen");
    foir_widescreen = value && !strcmp(value, "True");

    // foir's FrameSkip: 0..3 = fixed skip level, 4 = auto
    value = get_variable(CORE_NAME "-foir-frameskip");
    if (value)
    {
        pow2_foir_set("FrameSkip", !strcmp(value, "auto") ? 4 : atoi(value));
        /* same option for the Vulkan path */
        {
            extern int pow2_gl_fskip_opt __attribute__((weak));
            if (&pow2_gl_fskip_opt)
                pow2_gl_fskip_opt = !strcmp(value, "auto") ? 4 : atoi(value);
        }
    }


    value = get_variable(CORE_NAME "-protokoll");
    if (value)
    {
        extern int pow2_log_opt;
        pow2_log_opt = !strcmp(value, "on");
    }

    value = get_variable(CORE_NAME "-bildanzeige");
    if (value)
    {
        extern int pow2_ba_opt;
        pow2_ba_opt = !strcmp(value, "on");
    }

    value = get_variable(CORE_NAME "-randzuschnitt");   /* stretch away the black VI border (FrameBuffer.c) */
    {
        extern int pow2_rand_opt;
        pow2_rand_opt = !(value && !strcmp(value, "off"));   /* on by default */
    }

    value = get_variable(CORE_NAME "-vi-buendel");
    if (value)
    {
        extern int pow2_vb_opt;
        pow2_vb_opt = !strcmp(value, "on") ? 2 : 0;   /* on = 2, the bundle ends when the frame changes */
    }

    // foir's Threads: 0 = none (render on the emulation thread), 1 = auto, N + 1 = N workers
    value = get_variable(CORE_NAME "-foir-threads");
    if (value)
        pow2_foir_set("Threads", !strcmp(value, "auto") ? 1 : atoi(value) + 1);

    for (i = 0; i < sizeof(armlet_options) / sizeof(armlet_options[0]); i++)
    {
        value = get_variable(armlet_options[i].key);
        if (value)
            pow2_armlet_set(armlet_options[i].armlet_key, value);
    }
}

static void update_variables(bool startup)
{
    const char *value;

    if (startup)
    {
       value = get_variable(CORE_NAME "-Framerate");
       if (value)
          EnableFullspeed = !strcmp(value, "Original") ? 0 : 1;

       value = get_variable(CORE_NAME "-virefresh");
       if (value)
          CountPerScanlineOverride = !strcmp(value, "Auto") ? 0 : atoi(value);

       value = get_variable(CORE_NAME "-cpucore");
       if (value)
       {
          if (!strcmp(value, "pure_interpreter"))
             r4300_emumode = EMUMODE_PURE_INTERPRETER;
          else if (!strcmp(value, "cached_interpreter"))
             r4300_emumode = EMUMODE_INTERPRETER;
          else if (!strcmp(value, "dynamic_recompiler"))
             r4300_emumode = EMUMODE_DYNAREC;
       }

       value = get_variable(CORE_NAME "-CountPerOp");
       if (value)
          CountPerOp = atoi(value);

       value = get_variable(CORE_NAME "-CountPerOpDenomPot");
       if (value)
          CountPerOpDenomPot = atoi(value);

       if (EnableFullspeed)
          CountPerOp = 1; // Force CountPerOp == 1

       value = get_variable(CORE_NAME "-ForceDisableExtraMem");
       if (value)
          ForceDisableExtraMem = !strcmp(value, "False") ? 0 : 1;

       value = get_variable(CORE_NAME "-IgnoreTLBExceptions");
       if (value)
       {
          if (!strcmp(value, "False"))
             IgnoreTLBExceptions = 0;
          else if (!strcmp(value, "OnlyNotEnabled"))
             IgnoreTLBExceptions = 1;
          else if (!strcmp(value, "AlwaysIgnoreTLB"))
             IgnoreTLBExceptions = 2;
       }
    }

    update_plugin_variables();
    update_controllers();
}

static void format_saved_memory(void)
{
    format_sram(saved_memory.sram);
    format_eeprom(saved_memory.eeprom, EEPROM_MAX_SIZE);
    format_flashram(saved_memory.flashram);

    for (int i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
    {
      // Generate a random serial ID
      uint32_t serial[6];
      int k;
      for (k = 0; k < 6; ++k)
      {
         serial[k] = xoshiro256pp_next(&l_mpk_idgen);
      }

    format_mempak(saved_memory.mempack + i * MEMPAK_SIZE,
        serial,
        DEFAULT_MEMPAK_DEVICEID,
        DEFAULT_MEMPAK_BANKS,
        DEFAULT_MEMPAK_VERSION);
    }
}

bool retro_load_game(const struct retro_game_info *game)
{
    char* gamePath;
    char* newPath;

    // Workaround for broken subsystem on static platforms
    // Note: game->path can be NULL if loading from a archive
    // Current impl. uses mupen internals so that wouldn't work either way for dd/tpak
    // So we just sanity check
    if(!retro_dd_path_img && game->path)
    {
        gamePath = (char*)game->path;
        newPath = (char*)calloc(1, strlen(gamePath)+5);
        strcpy(newPath, gamePath);
        strcat(newPath, ".ndd");
        FILE* fileTest = fopen(newPath, "r");
        if(!fileTest)
        {
            free(newPath);
        } else {
            fclose(fileTest);
            // Free'd later in Mupen Core
            retro_dd_path_img = newPath;
        }
    }
    
    if (!retro_transferpak_rom_path && game->path)
    {
       gamePath = (char *)game->path;
       newPath = (char *)calloc(1, strlen(gamePath) + 4);
       strcpy(newPath, gamePath);
       strcat(newPath, ".gb");
       FILE *fileTest = fopen(newPath, "r");
       if (!fileTest)
       {
          free(newPath);
       }
       else
       {
          fclose(fileTest);
          // Free'd later in Mupen Core
          retro_transferpak_rom_path = newPath;
 
          // We have a gb rom!
          if (!retro_transferpak_ram_path)
          {
             gamePath = (char *)game->path;
             newPath = (char *)calloc(1, strlen(gamePath) + 5);
             strcpy(newPath, gamePath);
             strcat(newPath, ".sav");
             FILE *fileTest = fopen(newPath, "r");
             if (!fileTest)
             {
                free(newPath);
             }
             else
             {
                fclose(fileTest);
                // Free'd later in Mupen Core
                retro_transferpak_ram_path = newPath;
             }
          }
       }
    }
 
    // Init default vals
    retro_savestate_complete = true;
    load_game_successful = false;

    format_saved_memory();

    update_variables(true);
    video_aspect = foir_widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;

    init_audio_libretro(audio_buffer_size);

    if (game->data && game->size)
    {
       game_data = malloc(game->size);
       memcpy(game_data, game->data, game->size);
       game_size = game->size;
    }
    else if (game->path)
    {  /* game_data is freed after ROM_OPEN as before */
       FILE *rf = fopen(game->path, "rb");
       long n = -1;
       if (rf && fseek(rf, 0, SEEK_END) == 0) n = ftell(rf);
       if (rf && n > 0 && fseek(rf, 0, SEEK_SET) == 0 && (game_data = malloc((size_t)n)) &&
           fread(game_data, 1, (size_t)n, rf) == (size_t)n)
           game_size = (size_t)n;
       else {
           free(game_data);
           game_data = NULL;
           game_size = 0;
       }
       if (rf) fclose(rf);
       if (!game_size) return false;
    }

#ifdef HAVE_GLIDEN64
    {   /* register before the core starts */
        if (!pow2_vk_init(environ_cb)) {   /* no fallback to foir, show a message and stop */
            struct retro_message m = {
                "Mupen64Plus-pirry requires Vulkan: Settings > Drivers > Video = vulkan, then restart RetroArch",
                600};
            environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
            return false; }
    }
#endif
    if (!emu_step_load_data())
        return false;

    emu_step_initialize();

    load_game_successful = true;

    return true;
}

static void pow2_et_ende(void);
void retro_unload_game(void)
{
    pow2_et_ende();
    { extern int pow2_glf_einholen(int); pow2_glf_einholen(0); }
    cleanup_global_paths();

    emu_initialized = false;

    // Reset savestate job var
    retro_savestate_complete = false;
}

static void present_frame(void)
{
    const struct pow2_frame *frame = pow2_video_frame();

    if (!frame->pixels)
    {
        video_cb(NULL, video_width, video_height, 0);
        return;
    }

    if (frame->width != video_width || frame->height != video_height || frame->aspect != video_aspect)
    {
        struct retro_game_geometry geometry;

        video_width  = frame->width;
        video_height = frame->height;
        video_aspect = frame->aspect;

        geometry.base_width   = video_width;
        geometry.base_height  = video_height;
        geometry.max_width    = POW2_VIDEO_MAX_WIDTH;
        geometry.max_height   = POW2_VIDEO_MAX_HEIGHT;
        geometry.aspect_ratio = video_aspect;
        environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
    }

    video_cb(frame->pixels, frame->width, frame->height, frame->pitch);
}

/* Time between two new frames per 120 VIs: median, p95, max and number of long gaps. */
unsigned long long pow2_lk3[8];   /* SP gfx, SP audio, SP_STATUS reads, full sync, PI DMA, PI bytes, other SP */
/* Status line instead of the plain fps: new frames per second, longest gap and speed. Core option
 * <core>-bildanzeige. */
/* Smoothed load and speed of the emulation, used by the turbo below. */
static unsigned long long z2_jetzt(void);   /* defined below */
extern int pow2_cpolauf_an(void);
extern unsigned long long pow2_glf_warte_ges;   /* GlFaden.c */
static double et_last = 1.0, et_tempo = 1.0;   /* load and speed over ~30 VIs */
/* 0 = off, 3 = default */
static int gr_an = -1;
static double gr_zs, gr_zd, gr_last = 1.0, gr_warte, gr_rek, gr_tempo = 1.0, gr_lmax = 1.0, gr_lm[2];
static unsigned gr_lmn;
void pow2_cpodyn_regler(unsigned vis, unsigned long long emu_us)
{
   extern volatile unsigned pow2_cpo_wunsch;
   {   static unsigned long long et_t, gr_w0, gr_r0; unsigned long long t = z2_jetzt();
       double soll = (double)vis *
                     ((g_dev.vi.clock == 0 || ROM_PARAMS.systemtype != SYSTEM_PAL) ? 16683.0 : 20000.0),
              k = vis >= 30 ? 1.0 : vis / 30.0;
       extern unsigned long long pow2_rekomp_ges_ns;
       unsigned long long gw = __atomic_load_n(&pow2_glf_warte_ges, __ATOMIC_RELAXED),
                          gk = pow2_rekomp_ges_ns / 1000ull;
       if (et_t && t > et_t && vis) {
           et_last += (emu_us / soll - et_last) * k;
           et_tempo += (soll / (double)(t - et_t) - et_tempo) * k;
           if (gr_an > 0 && t - et_t < 500000ull) { /* ignore frontend pauses over 0.5 s */
               double dt = (double)(t - et_t), em = (double)emu_us, rk = (double)(gk - gr_r0),
                      wa = (double)(gw - gr_w0);
               if (rk > em)
                   rk = em;
               if (rk > 0.9 * dt)
                   rk = 0.9 * dt;
               if (wa > em - rk)
                   wa = em - rk;
               if (gr_zd <= 0.0) {
                   gr_zs = soll;
                   gr_zd = dt - rk;
               }
               /* ratio of the averages, not average of the ratios */
               gr_zs = gr_zs * (1.0 - k) + soll;
               gr_zd = gr_zd * (1.0 - k) + (dt - rk);
               gr_tempo = gr_zs / gr_zd; /* same decay for both sums */
               gr_last += ((em - rk) / soll - gr_last) * k;
               gr_warte += (wa / soll - gr_warte) * k;
               gr_rek += (rk / soll - gr_rek) * k;
               if (gr_last > gr_lm[0])
                   gr_lm[0] = gr_last;
               if ((gr_lmn += vis) >= 60) {
                   gr_lm[1] = gr_lm[0];
                   gr_lm[0] = gr_last;
                   gr_lmn = 0;
               }
               gr_lmax = gr_lm[0] > gr_lm[1] ? gr_lm[0] : gr_lm[1];
           }
       }
       et_t = t;
       gr_w0 = gw;
       gr_r0 = gk;
   }
   {   /* CountPerOp of the game from the database */
      static int fest = -1, dbq; static unsigned fz;
      if (fest < 0) { fest = 0;
         /* The CountPerOp from the database is fixed. Pow2CpoViertel comes before Pow2CpoHalbe and
          * CountPerOp. */
         { unsigned c = ROM_SETTINGS.countperop ? ROM_SETTINGS.countperop : 2; int q = (int)(4 * (c > 3 ? 3 : c));
            /* 1.5 for games without their own entry, faster than 2 in most games */
            if (c == 2) q = 6;
            { int dh = pow2_romdb_wert(ROM_SETTINGS.goodname, "Pow2CpoHalbe"); if (dh >= 2 && dh <= 6) q = 2 * dh; }
            /* in quarters, from 0.25 up */
            { int dv = pow2_romdb_wert(ROM_SETTINGS.goodname, "Pow2CpoViertel"); if (dv >= 1 && dv <= 12) q = dv; }
            dbq = q; fest = (q + 1) / 2; } }
      if (fest) { if (r4300_emumode == EMUMODE_DYNAREC && fz < 3 && ++fz == 3) {
            /* x.25 and x.75 are passed as 200 + quarters */
            extern int pow2_cpolauf_an(void); int q = dbq;
            if (((q & 1) || q < 4) && pow2_cpolauf_an()) { /* below 1 only as quarters */
                pow2_cpo_wunsch = 200 + (unsigned)q;
            } else {
                pow2_cpo_wunsch = 100 + (unsigned)fest;
            }
          }
          return;
      }
   }
}

int pow2_ba_opt;
int pow2_log_opt;   /* core option <core>-protokoll */
/* CountPerOp in use, 0.25 to 3 */
static float log_step(void)
{
    extern unsigned pow2_cpo_v, pow2_cpo_h;
    return pow2_cpo_v   ? pow2_cpo_v / 4.0f
           : pow2_cpo_h ? pow2_cpo_h / 2.0f
                        : (float)g_dev.r4300.cp0.count_per_op;
}
static void log_game(void)
{
    log_cb(RETRO_LOG_INFO, CORE_NAME ": game \"%s\" (%s), %s, CountPerOp %.2f, %u MB RDRAM\n",
           ROM_PARAMS.headername, ROM_SETTINGS.goodname,
           ROM_PARAMS.systemtype == SYSTEM_PAL ? "PAL" : "NTSC", log_step(),
           (unsigned)(g_dev.rdram.dram_size >> 20));
}
void pow2_bildanzeige(unsigned vis, int nb)
{
    static unsigned log_sec;
    static long long t0, letzt;
    static unsigned v, n;
    static float maxab;
    static char buf[128];
    static unsigned long long ton0;
    int an;
    an = pow2_ba_opt || pow2_log_opt;
    struct timespec ts;
    long long jetzt;
    if (!an || !environ_cb) {
        t0 = 0;
        return;
    }
   clock_gettime(CLOCK_MONOTONIC, &ts);
   jetzt = (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
   if (nb)
   {
      if (letzt) { float ab = (float)(jetzt - letzt) / 1000.0f; if (ab > maxab) maxab = ab; }
      letzt = jetzt;
   }
   if (!t0) {
       t0 = jetzt;
       v = n = 0;
       maxab = 0;
       ton0 = pow2_ton_ges;
       return;
   }
   v += vis; n += nb;
   if (jetzt - t0 >= 1000000LL)
   {
       float sek = (float)(jetzt - t0) / 1e6f,
             soll = (float)vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
       struct retro_message_ext m;
       /* short enough for 640 pixels: new frames/s, longest gap, speed */
       float ton = (float)(pow2_ton_ges - ton0) / 44100.0f / sek * 100.0f;
       if (ton > 100.0f)
           ton = 100.0f;
       snprintf(buf, sizeof(buf), "%.0f fps %.0fms %.0f%% audio %.0f%%", n / sek, maxab,
                soll > 0 ? 100.0f * v / sek / soll : 0.0f, ton);
       if (pow2_log_opt && log_cb)
       {
           if (!log_sec++)
               log_game();
           /* load: emulation time per frame time, wait: waiting for the graphics thread,
            * compile: time spent in the recompiler */
           log_cb(RETRO_LOG_INFO,
                  CORE_NAME ": %us %s step %.2f load %.0f%% wait %.0f%% compile %.0f%%\n", log_sec, buf,
                  log_step(), 100.0 * gr_last, 100.0 * gr_warte, 100.0 * gr_rek);
       }
       m.msg = buf;
       m.duration = 1100;
       m.priority = 1;
       m.level = RETRO_LOG_INFO;
       m.target = RETRO_MESSAGE_TARGET_OSD;
       m.type = RETRO_MESSAGE_TYPE_STATUS;
       m.progress = -1;
       if (pow2_ba_opt)
           environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &m);
       t0 = jetzt;
       v = n = 0;
       maxab = 0;
       ton0 = pow2_ton_ges;
   }
}
/* on-screen message, called by GLideN64 while it builds the shaders */
void pow2_meldung(const char *t, unsigned ms)
{
   struct retro_message_ext m;
   if (!environ_cb || !t) return;
   m.msg = t;
   m.duration = ms;
   m.priority = 3;
   m.level = RETRO_LOG_INFO;
   m.target = RETRO_MESSAGE_TARGET_ALL;
   m.type = RETRO_MESSAGE_TYPE_NOTIFICATION;
   m.progress = -1;
   environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &m);
}

/* Wall clock split into emulation, video output and time outside of retro_run. */
static unsigned long long z2_emu, z2_video, z2_aussen, z2_ende, z2_max_aussen;
static unsigned long long z2_jetzt(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
}
/* A short DP delay makes the game start new frames earlier. This only helps if there is time left,
 * so it is switched off when the speed drops and back on after a hold time. */
int pow2_gpu_satt = 1;   /* off until the game has shown full speed */
unsigned pow2_fenster_echt;                 /* real frames in the current 120 VI window */
static int pow2_wf_n;                       /* finished windows */
static int pow2_wf_probe, pow2_wf_geprueft = -1;   /* 1 = just enabled, 2 = failed the quick check */
static double pow2_wf_teilrate;             /* > 0: the partial window already switched it off */
static void pow2_gpuwache(unsigned long long ra_us, unsigned long long wand_us)
{   /* Waiting for RetroArch alone doesn't mean it is too slow, the speed has to be low too. */
    double per = (ROM_PARAMS.systemtype == SYSTEM_PAL) ? 20000.0 : 16683.0,
           tempo = wand_us ? 120.0 * per / (double)wand_us : 1.0;
    static int an = -1;
    static unsigned halt = 5, seit, frei_start;
    static unsigned long long n_fenster;
    if (an < 0) {
        an = 1; /* the database wants it right away, so no check */
    }
   if (!an) { pow2_gpu_satt = 0; return; }
   n_fenster++; seit++;
   /* For games without a database entry: start with the short delay, switch it off if the speed is
    * too low in the first windows, later only after two slow windows in a row. */
   {
       static int wf = -1;
       static unsigned unter, rueck, frei_bei, halt_n = 2;
       static double frei_rate, satt_rate;
       /* Double the hold time if the game gets slow again soon after switching back on. */
       if (wf < 0) {
           wf = 1;
           pow2_gpu_satt = 0;
       }
      if (wf) {
         double rate = wand_us ? pow2_fenster_echt * 1e6 / (double)wand_us : 0.0;
         if (pow2_gpu_satt) satt_rate = rate; else frei_rate = rate;
         pow2_wf_n = (int)n_fenster;
         if (pow2_wf_probe == 2) {   /* failed: wait 32 windows, then 64 */
             rueck = rueck < 3 ? 4 : rueck + 1;
             halt_n = 2u << (rueck < 5 ? rueck : 5);
         }
         pow2_wf_probe = 0;
         /* the state is loaded in window 1 */
         if (pow2_wf_teilrate > 0) {
             frei_rate = pow2_wf_teilrate;
             pow2_wf_teilrate = 0;
             seit = 0;
         } /* rate from the partial window */
         if (n_fenster <= 1) {
             return;
         }
         if (!pow2_gpu_satt) {
            int nutzen = satt_rate > 0 && frei_rate >= satt_rate * 1.25;
            double grenze = (n_fenster <= 3 || nutzen) ? 0.90 : 0.95;
            unter = tempo < grenze ? unter + 1 : 0;
            /* One window below 0.78 is enough to switch it off. If it doesn't give at least 5 %
             * more frames per second, keep it off for 64 windows. */
            if ((n_fenster <= 3 && tempo < 0.60) || tempo < 0.78 || unter >= 2) {
                pow2_gpu_satt = 1;
                seit = 0;
                unter = 0;
                if (frei_bei && n_fenster - frei_bei <= 3) {
                    rueck++;
                    halt_n = 2u << (rueck < 5 ? rueck : 5);
                }
                if (satt_rate > 0 && frei_rate < satt_rate * 1.05) {
                    halt_n = 64;
                }
            }
         } else if (!(tempo >= 0.97 && seit >= halt_n && frei_rate > 0 && satt_rate > 0 &&
                      frei_rate < satt_rate * 1.05 && seit < 64) &&
                    tempo >= 0.97 && seit >= halt_n) {
             pow2_gpu_satt = 0;
             seit = 0;
             unter = 0;
             frei_bei = (unsigned)n_fenster;
             pow2_wf_probe = 1;
             pow2_wf_geprueft = -1;
         }
         return;
      }
   }
   if (n_fenster <= 3) return;   /* still starting up */   /* the first windows are always slow, ignore them */
   /* low speed counts, no matter if the CPU or the GPU is the limit */
   (void)150;
   /* After switching it on, try it for 2 windows. Without 5 % more real frames switch it off again
    * and double the lock time. */
   {
       static int probe;
       static unsigned probe_n, sperre_f = 2; /* short first lock */
       static double ruhe_rate[2], probe_sum, basis;
       double rate = wand_us ? pow2_fenster_echt * 1e6 / (double)wand_us : 0.0;
       if (pow2_gpu_satt) {
           ruhe_rate[0] = ruhe_rate[1];
           ruhe_rate[1] = rate;
       }
      if (probe) {
         probe_sum += rate;
         if (tempo < 0.95 || ++probe_n >= 2) {
            double pr = probe_sum / (probe_n ? probe_n : 1);
            if (tempo >= 0.95 && probe_n >= 2 && pr >= basis * 1.05) { probe = 0; sperre_f = 2;
            } else {
                probe = 0;
                pow2_gpu_satt = 1;
                seit = 0;
                halt = sperre_f;
                sperre_f = sperre_f < 20 ? sperre_f * 2 : 40;
            }
         }
         return;
      }
      if (n_fenster == 4 && pow2_gpu_satt && !probe) {   /* try it once right after the start */
          pow2_gpu_satt = 0;
          seit = 0;
          probe = 1;
          probe_n = 0;
          probe_sum = 0;
          basis = ruhe_rate[1] > 0 ? ruhe_rate[1] : rate;
          return;
      }
      if (!pow2_gpu_satt && tempo < 0.95) { pow2_gpu_satt = 1; seit = 0;
      } else if (pow2_gpu_satt && tempo >= 0.97 &&
                 (seit >= halt ||
                  (n_fenster <= 6 &&
                   ++frei_start >= 2))) { /* two windows at full speed are enough after the start */
          pow2_gpu_satt = 0;
          seit = 0;
          probe = 1;
          probe_n = 0;
          probe_sum = 0;
          basis = (ruhe_rate[0] > 0 && ruhe_rate[1] > 0) ? (ruhe_rate[0] + ruhe_rate[1]) / 2 : ruhe_rate[1];
      }
   }
}
static void pow2_wf_teil(unsigned vi, unsigned echt)
{   /* Decide after 60 VIs of the first window, so a slow game doesn't lose audio for the whole window. */
   static int an = -1;
   if (an < 0) { an = 2; /* 2 = after every switch */ }
   /* every 15 VIs up to 105 */
   if (!an || !(pow2_wf_n == 1 || (an == 2 && pow2_wf_probe == 1)) || vi < 60 || vi > 105 ||
       (int)vi < pow2_wf_geprueft || pow2_gpu_satt)
       return;
   pow2_wf_geprueft = (int)vi + 15;
   {
      unsigned long long wand = z2_emu + z2_video + z2_aussen;
      double per = (ROM_PARAMS.systemtype == SYSTEM_PAL) ? 20000.0 : 16683.0,
             tempo = wand ? vi * per / (double)wand : 1.0, rate = wand ? echt * 1e6 / (double)wand : 0.0;
      if (tempo < 0.85) {
          pow2_gpu_satt = 1;
          pow2_wf_teilrate = rate > 0 ? rate : 0.1;
          if (pow2_wf_probe == 1)
              pow2_wf_probe = 2;
      }
   }
}
void pow2_zeit2_bericht(void)
{
   { extern unsigned long long pow2_z3_eigen_us, pow2_z3_ra_us, pow2_z3_n;
     pow2_gpuwache(pow2_z3_ra_us, z2_emu + z2_video + z2_aussen);
     pow2_z3_eigen_us = pow2_z3_ra_us = pow2_z3_n = 0; }
   z2_emu = z2_video = z2_aussen = z2_max_aussen = 0;
}

extern unsigned pow2_vi_seit;   /* defined at retro_return */
void retro_run (void)
{
    static bool updated = false;
    unsigned long long z2_t0 = z2_jetzt(), z2_t1;
    if (z2_ende) {
        unsigned long long d = z2_t0 - z2_ende;
        z2_aussen += d;
        if (d > z2_max_aussen)
            z2_max_aussen = d;
    }

    libretro_swap_buffer = false;

    // Between frames, on the emulation thread's OS thread: foir applies its live options here
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
       update_variables(false);

    /* Hold the emulation while the pipelines of the last session are built and show the progress.
     * With a warm Vulkan cache this takes a fraction of a second. 90 s at most. */
    {
        extern int pow2_pipevorab_offen(unsigned *gesamt, void *r) __attribute__((weak));
        static unsigned long long pv_t0;
        unsigned ges = 0; int offen = pow2_pipevorab_offen ? pow2_pipevorab_offen(&ges, NULL) : 0;
        if (offen > 0 && ges > 0) {
            unsigned long long jetzt = z2_jetzt();
            if (!pv_t0) pv_t0 = jetzt;
            if (jetzt - pv_t0 < 90000000ull) {
                if (jetzt - pv_t0 > 300000ull && environ_cb) {   /* don't show it for cache hits */
                    /* offen can be larger than ges */
                    static char t[64];
                    struct retro_message_ext m;
                    int pct = (int)(100u * (ges - ((unsigned)offen > ges ? ges : (unsigned)offen)) / ges);
                    snprintf(t, sizeof(t), "Compiling shaders... %d%%", pct);
                    m.msg = t;
                    m.duration = 500;
                    m.priority = 4;
                    m.level = RETRO_LOG_INFO;
                    m.target = RETRO_MESSAGE_TARGET_OSD;
                    m.type = RETRO_MESSAGE_TYPE_PROGRESS;
                    m.progress = (int8_t)pct;
                    environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &m);
                }
                video_cb(NULL, pow2_gl_w(), pow2_gl_h(), 0);
                { struct timespec a = { 0, 16000000L }; nanosleep(&a, NULL); }
                z2_ende = z2_jetzt();
                return;
            }
        }
        if (pv_t0) { pv_t0 = 0; }
    }

    co_switch(game_thread);
    z2_t1 = z2_jetzt(); z2_emu += z2_t1 - z2_t0;
    unsigned vis_ = pow2_vi_seit ? pow2_vi_seit : 1; pow2_vi_seit = 0;   /* VIs in this retro_run */
    {
        extern void pow2_cpodyn_regler(unsigned vis, unsigned long long emu_us);
        pow2_cpodyn_regler(vis_, z2_t1 - z2_t0);
    }
    /* With VI bundling retro_run returns when a new frame is ready, so the frames don't line up
     * with the VI grid. Return at anchor + VIs * period instead. More than 2 VIs late or 8 VIs
     * early sets a new anchor. */
    {
        static unsigned long long anker, vi_sum, per, n;
        if (!per) per = ROM_PARAMS.systemtype == SYSTEM_PAL ? 20000ull : 16683ull;
        {
            unsigned long long jetzt = z2_jetzt(), ziel;
            vi_sum += vis_; ziel = anker + vi_sum * per;
            if (!anker || jetzt > ziel + 2 * per || ziel > jetzt + 8 * per) { anker = jetzt; vi_sum = 0; }
            else {
                /* After a slow phase the audio buffer would never fill up again at exactly 100 %
                 * speed. Below 50 % fill, sleep up to 8 % less and move the anchor along. */
                {
                    if (pow2_audio_cb_ok && pow2_audio_occ < 50 && ziel > jetzt) {
                        unsigned long long kurz = per * vis_ * 8 / 100;
                        if (kurz > ziel - jetzt) kurz = ziel - jetzt;
                        anker -= kurz; ziel -= kurz;
                    }
                }
                if (ziel > jetzt) {   /* sleep to an absolute time, signals don't matter then */
                    struct timespec a = { (time_t)(ziel / 1000000ull), (long)((ziel % 1000000ull) * 1000ull) };
                    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &a, NULL) == EINTR) ;
                    pow2_rdplast_schlaf += ziel - jetzt;
                }
            }
            pow2_vt_ziel = anker + vi_sum * per; pow2_vt_per = per;
            /* The emulated RDP is infinitely fast, so a game may start more frames than can be drawn
             * and everything slows down, including the audio. Delay the full sync when the speed
             * drops, like a real console with an overloaded RDP: fewer frames, but VI and audio at
             * full speed. */
            {
                static int rl = -1;
                static unsigned long long rl_t0, rl_vi, rl_s0, rl_start;
                static double rl_q;
                if (rl < 0) { rl = 2;   pow2_rdplast_modus = 2; }
                if (rl == 1) {
                    unsigned long long t = z2_jetzt();
                    if (!rl_start) rl_start = t;
                    if (!rl_t0) {
                        rl_t0 = t;
                        rl_vi = 0;
                        rl_s0 = pow2_rdplast_schlaf;
                    }
                    rl_vi += vis_;
                    if (rl_vi >= 12 && t > rl_t0) {
                        double wand = (double)(t - rl_t0), tempo = (double)(rl_vi * per) / wand,
                               luft = (double)(pow2_rdplast_schlaf - rl_s0) / wand;
                        if (t - rl_start < 5000000ull) rl_q = 0;
                        else if (tempo < 0.97) rl_q += (0.97 - tempo) * 256.0;
                        else if (tempo >= 0.995 && luft > 0.08) rl_q -= 26.0;
                        if (rl_q < 0) rl_q = 0; if (rl_q > 512) rl_q = 512;
                        pow2_rdplast_q8 = (unsigned)rl_q;
                        rl_t0 = t;
                        rl_vi = 0;
                        rl_s0 = pow2_rdplast_schlaf;
                    }
                }
                /* Lower limit for the frame period in VIs (rl2_p, <= 1 is off). It rises when the
                 * speed drops and goes back down when there is time left. */
                else if (rl >= 2) {
                    static unsigned rl2_vi, rl2_b0, rl2_m0;
                    /* rl2_tg = smoothed speed */
                    static double rl2_p, rl2_pist = 2.0, rl2_k = 1.0, rl2_tg = 1.0, rl2_lg;
                    static unsigned long long rl2_t0, rl2_s0, rl2_start;
                    unsigned long long t = z2_jetzt();
                    if (!rl2_start) rl2_start = t;
                    if (!rl2_t0) {
                        rl2_t0 = t;
                        rl2_vi = 0;
                        rl2_s0 = pow2_rdplast_schlaf;
                        rl2_b0 = pow2_echt_ges;
                        rl2_m0 = pow2_rdplast_m;
                    }
                    rl2_vi += vis_;
                    if (rl2_vi >= 12 && t > rl2_t0) {
                        double wand = (double)(t - rl2_t0), tempo = (double)(rl2_vi * per) / wand,
                               luft = (double)(pow2_rdplast_schlaf - rl2_s0) / wand, aus;
                        unsigned b = pow2_echt_ges - rl2_b0, m = pow2_rdplast_m - rl2_m0;
                        if (b) { rl2_pist += 0.3 * ((double)rl2_vi / b - rl2_pist);
                                 if (m) { rl2_k += 0.2 * ((double)m / b - rl2_k); if (rl2_k < 1.0) rl2_k = 1.0; } }
                        rl2_tg += 0.5 * (tempo - rl2_tg);
                        /* start from the current limit, and raise it by at most 0.5 VI */
                        /* Regulate by the idle time: enough of it lowers the limit (more frames).
                         * Only raise it if there is no idle time and the speed is low. */
                        rl2_lg += 0.3 * (luft - rl2_lg);
                        if (t - rl2_start < 5000000ull) {
                            rl2_p = 0;
                            rl2_tg = 1.0;
                            rl2_lg = 0.0;
                        }
                        /* audio buffer almost empty, react at once */
                        int tonnot;
                        tonnot = 0;
                        /* at full speed the buffer fills up by itself */
                        if (tonnot && rl2_tg >= 0.99) tonnot = 0;
                        /* check if the limit helped, otherwise take it back and wait */
                        static int rw_occ0; static unsigned long long rw_t, rw_sperre = 4000000ull, rw_bis;
                        if (rw_t && t - rw_t >= 1500000ull) {
                            if (pow2_audio_occ < 30 && pow2_audio_occ < rw_occ0 + 10) {
                                rl2_p = 0;
                                rw_bis = t + rw_sperre;
                                if (rw_sperre < 32000000ull)
                                    rw_sperre *= 2;
                            } else rw_sperre = 4000000ull;
                            rw_t = 0; }
                        if (tonnot && t < rw_bis) tonnot = 0;
                        /* only limit the frame rate when RetroArch really waits for the GPU */
                        static int rl2_gt = -1;
                        static double rl2_gtw, rl2_ga;
                        static unsigned long long rl2_r0;
                        int gpu_ok;
                        { extern unsigned long long pow2_z3_ra_us;
                          if (rl2_gt < 0) { rl2_gt = 8;   rl2_gtw = 8 / 100.0; }
                          /* the counter is reset once per window, so avoid an underflow */
                          { unsigned long long ra = pow2_z3_ra_us, d = ra >= rl2_r0 ? ra - rl2_r0 : ra;
                            rl2_ga += 0.3 * ((double)d / wand - rl2_ga); rl2_r0 = ra; } }
                        gpu_ok = !rl2_gt || rl2_ga >= (rl2_p > 1.0 ? 0.5 * rl2_gtw : rl2_gtw);
                        if (!(t - rl2_start < 5000000ull))
                            if (!gpu_ok) {
                                if (rl2_p > 1.0) {
                                    rl2_p -= 0.5;
                                    if (rl2_p <= 1.05)
                                        rl2_p = 0;
                                }
                            }
                            /* tempo: don't raise it for a short drop that is already over */
                            else if (tonnot || (rl2_tg < 0.97 && tempo < 0.97 && rl2_lg < 0.20)) {
                                double basis = rl2_p > 1.0 ? rl2_p : rl2_pist;
                                rl2_p = basis + 0.25;
                                if (rl2_p > 2.5)
                                    rl2_p = 2.5;
                                /* start the check */
                                if (tonnot && !rw_t) {
                                    rw_t = t;
                                    rw_occ0 = pow2_audio_occ;
                                }
                            } else if (rl2_p > 1.0 && rl2_lg > 0.20 + 0.04) {
                                rl2_p -= rl2_p * 0.5 * (rl2_lg - 0.20);
                                if (rl2_p <= 1.05)
                                    rl2_p = 0;
                            } else if (rl2_p > 1.0 && !tonnot && rl2_tg >= 0.98 &&
                                       (!pow2_audio_cb_ok || pow2_audio_occ >= 60)) {
                                rl2_p -= 0.25;
                                if (rl2_p <= 1.05) {
                                    rl2_p = 0;
                                }
                            }
                        aus = rl2_p;
                        pow2_rdplast_q8 = aus > 1.0 ? (unsigned)(aus * 256.0 / rl2_k) : 0;
                        rl2_t0 = t;
                        rl2_vi = 0;
                        rl2_s0 = pow2_rdplast_schlaf;
                        rl2_b0 = pow2_echt_ges;
                        rl2_m0 = pow2_rdplast_m;
                    }
                }
            }
            n++;
        }
    }

#ifdef HAVE_GLIDEN64
    /* the new frame is still in the graphics thread, a dupe would block for 40-50 ms */
    if (!libretro_swap_buffer && pow2_vn_unterwegs && pow2_vn_unterwegs())
        pow2_vn_takt_da = 1;
    if (pow2_vn_takt_da) {   /* the frame is almost done, better wait a bit than show it one VI later */
        extern int pow2_glf_vi_still(void) __attribute__((weak));
        int w_ = 0;
        pow2_vn_takt_da = 0;
        /* up to ~25 ms, a repeated frame would cost more */
        while (w_++ < 80 && pow2_vn_bereit && !pow2_vn_bereit() && pow2_glf_vi_still && pow2_glf_vi_still()) {
            struct timespec p_ = { 0, 250000L };
            nanosleep(&p_, NULL);
        }
    }
    /* only a dupe, don't touch GLideN64 */
    extern int pow2_vi_ausgelassen;
    extern int pow2_glf_vi_still(void) __attribute__((weak));
    int vi_still_ = 0;
    /* only output while the graphics thread is idle */
    {
        extern int pow2_glf_einholen(int);
        vi_still_ = pow2_vi_ausgelassen && !libretro_swap_buffer && pow2_glf_vi_still && pow2_glf_vi_still();
        if (!vi_still_ && !(pow2_vn_bereit && !libretro_swap_buffer && pow2_vn_bereit()))
            pow2_glf_einholen(0);
    }
    static unsigned gl_vi, gl_neu, gl_vi_ges, gl_echt;   /* new frames per 120 VIs */
    bool neu;
    if (libretro_swap_buffer && pow2_vn_ueberholt) pow2_vn_ueberholt();
    neu = libretro_swap_buffer && pow2_vk_present(video_cb);
    {
        extern int pow2_glf_frei3(void) __attribute__((weak));
        pow2_nb_weg = pow2_glf_frei3 && pow2_glf_frei3() ? neu : -1;
    }
    if (!neu && pow2_vn_nimm && pow2_vn_nimm()) {   /* the frame is already in the Vulkan thread, just show it */
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, pow2_gl_w(), pow2_gl_h(), 0);
        {
            extern void gliden64_vulkan_nach_bitte(void) __attribute__((weak));
            if (gliden64_vulkan_nach_bitte)
                gliden64_vulkan_nach_bitte();
        }
        pow2_vn_frei();
        neu = true;
        pow2_nb_weg = pow2_nb_weg < 0 ? -1 : 2;
    }
    if (neu) {
        extern unsigned pow2_vn_org_zeig __attribute__((weak));
        pow2_zeig_org = pow2_nb_weg == 2         ? pow2_vn_org_zeig
                        : gfx_info.VI_ORIGIN_REG ? (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu)
                                                 : 0;
    }
    {   /* the old frame is out, now do the delayed swap. It is shown on the next VI. */
        extern int pow2_vn_spaeter;
        extern void gli_VI_UpdateScreen(void);
        extern void pow2_vn_haupt(void) __attribute__((weak));
        if (pow2_vn_spaeter) {
            pow2_vn_spaeter = 0;
            libretro_swap_buffer = false;
            gli_VI_UpdateScreen();
            if (libretro_swap_buffer && pow2_vn_haupt)
                pow2_vn_haupt();
            libretro_swap_buffer = false;
        }
    }
    if (!neu)
    {
        {   extern int gliden64_vulkan_dupe(void) __attribute__((weak));   /* show a frame that is still pending */
            if (!vi_still_ && gliden64_vulkan_dupe && gliden64_vulkan_dupe())
                video_cb(RETRO_HW_FRAME_BUFFER_VALID, pow2_gl_w(), pow2_gl_h(), 0);
            else
                video_cb(NULL, pow2_gl_w(), pow2_gl_h(), 0);   /* dupe with the real frame size */
        }
    }
    {
        unsigned long long t = z2_jetzt();
        z2_video += t - z2_t1;
        z2_ende = t;
    }
    /* only real new frames (VI origin changed) */
    gl_vi += vis_;
    {
        int nb_ = pow2_gl_neues_bild();
        int ne_ = pow2_gl_echtes_bild(nb_);
        gl_neu += nb_;
        gl_echt += ne_;
        if (ne_) {
            pow2_echt_ges++;
        }
        pow2_bildanzeige(vis_, ne_);
    } /* real frames only */
    {
        extern void pow2_tf_summe(unsigned) __attribute__((weak));
        if (pow2_tf_summe)
            pow2_tf_summe(gl_vi_ges + gl_vi);
    }
    pow2_wf_teil(gl_vi, gl_echt);
    if (gl_vi >= 120) {
        gl_vi_ges += gl_vi;
        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts); /* input reads per window */
            pow2_fenster_echt = gl_echt;
            pow2_zeit2_bericht();
            {
                extern void pow2_tf_bericht(void) __attribute__((weak));
                if (pow2_tf_bericht)
                    pow2_tf_bericht();
            }
        }
        gl_vi = gl_neu = gl_echt = 0;
    }
    return;
#endif
    if (libretro_swap_buffer)
        present_frame();
    else
        video_cb(NULL, video_width, video_height, 0); // dupe: foir held the last frame
    {
        unsigned long long t = z2_jetzt();
        z2_video += t - z2_t1;
        z2_ende = t;
    }
}

void retro_reset (void)
{
    { extern int pow2_glf_einholen(int); pow2_glf_einholen(0); }
    pow2_ein_gen++;
    CoreDoCommand(M64CMD_RESET, 0, (void*)0);
}

void *retro_get_memory_data(unsigned type)
{
    switch (type)
    {
        case RETRO_MEMORY_SYSTEM_RAM: return g_dev.rdram.dram;
        case RETRO_MEMORY_TRANSFERPAK:
        case RETRO_MEMORY_DD:
        case RETRO_MEMORY_SAVE_RAM:   return &saved_memory;
    }
    return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
    switch (type)
    {
        case RETRO_MEMORY_SYSTEM_RAM:  return RDRAM_MAX_SIZE;
        case RETRO_MEMORY_TRANSFERPAK:
        case RETRO_MEMORY_DD:
        case RETRO_MEMORY_SAVE_RAM:    return sizeof(saved_memory);
    }

    return 0;
}

#define POW2_SER_ROH (16788288 + 1024 + 4 + 4096)
#define POW2_SER_BLOCK 16384   /* block size of the RetroArch statestream */
size_t retro_serialize_size (void)
{
    size_t n = (POW2_SER_ROH + POW2_SER_BLOCK - 1) / POW2_SER_BLOCK * POW2_SER_BLOCK;
    return n;
}

bool retro_serialize(void *data, size_t size)
{
    { extern int pow2_glf_einholen(int); pow2_glf_einholen(0); }
   if (initializing)
      return false;

   retro_savestate_complete = false;
   retro_savestate_result = 0;
   if (data && size > POW2_SER_ROH)
      memset((char *)data + POW2_SER_ROH, 0, size - POW2_SER_ROH);   /* clear the padding */

   savestates_set_job(savestates_job_save, savestates_type_m64p, data);

   while (!retro_savestate_complete)
   {
      co_switch(game_thread);
   }

   return !!retro_savestate_result;
}

bool retro_unserialize(const void *data, size_t size)
{
   /* States from other N64 cores (parallel_n64) can have the same header but are shorter. Loading one
    * would crash, so start the game without it. */
   if (!data || size < POW2_SER_ROH || memcmp(data, "M64+SAVE", 8) != 0)
      return false;

    { extern int pow2_glf_einholen(int); pow2_glf_einholen(0); }
   if (initializing)
      return false;

   pow2_ein_gen++;         /* read the pad again after loading a state */
   { extern void pow2_ton_reset(void); pow2_ton_reset(); }   /* drop old audio */
   retro_savestate_complete = false;
   retro_savestate_result = 0;

   savestates_set_job(savestates_job_load, savestates_type_m64p, data);

   while (!retro_savestate_complete)
   {
      co_switch(game_thread);
   }

   return true;
}

//Needed to be able to detach controllers for Lylat Wars multiplayer
//Only sets if controller struct is initialised as addon paks do.
void retro_set_controller_port_device(unsigned in_port, unsigned device) {
    if (in_port < 4){
        switch(device)
        {
            case RETRO_DEVICE_NONE:
               if (controller[in_port].control){
                   controller[in_port].control->Present = 0;
                   break;
               } else {
                   pad_present[in_port] = 0;
                   break;
               }

            case RETRO_DEVICE_JOYPAD:
            default:
               if (controller[in_port].control){
                   controller[in_port].control->Present = 1;
                   break;
               } else {
                   pad_present[in_port] = 1;
                   break;
               }
        }
    }
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_cheat_reset(void)
{
    cheat_delete_all(&g_cheat_ctx);
}

void retro_cheat_set(unsigned index, bool enabled, const char* codeLine)
{
    char name[256];
    m64p_cheat_code mupenCode[256];
    int matchLength=0,partCount=0;
    uint32_t codeParts[256];
    int cursor;

    //Generate a name
    sprintf(name, "cheat_%u",index);

    //Break the code into Parts
    for (cursor=0;;cursor++)
    {
        if (ISHEXDEC){
            matchLength++;
        } else {
            if (matchLength){
               char codePartS[matchLength];
               strncpy(codePartS,codeLine+cursor-matchLength,matchLength);
               codePartS[matchLength]=0;
               codeParts[partCount++]=strtoul(codePartS,NULL,16);
               matchLength=0;
            }
        }
        if (!codeLine[cursor]){
            break;
        }
    }

    //Assign the parts to mupenCode
    for (cursor=0;2*cursor+1<partCount;cursor++){
        mupenCode[cursor].address=codeParts[2*cursor];
        mupenCode[cursor].value=codeParts[2*cursor+1];
    }

    //Assign to mupenCode
    cheat_add_new(&g_cheat_ctx, name, mupenCode, partCount / 2);
    cheat_set_enabled(&g_cheat_ctx, name, enabled);
}

/* VI bundling: GLideN64 swaps on every VI, even without a new frame, and every video_cb waits for
 * the GPU. Stay in the same retro_run until there is a new frame or POW2_VIBUENDELMAX VIs have
 * passed. Input and audio still run on every VI. pow2_vi_seit counts the VIs since the last return. */
unsigned pow2_vi_seit;
int pow2_vb_opt;   /* core option vi-buendel */
static int vb_ruhe;   /* 1 = no display list for a while, don't bundle */
/* Micro turbo: use a lower CountPerOp while the game is loading and sends no graphics tasks.
 * Decided per emulated VI, back to normal with the next graphics task. */
int pow2_mt_an = -1;
static int mt_turbo; static unsigned mt_basis, mt_n, mt_sperre, mt_ohne, mt_vi, mt_ring[16], mt_ri;
static unsigned mt_start;   /* VIs without a graphics task before it starts */
static unsigned long long mt_dl_a, mt_pi_a; static double mt_pi_mittel;
static void mt_zurueck_g(const char *grund)
{
    extern volatile unsigned pow2_cpo_wunsch;
    extern unsigned pow2_cpo_v;
    mt_turbo = 0;
    /* one line per use */
    pow2_cpo_wunsch = (pow2_cpo_v == mt_basis) ? 0 : 200 + mt_basis;
} /* already at the base step, clear the request */
void pow2_mt_gfx(void) { if (mt_turbo) { mt_zurueck_g("gfx"); } }
/* Turbo for frame rate drops: T is the usual distance between graphics tasks. If some of the last
 * tasks took longer and there is CPU time left, use a lower CountPerOp. Stops when the load gets
 * too high, when it doesn't help or after 600 VIs. */
#define ET_BODEN 2u   /* lowest step in quarters */
#define ET_EL0 0.9    /* load increase per step, start value */
static int et_turbo; static unsigned et_ring[128], et_ri, et_basis, et_takt, et_n, et_m, et_mu, et_sperre;
static unsigned et_akt, et_seit,
    et_zurueck; /* current offset in quarters, VIs since the last change, steps taken back */
static unsigned et_ein, et_voll, et_vi_turbo;   /* reasons for stopping: load, no effect, scene change */
static unsigned et_soll, et_bo, et_plat, et_rp, et_rpn, et_rpvi, et_pfs, et_pfn, et_w1, et_nl, et_tsp, et_s0;
static unsigned et_khv;   /* VI of the last speed drop that was ignored */
static unsigned et_fl;    /* 1 = already tried with one quarter, 2 = running with it */
static double et_el = ET_EL0, et_l0;
static unsigned et_ueber(unsigned letzte, unsigned T)
{
    unsigned k, n = 0;
    for (k = 1; k <= letzte; k++) {
        unsigned a = et_ring[(et_ri - k) & 127];
        n += a > T && a <= 8u;
    }
    return n;
}
static unsigned et_vs, et_vn, et_ds, et_dn;   /* sum and number of the task distances before and during the turbo */
static unsigned et_fs, et_fn, et_afs, et_afn, et_probe, et_tiefer;   /* distances since the last change and before it */
static unsigned gr_k_q, gr_k_n, et_kszene; static double gr_k_leer;   /* locked until the scene changes */
static unsigned et_bow;
/* convert to real time */
#define ET_FSE ((gr_tempo < 1.0 && gr_tempo > 0.5) ? (unsigned)((double)et_fs / gr_tempo + 0.5) : et_fs)
/* 1 = the average is at least 10 % better, or on the usual distance and 3 % better */
static int et_besser(unsigned fs, unsigned fn, unsigned vs, unsigned vn)
{
   if (!fn || !vn) return 0;
   if ((unsigned long long)fs * vn * 10 <= (unsigned long long)vs * fn * 9) return 1;
   return (unsigned long long)fs * 100 <= (unsigned long long)fn * et_takt * 103 &&
          (unsigned long long)fs * vn * 100 <= (unsigned long long)vs * fn * 97;
}
/* first check: at least 4 % shorter distance */
static int et_wirkt(unsigned fs, unsigned fn, unsigned vs, unsigned vn)
{
   return fn && vn && (unsigned long long)fs * vn * 100 <= (unsigned long long)vs * fn * 96;
}
/* learn how much the load rises per step, et_s0/et_l0 = step and load before the change */
static void et_lerne(unsigned b)
{
   const double g = (double)et_s0 / b - 1.0;
   if (g > 0.01 && et_l0 > 0.05 && gr_rek <= 0.05) {
       double m = (gr_last / et_l0 - 1.0) / g;
       if (m < 0.5)
           m = 0.5;
       if (m > 1.2)
           m = 1.2;
       et_el = 0.5 * et_el + 0.5 * m;
   }
}
/* The average distance is between two whole VIs: the game runs unlocked and gains from every
 * quarter, so trying a higher step only costs frames. */
static int et_gemischt(void)
{
   const unsigned c = et_fn ? (unsigned)((unsigned long long)et_fs * 100 / et_fn) % 100 : 0;
   return c >= 8 && c <= 92;
}
static void et_setze(unsigned akt)
{
   extern volatile unsigned pow2_cpo_wunsch;
   et_s0 = et_basis - et_akt;
   et_l0 = gr_last;
   et_akt = akt;
   et_soll = et_basis - akt;
   pow2_cpo_wunsch = 200 + et_soll;
   et_seit = et_fs = et_fn = 0;
}
static void et_schluss(int g, unsigned sperre)
{
   extern volatile unsigned pow2_cpo_wunsch;
   et_turbo = 0;
   et_sperre = sperre;
   et_probe = et_rp = 0;
   et_akt = 0;
   et_soll = et_basis;
   pow2_cpo_wunsch = 200 + et_basis;
}
static void pow2_et_fix(unsigned abst)
{
   extern volatile unsigned pow2_cpo_wunsch;
   const unsigned b = et_basis - et_akt;   /* current step */
   int voll;
   et_n++;
   et_vi_turbo++;
   et_seit++;
   if (abst && abst <= 8) {
       et_m++;
       et_mu += abst > et_takt;
       et_ds += abst;
       et_dn++;
       if (et_seit > 15) {
           et_fs += abst;
           et_fn++;
       }
   }
   if (pow2_cpo_wunsch) return;
   /* 1. too slow: one quarter back (time spent recompiling doesn't count) */
   if (et_seit > 30 && gr_rek <= 0.10 &&
       (gr_tempo < (et_akt >= 2 ? 0.91 : 0.90) || (et_akt >= 2 && gr_last >= 0.97))) {
       const int cpu = gr_last >= 0.85;   /* otherwise the CPU had time left and the step isn't the reason */
       if (!cpu && et_akt == 1) {   /* ignore a short drop */
           if (!et_khv || mt_vi - et_khv > 600u)
               et_khv = mt_vi;
           if (mt_vi - et_khv <= 90u)
               return;
       }
       et_probe = et_rp = 0;
       et_zurueck++;
       et_tsp = mt_vi + (300u << et_bo);
       if (et_akt >= 2)
           et_setze(et_akt - 1);
       else {
           unsigned s = cpu ? 90u << et_bo : 90u;
           if (cpu) {
               if (et_n < 600) {
                   if (et_bo < 5)
                       et_bo++;
               } else
                   et_bo = 0;
           }
           et_schluss(0, s);
       }
      return; }
   /* 2. trying a higher step: clearly worse means the low one was needed */
   if (et_rp && et_seit >= 30 && et_fn >= 6 &&
       (unsigned long long)ET_FSE * et_pfn * 100 >= (unsigned long long)et_pfs * et_fn * 125) {
       et_rp = 0;
       et_vs = ET_FSE;
       et_vn = et_fn;
       if (et_rpn < 3)
           et_rpn++;
       et_rpvi = et_n + (600u << et_rpn);
       et_setze(et_akt + 1);
       return;
   }
   voll = (et_seit >= 90 && et_fn >= 16) || (et_seit >= 240 && et_fn >= 6);
   if (!voll) return;
   if (et_rp) { et_rp = 0;
       if (et_besser(et_pfs, et_pfn, ET_FSE, et_fn)) {
           et_vs = ET_FSE;
           et_vn = et_fn;
           if (et_rpn < 3)
               et_rpn++;
           et_rpvi = et_n + (600u << et_rpn);
           et_setze(et_akt + 1);
       } else if (!et_akt) {
           et_bo = 0;
           et_schluss(2, 0);
       } else {
           et_rpn = 0;
           et_rpvi = et_n + 600;
           et_fs = et_fn = 0;
       }
      return; }
   if (et_probe) { et_probe = 0;
      if (!et_besser(ET_FSE, et_fn, et_afs, et_afn)) { et_plat = et_akt - 1; et_setze(et_akt - 1);
      } else {
          et_lerne(b);
          et_fs = et_fn = 0;
      }
      return; }
   if (!et_w1) {   /* compare with the 32 distances before the turbo until it works once */
       if (et_besser(ET_FSE, et_fn, et_vs, et_vn) || et_wirkt(ET_FSE, et_fn, et_vs, et_vn)) {
           et_w1 = 1;
           et_bow = 0;
           if (et_fl == 2)
               et_tsp = mt_vi + 300u;   /* stay here for a while before going lower */
           et_lerne(b);
           et_fs = et_fn = 0;
       } else if (!et_nl && et_fl != 2 && gr_k_leer < 0.15 && b > ET_BODEN && (!et_plat || et_akt < et_plat) &&
                  gr_tempo >= 0.97 && gr_lmax * (1.0 + et_el / (b - 1)) <= 0.90) {
           et_nl = 1;
           et_setze(et_akt + 1);
       } else if (!et_fl && et_akt >= 2) {   /* no effect, try it with one quarter */
           et_fl = 2;
           et_setze(1);
       } else {
           unsigned s = 300u << et_bow;
           if (et_bow < 4)
               et_bow++;
           et_kszene = 1;
           et_schluss(1, s);
       }
      return; }
   /* 3. time for the next try with a higher step */
   if (et_n >= et_rpvi) {
       if (et_gemischt())
           et_rpvi = et_n + 600;
       else {
           et_pfs = ET_FSE;
           et_pfn = et_fn;
           et_rp = 1;
           et_setze(et_akt - 1);
           return;
       }
   }
   /* 4. go one step lower and check it */
   if (gr_k_leer < 0.15 && b > ET_BODEN && et_fs * 10 > et_fn * 11 * et_takt &&
       (!et_plat || et_akt < et_plat) && mt_vi >= et_tsp && gr_tempo >= 0.97 &&
       gr_lmax * (1.0 + et_el / (b - 1)) <= 0.90) {
       et_afs = ET_FSE;
       et_afn = et_fn;
       et_tiefer++;
       et_probe = 1;
       et_setze(et_akt + 1);
       return;
   }
   if (et_fn > 60) et_fs = et_fn = 0;
}
static unsigned gh_z, gh_pruef, gh_sp, gh_bo, gh_h, gh_q, gh_rvi, gh_r, gh_start; static double gh_t0, gh_l0;
static double gh_b0;
static double gh_bild(void)   /* real frames per VI: speed / average distance of the last 32 */
{
    unsigned k, ms = 0, mn = 0;
    for (k = 1; k <= 32; k++) {
        unsigned a = et_ring[(et_ri - k) & 127];
        if (a && a <= 8) {
            ms += a;
            mn++;
        }
    }
    return ms ? gr_tempo * mn / (double)ms : 0.0;
}
static int pow2_gr_hoch(void)   /* 1 = request set */
{
   extern volatile unsigned pow2_cpo_wunsch; extern unsigned pow2_cpo_v, pow2_cpo_h;
   const unsigned s = pow2_cpo_v ? pow2_cpo_v : pow2_cpo_h ? 2 * pow2_cpo_h : 4 * g_dev.r4300.cp0.count_per_op;
   const int gueltig = gr_rek <= 0.10 && mt_ohne < 6 && gr_tempo <= 1.15, gast = gh_start && s < gh_start;
   if (mt_vi < 240 || pow2_cpo_wunsch) return 0;   /* the step from the database is set after 180 VIs */
   if (!gh_start) gh_start = s;
   if (gh_pruef) { if (mt_vi < gh_pruef) return 0;
      gh_pruef = 0;
      if (gueltig && !(gh_b0 > 0.0 && (gh_bild() >= 1.03 * gh_b0 ||
                                       (gh_t0 < 0.90 && gr_tempo >= 0.90 && gh_bild() >= 0.97 * gh_b0)))) {
          const unsigned sp = 600u << gh_bo;
          gh_h -= gh_q;
          gh_sp = mt_vi + sp;
          if (gh_bo < 4)
              gh_bo++;
          et_soll = s - gh_q;
          pow2_cpo_wunsch = 200 + et_soll;
          return 1;
      }
      gh_bo = 0;
      gh_rvi = mt_vi + 600;
      return 0;
   }
   if (pow2_wf_probe) {   /* the test in pow2_gpuwache itself slows it down, that's no reason to go up */
       gh_z = 0;
       return 0;
   }
   if (gueltig && gr_last >= 0.90 && gr_tempo < 0.90)
       gh_z++;   /* also above the initial step */
   else if (gh_z)
       gh_z--;
   if (s < 12 && mt_vi >= gh_sp && gh_bild() > 0.0 &&
       (gh_z >= (gast ? 60u : 120u) || (gh_z >= 30 && gr_tempo < 0.75))) {
       gh_q = (gr_tempo < 0.75 && s + 2 <= 12) ? 2 : 1;
       gh_t0 = gr_tempo;
       gh_l0 = gr_last;
       gh_b0 = gh_bild();
       gh_h += gh_q;
       gh_z = 0;
       gh_pruef = mt_vi + 150;
       et_soll = s + gh_q;
       pow2_cpo_wunsch = 200 + et_soll;
       return 1;
   }
   if (gh_h && mt_vi >= gh_rvi && s > 2 && gr_tempo >= 0.98 && gr_lmax * s <= 0.85 * (s - 1)) {
       gh_h--;
       if (gh_r < 3)
           gh_r++;
       gh_rvi = mt_vi + (600u << gh_r);
       et_soll = s - 1;
       pow2_cpo_wunsch = 200 + et_soll;
       return 1; }
   return 0;
}
static void pow2_et_vi(unsigned abst)
{
   extern volatile unsigned pow2_cpo_wunsch; extern unsigned pow2_cpo_v, pow2_cpo_h;
   /* scene change: learn the timing again and stop the turbo */
   if (abst >= 30) {   /* scene change: learn the timing again, stop the turbo and clear its locks */
       if (et_turbo && !mt_turbo && !pow2_cpo_wunsch)
           et_schluss(2, 0);
       else if (et_turbo) {
           et_turbo = 0;
           et_akt = 0;
           et_soll = et_basis;
       }
       et_ri = 0;
       et_bo = 0;
       et_bow = 0;
       et_plat = 0;
       et_sperre = 0;
       gr_k_n = gr_k_q = 0;
       et_kszene = 0;
       gh_z = gh_pruef = gh_bo = gh_r = 0;
       return;
   }
   if (abst) et_ring[et_ri++ & 127] = abst;
   if (mt_turbo) return;
   if (et_soll && !pow2_cpo_wunsch) {
       unsigned ist = pow2_cpo_v   ? pow2_cpo_v
                      : pow2_cpo_h ? 2 * pow2_cpo_h
                                   : 4 * g_dev.r4300.cp0.count_per_op;
       if (ist == et_soll) {
           if (!et_turbo)
               et_soll = 0;
       } /* back at the base step */
       else {
           pow2_cpo_wunsch = 200 + et_soll;
           return;
       }
   }
   if (et_ri < 48 && !et_turbo) return;
   if (et_sperre) et_sperre--;
   if (!et_turbo) {
      if (gr_an >= 3 && pow2_gr_hoch()) return;
      unsigned h[9] = { 0 }, k, T = 0, u, N = et_ri < 128 ? et_ri : 128, tm = 8u, kw;   /* up to 8 VIs per frame */
      if (!abst || et_sperre || pow2_cpo_wunsch) return;
      for (k = 0; k < N; k++) if (et_ring[k] <= tm) h[et_ring[k]]++;
      for (k = 1; k <= tm && !T; k++) if (h[k] * 5 >= N) T = k;
      if (!T) return;
      u = et_ueber(8, T); kw = gr_k_n >= 2 && gr_k_q && !et_kszene;
      if (u < 3 && !kw) return;
      /* too slow or fast forward */
      if (gr_k_leer >= 0.15) { return; }   /* the game is idle anyway, a lower step wouldn't help */
      if (gr_last * 100.0 > 85 || gr_tempo < 0.95 || gr_tempo > 1.15) { et_voll++; return; }
      et_basis = pow2_cpo_v ? pow2_cpo_v : pow2_cpo_h ? 2 * pow2_cpo_h : 4 * g_dev.r4300.cp0.count_per_op;
      if (et_basis <= ET_BODEN) return;
      et_turbo = 1;
      et_ein++;
      et_takt = T;
      et_n = et_m = et_mu = et_ds = et_dn = 0;
      et_seit = et_fs = et_fn = et_probe = 0;
      {   /* started again after the time limit, keep the old values */
         et_akt = 2; et_vs = et_vn = 0;
         if (kw && (u < 3 || gr_k_q > et_akt)) et_akt = gr_k_q;   /* go there in one step */
         for (k = 1; k <= 32u; k++) {
             unsigned a = et_ring[(et_ri - k) & 127];
             if (a <= 8) {
                 et_vs += a;
                 et_vn++;
             }
         }
         if (gr_tempo < 1.0 && gr_tempo > 0.5) et_vs = (unsigned)((double)et_vs / gr_tempo + 0.5);
      }
      if (et_basis < ET_BODEN + et_akt) et_akt = et_basis - ET_BODEN;
      {   /* only as low as the load allows */
         while (et_akt && gr_last * (1.0 + et_el * et_akt / (double)(et_basis - et_akt)) > 0.92) et_akt--;
         if (!et_akt) {
             et_turbo = 0;
             et_ein--;
             et_voll++;
             return;
         }
      }
      {
          if (et_plat && et_akt > et_plat)
              et_akt = et_plat;
          et_soll = et_basis - et_akt;
          et_s0 = et_basis;
          et_l0 = gr_last;
          et_w1 = et_nl = et_rp = et_rpn = 0;
          et_rpvi = 600;
          et_fl = et_akt < 2;
      }
      pow2_cpo_wunsch = 200 + et_basis - et_akt;
   } else pow2_et_fix(abst);
}
/* Per VI: new frames, idle time and work per frame. Every 60 VIs this gives a class for the current
 * scene. */
static unsigned gr_ring[64], gr_ri, gr_ohne, gr_bohne, gr_guth,
    gr_org = 0xffffffffu, gr_f_vi, gr_f_dl, gr_f_as, gr_f_an, gr_f_bs, gr_f_bn, gr_f_pi, gr_f_arbn;
static double gr_arb, gr_f_arb, gr_f_leer; static unsigned long long gr_idle_a;
static void pow2_gr_vi(unsigned dl, unsigned pi)
{
   extern unsigned long long pow2_idlz[8]; extern unsigned pow2_cpo_v, pow2_cpo_h;
   unsigned st, k, o;
   unsigned long long id = 0;
   double bef, leer;
   if (gr_an < 0) { gr_an = 3;   /* default 3, may also go above the initial step */ }
   if (gr_an == 1) { gr_an = 2; }
   if (gr_an <= 0) return;
   st = pow2_cpo_v ? pow2_cpo_v : pow2_cpo_h ? 2 * pow2_cpo_h : 4 * g_dev.r4300.cp0.count_per_op; if (st < 2) st = 2;
   for (k = 0; k < 7; k++) id += pow2_idlz[k];
   bef = (double)g_dev.vi.delay * 4.0 / (double)st;   /* instructions per VI at this step */
   leer = bef > 1.0 ? (double)(id - gr_idle_a) / bef : 0.0;
   if (leer > 1.0)
       leer = 1.0;
   gr_idle_a = id;
   gr_arb += 1.0 - leer;
   gr_f_vi++;
   gr_f_leer += leer;
   gr_f_pi += pi;
   if (dl) {
       unsigned a = gr_ohne + 1;
       gr_ohne = 0;
       gr_ring[gr_ri++ & 63] = a;
       gr_f_dl++;
       if (gr_guth < 2)
           gr_guth++;
       if (a <= 8) {
           gr_f_as += a;
           gr_f_an++;
           gr_f_arb += gr_arb;
           gr_f_arbn++;
       }
       gr_arb = 0.0;
   } else
       gr_ohne++;
   o = gfx_info.VI_ORIGIN_REG ? (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu) : 0;
   if (o != gr_org && gr_guth) {
       gr_guth--;
       if (gr_bohne < 8) {
           gr_f_bs += gr_bohne + 1;
           gr_f_bn++;
       }
       gr_bohne = 0;
   } else
       gr_bohne++;
   gr_org = o;
   if (gr_f_vi >= 60) {
      double ab = gr_f_an ? (double)gr_f_as / gr_f_an : 0.0, arb = gr_f_arbn ? gr_f_arb / gr_f_arbn : 0.0;
      unsigned h[5] = { 0, 0, 0, 0, 0 }, N = gr_ri < 64 ? gr_ri : 64, T = 0, q = 0, z, p; char kl;
      for (k = 0; k < N; k++) if (gr_ring[k] <= 4) h[gr_ring[k]]++;
      for (k = 1; k <= 4 && !T; k++) if (N && h[k] * 5 >= N) T = k;
      if (mt_turbo || gr_f_dl < 4) kl = 'L';   /* loading, pause, still image */
      else if (gr_tempo > 1.15) kl = 'S';      /* fast forward */
      else if (gr_rek > 0.10) kl = 'U';        /* recompiling */
      else if (gr_tempo < 0.95) kl = gr_warte >= 0.35 * gr_last ? 'G' : 'E';   /* graphics or CPU limited */
      else if (ab <= 1.1) kl = 'V';            /* a frame on every VI */
      else { kl = 'F';                         /* fixed rate, unless a better one is found below */
         for (z = (unsigned)(ab + 0.5) > 1 ? (unsigned)(ab + 0.5) - 1 : 1; z >= 1 && !q; z--) {
            if (arb * 1.1 <= (double)z) continue;   /* fits already, so it is not a rate of this game */
            for (p = 1; p <= 4 && st >= 4 + p; p++)
                if (arb * 1.1 * (double)(st - p) / (double)st <= (double)z) {
                    q = p;
                    break;
                }
         }
         if (q) kl = 'K'; }                    /* q quarters lower should reach z */
      gr_k_leer = gr_f_vi ? gr_f_leer / gr_f_vi : 0.0;   /* CPU limited two windows in a row */
      if (kl == 'K' && gr_k_leer < 0.10 && gr_tempo >= 0.97 &&
          gr_rek <= 0.05) /* no load prediction, that is checked when the turbo starts */ {
          gr_k_n++;
          gr_k_q = q;
      } else {
          gr_k_n = 0;
          gr_k_q = 0;
      }
      gr_f_vi = gr_f_dl = gr_f_as = gr_f_an = gr_f_bs = gr_f_bn = gr_f_pi = gr_f_arbn = 0; gr_f_arb = gr_f_leer = 0.0; }
}
static void pow2_mt_vi(void)
{
   unsigned et_abst;
   extern volatile unsigned pow2_cpo_wunsch; extern unsigned pow2_cpo_v, pow2_cpo_h;
   unsigned long long dl, pi;
   unsigned P, k;
   int lade;
   if (pow2_mt_an < 0) { pow2_mt_an = 1;
      /* 0 = off */
      if (pow2_mt_an && r4300_emumode != EMUMODE_DYNAREC) { pow2_mt_an = 0; }
      }
   if (!pow2_mt_an) return;
   dl = pow2_lk3[0] - mt_dl_a;
   pi = pow2_lk3[4] - mt_pi_a;
   mt_dl_a = pow2_lk3[0];
   mt_pi_a = pow2_lk3[4];
   et_abst = dl ? mt_ohne + 1 : 0;
   if (dl) {
       mt_ring[mt_ri++ & 15] = mt_ohne + 1;
       mt_ohne = 0;
   } else
       mt_ohne++;
   for (P = 2, k = 0; k < 16; k++) if (mt_ring[k] > P) P = mt_ring[k];
   if (P > 5) P = 5;
   { int l_ohne = (mt_ohne >= P + 1), l_pi = (!dl && pi >= 6 && (double)pi >= 4.0 * mt_pi_mittel);
     lade = (l_ohne || l_pi) && mt_ohne >= 6;   /* ignore very short phases */
     }
   mt_pi_mittel = 0.95 * mt_pi_mittel + 0.05 * (double)pi;
   pow2_gr_vi((unsigned)dl, (unsigned)pi);
   if (++mt_vi < 180) return;   /* the initial step is set by now */
   if (!mt_turbo) {
      if (mt_sperre) mt_sperre--;
      if (!pow2_cpo_wunsch)
          mt_basis = pow2_cpo_v ? pow2_cpo_v : pow2_cpo_h ? 2 * pow2_cpo_h : 4 * g_dev.r4300.cp0.count_per_op;
      if (lade && !mt_sperre && !pow2_cpo_wunsch && mt_basis > 4) {
          unsigned z = mt_basis > 6 ? mt_basis - 2 : 4;
          if (et_turbo && et_basis > mt_basis) {
              unsigned zb = et_basis > 6 ? et_basis - 2 : 4;
              z = zb < mt_basis ? zb : mt_basis;
          }
          mt_turbo = 1;
          mt_n = 0;
          mt_start = mt_vi;
          pow2_cpo_wunsch = 200 + z;
      }
   } else {
      if (dl) { mt_zurueck_g("gfx"); }
      else if (++mt_n >= 240) { mt_zurueck_g("lang"); mt_sperre = 30; }
   }
   pow2_et_vi(et_abst);
}
/* on unload, the values belong to the old game */
static void pow2_et_ende(void)
{
   if (et_turbo || mt_turbo) { extern volatile unsigned pow2_cpo_wunsch; pow2_cpo_wunsch = 0; }
   et_turbo = 0;
   et_fs = et_fn = et_afs = et_afn = et_probe = et_tiefer = 0;
   et_akt = et_seit = et_zurueck = et_vs = et_vn = et_ds = et_dn = 0;
   et_ri = et_n = et_m = et_mu = et_sperre = et_ein = et_voll = et_vi_turbo = 0;
   memset(et_ring, 0, sizeof et_ring);
   et_last = et_tempo = 1.0;
   gr_ri = gr_ohne = gr_bohne = gr_guth = gr_f_vi = gr_f_dl = gr_f_as = gr_f_an = gr_f_bs = gr_f_bn =
       gr_f_pi = gr_f_arbn = gr_lmn = 0;
   gr_org = 0xffffffffu;
   gr_arb = gr_f_arb = gr_f_leer = gr_zs = gr_zd = gr_warte = gr_rek = 0.0;
   gr_last = gr_tempo = gr_lmax = 1.0;
   gr_lm[0] = gr_lm[1] = 0.0;
   mt_turbo = 0;
   mt_n = mt_sperre = mt_ohne = mt_vi = mt_ri = 0;
   memset(mt_ring, 0, sizeof mt_ring);
   et_soll = et_bo = et_plat = et_rp = et_rpn = et_rpvi = et_pfs = et_pfn = et_w1 = et_nl = et_tsp = et_s0 =
       0;
   et_khv = et_kszene = gr_k_n = gr_k_q = 0;
   et_el = ET_EL0;
   et_l0 = 0.0;
   et_bow = 0;
   gh_z = gh_pruef = gh_sp = gh_bo = gh_h = gh_q = gh_rvi = gh_r = gh_start = 0; gh_t0 = gh_l0 = gh_b0 = 0.0;
}
/* copy of the bundling state, so the next decision can be predicted */
static int vbv_an = -1, vbv_umg = -2, vbv_gueltig;
static unsigned vbv_maxvi = 3, vbv_ohne_dl;
static unsigned long long vbv_dl_alt;
#define VB_SPIEGEL() do { vbv_an = an; vbv_umg = umg; vbv_maxvi = maxvi; vbv_dl_alt = dl_alt; vbv_gueltig = 1; } while (0)
/* 1 = this VI shows a frame that wasn't output yet: other origin and a finished list.
 * libretro_swap_buffer can't be used here, GLideN64 also sets it for dupes. */
static unsigned vbu_seit = 100;
static int vbu_raus;
static unsigned vbu_org = 0xffffffffu, vbu_vorg = 0xffffffffu, vbu_guth;
static unsigned long long vbu_dlz;
/* interlaced: the second field is at most one line away and isn't a new frame */
static unsigned long long vbu_halb;
static int vbu_gleich(unsigned a, unsigned b)
{
    unsigned st = gfx_info.VI_STATUS_REG ? *gfx_info.VI_STATUS_REG : 0,
             w = gfx_info.VI_WIDTH_REG ? (*gfx_info.VI_WIDTH_REG & 0xfffu) : 0, d = a > b ? a - b : b - a;
    if (!d) return 1;
    /* up to 8 lines apart is the same buffer */
    if (d <= w * ((st & 3u) == 3u ? 4u : 2u) * 8u) return 1;
    return 0;
}
static int vbu_frisch(void)
{
#ifdef HAVE_GLIDEN64
    extern unsigned long long pow2_dlz_ges __attribute__((weak));
    /* the last VI was output */
    if (vbu_raus) {
        vbu_raus = 0;
        if (!vbu_gleich(vbu_vorg, vbu_org)) {
            vbu_org = vbu_vorg;
            if (vbu_guth)
                vbu_guth--;
        }
    }
    vbu_vorg = gfx_info.VI_ORIGIN_REG ? (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu) : 0;
    if (&pow2_dlz_ges) {
        vbu_guth += (unsigned)(pow2_dlz_ges - vbu_dlz);
        vbu_dlz = pow2_dlz_ges;
        if (vbu_guth > 2)
            vbu_guth = 2;
    }
    return !vbu_gleich(vbu_vorg, vbu_org) && vbu_guth > 0;
#else
    return 0;
#endif
}
static int vb_weiter_innen(void)
{
    static int an = -1, umg = -2, opt_alt = -1;
    static unsigned maxvi = 3;
    static unsigned long long dl_alt;
    extern unsigned long long pow2_dlz_ges __attribute__((weak));
    pow2_vi_seit++;
    pow2_mt_vi();
    {   /* sample per emulated VI, not per return to RetroArch */
        {   /* hash of the CPU state every 60 VIs, for comparing runs */
        }
    }
    if (umg == -2) {
        umg = -1;   /* 2 = the bundle ends when the frame changes */
    }
    /* the environment comes before the core option, which can be changed at runtime */
    {   int neu = umg >= 0 ? umg : pow2_vb_opt;
        if (neu != opt_alt) { opt_alt = neu; an = neu; }
    }
#ifdef HAVE_GLIDEN64
    if (an && &pow2_dlz_ges) {
        /* No display list for 180 VIs (games that draw without the RSP): don't bundle until there
         * is one. */
        static unsigned ohne_dl;
        /* Games with two buffers often show a frame one VI after its display list. Show a new frame
         * at once, but if only the list is done keep bundling. */
        const int vbu_neu = an == 2 && ((vbu_frisch() && libretro_swap_buffer) || (pow2_vn_bereit && pow2_vn_bereit()));
        if (an == 2) {
            vbu_seit = vbu_neu ? 0 : vbu_seit + 1;
            vbu_halb += vbu_vorg != vbu_org && vbu_gleich(vbu_vorg, vbu_org);
        }
        if (pow2_dlz_ges != dl_alt) {
            dl_alt = pow2_dlz_ges; ohne_dl = 0;
            if (vb_ruhe) { vb_ruhe = 0; }
            vbv_ohne_dl = 0; VB_SPIEGEL();
            if (an == 2 && !vbu_neu && vbu_seit < 10 && pow2_vi_seit < maxvi) { return 1; }
            return 0;   /* new frame, show it */
        }
        if (!vb_ruhe && ++ohne_dl >= 180) { vb_ruhe = 1; }
        vbv_ohne_dl = ohne_dl;
        if (vbu_neu && !vb_ruhe && pow2_vi_seit < maxvi) { VB_SPIEGEL(); return 0; }
        if (!vb_ruhe && pow2_vi_seit < maxvi) { VB_SPIEGEL(); return 1; }
    }
#endif
    VB_SPIEGEL();
    return 0;
}
int pow2_vi_direkt;   /* 1 while updateScreen is called directly from vi_vertical_interrupt_event */
static int pow2_fs_vorschau = -1, pow2_fs_letzte = -1;
static unsigned pow2_fs_sperre;
/* predicts the next pow2_vi_buendel_weiter, 1 = bundle. Read only. */
static int pow2_vi_buendel_vorschau(void)
{
#ifdef HAVE_GLIDEN64
    extern unsigned long long pow2_dlz_ges __attribute__((weak));
    int neu;
    if (!vbv_gueltig || !pow2_vi_direkt) return 0;
    neu = vbv_umg >= 0 ? vbv_umg : pow2_vb_opt;
    if (neu != vbv_an || !vbv_an || !&pow2_dlz_ges) return 0;
    if (vbv_an == 2) {   /* same rule as in vb_weiter_innen */
        if (vbu_frisch() || vb_ruhe || pow2_vi_seit + 1 >= vbv_maxvi || (pow2_vn_bereit && pow2_vn_bereit())) return 0;
        if (pow2_dlz_ges != vbv_dl_alt) return vbu_seit + 1 < 10;
    }
    if (pow2_dlz_ges != vbv_dl_alt || vb_ruhe) return 0;
    if (vbv_ohne_dl + 1 >= 180) return 0;
    if (pow2_vi_seit + 1 >= vbv_maxvi) return 0;
    return 1;
#else
    return 0;
#endif
}
/* used by FrameBuffer.c */
int pow2_fs_frage(void)
{
    int v = pow2_vi_buendel_vorschau();
    pow2_fs_vorschau = v;
    pow2_fs_letzte = v;
    return v;
}
int pow2_fs_weglassen(void)
{   /* 1 = skip the window draw for this VI */
    int v;
    if (pow2_glf_im_faden && pow2_glf_im_faden()) return 0;
    v = pow2_fs_frage(); pow2_fs_leer = 0;
    if (pow2_glf_frei4 && pow2_glf_frei4()) {   /* with the graphics thread only skip real dupes */
        pow2_fs_org = gfx_info.VI_ORIGIN_REG ? (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu) : 0;
        if (v == 1 && pow2_fs_org != pow2_zeig_org) v = pow2_fs_vorschau = pow2_fs_letzte = 0;
        if (v == 1 && !pow2_fs_sperre) pow2_fs_leer = 1;
    }
    if (pow2_fs_sperre) { pow2_fs_letzte = -1; return 0; }
    return v;
}
int pow2_vi_buendel_weiter(void)
{   /* wrapper that compares the prediction with the decision */
    int r = vb_weiter_innen();
    if (r && pow2_vn_bereit && pow2_vn_bereit()) r = 0;
    else if (!r && vbv_an && !vb_ruhe && pow2_vi_seit < vbv_maxvi && !libretro_swap_buffer &&
             pow2_vn_bereit && !pow2_vn_bereit()) {
        /* the frame of this VI is still in the graphics thread, show it on the next VI */
        extern int pow2_vi_ausgelassen; extern int pow2_glf_frei3(void) __attribute__((weak));
        if (pow2_vi_ausgelassen && pow2_glf_frei3 && pow2_glf_frei3()) r = 1;
    }
    {   /* an earlier frame will be done in time, output it instead of bundling */
        /* also for the frame of this VI, so the delay doesn't jump between 0 and 1 VI */
        extern int pow2_vn_gleich_fertig(long long) __attribute__((weak));
        pow2_vn_takt_da = 0;
        if (r && vbv_an && !vb_ruhe && pow2_vt_ziel && pow2_vn_gleich_fertig &&
            pow2_vn_gleich_fertig((long long)(pow2_vt_ziel + pow2_vi_seit * pow2_vt_per) - (long long)z2_jetzt())) {
            r = 0; pow2_vn_takt_da = 1;
        }
    }
    if (pow2_fs_vorschau >= 0) { pow2_fs_vorschau = -1; }
    if (pow2_fs_sperre) pow2_fs_sperre--;
    vbu_raus = !r;
    /* the graphics thread provides the frame, so nothing is missing */
    if (!r && pow2_fs_letzte == 1 && pow2_glf_frei4 && pow2_glf_frei4() &&
        (pow2_vn_takt_da || (pow2_vn_bereit && pow2_vn_bereit()) ||
         (gfx_info.VI_ORIGIN_REG && (*gfx_info.VI_ORIGIN_REG & 0x00ffffffu) == pow2_fs_org)))
        pow2_fs_letzte = -1;
    /* the last copy before the return would have been skipped */
    if (!r) {
        if (pow2_fs_letzte == 1) {
            pow2_fs_sperre = 600;
        }
        pow2_fs_letzte = -1;
    } /* a skipped frame was needed, stop skipping for 600 VIs */
    return r;
}

void retro_return(void)
{
    co_switch(retro_thread);
}

static int GamesharkActive = 0;

int event_gameshark_active(void)
{
    return GamesharkActive;
}

void event_set_gameshark(int active)
{
    // if boolean value doesn't change then just return
    if (!active == !GamesharkActive)
        return;

    // set the button state
    GamesharkActive = (active ? 1 : 0);

    // notify front-end application that gameshark button state has changed
    StateChanged(M64CORE_INPUT_GAMESHARK, GamesharkActive);
}

