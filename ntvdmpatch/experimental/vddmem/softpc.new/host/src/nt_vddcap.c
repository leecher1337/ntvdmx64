/*
 * nt_vddcap.c
 *
 * Host-side capture-and-emulate for raw low-linear-memory pointer access by
 * badly written VDDs (TameDOS et al).
 *
 * ------------------------------------------------------------------------
 * Why this exists
 * ------------------------------------------------------------------------
 * A "proper" VDD calls the documented VDD APIs (GetVDMAddr /
 * SimGetVDMPointer) to translate a guest DOS linear address into a host
 * pointer.  Some VDDs -- TameDOS among them -- skip that and just
 * dereference the DOS linear address directly as if it were a pointer into
 * NTVDM's own address space.  On the original x86 NTVDM this happened to
 * work by construction (the DOS guest ran natively in V86 mode inside the
 * NTVDM process, so guest linear 0 really was host VA 0).  nt_mem.c's
 * x86_sas_init() (vddmem0) tries to recreate that by mapping the guest's
 * low 1MB + A20 wrap at host VA 0/1 -- but that only works on Windows 7
 * and earlier (Windows 8+ refuses to commit memory below 0x10000), and it
 * is only ever attempted for CCPU builds in the first place (MONITOR
 * builds -- HAXM and WHP -- never call it).
 *
 * Note this module never touches the *guest* CPU (CCPU/HAXM/WHP), and does
 * not need any backend-specific code to work with all three. The VDD is
 * not guest code -- it's an ordinary Win32 DLL loaded into NTVDM.exe,
 * executing natively on the real host CPU. When it pokes a "DOS" linear
 * address that isn't actually backed at that host VA, that's a completely
 * ordinary Windows access violation in the host process, regardless of
 * which backend is virtualizing the DOS guest elsewhere in the same
 * process. So instead of trying to keep recreating "guest linear == host
 * VA" (dead on Windows 8+, and never even attempted for HAXM/WHP), this
 * module:
 *
 *   1. Deliberately keeps the relevant low-linear-address windows
 *      unmapped in the host process (VirtualAlloc(..., MEM_RESERVE, ...) --
 *      below 0x1000 this is already guaranteed by the OS, so nothing is
 *      needed there).
 *   2. Installs a Vectored Exception Handler that catches the resulting
 *      access violation, decodes the *faulting VDD instruction* (not
 *      guest code!) with the existing softpc x86 decoder (decode(), see
 *      base/dasm386/decode.c -- the same one v86/hyperv/x86/monitor.c
 *      uses to replay trapped A0000 VGA accesses in
 *      hyperv_emulate_vram_access(), which this module's instruction
 *      dispatch deliberately mirrors), and
 *   3. Replays the single memory operand through sas_PR8/16/32 and
 *      sas_PW8/16/32 -- the same SAS accessors CCPU/HAXM/WHP's own guest-
 *      side code uses for guest memory, not a raw Start_of_M_area+addr
 *      poke (that would silently miss the CVIDC dispatch for the video
 *      region -- see vddcap_read/vddcap_write) -- then resumes execution.
 *
 * Because the fault is a genuine hardware access violation, the CPU has
 * already told us exactly which byte the VDD touched
 * (ExceptionRecord->ExceptionInformation[1]); we don't need to recompute
 * an effective address from ModRM/SIB ourselves for the single-operand
 * case. For REP-prefixed string forms (STOS/MOVS/LODS), (E)CX/(E)SI/(E)DI
 * in the CONTEXT already reflect the correct *remaining* work (x86 string
 * instructions are architecturally restartable -- any elements before the
 * faulting one have already been applied to the registers by real
 * hardware), so we replay the whole remaining run in one VEH call instead
 * of retrying element-by-element.
 *
 * Only the instruction forms below are modeled. Anything else is left
 * alone (EXCEPTION_CONTINUE_SEARCH -- a real bug still crashes normally
 * instead of being silently papered over). VDDCAP_TRACE logs each
 * distinct unhandled opcode once, exactly like monitor.c's
 * WHP_VRAM_TRACE, so real-world VDD behaviour can grow the switch here as
 * it's discovered.
 */

#include <nt.h>
#include <ntrtl.h>
#include <nturtl.h>
#include <windows.h>

#include "insignia.h"
#include "host_def.h"
#include "xt.h"
#define DASM_INTERNAL
#include "dasm.h"
#include "d_oper.h"
#include "d_inst.h"
#include "sas.h"       /* sas_PR8/16/32, sas_PW8/16/32, Start_of_M_area --
                        * see vddcap_read/vddcap_write below for why these,
                        * not a raw Start_of_M_area+addr poke, are needed. */

#include "nt_vddcap.h"

#ifdef CCPU
/* Read-only access to the guest's own simulated CPU state (GET_EIP() etc,
 * same macros nt_cpu.c already uses from host/src for WinDbg register
 * display) so vddcap_log_access() can record what the guest CS:EIP:SS:ESP
 * actually are at the moment a VDD's native touch faults -- diagnostic only,
 * no guest state is mutated from here. */
#include "../../base/ccpu386/c_reg.h"
#endif

GLOBAL BOOL VddZeroPageActive = FALSE;
GLOBAL BOOL VddConventionalMirrorActive = FALSE;

/* ------------------------------------------------------------------ */
/* Windows of guest-linear address space a VDD might poke directly.   */
/* Mirrors nt_mem.c's x86_sas_init() Areas[] table (conventional / HMA */
/* + video + UMB / A20 wrap).  Below 0x1000 needs no reservation of    */
/* its own: Windows 8+ already refuses to ever map that range.        */
/*                                                                     */
/* Index VDDCAP_CONVENTIONAL_WINDOW (0x10000..0x9FFFF, the mirror's own    */
/* range) is special: when VddConventionalMirrorActive is TRUE,            */
/* nt_mem.c's x86_sas_init_mirror has made THIS range real, natively-      */
/* mapped memory at these exact raw addresses, so it must NOT be reserved  */
/* or trapped here -- doing so would fight the mirror it depends on.       */
/* Checked explicitly wherever this table is walked, rather than by        */
/* mutating a static table.                                                */
/*                                                                          */
/* The 0x1000..0xFFFF sliver is a SEPARATE, always-trapped window: it is   */
/* below the mirror's own floor (x86_sas_init_mirror only ever maps        */
/* 0x10000 and up -- Windows 8+ still won't commit anything below that     */
/* boundary even via the mirror's section trick) and is NEVER real memory, */
/* mirror active or not.  It used to be folded into the same window as     */
/* 0x10000..0x9FFFF and got skipped along with it once the mirror came up,*/
/* which silently stopped trapping this sliver -- any VDD touch here then */
/* escaped straight to an unhandled AV instead of being emulated.          */
/* ------------------------------------------------------------------ */
typedef struct { DWORD Start, End; } VDDCAP_WINDOW;

