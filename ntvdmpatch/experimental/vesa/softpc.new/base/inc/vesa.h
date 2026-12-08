/*
 * SoftPC V 4.0
 *
 * Title	: VESA definitions
 *
 * Description	: VESA BIOS module definitions
 *
 * Author	: leecher1337
 *
 * Notes	: Reverse-engineered from IRIX SoftWindows95 V4.0
 *
 */

#ifndef _VESA_H
#define _VESA_H

#include "vbe.h"

struct vesa_ctrl_config
{
	char *VbeSignature;
	word VbeVersion;
	char *OEMName;
	IU32 Capabilities;
	word OemSoftwareRev;
	char *OemVendorName;
	char *OemProductName;
	char *OemProductRev;
};

// Offsets in v7vga.rom
// TODO: put then im sas.h?
#define VESA_BIOS_OEM_NAME_OFFS		0x4999
#define VESA_BIOS_SUPP_MODES_OFFS	0x4A61
#define VESA_BIOS_BANK_SW_FUNC_OFFS	0x4A89
#define VESA_BIOS_PROT_M_TBL_OFFS	0x4A90
#define VESA_BIOS_PROT_M_TBL_LEN	60

/*
 * How many modes fit in the ROM mode list before the bank-switch function
 * that follows it: (0x4A89 - 0x4A61) / 2 - 1 = 19, one word kept for the
 * 0FFFFh terminator.  The original caps at 19 for exactly this reason.
 */
#define VESA_BIOS_SUPP_MODES_MAX	19

/*
 * struct vesa_mode_data -- one VESA mode, as the SoftPC original keeps it.
 *
 * The original's layout is
 *     { word mode; word v7mode; struct vbe_mode_info info;
 *       word <unknown>; boolean available; word SizeOfScanline;
 *       word <unknown>; }
 * Two of the trailing fields the decompilation does not explain; the two it
 * names are kept.  `framebuffer` is this port's own: whether a mode can be
 * linear-frame-buffer-backed depends on the aperture config.c managed to
 * reserve, so it cannot be a table constant.
 *
 * SizeOfScanline is the LIVE logical stride.  Function 06h writes it and
 * vesa_set_mode() resets it from info.BytesPerScanLine, which is what lets a
 * client's chosen stride survive until the next mode set.
 *
 * v7mode is the Video Seven mode that programmes this VESA mode, or 0 for a
 * standard EGA/VGA mode that ega_set_mode() handles.
 */
struct vesa_mode_data
{
	word	mode;
	word	v7mode;
	struct vbe_mode_info info;
	word	SizeOfScanline;
	boolean	available;		/* mode is implemented at all        */
	boolean	framebuffer;		/* ...and can be LFB-backed          */
};

/*
 * TYP_vesa_config -- the VESA BIOS state, the original's single vesa_config.
 *
 * supported_modes is the 0FFFFh-terminated VBE mode list handed to function
 * 00h; mode_data points at the current mode's table entry, or is NULL when
 * the current mode was not set through VBE at all.
 *
 * The original also carries a `paint` member, the host paint routine chosen
 * by host_set_vesa_mode().  Here that is paint_screen, which
 * choose_display_mode() selects, so there is nothing to duplicate.
 */
#define VESA_MAX_MODES		20

typedef struct
{
	word	supported_modes[VESA_MAX_MODES + 1];
	struct vesa_mode_data *mode_data;
	word	current_mode;
	int	mode_count;
	boolean	is_vbe2;
} TYP_vesa_config;

extern TYP_vesa_config vesa_config;

/*
 * Validate the mode table against the host and the reserved aperture, once,
 * at machine init.  The original calls this straight after video_init(); here
 * it has to follow VesaLfbReserve() because that is what it validates
 * against -- see scs_init() in nt_msscs.c.
 */
extern void vesa_init IPT0();

/*
 * VBE 2.0 linear-frame-buffer state, published for the display path.
 *
 * While an LFB mode is active the displayed pixels live in the reserved LFB
 * hole (config.h / config.c) and NOT in the CVIDC plane store: the guest
 * writes them straight into plain RAM with no trap and no VM exit, so there
 * is nothing for CVIDC to mark dirty.  vesa_update() is the update algorithm
 * for those modes, and the host paint routine sources from the LFB instead of
 * EGA_plane0123 -- see vesa_video.c and nt_vga.c.
 *
 * The names follow the SoftPC original; vesa_display_start_offset is a BYTE
 * OFFSET into the aperture whose base is VesaLfbBase (config.h), not an
 * absolute guest-physical address.
 */
extern boolean vesa_painting_enabled;
extern IU32    vesa_display_start_offset;
extern word    vesa_size_of_scanline;
extern word    vesa_pixel_width;
extern word    vesa_pixel_height;

extern IU8 *vesa_framebuffer_ptr   IPT0();  /* host ptr to displayed pixel 0 */
extern void unset_framebuffer_vesa_mode IPT0();
extern void vesa_repaint_screen    IPT0();
extern void vesa_update            IPT0();  /* update_alg for framebuffer   */
extern void vesa_notify_mode_change IPT0(); /* a mode set abandoned the fb   */
extern void Vesa_pm_bop            IPT0();  /* BOP C1: VBE2 PM interface     */

#endif /* _VESA_H */
