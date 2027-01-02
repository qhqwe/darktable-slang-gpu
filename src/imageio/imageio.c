/*
    This file is part of darktable,
    Copyright (C) 2009-2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "common/colorlabels.h"
#include "common/colorspaces.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/exif.h"
#include "common/image_cache.h"
#include "common/mipmap_cache.h"
#include "common/styles.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_module.h"
#ifdef HAVE_DT_GPU
#include "common/gpu/gpu.h"
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <unistd.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif

void dt_imageio_query_available_ram_vram(uint64_t *avail_ram_out, uint64_t *avail_vram_out)
{
  uint64_t avail_ram = 0;
  uint64_t avail_vram = 0;

#ifdef __APPLE__
  vm_statistics64_data_t vm_stat;
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if(host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm_stat, &count) == KERN_SUCCESS)
  {
    const long page_sz = sysconf(_SC_PAGESIZE);
    const uint64_t ps = (page_sz > 0) ? (uint64_t)page_sz : 4096ULL;
    const uint64_t reclaimable = (uint64_t)vm_stat.free_count
                                 + (uint64_t)vm_stat.inactive_count
                                 + (uint64_t)vm_stat.speculative_count;
    const uint64_t purgeable = (uint64_t)vm_stat.purgeable_count;
    avail_ram = (reclaimable > purgeable ? (reclaimable - purgeable) : reclaimable) * ps;
  }
#elif defined(_WIN32)
  MEMORYSTATUSEX ms;
  ms.dwLength = sizeof(ms);
  if(GlobalMemoryStatusEx(&ms))
    avail_ram = (uint64_t)ms.ullAvailPhys;
#elif defined(__linux__)
  struct sysinfo si;
  if(sysinfo(&si) == 0)
    avail_ram = (uint64_t)si.freeram * (uint64_t)si.mem_unit;
#endif

#ifdef HAVE_DT_GPU
  if(darktable.gpu)
  {
    dt_gpu_device_info_t ginfo;
    if(dt_gpu_get_device_info(darktable.gpu, &ginfo) == DT_GPU_OK)
      avail_vram = ginfo.available_vram;
  }
#endif

  const char *sim_ram = getenv("DT_SIMULATE_AVAIL_RAM_MB");
  if(sim_ram && sim_ram[0])
  {
    const long mb = atol(sim_ram);
    if(mb > 0)
    {
      const uint64_t cap = (uint64_t)mb * 1024ULL * 1024ULL;
      avail_ram = (avail_ram == 0 || cap < avail_ram) ? cap : avail_ram;
    }
  }
  const char *sim_vram = getenv("DT_SIMULATE_AVAIL_VRAM_MB");
  if(sim_vram && sim_vram[0])
  {
    const long mb = atol(sim_vram);
    if(mb > 0)
    {
      const uint64_t cap = (uint64_t)mb * 1024ULL * 1024ULL;
      avail_vram = (avail_vram == 0 || cap < avail_vram) ? cap : avail_vram;
    }
  }

  if(avail_ram_out) *avail_ram_out = avail_ram;
  if(avail_vram_out) *avail_vram_out = avail_vram;
}

static gint _g_load_prog_imgid = -1;
static gint _g_load_prog_milli = -1;

void dt_imageio_set_load_progress(const dt_imgid_t imgid, const float progress)
{
  if(progress < 0.0f)
  {
    if(g_atomic_int_get(&_g_load_prog_imgid) == (gint)imgid)
    {
      g_atomic_int_set(&_g_load_prog_milli, -1);
      g_atomic_int_set(&_g_load_prog_imgid, -1);
    }
    return;
  }
  if(!dt_conf_get_bool("darkroom/show_load_progress"))
    return;
  const gint new_milli = (gint)(CLAMP(progress, 0.0f, 1.0f) * 1000.0f);
  const gint old_imgid = g_atomic_int_get(&_g_load_prog_imgid);
  const gint old_milli = g_atomic_int_get(&_g_load_prog_milli);
  /* Enforce monotonic progress for the same image so concurrent pipes never jump backwards or flicker */
  if(old_imgid == (gint)imgid && old_milli >= 0 && new_milli <= old_milli)
    return;
  g_atomic_int_set(&_g_load_prog_imgid, (gint)imgid);
  g_atomic_int_set(&_g_load_prog_milli, new_milli);
  if(darktable.gui && (old_imgid != (gint)imgid || (new_milli - old_milli) >= 30))
    dt_control_queue_redraw_center();
}

float dt_imageio_get_load_progress(const dt_imgid_t imgid)
{
  if(!dt_conf_get_bool("darkroom/show_load_progress"))
    return -1.0f;
  if(g_atomic_int_get(&_g_load_prog_imgid) != (gint)imgid)
    return -1.0f;
  const gint m = g_atomic_int_get(&_g_load_prog_milli);
  return (m >= 0) ? ((float)m * 0.001f) : -1.0f;
}

gboolean dt_imageio_has_active_load_progress(void)
{
  if(!dt_conf_get_bool("darkroom/show_load_progress"))
    return FALSE;
  return g_atomic_int_get(&_g_load_prog_imgid) >= 0
         && g_atomic_int_get(&_g_load_prog_milli) >= 0;
}

#ifdef HAVE_OPENEXR
#include "imageio/imageio_exr.h"
#endif

#ifdef HAVE_OPENJPEG
#include "imageio/imageio_j2k.h"
#endif

#ifdef HAVE_LIBJXL
#include "imageio/imageio_jpegxl.h"
#endif

#include "imageio/imageio_jpeg.h"
#include "imageio/imageio_pfm.h"
#include "imageio/imageio_png.h"
#include "imageio/imageio_pnm.h"
#include "imageio/imageio_qoi.h"
#include "imageio/imageio_rawspeed.h"
#include "imageio/imageio_rgbe.h"
#include "imageio/imageio_tiff.h"

#ifdef HAVE_LIBAVIF
#include "imageio/imageio_avif.h"
#endif

#ifdef HAVE_LIBHEIF
#include "imageio/imageio_heif.h"
#endif

#ifdef HAVE_WEBP
#include "imageio/imageio_webp.h"
#endif

#ifdef HAVE_LIBRAW
#include "imageio/imageio_libraw.h"
#endif

#ifdef HAVE_GRAPHICSMAGICK
#include "imageio/imageio_gm.h"
#include <magick/api.h>
#include <magick/blob.h>
#elif defined HAVE_IMAGEMAGICK
#include "imageio/imageio_im.h"
  #ifdef HAVE_IMAGEMAGICK7
  #include <MagickWand/MagickWand.h>
  #else
  #include <wand/MagickWand.h>
  #endif
#endif

#include <glib/gstdio.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef USE_LUA
#include "lua/image.h"
#endif

typedef enum {
  DT_FILETYPE_UNKNOWN,
  DT_FILETYPE_NONIMAGE,
  DT_FILETYPE_BMP,
  DT_FILETYPE_DJVU,
  DT_FILETYPE_FITS,
  DT_FILETYPE_GIF,
  DT_FILETYPE_JPEG,
  DT_FILETYPE_JPEG2000,
  DT_FILETYPE_PNG,
  DT_FILETYPE_PNM,
  DT_FILETYPE_QOI,
  DT_FILETYPE_TIFF,
  DT_FILETYPE_BIGTIFF,
  DT_FILETYPE_WEBP,
  DT_FILETYPE_OTHER_LDR,
  DT_FILETYPE_AVIF,
  DT_FILETYPE_HEIC,
  DT_FILETYPE_JPEGXL,
  DT_FILETYPE_OPENEXR,
  DT_FILETYPE_PFM,
  DT_FILETYPE_RGBE,
  DT_FILETYPE_OTHER_HDR,
  DT_FILETYPE_ARW,	// Sony Alpha
  DT_FILETYPE_CRW,	// Canon
  DT_FILETYPE_CR2,
  DT_FILETYPE_CR3,
  DT_FILETYPE_ERF,	// Epson - files are TIFF/EP
  DT_FILETYPE_IIQ,	// Leaf/PhaseOne - TIFF with extra magic
  DT_FILETYPE_KODAK,
  DT_FILETYPE_MRW,	// Minolta
  DT_FILETYPE_NEF,	// Nikon
  DT_FILETYPE_ORF,	// Olympus - TIFF with custom magic at start
  DT_FILETYPE_PEF,	// Pentax
  DT_FILETYPE_RAF,	// Fujifilm
  DT_FILETYPE_RW2,	// Panasonic
  DT_FILETYPE_SRW,
  DT_FILETYPE_X3F,	// Sigma Foveon
  DT_FILETYPE_OTHER_RAW,
  DT_FILETYPE_DNG,
} dt_filetype_t;

// the longest prefix of the file we want to be able to examine
#define MAX_SIGNATURE 512
// the longest string of magic bytes
#define MAX_MAGIC 32

// declare the image-loading function's type
typedef dt_imageio_retval_t dt_image_loader_fn_t(dt_image_t *img,
                                                 const char *filename,
                                                 dt_mipmap_buffer_t *buf);

// a surrogate loader function for any types whose libraries haven't been linked while building
static dt_imageio_retval_t _unsupported_type(dt_image_t *img,
                                              const char *filename,
                                              dt_mipmap_buffer_t *buf)
{
  return DT_IMAGEIO_UNSUPPORTED_FORMAT;
}

// redirect loaders to surrogate as needed
#ifndef HAVE_OPENJPEG
#define dt_imageio_open_j2k _unsupported_type
#endif

#ifndef HAVE_WEBP
#define dt_imageio_open_webp _unsupported_type
#endif

#ifndef HAVE_LIBJXL
#define dt_imageio_open_jpegxl _unsupported_type
#endif

#ifndef HAVE_LIBAVIF
#define dt_imageio_open_avif _unsupported_type
#endif

#ifndef HAVE_LIBHEIF
#define dt_imageio_open_heif _unsupported_type
#endif

#ifndef HAVE_GRAPHICSMAGICK
#define dt_imageio_open_gm _unsupported_type
#endif

#ifndef HAVE_IMAGEMAGICK
#define dt_imageio_open_im _unsupported_type
#endif

#ifndef HAVE_OPENEXR
#define dt_imageio_open_exr _unsupported_type
#endif

typedef struct {
  dt_filetype_t filetype;
  gboolean      hdr;
  unsigned      offset;	           // start offset of signature in file
  unsigned      length;	           // length of signature in bytes
  dt_image_loader_fn_t *loader;	   // the function with which to load the image (NULL if special handling needed)
  gchar         magic[MAX_MAGIC];  // the actual signature bytes
  const char   *searchstring;	   // sub-signature which might be anywhere in first 512 bytes of file
} dt_magic_bytes_t;

static dt_imageio_retval_t _dt_open_uncompressed_rgbi_dng(dt_image_t *img,
                                                          const char *filename,
                                                          dt_mipmap_buffer_t *mbuf);

// RawSpeed first. If it can't decode the file, LibRaw gets a chance for
// the formats it supports and RawSpeed doesn't (see the fallback table
// in imageio_libraw.c), e.g. Nikon HE/HE*, Sony ARW 6, Fujifilm lossy.
static dt_imageio_retval_t _open_rawspeed(dt_image_t *img,
                                          const char *filename,
                                          dt_mipmap_buffer_t *mbuf)
{
  const dt_imageio_retval_t ret = dt_imageio_open_rawspeed(img, filename, mbuf);
#ifdef HAVE_LIBRAW
  if(ret != DT_IMAGEIO_OK
     && ret != DT_IMAGEIO_IOERROR
     && ret != DT_IMAGEIO_CACHE_FULL)
  {
    const dt_imageio_retval_t lr_ret =
      dt_imageio_open_libraw_fallback(img, filename, mbuf, ret);
    if(lr_ret != DT_IMAGEIO_UNSUPPORTED_FORMAT)
      return lr_ret;
  }
#endif
  if(ret != DT_IMAGEIO_OK && ret != DT_IMAGEIO_CACHE_FULL)
  {
    const dt_imageio_retval_t rgbi_ret =
      _dt_open_uncompressed_rgbi_dng(img, filename, mbuf);
    if(rgbi_ret == DT_IMAGEIO_OK || rgbi_ret == DT_IMAGEIO_CACHE_FULL)
      return rgbi_ret;
  }
  return ret;
}

static dt_imageio_retval_t _try_open_as_tiff_on_failure_fallback_to_rawspeed
   (dt_image_t *img,
    const char *filename,
    dt_mipmap_buffer_t *mbuf);