static const VDDCAP_WINDOW VddCapWindows[] =
{
    { 0x00001000, 0x0000FFFF },   /* conventional memory, low sliver: always trapped, */
                                   /* mirror never covers this (see above)             */
    { 0x00010000, 0x0009FFFF },   /* conventional memory, 64K..640K: mirror's own range */
    { 0x000A0000, 0x000FFFFF },   /* HMA: video / UMB / BIOS ROM area  */
    { 0x00100000, 0x0010FFFF },   /* A20 wrap                          */
};
#define NUM_VDDCAP_WINDOWS (sizeof(VddCapWindows) / sizeof(VddCapWindows[0]))
#define VDDCAP_CONVENTIONAL_WINDOW 1

static BOOL vddcap_in_range(ULONG_PTR va)
{
    unsigned i;

    if (va < 0x1000)
        return TRUE;

    for (i = 0; i < NUM_VDDCAP_WINDOWS; i++) {
        if (i == VDDCAP_CONVENTIONAL_WINDOW && VddConventionalMirrorActive)
            continue;
        if (va >= VddCapWindows[i].Start && va <= VddCapWindows[i].End)
            return TRUE;
    }

    return FALSE;
}

/* Is `va` within the guest's own linear address space at all
 * (conventional + HMA + extended + XMS, the full Length_of_M_area) --
 * as opposed to the VDD's own host-side buffer?  Deliberately broader
 * than vddcap_in_range(), which only covers the narrow low-memory windows
 * we leave unmapped so a raw touch faults there in the first place.
 *
 * This exists for MOVS/CMPS: the instruction that got us into the VEH
 * already told us (via the faulting address) that ONE side is guest
 * memory a VDD is touching raw.  The OTHER side might be the VDD's own
 * ordinary buffer (correct to dereference directly) -- but it might
 * instead be a second guest-linear address the same badly-written copy
 * touches, reaching into extended memory or XMS well outside our narrow
 * trap windows (which only cover the low 1MB+wrap and exist to catch the
 * *first* touch, not to describe the whole guest address space).
 * vddcap_in_range() would misclassify that second address as "not guest
 * memory, safe to deref raw" -- and dereferencing a guest-linear-shaped
 * value as a literal host pointer touches whatever real host memory
 * happens to sit at that same-looking address, silently corrupting
 * NTVDM's own state instead of guest memory. Length_of_M_area (sas.h) is
 * the actual size of the guest's address space, and sas_PR8/sas_PW8
 * (used via vddcap_read/vddcap_write below) already correctly dispatch
 * for ANY address within it, not just our narrow windows -- so checking
 * against the real boundary, not just where we chose to trap, is both
 * necessary and sufficient here. */
static BOOL vddcap_is_guest_addr(DWORD va)
{
    return va < (DWORD)Length_of_M_area;
}

/* ------------------------------------------------------------------ */
/* Backing store: sas_PR8/16/32 + sas_PW8/16/32, NOT a raw             */
/* Start_of_M_area+linear poke.  For SAS_RAM those accessors ARE just  */
/* that poke internally, so plain conventional-memory reads/writes     */
/* behave identically either way -- but for SAS_VIDEO (B8000 text mode */
/* included: it's inside our HMA capture window) sas_PW8 additionally  */
/* dispatches through the CVIDC write pointer that pushes the change   */
/* to the actual displayed console, exactly like a guest MMIO write    */
/* does.  A raw pointer write updates the shadow buffer CCPU/HAXM/WHP  */
/* read but never tells CVIDC anything changed -- for HAXM's           */
/* compare-scan resync that's only a delay (it eventually notices),    */
/* but for WHP's dirty-page-bitmap resync it can be silent forever:    */
/* dirty bits are set by the GUEST walking the EPT/SLAT, and a VDD's   */
/* write here is host-mode code touching the backing page directly,   */
/* which never walks the SLAT at all.  A VDD that draws a banner into  */
/* video memory by raw pointer (the same bad habit that gets it        */
/* trapped here in the first place) would appear to do nothing.        */
/* ------------------------------------------------------------------ */
static DWORD vddcap_read(DWORD linear, int sz)
{
    switch (sz) {
    case 1:  return (DWORD)sas_PR8((PHY_ADDR)linear);
    case 2:  return (DWORD)sas_PR16((PHY_ADDR)linear);
    default: return (DWORD)sas_PR32((PHY_ADDR)linear);
    }
}

static void vddcap_write(DWORD linear, int sz, DWORD v)
{
    switch (sz) {
    case 1:  sas_PW8((PHY_ADDR)linear, (IU8)v);   break;
    case 2:  sas_PW16((PHY_ADDR)linear, (IU16)v); break;
    default: sas_PW32((PHY_ADDR)linear, (IU32)v); break;
    }
    /* No-op on CCPU (a pure interpreter, nothing to invalidate); on
     * HAXM/WHP this clears any cached/compiled representation of guest
     * code at this address -- correct and free to call unconditionally
     * here, matching emm_mngr.c's LIM_b_write/LIM_w_write/LIM_str_write,
     * which already do the same after every host-side write to guest
     * memory for exactly this reason. */
    sas_overwrite_memory((sys_addr)linear, (int)sz);
}

/* Read either side of a two-address string op (CMPS): the trapped side
 * goes through Start_of_M_area, the other is the VDD's own ordinarily-
 * mapped buffer and can be dereferenced directly. */
static DWORD vddcap_read_either(DWORD linear, int sz, BOOL trapped)
{
    if (trapped)
        return vddcap_read(linear, sz);
    switch (sz) {
    case 1:  return (DWORD)*(BYTE *)(ULONG_PTR)linear;
    case 2:  return (DWORD)*(WORD *)(ULONG_PTR)linear;
    default: return *(DWORD *)(ULONG_PTR)linear;
    }
}

