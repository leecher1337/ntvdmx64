#include "insignia.h"
#include "host_def.h"
/*[
======================================================================

				 SoftPC Revision 4.0

 Title:
		vesa_video.c

 Description:
		Code for VESA support
		Reverse engineered from SoftWindows95 V4.0
		This module implements the V7 VGA VESA BIOS functions

 Author:
		leecher1337

 Date:
		06 January 2023

 SccsID	"@(#)vesa_video.c	1.19 06/13/23 Copyright Insignia Solutions Ltd."

======================================================================
]*/

#ifdef V7VGA

#include "xt.h"
#include CpuH
#include "sas.h"
#include "config.h"
#include "gvi.h"
#include "gmi.h"
#include "ios.h"
#include "gfx_upd.h"
#include "debug.h"
#include "egacpu.h"
#include "egaports.h"
#include "egagraph.h"
#include "egaread.h"
#include "egavideo.h"
#include "vgaports.h"
#include "video.h"

#include "vesa.h"
#include <string.h>
#include <stdlib.h>

#ifndef offsetof
#define offsetof(st, m) ((size_t)&(((st *)0)->m))
#endif

IMPORT void ega_set_mode(void);

/* nt_graph.c: TRUE at most once every ~15ms -- see vesa_update(). */
IMPORT int host_lfb_frame_due IPT0();

FORWARD	void	vesa_controller_info();
FORWARD	void	vesa_mode_info();
FORWARD	void	vesa_set_mode();
FORWARD	void	vesa_get_mode();
FORWARD	void	vesa_save_restore();
FORWARD	void	vesa_window_control();
FORWARD	void	vesa_logical_scan_len();
FORWARD	void	vesa_display_start();
FORWARD	void	vesa_dac_palette();
FORWARD	void	vesa_palette_data();
FORWARD	void	vesa_return_prot_mode_interface();

LOCAL boolean	v7_extension_enabled();
LOCAL VOID		v7_enable_extension();
LOCAL boolean	v7_1mb_bank_wrap_get();
LOCAL VOID		v7_1mb_bank_wrap_set();
LOCAL boolean	v7_bank_selection_get();
LOCAL VOID		v7_bank_selection_set();
LOCAL boolean	vga_plane_enabled();
LOCAL VOID		v7_window_control();
LOCAL word		v7_get_bytes_per_scanline();
LOCAL boolean	set_framebuffer_vesa_mode();
LOCAL VOID	set_framebuffer_display_start();

GLOBAL	void		(*vesa_video_func[]) () =
{
	vesa_controller_info,
	vesa_mode_info,
	vesa_set_mode,
	vesa_get_mode,
	vesa_save_restore,
	vesa_window_control,
	vesa_logical_scan_len,
	vesa_display_start,
	vesa_dac_palette,
	vesa_palette_data,
	vesa_return_prot_mode_interface
}; 


/*
 * The VESA mode table.
 *
 * One table keyed by VBE mode number, as in the original: it replaces the
 * three parallel arrays this port used to carry (a table indexed by
 * mode - 0x100, a second indexed directly by standard mode number with
 * all-zero placeholders for the 08h..0Ch gap, and a separate V7 mode map).
 * get_mode_info() below is the only way in.
 *
 * SizeOfScanline starts as info.BytesPerScanLine and `framebuffer` starts
 * FALSE: vesa_init() recomputes both once the LFB aperture is known.
 */