// the signatures for the file types we know about.  More specific ones need to come before
// less specific ones, e.g. TIFF needs to come after DNG and nearly all camera formats, since
// the latter are all TIFF containers
// various signatures were found in magic/Magdir/images from https://gibhub.com/file/file and at
// https://en.wikipedia.org/wiki/List_of_file_signatures,
// https://libopenraw.freedesktop.org/formats/,
// https://www.garykessler.net/library/file_sigs.html, and
// https://www.iana.org/assignments/media-types/media-types.xhtml#image
static const dt_magic_bytes_t _magic_signatures[] = {
  // FITS image
  { DT_FILETYPE_FITS, FALSE, 0, 9, dt_imageio_open_exotic,
    { 'S', 'I', 'M', 'P', 'L', 'E', ' ', ' ', '=' } },
  // GIF image
  { DT_FILETYPE_GIF, FALSE, 0, 4, dt_imageio_open_exotic,
    { 'G', 'I', 'F', '8' } },
  // JPEG
  { DT_FILETYPE_JPEG, FALSE, 0, 3, dt_imageio_open_jpeg,
    { 0xFF, 0xD8, 0xFF } }, // SOI marker
  // JPEG-2000, j2k format
  { DT_FILETYPE_JPEG2000, FALSE, 0, 4, dt_imageio_open_j2k,
    { 0xFF, 0x4F, 0xFF, 0x51 } },
  // JPEG-2000, jp2 format
  { DT_FILETYPE_JPEG2000, FALSE, 0, 12, dt_imageio_open_j2k,
    { 0x00, 0x00, 0x00, 0x0C, 'j', 'P', ' ', ' ', 0x0D, 0x0A, 0x87, 0x0A } },
  // JPEG-XL image (direct codestream)
  { DT_FILETYPE_JPEGXL, TRUE, 0, 2, dt_imageio_open_jpegxl,
    { 0xFF, 0x0A } },
  // JPEG-XL image (ISOBMFF container)
  { DT_FILETYPE_JPEGXL, TRUE, 0, 12, dt_imageio_open_jpegxl,
    { 0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A } },
  // PNG image
  { DT_FILETYPE_PNG, FALSE, 0, 5, dt_imageio_open_png,
    { 0x89, 'P', 'N', 'G', 0x0D } },
  // WEBP image
  { DT_FILETYPE_WEBP, FALSE, 8, 4, dt_imageio_open_webp,
    { 'W', 'E', 'B', 'P' } },  // full signature is RIFF????WEPB, where ???? is the file size
  // HEIC/HEIF images
  // this matches heic, heix, heim, heis, hevc, hevx, hevm and hevs major brands
  { DT_FILETYPE_HEIC, FALSE, 4, 6, dt_imageio_open_heif,
    { 'f', 't', 'y', 'p', 'h', 'e' } },
  { DT_FILETYPE_HEIC, FALSE, 4, 8, dt_imageio_open_heif,
    { 'f', 't', 'y', 'p', 'j', '2', 'k', 'i' } }, // JPEG 2000 encapsulated in HEIF
  { DT_FILETYPE_HEIC, FALSE, 4, 8, dt_imageio_open_heif,
    { 'f', 't', 'y', 'p', 'a', 'v', 'c', 'i' } }, // AVC (H.264) encoded HEIF
  // AVIF image
  // this matches 'avif' and 'avis'
  { DT_FILETYPE_AVIF, TRUE, 4, 7, dt_imageio_open_avif,
    { 'f', 't', 'y', 'p', 'a', 'v', 'i' } },
  // Technically, files with major brand names starting with 'mif' or 'msf'
  // can be either HEIF or AVIF files, depending on information in the
  // next bytes. But the HEIF loader can read files of both formats, so
  // that's the loader we're calling in this case.
  { DT_FILETYPE_AVIF, TRUE, 4, 7, dt_imageio_open_heif,
    { 'f', 't', 'y', 'p', 'm', 'i', 'f' } },
  { DT_FILETYPE_AVIF, TRUE, 4, 7, dt_imageio_open_heif,
    { 'f', 't', 'y', 'p', 'm', 's', 'f' } },
  // Quite OK Image Format (QOI)
  { DT_FILETYPE_QOI, FALSE, 0, 4, dt_imageio_open_qoi,
    { 'q', 'o', 'i', 'f' } },
  // OpenEXR image
  { DT_FILETYPE_OPENEXR, TRUE, 0, 4, dt_imageio_open_exr,
    { 'v', '/', '1', 0x01 } },
  // RGBE (.hdr)  image
  { DT_FILETYPE_RGBE, TRUE, 0, 11, dt_imageio_open_rgbe,
    { '#', '?', 'R', 'A', 'D', 'I', 'A', 'N', 'C', 'E', 0x0A } },
  { DT_FILETYPE_RGBE, TRUE, 0, 7, dt_imageio_open_rgbe,
    { '#', '?', 'R', 'G', 'B', 'E', 0x0A } },
  // original v1 CRW
  { DT_FILETYPE_CRW, TRUE, 0, 14, _open_rawspeed,
    { 'I', 'I', 0x1A, 0x00, 0x00, 0x00, 'H', 'E', 'A', 'P', 'C', 'C', 'D', 'R' } },
  // most CR2
  { DT_FILETYPE_CR2, TRUE, 0, 10, _open_rawspeed,
    { 'I', 'I', '*', 0x00, 0x10, 0x00, 0x00, 0x00, 'C', 'R' } },
  // CR3 (ISOBMFF)
  { DT_FILETYPE_CR3, TRUE, 0, 24, dt_imageio_open_libraw,
    { 0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'c', 'r', 'x', ' ',
      0x00, 0x00, 0x00, 0x01, 'c', 'r', 'x', ' ', 'i', 's', 'o', 'm' } },
  // older Canon RAW formats using TIF extension
  { DT_FILETYPE_CRW, TRUE, 0, 10, _open_rawspeed,
    { 'I', 'I', '*', 0x00, 0x00, 0x03, 0x00, 0x00, 0xFF, 0x01 } }, // i.e. DCS1
  { DT_FILETYPE_CRW, TRUE, 0, 10, _open_rawspeed,
    { 'M', 'M', 0x00, '*', 0x00, 0x00, 0x00, 0x10, 0xBA, 0xB0 } }, // i.e. 1D, 1Ds
  { DT_FILETYPE_CRW, TRUE, 0, 10, _open_rawspeed,
    { 'M', 'M', 0x00, '*', 0x00, 0x00, 0x11, 0x34, 0x00, 0x04 } }, // i.e. D2000
  // older Kodak RAW formats using TIF extension
  { DT_FILETYPE_KODAK, TRUE, 0, 10, _open_rawspeed,
    { 'I', 'I', '*', 0x00, 0x00, 0x03, 0x00, 0x00, 0x7C, 0x01 } }, // i.e. DCS460D
  { DT_FILETYPE_KODAK, TRUE, 0, 10, _open_rawspeed,
    { 'M', 'M', 0x00, '*', 0x00, 0x00, 0x11, 0xA8, 0x00, 0x04 } }, // i.e. DCS520C
  { DT_FILETYPE_KODAK, TRUE, 0, 10, _open_rawspeed,
    { 'M', 'M', 0x00, '*', 0x00, 0x00, 0x11, 0x76, 0x00, 0x04 } }, // i.e. DCS560C
  // IIQ raw images, may use either .IIQ or .TIF extension
  { DT_FILETYPE_IIQ, TRUE, 8, 4, _open_rawspeed,
    { 'I', 'I', 'I', 'I' } },
  // Fujifilm RAF
  { DT_FILETYPE_RAF, TRUE, 0, 15, _open_rawspeed,
    { 'F', 'U', 'J', 'I', 'F', 'I', 'L', 'M', 'C', 'C', 'D', '-', 'R', 'A', 'W' }},
  // Minolta MRW file
  { DT_FILETYPE_MRW, TRUE, 0, 4, _open_rawspeed,
    { 0x00, 'M', 'R', 'M' } },
  // Olympus ORF file
  { DT_FILETYPE_ORF, TRUE, 0, 4, _open_rawspeed,
    { 'I', 'I', 'R', 'O' } },   // most Olympus models
  { DT_FILETYPE_ORF, TRUE, 0, 4, _open_rawspeed,
    { 'I', 'I', 'R', 'S' } },	// C7070WZ
  { DT_FILETYPE_ORF, TRUE, 0, 4, _open_rawspeed,
    { 'M', 'M', 'O', 'R' } },   // E-10
  // Panasonic RW2 file
  { DT_FILETYPE_RW2, TRUE, 0, 8, _open_rawspeed,
    { 'I', 'I', 'U', 0x00, 0x08, 0x00, 0x00, 0x00 } },
  // Sigma Foveon X3F file
  { DT_FILETYPE_X3F, TRUE, 0, 4, dt_imageio_open_libraw,
    { 'F', 'O', 'V', 'b' } },
  // Nikon NEF files are TIFFs with (usually) the string "NIKON CORP" early in the file
  { DT_FILETYPE_NEF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'I', 'I', '*', 0x00 }, "NIKON CORP" },
  { DT_FILETYPE_NEF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'M', 'M', 0x00, '*' }, "NIKON CORP" },
  // Epson ERF files are TIFFs with the string "EPSON" early in the file
  { DT_FILETYPE_ERF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'I', 'I', '*', 0x00 }, "EPSON" },
  { DT_FILETYPE_ERF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'M', 'M', 0x00, '*' }, "EPSON" },
  // Pentax/Ricoh PEF files are TIFFs with the string "PENTAX" early in the file
  { DT_FILETYPE_PEF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'I', 'I', '*', 0x00 }, "PENTAX" },
  { DT_FILETYPE_PEF, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'M', 'M', 0x00, '*' }, "PENTAX" },
  // Samsung SRW files are TIFFs with the string "SAMSUNG" early in the file
  { DT_FILETYPE_SRW, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'I', 'I', '*', 0x00 }, "SAMSUNG" },
  { DT_FILETYPE_SRW, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'M', 'M', 0x00, '*' }, "SAMSUNG" },
  // Sony ARW files are TIFFs with the string "SONY" early in the file
  { DT_FILETYPE_ARW, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'I', 'I', '*', 0x00 }, "SONY" },
  { DT_FILETYPE_ARW, FALSE, 0, 4, _try_open_as_tiff_on_failure_fallback_to_rawspeed,
    { 'M', 'M', 0x00, '*' }, "SONY" },
  // little-endian (Intel) TIFF
  { DT_FILETYPE_TIFF, FALSE, 0, 4, NULL, // may be DNG or any of many camera raw types
    { 'I', 'I', '*', 0x00 } },
  // big-endian (Motorola) TIFF
  { DT_FILETYPE_TIFF, FALSE, 0, 4, NULL, // may be DNG or any of many camera raw types
    { 'M', 'M', 0x00, '*' } },
  // little-endian (Intel) BigTIFF
  { DT_FILETYPE_BIGTIFF, FALSE, 0, 4, dt_imageio_open_tiff,
    { 'I', 'I', '+', 0x00 } },
  // big-endian (Motorola) BigTIFF
  { DT_FILETYPE_BIGTIFF, FALSE, 0, 4, dt_imageio_open_tiff,
    { 'M', 'M', 0x00, '+' } },
  // GIMP .xcf file
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 8, dt_imageio_open_exotic,
    { 'g', 'i', 'm', 'p', ' ', 'x', 'c', 'f' } },
  // X PixMap
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 9, dt_imageio_open_exotic,
    { '/', '*', ' ', 'X', 'P', 'M', ' ', '*', '/' } },
  // MNG image (multi-image/animated PNG)
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 8, dt_imageio_open_exotic,
    { 0x8A, 'M', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A } },
  // JNG image (MNG lossy-compressed with JPEG)
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 8, dt_imageio_open_exotic,
    { 0x8B, 'J', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A } },
  // Kodak Cineon image
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { 0x80, 0x2A, 0x5F, 0xD7 } },
  // ASCII NetPNM (pbm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_exotic,
    { 'P', '1', 0x0A } },
  // ASCII NetPNM (pgm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_exotic,
    { 'P', '2', 0x0A } },
  // ASCII NetPNM (ppm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_exotic,
    { 'P', '3', 0x0A } },
  // binary NetPNM (pbm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_pnm,
    { 'P', '4', 0x0A } },
  // binary NetPNM (pgm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_pnm,
    { 'P', '5', 0x0A } },
  // binary NetPNM (ppm)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_pnm,
    { 'P', '6', 0x0A } },
  // binary NetPNM "Portable Arbitrary Map" (pam)
  { DT_FILETYPE_PNM, FALSE, 0, 3, dt_imageio_open_exotic,
    { 'P', '7', 0x0A } },
  // Windows BMP bitmap image
  { DT_FILETYPE_BMP, FALSE, 0, 2, dt_imageio_open_exotic,
    { 'B', 'M' } },
  // Portable float map (PFM) image
  { DT_FILETYPE_PFM, TRUE, 0, 2, dt_imageio_open_pfm,
    { 'P', 'F' } },  // color
  { DT_FILETYPE_PFM, TRUE, 0, 2, dt_imageio_open_pfm,
    { 'P', 'f' } },  // grayscale
  // DjVu -- additional checks needed
  { DT_FILETYPE_DJVU, TRUE, 4, 4, dt_imageio_open_exotic,
    { 'F', 'O', 'R', 'M' } },
  // ========= other image types which we may not support ==========
  // Corel Paint Shop Pro image
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { '~', 'B', 'K', 0x00 } },
  // DPX image (big endian)
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { 'S', 'D', 'P', 'X' } },
  // DPX image (little endian)
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { 'X', 'P', 'D', 'S' } },
  // FBM (Fuzzy Bitmap) image
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 7, dt_imageio_open_exotic,
    { '%', 'b', 'i', 't', 'm', 'a', 'p' } },
  // Free Lossless Image Format
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { 'F', 'L', 'I', 'F' } },
  //  JBIG2 image
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 8, dt_imageio_open_exotic,
    { 0x97, 'J', 'B', '2', 0x0D, 0x0A, 0x1A, 0x0A } },
  // Paint.NET image
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { 'P', 'D', 'N', '3' } },
  // Photoshop Document
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 4, dt_imageio_open_exotic,
    { '8', 'B', 'P', 'S' } },
  // AutoCAD .DWG (drawing) file
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 3, dt_imageio_open_exotic,
    { 'A', 'C', '1' } },
  // DICOM medical file format
  { DT_FILETYPE_OTHER_LDR, FALSE, 128, 4, dt_imageio_open_exotic,
    { 'D', 'I', 'C', 'M' } },
  // Encapsulated Postscript file
  { DT_FILETYPE_OTHER_LDR, FALSE, 0, 13, dt_imageio_open_exotic,
    { '%', '!', 'P', 'S', '-', 'A', 'd', 'o', 'b', 'e', '-', '3', '.' } },
  // JPEG-XR image
  { DT_FILETYPE_OTHER_LDR, TRUE, 0, 4, _unsupported_type,
    { 'I', 'I', 0xBC, 1 } },
  // JPEG-XS image
  { DT_FILETYPE_OTHER_LDR, TRUE, 0, 12, _unsupported_type,
    { 0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'S', ' ', 0x0D, 0x0A, 0x87, 0x0A } },
  // ========= common non-image file formats, useful for detecting misnamed files =========
  // Zip archive, includes most modern document formats
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 'P', 'K', 0x03, 0x04 } },
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 'P', 'K', 0x05, 0x06 } }, // empty archive
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 'P', 'K', 0x07, 0x08 } }, // spanned archive
  // gzip compressed file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 2, _unsupported_type,
    { 0x1F, 0x8B } },
  // xz compressed file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { 0xFD, '7', 'z', 'X', 'Z' } },
  // bzip2 compressed file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 3, _unsupported_type,
    { 'B', 'Z', 'h' } },
  // 7-Zip compressed file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 6, _unsupported_type,
    { '7', 'z', 0xBC, 0xAF, 0x27, 0x1C } },
  // Zstandard compressed file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 0x28, 0xB5, 0x2F, 0xFD } },
  // XML file, such as .xmp sidecars
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { '<', '?', 'x', 'm', 'l' } },  // UTF-8
  { DT_FILETYPE_NONIMAGE, FALSE, 3, 5, _unsupported_type,
    { '<', '?', 'x', 'm', 'l' } },  // UTF-8 with BOM
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 10, _unsupported_type,
    { '<', 0, '?', 0, 'x', 0, 'm', 0, 'l', 0 } }, // UTF-16LE
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { 0, '<', 0, '?', 0, 'x', 0, 'm', 0, 'l' } }, // UTF-16BE
  // GPX track file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { '<', 'g', 'p', 'x', ' ' } },
  // MPEG-4 video
  { DT_FILETYPE_NONIMAGE, FALSE, 4, 8, _unsupported_type,
    { 'f', 't', 'y', 'p', 'M', 'S', 'N', 'V' } },
  // Flash Video
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 3, _unsupported_type,
    { 'F', 'L', 'V' } },
  // .WAV, .AVI, CorelShow!, or MacroMind movie file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 'R', 'I', 'F', 'F' } },
  // Ogg container for audio/video
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { 'O', 'g', 'g', 'S' } },
  // Postscript document
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 4, _unsupported_type,
    { '%', '!', 'P', 'S' } },
  // UTF-8 text file with BOM
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 3, _unsupported_type,
    { 0xEF, 0xBB, 0xBF } },
  // PDF document
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { '%', 'P', 'D', 'F', '-' } },
  // HTML file
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { '<', 'H', 'T', 'M', 'L' } },
  { DT_FILETYPE_NONIMAGE, FALSE, 0, 5, _unsupported_type,
    { '<', 'h', 't', 'm', 'l' } }
};

// signatures which require additional checks before acceptance
static dt_magic_bytes_t _windows_BMP_signature = { DT_FILETYPE_BMP, FALSE, 0, 2, NULL, { 40, 0 } };

// Note: 'dng' is not included as it can contain anything. We will
// need to open and examine dng images to find out the type of
// content.
static const gchar *_supported_raw[]
    = { "3fr", "ari", "arw", "bay", "cr2", "cr3", "crw", "dc2", "dcr", "erf", "fff",
        "ia",  "iiq", "k25", "kc2", "kdc", "mdc", "mef", "mos", "mrw", "nef", "nrw",
        "orf", "ori", "pef", "raf", "raw", "rw2", "rwl", "sr2", "srf", "srw", "sti",
        "x3f", NULL };
static const gchar *_supported_ldr[]
    = { "bmp", "bmq", "cap", "cin", "cine", "cs1", "dcm",  "gif", "gpr", "j2c",  "j2k",
        "jng", "jp2", "jpc", "jpeg", "jpg", "miff", "mng", "pbm", "pfm",  "pgm",
        "png", "pnm", "ppm", "pxn",  "qoi", "qtk",  "rdc", "tif", "tiff", "webp",
        NULL };
static const gchar *_supported_hdr[]
    = { "avif", "exr", "hdr", "heic", "heif", "hif", "jxl", "pfm", NULL };

static inline gboolean _image_handled(dt_imageio_retval_t ret)
{
  return ret == DT_IMAGEIO_OK || ret == DT_IMAGEIO_CACHE_FULL || ret == DT_IMAGEIO_UNSUPPORTED_FEATURE;
}

static gboolean _memfind(const char *needle, const char *haystack, size_t hs_len)
{
  if(!needle)
    return FALSE;
  const size_t n_len = strlen(needle);
  for(size_t offset = 0; offset < hs_len - n_len; offset++)
  {
    if(haystack[offset] == needle[0] && memcmp(haystack + offset, needle, n_len) == 0)
      return TRUE;
  }
  return FALSE;
}