/* ------------------------------------------------------------------ */
/* Host GPR access on the faulting thread's CONTEXT.  VDDs are plain   */
/* flat 32-bit Win32 code, so unlike the guest-side vram_reg_get/set   */
/* in monitor.c there is no segment base to add -- ESI/EDI/etc. are    */
/* already the linear addresses.                                      */
/* ------------------------------------------------------------------ */
static DWORD *host_reg_ptr(CONTEXT *c, unsigned n)
{
    switch (n & 7) {
    case 0:  return &c->Eax;
    case 1:  return &c->Ecx;
    case 2:  return &c->Edx;
    case 3:  return &c->Ebx;
    case 4:  return &c->Esp;
    case 5:  return &c->Ebp;
    case 6:  return &c->Esi;
    default: return &c->Edi;
    }
}

static DWORD host_reg_get(CONTEXT *c, int sz, unsigned n)
{
    if (sz == 1) {
        DWORD full = *host_reg_ptr(c, n & 3);
        return (n & 4) ? ((full >> 8) & 0xFF) : (full & 0xFF);
    }
    if (sz == 2)
        return *host_reg_ptr(c, n) & 0xFFFF;
    return *host_reg_ptr(c, n);
}

static void host_reg_set(CONTEXT *c, int sz, unsigned n, DWORD v)
{
    DWORD *p = host_reg_ptr(c, (sz == 1) ? (n & 3) : n);

    if (sz == 1) {
        if (n & 4) *p = (*p & ~0xFF00u) | ((v & 0xFFu) << 8);
        else       *p = (*p & ~0xFFu)   | (v & 0xFFu);
    } else if (sz == 2) {
        *p = (*p & ~0xFFFFu) | (v & 0xFFFFu);
    } else {
        *p = v;
    }
}

static IS32 vddcap_read_byte(LIN_ADDR a)
{
    /* Instruction fetch of the VDD's own code -- ordinary, already-mapped
     * process memory, no translation needed. */
    return (IS32)(UTINY)(*(volatile UCHAR *)(ULONG_PTR)a);
}

#define VDDCAP_ARG_IS_MEM(at) ((at) >= A_M  && (at) <= A_Mw)
#define VDDCAP_ARG_IS_REG(at) ((at) >= A_Rb && (at) <= A_Rd)

#ifndef VDDCAP_TRACE
#define VDDCAP_TRACE 0
#endif

#if VDDCAP_TRACE
static void vddcap_log_unhandled(const DECODED_INST *d, DWORD fault_va)
{
    static USHORT seen[64];
    static int    nseen = 0;
    char   b[160];
    int    i;

    for (i = 0; i < nseen; i++)
        if (seen[i] == d->inst_id) return;
    if (nseen < 64) seen[nseen++] = d->inst_id;

    /* wsprintfA, not sprintf/CRT: host/src's LIBRARY target doesn't pull in
     * the CRT stdio import (_sprintf@20 unresolved at link) the way an EXE
     * target would; wsprintfA comes from user32, already linked into
     * ntvdm.exe.  No trailing "\n" -- OutputDebugString doesn't need one,
     * and wsprintf doesn't return a usable length to size one dynamically. */
    wsprintfA(b, "VDDCAP-UNHANDLED id=%u instlen=%u va=%08X",
              (unsigned)d->inst_id, (unsigned)d->inst_sz, (unsigned)fault_va);
    OutputDebugStringA(b);
}
#endif

/* ---- ALU (binary read/modify) support for memory operands --------------
 * Ported from hyperv_emulate_vram_access()'s alu_op_of/alu_compute in
 * v86/hyperv/x86/monitor.c (same flag semantics, same instruction-id
 * mapping) -- the only change is writing to ctx->EFlags instead of the
 * guest's state._eflags.  TameVdd's install-time probes hit this path,
 * e.g. `cmp dword ptr [addr], -1` checking a sentinel/terminator value --
 * CMP still needs correct ZF/CF/SF/OF/PF for the conditional jump right
 * after it, even though it writes no memory. */
enum { ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR,
       ALU_CMP, ALU_TEST };

static int alu_op_of(USHORT id, int *sz, int *writes)
{
    *writes = 1;
    switch (id) {
    case I_ADD8: *sz=1; return ALU_ADD;  case I_ADD16:*sz=2; return ALU_ADD;  case I_ADD32:*sz=4; return ALU_ADD;
    case I_OR8:  *sz=1; return ALU_OR;   case I_OR16: *sz=2; return ALU_OR;   case I_OR32: *sz=4; return ALU_OR;
    case I_ADC8: *sz=1; return ALU_ADC;  case I_ADC16:*sz=2; return ALU_ADC;  case I_ADC32:*sz=4; return ALU_ADC;
    case I_SBB8: *sz=1; return ALU_SBB;  case I_SBB16:*sz=2; return ALU_SBB;  case I_SBB32:*sz=4; return ALU_SBB;
    case I_AND8: *sz=1; return ALU_AND;  case I_AND16:*sz=2; return ALU_AND;  case I_AND32:*sz=4; return ALU_AND;
    case I_SUB8: *sz=1; return ALU_SUB;  case I_SUB16:*sz=2; return ALU_SUB;  case I_SUB32:*sz=4; return ALU_SUB;
    case I_XOR8: *sz=1; return ALU_XOR;  case I_XOR16:*sz=2; return ALU_XOR;  case I_XOR32:*sz=4; return ALU_XOR;
    case I_CMP8: *sz=1; *writes=0; return ALU_CMP;  case I_CMP16:*sz=2; *writes=0; return ALU_CMP;  case I_CMP32:*sz=4; *writes=0; return ALU_CMP;
    case I_TEST8:*sz=1; *writes=0; return ALU_TEST; case I_TEST16:*sz=2;*writes=0; return ALU_TEST; case I_TEST32:*sz=4;*writes=0; return ALU_TEST;
    default: return -1;
    }
}

static int byte_parity(DWORD v)   /* 1 if low byte has even number of set bits */
{
    v &= 0xFF; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return !(v & 1);
}