struct vesa_mode_data vesa_mode_tab[] =
{
  {0x000, 0x00, {0x0E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 80, 40, 25, 9, 16, 1, 4, 1, 0, 0, 15, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* text 40x25 mono */
  {0x001, 0x00, {0x0E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 80, 40, 25, 9, 16, 1, 4, 1, 0, 0, 15, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* text 40x25 */
  {0x002, 0x00, {0x0E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 160, 80, 25, 9, 16, 1, 4, 1, 0, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 160, TRUE, FALSE},  /* text 80x25 mono */
  {0x003, 0x00, {0x0E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 160, 80, 25, 9, 16, 1, 4, 1, 0, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 160, TRUE, FALSE},  /* text 80x25 */
  {0x004, 0x00, {0x1E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 80, 320, 200, 8, 8, 1, 2, 2, 1, 8, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* CGA 320x200x4 */
  {0x005, 0x00, {0x1E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 80, 320, 200, 8, 8, 1, 2, 2, 1, 8, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* CGA 320x200x4 mono */
  {0x006, 0x00, {0x1E, 6, 0, 32, 32, 0xB800, 0, 0, 0, 80, 640, 200, 8, 8, 1, 1, 2, 1, 8, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* CGA 640x200x2 */
  {0x007, 0x00, {0x06, 6, 0, 32, 32, 0xB000, 0, 0, 0, 160, 80, 25, 9, 16, 1, 2, 1, 0, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 160, TRUE, FALSE},  /* MDA text 80x25 */
  {0x00D, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 40, 320, 200, 8, 8, 4, 4, 1, 3, 0, 7, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 40, TRUE, FALSE},  /* EGA 320x200x16 */
  {0x00E, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 80, 640, 200, 8, 8, 4, 4, 1, 3, 0, 3, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* EGA 640x200x16 */
  {0x00F, 0x00, {0x16, 6, 0, 64, 64, 0xA000, 0, 0, 0, 80, 640, 350, 8, 14, 4, 4, 1, 3, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* EGA 640x350 mono */
  {0x010, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 80, 640, 350, 8, 14, 4, 4, 1, 3, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* EGA 640x350x16 */
  {0x011, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 80, 640, 480, 8, 16, 4, 4, 1, 3, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* VGA 640x480x2 */
  {0x012, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 80, 640, 480, 8, 16, 4, 4, 1, 3, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 80, TRUE, FALSE},  /* VGA 640x480x16 */
  {0x013, 0x00, {0x1E, 6, 0, 64, 64, 0xA000, 0, 0, 0, 320, 320, 200, 8, 8, 1, 8, 1, 4, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 320, TRUE, FALSE},  /* VGA 320x200x256 */
  {0x100, 0x66, {0x1F, 7, 0, 64, 64, 0xA000, 0, 0, 0, 640, 640, 400, 8, 16, 1, 8, 1, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 640, TRUE, FALSE},  /* 640x400x256 */
  {0x101, 0x67, {0x1F, 7, 0, 64, 64, 0xA000, 0, 0, 0, 640, 640, 480, 8, 16, 1, 8, 1, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 640, TRUE, FALSE},  /* 640x480x256 */
  {0x102, 0x62, {0x1F, 7, 0, 64, 64, 0xA000, 0, 0, 0, 100, 800, 600, 8, 8, 4, 4, 1, 3, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 100, TRUE, FALSE},  /* 800x600x16 */
  {0x103, 0x69, {0x1F, 7, 0, 64, 64, 0xA000, 0, 0, 0, 800, 800, 600, 8, 8, 1, 8, 1, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 800, TRUE, FALSE},  /* 800x600x256 */
  {0x104, 0x65, {0x1F, 7, 0, 64, 64, 0xA000, 0, 0, 0, 128, 1024, 768, 8, 8, 4, 4, 1, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 128, TRUE, FALSE},  /* 1024x768x16 */
};

#define VESA_MODE_COUNT (sizeof(vesa_mode_tab)/sizeof(vesa_mode_tab[0]))


static struct vesa_ctrl_config vesa_ctrl_config = {
	"VESA", 0x200, "Insignia Solutions VESA BIOS(VBE2)", 0, 0x100, "Insignia Solutions", "Insignia SoftWindows", "1.0"
};


LOCAL word    video_memory_total = 8;

/*
 * The VESA BIOS state.  Replaces this port's loose vesa_is_vbe2 /
 * vesa_v7mode / vesa_vesamode globals; see TYP_vesa_config in vesa.h.
 */
GLOBAL TYP_vesa_config vesa_config;

/*
 * VESA linear-frame-buffer ("framebuffer mode") state.
 *
 * Names and decomposition follow the SoftPC original, as recovered from
 * SoftWindows 95: vesa_painting_enabled gates the whole path, and
 * vesa_display_start_offset is a BYTE OFFSET into the frame buffer rather
 * than an absolute guest-physical address, so that VBE function 07h and the
 * protected-mode interface can move the displayed page without the display
 * code having to know where the aperture lives.
 *
 * VesaLfbBase / VesaLfbSize are this port's names for the original's
 * display_config / video_memory_total.  The reservation itself is genuinely
 * NTVDM-specific -- the original takes the aperture from its own host video
 * memory allocator, we carve it out of the VDM arena in config.c.
 */
GLOBAL boolean vesa_painting_enabled     = FALSE;
GLOBAL IU32    vesa_display_start_offset = 0;   /* byte offset into the fb  */
GLOBAL word    vesa_size_of_scanline     = 0;   /* current logical stride   */
GLOBAL word    vesa_pixel_width          = 0;
GLOBAL word    vesa_pixel_height         = 0;

/*
 * Host pointer to the first displayed pixel.  Kept here rather than in the
 * host paint routine so nt_vga.c does not have to pull in the sas headers
 * just to translate one guest-physical address.
 */
GLOBAL IU8 *vesa_framebuffer_ptr()
{
	return vesa_painting_enabled
	     ? (IU8 *)getPtrToPhysAddrByte(VesaLfbBase + vesa_display_start_offset)
	     : (IU8 *)0;
}

LOCAL VOID vesa_shadow_begin();

/*
 * get_mode_info()
 *
 * Look a VBE mode number up in the table.  Answers TRUE and fills *modedata
 * only for a mode that is actually implemented, so every caller gets the
 * "mode not supported" test for free.  The original is the same function,
 * hand-unrolled four ways by its compiler.
 */
LOCAL boolean
get_mode_info(mode, modedata)
word mode;
struct vesa_mode_data **modedata;
{
	int i;

	for (i = 0; i < (int)VESA_MODE_COUNT; i++)
	{
		if (vesa_mode_tab[i].mode == mode && vesa_mode_tab[i].available)
		{
			*modedata = &vesa_mode_tab[i];
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * vesa_init()
 *
 * Validate the mode table once, at machine init, and publish the results:
 * which modes exist, which of them can be linear-frame-buffer-backed, and
 * for those the PhysBasePtr and NumberOfImagePages a VBE 2.0 client needs.
 *
 * The original splits this: host_validate_vesa_modes() marks a mode
 * available when its host can paint it (on the IRIX host, 8bpp only -- which
 * is why the original's table has no 16-colour planar VESA modes at all),
 * then vesa_init() drops any mode whose frame does not fit video memory and
 * fills in the two fields.  Here the banked 4-plane modes DO work, through
 * the V7 plane store and CVIDC, so availability is not the 8bpp test; what
 * the 8bpp-packed test decides is `framebuffer`, i.e. whether the mode can
 * be painted straight out of the aperture.
 */
GLOBAL VOID
vesa_init()
{
	struct vesa_mode_data *md;
	int i, n = 0;

	vesa_config.mode_data    = (struct vesa_mode_data *)0;
	vesa_config.current_mode = 0;
	vesa_config.is_vbe2      = FALSE;

	for (i = 0; i < (int)VESA_MODE_COUNT; i++)
	{
		md = &vesa_mode_tab[i];

		md->SizeOfScanline = md->info.BytesPerScanLine;
		md->framebuffer    = FALSE;

		if (!md->available)
			continue;

		/*
		 * The framebuffer fast path is flat 8bpp packed pixels only: no
		 * planes, no banking, no Map-Mask, no latches.  That is what lets
		 * us hand the aperture to the guest as plain RAM and blit it
		 * straight to the host surface.
		 *
		 * The v7mode test is not redundant: standard mode 13h is 8bpp
		 * packed too, but vesa_set_mode() programmes it through
		 * ega_set_mode() and never arms a framebuffer for it.  Without
		 * this we would set the LFB attribute bit and a PhysBasePtr for
		 * 13h in function 01h, then accept BX bit 14 for it and return
		 * success having quietly programmed the banked mode -- precisely
		 * the lie the LFB work exists to stop telling.
		 */
		if (VesaLfbSize && VesaLfbBase && md->v7mode
		    && md->info.MemoryModelType == 4
		    && md->info.BitsPerPixel == 8)
		{
			IU32 frame = (IU32)md->info.BytesPerScanLine
			           * (IU32)md->info.PixelHeight;
			IU32 pages = frame ? VesaLfbSize / frame : 0;

			if (pages)
			{
				md->framebuffer             = TRUE;
				md->info.PhysBasePtr        = VesaLfbBase;
				md->info.NumberOfImagePages = (byte)(pages - 1);
			}
		}

		/*
		 * Only the extended modes go in the VBE mode list; the standard
		 * EGA/VGA numbers are in the table so that functions 01h and 02h
		 * can serve them, not to be advertised as VESA modes.
		 */
		if (md->mode >= 0x100 && n < VESA_MAX_MODES)
			vesa_config.supported_modes[n++] = md->mode;
	}

	vesa_config.supported_modes[n] = 0xFFFF;
	vesa_config.mode_count         = n;

	vesa_painting_enabled = FALSE;

	VesaLfbTrace("vesa_init", (IU32)n, VesaLfbBase);
}

/*
 * set_framebuffer_display_start()
 *
 * Point the display at vesa_display_start_offset.  Reconstructed from the
 * SoftPC original: it refreshes the stride and height from the mode, and
 * when the visible frame would run off the end of the aperture it RESETS the
 * offset to zero rather than failing the request -- a client that asks for an
 * impossible page gets page 0, not a dead screen.
 */
LOCAL VOID
set_framebuffer_display_start(config, clear)
TYP_vesa_config *config;
boolean clear;
{
	struct vesa_mode_data *md;

	/* The original's guard is (config && config->mode_data && config->paint);
	 * vesa_painting_enabled stands in for the paint member here. */
	if (!config || !config->mode_data || !vesa_painting_enabled)
		return;

	md = config->mode_data;

	/*
	 * Refresh the live geometry from the mode data.  Taking the stride from
	 * md->SizeOfScanline rather than info.BytesPerScanLine is the point of
	 * the field: a logical scan line length a client set with function 06h
	 * survives every later display-start change, until the next mode set
	 * resets it.
	 */
	vesa_size_of_scanline = md->SizeOfScanline;
	vesa_pixel_width      = md->info.PixelWidth;
	vesa_pixel_height     = md->info.PixelHeight;

	if ((IU32)vesa_size_of_scanline * (IU32)vesa_pixel_height
	        + vesa_display_start_offset > VesaLfbSize)
		vesa_display_start_offset = 0;

	if (clear)
		sas_fills(VesaLfbBase + vesa_display_start_offset, 0,
		          (IU32)vesa_size_of_scanline * (IU32)vesa_pixel_height);
}

/*
 * set_framebuffer_vesa_mode() / unset_framebuffer_vesa_mode()
 *
 * Enter and leave a linear-frame-buffer mode.  The original pair also
 * sas_connect_memory()s the aperture and, when the mode has a banked window,
 * A0000-AFFFF.  Here the aperture is connected once and for all by
 * VesaLfbReserve() (config.c) and the A0000 regen window stays owned by the
 * V7 banked path, so only the painting state changes.
 *
 * The original takes the config as a first argument too, but only to reach
 * host_set_vesa_mode() and to store the host paint routine in config->paint.
 * Neither exists here, so the mode data alone is enough.
 */
LOCAL boolean
set_framebuffer_vesa_mode(md)
struct vesa_mode_data *md;
{
	if (!md || !md->framebuffer)
		return FALSE;

	vesa_display_start_offset = 0;
	vesa_size_of_scanline     = md->SizeOfScanline;
	vesa_pixel_width          = md->info.PixelWidth;
	vesa_pixel_height         = md->info.PixelHeight;
	vesa_painting_enabled     = TRUE;

	/*
	 * The original installs its own update algorithm here -- literally
	 * "update_alg = vesa_update" -- instead of letting the EGA display-mode
	 * classifier pick one of the plane-store routines.  Do the same;
	 * update_alg is a struct of function pointers in this port, so only
	 * calc_update changes.
	 */
	update_alg.calc_update = vesa_update;

	return TRUE;
}

GLOBAL VOID
unset_framebuffer_vesa_mode()
{
	vesa_painting_enabled     = FALSE;
	vesa_display_start_offset = 0;
	vesa_size_of_scanline     = 0;
	vesa_pixel_width          = 0;
	vesa_pixel_height         = 0;
}

/*
 * vesa_repaint_screen()
 *
 * Re-point the display at the current frame without disturbing anything
 * else.  Called when the host surface has been invalidated underneath us.
 */
GLOBAL VOID
vesa_repaint_screen()
{
	if (vesa_painting_enabled)
		set_framebuffer_display_start(&vesa_config, FALSE);
}

/*
 * vesa_page_dirty() / vesa_page_painted()
 *
 * Per-page state for the frame buffer walk in vesa_update().  The original
 * reads bit 8 of the per-4K-page flag word the host keeps in
 * GdpPtr->mem_dirty_ptr[] -- CLEAR means "written since the last paint" --
 * and sets the bit again as it paints each page.
 *
 * That tracking comes from write-protecting the frame buffer in the host,
 * which none of this port's three CPU back ends does: the aperture is
 * ordinary VDM arena RAM (config.c), the guest writes it with no trap and no
 * VM exit, and nothing marks it.  So every page reads dirty and the walk
 * below coalesces the whole visible frame into a single run -- the full-frame
 * fallback.  The pair is kept in the original's shape because it is exactly
 * where HAXM's and WHP's per-page dirty bitmaps plug in; with them the walk
 * starts finding real runs and needs no other change.
 *
 * The original's scr_refresh_required test needs no counterpart for the same
 * reason: an unconditionally dirty page map already repaints everything
 * screen_refresh_required() could ask for.
 */
/*
 * This port's dirty source: a shadow copy of the displayed frame, compared
 * page by page.  The guest writes the frame buffer without any trap, so the
 * only way to learn what changed is to look; a 4K memcmp is cheap next to
 * painting the page (Duke3D in VBE mode 103h, 800x600: ~1.5 ms per full
 * repaint, ~63 a second, 9% of the CPU thread on WHP -- most of them showing
 * a frame the game had not finished redrawing or had not touched at all).
 * Painting only copies palette indices into the console's 8-bit DIB, so a
 * palette change needs no repaint.  A full repaint is forced whenever the
 * shadow is unprimed, the displayed range moves (mode set, page flip via
 * the display start), screen_refresh_required() asks for one, and every
 * VESA_FULL_REPAINT_PASSES passes (~1 s at the ~15 ms frame rate limit)
 * as a safety net.
 */
#define VESA_FULL_REPAINT_PASSES	64

LOCAL IU8     *vesa_shadow       = (IU8 *)0;
LOCAL IU32     vesa_shadow_pages = 0;	/* allocated size, in pages */
LOCAL IU32     vesa_shadow_first = 0;	/* first displayed page it holds */
LOCAL IU32     vesa_shadow_count = 0;	/* displayed pages it holds */
LOCAL boolean  vesa_shadow_full  = TRUE;	/* repaint everything this pass */
LOCAL IU32     vesa_shadow_pass  = 0;

/* Called once per vesa_update() pass, before the page walk. */
LOCAL VOID
vesa_shadow_begin(first_page, last_page)
IU32 first_page;
IU32 last_page;
{
	IU32  count = last_page - first_page + 1;

	if (count > vesa_shadow_pages)
	{
		IU8 *p = (IU8 *)realloc(vesa_shadow, (size_t)count << 12);

		if (p == (IU8 *)0)
		{
			free(vesa_shadow);
			vesa_shadow       = (IU8 *)0;
			vesa_shadow_pages = 0;
		}
		else
		{
			vesa_shadow       = p;
			vesa_shadow_pages = count;
		}
	}

	vesa_shadow_full = vesa_shadow == (IU8 *)0
	                || first_page != vesa_shadow_first
	                || count != vesa_shadow_count
	                || getVideodirty_total() >= 1000000L
	                || ++vesa_shadow_pass >= VESA_FULL_REPAINT_PASSES;
	if (vesa_shadow_full)
		vesa_shadow_pass = 0;
	vesa_shadow_first = first_page;
	vesa_shadow_count = count;
}

LOCAL boolean
vesa_page_dirty(page)
IU32 page;
{
	IU8 *src, *shadow;

	if (vesa_shadow == (IU8 *)0)
		return TRUE;

	src    = (IU8 *)getPtrToPhysAddrByte(page << 12);
	shadow = vesa_shadow + ((page - vesa_shadow_first) << 12);

	if (!vesa_shadow_full && memcmp(shadow, src, 0x1000) == 0)
		return FALSE;

	memcpy(shadow, src, 0x1000);
	return TRUE;
}

LOCAL VOID
vesa_page_painted(page)
IU32 page;
{
}

/*
 * vesa_paint()
 *
 * Paint the scan lines covered by frame buffer pages page_start..page_end,
 * starting at row screen_y.  The original works out the last covered line by
 * rounding the end of the page run UP to a whole scan line and clamping to
 * the mode height; same arithmetic here, only the host call differs -- the
 * original passes a host pointer walking the buffer bottom-up, while this
 * port's paint routines take a byte offset into the source and the
 * destination row (see nt_v7vga_hi_graph_* in nt_vga.c).
 *
 * The original follows the paint with sas_touched_pages(), which tells its
 * shared-memory host backend that those pages have been read.  Nothing here
 * needs it, so page_start is only carried for symmetry with the original's
 * signature.
 */
LOCAL VOID
vesa_paint(screen_y, page_start, page_end)
int  screen_y;
IU32 page_start;
IU32 page_end;
{
	IS32 span;
	int  last_line;

	span = (IS32)((page_end + 1) << 12)
	     - (IS32)(VesaLfbBase + vesa_display_start_offset)
	     + (IS32)vesa_size_of_scanline - 1;

	last_line = (int)(span / (IS32)vesa_size_of_scanline);
	if (last_line > (int)vesa_pixel_height)
		last_line = (int)vesa_pixel_height;

	/*
	 * The original cannot reach an empty band, but this port's host paint
	 * routines are do-while loops that would paint one line for a height of
	 * zero, so refuse it here rather than there.
	 */
	if (last_line <= screen_y)
		return;

	(*paint_screen)((int)((IS32)screen_y * (IS32)vesa_size_of_scanline),
	                0, screen_y,
	                (int)vesa_pixel_width, last_line - screen_y);
}

/*
 * vesa_update()
 *
 * The update algorithm for framebuffer modes, installed by
 * set_framebuffer_vesa_mode().  Walks the pages of the visible frame,
 * collects maximal runs of dirty pages and paints each run in one go,
 * exactly as the original does.
 *
 * Two things are this port's and not the original's.  The rate limit is
 * genuinely needed: haxm_sync_vram() calls host_graphics_tick() on EVERY VM
 * exit and nt_graphics_tick() only divides that by TICKS_PER_FLUSH (2), so
 * without host_lfb_frame_due() a full-frame fallback repaints and calls
 * InvalidateConsoleDIBits thousands of times a second.  The
 * host_start_update()/host_end_update() bracket is how every other update
 * routine in this port reaches the console screen buffer; the original's
 * host interface has no equivalent.
 */
GLOBAL VOID
vesa_update()
{
	IU32    first_page, last_page, page;
	IU32    run_start = 0, run_end = 0;
	int     screen_y  = 0;
	boolean do_paint  = FALSE;

	if (!vesa_painting_enabled || get_display_disabled())
		return;

	/* A mode set in progress may not have a stride yet. */
	if (!vesa_size_of_scanline || !vesa_pixel_height)
		return;

	if (!host_lfb_frame_due())
		return;

	first_page = (VesaLfbBase + vesa_display_start_offset) >> 12;
	last_page  = (VesaLfbBase + vesa_display_start_offset
	              + (IU32)vesa_size_of_scanline * (IU32)vesa_pixel_height
	              - 1) >> 12;

	vesa_shadow_begin(first_page, last_page);

	host_start_update();

	for (page = first_page; page <= last_page; page++)
	{
		if (vesa_page_dirty(page))
		{
			if (!do_paint)
			{
				IS32 skip = (IS32)(page << 12)
				          - (IS32)(VesaLfbBase + vesa_display_start_offset);

				run_start = page;
				do_paint  = TRUE;
				screen_y  = skip > 0
				          ? (int)(skip / (IS32)vesa_size_of_scanline)
				          : 0;
			}
			vesa_page_painted(page);
			run_end = page;
		}
		else if (do_paint)
		{
			do_paint = FALSE;
			vesa_paint(screen_y, run_start, run_end);
		}
	}

	if (do_paint)
		vesa_paint(screen_y, run_start, run_end);

	host_end_update();

	/*
	 * The plane-store dirty counters are not what we just painted from, but
	 * the guest can still have touched the A000 window while an LFB mode was
	 * up.  Drop them so that leaving the mode does not hand the banked update
	 * routines a stale video_copy[] plus a huge dirty total.
	 */
	setVideodirty_total(0);
	setVideodirty_low(0x80001);
	setVideodirty_high(-1);
}

/*
 * vesa_notify_mode_change()
 *
 * Whatever framebuffer mode was active is over.  Driven, as in the original,
 * from the CRTC index 11h (Vertical Retrace End) write handler in vga_prts.c,
 * gated on vesa_painting_enabled -- which catches guests that reprogram the
 * CRTC without going through INT 10h as well as every INT 10h mode set, since
 * low_set_mode() writes CRTC 11h itself.
 *
 * That hook is only safe because vesa_set_mode() now arms the framebuffer
 * AFTER v7vga_extended_set_mode() has programmed the registers, so a mode set
 * cannot tear itself down.
 */
GLOBAL VOID
vesa_notify_mode_change()
{
	unset_framebuffer_vesa_mode();
	vesa_config.mode_data    = (struct vesa_mode_data *)0;
	vesa_config.current_mode = 0;
}

//
//
//

GLOBAL boolean
vbe2_rom()
{
	static int vbe2_rom_present = -1;
	char oem_name[36];

	if ( vbe2_rom_present == -1 )
	{
		sas_loads(effective_addr(EGA_SEG, VESA_BIOS_OEM_NAME_OFFS), oem_name, 35);
		oem_name[35] = 0;
		vbe2_rom_present = strstr(oem_name, "VBE2") != 0;
	}
	return vbe2_rom_present;
}


//
// INT10h functions
//

/*(
----------------------------------------------------------------------

Function:	
		vesa_controller_info()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 0

Input:
		ES:DI = buffer for SuperVGA information

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
				ES:DI buffer filled
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_controller_info()
{
	struct vesa_ctrl_info *cinfo;
	int i, offset, len;
	word mode_count, OEMNameOffset, SupportedModesOffset;
	IU32 rom;
	char signature[4];

	cinfo = (struct vesa_ctrl_info *)effective_addr(getES(), getDI());
	sas_loads((IU32)&cinfo->VbeSignature, signature, sizeof(signature));
	
	sas_stores((IU32)&cinfo->VbeSignature, vesa_ctrl_config.VbeSignature, 4);
	sas_storew((IU32)&cinfo->VbeVersion, vesa_ctrl_config.VbeVersion);
	sas_storedw((IU32)&cinfo->Capabilities, vesa_ctrl_config.Capabilities);
	sas_storew((IU32)&cinfo->TotalMemory, video_memory_total);

	if (strncmp(signature, "VBE2", sizeof(signature)))
	{
		vesa_config.is_vbe2 = FALSE;

		/*
		 * Pre-VBE-2.0: the mode list lives in BIOS ROM, so publish the
		 * one vesa_init() worked out over the static list the ROM image
		 * carries -- otherwise a mode that validation dropped would
		 * still be advertised.  The original does exactly this, and caps
		 * at 19 modes, which is precisely what fits between
		 * VESA_BIOS_SUPP_MODES_OFFS and the bank-switch function that
		 * follows it at VESA_BIOS_BANK_SW_FUNC_OFFS.
		 */
		rom = effective_addr(EGA_SEG, VESA_BIOS_SUPP_MODES_OFFS);
		mode_count = (word)vesa_config.mode_count;
		if (mode_count > VESA_BIOS_SUPP_MODES_MAX)
			mode_count = VESA_BIOS_SUPP_MODES_MAX;
		for (i = 0; i < (int)mode_count; i++)
		{
			sas_store_no_check(rom,     (half_word)(vesa_config.supported_modes[i] & 0xFF));
			sas_store_no_check(rom + 1, (half_word)(vesa_config.supported_modes[i] >> 8));
			rom += 2;
		}
		sas_store_no_check(rom,     0xFF);
		sas_store_no_check(rom + 1, 0xFF);

		sas_storew((IU32)&cinfo->OEMNameOffset, VESA_BIOS_OEM_NAME_OFFS);
		sas_storew((IU32)&cinfo->OEMNameSegment, EGA_SEG);
		sas_storew((IU32)&cinfo->SupportedModesOffset, VESA_BIOS_SUPP_MODES_OFFS);
		sas_storew((IU32)&cinfo->SupportedModesSegment, EGA_SEG);

	} else {
		vesa_config.is_vbe2 = TRUE;

		OEMNameOffset = getDI() + offsetof(struct vesa_ctrl_info, Reserved2);
		sas_storew((IU32)&cinfo->OEMNameOffset, OEMNameOffset);
		sas_storew((IU32)&cinfo->OEMNameSegment, getES());
		len = strlen(vesa_ctrl_config.OEMName) + 1;
		sas_stores((IU32)cinfo->Reserved2, vesa_ctrl_config.OEMName, len);
		offset = len;
		
		SupportedModesOffset = getDI() + offsetof(struct vesa_ctrl_info, Reserved1);
		sas_storew((IU32)&cinfo->SupportedModesOffset, SupportedModesOffset);
		sas_storew((IU32)&cinfo->SupportedModesSegment, getES());
		/*
		 * Copy the VESA mode list into the client-supplied buffer's
		 * Reserved1 area (VBE2: the mode list is stored inside the
		 * caller's info block rather than in BIOS ROM), terminator and
		 * all.
		 *
		 * Two pre-existing bugs were fixed here, both worth remembering
		 * because the loop is written out again above for the ROM copy:
		 *
		 *   1. The loop bound was sizeof(the array) -- the BYTE size,
		 *      12 -- instead of the element count, so it read six words
		 *      past the end of the array and wrote garbage.
		 *
		 *   2. The first argument to sas_storew was
		 *      ((word*)cinfo->Reserved1)[i], the VALUE at Reserved1[i]
		 *      rather than its ADDRESS: a missing `&`.  The dereference
		 *      read uninitialised guest memory and sas_storew then wrote
		 *      the mode number to whatever address that produced.
		 *
		 * Exposed by GVFM's VBE2 controller-info query after the
		 * cvidcnew C4DFLL fix let GVFM's rendering progress far enough
		 * to actually make VESA calls.
		 */
		for (i = 0; i <= vesa_config.mode_count; i++)
			sas_storew((IU32)&((word*)cinfo->Reserved1)[i],
			           vesa_config.supported_modes[i]);

		sas_storew((IU32)&cinfo->OemSoftwareRev, vesa_ctrl_config.OemSoftwareRev);
		
		sas_storew((IU32)&cinfo->OemVendorNameOffset, OEMNameOffset + offset);
		sas_storew((IU32)&cinfo->OemVendorNameSegment, getES());
		len = strlen(vesa_ctrl_config.OemVendorName) + 1;
		sas_stores((IU32)&cinfo->Reserved2[offset], vesa_ctrl_config.OemVendorName, len);
		offset += len;

		sas_storew((IU32)&cinfo->OemProductNameOffset, OEMNameOffset + offset);
		sas_storew((IU32)&cinfo->OemProductNameSegment, getES());
		len = strlen(vesa_ctrl_config.OemProductName) + 1;
		sas_stores((IU32)&cinfo->Reserved2[offset], vesa_ctrl_config.OemProductName, len);
		offset += len;

		sas_storew((IU32)&cinfo->OemProductRevOffset, OEMNameOffset + offset);
		sas_storew((IU32)&cinfo->OemProductRevSegment, getES());
		len = strlen(vesa_ctrl_config.OemProductRev) + 1;
		sas_stores((IU32)&cinfo->Reserved2[offset], vesa_ctrl_config.OemProductRev, len);
	}
	setAX(0x004F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_controller_info()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 1

Input:
		CX    =  SuperVGA video mode
		ES:DI = 256-byte buffer for mode information

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
				ES:DI buffer filled
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_mode_info()
{
	struct vesa_mode_info *modeinfo;
	struct vesa_mode_data *md;
	struct vbe_mode_info  *modedata;
	word mode = getCX();

	modeinfo = (struct vesa_mode_info *)effective_addr(getES(), getDI());

	/* The original masks CX with 0x3FFF, dropping a caller's bit 14/15. */
	if (!get_mode_info((word)(mode & 0x3FFF), &md))
	{
		setAX(0x014F);
		return;
	}
	modedata = &md->info;

	/*
	 * Only claim VESA_MODEATTR_LFB for a mode we can really back, and only
	 * to a VBE2 caller (PhysBasePtr does not exist before VBE 2.0).  A
	 * client that sees the bit will ask for the mode with BX bit 14 and
	 * then map PhysBasePtr through DPMI 0800h.
	 */
	{
		word attr = modedata->ModeAttributes;

		if (vesa_config.is_vbe2 && md->framebuffer)
			attr |= VESA_MODEATTR_LFB;
		sas_storew ((IU32)&modeinfo->info.ModeAttributes, attr);
	}
	sas_store  ((IU32)&modeinfo->info.WindowAAttributes, modedata->WindowAAttributes);
	sas_store  ((IU32)&modeinfo->info.WindowBAttributes, modedata->WindowBAttributes);
	sas_storew ((IU32)&modeinfo->info.WindowGranularity, modedata->WindowGranularity);
	sas_storew ((IU32)&modeinfo->info.WindowSize, modedata->WindowSize);
	sas_storew ((IU32)&modeinfo->info.StartSegmentWindowA, modedata->StartSegmentWindowA);
	sas_storew ((IU32)&modeinfo->info.StartSegmentWindowB, modedata->StartSegmentWindowB);
	sas_storew ((IU32)&modeinfo->info.BankSwitchFunctionOffset, VESA_BIOS_BANK_SW_FUNC_OFFS);
	sas_storew ((IU32)&modeinfo->info.BankSwitchFunctionSegment, EGA_SEG);
	sas_storew ((IU32)&modeinfo->info.BytesPerScanLine, modedata->BytesPerScanLine);
	sas_storew ((IU32)&modeinfo->info.PixelWidth, modedata->PixelWidth);
	sas_storew ((IU32)&modeinfo->info.PixelHeight, modedata->PixelHeight);
	sas_store  ((IU32)&modeinfo->info.CharacterCellPixelWidth, modedata->CharacterCellPixelWidth);
	sas_store  ((IU32)&modeinfo->info.CharacterCellPixelHeight, modedata->CharacterCellPixelHeight);
	sas_store  ((IU32)&modeinfo->info.NumberOfMemoryPlanes, modedata->NumberOfMemoryPlanes);
	sas_store  ((IU32)&modeinfo->info.BitsPerPixel, modedata->BitsPerPixel);
	sas_store  ((IU32)&modeinfo->info.NumberOfBanks, modedata->NumberOfBanks);
	sas_store  ((IU32)&modeinfo->info.MemoryModelType, modedata->MemoryModelType);
	sas_store  ((IU32)&modeinfo->info.SizeOfBank, modedata->SizeOfBank);
	/*
	 * NumberOfImagePages -- how many whole frames fit in display memory,
	 * minus one -- is now whatever vesa_init() worked out for a
	 * framebuffer-capable mode, and the table constant otherwise.  It used
	 * to be recomputed on every call here, which is what vesa_init() exists
	 * to stop.
	 */
	sas_store  ((IU32)&modeinfo->info.NumberOfImagePages, modedata->NumberOfImagePages);
	sas_store  ((IU32)&modeinfo->info.Reserved1, modedata->Reserved1);
	sas_store  ((IU32)&modeinfo->info.RedMaskSize, modedata->RedMaskSize);
	sas_store  ((IU32)&modeinfo->info.RedFieldPosition, modedata->RedFieldPosition);
	sas_store  ((IU32)&modeinfo->info.GreenMaskSize, modedata->GreenMaskSize);
	sas_store  ((IU32)&modeinfo->info.GreenFieldPosition, modedata->GreenFieldPosition);
	sas_store  ((IU32)&modeinfo->info.BlueMaskSize, modedata->BlueMaskSize);
	sas_store  ((IU32)&modeinfo->info.BlueFieldPosition, modedata->BlueFieldPosition);
	sas_store  ((IU32)&modeinfo->info.ReservedMaskSize, modedata->ReservedMaskSize);
	sas_store  ((IU32)&modeinfo->info.ReservedFieldPosition, modedata->ReservedFieldPosition);
	sas_store  ((IU32)&modeinfo->info.DirectColourModeInfo, modedata->DirectColourModeInfo);
	if (vesa_config.is_vbe2)
	{
		sas_storedw((IU32)&modeinfo->info.PhysBasePtr, modedata->PhysBasePtr);
		sas_storedw((IU32)&modeinfo->info.OffScreenMemOffset, modedata->OffScreenMemOffset);
		sas_storew ((IU32)&modeinfo->info.OffScreenMemSize, modedata->OffScreenMemSize);
	}
	setAX(0x004F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_set_mode()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 2

Input:
		BX    = new video mode
		ES:DI = (VBE 3.0+) CRTC information block, bit mode bit 11 set

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed

----------------------------------------------------------------------
)*/
/*
 * Honouring BX bit 14, "use the linear frame buffer".
 *
 * vesa_init() made the per-mode decision and recorded it as
 * mode_data->framebuffer.  When the answer is NO we fail the request with
 * AH=01h.
 * That is what the VBE spec asks for ("mode not supported in the requested
 * configuration") and it makes a VBE2 client fall back to the banked window,
 * which works.
 *
 * What it must NOT do is mask bit 14 away and return AH=00h, i.e. tell the
 * client its LINEAR mode was set while actually programming a BANKED V7
 * window and reporting PhysBasePtr = 0.  A client that believes us (BLOOD /
 * Build vidoption 1 through DOS/4GW) then renders through a frame pointer
 * that does not address the regen window at all: the picture that reaches
 * the screen is whatever got there by other means while the engine's own
 * data is overwritten underneath it, which is the "geometry correct, sprites
 * wrong and churning every frame" signature.
 */
GLOBAL VOID
vesa_set_mode()
{
	struct vesa_mode_data *md = (struct vesa_mode_data *)0;
	word reqbx = getBX();
	word mode  = reqbx & 0x1FF;
	boolean have_mode = get_mode_info(mode, &md);

	/*
	 * Bit 14 = use linear frame buffer.  Never strip it silently -- see
	 * the comment above.  vesa_init() decided per mode whether we can back
	 * one, so this is now a table lookup rather than a recomputation.
	 */
	if ((reqbx & VESA_SETMODE_LFB) && !(have_mode && md->framebuffer))
	{
		/* VesaLfbEnabled == 0 restores the old lenient behaviour on
		 * purpose, for A/B testing against a pre-LFB build: ignore the
		 * bit and program the banked mode.  See config.h. */
		if (VesaLfbEnabled)
		{
			VesaLfbTrace("mode REFUSED", mode, VesaLfbBase);
			setAX(0x014F);
			return;
		}
	}

	/*
	 * Any mode set leaves the previous framebuffer mode behind.  Clear it
	 * first so a failed or banked set cannot leave the display path
	 * pointing at a stale frame buffer.
	 */
	unset_framebuffer_vesa_mode();

	if (have_mode && md->v7mode)
	{
		/*
		 * Recorded before the mode set because set_framebuffer_display_start()
		 * below needs mode_data; safe because the CRTC 11h handler that would
		 * clear it is gated on vesa_painting_enabled, still off.
		 *
		 * The stride goes back to the mode's own BytesPerScanLine here: a
		 * logical scan line length an earlier client set with function 06h
		 * must not leak into the new mode.  The original does the same, in
		 * the same place.
		 */
		vesa_config.mode_data    = md;
		vesa_config.current_mode = mode;
		md->SizeOfScanline       = md->info.BytesPerScanLine;

		/*
		 * Bit 15 = preserve display memory.  The V7 BIOS carries the same
		 * request in bit 7 of BL (v7vga_extended_set_mode reads getBL()
		 * and stores it into ega_info), so map it across instead of
		 * dropping it and clearing the screen against the client's wish.
		 */
		setBL((byte)(md->v7mode |
		             ((reqbx & VESA_SETMODE_NOCLEAR) ? 0x80 : 0x00)));

		/*
		 * An LFB mode is an ordinary V7 mode whose PIXELS come from the
		 * LFB hole instead of the plane store.  We deliberately still run
		 * the full V7 mode set so the CRTC, the host window size and the
		 * DAC palette are all programmed exactly as for the banked mode --
		 * only the source of the displayed bytes changes.
		 */
		v7vga_extended_set_mode();

		/*
		 * Arm the framebuffer mode AFTER the registers are programmed,
		 * as the original does: set_framebuffer_vesa_mode() installs
		 * vesa_update() as the update algorithm itself, so it does not
		 * have to beat choose_display_mode() to the decision, and the
		 * CRTC 11h writes inside low_set_mode() happen while painting is
		 * still off and so cannot trip vesa_notify_mode_change().
		 */
		if (reqbx & VESA_SETMODE_LFB)
		{
			(void)set_framebuffer_vesa_mode(md);
			VesaLfbTrace("mode ACCEPTED", mode, VesaLfbBase);
		}

		/* Point the display at the frame, clearing it unless the caller
		 * asked us to preserve display memory.  A no-op when this was not
		 * a framebuffer mode set. */
		set_framebuffer_display_start(&vesa_config,
		                              !(reqbx & VESA_SETMODE_NOCLEAR));

		/*
		 * A VESA mode set IS a mode change, so say so rather than relying
		 * on the register writes inside low_set_mode() to be noticed.  The
		 * host only re-runs choose_display_mode() -- which is what picks
		 * calc_update and paint_screen, and therefore the only thing that
		 * can route the display at the LFB -- when this flag is set.
		 * Flagging twice is harmless; never flagging leaves the display on
		 * the previous mode's routines, which is a black screen.
		 */
		flag_mode_change_required();

		setBX(mode);
		setAX(0x004F);
	}
	else
	{
		/*
		 * A standard EGA/VGA mode number: in the table (so function 01h can
		 * describe it) but with no V7 mode, so ega_set_mode() programmes it
		 * and no framebuffer is involved.  mode_data stays NULL, which is
		 * how the original marks "current mode was not set through VBE" --
		 * vesa_get_mode() then falls back to the BIOS mode byte.
		 */
		if (have_mode)
		{
			/* Same bit 15 -> bit 7 mapping as the extended path above;
			 * ega_set_mode() reads the no-clear flag out of AL. */
			setAL((byte)(mode |
			             ((reqbx & VESA_SETMODE_NOCLEAR) ? 0x80 : 0x00)));
			vesa_config.current_mode = mode;
			vesa_config.mode_data    = (struct vesa_mode_data *)0;
			ega_set_mode();
			setAX(0x004F);
		}
		else
		{
			setAX(0x014F);
		}
	}
	if (getAX() == 0x4F)
	{
		if (!v7_extension_enabled()) v7_enable_extension();
		if (!v7_1mb_bank_wrap_get()) v7_1mb_bank_wrap_set();
		if (!v7_bank_selection_get()) v7_bank_selection_set();
	}
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_get_mode()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 3

Input:
		None

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
				BX = video mode
					bit 13: VBE/AF v1.0P accelerated video mode
					bit 14: linear frame buffer enabled (VBE v2.0+)
					bit 15: don't clear video memory
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_get_mode()
{
	/*
	 * As the original: with no VBE mode set, report the BIOS mode byte.
	 * Unlike the original we also report bit 14 when the frame buffer is
	 * live, which is what VBE 2.0 asks for and what a client needs to tell
	 * a linear mode from a banked one.
	 */
	if (!vesa_config.mode_data)
		setBX(sas_hw_at(vd_video_mode));
	else
		setBX((word)(vesa_config.mode_data->mode |
		             (vesa_painting_enabled ? VESA_SETMODE_LFB : 0)));
	
	setAX(0x004F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_save_restore()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 4

Input:
		DL    =  subfunction
			00h get state buffer size
				Return: BX = number of 64-byte blocks needed
			01h save video states
				ES:BX -> buffer
			02h restore video states
				ES:BX -> buffer
		CX    = states to save/restore

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_save_restore()
{
	video_adapter = VGA;
	vga_int_1C();
}


/*(
----------------------------------------------------------------------

Function:	
		vesa_window_control()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 5

Input:
		BH     = subfunction
			00h select video memory window
				DX = window address in video memory (in granularity units)
			01h get video memory window
				Return: DX = window address in video memory (in gran. units)
		BL     = window number
			00h window A
			01h window B
		ES     = selector for memory-mapped registers (VBE 2.0+, when 
		         called from 32-bit protected mode)

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_window_control()
{
	byte bit16, bit17, bitlo;

	if (getBL() == 0)
	{
		switch (getBH())
		{
		case 0: // select video memory window
			if (getDX() < 8)
			{
				v7_window_control();
				setAX(0x004F);
				return;
			}
			break;
		case 1: // get video memory window
			if (vga_plane_enabled())
			{
				outb(EGA_SEQ_INDEX, 0xf9);  // Page Select
				inb(EGA_SEQ_DATA, &bit16);
				inb(EGA_GC_POS1, &bit17);
				outb(EGA_SEQ_INDEX, 0xf6);
				inb(EGA_SEQ_DATA, &bitlo);
				setDX((bit16&1) | (((bit17 >> 5) & 1) << 1) | ((bitlo & 3) << 2));
			}
			else
			{
				outb(EGA_SEQ_INDEX, 0xf6);
				inb(EGA_SEQ_DATA, &bitlo);
				setDX(bitlo & 3);
			}
			setAX(0x004F);
			return;
		}
	}
	setAX(0x014F);
}


/*(
----------------------------------------------------------------------

Function:	
		vesa_logical_scan_len()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 6

Input:
		BH     = subfunction
			00h set scan line length
				CX = desired width in pixels
			01h get scan line length

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed
		BX = bytes per scan line
		CX = number of pixels per scan line
		DX = maximum number of scan lines

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_logical_scan_len()
{
	struct vesa_mode_data *md = vesa_config.mode_data;
	word width, bytes_per_scanline, lines;
	boolean plane_enabled;
	byte val, bytes_per_pixel;

	/* The original's guard too: no VBE mode set means nothing to do. */
	if (!md || !md->v7mode)
	{
		setAX(0x014F);
		return;
	}
	plane_enabled = vga_plane_enabled();

	/*
	 * In a framebuffer mode the logical scan line length IS our stride into
	 * the aperture; the CRTC Offset register programmed below describes the
	 * banked window instead.  The value lives in the mode data, as in the
	 * original, so that it survives a display-start change and is reset
	 * only by the next mode set.
	 */
	if (vesa_painting_enabled)
	{
		IU32 want = (IU32)md->SizeOfScanline;

		switch (getBL())
		{
		case 0:                 /* set length, CX = pixels per line  */
		case 2:                 /* set length, CX = bytes per line   */
			/* 8bpp packed is the only framebuffer model we accept,
			 * so pixels and bytes are the same number. */
			want = (IU32)getCX();
			break;

		case 1:                 /* get current length                */
			break;

		case 3:                 /* get MAXIMUM length                */
			want = VesaLfbSize /
			       (IU32)(md->info.PixelHeight ? md->info.PixelHeight : 1);
			setBX((word)(want > 4096 ? 4096 : want));
			setAX(0x004F);
			return;

		default:
			setAX(0x0200);
			return;
		}

		if (!want || want * (IU32)md->info.PixelHeight > VesaLfbSize)
		{
			setAX(0x024F);  /* not possible in this configuration */
			return;
		}

		/*
		 * Store it in the mode data and let
		 * set_framebuffer_display_start() pick it up, rather than writing
		 * vesa_size_of_scanline straight: that is the one place the live
		 * geometry is refreshed, and it also re-clamps the display start
		 * against the new stride.
		 */
		md->SizeOfScanline = (word)want;
		set_framebuffer_display_start(&vesa_config, FALSE);

		setBX(md->SizeOfScanline);                      /* bytes/line  */
		setCX(md->SizeOfScanline);                      /* pixels/line */
		setDX((word)(VesaLfbSize / (IU32)md->SizeOfScanline));
		setAX(0x004F);
		return;
	}

	switch(getBL())
	{
	case 0: // set scan line length
		width = getCX();
		width >>= (plane_enabled?2:3);

set_scanlines:
		outb(EGA_CRTC_INDEX, 0x17);
		inb(EGA_CRTC_DATA, &val);
		bytes_per_pixel = (val & 8)?4:2;

		lines = width / bytes_per_pixel;
		if (lines >= 256)
		{
			setAX(0x024F);
			return;
		}
		outb(EGA_CRTC_INDEX, 0x13);
		outb(EGA_CRTC_DATA, (byte)lines);
		bytes_per_scanline = bytes_per_pixel * lines;
ret_scanlines:
		setBX(plane_enabled?bytes_per_scanline*4:bytes_per_scanline);
		setCX(bytes_per_scanline * (plane_enabled?4:8));
		setDX(0x80000 / (4 * bytes_per_scanline));
		setAX(0x004F);
		break;
	case 1: // get scan line length
		bytes_per_scanline = v7_get_bytes_per_scanline();
		goto ret_scanlines;
	case 2:
		width = getCX();
		if (plane_enabled) width >>= 2;
		goto set_scanlines;
	case 3:
		bytes_per_scanline = md->info.PixelHeight * md->info.BitsPerPixel;
		if (bytes_per_scanline < 0) bytes_per_scanline += 7;
		bytes_per_scanline = 0x80000 / ((int)bytes_per_scanline / 8);
		setBX(bytes_per_scanline<4096?bytes_per_scanline:4096);
		setAX(0x004F);
		break;
	default:
		setAX(0x0200);
		break;
	}
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_display_start()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 7

Input:
		BL     = subfunction
			00h,80h set display start
				CX = leftmost displayed pixel in scan line
				DX = first displayed scan line
			01h get display start
				Return: BH = 00h
				CX = leftmost displayed pixel in scan line
				DX = first displayed scan line
		BH     = 00h (reserved)

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_display_start()
{
	struct vesa_mode_data *md = vesa_config.mode_data;
	word bytes_per_scanline;
	byte banksel, offs_in[2];
	boolean plane_enabled;
	unsigned int offset;

	if (getBH()) return;
	if (!md || !md->v7mode)
	{
		setAX(0x014F);
		return;
	}
	bytes_per_scanline = v7_get_bytes_per_scanline();
	plane_enabled = vga_plane_enabled();

	/*
	 * In a framebuffer mode the display start is a byte offset into the
	 * aperture.  The CRTC start-address pair and the V7 bank select below
	 * do not address it at all, so move our own view instead -- this is
	 * what makes a VBE 2.0 client's page flipping actually flip.
	 */
	if (vesa_painting_enabled)
	{
		IU32 offset;

		switch (getBL())
		{
		case 0x00:
		case 0x80:              /* 0x80 = set during vertical retrace */
			if (!md->SizeOfScanline)
			{
				setAX(0x014F);
				return;
			}
			offset = (IU32)getDX() * (IU32)md->SizeOfScanline
			       + (IU32)getCX();
			if (offset + (IU32)md->SizeOfScanline
			           * (IU32)md->info.PixelHeight > VesaLfbSize)
			{
				setAX(0x014F);
				return;
			}
			vesa_display_start_offset = offset;
			set_framebuffer_display_start(&vesa_config, FALSE);
			setAX(0x004F);
			return;

		case 0x01:
			offset = vesa_display_start_offset;
			setCX((word)(md->SizeOfScanline
			             ? offset % (IU32)md->SizeOfScanline : 0));
			setDX((word)(md->SizeOfScanline
			             ? offset / (IU32)md->SizeOfScanline : 0));
			setAX(0x004F);
			return;
		}
		setAX(0x014F);
		return;
	}

	switch(getBL())
	{
	case 0x00:
	case 0x80:
		offset = (getCX() / (plane_enabled?4:8)) + (getDX() * bytes_per_scanline);
		if (offset < 0x40000 && offset + (md->info.PixelHeight * md->info.PixelWidth / (plane_enabled?4:8)) * 4)
		{
			outb(EGA_CRTC_INDEX, 0xc);
			outb(EGA_CRTC_DATA, (byte)(offset >> 16));
			outb(EGA_CRTC_INDEX, 0xd);
			outb(EGA_CRTC_DATA, (byte)(offset));
			outb(EGA_SEQ_INDEX, 0xf6);
			inb (EGA_SEQ_DATA, &banksel);
			outb(EGA_SEQ_DATA, banksel & 0xCF | (offset >> 12) & 0x30);
			setAX(0x004F);
			return;
		}
		break;
	case 0x01:
		outb(EGA_CRTC_INDEX, 0xc);
		inb (EGA_CRTC_DATA, &offs_in[1]);
		outb(EGA_CRTC_INDEX, 0xd);
		inb (EGA_CRTC_DATA, &offs_in[0]);
		outb(EGA_SEQ_INDEX, 0xf6);
		inb (EGA_SEQ_DATA, &banksel);
		offset = (word)offs_in | (((word)banksel & 0x30) << 12);
		setCX((plane_enabled?4:8) * offset - offset);
		setDX(offset / bytes_per_scanline);
		setAX(0x004F);
		return;
	}
	setAX(0x014F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_dac_palette()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 8

Input:
		BL     = subfunction
			00h set DAC palette width
				BH = desired number of bits per primary color
			01h get DAC palette width

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
				BH = current number of bits per primary (06h = standard VGA)
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_dac_palette()
{
	switch (getBL())
	{
	case 0:
		if (getBH() == 6)
		{
			setAX(0x004F);
			return;
		}
		break;
	case 1:
		setBH(6);
		setAX(0x004F);
		return;
	}
	setAX(0x014F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_palette_data()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 9

Input:
		BL     = subfunction
		    00h set (primary) palette
			01h get (primary) palette
			02h set secondary palette data
			03h get secondary palette data
			80h set palette during vertical retrace
		CX     = number of entries to change
		DX     = starting palette index
		ES:DI  = palette buffer, array of DAC entries (see #00086)


Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
			01h failed

----------------------------------------------------------------------
)*/
GLOBAL VOID
vesa_palette_data()
{
	IUH addr;
	int i, len;
	byte val;

	switch (getBL())
	{
	case 0x00:
	case 0x80:
		addr = effective_addr(getES(), getDI());
		outb(VGA_DAC_WADDR, getDL());
		for (i=0, len=getCX(); i<len; i++, addr+=4)
		{
			outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 2));
			outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 1));
			outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 0));
		}
		setAX(0x004F);
		return;
	case 0x01:
		addr = effective_addr(getES(), getDI());
		outb(VGA_DAC_RADDR, getDL());
		for (i=0, len=getCX(); i<len; i++, addr+=4)
		{
			inb(VGA_DAC_DATA, &val);
			sas_store(addr + 2, val);
			inb(VGA_DAC_DATA, &val);
			sas_store(addr + 1, val);
			inb(VGA_DAC_DATA, &val);
			sas_store(addr + 0, val);
		}
		setAX(0x004F);
		return;
	case 0x02:
	case 0x03:
		setAX(0x0200);
		return;
	}
	setAX(0x014F);
}

/*(
----------------------------------------------------------------------

Function:	
		vesa_return_prot_mode_interface()

Purpose:
		Perform the int 10 extended BIOS function 4F - Subfunction 0A

Input:
		BL     = 00h

Output:
		AL = 4Fh if function supported
		AH = status
			00h successful
				ES:DI -> protected-mode table
				CX = length of table in bytes, included protected-mode code
			01h failed

----------------------------------------------------------------------
)*/
/*(
----------------------------------------------------------------------

Function:
		Vesa_pm_bop()

Purpose:
		Service the VBE 2.0 protected-mode interface.

		Function 4F0Ah hands the client ES:DI pointing at a table in the
		video BIOS ROM holding three callable entry points, so that a
		protected-mode client can switch banks, move the display start and
		load the palette without an INT 10h and the real-mode switch it
		implies.  In v7vga.rom each of those entry points is a BOP C1
		followed by a RET -- see the three C4 C4 C1 C3 sequences at
		0x4AA8/0x4AB0/0x4AB8, inside the 60 bytes at
		VESA_BIOS_PROT_M_TBL_OFFS that vesa_return_prot_mode_interface()
		advertises.  Without this handler BIOS[0xC1] is illegal_bop, so a
		client that took us up on the offer faulted.

		The entry point is selected by AX, not AL, and the sub-functions
		are deliberately NOT the same shape as their INT 10h counterparts:
		the display start arrives as a DWORD count rather than a
		pixel/scan-line pair, and the palette comes in as 32-bit entries.

Input:
		AX = 05h  set window      (DX = window position in granularity units)
		AX = 07h  set display start (BX = 00h/80h, DX:CX = start in DWORDs)
		AX = 09h  set palette data  (ES:EDI = table, DX = start, CX = count)

Output:
		AL = 4Fh

----------------------------------------------------------------------
)*/
LOCAL VOID
vesa_pm_window_control()
{
	if (vesa_config.mode_data)
		v7_window_control();
}

LOCAL VOID
vesa_pm_display_start()
{
	word bl = getBL();

	if (!vesa_painting_enabled)
		return;

	/* Only "set" is defined here; 80h is set-during-retrace.  Note the
	 * units: the protected-mode interface counts DWORDs, where function
	 * 07h takes a pixel column and a scan line. */
	if (bl == 0x00 || bl == 0x80)
	{
		vesa_display_start_offset =
			4 * (((IU32)getDX() << 16) | (IU32)getCX());
		set_framebuffer_display_start(&vesa_config, FALSE);
	}
}

LOCAL VOID
vesa_pm_palette_data()
{
	IU32 addr = effective_addr(getES(), getEDI());
	int  i, len;

	outb(VGA_DAC_WADDR, (byte)getDX());
	for (i = 0, len = getCX(); i < len && i < 256; i++, addr += 4)
	{
		/* 32 bits per entry, stored blue-green-red-unused, exactly as
		 * the real-mode function 4F09h path above expects it. */
		outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 2));
		outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 1));
		outb(VGA_DAC_DATA, sas_hw_at_no_check(addr + 0));
	}
}

GLOBAL VOID
Vesa_pm_bop()
{
	switch (getAX())
	{
	case 0x05:				/* Set Window		*/
		vesa_pm_window_control();
		setAX(0x004F);
		break;

	case 0x07:				/* Set Display Start	*/
		vesa_pm_display_start();
		setAX(0x004F);
		break;

	case 0x09:				/* Set Primary Palette	*/
		vesa_pm_palette_data();
		setAX(0x004F);
		break;
	}
}

GLOBAL VOID
vesa_return_prot_mode_interface()
{
	if ( getBL() )
	{
		setES(0);
		setDI(0);
		setCX(0);
		setAX(0x014F);
	}
	else
	{
		setES(EGA_SEG);
		setDI(VESA_BIOS_PROT_M_TBL_OFFS);
		setCX(VESA_BIOS_PROT_M_TBL_LEN);
		setAX(0x004F);
	}
}

//
// Local VIDEO7 configuration routines
//

LOCAL boolean
v7_extension_enabled()
{
	byte enabled;

	outb(EGA_SEQ_INDEX, 6);
	inb(EGA_SEQ_DATA, &enabled);
	return enabled == 1;
}

LOCAL VOID
v7_enable_extension()
{
  outb(EGA_SEQ_INDEX, 6);
  outb(EGA_SEQ_DATA, 0xEA);
}

LOCAL boolean
v7_1mb_bank_wrap_get()
{
	byte banksel;

	outb(EGA_SEQ_INDEX, 0xf6);
	inb(EGA_SEQ_DATA, &banksel);
	return banksel & 0x40;
}

LOCAL VOID
v7_1mb_bank_wrap_set()
{
	byte banksel;

	outb(EGA_SEQ_INDEX, 0xf6);
	inb(EGA_SEQ_DATA, &banksel);
	outb(EGA_SEQ_DATA, banksel | 0x40);
}

LOCAL boolean
v7_bank_selection_get()
{
	byte banksel;

	outb(EGA_SEQ_INDEX, 0xff);
	inb(EGA_SEQ_DATA, &banksel);
	return banksel & 0x10;
}

LOCAL VOID
v7_bank_selection_set()
{
	byte banksel;

	outb(EGA_SEQ_INDEX, 0xff);
	inb(EGA_SEQ_DATA, &banksel);
	outb(EGA_SEQ_DATA, banksel | 0x10);
}

LOCAL boolean
vga_plane_enabled()
{
	byte val;

	outb(EGA_SEQ_INDEX, 0x4);
	inb(EGA_SEQ_DATA, &val);
	return val & 8;
}

LOCAL VOID
v7_window_control()
{
	byte dx = getDL(), bit17, bank;

	if (vga_plane_enabled())
	{
		outb(EGA_SEQ_INDEX, 0xf9);  // Page Select
		outb(EGA_SEQ_DATA, dx & 1);
		inb(EGA_GC_POS1, &bit17);
		outb(EGA_MISC_REG, bit17 & 0xdf | ((dx & 2) << 4));
		outb(EGA_SEQ_INDEX, 0xf6); // 1MB RAM Bank select
		inb(EGA_SEQ_DATA, &bank);
		outb(EGA_SEQ_DATA, bank & 0xF0 | dx & 0xC | (dx >> 2) & 3);
	}
	else
	{
		outb(EGA_SEQ_INDEX, 0xf6); // 1MB RAM Bank select
		inb(EGA_SEQ_DATA, &bank);
		outb(EGA_SEQ_DATA, bank & 0xF0 | dx & 3 | (dx & 3) << 2);
	}
}

LOCAL word
v7_get_bytes_per_scanline()
{
	byte val, bytes_per_pixel, lines;

	outb(EGA_CRTC_INDEX, 0x13);
	inb(EGA_CRTC_DATA, &lines);
	
	outb(EGA_CRTC_INDEX, 0x17);
	inb(EGA_CRTC_DATA, &val);
	bytes_per_pixel = (val & 8)?4:2;

	return (word)bytes_per_pixel * (word)lines;
}

#endif /* V7VGA */ 