static const dt_magic_bytes_t *_find_signature(const char *filename)
{
  if(!filename || !*filename)
    return NULL;
  FILE *fin = g_fopen(filename, "rb");
  if(!fin)
    return NULL;
  // read possible signatur block from file
  gchar magicbuf[MAX_SIGNATURE];
  memset(magicbuf, '\0', sizeof(magicbuf));
  size_t count = fread(magicbuf, 1, sizeof(magicbuf), fin);
  fclose(fin);
  if(count < MAX_MAGIC)
    return NULL;
  for(size_t i = 0; i < sizeof(_magic_signatures)/sizeof(_magic_signatures[0]); i++)
  {
    const dt_magic_bytes_t *info = &_magic_signatures[i];
    if(memcmp(magicbuf + info->offset, info->magic, info->length) == 0)
    {
      if(info->searchstring && !_memfind(info->searchstring, magicbuf, sizeof(magicbuf)))
        continue;  // not a match after all
      // any extra checks go here, e.g. if detected as TIFF, try to determine which camera RAW it is
      if(info->filetype == DT_FILETYPE_DJVU)
      {
        // verify that this is actually a DjVu file by checking the secondary signature
        if(memcmp(magicbuf + 12, "DJVU", 4) != 0 && memcmp(magicbuf + 12, "DJVM", 4) != 0 &&
           memcmp(magicbuf + 12, "BM44", 4) != 0)
          continue;
      }
      return info;
    }
  }
  // alternate signature for BMP
  if(magicbuf[0] == 40 && magicbuf[1] == 0 && magicbuf[12] == 1 && magicbuf[13] == 0)
    return &_windows_BMP_signature;
  return NULL;
}

// Note: if some program creates a TIFF file from a raw file which is based
// on a TIFF container, while preserving all Exif data, such a file cannot
// be distinguished from a raw file by its signature.

// We want to support reading such TIFFs, and even those that, by mistake,
// contain metadata specific to raw files. The raw loader may in this case
// conclude that it is reading a raw file and produce wrong image.

// We can fix this by calling TIFF loader first. It checks the file extension
// and limits itself to processing only .tif/.tiff. So it's safe for nearly
// all raw files except those few disguised as TIFF files with .tif extension.
// Obviously, for them, this function should not be called.
static dt_imageio_retval_t _try_open_as_tiff_on_failure_fallback_to_rawspeed
   (dt_image_t *img,
    const char *filename,
    dt_mipmap_buffer_t *mbuf)
{
  dt_imageio_retval_t ret = DT_IMAGEIO_LOAD_FAILED;
  ret = dt_imageio_open_tiff(img, filename, mbuf);
  if(!_image_handled(ret))
    ret = _open_rawspeed(img, filename, mbuf);

  return ret;
}

static dt_imageio_retval_t _open_by_magic_number(dt_image_t *img, const char *filename, dt_mipmap_buffer_t *buf)
{
  const dt_magic_bytes_t *sig = _find_signature(filename);
  if(sig && sig->loader)
    return sig->loader(img, filename, buf);
  return DT_IMAGEIO_UNRECOGNIZED;
}

gboolean dt_imageio_is_raw_by_extension(const char *extension)
{
  const char *ext = g_str_has_prefix(extension, ".") ? extension + 1 : extension;
  for(const char **i = _supported_raw; *i != NULL; i++)
  {
    if(!g_ascii_strcasecmp(ext, *i))
      return TRUE;
  }
  return FALSE;
}

// get the type of image from its extension
dt_image_flags_t dt_imageio_get_type_from_extension(const char *extension)
{
  const char *ext = g_str_has_prefix(extension, ".") ? extension + 1 : extension;
  for(const char **i = _supported_raw; *i != NULL; i++)
  {
    if(!g_ascii_strcasecmp(ext, *i))
    {
      return DT_IMAGE_RAW;
    }
  }
  for(const char **i = _supported_hdr; *i != NULL; i++)
  {
    if(!g_ascii_strcasecmp(ext, *i))
    {
      return DT_IMAGE_HDR;
    }
  }
  for(const char **i = _supported_ldr; *i != NULL; i++)
  {
    if(!g_ascii_strcasecmp(ext, *i))
    {
      return DT_IMAGE_LDR;
    }
  }
  // default to 0
  return 0;
}

// load a full-res thumbnail:
gboolean dt_imageio_large_thumbnail(const char *filename,
                                    uint8_t **buffer,
                                    int32_t *width,
                                    int32_t *height,
                                    dt_colorspaces_color_profile_type_t *color_space)
{
  int res = TRUE;

  uint8_t *buf = NULL;
  char *mime_type = NULL;
  size_t bufsize;

  // get the biggest thumb from exif
  if(dt_exif_get_thumbnail(filename, &buf, &bufsize, &mime_type))
    goto error;

  if(strcmp(mime_type, "image/jpeg") == 0)
  {
    // Decompress the JPG into our own memory format
    dt_imageio_jpeg_t jpg;
    if(dt_imageio_jpeg_decompress_header(buf, bufsize, &jpg))
      goto error;

    *buffer = dt_alloc_align_uint8((size_t)4 * jpg.width * jpg.height);
    if(!*buffer) goto error;

    *width = jpg.width;
    *height = jpg.height;
    // TODO: check if the embedded thumbs have a color space set!
    // currently we assume that it's always sRGB
    *color_space = DT_COLORSPACE_SRGB;
    if(dt_imageio_jpeg_decompress(&jpg, *buffer))
    {
      dt_free_align(*buffer);
      *buffer = NULL;
      goto error;
    }

    res = FALSE;
  }
  else
  {
#ifdef HAVE_GRAPHICSMAGICK
    ExceptionInfo exception;
    Image *image = NULL;
    ImageInfo *image_info = NULL;

    GetExceptionInfo(&exception);
    image_info = CloneImageInfo((ImageInfo *)NULL);

    image = BlobToImage(image_info, buf, bufsize, &exception);

    if(exception.severity != UndefinedException)
      CatchException(&exception);

    if(!image)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_imageio_large_thumbnail GM] thumbnail not found?");
      goto error_gm;
    }

    *width = image->columns;
    *height = image->rows;
    *color_space = DT_COLORSPACE_SRGB; // FIXME: this assumes that
                                       // embedded thumbnails are
                                       // always srgb

    *buffer = dt_alloc_align_uint8(4 * image->columns * image->rows);
    if(!*buffer) goto error_gm;

    for(uint32_t row = 0; row < image->rows; row++)
    {
      uint8_t *bufprt = *buffer + (size_t)4 * row * image->columns;
      const int gm_ret = DispatchImage(image, 0, row, image->columns, 1, "RGBP",
                                       CharPixel, bufprt, &exception);

      if(exception.severity != UndefinedException) CatchException(&exception);

      if(gm_ret != MagickPass)
      {
        dt_print(DT_DEBUG_ALWAYS,
                 "[dt_imageio_large_thumbnail GM] error_gm reading thumbnail");
        dt_free_align(*buffer);
        *buffer = NULL;
        goto error_gm;
      }
    }

    res = FALSE;

  error_gm:
    if(image) DestroyImage(image);
    if(image_info) DestroyImageInfo(image_info);
    DestroyExceptionInfo(&exception);
    if(res) goto error;
#elif defined HAVE_IMAGEMAGICK
    MagickWand *image = NULL;
    MagickBooleanType mret;

    image = NewMagickWand();
    mret = MagickReadImageBlob(image, buf, bufsize);

    if(mret != MagickTrue)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_imageio_large_thumbnail IM] thumbnail not found?");
      goto error_im;
    }

    *width = MagickGetImageWidth(image);
    *height = MagickGetImageHeight(image);

    switch(MagickGetImageColorspace(image))
    {
      case sRGBColorspace:
        *color_space = DT_COLORSPACE_SRGB;
        break;
      default:
        dt_print(DT_DEBUG_ALWAYS,
                 "[dt_imageio_large_thumbnail IM] could not map colorspace, using sRGB");
        *color_space = DT_COLORSPACE_SRGB;
        break;
    }

    *buffer = malloc(sizeof(uint8_t) * (*width) * (*height) * 4);
    if(*buffer == NULL)
      goto error_im;

    mret = MagickExportImagePixels(image, 0, 0, *width, *height, "RGBP",
                                   CharPixel, *buffer);
    if(mret != MagickTrue)
    {
      free(*buffer);
      *buffer = NULL;
      dt_print(DT_DEBUG_ALWAYS,
          "[dt_imageio_large_thumbnail IM] error while reading thumbnail");
      goto error_im;
    }

    res = FALSE;

error_im:
    DestroyMagickWand(image);
    if(res) goto error;
#else
    dt_print(DT_DEBUG_ALWAYS,
      "[dt_imageio_large_thumbnail] error: The thumbnail image is not in "
      "JPEG format, and DT was built without neither GraphicsMagick or "
      "ImageMagick. Please rebuild DT with GraphicsMagick or ImageMagick "
      "support enabled.");
#endif
  }

  if(res)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[dt_imageio_large_thumbnail] error: Not a supported thumbnail "
             "image format or broken thumbnail: %s",
             mime_type);
    goto error;
  }

error:
  free(mime_type);
  free(buf);
  return res;
}

gboolean dt_imageio_has_mono_preview(const char *filename)
{
  dt_colorspaces_color_profile_type_t color_space;
  uint8_t *tmp = NULL;
  int32_t thumb_width = 0, thumb_height = 0;
  gboolean mono = FALSE;

  if(dt_imageio_large_thumbnail(filename, &tmp, &thumb_width,
                                &thumb_height, &color_space))
    goto cleanup;
  if((thumb_width < 32) || (thumb_height < 32) || (tmp == NULL))
    goto cleanup;

  mono = TRUE;
  for(int y = 0; y < thumb_height; y++)
  {
    uint8_t *in = (uint8_t *)tmp + (size_t)4 * y * thumb_width;
    for(int x = 0; x < thumb_width; x++, in += 4)
    {
      if((in[0] != in[1]) || (in[0] != in[2]) || (in[1] != in[2]))
      {
        mono = FALSE;
        goto cleanup;
      }
    }
  }

  cleanup:

  dt_print(DT_DEBUG_IMAGEIO,
           "[dt_imageio_has_mono_preview] testing `%s', monochrome=%s, %ix%i",
           filename, STR_YESNO(mono), thumb_width, thumb_height);
  dt_free_align(tmp);
  return mono;
}

void dt_imageio_flip_buffers(char *out,
                             const char *in,
                             const size_t bpp,
                             const int wd,
                             const int ht,
                             const int fwd,
                             const int fht,
                             const int stride,
                             const dt_image_orientation_t orientation)
{
  if(!orientation)
  {
    DT_OMP_FOR()
    for(int j = 0; j < ht; j++)
      memcpy(out + (size_t)j * bpp * wd, in + (size_t)j * stride, bpp * wd);
    return;
  }
  ssize_t ii = 0;
  ssize_t jj = 0;
  ssize_t si = (ssize_t)bpp;
  ssize_t sj = (ssize_t)wd * (ssize_t)bpp;
  if(orientation & ORIENTATION_SWAP_XY)
  {
    sj = (ssize_t)bpp;
    si = (ssize_t)ht * (ssize_t)bpp;
  }
  if(orientation & ORIENTATION_FLIP_Y)
  {
    jj = (ssize_t)fht - jj - 1;
    sj = -sj;
  }
  if(orientation & ORIENTATION_FLIP_X)
  {
    ii = (ssize_t)fwd - ii - 1;
    si = -si;
  }
  DT_OMP_FOR()
  for(int j = 0; j < ht; j++)
  {
    char *out2 = out + (size_t)llabs(sj) * (size_t)jj + (size_t)llabs(si) * (size_t)ii + sj * (ssize_t)j;
    const char *in2 = in + (size_t)stride * (size_t)j;
    for(int i = 0; i < wd; i++)
    {
      memcpy(out2, in2, bpp);
      in2 += bpp;
      out2 += si;
    }
  }
}

void dt_imageio_flip_buffers_ui8_to_float(float *out,
                                          const uint8_t *in,
                                          const float black,
                                          const float white,
                                          const int ch,
                                          const int wd,
                                          const int ht,
                                          const int fwd,
                                          const int fht,
                                          const int stride,
                                          const dt_image_orientation_t orientation)
{
  const float scale = 1.0f / (white - black);
  if(!orientation)
  {
    DT_OMP_FOR()
    for(int j = 0; j < ht; j++)
      for(int i = 0; i < wd; i++)
        for(int k = 0; k < ch; k++)
          out[4 * ((size_t)j * wd + i) + k] =
            (in[(size_t)j * stride + (size_t)ch * i + k] - black) * scale;
    return;
  }
  ssize_t ii = 0;
  ssize_t jj = 0;
  ssize_t si = 4;
  ssize_t sj = (ssize_t)wd * 4;
  if(orientation & ORIENTATION_SWAP_XY)
  {
    sj = 4;
    si = (ssize_t)ht * 4;
  }
  if(orientation & ORIENTATION_FLIP_Y)
  {
    jj = (ssize_t)fht - jj - 1;
    sj = -sj;
  }
  if(orientation & ORIENTATION_FLIP_X)
  {
    ii = (ssize_t)fwd - ii - 1;
    si = -si;
  }
  DT_OMP_FOR()
  for(int j = 0; j < ht; j++)
  {
    float *out2 = out + (size_t)llabs(sj) * (size_t)jj + (size_t)llabs(si) * (size_t)ii + sj * (ssize_t)j;
    const uint8_t *in2 = in + (size_t)stride * (size_t)j;
    for(int i = 0; i < wd; i++)
    {
      for(int k = 0; k < ch; k++) out2[k] = (in2[k] - black) * scale;
      in2 += ch;
      out2 += si;
    }
  }
}

gboolean dt_imageio_is_ldr(const char *filename)
{
  const dt_magic_bytes_t *sig = _find_signature(filename);
  return sig && !sig->hdr;
}

void dt_imageio_to_fractional(const float in,
                              uint32_t *num,
                              uint32_t *den)
{
  if(!(in >= 0))
  {
    *num = *den = 0;
    return;
  }
  *den = 1;
  *num = (int)(in * *den + .5f);

  while(fabsf(*num / (float)*den - in) > 0.001f)
  {
    *den *= 10;
    *num = (int)(in * *den + .5f);
  }
}

gboolean dt_imageio_export(const dt_imgid_t imgid,
                           const char *filename,
                           dt_imageio_module_format_t *format,
                           dt_imageio_module_data_t *format_params,
                           const gboolean high_quality,
                           const gboolean upscale,
                           const gboolean is_scaling,
                           const double scale_factor,
                           const gboolean copy_metadata,
                           const gboolean export_masks,
                           const dt_colorspaces_color_profile_type_t icc_type,
                           const gchar *icc_filename,
                           const dt_iop_color_intent_t icc_intent,
                           dt_imageio_module_storage_t *storage,
                           dt_imageio_module_data_t *storage_params,
                           const int num,
                           const int total,
                           dt_export_metadata_t *metadata)
{
  if(strcmp(format->mime(format_params), "x-copy") == 0)
    /* This is a just a copy, skip process and just export */
    return (format->write_image(format_params, filename, NULL, icc_type,
                               icc_filename, NULL, 0, imgid, num, total, NULL,
                               export_masks)) != 0;
  else
  {
    return dt_imageio_export_with_flags(imgid, filename, format, format_params,
                                        FALSE, FALSE, high_quality, upscale,
                                        is_scaling, scale_factor, FALSE, NULL, copy_metadata,
                                        export_masks, icc_type, icc_filename,
                                        icc_intent, storage, storage_params,
                                        num, total, metadata, -1);
  }
}


static double _get_pipescale(dt_dev_pixelpipe_t *pipe,
                             const int width,
                             const int height,
                             const double max_scale)
{
  const double scalex = width > 0
    ? fmin((double)width / (double)pipe->processed_width, max_scale)
    : max_scale;

  const double scaley = height > 0
    ? fmin((double)height / (double)pipe->processed_height, max_scale)
    : max_scale;

  return fmin(scalex, scaley);
}