/* Compute `a OP b` at width sz, updating *ef (the EFLAGS image). */
static DWORD alu_compute(int op, DWORD a, DWORD b, int sz, DWORD *ef)
{
    DWORD  mask = (sz==1)?0xFFu : (sz==2)?0xFFFFu : 0xFFFFFFFFu;
    DWORD  sign = (sz==1)?0x80u : (sz==2)?0x8000u : 0x80000000u;
    DWORD  cin  = (*ef & 0x1u);
    UINT64 wide;
    DWORD  res = 0;
    int    cf = 0, of = 0, af = 0;

    a &= mask; b &= mask;
    switch (op) {
    case ALU_ADD:           wide = (UINT64)a + b;       res = (DWORD)wide & mask; cf = (wide > mask); af = ((a^b^res)&0x10)!=0; of = ((~(a^b))&(a^res)&sign)!=0; break;
    case ALU_ADC:           wide = (UINT64)a + b + cin; res = (DWORD)wide & mask; cf = (wide > mask); af = ((a^b^res)&0x10)!=0; of = ((~(a^b))&(a^res)&sign)!=0; break;
    case ALU_SUB: case ALU_CMP: wide = (UINT64)a - b;  res = (DWORD)wide & mask; cf = (a < b);        af = ((a^b^res)&0x10)!=0; of = (((a^b))&(a^res)&sign)!=0; break;
    case ALU_SBB:           wide = (UINT64)a - b - cin; res = (DWORD)wide & mask; cf = ((UINT64)a < (UINT64)b + cin); af = ((a^b^res)&0x10)!=0; of = (((a^b))&(a^res)&sign)!=0; break;
    case ALU_AND: case ALU_TEST: res = (a & b) & mask; break;
    case ALU_OR:            res = (a | b) & mask;       break;
    case ALU_XOR:           res = (a ^ b) & mask;       break;
    }
    /* SF/ZF/PF from result; CF/OF/AF as computed (0 for logic ops). */
    *ef &= ~(0x1u|0x4u|0x10u|0x40u|0x80u|0x800u);
    if (cf)            *ef |= 0x1u;
    if (af)            *ef |= 0x10u;
    if (of)            *ef |= 0x800u;
    if (res == 0)      *ef |= 0x40u;
    if (res & sign)    *ef |= 0x80u;
    if (byte_parity(res)) *ef |= 0x4u;
    return res;
}

/*
 * Emulate one faulting instruction.  Returns TRUE if fully handled
 * (CONTEXT GPRs updated as needed; caller advances Eip by d->inst_sz).
 */
