/*
 * nt_vddcap.h
 *
 * Host-side capture of raw low-linear-memory pointer access by badly
 * written VDDs (e.g. TameDOS) that assume NTVDM's own process address
 * space overlays the guest's DOS linear address space 1:1, instead of
 * calling the documented GetVDMAddr / SimGetVDMPointer translation APIs.
 *
 * This is the fallback for when nt_mem.c's x86_sas_init() (the vddmem0
 * "map guest linear 0 to host VA 0" trick) either isn't attempted at all
 * (HAXM/WHP builds -- MONITOR is defined, so that code doesn't exist for
 * them) or was attempted but failed (CCPU build on Windows 8+, where the
 * kernel refuses to commit memory below 0x10000).  See vdd_capture_init()
 * in nt_vddcap.c for the full design writeup.
 *
 * vddmem0's own logic is untouched by this -- when it succeeds, raw VDD
 * pointer arithmetic already works natively and this module stays fully
 * dormant.
 */

#ifndef _NT_VDDCAP_H_
#define _NT_VDDCAP_H_

/*
 * TRUE once nt_mem.c's x86_sas_init() has actually mapped the guest's low
 * 1MB + A20 wrap area at real host VA 0/1 (vddmem0).  Only nt_mem.c (in a
 * CPU_40_STYLE / CCPU build) ever sets this to TRUE; it defaults to FALSE
 * here, which is exactly the "we aren't a CCPU build" case for HAXM/WHP.
 */
extern BOOL VddZeroPageActive;

/*
 * TRUE once nt_mem.c's x86_sas_init_mirror() has mapped guest linear
 * 0x10000-0x9FFFF (conventional memory above the low 64K) at the matching
 * raw host VA, backed by the same section as Start_of_M_area's own view --
 * the fallback for when x86_sas_init() itself fails (VddZeroPageActive
 * stays FALSE) but the loader still reserved 0x10000 and up.  Mutually
 * exclusive with VddZeroPageActive in practice (if the low 64K mapped,
 * x86_sas_init() already succeeded and this is never attempted), but the
 * two are independent flags: nothing prevents both being FALSE (loader
 * reserved nothing at all -- today's fallback, nt_vddcap.c traps
 * everything), and code should check each on its own merits rather than
 * assume one implies anything about the other.
 *
 * When this is TRUE, 0x10000-0x9FFFF is real, natively-mapped memory --
 * nt_vddcap.c's capture windows must not include it (see vdd_capture_init).
 * Only nt_mem.c (CPU_40_STYLE / CCPU) sets this today; HAXM/WHP's own
 * allocation path (sim32.c's other host_sas_init) doesn't attempt the
 * mirror yet, so it stays FALSE there regardless of what the loader did.
 */
extern BOOL VddConventionalMirrorActive;

/*
 * Call once per process, after Start_of_M_area is final, from each
 * backend's sas-init routine:
 *   - base/ccpu386/ccpusas4.c   (c_sas_init, after Start_of_M_area masking)
 *   - v86/haxm/x86/sas.c        (sas_init, after the host_sas_init/malloc
 *                                 fallback)
 *   - v86/hyperv/x86/sas.c      (sas_init, same spot)
 *
 * No-op if VddZeroPageActive is already TRUE, or if called more than once.
 */
void vdd_capture_init(void);

#endif /* _NT_VDDCAP_H_ */