#ifdef _WIN32
#define _DT_FSEEK64(fp, off) _fseeki64((fp), (__int64)(off), SEEK_SET)
#else
#define _DT_FSEEK64(fp, off) fseeko((fp), (off_t)(off), SEEK_SET)
#endif

typedef struct _dt_fast_tiff_ifd_t
{
  uint32_t width;
  uint32_t height;
  uint32_t bps;
  uint32_t spp;
  uint32_t compression;
  uint32_t photometric;
  uint32_t planar;
  uint32_t rows_per_strip;
  uint32_t strip_count;
  uint32_t strip_offsets_type;
  uint64_t strip_offsets_pos;
  uint64_t strip_offsets_inline;
  uint8_t strip_offsets_inline_raw[8];
  uint32_t tile_width;
  uint32_t has_active_area;
  uint32_t has_black;
  uint32_t black_level[4];
  uint32_t has_white;
  uint32_t white_level;
  uint64_t icc_pos;
  uint32_t icc_len;
  uint16_t illum1;
  uint16_t illum2;
  gboolean has_cm1;
  float cm1[9];
  gboolean has_cm2;
  float cm2[9];
  gboolean has_wb;
  double wb[4];
  uint16_t extra_sample_type;
} _dt_fast_tiff_ifd_t;

static inline uint16_t _dt_rd16(const uint8_t *p, gboolean big_endian)
{
  return big_endian ? (uint16_t)(((uint16_t)p[0] << 8) | p[1])
                    : (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}

static inline uint32_t _dt_rd32(const uint8_t *p, gboolean big_endian)
{
  return big_endian
    ? (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3])
    : (((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0]);
}

static inline uint64_t _dt_rd64(const uint8_t *p, gboolean big_endian)
{
  return big_endian
    ? (((uint64_t)_dt_rd32(p, TRUE) << 32) | (uint64_t)_dt_rd32(p + 4, TRUE))
    : (((uint64_t)_dt_rd32(p + 4, FALSE) << 32) | (uint64_t)_dt_rd32(p, FALSE));
}

static gboolean _dt_read_srat9(FILE *fp, uint64_t pos, gboolean big_endian, float out[9])
{
  uint8_t buf[72];
  if(_DT_FSEEK64(fp, pos) != 0 || fread(buf, 1, 72, fp) != 72) return FALSE;
  for(int i = 0; i < 9; i++)
  {
    const int32_t num = (int32_t)_dt_rd32(buf + 8 * i, big_endian);
    const int32_t den = (int32_t)_dt_rd32(buf + 8 * i + 4, big_endian);
    if(den == 0) return FALSE;
    out[i] = (float)num / (float)den;
  }
  return TRUE;
}

static gboolean _dt_parse_tiff_ifd(FILE *fp,
                                   uint64_t ifd_off,
                                   gboolean big_endian,
                                   gboolean bigtiff,
                                   _dt_fast_tiff_ifd_t *out,
                                   uint64_t *subifds,
                                   int *num_subifds,
                                   int max_subifds)
{
  memset(out, 0, sizeof(*out));
  out->planar = 1;
  out->compression = 1;
  gboolean saw_active_area = FALSE;
  gboolean active_area_parsed = FALSE;
  uint32_t active_area[4] = { 0, 0, 0, 0 };

  if(_DT_FSEEK64(fp, ifd_off) != 0) return FALSE;
  uint64_t n_entries = 0;
  if(bigtiff)
  {
    uint8_t cnt_buf[8];
    if(fread(cnt_buf, 1, 8, fp) != 8) return FALSE;
    n_entries = _dt_rd64(cnt_buf, big_endian);
  }
  else
  {
    uint8_t cnt_buf[2];
    if(fread(cnt_buf, 1, 2, fp) != 2) return FALSE;
    n_entries = _dt_rd16(cnt_buf, big_endian);
  }
  if(n_entries == 0 || n_entries > 4096) return FALSE;

  const size_t entry_sz = bigtiff ? 20 : 12;
  const size_t inline_max = bigtiff ? 8 : 4;
  uint8_t *entries = malloc((size_t)n_entries * entry_sz);
  if(!entries) return FALSE;
  if(fread(entries, entry_sz, (size_t)n_entries, fp) != (size_t)n_entries)
  {
    free(entries);
    return FALSE;
  }

  for(uint64_t e = 0; e < n_entries; e++)
  {
    const uint8_t *ep = entries + (size_t)e * entry_sz;
    const uint16_t tag = _dt_rd16(ep, big_endian);
    const uint16_t typ = _dt_rd16(ep + 2, big_endian);
    const uint64_t cnt64 = bigtiff ? _dt_rd64(ep + 4, big_endian) : (uint64_t)_dt_rd32(ep + 4, big_endian);
    const uint8_t *valp = ep + (bigtiff ? 12 : 8);
    const uint64_t val64 = bigtiff ? _dt_rd64(valp, big_endian) : (uint64_t)_dt_rd32(valp, big_endian);
    uint64_t val_scalar = val64;
    if(cnt64 == 1)
    {
      if(typ == 3) val_scalar = _dt_rd16(valp, big_endian);
      else if(typ == 4) val_scalar = _dt_rd32(valp, big_endian);
      else if(typ == 16 || typ == 18) val_scalar = val64;
    }

    switch(tag)
    {
      case 256: out->width = (uint32_t)val_scalar; break;
      case 257: out->height = (uint32_t)val_scalar; break;
      case 258:
        if(cnt64 == 1)
          out->bps = (uint32_t)val_scalar;
        else if(typ == 3 && cnt64 >= 2 && cnt64 <= 4)
        {
          uint8_t bbuf[8];
          const size_t bbytes = (size_t)cnt64 * 2;
          gboolean have_bps = FALSE;
          if(bbytes <= inline_max)
          {
            memcpy(bbuf, valp, bbytes);
            have_bps = TRUE;
          }
          else if(_DT_FSEEK64(fp, val64) == 0 && fread(bbuf, 2, (size_t)cnt64, fp) == (size_t)cnt64)
          {
            have_bps = TRUE;
          }
          if(have_bps)
          {
            const uint16_t b0 = _dt_rd16(bbuf, big_endian);
            gboolean same = TRUE;
            for(uint64_t k = 1; k < cnt64; k++)
              if(_dt_rd16(bbuf + 2 * k, big_endian) != b0) same = FALSE;
            out->bps = same ? b0 : 0;
          }
        }
        break;
      case 259: out->compression = (uint32_t)val_scalar; break;
      case 262: out->photometric = (uint32_t)val_scalar; break;
      case 273:
        if(cnt64 <= 0x1000000ULL)
        {
          out->strip_count = (uint32_t)cnt64;
          out->strip_offsets_type = typ;
          out->strip_offsets_pos = val64;
          out->strip_offsets_inline = val_scalar;
          memcpy(out->strip_offsets_inline_raw, valp, inline_max);
        }
        break;
      case 277: out->spp = (uint32_t)val_scalar; break;
      case 278: out->rows_per_strip = (uint32_t)val_scalar; break;
      case 284: out->planar = (uint32_t)val_scalar; break;
      case 322: out->tile_width = (uint32_t)val_scalar; break;
      case 338: /* ExtraSamples: 0 = unspecified (scanner IR), 1 = assoc alpha, 2 = unassoc alpha */
        if(cnt64 >= 1) out->extra_sample_type = (uint16_t)val_scalar;
        break;
      case 330:
        if(subifds && num_subifds && cnt64 >= 1)
        {
          if(cnt64 == 1)
          {
            if(*num_subifds < max_subifds) subifds[(*num_subifds)++] = val_scalar;
          }
          else
          {
            const size_t esz = (typ == 16 || typ == 18) ? 8 : 4;
            const uint64_t to_read = (cnt64 < (uint64_t)max_subifds) ? cnt64 : (uint64_t)max_subifds;
            uint8_t sbuf[32];
            if(to_read <= 4 && to_read * esz <= sizeof(sbuf))
            {
              gboolean ok_sub = FALSE;
              if(cnt64 * esz <= inline_max)
              {
                memcpy(sbuf, valp, (size_t)(to_read * esz));
                ok_sub = TRUE;
              }
              else if(_DT_FSEEK64(fp, val64) == 0 && fread(sbuf, esz, (size_t)to_read, fp) == (size_t)to_read)
              {
                ok_sub = TRUE;
              }
              if(ok_sub)
              {
                for(uint64_t k = 0; k < to_read && *num_subifds < max_subifds; k++)
                  subifds[(*num_subifds)++] = (esz == 8) ? _dt_rd64(sbuf + 8 * k, big_endian)
                                                         : (uint64_t)_dt_rd32(sbuf + 4 * k, big_endian);
              }
            }
          }
        }
        break;
      case 34675:
        if(cnt64 > 128 && cnt64 < 16 * 1024 * 1024)
        {
          out->icc_pos = val64;
          out->icc_len = (uint32_t)cnt64;
        }
        break;
      case 50714: /* BlackLevel */
        if(cnt64 == 1 && (typ == 3 || typ == 4))
        {
          out->has_black = 1;
          for(int k = 0; k < 4; k++) out->black_level[k] = (uint32_t)val_scalar;
        }
        break;
      case 50717: /* WhiteLevel */
        if(cnt64 >= 1 && (typ == 3 || typ == 4))
        {
          if(cnt64 == 1)
          {
            out->has_white = 1;
            out->white_level = (uint32_t)val_scalar;
          }
          else
          {
            uint8_t wbuf[4];
            const size_t esz = (typ == 3) ? 2 : 4;
            if(cnt64 * esz <= inline_max)
            {
              out->has_white = 1;
              out->white_level = (typ == 3) ? _dt_rd16(valp, big_endian) : _dt_rd32(valp, big_endian);
            }
            else if(_DT_FSEEK64(fp, val64) == 0 && fread(wbuf, esz, 1, fp) == 1)
            {
              out->has_white = 1;
              out->white_level = (typ == 3) ? _dt_rd16(wbuf, big_endian) : _dt_rd32(wbuf, big_endian);
            }
          }
        }
        break;
      case 50721: /* ColorMatrix1 */
        if(typ == 10 && cnt64 >= 9)
          out->has_cm1 = _dt_read_srat9(fp, val64, big_endian, out->cm1);
        break;
      case 50722: /* ColorMatrix2 */
        if(typ == 10 && cnt64 >= 9)
          out->has_cm2 = _dt_read_srat9(fp, val64, big_endian, out->cm2);
        break;
      case 50728: /* AsShotNeutral */
        if(typ == 5 && cnt64 >= 3)
        {
          uint8_t wbuf[24];
          if(_DT_FSEEK64(fp, val64) == 0 && fread(wbuf, 1, 24, fp) == 24)
          {
            gboolean ok_wb = TRUE;
            for(int k = 0; k < 3; k++)
            {
              const uint32_t num = _dt_rd32(wbuf + 8 * k, big_endian);
              const uint32_t den = _dt_rd32(wbuf + 8 * k + 4, big_endian);
              if(num == 0 || den == 0) { ok_wb = FALSE; break; }
              out->wb[k] = (double)den / (double)num;
            }
            if(ok_wb)
            {
              out->wb[3] = out->wb[1];
              out->has_wb = TRUE;
            }
          }
        }
        break;
      case 50778: out->illum1 = (uint16_t)val_scalar; break;
      case 50779: out->illum2 = (uint16_t)val_scalar; break;
      case 50829: /* ActiveArea: top, left, bottom, right */
        saw_active_area = TRUE;
        if((typ == 3 || typ == 4) && cnt64 == 4)
        {
          const size_t esz = (typ == 3) ? 2 : 4;
          uint8_t abuf[16];
          gboolean ok_aa = FALSE;
          if(4 * esz <= inline_max)
          {
            memcpy(abuf, valp, 4 * esz);
            ok_aa = TRUE;
          }
          else if(_DT_FSEEK64(fp, val64) == 0 && fread(abuf, esz, 4, fp) == 4)
          {
            ok_aa = TRUE;
          }
          if(ok_aa)
          {
            for(int k = 0; k < 4; k++)
              active_area[k] = (esz == 2) ? (uint32_t)_dt_rd16(abuf + 2 * k, big_endian)
                                          : _dt_rd32(abuf + 4 * k, big_endian);
            active_area_parsed = TRUE;
          }
        }
        break;
      default: break;
    }
  }
  free(entries);
  if(saw_active_area)
  {
    if(!active_area_parsed
       || active_area[0] != 0
       || active_area[1] != 0
       || active_area[2] != out->height
       || active_area[3] != out->width)
      out->has_active_area = 1;
  }
  if(out->rows_per_strip == 0) out->rows_per_strip = out->height;
  return (out->width > 0 && out->height > 0);
}

static gboolean _dt_ifd_is_uncompressed_rgb(const _dt_fast_tiff_ifd_t *ifd)
{
  if(!ifd || ifd->tile_width != 0 || ifd->has_active_area) return FALSE;
  if(ifd->compression != 1 || ifd->planar != 1) return FALSE;
  if(ifd->bps != 16 && ifd->bps != 8) return FALSE;
  if((ifd->spp == 3 || ifd->spp == 4) && (ifd->photometric == 2 || ifd->photometric == 34892))
    ;
  else if((ifd->spp == 1 || ifd->spp == 2)
          && (ifd->photometric == 0 || ifd->photometric == 1 || ifd->photometric == 34892))
    ;
  else
    return FALSE;
  if(ifd->strip_count == 0 || ifd->rows_per_strip == 0) return FALSE;
  if((uint64_t)ifd->width * (uint64_t)ifd->height < 16000000ULL) return FALSE;
  return TRUE;
}

/* Fast stride-read thumbnail proxy for huge (16MP-1000MP+, Classic TIFF & >4GB BigTIFF) uncompressed RGB Linear DNG & TIFF scans.
   Reads only ~6-12% of rows directly from disk via 64-bit strip offsets instead of loading 1.2-10+ GB float4
   into DT_MIPMAP_FULL, cutting lighttable thumbnail time by 10-20x with zero effect on Darkroom or Export. */
static float *_dt_try_load_fast_rgb_thumb_proxy(dt_image_t *img,
                                                int req_w,
                                                int req_h,
                                                int *out_pw,
                                                int *out_ph,
                                                float *out_iscale,
                                                uint8_t **out_icc)
{
  if(!img) return NULL;
  if(out_icc) *out_icc = NULL;

  char fullpath[PATH_MAX] = { 0 };
  gboolean from_cache = TRUE;
  dt_image_full_path(img->id, fullpath, sizeof(fullpath), &from_cache);
  if(!fullpath[0]) return NULL;

  FILE *fp = g_fopen(fullpath, "rb");
  if(!fp) return NULL;

  uint8_t hdr[16];
  if(fread(hdr, 1, 8, fp) != 8)
  {
    fclose(fp);
    return NULL;
  }

  gboolean big_endian = FALSE;
  if(hdr[0] == 'I' && hdr[1] == 'I') big_endian = FALSE;
  else if(hdr[0] == 'M' && hdr[1] == 'M') big_endian = TRUE;
  else
  {
    fclose(fp);
    return NULL;
  }

  const uint16_t magic = _dt_rd16(hdr + 2, big_endian);
  gboolean bigtiff = FALSE;
  uint64_t ifd0_off = 0;
  if(magic == 42)
  {
    ifd0_off = (uint64_t)_dt_rd32(hdr + 4, big_endian);
  }
  else if(magic == 43)
  {
    /* BigTIFF: bytes 4..5 = 8 (offset byte size), bytes 6..7 = 0, bytes 8..15 = 64-bit IFD0 offset */
    if(_dt_rd16(hdr + 4, big_endian) != 8 || _dt_rd16(hdr + 6, big_endian) != 0
       || fread(hdr + 8, 1, 8, fp) != 8)
    {
      fclose(fp);
      return NULL;
    }
    bigtiff = TRUE;
    ifd0_off = _dt_rd64(hdr + 8, big_endian);
  }
  else
  {
    fclose(fp);
    return NULL;
  }

  _dt_fast_tiff_ifd_t root_ifd = { 0 };
  _dt_fast_tiff_ifd_t best = { 0 };
  gboolean found = FALSE;
  uint64_t subifds[4] = { 0 };
  int num_subifds = 0;

  if(_dt_parse_tiff_ifd(fp, ifd0_off, big_endian, bigtiff, &root_ifd, subifds, &num_subifds, 4)
     && _dt_ifd_is_uncompressed_rgb(&root_ifd))
  {
    best = root_ifd;
    found = TRUE;
  }
  for(int s = 0; s < num_subifds; s++)
  {
    _dt_fast_tiff_ifd_t cand;
    if(_dt_parse_tiff_ifd(fp, subifds[s], big_endian, bigtiff, &cand, NULL, NULL, 0)
       && _dt_ifd_is_uncompressed_rgb(&cand))
    {
      if(!found || (uint64_t)cand.width * cand.height > (uint64_t)best.width * best.height)
      {
        best = cand;
        found = TRUE;
      }
    }
  }

  if(!found)
  {
    fclose(fp);
    return NULL;
  }

  /* Target proxy resolution: 1.5x requested thumbnail size (640..1600 for grid, up to 2560 for fullscreen preview) */
  const int req_long = MAX(req_w, req_h) > 0 ? MAX(req_w, req_h) : 720;
  const int target_long = (req_long > 1440)
    ? MIN(req_long, 2560)
    : CLAMP((req_long * 3) / 2, 640, 1600);
  const uint32_t orig_long = MAX(best.width, best.height);
  if(orig_long <= (uint32_t)target_long * 2)
  {
    fclose(fp);
    return NULL;
  }

  const double sc = (double)target_long / (double)orig_long;
  const int pw = MAX(64, (int)llround((double)best.width * sc));
  const int ph = MAX(64, (int)llround((double)best.height * sc));

  /* Read 64-bit strip offsets table (supports SHORT, LONG, and BigTIFF LONG8) */
  uint64_t *strips = malloc((size_t)best.strip_count * sizeof(uint64_t));
  if(!strips)
  {
    fclose(fp);
    return NULL;
  }
  if(best.strip_count == 1)
  {
    strips[0] = best.strip_offsets_inline;
  }
  else
  {
    size_t elem_sz = 0;
    if(best.strip_offsets_type == 3) elem_sz = 2;
    else if(best.strip_offsets_type == 4) elem_sz = 4;
    else if(best.strip_offsets_type == 16) elem_sz = 8;
    else
    {
      free(strips);
      fclose(fp);
      return NULL;
    }
    const size_t inline_max = bigtiff ? 8 : 4;
    const size_t table_bytes = (size_t)best.strip_count * elem_sz;
    if(table_bytes <= inline_max)
    {
      for(uint32_t i = 0; i < best.strip_count; i++)
      {
        if(elem_sz == 2) strips[i] = _dt_rd16(best.strip_offsets_inline_raw + 2 * i, big_endian);
        else if(elem_sz == 4) strips[i] = _dt_rd32(best.strip_offsets_inline_raw + 4 * i, big_endian);
        else strips[i] = _dt_rd64(best.strip_offsets_inline_raw + 8 * i, big_endian);
      }
    }
    else
    {
      uint8_t *raw_st = malloc(table_bytes);
      if(!raw_st || _DT_FSEEK64(fp, best.strip_offsets_pos) != 0
         || fread(raw_st, elem_sz, best.strip_count, fp) != best.strip_count)
      {
        free(raw_st);
        free(strips);
        fclose(fp);
        return NULL;
      }
      for(uint32_t i = 0; i < best.strip_count; i++)
      {
        if(elem_sz == 2) strips[i] = _dt_rd16(raw_st + 2 * i, big_endian);
        else if(elem_sz == 4) strips[i] = _dt_rd32(raw_st + 4 * i, big_endian);
        else strips[i] = _dt_rd64(raw_st + 8 * i, big_endian);
      }
      free(raw_st);
    }
  }

  /* Optionally read embedded ICC profile for TIFFs (or DNGs carrying tag 34675) */
  uint64_t icc_pos = best.icc_len ? best.icc_pos : root_ifd.icc_pos;
  uint32_t icc_len = best.icc_len ? best.icc_len : root_ifd.icc_len;
  uint8_t *icc_buf = NULL;
  if(icc_len > 0 && out_icc)
  {
    icc_buf = malloc(icc_len);
    if(icc_buf && (_DT_FSEEK64(fp, icc_pos) != 0 || fread(icc_buf, 1, icc_len, fp) != icc_len))
    {
      free(icc_buf);
      icc_buf = NULL;
      icc_len = 0;
    }
  }

  const size_t bytes_per_sample = best.bps / 8;
  const size_t src_row_bytes = (size_t)best.width * best.spp * bytes_per_sample;
  uint8_t *row_buf = malloc(src_row_bytes);
  float *proxy = dt_alloc_align_float((size_t)4 * pw * ph);
  if(!row_buf || !proxy)
  {
    free(icc_buf);
    free(row_buf);
    dt_free_align(proxy);
    free(strips);
    fclose(fp);
    return NULL;
  }

  const float inv_max = (best.bps == 16) ? (1.0f / 65535.0f) : (1.0f / 255.0f);
  const double step_x = (double)best.width / (double)pw;
  const gboolean maybe_ir = (best.spp == 4 || best.spp == 2)
                            && (best.photometric == 34892 || best.extra_sample_type == 0);
  const gboolean miniswhite = (best.photometric == 0);
  float ir_min = 2.0f, ir_max = -1.0f;
  gboolean ok = TRUE;

  for(int py = 0; py < ph; py++)
  {
    uint32_t src_y = (uint32_t)(((uint64_t)py * best.height + best.height / 2) / (uint64_t)ph);
    if(src_y >= best.height) src_y = best.height - 1;
    const uint32_t strip_idx = src_y / best.rows_per_strip;
    if(strip_idx >= best.strip_count)
    {
      ok = FALSE;
      break;
    }
    const uint64_t file_off = (uint64_t)strips[strip_idx]
                            + (uint64_t)(src_y % best.rows_per_strip) * (uint64_t)src_row_bytes;
    if(_DT_FSEEK64(fp, file_off) != 0 || fread(row_buf, 1, src_row_bytes, fp) != src_row_bytes)
    {
      ok = FALSE;
      break;
    }

    float *dst = proxy + (size_t)4 * py * pw;
    for(int px = 0; px < pw; px++)
    {
      const double fx0 = px * step_x;
      /* 4-tap horizontal box sample across [fx0, fx0 + step_x) for clean anti-aliased thumbnails */
      float acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int t = 0; t < 4; t++)
      {
        uint32_t sx = (uint32_t)(fx0 + ((t + 0.5) * 0.25) * step_x);
        if(sx >= best.width) sx = best.width - 1;
        const uint8_t *sp = row_buf + (size_t)sx * best.spp * bytes_per_sample;
        if(best.spp >= 3)
        {
          if(best.bps == 16)
          {
            acc[0] += (float)_dt_rd16(sp, big_endian);
            acc[1] += (float)_dt_rd16(sp + 2, big_endian);
            acc[2] += (float)_dt_rd16(sp + 4, big_endian);
            if(maybe_ir) acc[3] += (float)_dt_rd16(sp + 6, big_endian);
          }
          else
          {
            acc[0] += (float)sp[0];
            acc[1] += (float)sp[1];
            acc[2] += (float)sp[2];
            if(maybe_ir) acc[3] += (float)sp[3];
          }
        }
        else
        {
          if(best.bps == 16)
          {
            acc[0] += (float)_dt_rd16(sp, big_endian);
            if(maybe_ir && best.spp == 2) acc[3] += (float)_dt_rd16(sp + 2, big_endian);
          }
          else
          {
            acc[0] += (float)sp[0];
            if(maybe_ir && best.spp == 2) acc[3] += (float)sp[1];
          }
        }
      }
      const float scale4 = 0.25f * inv_max;
      if(best.spp >= 3)
      {
        dst[4 * px + 0] = acc[0] * scale4;
        dst[4 * px + 1] = acc[1] * scale4;
        dst[4 * px + 2] = acc[2] * scale4;
      }
      else
      {
        float g = acc[0] * scale4;
        if(miniswhite) g = 1.0f - g;
        dst[4 * px + 0] = g;
        dst[4 * px + 1] = g;
        dst[4 * px + 2] = g;
      }
      if(maybe_ir)
      {
        const float ir_v = acc[3] * scale4;
        dst[4 * px + 3] = ir_v;
        if(ir_v < ir_min) ir_min = ir_v;
        if(ir_v > ir_max) ir_max = ir_v;
      }
      else
      {
        dst[4 * px + 3] = 0.0f;
      }
    }
  }

  if(ok && maybe_ir)
  {
    if(best.photometric == 34892 || (ir_max - ir_min > 1e-4f && ir_min < 0.9995f))
    {
      img->flags |= DT_IMAGE_HAS_IR;
    }
    else
    {
      for(size_t k = 3; k < (size_t)4 * pw * ph; k += 4)
        proxy[k] = 0.0f;
    }
  }

  free(row_buf);
  free(strips);
  fclose(fp);

  if(!ok)
  {
    free(icc_buf);
    dt_free_align(proxy);
    return NULL;
  }

  /* Populate image descriptor identically to dt_imageio_open_rawspeed_sraw / tiff */
  img->width = (int32_t)best.width;
  img->height = (int32_t)best.height;
  img->crop_x = img->crop_y = img->crop_right = img->crop_bottom = 0;
  img->p_width = img->width;
  img->p_height = img->height;
  img->buf_dsc.channels = 4;
  img->buf_dsc.datatype = TYPE_FLOAT;
  img->buf_dsc.cst = IOP_CS_RGB;
  img->buf_dsc.filters = 0u;
  img->load_status = DT_IMAGEIO_OK;
  for(int k = 0; k < 4; k++) img->buf_dsc.processed_maximum[k] = 1.0f;

  if(best.photometric == 34892)
  {
    img->flags &= ~(DT_IMAGE_LDR | DT_IMAGE_RAW | DT_IMAGE_MONOCHROME);
    img->flags |= DT_IMAGE_S_RAW;
    if(best.spp <= 2)
      img->flags |= DT_IMAGE_MONOCHROME;
    img->loader = LOADER_RAWSPEED;
    img->raw_black_level = best.has_black ? best.black_level[0] : 0;
    for(int k = 0; k < 4; k++)
      img->raw_black_level_separate[k] = best.has_black ? best.black_level[k] : 0;
    img->raw_white_point = best.has_white ? best.white_level : ((best.bps == 16) ? 65535 : 255);

    const _dt_fast_tiff_ifd_t *m_src = &root_ifd;
    const float *cm = NULL;
    if(m_src->illum1 == 21 && m_src->has_cm1) cm = m_src->cm1;
    else if(m_src->illum2 == 21 && m_src->has_cm2) cm = m_src->cm2;
    else if(best.illum1 == 21 && best.has_cm1) cm = best.cm1;
    else if(best.illum2 == 21 && best.has_cm2) cm = best.cm2;
    /* Fallback for scanner DNGs (e.g. Epson V700/V800/V850) where CalibrationIlluminant1 is undefined */
    else if(m_src->has_cm1) cm = m_src->cm1;
    else if(best.has_cm1) cm = best.cm1;
    else if(m_src->has_cm2) cm = m_src->cm2;
    else if(best.has_cm2) cm = best.cm2;
    if(cm)
    {
      for(int k = 0; k < 3; k++)
        for(int i = 0; i < 3; i++)
          img->adobe_XYZ_to_CAM[k][i] = cm[k * 3 + i];
      for(int i = 0; i < 3; i++)
        img->adobe_XYZ_to_CAM[3][i] = 0.0f;
      if(!dt_is_valid_colormatrix(img->d65_color_matrix[0]))
      {
        for(int j = 0; j < 9; j++)
          img->d65_color_matrix[j] = cm[j];
      }
    }
    if(m_src->has_wb || best.has_wb)
    {
      const double *wb = m_src->has_wb ? m_src->wb : best.wb;
      for(int k = 0; k < 4; k++) img->wb_coeffs[k] = wb[k];
    }
    else
    {
      /* scanner Linear DNGs without AsShotNeutral (e.g. VueScan / Epson V700) are already
         neutral: never let "as shot" fall back to a colour-matrix derived guess */
      for(int k = 0; k < 4; k++) img->wb_coeffs[k] = 1.0;
    }
  }
  else
  {
    img->flags &= ~DT_IMAGE_RAW;
    img->flags |= DT_IMAGE_LDR;
    img->loader = LOADER_TIFF;
  }

  if(icc_buf && icc_len > 0 && out_icc)
  {
    img->profile = icc_buf;
    img->profile_size = icc_len;
    *out_icc = icc_buf;
  }

  *out_pw = pw;
  *out_ph = ph;
  *out_iscale = (float)best.width / (float)pw;
  dt_print(DT_DEBUG_PERF | DT_DEBUG_IMAGEIO,
           "[fast_thumb_proxy] stride-loaded %ux%u -> %dx%d (iscale=%.2f, %u-bit %s) for `%s'",
           best.width, best.height, pw, ph, *out_iscale, best.bps,
           best.photometric == 34892 ? "LinearDNG" : "TIFF", img->filename);
  return proxy;
}