static BOOL vdd_emulate_one(const DECODED_INST *d, CONTEXT *ctx, DWORD fault_va)
{
    switch (d->inst_id) {

    /* ---- plain MOV: one operand is the trapped memory, the other is a
     * register or immediate ---- */
    case I_MOV8: case I_MOV16: case I_MOV32: {
        const DECODED_ARG *a0 = &d->args[0];   /* destination (Intel order) */
        const DECODED_ARG *a1 = &d->args[1];   /* source                    */
        int sz = (d->inst_id == I_MOV8) ? 1 : (d->inst_id == I_MOV16 ? 2 : 4);

        if (VDDCAP_ARG_IS_MEM(a0->arg_type) && !VDDCAP_ARG_IS_MEM(a1->arg_type)) {
            DWORD val;
            if (a1->arg_type == A_I)
                val = (DWORD)DCD_IMMED1(a1);
            else if (VDDCAP_ARG_IS_REG(a1->arg_type))
                val = host_reg_get(ctx, sz, (unsigned)DCD_IDENTIFIER(a1));
            else
                return FALSE;      /* odd source (e.g. Sreg) -- don't guess */
            vddcap_write(fault_va, sz, val);
            return TRUE;
        }
        if (VDDCAP_ARG_IS_MEM(a1->arg_type) && VDDCAP_ARG_IS_REG(a0->arg_type)) {
            host_reg_set(ctx, sz, (unsigned)DCD_IDENTIFIER(a0),
                         vddcap_read(fault_va, sz));
            return TRUE;
        }
        return FALSE;
    }

    /* ---- MOVZX/MOVSX reg16/32, r/m8/16: dest is always a register, source
     * is the trapped memory.  The Ix suffix is the SOURCE width (8/16),
     * not the destination -- destination width comes from a0's own
     * arg_type (A_Rw vs A_Rd). ---- */
    case I_MOVZX8: case I_MOVZX16:
    case I_MOVSX8: case I_MOVSX16: {
        const DECODED_ARG *a0 = &d->args[0];   /* dest reg (r16 or r32) */
        const DECODED_ARG *a1 = &d->args[1];   /* source r/m8 or r/m16  */
        int   src_sz = (d->inst_id == I_MOVZX8 || d->inst_id == I_MOVSX8) ? 1 : 2;
        int   dst_sz = (a0->arg_type == A_Rd) ? 4 : 2;
        BOOL  sx     = (d->inst_id == I_MOVSX8 || d->inst_id == I_MOVSX16);
        DWORD val;

        if (!VDDCAP_ARG_IS_MEM(a1->arg_type) || !VDDCAP_ARG_IS_REG(a0->arg_type))
            return FALSE;

        val = vddcap_read(fault_va, src_sz);
        if (sx)
            val = (src_sz == 1) ? (DWORD)(IS32)(signed char)val
                                 : (DWORD)(IS32)(short)val;

        host_reg_set(ctx, dst_sz, (unsigned)DCD_IDENTIFIER(a0), val);
        return TRUE;
    }

    /* ---- unary RMW on memory: INC/DEC/NOT/NEG.  NOT touches no flags at
     * all; INC/DEC leave CF alone (the classic x86 quirk) -- everything
     * else (OF/SF/ZF/AF/PF) comes from alu_compute as if it were ADD/SUB
     * by 1. ---- */
    case I_INC8: case I_INC16: case I_INC32:
    case I_DEC8: case I_DEC16: case I_DEC32:
    case I_NOT8: case I_NOT16: case I_NOT32:
    case I_NEG8: case I_NEG16: case I_NEG32: {
        const DECODED_ARG *a0 = &d->args[0];
        int sz = (d->inst_id==I_INC8 || d->inst_id==I_DEC8 || d->inst_id==I_NOT8 || d->inst_id==I_NEG8) ? 1
               : (d->inst_id==I_INC16||d->inst_id==I_DEC16||d->inst_id==I_NOT16||d->inst_id==I_NEG16) ? 2 : 4;
        DWORD mask = (sz==1) ? 0xFFu : (sz==2) ? 0xFFFFu : 0xFFFFFFFFu;
        DWORD a, res, ef;

        if (!VDDCAP_ARG_IS_MEM(a0->arg_type))
            return FALSE;

        a  = vddcap_read(fault_va, sz);
        ef = ctx->EFlags;

        if (d->inst_id==I_NOT8 || d->inst_id==I_NOT16 || d->inst_id==I_NOT32) {
            res = (~a) & mask;                         /* NOT: flags untouched */
        } else if (d->inst_id==I_NEG8 || d->inst_id==I_NEG16 || d->inst_id==I_NEG32) {
            res = alu_compute(ALU_SUB, 0, a, sz, &ef);
            ctx->EFlags = ef;
        } else {
            DWORD saved_cf = ef & 0x1u;
            BOOL  is_inc = (d->inst_id==I_INC8 || d->inst_id==I_INC16 || d->inst_id==I_INC32);
            res = alu_compute(is_inc ? ALU_ADD : ALU_SUB, a, 1, sz, &ef);
            ctx->EFlags = (ef & ~0x1u) | saved_cf;     /* CF preserved */
        }
        vddcap_write(fault_va, sz, res);
        return TRUE;
    }

    /* ---- PUSH/POP m16/m32.  The stack side is the VDD's own (ordinarily
     * mapped) thread stack, never the trapped range -- dereferenced
     * directly, same reasoning as the non-trapped side of MOVS. ---- */
    case I_PUSH16: case I_PUSH32: {
        const DECODED_ARG *a0 = &d->args[0];
        int   sz = (d->inst_id == I_PUSH16) ? 2 : 4;
        DWORD val;

        if (!VDDCAP_ARG_IS_MEM(a0->arg_type))
            return FALSE;
        val = vddcap_read(fault_va, sz);
        ctx->Esp -= sz;
        if (sz == 2) *(WORD  *)(ULONG_PTR)ctx->Esp = (WORD)val;
        else         *(DWORD *)(ULONG_PTR)ctx->Esp = val;
        return TRUE;
    }
    case I_POP16: case I_POP32: {
        const DECODED_ARG *a0 = &d->args[0];
        int   sz = (d->inst_id == I_POP16) ? 2 : 4;
        DWORD val;

        if (!VDDCAP_ARG_IS_MEM(a0->arg_type))
            return FALSE;
        val = (sz == 2) ? *(WORD *)(ULONG_PTR)ctx->Esp : *(DWORD *)(ULONG_PTR)ctx->Esp;
        vddcap_write(fault_va, sz, val);
        ctx->Esp += sz;
        return TRUE;
    }

    /* ---- BT/BTS/BTR/BTC mem, imm8.  CF <- bit's prior value.  Deliberately
     * NOT handling the reg-index form (BT mem,reg): real hardware folds the
     * bit index into the effective address (base + index/bitwidth), and
     * fault_va already reflects that adjustment for the memory operand the
     * CPU actually touched, but a register index also needs its own
     * (index mod bitwidth) applied on top -- getting that wrong silently
     * would flip the wrong bit, which is worse than declining.  Immediate-
     * index form has no such ambiguity: bitno is just imm mod bitwidth
     * against the byte(s) at fault_va. ---- */
    case I_BT16:  case I_BT32:
    case I_BTS16: case I_BTS32:
    case I_BTR16: case I_BTR32:
    case I_BTC16: case I_BTC32: {
        const DECODED_ARG *a0 = &d->args[0];   /* memory */
        const DECODED_ARG *a1 = &d->args[1];   /* imm8 bit index only */
        int      sz = (d->inst_id==I_BT16||d->inst_id==I_BTS16||d->inst_id==I_BTR16||d->inst_id==I_BTC16) ? 2 : 4;
        unsigned bitno;
        DWORD    val, bit, maskbit, newval;

        if (!VDDCAP_ARG_IS_MEM(a0->arg_type) || a1->arg_type != A_I)
            return FALSE;

        bitno   = (unsigned)DCD_IMMED1(a1) & (unsigned)(sz * 8 - 1);
        val     = vddcap_read(fault_va, sz);
        bit     = (val >> bitno) & 1u;
        maskbit = 1u << bitno;

        switch (d->inst_id) {
        case I_BTS16: case I_BTS32: newval = val | maskbit;  break;
        case I_BTR16: case I_BTR32: newval = val & ~maskbit; break;
        case I_BTC16: case I_BTC32: newval = val ^ maskbit;  break;
        default:                    newval = val;            break; /* BT: read-only */
        }
        if (newval != val)
            vddcap_write(fault_va, sz, newval);

        ctx->EFlags = (ctx->EFlags & ~0x1u) | bit;
        return TRUE;
    }

    /* ---- STOS [ES:EDI] <- AL/AX/EAX, (E)CX times if REP-prefixed ---- */
    case I_STOSB: case I_STOSW: case I_STOSD:
    case I_R_STOSB: case I_R_STOSW: case I_R_STOSD: {
        BOOL  rep  = (d->inst_id == I_R_STOSB || d->inst_id == I_R_STOSW ||
                      d->inst_id == I_R_STOSD);
        int   sz   = (d->inst_id == I_STOSB || d->inst_id == I_R_STOSB) ? 1
                    : (d->inst_id == I_STOSW || d->inst_id == I_R_STOSW) ? 2 : 4;
        int   step = (ctx->EFlags & 0x400) ? -sz : sz;
        DWORD edi  = ctx->Edi;
        DWORD data = host_reg_get(ctx, sz, 0);         /* AL/AX/EAX */
        DWORD cnt  = rep ? ctx->Ecx : 1;

        while (cnt-- && vddcap_in_range(edi)) {
            vddcap_write(edi, sz, data);
            edi += step;
        }
        ctx->Edi = edi;
        if (rep) ctx->Ecx = cnt + 1;   /* 0 unless we bailed out early */
        return TRUE;
    }

    /* ---- MOVS [ES:EDI] <- [DS:ESI], (E)CX times if REP-prefixed ---- */
    case I_MOVSB: case I_MOVSW: case I_MOVSD:
    case I_R_MOVSB: case I_R_MOVSW: case I_R_MOVSD: {
        BOOL  rep  = (d->inst_id == I_R_MOVSB || d->inst_id == I_R_MOVSW ||
                      d->inst_id == I_R_MOVSD);
        int   sz   = (d->inst_id == I_MOVSB || d->inst_id == I_R_MOVSB) ? 1
                    : (d->inst_id == I_MOVSW || d->inst_id == I_R_MOVSW) ? 2 : 4;
        int   step = (ctx->EFlags & 0x400) ? -sz : sz;
        DWORD esi  = ctx->Esi;
        DWORD edi  = ctx->Edi;
        DWORD cnt  = rep ? ctx->Ecx : 1;
        BOOL  src_trapped = vddcap_is_guest_addr(esi);
        BOOL  dst_trapped = vddcap_is_guest_addr(edi);

        /* Only one side is expected to be actual guest memory a VDD is
         * touching raw; the other is the VDD's own (ordinarily mapped)
         * buffer and can be read/written directly.  Classified against
         * the guest's whole address space, NOT just the narrow windows
         * that trigger the fault -- see vddcap_is_guest_addr(). */
        while (cnt--) {
            DWORD v = src_trapped ? vddcap_read(esi, sz)
                                   : (sz == 1 ? *(BYTE *)(ULONG_PTR)esi
                                      : sz == 2 ? *(WORD *)(ULONG_PTR)esi
                                                : *(DWORD *)(ULONG_PTR)esi);
            if (dst_trapped)
                vddcap_write(edi, sz, v);
            else if (sz == 1) *(BYTE *)(ULONG_PTR)edi = (BYTE)v;
            else if (sz == 2) *(WORD *)(ULONG_PTR)edi = (WORD)v;
            else              *(DWORD *)(ULONG_PTR)edi = v;

            esi += step; edi += step;
            if (src_trapped && !vddcap_is_guest_addr(esi)) break;
            if (dst_trapped && !vddcap_is_guest_addr(edi)) break;
        }
        ctx->Esi = esi; ctx->Edi = edi;
        if (rep) ctx->Ecx = cnt + 1;
        return TRUE;
    }

    /* ---- LODS AL/AX/EAX <- [DS:ESI] ---- */
    case I_LODSB: case I_LODSW: case I_LODSD:
    case I_R_LODSB: case I_R_LODSW: case I_R_LODSD: {
        BOOL  rep  = (d->inst_id == I_R_LODSB || d->inst_id == I_R_LODSW ||
                      d->inst_id == I_R_LODSD);
        int   sz   = (d->inst_id == I_LODSB || d->inst_id == I_R_LODSB) ? 1
                    : (d->inst_id == I_LODSW || d->inst_id == I_R_LODSW) ? 2 : 4;
        int   step = (ctx->EFlags & 0x400) ? -sz : sz;
        DWORD esi  = ctx->Esi;
        DWORD cnt  = rep ? ctx->Ecx : 1;
        DWORD v    = 0;

        while (cnt-- && vddcap_in_range(esi)) {
            v = vddcap_read(esi, sz);
            esi += step;
        }
        host_reg_set(ctx, sz, 0, v);
        ctx->Esi = esi;
        if (rep) ctx->Ecx = cnt + 1;
        return TRUE;
    }

    /* ---- SCAS AL/AX/EAX vs [ES:EDI], flags only (CMP semantics: acc -
     * mem).  REPE stops on first mismatch (ZF=0), REPNE stops on first
     * match (ZF=1) -- exactly the "scan for/until a sentinel byte" shape
     * a hand-written VDD memory probe would use. ---- */
    case I_SCASB: case I_SCASW: case I_SCASD:
    case I_RE_SCASB:  case I_RE_SCASW:  case I_RE_SCASD:
    case I_RNE_SCASB: case I_RNE_SCASW: case I_RNE_SCASD: {
        BOOL  repe  = (d->inst_id==I_RE_SCASB  || d->inst_id==I_RE_SCASW  || d->inst_id==I_RE_SCASD);
        BOOL  repne = (d->inst_id==I_RNE_SCASB || d->inst_id==I_RNE_SCASW || d->inst_id==I_RNE_SCASD);
        BOOL  rep   = repe || repne;
        int   sz    = (d->inst_id==I_SCASB || d->inst_id==I_RE_SCASB || d->inst_id==I_RNE_SCASB) ? 1
                    : (d->inst_id==I_SCASW || d->inst_id==I_RE_SCASW || d->inst_id==I_RNE_SCASW) ? 2 : 4;
        int   step  = (ctx->EFlags & 0x400) ? -sz : sz;
        DWORD edi   = ctx->Edi;
        DWORD acc   = host_reg_get(ctx, sz, 0);
        DWORD cnt   = rep ? ctx->Ecx : 1;
        DWORD ef    = ctx->EFlags;

        while (cnt && vddcap_in_range(edi)) {
            DWORD m = vddcap_read(edi, sz);
            cnt--;
            (void)alu_compute(ALU_CMP, acc, m, sz, &ef);
            edi += step;

            if (!rep) break;
            {
                BOOL zf = (ef & 0x40u) != 0;
                if (repe  && !zf) break;
                if (repne &&  zf) break;
            }
        }
        ctx->EFlags = ef;
        ctx->Edi = edi;
        if (rep) ctx->Ecx = cnt;
        return TRUE;
    }

    /* ---- CMPS [DS:ESI] vs [ES:EDI], flags only (CMP semantics: src -
     * dst).  Same REPE/REPNE early-exit as SCAS; same dual-side
     * trapped/untrapped handling as MOVS. ---- */
    case I_CMPSB: case I_CMPSW: case I_CMPSD:
    case I_RE_CMPSB:  case I_RE_CMPSW:  case I_RE_CMPSD:
    case I_RNE_CMPSB: case I_RNE_CMPSW: case I_RNE_CMPSD: {
        BOOL  repe  = (d->inst_id==I_RE_CMPSB  || d->inst_id==I_RE_CMPSW  || d->inst_id==I_RE_CMPSD);
        BOOL  repne = (d->inst_id==I_RNE_CMPSB || d->inst_id==I_RNE_CMPSW || d->inst_id==I_RNE_CMPSD);
        BOOL  rep   = repe || repne;
        int   sz    = (d->inst_id==I_CMPSB || d->inst_id==I_RE_CMPSB || d->inst_id==I_RNE_CMPSB) ? 1
                    : (d->inst_id==I_CMPSW || d->inst_id==I_RE_CMPSW || d->inst_id==I_RNE_CMPSW) ? 2 : 4;
        int   step  = (ctx->EFlags & 0x400) ? -sz : sz;
        DWORD esi   = ctx->Esi;
        DWORD edi   = ctx->Edi;
        DWORD cnt   = rep ? ctx->Ecx : 1;
        DWORD ef    = ctx->EFlags;
        BOOL  src_trapped = vddcap_is_guest_addr(esi);
        BOOL  dst_trapped = vddcap_is_guest_addr(edi);

        while (cnt) {
            DWORD v0 = vddcap_read_either(esi, sz, src_trapped);
            DWORD v1 = vddcap_read_either(edi, sz, dst_trapped);
            cnt--;
            (void)alu_compute(ALU_CMP, v0, v1, sz, &ef);
            esi += step; edi += step;

            if (src_trapped && !vddcap_is_guest_addr(esi)) break;
            if (dst_trapped && !vddcap_is_guest_addr(edi)) break;
            if (!rep) break;
            {
                BOOL zf = (ef & 0x40u) != 0;
                if (repe  && !zf) break;
                if (repne &&  zf) break;
            }
        }
        ctx->EFlags = ef;
        ctx->Esi = esi; ctx->Edi = edi;
        if (rep) ctx->Ecx = cnt;
        return TRUE;
    }

    default: {
        /* ---- binary ALU with one memory operand (AND/OR/XOR/ADD/CMP/...) ---- */
        int sz, writes, op = alu_op_of(d->inst_id, &sz, &writes);
        if (op >= 0) {
            const DECODED_ARG *a0 = &d->args[0];   /* dest (Intel order) */
            const DECODED_ARG *a1 = &d->args[1];   /* src                */
            BOOL  m0 = VDDCAP_ARG_IS_MEM(a0->arg_type);
            BOOL  m1 = VDDCAP_ARG_IS_MEM(a1->arg_type);
            DWORD ef = ctx->EFlags, v0, v1, res;

            if (!m0 && !m1)
                return FALSE;       /* neither operand is our trapped memory */

            v0 = m0 ? vddcap_read(fault_va, sz)
               : (a0->arg_type == A_I) ? (DWORD)DCD_IMMED1(a0)
               : VDDCAP_ARG_IS_REG(a0->arg_type) ? host_reg_get(ctx, sz, (unsigned)DCD_IDENTIFIER(a0))
               : 0;
            v1 = m1 ? vddcap_read(fault_va, sz)
               : (a1->arg_type == A_I) ? (DWORD)DCD_IMMED1(a1)
               : VDDCAP_ARG_IS_REG(a1->arg_type) ? host_reg_get(ctx, sz, (unsigned)DCD_IDENTIFIER(a1))
               : 0;

            res = alu_compute(op, v0, v1, sz, &ef);
            ctx->EFlags = ef;

            if (writes) {                      /* CMP/TEST write nothing */
                if (m0)      vddcap_write(fault_va, sz, res);
                else if (VDDCAP_ARG_IS_REG(a0->arg_type))
                             host_reg_set(ctx, sz, (unsigned)DCD_IDENTIFIER(a0), res);
            }
            return TRUE;
        }

        /* ---- XCHG reg <-> memory (no flags) ---- */
        if (d->inst_id == I_XCHG8 || d->inst_id == I_XCHG16 || d->inst_id == I_XCHG32) {
            int sz2 = (d->inst_id == I_XCHG8) ? 1 : (d->inst_id == I_XCHG16) ? 2 : 4;
            const DECODED_ARG *am = VDDCAP_ARG_IS_MEM(d->args[0].arg_type) ? &d->args[0] : &d->args[1];
            const DECODED_ARG *ar = VDDCAP_ARG_IS_MEM(d->args[0].arg_type) ? &d->args[1] : &d->args[0];
            (void)am;
            if (!VDDCAP_ARG_IS_REG(ar->arg_type))
                return FALSE;
            {
                DWORD mv = vddcap_read(fault_va, sz2);
                DWORD rv = host_reg_get(ctx, sz2, (unsigned)DCD_IDENTIFIER(ar));
                vddcap_write(fault_va, sz2, rv);
                host_reg_set(ctx, sz2, (unsigned)DCD_IDENTIFIER(ar), mv);
            }
            return TRUE;
        }

        return FALSE;
    }
    }
}

/* ------------------------------------------------------------------ */
/* Post-mortem ring buffer: one entry per trapped access, recording    */
/* enough of the CONTEXT before and after emulation to reconstruct     */
/* exactly what happened. No file/DebugString I/O on the hot path --   */
/* just a handful of DWORD stores -- so this doesn't meaningfully      */
/* change timing, unlike printing each of a flood of AVs would.        */
/*                                                                     */
/* Inspect it directly in a debugger at any point (including after a   */
/* hang -- it's just memory, nothing needs to be "caught" live):       */
/*   - VddCapLogIndex: total entries recorded so far (free-running,    */
/*     use % VDDCAP_LOG_SIZE for the slot; if it's climbing very fast, */
/*     that alone says something is re-faulting far more than a clean  */
/*     one-shot batch emulate should).                                 */
/*   - VddCapLog[]: the ring itself, oldest-overwritten-first. Each    */
/*     entry's Seq lets you order slots regardless of wraparound.      */
/* For a REP string op, compare EsiAfter-EsiBefore (etc.) against      */
/* EcxBefore-EcxAfter * element size -- a mismatch there is exactly    */
/* the kind of miscount that would silently corrupt adjacent memory.   */
/* ------------------------------------------------------------------ */
#ifndef VDDCAP_LOG
#define VDDCAP_LOG 0
#endif