static gboolean _dt_ifd_is_uncompressed_linear_dng(const _dt_fast_tiff_ifd_t *ifd)
{
  if(!ifd || ifd->tile_width != 0 || ifd->compression != 1 || ifd->planar != 1) return FALSE;
  if(ifd->bps != 16 && ifd->bps != 8) return FALSE;
  if(ifd->strip_count == 0 || ifd->rows_per_strip == 0) return FALSE;
  if(ifd->width == 0 || ifd->height == 0) return FALSE;
  if((ifd->spp == 3 || ifd->spp == 4) && (ifd->photometric == 34892 || ifd->photometric == 2))
    return TRUE;
  if((ifd->spp == 1 || ifd->spp == 2)
     && (ifd->photometric == 34892 || ifd->photometric == 1 || ifd->photometric == 0))
    return TRUE;
  return FALSE;
}

/* Native fallback loader for uncompressed Linear DNG scans that RawSpeed rejects
   (e.g., 64-bit RGBI, 32-bit Gray+IR, 8-bit B&W Linear DNG, or >4GB BigTIFF Linear DNG). */
static dt_imageio_retval_t _dt_open_uncompressed_rgbi_dng(dt_image_t *img,
                                                          const char *filename,
                                                          dt_mipmap_buffer_t *mbuf)
{
  if(!img || !filename || !filename[0]) return DT_IMAGEIO_UNSUPPORTED_FORMAT;

  FILE *fp = g_fopen(filename, "rb");
  if(!fp) return DT_IMAGEIO_IOERROR;

  uint8_t hdr[16];
  if(fread(hdr, 1, 8, fp) != 8)
  {
    fclose(fp);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  gboolean big_endian = FALSE;
  if(hdr[0] == 'I' && hdr[1] == 'I') big_endian = FALSE;
  else if(hdr[0] == 'M' && hdr[1] == 'M') big_endian = TRUE;
  else
  {
    fclose(fp);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  const uint16_t magic = _dt_rd16(hdr + 2, big_endian);
  gboolean bigtiff = FALSE;
  uint64_t root_off = 0;
  if(magic == 42)
  {
    root_off = _dt_rd32(hdr + 4, big_endian);
  }
  else if(magic == 43)
  {
    bigtiff = TRUE;
    if(fread(hdr + 8, 1, 8, fp) != 8
       || _dt_rd16(hdr + 4, big_endian) != 8
       || _dt_rd16(hdr + 6, big_endian) != 0)
    {
      fclose(fp);
      return DT_IMAGEIO_UNSUPPORTED_FORMAT;
    }
    root_off = _dt_rd64(hdr + 8, big_endian);
  }
  else
  {
    fclose(fp);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  _dt_fast_tiff_ifd_t root_ifd;
  uint64_t subifds[8] = { 0 };
  int num_subifds = 0;
  if(!_dt_parse_tiff_ifd(fp, root_off, big_endian, bigtiff, &root_ifd, subifds, &num_subifds, 8))
  {
    fclose(fp);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  _dt_fast_tiff_ifd_t best;
  memset(&best, 0, sizeof(best));
  gboolean found = FALSE;

  if(_dt_ifd_is_uncompressed_linear_dng(&root_ifd))
  {
    best = root_ifd;
    found = TRUE;
  }
  for(int s = 0; s < num_subifds; s++)
  {
    _dt_fast_tiff_ifd_t cand;
    if(_dt_parse_tiff_ifd(fp, subifds[s], big_endian, bigtiff, &cand, NULL, NULL, 0)
       && _dt_ifd_is_uncompressed_linear_dng(&cand))
    {
      if(!found || (uint64_t)cand.width * cand.height > (uint64_t)best.width * best.height)
      {
        best = cand;
        found = TRUE;
      }
    }
  }

  if(!found)
  {
    fclose(fp);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  img->width = (int32_t)best.width;
  img->height = (int32_t)best.height;
  img->crop_x = img->crop_y = img->crop_right = img->crop_bottom = 0;
  img->p_width = img->width;
  img->p_height = img->height;
  img->buf_dsc.channels = 4;
  img->buf_dsc.datatype = TYPE_FLOAT;
  img->buf_dsc.cst = IOP_CS_RGB;
  img->buf_dsc.filters = 0u;
  img->flags &= ~(DT_IMAGE_LDR | DT_IMAGE_RAW | DT_IMAGE_HAS_IR | DT_IMAGE_MONOCHROME);
  img->flags |= DT_IMAGE_S_RAW;
  if(best.spp <= 2)
    img->flags |= DT_IMAGE_MONOCHROME;
  const gboolean has_ir = (best.spp == 4)
                          || (best.spp == 2 && (best.photometric == 34892 || best.extra_sample_type == 0));
  if(has_ir)
    img->flags |= DT_IMAGE_HAS_IR;
  img->loader = LOADER_RAWSPEED;
  img->raw_black_level = best.has_black ? best.black_level[0] : 0;
  for(int k = 0; k < 4; k++)
  {
    img->raw_black_level_separate[k] = best.has_black ? best.black_level[k] : 0;
    img->buf_dsc.processed_maximum[k] = 1.0f;
  }
  img->raw_white_point = best.has_white ? best.white_level : ((best.bps == 16) ? 65535 : 255);

  const _dt_fast_tiff_ifd_t *m_src = &root_ifd;
  const float *cm = NULL;
  if(m_src->illum1 == 21 && m_src->has_cm1) cm = m_src->cm1;
  else if(m_src->illum2 == 21 && m_src->has_cm2) cm = m_src->cm2;
  else if(best.illum1 == 21 && best.has_cm1) cm = best.cm1;
  else if(best.illum2 == 21 && best.has_cm2) cm = best.cm2;
  else if(m_src->has_cm1) cm = m_src->cm1;
  else if(best.has_cm1) cm = best.cm1;
  else if(m_src->has_cm2) cm = m_src->cm2;
  else if(best.has_cm2) cm = best.cm2;
  if(cm)
  {
    for(int k = 0; k < 3; k++)
      for(int i = 0; i < 3; i++)
        img->adobe_XYZ_to_CAM[k][i] = cm[k * 3 + i];
    for(int i = 0; i < 3; i++)
      img->adobe_XYZ_to_CAM[3][i] = 0.0f;
    if(!dt_is_valid_colormatrix(img->d65_color_matrix[0]))
    {
      for(int j = 0; j < 9; j++)
        img->d65_color_matrix[j] = cm[j];
    }
  }
  if(m_src->has_wb || best.has_wb)
  {
    const double *wb = m_src->has_wb ? m_src->wb : best.wb;
    for(int k = 0; k < 4; k++) img->wb_coeffs[k] = wb[k];
  }
  else
  {
    /* No AsShotNeutral (VueScan / Epson V700/V800 Linear DNGs): the scanner data is already
       neutral. Without this, temperature's "as shot" falls back to a "bogus daylight" WB
       derived from whatever colour matrix is cached for the image (possibly a stale one in
       the library database on Windows) and the scan renders strongly green. */
    for(int k = 0; k < 4; k++) img->wb_coeffs[k] = 1.0;
  }

  dt_exif_img_check_additional_tags(img, filename);

  if(!mbuf)
  {
    fclose(fp);
    return DT_IMAGEIO_OK;
  }

  uint64_t *strips = malloc((size_t)best.strip_count * sizeof(uint64_t));
  if(!strips)
  {
    fclose(fp);
    return DT_IMAGEIO_CACHE_FULL;
  }
  if(best.strip_count == 1)
  {
    strips[0] = best.strip_offsets_inline;
  }
  else
  {
    size_t elem_sz = 0;
    if(best.strip_offsets_type == 3) elem_sz = 2;
    else if(best.strip_offsets_type == 4) elem_sz = 4;
    else if(best.strip_offsets_type == 16 && bigtiff) elem_sz = 8;
    const size_t tbl_bytes = (size_t)best.strip_count * elem_sz;
    uint8_t *tbl = elem_sz ? malloc(tbl_bytes) : NULL;
    if(!tbl || _DT_FSEEK64(fp, best.strip_offsets_pos) != 0 || fread(tbl, 1, tbl_bytes, fp) != tbl_bytes)
    {
      free(tbl);
      free(strips);
      fclose(fp);
      return DT_IMAGEIO_IOERROR;
    }
    for(uint32_t i = 0; i < best.strip_count; i++)
    {
      if(elem_sz == 2) strips[i] = _dt_rd16(tbl + (size_t)i * 2, big_endian);
      else if(elem_sz == 4) strips[i] = _dt_rd32(tbl + (size_t)i * 4, big_endian);
      else strips[i] = _dt_rd64(tbl + (size_t)i * 8, big_endian);
    }
    free(tbl);
  }

  float *out = (float *)dt_mipmap_cache_alloc(mbuf, img);
  if(!out)
  {
    free(strips);
    fclose(fp);
    return DT_IMAGEIO_CACHE_FULL;
  }

  const size_t bytes_per_sample = best.bps / 8;
  const size_t spp = best.spp;
  const size_t src_row_bytes = (size_t)best.width * spp * bytes_per_sample;
  uint8_t *row_buf = malloc(src_row_bytes);
  if(!row_buf)
  {
    free(strips);
    fclose(fp);
    return DT_IMAGEIO_CACHE_FULL;
  }

  const float inv_max = (best.bps == 16) ? (1.0f / 65535.0f) : (1.0f / 255.0f);
  const gboolean miniswhite = (best.photometric == 0);
  const uint64_t total_px = (uint64_t)best.width * (uint64_t)best.height;
  const gboolean show_prog = (total_px >= 50000000ULL && darktable.gui != NULL);
  if(show_prog)
    dt_imageio_set_load_progress(img->id, 0.01f);
  gboolean ok = TRUE;
  for(uint32_t y = 0; y < best.height; y++)
  {
    if(show_prog && (y & 255u) == 0)
      dt_imageio_set_load_progress(img->id, 0.01f + 0.11f * (float)y / (float)best.height);
    const uint32_t strip_idx = y / best.rows_per_strip;
    if(strip_idx >= best.strip_count)
    {
      ok = FALSE;
      break;
    }
    const uint64_t file_off = strips[strip_idx]
                            + (uint64_t)(y % best.rows_per_strip) * (uint64_t)src_row_bytes;
    if(_DT_FSEEK64(fp, file_off) != 0 || fread(row_buf, 1, src_row_bytes, fp) != src_row_bytes)
    {
      ok = FALSE;
      break;
    }

    float *dst = out + (size_t)4 * y * best.width;
    if(best.bps == 16)
    {
      if(!big_endian)
      {
        const uint16_t *sp = (const uint16_t *)row_buf;
        if(spp == 4)
        {
          for(uint32_t x = 0; x < best.width; x++, sp += 4, dst += 4)
          {
            dst[0] = (float)sp[0] * inv_max;
            dst[1] = (float)sp[1] * inv_max;
            dst[2] = (float)sp[2] * inv_max;
            dst[3] = (float)sp[3] * inv_max;
          }
        }
        else if(spp == 3)
        {
          for(uint32_t x = 0; x < best.width; x++, sp += 3, dst += 4)
          {
            dst[0] = (float)sp[0] * inv_max;
            dst[1] = (float)sp[1] * inv_max;
            dst[2] = (float)sp[2] * inv_max;
            dst[3] = 0.0f;
          }
        }
        else
        {
          for(uint32_t x = 0; x < best.width; x++, sp += spp, dst += 4)
          {
            float g = (float)sp[0] * inv_max;
            if(miniswhite) g = 1.0f - g;
            dst[0] = dst[1] = dst[2] = g;
            dst[3] = (has_ir && spp == 2) ? ((float)sp[1] * inv_max) : 0.0f;
          }
        }
      }
      else
      {
        const uint8_t *sp = row_buf;
        const size_t step = spp * 2;
        if(spp >= 3)
        {
          for(uint32_t x = 0; x < best.width; x++, sp += step, dst += 4)
          {
            dst[0] = (float)_dt_rd16(sp, TRUE) * inv_max;
            dst[1] = (float)_dt_rd16(sp + 2, TRUE) * inv_max;
            dst[2] = (float)_dt_rd16(sp + 4, TRUE) * inv_max;
            dst[3] = (spp == 4) ? ((float)_dt_rd16(sp + 6, TRUE) * inv_max) : 0.0f;
          }
        }
        else
        {
          for(uint32_t x = 0; x < best.width; x++, sp += step, dst += 4)
          {
            float g = (float)_dt_rd16(sp, TRUE) * inv_max;
            if(miniswhite) g = 1.0f - g;
            dst[0] = dst[1] = dst[2] = g;
            dst[3] = (has_ir && spp == 2) ? ((float)_dt_rd16(sp + 2, TRUE) * inv_max) : 0.0f;
          }
        }
      }
    }
    else
    {
      const uint8_t *sp = row_buf;
      if(spp >= 3)
      {
        for(uint32_t x = 0; x < best.width; x++, sp += spp, dst += 4)
        {
          dst[0] = (float)sp[0] * inv_max;
          dst[1] = (float)sp[1] * inv_max;
          dst[2] = (float)sp[2] * inv_max;
          dst[3] = (spp == 4) ? ((float)sp[3] * inv_max) : 0.0f;
        }
      }
      else
      {
        for(uint32_t x = 0; x < best.width; x++, sp += spp, dst += 4)
        {
          float g = (float)sp[0] * inv_max;
          if(miniswhite) g = 1.0f - g;
          dst[0] = dst[1] = dst[2] = g;
          dst[3] = (has_ir && spp == 2) ? ((float)sp[1] * inv_max) : 0.0f;
        }
      }
    }
  }

  if(show_prog)
    dt_imageio_set_load_progress(img->id, ok ? 0.12f : -1.0f);
  free(row_buf);
  free(strips);
  fclose(fp);

  if(!ok) return DT_IMAGEIO_IOERROR;

  dt_print(DT_DEBUG_IMAGEIO,
           "[linear_dng] loaded %ux%u %u-bit %zu-ch Linear DNG `%s'",
           best.width, best.height, best.bps, spp, img->filename);
  return DT_IMAGEIO_OK;
}

G_LOCK_DEFINE_STATIC(thumb_export_serial);

gboolean dt_imageio_export_with_flags(const dt_imgid_t imgid,
                                      const char *filename,
                                      dt_imageio_module_format_t *format,
                                      dt_imageio_module_data_t *format_params,
                                      const gboolean ignore_exif,
                                      const gboolean display_byteorder,
                                      const gboolean high_quality,
                                      const gboolean upscale,
                                      const gboolean is_scaling,
                                      const double scale_factor,
                                      const gboolean thumbnail_export,
                                      const char *filter,
                                      const gboolean copy_metadata,
                                      const gboolean export_masks,
                                      const dt_colorspaces_color_profile_type_t icc_type,
                                      const gchar *icc_filename,
                                      const dt_iop_color_intent_t icc_intent,
                                      dt_imageio_module_storage_t *storage,
                                      dt_imageio_module_data_t *storage_params,
                                      int num,
                                      const int total,
                                      dt_export_metadata_t *metadata,
                                      const int history_end)
{
  const gboolean hold_thumb_lock =
    thumbnail_export && (darktable.conf ? dt_conf_get_bool("lighttable/serial_thumbnails") : TRUE);
  if(hold_thumb_lock)
    G_LOCK(thumb_export_serial);

  dt_develop_t dev;
  dt_dev_init(&dev, FALSE);

  if(!thumbnail_export)
    dt_set_backthumb_time(600.0); // make sure we don't interfere

  dt_mipmap_buffer_t buf;
  memset(&buf, 0, sizeof(buf));
  float *fast_proxy_buf = NULL;
  uint8_t *fast_proxy_icc = NULL;
  if(thumbnail_export && !high_quality)
  {
    /* ALWAYS prefer fast stride-decoded low-res proxy for huge uncompressed DNG/TIFF scans
       even if DT_MIPMAP_FULL (e.g. 480MP / 7.68GB) is already hot in RAM from Darkroom,
       so applying heavy styles (cacorrectrgb + diffuse + sharpen) regenerates thumbnails in <0.3s instead of >60s. */
    dt_image_t proxy_img;
    const dt_image_t *cached_img = dt_image_cache_get(imgid, 'r');
    proxy_img = *cached_img;
    dt_image_cache_read_release(cached_img);

    int pw = 0, ph = 0;
    float p_iscale = 1.0f;
    fast_proxy_buf = _dt_try_load_fast_rgb_thumb_proxy(&proxy_img,
                                                       format_params ? format_params->max_width : 720,
                                                       format_params ? format_params->max_height : 720,
                                                       &pw, &ph, &p_iscale,
                                                       &fast_proxy_icc);
    if(fast_proxy_buf)
    {
      buf.buf = (uint8_t *)fast_proxy_buf;
      buf.width = pw;
      buf.height = ph;
      buf.iscale = p_iscale;
      dt_dev_load_image_proxy(&dev, imgid, &proxy_img);
    }
  }
  if(!fast_proxy_buf)
  {
    if(buf.buf)
    {
      dt_mipmap_cache_release(&buf);
      memset(&buf, 0, sizeof(buf));
    }
    dt_dev_load_image(&dev, imgid);
    dt_mipmap_cache_get(&buf, imgid, DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
  }
  if(history_end != -1)
    dt_dev_pop_history_items_ext(&dev, history_end);

  const dt_image_t *img = &dev.image_storage;

  if(!buf.buf || !buf.width || !buf.height)
  {
    if(img->load_status == DT_IMAGEIO_FILE_NOT_FOUND)
      dt_control_log(_("image `%s' is not available!"), img->filename);
    else if(img->load_status == DT_IMAGEIO_LOAD_FAILED
            || img->load_status == DT_IMAGEIO_IOERROR
            || img->load_status == DT_IMAGEIO_CACHE_FULL)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_imageio_export_with_flags] mipmap allocation for `%s' failed (status %d)",
               filename,img->load_status);
      dt_control_log(_("unable to load image `%s'!"), img->filename);
    }
    else
      dt_control_log(_("image '%s' not supported"), img->filename);
    goto error_early;
  }

  const int wd = fast_proxy_buf ? buf.width : img->width;
  const int ht = fast_proxy_buf ? buf.height : img->height;

  // Check if masks/layers are supported for this format
  const gboolean layers = export_masks
            && (format->flags(NULL) & FORMAT_FLAGS_SUPPORT_LAYERS) == FORMAT_FLAGS_SUPPORT_LAYERS;

  dt_times_t start;
  dt_get_perf_times(&start);
  dt_dev_pixelpipe_t pipe;
  gboolean res = thumbnail_export
    ? dt_dev_pixelpipe_init_thumbnail(&pipe, wd, ht)
    : dt_dev_pixelpipe_init_export(&pipe, wd, ht, format->levels(format_params), layers);
  if(!res)
  {
    dt_control_log(
      _("failed to allocate memory for %s, please lower the threads used"
        " for export or buy more memory."),
      thumbnail_export ? C_("noun", "thumbnail export") : C_("noun", "export"));
    goto error;
  }

  const int final_history_end = history_end == -1 ? dev.history_end : history_end;
  const gboolean use_style = !thumbnail_export && format_params->style[0] != '\0';
  const gboolean appending = format_params->style_append != FALSE;
  //  If a style is to be applied during export, add the iop params into the history
  if(use_style)
  {
    GList *style_items = dt_styles_get_item_list(format_params->style, FALSE, -1, TRUE);
    if(!style_items)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio] cannot find the style '%s' to apply during export",
               format_params->style);
      if(darktable.gui)
        dt_control_log(_("cannot find the style '%s' to apply during export"),
                       format_params->style);
      else
        dt_print(DT_DEBUG_ALWAYS,
                 "[imageio] please check that you have imported this style into darktable"
                 " and specified it in the command line without the .dtstyle extension");
      goto error;
    }

    GList *modules_used = NULL;

    if(!appending) dt_dev_pop_history_items_ext(&dev, 0);

    dt_ioppr_update_for_style_items(&dev, style_items, appending);

    if(style_items)
    {
      // now let's deal with the iop-order (possibly merging style & dev lists)
      GList *iop_list = dt_styles_module_order_list(format_params->style);

      if(iop_list)
      {
        // the style has an iop-order, we need to merge the
        // multi-instance from dev image. Get dev image iop-order:
        GList *img_iop_order_list = dev.iop_order_list;;
        // Get multi-instance modules if any:
        GList *mi = dt_ioppr_extract_multi_instances_list(img_iop_order_list);
        // If some where found merge them with the style list
        if(mi) iop_list = dt_ioppr_merge_multi_instance_iop_order_list(iop_list, mi);
        // finally we have the final list for the image, use it:
        dev.iop_order_list = iop_list;

        g_list_free_full(img_iop_order_list, g_free);
        g_list_free_full(mi, g_free);
      }
    }

    for(GList *st_items = style_items; st_items; st_items = g_list_next(st_items))
    {
      dt_style_item_t *st_item = st_items->data;
      gboolean ok = TRUE;
      gboolean autoinit = FALSE;

      /* check for auto-init module */
      if(st_item->params_size == 0)
      {
        // get iop for this operation as we need the corresponding
        // default parameters
        const dt_iop_module_t *module =
          dt_iop_get_module_from_list(dev.iop, st_item->operation);
        if(module)
        {
          st_item->params_size = module->params_size;
          st_item->params = (dt_iop_params_t *)malloc(st_item->params_size);
          memcpy(st_item->params, module->default_params, module->params_size);
          autoinit = TRUE;
        }
        else
        {
          dt_print(DT_DEBUG_ALWAYS,
                  "[dt_imageio_export_with_flags] cannot find module %s for style",
                  st_item->operation);
          ok = FALSE;
        }
      }

      if(ok)
      {
        dt_styles_apply_style_item(&dev, st_item, &modules_used, !autoinit && appending);
      }
    }

    g_list_free(modules_used);
    g_list_free_full(style_items, dt_style_item_free);
  }
  else if(history_end != -1)
    dt_dev_pop_history_items_ext(&dev, final_history_end);

  dt_ioppr_resync_modules_order(&dev);

  dt_dev_pixelpipe_set_icc(&pipe, icc_type, icc_filename, icc_intent);
  dt_dev_pixelpipe_set_input(&pipe, &dev, (float *)buf.buf,
                             buf.width, buf.height, buf.iscale);
  dt_dev_pixelpipe_create_nodes(&pipe, &dev);
  dt_dev_pixelpipe_synch_all(&pipe, &dev);

  if(darktable.unmuted & DT_DEBUG_IMAGEIO)
  {
    char mbuf[2048] = { 0 };
    for(GList *nodes = pipe.nodes; nodes; nodes = g_list_next(nodes))
    {
      dt_dev_pixelpipe_iop_t *piece = nodes->data;
      if(piece->enabled)
      {
        g_strlcat(mbuf, " ", sizeof(mbuf));
        g_strlcat(mbuf, piece->module->op, sizeof(mbuf));
        g_strlcat(mbuf, dt_iop_get_instance_id(piece->module), sizeof(mbuf));
      }
    }

    dt_print(DT_DEBUG_ALWAYS,
             "[dt_imageio_export_with_flags] %s%s%s%s%s modules:%s",
             use_style && appending      ? "append style history " : "",
             use_style && !appending     ? "replace style history " : "",
             use_style                   ? "`" : "",
             use_style && format_params  ? format_params->style : "",
             use_style                   ? "'." : "",
             mbuf);
  }

  if(filter)
  {
    if(!strncmp(filter, "pre:", 4))
      dt_dev_pixelpipe_disable_after(&pipe, filter + 4);
    if(!strncmp(filter, "post:", 5))
      dt_dev_pixelpipe_disable_before(&pipe, filter + 5);
  }

  dt_dev_pixelpipe_get_dimensions(&pipe, &dev, pipe.iwidth, pipe.iheight,
                                  &pipe.processed_width,
                                  &pipe.processed_height);

  dt_show_times(&start, "[export] creating pixelpipe");

  // find output color profile for this image:
  // Read directly from the synchronized pixelpipe (colorout::commit_params),
  // NOT dev.iop's colorout->params which remains at default_params (sRGB)
  // when history_end == -1 because dt_dev_load_image() doesn't pop history.
  // Prefer pipe.colorout_encoding (the actual profile colorout encoded to,
  // including custom LUT/v4 profiles) over pipe.output_profile_info (which
  // falls back to sRGB for non-matrix profiles).
  dt_colorspaces_color_profile_type_t eff_icc_type = icc_type;
  const char *eff_icc_filename = icc_filename ? icc_filename : "";
  gboolean sRGB = TRUE;
  if(icc_type == DT_COLORSPACE_SRGB) { }
  else if(icc_type == DT_COLORSPACE_NONE)
  {
    eff_icc_type = DT_COLORSPACE_SRGB;
    eff_icc_filename = "";
    if(pipe.colorout_encoding.type != DT_COLORSPACE_NONE)
    {
      eff_icc_type = pipe.colorout_encoding.type;
      eff_icc_filename = pipe.colorout_encoding.filename;
    }
    else if(pipe.output_profile_info
            && pipe.output_profile_info->type != DT_COLORSPACE_NONE)
    {
      eff_icc_type = pipe.output_profile_info->type;
      eff_icc_filename = pipe.output_profile_info->filename;
    }
    sRGB = (eff_icc_type == DT_COLORSPACE_SRGB);
  }
  else
    sRGB = FALSE;

  // get only once at the beginning, in case the user changes it on the way:
  const gboolean high_quality_processing = high_quality;

  int width = MAX(format_params->max_width, 0);
  int height = MAX(format_params->max_height, 0);

  if(!thumbnail_export && width == 0 && height == 0)
  {
    width = pipe.processed_width;
    height = pipe.processed_height;
  }

  // Upscaling in finalscale requires additional memory so the final image size is restricted to avoid dt oom killing
  const double planesize = sizeof(float) * 4 * pipe.processed_width * pipe.processed_height;
  const double max_possible_scale = fmin(100.0, fmax(1.0, // keep maximum allowed scale as we had in 4.6
      (double)dt_get_available_pipe_mem(&pipe) / (1.0 + 2.5 * planesize)));

  const gboolean doscale = upscale && ((width > 0 || height > 0) || is_scaling);
  const double max_scale = doscale ? max_possible_scale : 1.00;

  double scale = _get_pipescale(&pipe, width, height, max_scale);
  float origin[2] = { 0.0f, 0.0f };

  if(dt_dev_distort_backtransform_plus(&dev, &pipe, 0,
                                       DT_DEV_TRANSFORM_DIR_ALL, origin, 1))
  {
    if(width == 0) width = pipe.processed_width;
    if(height == 0) height = pipe.processed_height;
    scale = _get_pipescale(&pipe, width, height, max_scale);

    if(is_scaling)
    {
      if(!thumbnail_export)
      {
        scale = fmin(scale_factor, max_scale);
      }
    }
  }

  const int processed_width = floor(scale * pipe.processed_width);
  const int processed_height = floor(scale * pipe.processed_height);
  if(scale == max_possible_scale && !thumbnail_export)
    dt_control_log(_("export reduced to %dx%d because of memory restrictions"),
            processed_width, processed_height);

  const gboolean size_warning = processed_width < 1 || processed_height < 1;
  dt_print(DT_DEBUG_IMAGEIO,
           "[dt_imageio_export] %s%s imgid %d, %ix%i --> %ix%i (scale=%.4f, maxscale=%.4f)."
           " upscale=%s, hq=%s%s",
           size_warning ? "**missing size** " : "",
           thumbnail_export ? "thumbnail" : "export", imgid,
           pipe.processed_width, pipe.processed_height,
           processed_width, processed_height, scale, max_scale,
           STR_YESNO(upscale),
           STR_YESNO(high_quality_processing || scale > 1.0f),
           dt_check_gimpmode("file") ? " GIMP" : "");

  const int bpp = format->bpp(format_params);

  dt_get_perf_times(&start);
  const gboolean hq_process = high_quality_processing || scale > 1.0f;
  const gboolean force_strip = (getenv("DT_FORCE_STRIP_EXPORT") != NULL
                                && atoi(getenv("DT_FORCE_STRIP_EXPORT")) != 0);
  const size_t total_out_pixels = (size_t)processed_width * (size_t)processed_height;
  uint64_t avail_ram_bytes = 0, avail_vram_bytes = 0;
  dt_imageio_query_available_ram_vram(&avail_ram_bytes, &avail_vram_bytes);
  const uint64_t full_pipe_est_bytes = (uint64_t)total_out_pixels * 48ULL;
  const gboolean low_mem_strip_trigger =
    (avail_ram_bytes > 0 && full_pipe_est_bytes > (avail_ram_bytes / 3ULL))
    || (avail_vram_bytes > 0 && full_pipe_est_bytes > (avail_vram_bytes / 2ULL));
  const gboolean use_strip_export = !thumbnail_export
                                    && !export_masks
                                    && (bpp == 8 || bpp == 16 || bpp == 32)
                                    && (total_out_pixels > 100000000ULL
                                        || (low_mem_strip_trigger && processed_height > 256)
                                        || (force_strip && processed_height > 256));

  uint8_t *outbuf = NULL;
  uint8_t *buf8 = NULL;
  uint8_t *strip_outbuf = NULL;

  dt_dev_pixelpipe_iop_t *finalscale = NULL;
  if(!hq_process)
  {
    for(const GList *nodes = g_list_last(pipe.nodes);
        nodes;
        nodes = g_list_previous(nodes))
    {
      dt_dev_pixelpipe_iop_t *node = nodes->data;
      if(dt_iop_module_is_finalscale(node->module))
      {
        finalscale = node;
        break;
      }
    }
    if(finalscale) finalscale->enabled = FALSE;
  }

  if(use_strip_export)
  {
    const size_t dst_bpp_bytes = (bpp == 8) ? 4u : ((bpp == 16) ? 8u : 16u);
    const size_t dst_total_bytes = total_out_pixels * dst_bpp_bytes;
    strip_outbuf = (uint8_t *)dt_alloc_aligned(dst_total_bytes);
    if(!strip_outbuf)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_imageio_export_with_flags] OOM allocating %.1f MB assembled export buffer",
               (double)dst_total_bytes / (1024.0 * 1024.0));
      dt_control_log(_("not enough memory to process ultra-large image (%.1f GB required)"),
                     (double)dst_total_bytes / (1024.0 * 1024.0 * 1024.0));
      if(finalscale) finalscale->enabled = TRUE;
      goto error;
    }

    const size_t row_f4_bytes = (size_t)processed_width * 16u;
    const uint64_t ram_strip_budget = (avail_ram_bytes > 0)
                                      ? (avail_ram_bytes / 8ULL)
                                      : (256ULL * 1024ULL * 1024ULL);
    const uint64_t vram_strip_budget = (avail_vram_bytes > 0)
                                       ? (avail_vram_bytes / 5ULL)
                                       : ram_strip_budget;
    const uint64_t dyn_strip_budget =
      CLAMP(MIN(ram_strip_budget, vram_strip_budget),
            16ULL * 1024ULL * 1024ULL,
            256ULL * 1024ULL * 1024ULL);
    int cur_strip_h = force_strip
                      ? 256
                      : (int)CLAMP(dyn_strip_budget / MAX(row_f4_bytes, 1u), 64ULL, 2048ULL);
    const int halo = 64;
    const int est_strips = (processed_height + cur_strip_h - 1) / MAX(cur_strip_h, 1);

    dt_print(DT_DEBUG_ALWAYS,
             "[strip_export] exporting %dx%d (%d-bit) in ~%d strips (%d rows/strip, halo=%d) | avail RAM=%.0f MB, avail VRAM=%.0f MB, strip_budget=%.0f MB",
             processed_width, processed_height, bpp, est_strips, cur_strip_h, halo,
             (double)avail_ram_bytes / (1024.0 * 1024.0),
             (double)avail_vram_bytes / (1024.0 * 1024.0),
             (double)dyn_strip_budget / (1024.0 * 1024.0));
    dt_control_log(_("exporting ultra-large image (%dx%d) in low-memory strips..."),
                   processed_width, processed_height);

    gboolean strip_ok = TRUE;
    for(int y0 = 0; y0 < processed_height; )
    {
      const int y1 = MIN(processed_height, y0 + cur_strip_h);
      const int y0_req = MAX(0, y0 - halo);
      const int y1_req = MIN(processed_height, y1 + halo);
      const int h_req = y1_req - y0_req;

      dt_dev_pixelpipe_process_no_gamma(&pipe, &dev, 0, y0_req,
                                        processed_width, h_req, scale);
      if(!pipe.backbuf)
      {
        if(cur_strip_h > 64)
        {
          cur_strip_h = MAX(64, cur_strip_h / 2);
          dt_print(DT_DEBUG_ALWAYS,
                   "[strip_export] OOM on strip y=%d, flushing cache and auto-halving strip height to %d rows",
                   y0, cur_strip_h);
          dt_dev_pixelpipe_cache_flush(&pipe);
          continue;
        }
        strip_ok = FALSE;
        break;
      }

      const float *const src_f = (const float *)pipe.backbuf;
      const int src_y_off = y0 - y0_req;
      const int valid_rows = y1 - y0;

      if(bpp == 8)
      {
        DT_OMP_FOR()
        for(int r = 0; r < valid_rows; r++)
        {
          const size_t srow = (size_t)4 * (size_t)processed_width * (size_t)(src_y_off + r);
          const size_t drow = (size_t)4 * (size_t)processed_width * (size_t)(y0 + r);
          dt_display_to_8bit_pixels(src_f + srow, strip_outbuf + drow, processed_width,
                                    display_byteorder);
        }
      }
      else if(bpp == 16)
      {
        uint16_t *const dst16 = (uint16_t *)strip_outbuf;
        DT_OMP_FOR()
        for(int r = 0; r < valid_rows; r++)
        {
          const float *const srow = src_f + (size_t)4 * (size_t)processed_width * (size_t)(src_y_off + r);
          uint16_t *const drow = dst16 + (size_t)4 * (size_t)processed_width * (size_t)(y0 + r);
          for(int x = 0; x < processed_width; x++)
          {
            const size_t k = (size_t)4 * (size_t)x;
            drow[k + 0] = (uint16_t)roundf(CLAMP(srow[k + 0] * 0xffff, 0.0f, (float)0xffff));
            drow[k + 1] = (uint16_t)roundf(CLAMP(srow[k + 1] * 0xffff, 0.0f, (float)0xffff));
            drow[k + 2] = (uint16_t)roundf(CLAMP(srow[k + 2] * 0xffff, 0.0f, (float)0xffff));
            drow[k + 3] = 0;
          }
        }
      }
      else
      {
        const size_t copy_bytes = (size_t)valid_rows * (size_t)processed_width * 16u;
        memcpy(strip_outbuf + (size_t)y0 * (size_t)processed_width * 16u,
               src_f + (size_t)src_y_off * (size_t)processed_width * 4u,
               copy_bytes);
      }

      /* Under tight memory pressure, flush intermediate pixelpipe cache between strips
       * so previous strip buffers never accumulate in RAM. */
      if((avail_ram_bytes > 0 && avail_ram_bytes <= (2ULL * 1024ULL * 1024ULL * 1024ULL))
         || total_out_pixels > 200000000ULL)
        dt_dev_pixelpipe_cache_flush(&pipe);

      y0 = y1;
    }

    if(finalscale) finalscale->enabled = TRUE;

    if(!strip_ok)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[strip_export] pixelpipe produced no output even with 64-row strips for `%s' "
               "(system memory exhausted?)", img->filename);
      dt_control_log(_("not enough memory to export this ultra-large image, "
                       "please close other programs or the darkroom image and try again"));
      dt_free_align(strip_outbuf);
      strip_outbuf = NULL;
      goto error;
    }

    /* Release strip pipe cache before disk encoding */
    dt_dev_pixelpipe_cache_flush(&pipe);
    outbuf = strip_outbuf;
  }
  else
  {
    dt_dev_pixelpipe_process_no_gamma(&pipe, &dev, 0, 0,
                                      processed_width, processed_height, scale);
    if(finalscale) finalscale->enabled = TRUE;
    outbuf = pipe.backbuf;
  }

  dt_show_times(&start,
                thumbnail_export
                  ? "[dev_process_thumbnail] pixel pipeline processing"
                  : "[dev_process_export] pixel pipeline processing");

  if(outbuf == NULL)
  {
    dt_print(DT_DEBUG_IMAGEIO,
             "[dt_imageio_export_with_flags] no valid output buffer");
    goto error;
  }

  // downconversion to low-precision formats (already done per-strip when use_strip_export is TRUE):
  if(!use_strip_export && bpp == 8)
  {
    // into a buffer of its own: in place, a pixel's bytes land on the floats
    // of an earlier pixel, which another thread may not have read yet
    buf8 = dt_alloc_align_uint8((size_t)4 * processed_width * processed_height);
    if(!buf8)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[dt_imageio_export_with_flags] error allocating the 8-bit buffer");
      goto error;
    }
    const float *const inbuf = (float *)outbuf;
    DT_OMP_FOR()
    for(int y = 0; y < processed_height; y++)
    {
      const size_t row = (size_t)4 * processed_width * y;
      dt_display_to_8bit_pixels(inbuf + row, buf8 + row, processed_width,
                                display_byteorder);
    }
    outbuf = buf8;
  }
  else if(!use_strip_export && bpp == 16)
  {
    // uint16_t per color channel
    float *buff = (float *)outbuf;
    uint16_t *buf16 = (uint16_t *)outbuf;
    for(int y = 0; y < processed_height; y++)
      for(int x = 0; x < processed_width; x++)
      {
        // convert in place
        const size_t k = (size_t)processed_width * y + x;
        for(int i = 0; i < 3; i++)
          buf16[4 * k + i] = roundf(CLAMP(buff[4 * k + i] * 0xffff, 0, 0xffff));
      }
  }
  // else output float, no further harm done to the pixels :)

  format_params->width = processed_width;
  format_params->height = processed_height;

  // Check if all the metadata export flags are set for AVIF/EXR/HEIF/JPEG XL/XCF (opt-in)
  //
  // TODO: this is a workaround as these formats do not support fine
  // grained metadata control through dt_exif_xmp_attach_export()
  // below due to lack of exiv2 write support
  //
  // Note: that this is done only when we do not ignore_exif, so we have a proper filename
  //       otherwise the export is done in a memory buffer.
  gboolean md_flags_set = TRUE;
  if(!ignore_exif
     && (!strcmp(format->mime(NULL), "image/avif")
         || !strcmp(format->mime(NULL), "image/heif")
         || !strcmp(format->mime(NULL), "image/x-exr")
         || !strcmp(format->mime(NULL), "image/jxl")
         || !strcmp(format->mime(NULL), "image/x-xcf")))
  {
    const int32_t meta_all =
      DT_META_EXIF | DT_META_METADATA | DT_META_GEOTAG | DT_META_TAG
      | DT_META_HIERARCHICAL_TAG | DT_META_DT_HISTORY | DT_META_PRIVATE_TAG
      | DT_META_SYNONYMS_TAG | DT_META_OMIT_HIERARCHY;
    md_flags_set = metadata ? (metadata->flags & meta_all) == meta_all : FALSE;
  }

  if(!ignore_exif && md_flags_set)
  {
    uint8_t *exif_profile = NULL; // Exif data should be 65536 bytes
                                  // max, but if original size is
                                  // close to that, adding new tags
                                  // could make it go over that... so
                                  // let it be and see what happens
                                  // when we write the image
    char pathname[PATH_MAX] = { 0 };
    gboolean from_cache = TRUE;
    dt_image_full_path(imgid, pathname, sizeof(pathname), &from_cache);

    // last param is dng mode, it's false here
    const int length = dt_exif_read_blob(&exif_profile, pathname, imgid, sRGB,
                                         processed_width, processed_height, FALSE);

    res = (format->write_image(format_params, filename, outbuf, eff_icc_type,
                              eff_icc_filename, exif_profile, length, imgid,
                              num, total, &pipe, export_masks)) != 0;

    free(exif_profile);
  }
  else
  {
    res = (format->write_image(format_params, filename, outbuf, eff_icc_type,
                              eff_icc_filename, NULL, 0, imgid, num, total,
                              &pipe, export_masks)) != 0;
  }
  dt_free_align(buf8);
  dt_free_align(strip_outbuf);

  if(res)
    goto error;

  /* now write xmp into that container, if possible */
  if(copy_metadata
     && (format->flags(format_params) & FORMAT_FLAGS_SUPPORT_XMP))
  {
    dt_exif_xmp_attach_export(imgid, filename, metadata, &dev, &pipe);
    // no need to cancel the export if this fail
  }

  dt_dev_pixelpipe_cleanup(&pipe);
  dt_dev_cleanup(&dev);
  free(fast_proxy_icc);
  if(fast_proxy_buf)
    dt_free_align(fast_proxy_buf);
  else
    dt_mipmap_cache_release(&buf);

  if(!thumbnail_export && strcmp(format->mime(format_params), "memory")
    && !(format->flags(format_params) & FORMAT_FLAGS_NO_TMPFILE))
  {
#ifdef USE_LUA
    //Synchronous calling of lua intermediate-export-image events
    dt_lua_lock();

    lua_State *L = darktable.lua_state.state;

    luaA_push(L, dt_lua_image_t, &imgid);

    lua_pushstring(L, filename);

    luaA_push_type(L, format->parameter_lua_type, format_params);

    if(storage)
      luaA_push_type(L, storage->parameter_lua_type, storage_params);
    else
      lua_pushnil(L);

    dt_lua_event_trigger(L, "intermediate-export-image", 4);

    dt_lua_unlock();
#endif

    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_IMAGE_EXPORT_TMPFILE, imgid, filename, format,
                            format_params, storage, storage_params);
  }

  if(!thumbnail_export)
    dt_set_backthumb_time(5.0);
  if(hold_thumb_lock)
    G_UNLOCK(thumb_export_serial);
  return FALSE; // success

error:
  dt_dev_pixelpipe_cleanup(&pipe);
error_early:
  dt_dev_cleanup(&dev);
  free(fast_proxy_icc);
  if(fast_proxy_buf)
    dt_free_align(fast_proxy_buf);
  else
    dt_mipmap_cache_release(&buf);

  if(!thumbnail_export)
    dt_set_backthumb_time(5.0);
  if(hold_thumb_lock)
    G_UNLOCK(thumb_export_serial);
  return TRUE;
}


// fallback read method in case file could not be opened yet.
// use GraphicsMagick (if supported) to read exotic LDRs
dt_imageio_retval_t dt_imageio_open_exotic(dt_image_t *img,
                                           const char *filename,
                                           dt_mipmap_buffer_t *buf)
{
  // if buf is NULL, don't proceed
  if(!buf) return DT_IMAGEIO_OK;
  dt_imageio_retval_t ret = dt_imageio_open_gm(img, filename, buf);
  if(_image_handled(ret)) return ret;
  ret = dt_imageio_open_im(img, filename, buf);
  if(_image_handled(ret)) return ret;

  return DT_IMAGEIO_LOAD_FAILED;
}

void dt_imageio_update_monochrome_workflow_tag(const int32_t id, const int mask)
{
  if(mask & (DT_IMAGE_MONOCHROME | DT_IMAGE_MONOCHROME_PREVIEW | DT_IMAGE_MONOCHROME_BAYER))
  {
    guint tagid = 0;
    char tagname[64];
    snprintf(tagname, sizeof(tagname), "darktable|mode|monochrome");
    dt_tag_new(tagname, &tagid);
    dt_tag_attach(tagid, id, FALSE, FALSE);
  }
  else
    dt_tag_detach_by_string("darktable|mode|monochrome", id, FALSE, FALSE);

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_TAG_CHANGED);
}

void dt_imageio_set_hdr_tag(dt_image_t *img)
{
  guint tagid = 0;
  char tagname[64];
  snprintf(tagname, sizeof(tagname), "darktable|mode|hdr");
  dt_tag_new(tagname, &tagid);
  dt_tag_attach(tagid, img->id, FALSE, FALSE);
  img->flags |= DT_IMAGE_HDR;
  img->flags &= ~DT_IMAGE_LDR;
}

// =================================================
//   combined reading
// =================================================

dt_imageio_retval_t dt_imageio_open(dt_image_t *img,
                                    const char *filename,
                                    dt_mipmap_buffer_t *buf)
{
  /* first of all, check if file exists, don't bother to test loading
   * if not exists */
  if(!g_file_test(filename, G_FILE_TEST_IS_REGULAR))
    return DT_IMAGEIO_FILE_NOT_FOUND;

  const int32_t was_hdr = (img->flags & DT_IMAGE_HDR);
  const int32_t was_bw = dt_image_monochrome_flags(img);

  dt_imageio_retval_t ret = DT_IMAGEIO_LOAD_FAILED;
  img->loader = LOADER_UNKNOWN;

  // check for known magic numbers and call the appropriate loader if we recognize a magic number
  ret = _open_by_magic_number(img, filename, buf);

  // Go to fallback path if we didn't recognize the magic bytes (UNRECOGNIZED)
  // or the main loader has rejected the file (UNSUPPORTED_FORMAT)
  if((ret == DT_IMAGEIO_UNRECOGNIZED) || (ret == DT_IMAGEIO_UNSUPPORTED_FORMAT))
  {
    // special case - most camera RAW files are TIFF containers, so if we have an LDR file extension,
    // try loading the file as TIFF
    if(dt_imageio_is_ldr(filename))
      ret = dt_imageio_open_tiff(img, filename, buf);

    // try using rawspeed to load a raw
    if(!_image_handled(ret))
      ret = _open_rawspeed(img, filename, buf);

    // fallback that tries to open file via LibRaw to support Canon CR3
    if(!_image_handled(ret))
      ret = dt_imageio_open_libraw(img, filename, buf);

    // final fallback that tries to open file via GraphicsMagick or ImageMagick
    if(!_image_handled(ret))
      ret = dt_imageio_open_exotic(img, filename, buf);

    //  if nothing succeeded, declare the image format unsupported
    if(!_image_handled(ret))
      ret = DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  if((ret == DT_IMAGEIO_OK) && !was_hdr && (img->flags & DT_IMAGE_HDR))
    dt_imageio_set_hdr_tag(img);

  if((ret == DT_IMAGEIO_OK) && (was_bw != dt_image_monochrome_flags(img)))
    dt_imageio_update_monochrome_workflow_tag(img->id, dt_image_monochrome_flags(img));

  img->p_width = img->width - img->crop_x - img->crop_right;
  img->p_height = img->height - img->crop_y - img->crop_bottom;

  return ret;
}

gboolean dt_imageio_lookup_makermodel(const char *maker,
                                      const char *model,
                                      char *mk,
                                      const int mk_len,
                                      char *md,
                                      const int md_len,
                                      char *al,
                                      const int al_len)
{
  // At this stage, we can't tell which loader is used to open the image.
  gboolean found = dt_rawspeed_lookup_makermodel(maker, model,
                                                 mk, mk_len,
                                                 md, md_len,
                                                 al, al_len);

#ifdef HAVE_LIBRAW
  if(found == FALSE)
  {
    // Special handling for CR3 raw files via libraw
    found = dt_libraw_lookup_makermodel(maker, model,
                                        mk, mk_len,
                                        md, md_len,
                                        al, al_len);
  }
#endif

  return found;
}

typedef struct _imageio_preview_t
{
  dt_imageio_module_data_t head;
  int bpp;
  uint8_t *buf;
  uint32_t width, height;
} _imageio_preview_t;

static int _preview_write_image(dt_imageio_module_data_t *data,
                                const char *filename,
                                const void *in,
                                const dt_colorspaces_color_profile_type_t over_type,
                                const char *over_filename,
                                void *exif,
                                const int exif_len,
                                const dt_imgid_t imgid,
                                const int num,
                                const int total,
                                dt_dev_pixelpipe_t*pipe,
                                const gboolean export_masks)
{
  _imageio_preview_t *d = (_imageio_preview_t *)data;

  if(!in) return 1;
  memcpy(d->buf, in, sizeof(uint32_t) * (size_t)data->width * data->height);
  d->width = data->width;
  d->height = data->height;

  return 0;
}

static int _preview_bpp(dt_imageio_module_data_t *data)
{
  return 8;
}

static int _preview_levels(dt_imageio_module_data_t *data)
{
  return IMAGEIO_RGB | IMAGEIO_INT8;
}

static const char *_preview_mime(dt_imageio_module_data_t *data)
{
  return "memory";
}

cairo_surface_t *dt_imageio_preview(const dt_imgid_t imgid,
                                    const size_t width,
                                    const size_t height,
                                    const int history_end,
                                    const char *style_name)
{
  dt_imageio_module_format_t buf;
  buf.mime = _preview_mime;
  buf.levels = _preview_levels;
  buf.bpp = _preview_bpp;
  buf.write_image = _preview_write_image;

  _imageio_preview_t dat;
  dat.head.max_width = width;
  dat.head.max_height = height;
  dat.head.width = width;
  dat.head.height = height;
  dat.head.style_append = TRUE;
  dat.bpp = 8;
  dat.buf = (uint8_t *)dt_alloc_aligned(sizeof(uint32_t) * width * height);
  if(!dat.buf)
    return NULL;

  g_strlcpy(dat.head.style, style_name, sizeof(dat.head.style));

  const gboolean high_quality = FALSE;
  const gboolean upscale = TRUE;
  const gboolean export_masks = FALSE;
  const gboolean is_scaling = FALSE;
  const double scale_factor = 1.0;

  dt_imageio_export_with_flags
    (imgid, "preview", &buf, (dt_imageio_module_data_t *)&dat, TRUE, TRUE,
     high_quality, upscale, is_scaling, scale_factor, FALSE, NULL, FALSE,
     export_masks, DT_COLORSPACE_DISPLAY, NULL, DT_INTENT_LAST, NULL, NULL,
     1, 1, NULL, history_end);

  const int32_t stride =
    cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, dat.head.width);

  cairo_surface_t *surface = dt_cairo_image_surface_create_for_data
    (dat.buf, CAIRO_FORMAT_RGB24, dat.head.width, dat.head.height, stride);

  return surface;
}

void dt_imageio_pq_light_level(const float *const rgba,
                               const size_t npixels,
                               float *const max_cll,
                               float *const max_fall)
{
  float peak = 0.0f;
  double sum = 0.0;

  // dt_hdr_pq_decode() maps NaN to black and clamps Inf to the PQ maximum,
  // so neither can poison the sum or overflow the writers' integer fields
  DT_OMP_FOR_SIMD(reduction(max : peak) reduction(+ : sum))
  for(size_t k = 0; k < npixels; k++)
  {
    const float *const px = &rgba[4 * k];
    const float nits = DT_HDR_REFERENCE_WHITE_NITS
      * dt_hdr_pq_decode(fmaxf(fmaxf(px[0], px[1]), px[2]));
    peak = fmaxf(peak, nits);
    sum += nits;
  }

  *max_cll = peak;
  *max_fall = npixels ? (float)(sum / (double)npixels) : 0.0f;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