#if VDDCAP_LOG
#define VDDCAP_LOG_SIZE 1024

typedef struct {
    DWORD  Seq;              /* monotonic; slot = Seq % VDDCAP_LOG_SIZE */
    DWORD  Eip;               /* faulting EIP (before advancing past it) */
    USHORT InstId;            /* d.inst_id -- match against d_inst.h */
    BYTE   InstSz;            /* decoded instruction length */
    BYTE   Handled;           /* 1 = emulated, 0 = declined (CONTINUE_SEARCH) */
    DWORD  FaultVa;           /* ExceptionInformation[1] */
    DWORD  Tid;               /* GetCurrentThreadId() -- correlate against
                               * ica_intack/ica_eoi's own TID= logging to see
                               * whether TAME's VEH-trapped faults and PIC
                               * interrupt delivery ever share a thread. */
    DWORD  EaxBefore, EaxAfter;
    DWORD  EsiBefore, EsiAfter;
    DWORD  EdiBefore, EdiAfter;
    DWORD  EcxBefore, EcxAfter;
    DWORD  GuestCs, GuestEip;  /* CCPU only (0 otherwise): the GUEST's own
                               * simulated CS:EIP/SS:ESP at the moment of this
                               * fault -- NOT the native ctx above, which is
                               * TameVdd.dll's own host-thread registers.
                               * Read-only diagnostic to check whether this is
                               * actually a valid, resumable instruction
                               * boundary before any code here ever mutates
                               * guest state (e.g. via do_intrupt()) again --
                               * a first attempt at that derailed the guest
                               * (illegal BOP / garbage CS:EIP fetch). */
    DWORD  GuestSs,  GuestEsp;
} VDDCAP_LOG_ENTRY;

GLOBAL volatile LONG    VddCapLogIndex = 0;
GLOBAL VDDCAP_LOG_ENTRY VddCapLog[VDDCAP_LOG_SIZE];

static void vddcap_log_access(const DECODED_INST *d, DWORD fault_va,
                               const CONTEXT *before, const CONTEXT *after,
                               BOOL handled)
{
    LONG idx = InterlockedIncrement(&VddCapLogIndex) - 1;
    VDDCAP_LOG_ENTRY *e = &VddCapLog[(DWORD)idx % VDDCAP_LOG_SIZE];

    e->Seq       = (DWORD)idx;
    e->Eip       = before->Eip;
    e->InstId    = d->inst_id;
    e->InstSz    = (BYTE)d->inst_sz;
    e->Handled   = (BYTE)handled;
    e->FaultVa   = fault_va;
    e->Tid       = GetCurrentThreadId();
    e->EaxBefore = before->Eax; e->EaxAfter = after->Eax;
    e->EsiBefore = before->Esi; e->EsiAfter = after->Esi;
    e->EdiBefore = before->Edi; e->EdiAfter = after->Edi;
    e->EcxBefore = before->Ecx; e->EcxAfter = after->Ecx;
#ifdef CCPU
    e->GuestCs  = (DWORD)GET_CS_SELECTOR();
    e->GuestEip = (DWORD)GET_EIP();
    e->GuestSs  = (DWORD)GET_SS_SELECTOR();
    e->GuestEsp = (DWORD)GET_ESP();
#else
    e->GuestCs = e->GuestEip = e->GuestSs = e->GuestEsp = 0;
#endif
}

#endif /* VDDCAP_LOG */

static LONG CALLBACK vdd_capture_veh(EXCEPTION_POINTERS *ExceptionInfo)
{
    EXCEPTION_RECORD *er  = ExceptionInfo->ExceptionRecord;
    CONTEXT          *ctx = ExceptionInfo->ContextRecord;
    ULONG_PTR         fault_va;
    DECODED_INST       d;
#if VDDCAP_LOG
    CONTEXT            before;
    BOOL                handled;
#endif

    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;

    /* ExceptionInformation[1] is the faulting virtual address; [0] is
     * 0 = read, 1 = write, 8 = DEP (irrelevant here). */
    fault_va = er->ExceptionInformation[1];
    if (!vddcap_in_range(fault_va))
        return EXCEPTION_CONTINUE_SEARCH;

    decode((LIN_ADDR)ctx->Eip, &d, THIRTY_TWO_BIT, vddcap_read_byte);

    /* VDDs are flat 32-bit Win32 code; an 0x67 address-size override
     * landing here would be unexpected -- don't guess at 16-bit
     * semantics, just let it crash normally. */
    if (d.address_size != ADDR_32)
        return EXCEPTION_CONTINUE_SEARCH;

#if VDDCAP_LOG
    before = *ctx;
    handled = vdd_emulate_one(&d, ctx, (DWORD)fault_va);
    vddcap_log_access(&d, (DWORD)fault_va, &before, ctx, handled);
    if (!handled) {
#else
    if (!vdd_emulate_one(&d, ctx, (DWORD)fault_va)) {
#endif
#if VDDCAP_TRACE
        vddcap_log_unhandled(&d, (DWORD)fault_va);
#endif
        return EXCEPTION_CONTINUE_SEARCH;
    }

    ctx->Eip += d.inst_sz;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void vdd_capture_init(void)
{
    static BOOL installed = FALSE;
    unsigned i;

    if (installed)
        return;

    /* The broad low-memory reservation is only needed when vddmem0 did NOT
     * map the guest's low 1MB+wrap at real host VA 0/1 -- when it did
     * (VddZeroPageActive), that whole range is genuine, correctly mapped
     * memory and reserving it here would just be wrong.
     *
     * The VEH itself, however, is installed either way: host_lim_guard_page
     * (nt_emm.c) still needs it even when VddZeroPageActive is TRUE, to
     * catch a VDD's raw write to a LIM page for exactly the window it's
     * multi-mapped -- vddmem0 makes the *address arithmetic* correct, but
     * it doesn't route the write through sas_PW8, so LIM_b_write's cross-
     * copy propagation (emm_mngr.c) still gets silently skipped without
     * this. An always-installed VEH costs nothing when nothing faults --
     * it only ever runs when an AV actually happens -- so there's no
     * reason to gate it on VddZeroPageActive too. */
    if (!VddZeroPageActive) {
        for (i = 0; i < NUM_VDDCAP_WINDOWS; i++) {
            PVOID  base;
            SIZE_T size;

            /* Conventional memory is real, natively-mapped memory once
             * x86_sas_init_mirror (nt_mem.c) has set this up -- reserving
             * it here would stomp the mirror it depends on. */
            if (i == VDDCAP_CONVENTIONAL_WINDOW && VddConventionalMirrorActive)
                continue;

            base = (PVOID)(ULONG_PTR)VddCapWindows[i].Start;
            size = (SIZE_T)(VddCapWindows[i].End - VddCapWindows[i].Start + 1);

            /* MEM_RESERVE only -- never committed, so any touch always faults
             * and needs no guard-page re-arming.  If something else already
             * owns part of this range (e.g. a leftover Win7-era loader
             * reservation from vddmem0), leave it alone; the <0x1000 sliver
             * is unconditionally unmapped by the OS regardless.
             *
             * Not fatal either way -- an already-owned range still faults on
             * touch, just via whatever already claimed it rather than via us
             * (and we can't tell here whether that's actually a problem) --
             * but silent failure here is indistinguishable from "nothing to
             * report", so always log it: unlike an unhandled opcode this is
             * rare enough that it's worth knowing about unconditionally,
             * not just under VDDCAP_TRACE. */
            if (!VirtualAlloc(base, size, MEM_RESERVE, PAGE_NOACCESS)) {
                char b[128];
                wsprintfA(b, "VDDCAP: reserve failed for %08X-%08X (gle=%u)",
                          (unsigned)VddCapWindows[i].Start,
                          (unsigned)VddCapWindows[i].End,
                          (unsigned)GetLastError());
                OutputDebugStringA(b);
            }
        }
    }

    if (AddVectoredExceptionHandler(1 /* CALL_FIRST */, vdd_capture_veh) != NULL) {
        installed = TRUE;
#if VDDCAP_TRACE
        OutputDebugStringA("VDDCAP: capture handler armed\n");
#endif
    }
}
