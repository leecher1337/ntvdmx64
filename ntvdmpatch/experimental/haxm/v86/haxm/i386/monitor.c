/*++

Copyright (c) 2019  leecher@dose.0wnz.at

Module Name:

    Monitor.c
Abstract:

    This module is the user mode portion of the haxm monitor

Author:

    leecher@dose.0wnz.at (leecher1337) 10 Feb 2019

Environment:

    User mode only

Revision History:

--*/


#include "monitorp.h"
#include "insignia.h"
#include "host_def.h"
#include "gvi.h"
#include "xt.h"
#include "../../../softpc.new/base/cvidc/gdpvar.h"
#include "sas4gen.h"
#include "yoda.h"
#undef DBG

extern host_addr Start_of_M_area;
extern host_addr Length_of_M_area;
extern const char *name_vmx_exit(int value);
#undef pNtVDMState
#define pNtVDMState   ((ULONG *)(Start_of_M_area + FIXED_NTVDMSTATE_LINEAR))

#define SERVICE_NAME L"IntelHaxmNtvdm"

struct hax_debug_t haxdbg={0};

/*
   Allow print out of exceptions or disallow it.
 */
BOOL show_exceptions = FALSE;
BOOL trap_exceptions = FALSE;

/* Set in haxmvm_init() from the HAXM capability handshake: TRUE iff the
 * installed driver correctly decodes the SET_RAM HAX_RAM_INFO_FAULTISMMIO flag
 * (advertises HAX_CAP_RAM_FAULTISMMIO).  Older drivers mis-decode it and BSOD,
 * so the EGA per-access VRAM trap (sas.c) must stay disabled unless this set. */
BOOL g_haxm_faultismmio_supported = FALSE;

/* Counts FAST_MMIO exits taken through the hot fast-path so we can still run a
 * (rate-limited) video sync occasionally during a long pure-VRAM burst that
 * produces no other exits.  See the fast path in cpu_simulate(). */
static DWORD g_fastmmio_burst = 0;

/* When 1, FAST_MMIO / STRING_MMIO exits take a hot path that skips the
 * per-access GET_REGS, DBG decode and per-exit haxm_sync_vram() and loops
 * straight back (faster per VRAM byte, but guest `state` is stale between syncs
 * and the screen/host cadence changes).  When 0, those exits fall through to the
 * normal per-exit GET_REGS + haxm_sync_vram + switch -- the original cadence.
 * Default 1 (enabled).  The "input-responsiveness regression" it was suspected
 * of turned out to be stale host/driver state -- cleared by a reboot, not a
 * code change -- so the fast path is back on. */
#ifndef HAXM_FASTMMIO_FASTPATH
#define HAXM_FASTMMIO_FASTPATH 1
#endif

/* Run real-mode code following a trapped VRAM access in-process (see
 * vram_interp_run).  Needs HAXM_FASTMMIO_FASTPATH and a driver with
 * HAX_CAP_MMIO_DONE_EXIT; inert otherwise. */
#ifndef HAXM_VRAM_INTERP
#define HAXM_VRAM_INTERP 1
#endif
#ifndef HAXM_VRAM_INTERP_STATS
#define HAXM_VRAM_INTERP_STATS 0   /* 1: "VINTERP" stats line once a second */
#endif
#if HAXM_VRAM_INTERP
extern BOOL g_haxm_mmio_done_exit;
extern BOOL g_haxm_io_done_exit;
#endif

/* I/O hot path: EventVdmIo()/EventVdmStringIo() work purely from tunnel->io +
 * iobuf (the kernel marshals the datum via io_buf and write-backs the guest
 * register on resume), so the GET_REGS + SET_REGS the slow path wraps them in
 * are pure round-trip overhead -- skipping those two ioctls per I/O exit is the
 * speed-up.  The sync MUST stay unconditional (see the fast-path block) because
 * DOOM's unchained Mode X rebuilds planes per Map-Mask write; a rate-limited
 * sync (the first attempt) garbled the planes.  Combined with the tighter QPC
 * heal (ica_unwedge_stuck) this is the "cheap experiment": does steadier IRQ0
 * delivery keep the music stable with the fast-path on?  HAXM_IO_PROBE histo-
 * grams exits by port in the KICKDBG IOPROBE line (hot port = 0x3C5). */
/* DISABLED again after the "cheap experiment" (unconditional sync + QPC heal):
 * the fast-path works (~1.7x, iters/s ~10k) but the speedup itself is the
 * problem -- the heavier/faster render bursts (a) outrun the Mode X planar
 * reconstruction (still garbled) and (b) starve the host timer thread, so IRQ0
 * processing falls BEHIND variably (PERF-HB MID=8-19 / BEHIND=0-11 of 19) ->
 * music wobble.  Neither is a wedge, so the heal can't fix it.  Unlocking this
 * needs the deep work: steady-timer-under-load (thread priority + decouple the
 * music from delivery jitter) AND proper Mode X planar (trap A0000).  Kept
 * gated for that future project. */
#ifndef HAXM_IO_FASTPATH
#define HAXM_IO_FASTPATH 0
#endif

/* Port-SELECTIVE I/O fast-path (the measured-safe variant of HAXM_IO_FASTPATH).
 * The exit profile (perf-doomhang14) showed ~52% of ALL exits are an OPL/AdLib
 * status-read busy-wait delay loop (ports 388/389, 96% reads) and ~45% are Mode
 * X plane-select OUTs (port 3C5) -- co-equal sound vs video.  The global fast
 * path was shelved for VIDEO reasons (Mode X garble + render-rate timer
 * starvation); but NON-video I/O (the OPL delay loop, PIC EOI, kbd) has nothing
 * to do with the VRAM sync, so we fast-path ONLY those: skip GET_REGS+SET_REGS
 * AND the irrelevant haxm_sync_vram(), and leave every VGA port (0x3B0-0x3DF,
 * incl. 3C5) on the unchanged slow path with its unconditional sync.  Strictly a
 * subset of the already-functional global fast path, minus the parts that broke.
 * Making the OPL reads ~3x cheaper frees CPU for the timer thread, so it should
 * help (not hurt) music timing.  Default 1; set 0 to A/B against the old cadence. */
#ifndef HAXM_IO_FASTPATH_NV
#define HAXM_IO_FASTPATH_NV 1
#endif

/* AdLib status-read delay-loop collapse (haxm_adlib_delay_collapse), on the
 * HAXM_IO_FASTPATH_NV path.  Same as the WHP backend's
 * WHP_ADLIB_DELAY_COLLAPSE: software reads status port 388h ~6x after an
 * index write and ~35x after a data write, i.e. ~30-40 exits per FM register
 * write.  At the first read we recognise the exact delay sequence that
 * follows, perform the remaining reads against the device (so OPL timer status
 * ages exactly as before) and resume after it.  Set 0 for A/B. */
#ifndef HAXM_ADLIB_DELAY_COLLAPSE
#define HAXM_ADLIB_DELAY_COLLAPSE 1
#endif
#if HAXM_IO_FASTPATH_NV
/* VGA register block -- writes here drive the flat-aperture planar reconstruction
 * (or palette/CRTC), so they MUST keep the per-exit sync (stay on the slow path). */
static int port_is_video(unsigned port)
{
    return port >= 0x3B0 && port <= 0x3DF;
}
#endif

/* Video ports whose access needs haxm_sync_vram() first: all but the DAC
 * (3C6h-3C9h).  The palette does not change how video memory is written or
 * read -- the screen is painted with whatever palette is current -- and a
 * palette upload is 768 accesses (Tubular Worlds fades: one per frame, each
 * paying the ~7 us mode 13h aperture compare). */
static int port_needs_vram_sync(unsigned port)
{
    return port >= 0x3B0 && port <= 0x3DF && (port < 0x3C6 || port > 0x3C9);
}

extern int ErrorDialogBox(char *message, char *Edit, DWORD dwOptions);
extern GLOBAL VOID haxm_sync_vram(VOID);
extern GLOBAL VOID haxm_vram_reeval_trap(VOID);  /* sas.c: re-evaluate the A0000 trap now */
extern BOOL host_hwint_hook IPT1(IS32, int_no);
extern BOOL host_swint_hook IPT1(IS32, int_no);
extern BOOL host_exint_hook IPT2(IS32, exp_no, IS32, error_code);


ULONG  getVM (VOID);
ULONG  getPE (VOID);

//
// Internal functions
//

VOID
EventVdmIo(
    VOID
    );

static void EventVdmStringIo(void);


VOID
EventVdmMemAccess(
    VOID
    );


VOID
EventVdmBop(
    VOID
    );

VOID
EventVdmError(
    VOID
    );

VOID
EventVdmIrq13(
    VOID
    );

void hax_handle_fastmmio(struct hax_fastmmio *hft);
void hax_handle_fastmmio_op(struct hax_fastmmio *hft);
void hax_handle_string_mmio(struct hax_string_mmio *sm);
void hax_handle_fastmmio_coalesced(struct hax_coalesced_mmio *coal);


static HANDLE hSystem;
HANDLE hVM;
HANDLE hVCPU;
static ULONG vm_id;

/* --- Async kick (exit-less guest loops, e.g. DOOM's tic-wait) ---------------
 * A worker thread (timer / keyboard / com / mouse) raising an IRQ sets
 * VDM_INTERRUPT_PENDING, but if the VCPU is spinning in the guest with no I/O,
 * BOP or exception it never re-enters the hypervisor to notice it, so the IRQ
 * is never injected and the guest stalls.  We force the VCPU out of
 * HAX_VCPU_IOCTL_RUN with HAX_VCPU_IOCTL_KICKOFF (driver does vcpu_takeoff IPI +
 * sets kick_pending -> the run loop bails to userspace with the benign
 * HAX_EXIT_TIMER).  The next cpu_simulate iteration arms request_interrupt_window
 * and the kernel injects the IRQ when the guest's IF allows it.
 *
 * This is on-demand: the kick is issued only from cpu_interrupt() when an IRQ is
 * actually raised while the VCPU is running -- so a normally-exiting guest pays
 * ~zero extra exits (unlike a periodic preemption timer).
 *
 *   g_in_haxrun        : 1 while the VCPU thread is inside HAX_VCPU_IOCTL_RUN.
 *   g_kick_pending     : dedupe -- at most one KICKOFF in flight per run.
 *   g_cpu_simulate_tid : VCPU thread id; never kick from the VCPU thread itself.
 */
volatile LONG g_in_haxrun       = 0;
volatile LONG g_kick_pending    = 0;
DWORD         g_cpu_simulate_tid = 0;

/* --- Paced timer ticks (port of WHP_DELAYED_IRQ_POLL) -----------------------
 * The heartbeat (~18 Hz) generates all PIT ticks of its interval at once.
 * Untimed, they reached the guest back to back: DOOM at 140 Hz got bursts of
 * 8 IRQ0s every 55 ms, and the SB IRQ5 waited behind each burst (block-end
 * IRQ up to 60 ms late with 11.5 ms blocks -> choppy SFX).  With
 * g_DelayIrqPollMode set, timer.c spaces the ticks over the interval and
 * nt_eoi.c holds each one until its deadline; we release due lines after every
 * exit and from haxm_irqpoll_thread (guest running without exits), whose
 * release raises the IRQ via cpu_interrupt() -> KICKOFF.  Protected-mode
 * guests and PIT <= ~400 Hz only, exactly as on WHP: real-mode games
 * (SkyRoads, Wolf3D) and fast PIT rates (BLOOD 961 Hz) run better untimed. */
#define HAXM_DELAYED_IRQ_POLL 1
#define HAXM_DELAYED_IRQ_MIN_COUNT (1193182UL / 400)
/* Real-mode guests: timed only for a slow reprogrammed PIT (above the 18.2 Hz
 * default, at most ~100 Hz), as on WHP (WHP_RM_PACED_MIN_COUNT): Tubular
 * Worlds runs a whole frame per IRQ0 and re-arms the PIT from the handler, so
 * the untimed heartbeat burst collapsed to one frame per 55 ms. */
#define HAXM_RM_PACED_MIN_COUNT (1193182UL / 100)
/* Real-mode guest running the PIT faster than 2 kHz (sample playback from
 * IRQ0): timer.c keeps the IRQ0 tick backlog instead of dropping it, as on
 * WHP (WHP_RM_FASTPIT_COUNT).  Dropping lost every other heartbeat batch:
 * Blues Brothers' intro got ~6100 of 12175 IRQ0/s, its SB direct-DAC music
 * an octave low at half tempo.  Only with a driver that has
 * HAX_CAP_IO_DONE_EXIT: without it the intro's handler (five port accesses
 * per tick, one VM exit each) took longer than a tick, the kept backlog
 * was delivered back to back and the rest of the program -- the picture --
 * never ran.  Dropping at least leaves it half the CPU. */
#define HAXM_RM_FASTPIT_COUNT (1193182UL / 2000)
extern volatile ULONG g_TimerKeepBacklog;               /* timer.c  */
#if HAXM_DELAYED_IRQ_POLL
extern volatile ULONG g_DelayIrqPollMode;               /* nt_eoi.c */
extern void host_DelayHwInterruptPoll(void);            /* nt_eoi.c */
extern LONG host_DelayHwInterruptNextDueUs(void);       /* nt_eoi.c */
extern unsigned long GetTimer0InitialCount(void);       /* timer.c  */
extern volatile ULONG g_Timer0Precise;                  /* timer.c  */
/* Vista+ API; the NT4-era headers do not declare it (kernel32.lib has it). */
HANDLE WINAPI CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE g_irqpoll_thread = NULL;
static HANDLE volatile g_irqpoll_timer = NULL;
extern volatile ULONG g_TimerIrq0Gap;                   /* timer.c  */
extern void (*g_DelayIrqRearmHook)(LONG DueUs);         /* nt_eoi.c */

/* nt_eoi.c set a deadline (timer.c g_TimerIrq0Gap) while the poll thread may
 * be idling for up to 20 ms: move its timer to the new deadline -- a wait in
 * progress then ends at that time. */
static void haxm_irqpoll_rearm(LONG due_us)
{
    HANDLE h = g_irqpoll_timer;
    LARGE_INTEGER t;

    if (!h)
        return;
    t.QuadPart = -(LONGLONG)(due_us > 0 ? due_us : 1) * 10;
    SetWaitableTimer(h, &t, 0, NULL, NULL, FALSE);
}

static DWORD WINAPI haxm_irqpoll_thread(LPVOID arg)
{
    unsigned long cur_res = 0;
    HANDLE hTimer;
    (void)arg;
    NtSetTimerResolution(10000, 1, &cur_res);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    hTimer = CreateWaitableTimerExW(NULL, NULL,
                 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hTimer)                    /* before Windows 10 1803: ~1 ms timer */
        hTimer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (hTimer) {
        g_irqpoll_timer = hTimer;
        g_DelayIrqRearmHook = haxm_irqpoll_rearm;
        g_TimerIrq0Gap = 1;         /* re-raise gaps can be timed now */
    }
    for (;;) {
        LONG due = host_DelayHwInterruptNextDueUs();
        if (due < 0 || due > 20000) due = 20000;    /* nothing due: idle poll */
        if (due > 0) {
            if (hTimer) {
                LARGE_INTEGER t;
                t.QuadPart = -(LONGLONG)due * 10;
                SetWaitableTimer(hTimer, &t, 0, NULL, NULL, FALSE);
                WaitForSingleObject(hTimer, 100);
            } else {
                Sleep(due / 1000 ? due / 1000 : 1);
            }
        }
        host_DelayHwInterruptPoll();    /* raise -> cpu_interrupt -> kick */
    }
}
#endif


/* Called from cpu_interrupt() (haxm/x86/int.c) on worker threads after a pending
 * IRQ bit has been set.  Forces the running VCPU out to userspace; deduped so a
 * burst of IRQs costs a single KICKOFF per run iteration. */
void haxm_kick_if_running(void)
{
    DWORD bytes;

    if (!g_in_haxrun) return;
    if (!(*pNtVDMState & VDM_INTERRUPT_PENDING))
        return;
    if (InterlockedExchange(&g_kick_pending, 1) != 0)
        return;                                 /* a KICKOFF is already in flight */
    DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_KICKOFF, NULL, 0, NULL, 0, &bytes, NULL);
}

/* Query (read-and-clear) the EPT dirty bitmap for a guest-physical range via the
 * driver (HAX_VM_IOCTL_QUERY_DIRTY).  Lets the video sync (sas.c) scan only the
 * pages the guest actually wrote.  Returns TRUE if the driver filled the bitmap;
 * FALSE -> caller should full-scan (e.g. driver too old / EPT A/D unsupported).
 * The bitmap is npages bits, 1/page LSB-first; on little-endian x86 the byte
 * layout equals reading it as a uint64_t array, so the caller indexes by qword. */
BOOL haxm_query_dirty(uint64_t gpa, uint64_t size, uint64_t *bitmap, DWORD qwords)
{
    struct hax_dirty_query q;
    DWORD bytes = 0;
    DWORD npages = (DWORD)((size + 0xFFF) >> 12);
    /* Latched off once the driver reports the host CPU can't track EPT A/D
     * (ERROR_NOT_SUPPORTED) -- otherwise we'd round-trip a doomed ioctl on every
     * video sync (~6000/s).  Permanent for the session: it's a hardware fact. */
    static BOOL g_dirty_unsupported = FALSE;

    if (g_dirty_unsupported || npages == 0 || !bitmap || qwords == 0)
        return FALSE;
    q.gpa_start = gpa;
    q.npages    = npages;
    q.pad       = 0;
    if (DeviceIoControl(hVM, HAX_VM_IOCTL_QUERY_DIRTY,
                        &q, sizeof(q),
                        bitmap, qwords * (DWORD)sizeof(uint64_t),
                        &bytes, NULL))
        return TRUE;
    {
        /* One-shot diagnostic so we can tell WHY the query fails:
         *   ERROR_INVALID_FUNCTION(1)/ERROR_NOT_SUPPORTED(50)-ish but actually
         *     the driver returns these as the ioctl not being recognised ->
         *     driver doesn't have the QUERY_DIRTY case (stale .sys / not rebooted)
         *   ERROR_NOT_SUPPORTED(50) from STATUS_NOT_SUPPORTED -> host CPU lacks
         *     EPT accessed/dirty flags (the guard in hax_vm_query_clear_dirty)
         *   ERROR_INSUFFICIENT_BUFFER(122) -> bitmap too small (npages=%u) */
        DWORD gle = GetLastError();
        static int logged = 0;
        if (!logged) {
            char b[160];
            logged = 1;
            sprintf(b, "PERF-SYNC QUERY_DIRTY FAILED gle=%lu npages=%lu outbytes=%lu",
                    (unsigned long)gle, (unsigned long)npages,
                    (unsigned long)(qwords * (DWORD)sizeof(uint64_t)));
            OutputDebugStringA(b);
        }
        /* ERROR_NOT_SUPPORTED == host lacks EPT A/D -> never retry this session. */
        if (gle == ERROR_NOT_SUPPORTED)
            g_dirty_unsupported = TRUE;
    }
    return FALSE;
}

static struct hax_tunnel *tunnel;
static PBYTE iobuf;
struct vcpu_state_t state ={0};

/* Real-mode segment attribute fix-up.  A real CPU loads
 * only selector+base on a real-mode segment load; the cached attributes stay.
 * DOSX leaves FS/GS null in protected mode (unusable / not present) and that
 * survived the switch back to real mode -- a later `mov fs,ax` / `[fs:46Ch]`
 * then faulted forever (VGABENCH/TICKTEST livelock, confirmed on WHP).  While
 * CR0.PE=0 give such a segment normal real-mode attributes and limit; present
 * code/data segments are left alone, so unreal mode keeps its big limit.
 * Applied on every HAX_VCPU_SET_REGS (HAXM_SET_REGS). */
static void rm_fix_seg(segment_desc_t *seg, uint32 good)
{
    if ((seg->ar & 0x80) && (seg->ar & 0x10) && !(seg->ar & 0x10000))
        return;                                   /* usable present code/data: keep */
    seg->ar    = good;
    seg->limit = 0xFFFF;
}

static void rm_fix_segs(void)
{
    if (state._cr0 & 1)
        return;                                   /* protected / V86: descriptors rule */
    rm_fix_seg(&state._cs, 0x9B);
    rm_fix_seg(&state._ss, 0x93);
    rm_fix_seg(&state._ds, 0x93);
    rm_fix_seg(&state._es, 0x93);
    rm_fix_seg(&state._fs, 0x93);
    rm_fix_seg(&state._gs, 0x93);
}
#define HAXM_SET_REGS() \
    (rm_fix_segs(), DeviceIoControl(hVCPU, HAX_VCPU_SET_REGS, &state, sizeof(state), NULL, 0, &bytes, NULL))

/* sas.c HAXM_MODEX_LATCH_TRAP: arm the latch trap only for real/V86-mode code.
 * Uses the last fetched state (slow exits, MMIO_DONE); a stale value only
 * delays the switch until the next such exit. */
int haxm_guest_in_pm(void)
{
    return (state._cr0 & 1u) && !(state._eflags & 0x20000u);
}

/* ... and running 32-bit code (sas.c HAXM_MODEX_LATCH_TRAP stays off there) */
int haxm_guest_in_pm32(void)
{
    return haxm_guest_in_pm() && state._cs.operand_size;
}

/* After a guest write to a VGA register (3C0-3CF) the latch/ALU state may have
 * changed: re-evaluate the trap now, before the guest's next VRAM access.  The
 * I/O fast path syncs BEFORE EventVdmIo applies the OUT, so without this the
 * trap would arm one exit late -- after a whole flat latch copy. */
#define HAXM_VGA_IO_DONE(port, dir) \
    do { if ((dir) == HAX_EXIT_IO_OUT && (port) >= 0x3C0 && (port) <= 0x3CF) haxm_vram_reeval_trap(); } while (0)

// [LATER]  how do you prevent a struct from straddling a page boundary?
VDM_TIB VdmTib;

ULONG   IntelBase;          // base memory address
ULONG   VdmSize;            // Size of memory in VDM
ULONG   VdmDebugLevel;      // used to control debugging
ULONG InitialBreakpoint = FALSE; // if set, breakpoint at end of cpu_init
ULONG InitialVdmTibFlags = 0; // VdmTib flags picked up from here
CONTEXT InitialContext;     // Initial context for all threads
BOOLEAN DebugContextActive = FALSE;
ULONG VdmFeatureBits = 0;   // bit to indicate special features

// Bop dispatch table

extern void (*BIOS[])();

BOOLEAN ContinueExecution;

// Debug control flags
BOOLEAN fShowBop = TRUE; // FALSE;
#if DBG
BOOLEAN fBreakInDebugger = FALSE;
#endif
LONG NumTasks = -1;

void haxmvm_panic(const char *fmt, ...)
{
    char ErrMsg[512];
    va_list arg;

    va_start(arg, fmt);
    _vsnprintf(ErrMsg, sizeof(ErrMsg), fmt, arg);
    va_end(arg);
    ErrMsg[sizeof(ErrMsg) - 1] = '\0';
    ErrorDialogBox(ErrMsg, NULL, RMB_ICON_STOP | RMB_ABORT | RMB_IGNORE);
    EventVdmError();
}

static BOOL haxm_stopservice(SC_HANDLE hSCManager, WCHAR *wszService)
{
    SC_HANDLE hService = NULL;
    SERVICE_STATUS ss;
    BOOL bRet = TRUE;

    hService = OpenServiceW(hSCManager, wszService, SERVICE_STOP);
    if (!hService)
    {
        DWORD dwErr = GetLastError();
        if (dwErr == ERROR_INVALID_NAME || dwErr == ERROR_SERVICE_DOES_NOT_EXIST)
            return TRUE; // Already stopped or not there
        return FALSE;
    }

    // service exist, try to stop it
    if (!ControlService(hService, SERVICE_CONTROL_STOP, &ss)) {
        if (GetLastError() != ERROR_SERVICE_NOT_ACTIVE)
            bRet = FALSE;
    }

    CloseServiceHandle(hService);
    return bRet;
}

static BOOL haxm_startservice(SC_HANDLE hSCManager, WCHAR *wszService)
{
    SC_HANDLE hService = NULL;
    BOOL bRet;

    hService = OpenServiceW(hSCManager, wszService, SERVICE_START);
    if (!hService)
        return FALSE;

    bRet = StartServiceW(hService, 0, NULL);

    CloseServiceHandle(hService);
    return bRet;
}

static BOOL haxm_ensureservice()
{
    SC_HANDLE hSCManager = NULL;
    BOOL bRet;

    hSCManager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!hSCManager) {
        return FALSE;
    }

    // Original Intel HAXM driver is not suitable for our use, doesn't contain necessary functions yet
    haxm_stopservice(hSCManager, L"IntelHaxm");

    bRet = haxm_startservice(hSCManager, SERVICE_NAME);
    CloseServiceHandle(hSCManager);
    if (!bRet)
    {
        DWORD dwErr = GetLastError();
        if (dwErr == ERROR_SERVICE_ALREADY_RUNNING) return TRUE;
        /*
        if (dwErr == ERROR_INVALID_NAME || dwErr == ERROR_SERVICE_DOES_NOT_EXIST || dwErr == ERROR_PATH_NOT_FOUND)
        {
            // Setup .inf should do it
        }
        */

        // Other error, bail out
    }

    return bRet;
}


void haxmvm_init()
{
    HMODULE hMod = GetModuleHandle("kernel32.dll");
    static BOOL bInitialized = FALSE;
    struct hax_capabilityinfo cap;
    struct hax_qemu_version verq;
    struct hax_module_version ver;
    struct segment_desc_t nulldesc = {0};
    char buf[1000];
    DWORD bytes;


    if (bInitialized) return;

    haxm_ensureservice();

    hSystem = CreateFileW(L"\\\\.\\HAX", 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hSystem == INVALID_HANDLE_VALUE)
    {
        haxmvm_panic("HAXM is not installed.\n");
    }

    if (!DeviceIoControl(hSystem, HAX_IOCTL_VERSION, NULL, 0, &ver, sizeof(ver), &bytes, NULL))
    {
        haxmvm_panic("HAXM VERSION");
    }

    if (!DeviceIoControl(hSystem, HAX_IOCTL_CAPABILITY, NULL, 0, &cap, sizeof(cap), &bytes, NULL))
    {
        haxmvm_panic("HAXM CAPABILITY");
    }

    if ((cap.wstatus & HAX_CAP_WORKSTATUS_MASK) == HAX_CAP_STATUS_NOTWORKING) 
    {
        if (cap.winfo & HAX_CAP_FAILREASON_VT) {
            haxmvm_panic("VTX feature is not enabled, HAX driver will not work.\n");
        } else if (cap.winfo & HAX_CAP_FAILREASON_NX) {
            haxmvm_panic("NX feature is not enabled, HAX driver will not work.\n");
        }
        haxmvm_panic("HAXM not working");
    } 

    if (!(cap.winfo & HAX_CAP_UG)) {
        haxmvm_panic("Unrestricted Guest mode is not supported by the hardware, cannot emulate Realmode with HAXM, bye");
    }

    /* Detect whether this driver can safely handle the EGA per-access VRAM
     * trap.  Asking an old driver to SET_RAM with HAX_RAM_INFO_FAULTISMMIO
     * makes it mis-decode the flag (NULL memslot block) and BSOD the machine,
     * so we must NOT enable the trap unless the driver advertises the fix.
     * sas.c's vram_apply_mapping() gates on g_haxm_faultismmio_supported. */
    g_haxm_faultismmio_supported = (cap.winfo & HAX_CAP_RAM_FAULTISMMIO) ? TRUE : FALSE;
#if HAXM_VRAM_INTERP
    g_haxm_mmio_done_exit = (cap.winfo & HAX_CAP_MMIO_DONE_EXIT) ? TRUE : FALSE;
    g_haxm_io_done_exit   = g_haxm_mmio_done_exit &&
                            (cap.winfo & HAX_CAP_IO_DONE_EXIT) ? TRUE : FALSE;
#if HAXM_VRAM_INTERP_STATS
    OutputDebugStringA(g_haxm_mmio_done_exit ? "VINTERP driver mmio_done_exit=1\n" : "VINTERP driver mmio_done_exit=0 (interpreter off)\n");
#endif
#endif
    if (!g_haxm_faultismmio_supported) {
        OutputDebugStringA(
            "HAXM: installed driver is missing the SET_RAM FAULTISMMIO fix; "
            "EGA (Keen-style) planar video will render flat/garbled.  Please "
            "update IntelHaxmNtvdm.sys to a build that advertises "
            "HAX_CAP_RAM_FAULTISMMIO for correct EGA video.\n");
    }

    if (!DeviceIoControl(hSystem, HAX_IOCTL_CREATE_VM, NULL, 0, &vm_id, sizeof(vm_id), &bytes, NULL))
    {
        haxmvm_panic("HAXM CREATE_VM");
    }

    sprintf(buf, "\\\\.\\hax_vm%02d", vm_id);
    hVM = CreateFile(buf, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hVM == INVALID_HANDLE_VALUE)
    {
        haxmvm_panic("HAXM Could not create vm.");
    }

    /* 3~ enable fast mmio */
    verq.cur_version = 1;
    verq.least_version = 0;
    if (!DeviceIoControl(hVM, HAX_VM_IOCTL_NOTIFY_QEMU_VERSION, &verq, sizeof(verq), NULL, 0, &bytes, NULL))
    {
    }
    bInitialized = TRUE;
}

#define SET_SEGMENT_ACCESS(seg, value) \
    (seg).available = ((value) >> 12) & 1; \
    (seg).present = ((value) >> 7) & 1; \
    (seg).dpl = ((value) >> 5) & ~(~0 << (6-5+1)); \
    (seg).desc = ((value) >> 4) & 1; \
    (seg).type = ((value) >> 0) & ~(~0 << (3-0+1));



EXPORT
VOID
cpu_init(
    )

/*++

Routine Description:

    This routine is used to prepare the IEU for instruction simulation.
    It will set the Intel registers to thier initial value, and perform
    any implementation specific initialization necessary.


Arguments:


Return Value:

    None.

--*/

{
    ULONG vcpu_id;
    char buf[1000];
    DWORD bytes;
    ULONG excbmp;
    struct hax_tunnel_info tunnel_info;

    haxmvm_init(); // normally sas_init() did it already.

    vcpu_id = 1;
    if (!DeviceIoControl(hVM, HAX_VM_IOCTL_VCPU_CREATE, &vcpu_id, sizeof(vcpu_id), NULL, 0, &bytes, NULL))
    {
        haxmvm_panic("HAXM could not create vcpu.");
    }

    sprintf(buf, "\\\\.\\hax_vm%02d_vcpu%02d", vm_id, vcpu_id);
    hVCPU = CreateFile(buf, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    
    if (!DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_SETUP_TUNNEL, NULL, 0, &tunnel_info, sizeof(tunnel_info), &bytes, NULL))
    {
        haxmvm_panic("HAXM SETUP_TUNNEL");
    } 
    tunnel = (struct hax_tunnel*)tunnel_info.va;
    iobuf = (PBYTE)tunnel_info.io_va;

    //
    // #GP (VECTOR_GP): trap it too, same as the WHP backend. A protected-mode
    // DPMI client's sensitive/privileged instruction (or a genuine fault) #GPs;
    // if we DON'T trap it, HAXM delivers the #GP natively to the guest, DOSX's
    // fault path reflects vector 13 down to real mode where IVT[0Dh] is the unset
    // BIOS UNEXP_INT stub (F000:6F00) -> the guest livelocks in unexpected_int
    // with IF=0 and the timer frozen (Lotus/WOW derail). Trapping it routes the
    // #GP through the EXCEPTION case below -> host_exint_hook -> DpmiFaultHandler,
    // which emulates the sensitive instruction / reflects a real fault to the
    // client's own PM handler, exactly as on CCPU. See the hyperv (WHP) monitor.c.
    //
    excbmp = (1 << VECTOR_NP) | (1 << VECTOR_UD) | (1 << VECTOR_GP);
    if (!DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_SET_EXCBMP, &excbmp, sizeof(excbmp), NULL, 0, &bytes, NULL))
    {
        haxmvm_panic("Cannot setup exception bitmap for BOPping, are you sure you are running our custom HAXM-version?");
    } 

    if (!DeviceIoControl(hVCPU, HAX_VCPU_GET_REGS, NULL, 0, &state, sizeof(state), &bytes, NULL))
        ZeroMemory(&state, sizeof(state));


    state._cs.selector = 0;
    state._cs.base = 0;
    state._cs.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._cs, 0x9b);

    state._ds.selector = 0;
    state._ds.base = 0;
    state._ds.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._ds, 0x93);

    state._es.selector = 0;
    state._es.base = 0;
    state._es.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._es, 0x93);

    state._fs.selector = 0;
    state._fs.base = 0;
    state._fs.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._fs, 0x93);

    state._gs.selector = 0;
    state._gs.base = 0;
    state._gs.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._gs, 0x93);

    state._ss.selector = 0;
    state._ss.base = 0;
    state._ss.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._ss, 0x93);

    state._ldt.selector = 0;
    state._ldt.base = 0;
    state._ldt.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._ldt, 0x10000);

    state._tr.selector = 0;
    state._tr.base = 0;
    state._tr.limit = 0xffff;
    SET_SEGMENT_ACCESS(state._tr, 0x83);

    state._gdt.base = 0;
    state._gdt.limit = 0x3FF;

    state._idt.base = 0;
    state._idt.limit = 0x3FF;

    state._rflags = 0x02L | EFLAGS_INTERRUPT_MASK; 
    state._cr0 = 0;

    InitialVdmTibFlags |= RM_BIT_MASK;

    *pNtVDMState = InitialVdmTibFlags;


    //
    // Do the rest of thread initialization
    //
    cpu_createthread( NtCurrentThread() 
#ifdef MINNT
        ,NULL
#endif
        );

    InterruptInit();

    if (InitialBreakpoint) {
        DbgBreakPoint();
    }

}

EXPORT
VOID
cpu_terminate(
    )
/*++

Routine Description:


Arguments:


Return Value:


--*/
{
    InterruptTerminate();
    CloseHandle(hVCPU);
    CloseHandle(hVM);
    CloseHandle(hSystem);
}

#if HAXM_IO_FASTPATH_NV && HAXM_ADLIB_DELAY_COLLAPSE
/* Called on the I/O fast path right after EventVdmIo() serviced a 1-byte
 * non-string IN from the AdLib status port (iobuf[0] = value read).  The HAXM
 * driver has ALREADY advanced RIP past the IN when it exits, and on the next
 * run copies iobuf into AL (handle_io_post) -- after any SET_REGS we issue.
 * So: fetch the registers, check the code at the IN, run the remaining reads
 * (last value stays in iobuf for the driver to load into AL), set the state the
 * sequence would leave and move RIP past it.  Recognised (exact bytes only):
 *
 *   A) unrolled reads (Wolf3D / id sound code, any mode):
 *        EC EC EC ...            in al,dx  (xN)
 *   B) 32-bit counted loops, two exact forms:
 *      Apogee (Duke3D):          DMX (DOOM):
 *      top: 4B     dec ebx       top: 31 D2     xor edx,edx
 *           29 C0  sub eax,eax        66 89 CA  mov dx,cx
 *           EC     in al,dx  <-       4B        dec ebx
 *           85 DB  test ebx,ebx       29 C0     sub eax,eax
 *           7F F8  jg top             EC        in al,dx   <- this exit
 *                                     85 DB     test ebx,ebx
 *                                     7F F3     jg top
 *      -> EBX more reads, EBX=0, EAX upper bits 0 (AL from iobuf), flags as
 *         `test 0,0`, RIP past the jg; DMX form also EDX = CX zero-extended.
 *
 * Code is peeked at Start_of_M_area + CS.base + IP (paging off only).  Anything
 * else returns without touching the guest state. */
extern BOOL SbIsFmStatusPort(WORD port);   /* nt_sb.c: SB card-address FM status port */

static void haxm_adlib_delay_collapse(void)
{
    DWORD  bytes;
    int    is32, k, n;
    ULONG  ip;                  /* offset of the IN that exited */
    BYTE   c[48], t[8];
    const BYTE *m;

    if (!DeviceIoControl(hVCPU, HAX_VCPU_GET_REGS, NULL, 0, &state, sizeof(state), &bytes, NULL))
        return;
    if (state._cr0 & 0x80000000)
        return;
    is32 = state._cs.operand_size;
    ip   = (ULONG)state._rip - 1;
    if (!is32) ip &= 0xFFFF;
    m = (const BYTE *)Start_of_M_area + (ULONG)state._cs.base;
    __try {
        for (k = 0; k < 48; k++) c[k] = m[ip + k];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (c[0] != 0xEC)
        return;

    /* A) unrolled run of `in al,dx` */
    if (c[1] == 0xEC) {
        n = 1;
        while (n < 47 && c[n] == 0xEC) n++;     /* c[0..n-1] are EC */
        if (!is32 && ip + n > 0xFFFF)
            return;
        for (k = 1; k < n; k++)
            EventVdmIo();                       /* iobuf[0] = latest status */
        state._rip += (uint64)(n - 1);
        HAXM_SET_REGS();
        return;
    }

    /* B) Apogee / DMX counted loop (32-bit code only) */
    if (is32 && c[1] == 0x85 && c[2] == 0xDB && c[3] == 0x7F) {
        int back = -((signed char)c[4] + 5);    /* loop top -> this IN */
        int dmx;
        LONG cnt;
        if (back == 3)      dmx = 0;
        else if (back == 8) dmx = 1;
        else return;
        if (ip < (ULONG)back)
            return;
        __try {
            for (k = 0; k < back; k++) t[k] = m[ip - back + k];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return;
        }
        if (dmx ? !(t[0] == 0x31 && t[1] == 0xD2 && t[2] == 0x66 && t[3] == 0x89 &&
                    t[4] == 0xCA && t[5] == 0x4B && t[6] == 0x29 && t[7] == 0xC0)
                : !(t[0] == 0x4B && t[1] == 0x29 && t[2] == 0xC0))
            return;
        cnt = (LONG)state._ebx;                 /* iterations still to run */
        if (cnt <= 0 || cnt > 4096)
            return;
        for (k = 0; k < cnt; k++)
            EventVdmIo();
        state._rbx &= ~0xFFFFFFFFull;
        state._rax &= ~0xFFFFFFFFull;           /* sub eax,eax; AL <- iobuf */
        if (dmx)
            state._rdx = (state._rdx & ~0xFFFFFFFFull) | (state._rcx & 0xFFFF);
        /* test ebx,ebx with ebx=0: ZF=PF=1, SF=OF=CF=0 (AF undefined) */
        state._rflags = (state._rflags & ~0x8C5ull) | 0x44;
        state._rip += 4;                        /* 85 DB 7F xx */
        HAXM_SET_REGS();
    }
}
#endif

/* =====================================================================
 * VRAM loop interpreter (HAXM_VRAM_INTERP), ported from the WHP backend.
 *
 * A planar EGA/VGA aperture is trapped (sas.c, FAULTISMMIO), so every guest
 * access to it is a VM exit; drawing loops such as Lemmings'
 *     mov al,es:[di] / movsb / loop
 *     mov ah,es:[di] / not ah / mov al,8 / mov ss:[000E],ax / out dx,ax /
 *     movsb / loop
 * cost 2-3 exits per byte.  The in-kernel emulator finishes a trapped
 * instruction only on the next run, so with a driver that advertises
 * HAX_CAP_MMIO_DONE_EXIT the FAST_MMIO fast path sets the tunnel's
 * mmio_done_exit: the driver then returns HAX_EXIT_MMIO_DONE right after
 * finishing the instruction instead of entering the guest, and we keep
 * executing the following guest instructions here, on the state fetched
 * with GET_REGS, for as long as they are
 * simple 16-bit real-mode instructions: VRAM accesses go straight to
 * sas_PR/sas_PW (CVIDC, exactly what the FAST_MMIO path does), plain RAM
 * below A0000 is accessed directly, port I/O goes through inb/outb like
 * the I/O exit path.  Stops (without executing it) at the first instruction
 * it does not know, at any memory operand outside RAM/VRAM, after a VGA
 * register write that disarms the trap, when an interrupt is pending, or
 * after VI_BUDGET instructions -- the guest then resumes natively there.
 *
 * Real mode (CR0.PE clear): segment base = selector << 4, 16-bit operands
 * and addresses; an operand- or address-size prefix stops it.  Also 16-bit
 * protected mode without paging (WPS NT under DOSX) when DS/ES are 64K
 * writable data segments: DS/ES loads then read the descriptor from the
 * LDT/GDT, far transfers stop (vi_pm_entry_ok / vi_pm_seg_load).
 * ===================================================================== */
/* haxm_sync_vram() at most once a millisecond, for exits that need it only
 * so the screen keeps up: interrupt-window and kick exits, and reads of the
 * input status register (3DAh/3BAh), which do not depend on video memory.
 * In mode 13h every sync compares the whole 64K aperture (~7 us): with a
 * 12 kHz timer that was 7 us of every 82 us tick, and a retrace poll loop
 * paid it on each read (Blues Brothers' intro). */
static void haxm_sync_vram_1ms(void)
{
    static LONGLONG s_sync_qpc, s_sync_ms;
    LARGE_INTEGER q;

    QueryPerformanceCounter(&q);
    if (!s_sync_ms) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        s_sync_ms = f.QuadPart / 1000;
    }
    if (q.QuadPart - s_sync_qpc >= s_sync_ms) {
        s_sync_qpc = q.QuadPart;
        haxm_sync_vram();
    }
}

#define VI_BUDGET 4096
#define VI_DEBUG_ENABLED 0x20   /* GLOBAL_nanoDebugControl: NANO_ENABLED */

#if HAXM_VRAM_INTERP
extern GLOBAL BOOL haxm_vram_is_trapped(VOID);   /* sas.c */

BOOL g_haxm_mmio_done_exit = FALSE;     /* driver has HAX_CAP_MMIO_DONE_EXIT */

/* Port I/O continuation (driver HAX_CAP_IO_DONE_EXIT).  A timer handler that
 * plays samples through the Sound Blaster DAC (Blues Brothers' intro, 12 kHz)
 *     in al,dx / or al,al / js / mov al,10h / out dx,al / in al,dx / ... /
 *     out dx,al / mov al,20h / out 20h,al / popa / iret
 * costs five I/O exits per tick, more than a tick lasts on HAXM.  After an
 * I/O exit the fast path can ask for HAX_EXIT_MMIO_DONE, and the following
 * instructions run in vram_interp_run() up to the IRET.  That only pays off
 * when the run reaches more port I/O, so each port keeps a credit: a run
 * without port I/O lowers it, one with port I/O raises it, and a port at 0
 * is retried after IOC_COOL further exits. */
BOOL g_haxm_io_done_exit = FALSE;       /* driver has HAX_CAP_IO_DONE_EXIT */
static BOOL   vi_io_mode;               /* this run continues after a port I/O exit */
static ULONG  vi_io_ops;                /* IN/OUT done by the current run */
static BOOL   vi_iret_done;             /* the run ended with a real mode IRET */
static USHORT g_io_done_port = 0xFFFF;  /* port whose exit armed the MMIO_DONE */
#define IOC_START 4
#define IOC_MAX   8
#define IOC_COOL  4096
static BYTE   s_io_credit[0x400];       /* credit + 1; 0 = port not seen yet */
static USHORT s_io_cool[0x400];

static BOOL io_done_want(USHORT port)
{
    BYTE *c = &s_io_credit[port & 0x3FF];

    if (*c == 0)
        *c = 1 + IOC_START;
    if (*c > 1)
        return TRUE;
    if (++s_io_cool[port & 0x3FF] >= IOC_COOL) {
        s_io_cool[port & 0x3FF] = 0;
        *c = 2;
        return TRUE;
    }
    return FALSE;
}

static void io_done_result(USHORT port, ULONG ops)
{
    BYTE *c = &s_io_credit[port & 0x3FF];

    if (ops)
        *c = (BYTE)((*c + 2 > 1 + IOC_MAX) ? 1 + IOC_MAX : *c + 2);
    else if (*c > 1)
        (*c)--;
}

enum { ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR,
       ALU_CMP, ALU_TEST };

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


#if HAXM_VRAM_INTERP_STATS
static ULONG vi_st_runs, vi_st_insns, vi_st_budget, vi_st_irq, vi_st_mem, vi_st_trap;
static ULONG vi_st_stop[256];
static DWORD vi_st_last;
static void vi_stats_report(void)
{
    DWORD now = GetTickCount();
    char  b[300], one[24];
    ULONG i, k;

    if ((DWORD)(now - vi_st_last) < 1000) return;
    vi_st_last = now;
    _snprintf(b, sizeof(b), "VINTERP runs=%lu insns=%lu (%.1f/run) stop: budget=%lu irq=%lu mem=%lu trap=%lu op:",
              vi_st_runs, vi_st_insns, vi_st_runs ? (double)vi_st_insns / vi_st_runs : 0.0,
              vi_st_budget, vi_st_irq, vi_st_mem, vi_st_trap);
    b[sizeof(b) - 1] = 0;
    for (k = 0; k < 8; k++) {           /* top 8 unknown opcodes */
        ULONG best = 0, bi = 0;
        for (i = 0; i < 256; i++) if (vi_st_stop[i] > best) { best = vi_st_stop[i]; bi = i; }
        if (!best) break;
        _snprintf(one, sizeof(one), " %02lX=%lu", bi, best); one[sizeof(one) - 1] = 0;
        strncat(b, one, sizeof(b) - strlen(b) - 2);
        vi_st_stop[bi] = 0;
    }
    strncat(b, "\n", sizeof(b) - strlen(b) - 1);
    OutputDebugStringA(b);
    vi_st_runs = vi_st_insns = vi_st_budget = vi_st_irq = vi_st_mem = vi_st_trap = 0;
    memset(vi_st_stop, 0, sizeof(vi_st_stop));
}
#endif

/* register views on the shadow state (x86 numbering) */
#define VI_R16(n)  (*(USHORT *)&state._regs[(n)])
static BYTE *vi_r8p(unsigned n)
{
    return (n < 4) ? (BYTE *)&state._regs[n] : (BYTE *)&state._regs[n - 4] + 1;
}

static BOOL   vi_pm;                     /* this run is in protected mode */
static USHORT vi_cs_limit;               /* PM: last valid IP */
static DWORD  vi_ss_base;
static USHORT vi_ss_sel;
static BOOL   vi_ss_full;                /* PM: 64K expand-up, usable for data */
static USHORT vi_ss_lo, vi_ss_hi;        /* valid SP offsets (stack ops) */

/* SS for stack ops (PUSH/POP/CALL/RET).  Protected mode also accepts a
 * short or expand-down 16-bit stack (DOS extenders use both); the valid SP
 * range is kept in vi_ss_lo..vi_ss_hi and STK_CHECK_* stay inside it.  A
 * 32-bit (B=1) stack uses ESP and is left to the CPU. */
static DWORD vi_get_stack_base(void)
{
    vi_ss_base = (DWORD)state._ss.base;
    vi_ss_sel  = state._ss.selector;
    vi_ss_lo = 0; vi_ss_hi = 0xFFFF; vi_ss_full = TRUE;
    if (vi_pm) {
        if (state._ss.operand_size || !state._ss.present)
            return 0xFFFFFFFF;
        if (state._ss.type & 0x4) {                     /* expand-down */
            if (state._ss.limit >= 0xFFFFu) return 0xFFFFFFFF;
            vi_ss_lo = (USHORT)(state._ss.limit + 1);
            vi_ss_full = FALSE;
        } else if (state._ss.limit < 0xFFFFu) {
            vi_ss_hi = (USHORT)state._ss.limit;
            vi_ss_full = FALSE;
        }
    }
    return vi_ss_base;
}

/* SS as a data segment ([BP] addressing, SS: override, MOV r/m,SS): an
 * expand-up one, like DS/ES (vi_pm_seg_ok); the offset is checked against
 * its limit, vi_ss_hi.  Expand-down stays with the CPU. */
static DWORD vi_get_ss_base(void)
{
    DWORD b = vi_get_stack_base();
    return (b == 0xFFFFFFFF || vi_ss_lo != 0) ? 0xFFFFFFFF : b;
}

/* real-mode data segment load into the state (SET_REGS pushes it) */
static void vi_set_seg(segment_desc_t *s, USHORT sel)
{
    s->selector = sel;
    s->base     = (uint64)sel << 4;
}

#ifndef LDT_SIZE
#define LDT_SIZE 0x1FFF                   /* inc/dpmi.h */
#endif
static BOOL  vi_io_ok;                    /* PM: CPL <= IOPL, IN/OUT/CLI/STI allowed */
static DWORD vi_ram_page = 0xFFFFFFFFu;   /* last extended page seen as RAM */
extern half_word sas_memory_type(ULONG addr);   /* sas.c */
#define VI_SAS_RAM 0                      /* SAS_RAM in both sas.h variants */

/* A 16-bit protected-mode data segment the interpreter can address like a
 * real-mode one: present, writable data, not expand-down, a full 64K limit
 * (so every 16-bit offset is inside it and the wrap rules are the same). */
static BOOL vi_pm_seg_ok(const segment_desc_t *s)
{
    return s->present && s->desc && !(s->type & 0x8) && (s->type & 0x2) &&
           !(s->type & 0x4);
}

/* last valid 16-bit offset of a data segment vi_pm_seg_ok accepted: every
 * access checks against it.  Borland Pascal DPMI programs (Jazz Jackrabbit)
 * size their data and buffer segments exactly; requiring a 64K limit kept
 * the interpreter out of them and cost one VM exit per trapped VRAM access. */
static USHORT vi_seg_lim16(const segment_desc_t *s)
{
    return (s->limit >= 0xFFFFu) ? 0xFFFF : (USHORT)s->limit;
}

/* Run in protected mode only for 16-bit code without paging whose DS and ES
 * pass vi_pm_seg_ok (SS is checked when first used, vi_get_stack_base). */
static BOOL vi_pm_entry_ok(void)
{
    unsigned cpl, iopl;

    if ((state._cr0 & 0x80000000u) || state._cs.operand_size)
        return FALSE;
    if (!vi_pm_seg_ok(&state._ds) || !vi_pm_seg_ok(&state._es))
        return FALSE;
    cpl  = state._cs.selector & 3u;
    iopl = (unsigned)((state._eflags >> 12) & 3u);
    vi_io_ok = cpl <= iopl;
    return TRUE;
}

/* Protected mode: load DS/ES from an LDT or GDT selector the way the CPU
 * would, for descriptors vi_pm_seg_ok accepts (anything else -- null
 * selector, code, read-only, expand-down, short limit, privilege -- returns
 * FALSE and the caller stops so the CPU does it).  The LDT is DOSX's table in
 * VDM memory (Ldt, dpmi32 DpmiPassTableAddress), which is what the guest's
 * LDTR points at; the GDT (DOSX's own segments, e.g. 0058h/0060h) is read at
 * GDTR's base -- no paging, so linear == VDM memory.  Sets the descriptor's
 * accessed bit like the CPU. */
static BOOL vi_pm_seg_load(USHORT sel, segment_desc_t *out)
{
    LDT_ENTRY *e;
    DWORD      limit, gbase = (DWORD)state._gdt.base;

    if (sel < 4u)
        return FALSE;
    if (!(sel & 4u)) {
        if ((DWORD)(sel | 7u) > (DWORD)state._gdt.limit ||
            gbase + (sel & ~7u) + 8u > (DWORD)VdmSize ||
            gbase + (sel & ~7u) < gbase)
            return FALSE;
        e = (LDT_ENTRY *)((BYTE *)Start_of_M_area + gbase + (sel & ~7u));
    } else {
        if (Ldt == NULL || (sel >> 3) >= LDT_SIZE)
            return FALSE;
        e = &Ldt[sel >> 3];
    }
    limit = (DWORD)e->LimitLow | ((DWORD)e->HighWord.Bits.LimitHi << 16);
    if (e->HighWord.Bits.Granularity)
        limit = (limit << 12) | 0xFFFu;
    memset(out, 0, sizeof(*out));
    out->selector     = sel;
    out->base         = (DWORD)e->BaseLow | ((DWORD)e->HighWord.Bytes.BaseMid << 16) |
                        ((DWORD)e->HighWord.Bytes.BaseHi << 24);
    out->limit        = limit;
    out->type         = (e->HighWord.Bits.Type & 0xFu) | 1u;   /* accessed */
    out->desc         = (e->HighWord.Bits.Type >> 4) & 1u;
    out->dpl          = e->HighWord.Bits.Dpl;
    out->present      = e->HighWord.Bits.Pres;
    out->available    = e->HighWord.Bits.Sys;
    out->operand_size = e->HighWord.Bits.Default_Big;
    out->granularity  = e->HighWord.Bits.Granularity;
    if (!vi_pm_seg_ok(out) || out->dpl < (sel & 3u) ||
        out->dpl < (state._cs.selector & 3u))
        return FALSE;
    e->HighWord.Bits.Type |= 1;
    return TRUE;
}

/* memory: 0 = not allowed, 1 = RAM, 2 = VRAM */
static int vi_mem_kind(DWORD lin, int sz)
{
    DWORD end = lin + (DWORD)sz - 1;
    if (end < 0xA0000u)
        return 1;
    /* Extended memory a DPMI client (WPS) keeps its buffers and code in:
     * plain RAM where NTVDM connected it (the host arena below VdmSize is
     * committed, the guest-physical mapping points at the same bytes). */
    if (lin >= 0x100000u && end >= lin && end < (DWORD)VdmSize) {
        if ((lin >> 12) == vi_ram_page && (end >> 12) == vi_ram_page)
            return 1;
        if (sas_memory_type(lin) == VI_SAS_RAM && sas_memory_type(end) == VI_SAS_RAM) {
            if ((lin >> 12) == (end >> 12)) vi_ram_page = lin >> 12;
            return 1;
        }
        return 0;
    }
    /* After a port I/O exit the aperture may be flat: the guest's view is the
     * flat copy then, which only haxm_sync_vram() reconciles -- leave VRAM
     * accesses to the guest. */
    if (vi_io_mode && !haxm_vram_is_trapped())
        return 0;
    if (lin >= 0xA0000u && end <= 0xBFFFFu &&
        ((lin >= (DWORD)gvi_pc_low_regen && end <= (DWORD)gvi_pc_high_regen) ||
         haxm_vram_is_trapped()))
        return 2;   /* trapped: the exit path sends all of A0000-BFFFF here too */
    return 0;
}
static DWORD vi_rd(DWORD lin, int sz, int kind)
{
    if (kind == 2) return (sz == 1) ? sas_PR8(lin) : sas_PR16(lin);
    {
        const BYTE *p = (const BYTE *)Start_of_M_area + lin;
        return (sz == 1) ? p[0] : (DWORD)(*(const USHORT *)p);
    }
}
static void vi_wr(DWORD lin, int sz, DWORD v, int kind)
{
    if (kind == 2) { if (sz == 1) sas_PW8(lin, (BYTE)v); else sas_PW16(lin, (WORD)v); return; }
    {
        BYTE *p = (BYTE *)Start_of_M_area + lin;
        if (sz == 1) p[0] = (BYTE)v; else *(USHORT *)p = (USHORT)v;
    }
}

/* port I/O through the device emulation, as the I/O fast path does (VGA
 * ports sync the flat aperture first) */
static DWORD vi_port_in(USHORT port, int sz)
{
    half_word b = 0;
    word      w = 0;
    if (port == 0x3DA || port == 0x3BA)      /* see haxm_sync_vram_1ms */
        haxm_sync_vram_1ms();
    else if (port_needs_vram_sync(port))
        haxm_sync_vram();
    if (sz == 1) { inb(port, &b); return b; }
    inw(port, &w);
    return w;
}
static void vi_port_out(USHORT port, int sz, DWORD v)
{
    if (port_needs_vram_sync(port))
        haxm_sync_vram();
    if (sz == 1) outb(port, (half_word)v);
    else         outw(port, (word)v);
}

static int vi_cond(int cc, DWORD f)
{
    int cf = (f & 0x001) != 0, pf = (f & 0x004) != 0, zf = (f & 0x040) != 0,
        sf = (f & 0x080) != 0, of = (f & 0x800) != 0, r;
    switch (cc >> 1) {
    case 0:  r = of; break;
    case 1:  r = cf; break;
    case 2:  r = zf; break;
    case 3:  r = cf || zf; break;
    case 4:  r = sf; break;
    case 5:  r = pf; break;
    case 6:  r = sf != of; break;
    default: r = zf || (sf != of); break;
    }
    return (cc & 1) ? !r : r;
}

/* shift/rotate group 2 (/0 ROL /1 ROR /2 RCL /3 RCR /4 SHL /5 SHR /6 SAL
 * /7 SAR).  Always returns TRUE. */
static BOOL vi_shift(int op, DWORD *val, unsigned cnt, int sz, DWORD *ef)
{
    DWORD  bits = sz * 8, mask = (sz == 1) ? 0xFFu : 0xFFFFu, sign = (sz == 1) ? 0x80u : 0x8000u;
    DWORD  v = *val & mask, f = *ef;
    int    cf = 0, of;

    cnt &= 0x1F;
    if (!cnt) return TRUE;
    if (op == 2 || op == 3) {           /* RCL / RCR: rotate through CF */
        unsigned c = cnt % (bits + 1), i;
        cf = f & 1;
        for (i = 0; i < c; i++) {
            if (op == 2) { int nc = (v & sign) != 0; v = ((v << 1) | (DWORD)cf) & mask; cf = nc; }
            else         { int nc = v & 1; v = (v >> 1) | (cf ? sign : 0); cf = nc; }
        }
        if (!c) return TRUE;            /* count multiple of width+1: no change */
        of = (op == 2) ? (((v & sign) != 0) ^ cf)
                       : (((v & sign) != 0) ^ ((v & (sign >> 1)) != 0));
        f = (f & ~0x801u) | (cf ? 1u : 0) | (of ? 0x800u : 0);
        *val = v; *ef = f;
        return TRUE;
    }
    switch (op) {
    case 0: { unsigned c = cnt % bits; v = ((v << c) | (v >> ((bits - c) % bits))) & mask;
              cf = v & 1; of = ((v & sign) != 0) ^ cf;
              f = (f & ~0x801u) | (cf ? 1u : 0) | (of ? 0x800u : 0); *val = v; *ef = f; return TRUE; }
    case 1: { unsigned c = cnt % bits; v = ((v >> c) | (v << ((bits - c) % bits))) & mask;
              cf = (v & sign) != 0; of = ((v & sign) != 0) ^ ((v & (sign >> 1)) != 0);
              f = (f & ~0x801u) | (cf ? 1u : 0) | (of ? 0x800u : 0); *val = v; *ef = f; return TRUE; }
    case 4: case 6:
        cf = (cnt <= bits) ? ((v >> (bits - cnt)) & 1) : 0;
        v = (cnt < 32) ? (v << cnt) & mask : 0;
        of = ((v & sign) != 0) ^ cf;
        break;
    case 5:
        cf = (cnt <= bits) ? ((v >> (cnt - 1)) & 1) : 0;
        of = (v & sign) != 0;
        v = (cnt < 32) ? (v >> cnt) : 0;
        break;
    default: /* 7 SAR */
        { LONG sv = (sz == 1) ? (LONG)(signed char)v : (LONG)(short)v;
          unsigned c = cnt > bits ? bits : cnt;
          cf = (sv >> (c - 1)) & 1; sv >>= c; v = (DWORD)sv & mask; of = 0; }
        break;
    }
    f &= ~(0x1u | 0x4u | 0x40u | 0x80u | 0x800u);
    if (cf) f |= 0x1u;
    if (of) f |= 0x800u;
    if (v == 0) f |= 0x40u;
    if (v & sign) f |= 0x80u;
    if (byte_parity(v)) f |= 0x4u;
    *val = v; *ef = f;
    return TRUE;
}

/* Run the guest from the shadow state's CS:IP.  Returns the number of
 * instructions executed (0 = none, nothing touched). */
#define VI_SEGSTOP(mr, sel) goto stop_op
#define VI_0FSTOP(o) goto stop_op
/* FS/GS load (MOV Sreg / POP): like DS/ES.  A null selector is legal in
 * protected mode (it only faults when used): load it and mark the register
 * unusable for overrides. */
static BOOL vi_seg_load_fsgs(BOOL isfs, USHORT sel, segment_desc_t *pm_fs, segment_desc_t *pm_gs,
                             USHORT *fs_sel, USHORT *gs_sel, DWORD *fs, DWORD *gs,
                             USHORT *fs_lim, USHORT *gs_lim, BOOL *fs_ok, BOOL *gs_ok, int *dirty)
{
    segment_desc_t d;
    BOOL ok = TRUE;

    memset(&d, 0, sizeof(d));
    if (vi_pm) {
        if (sel < 4u) {
            d.selector = sel;
            ok = FALSE;
        } else if (!vi_pm_seg_load(sel, &d))
            return FALSE;
    } else {
        d.selector = sel;
        d.base = (uint64)sel << 4;
        d.limit = 0xFFFF;
    }
    if (isfs) {
        *pm_fs = d; *fs_sel = sel; *fs = (DWORD)d.base;
        *fs_lim = vi_pm ? vi_seg_lim16(&d) : 0xFFFF; *fs_ok = ok; *dirty |= 8;
    } else {
        *pm_gs = d; *gs_sel = sel; *gs = (DWORD)d.base;
        *gs_lim = vi_pm ? vi_seg_lim16(&d) : 0xFFFF; *gs_ok = ok; *dirty |= 16;
    }
    return TRUE;
}

static ULONG vram_interp_run(void)
{
    const BYTE *M = (const BYTE *)Start_of_M_area;
    DWORD cs = (DWORD)state._cs.base, ds = (DWORD)state._ds.base, es = (DWORD)state._es.base;
    USHORT ip = (USHORT)state._eip;
    DWORD ef = state._eflags;
    ULONG n = 0;
    USHORT ds_sel = state._ds.selector, es_sel = state._es.selector;
    USHORT ds_lim = 0xFFFF, es_lim = 0xFFFF;    /* PM: last valid offset */
    USHORT cs_sel = state._cs.selector;
    int    seg_dirty = 0;               /* 1 = DS, 2 = ES, 4 = CS, 8 = FS, 16 = GS changed */
    segment_desc_t pm_ds, pm_es;        /* PM: DS/ES loaded during the run */
    segment_desc_t pm_fs, pm_gs;        /* PM: FS/GS loaded during the run */
    USHORT fs_sel = state._fs.selector, gs_sel = state._gs.selector;
    DWORD  fs = (DWORD)state._fs.base, gs = (DWORD)state._gs.base;
    USHORT fs_lim = 0xFFFF, gs_lim = 0xFFFF;
    BOOL   fs_ok, gs_ok;                /* usable as a data segment override */
    int    shadow = 0;                  /* STI: no interrupt before the next insn */
    USHORT sti_ip = 0;                  /* where that STI was, to undo it */
    DWORD  sti_if = 0;                  /* IF before it */

    vi_pm = (state._cr0 & 1u) != 0;
    vi_ram_page = 0xFFFFFFFFu;          /* memory may have been (dis)connected */
    if (vi_pm && (ef & 0x20000u))       /* V86: IOPL-sensitive, not real mode */
        return 0;
    vi_cs_limit = 0xFFFF;
    if (vi_pm) {
        if (!vi_pm_entry_ok())
            return 0;
        ds_lim = vi_seg_lim16(&state._ds);
        fs_lim = vi_seg_lim16(&state._fs);
        gs_lim = vi_seg_lim16(&state._gs);
        es_lim = vi_seg_lim16(&state._es);
        if (state._cs.limit < 0xFFFFu)
            vi_cs_limit = (USHORT)state._cs.limit;
    }
    if (GLOBAL_nanoDebugControl & VI_DEBUG_ENABLED)
        return 0;
    fs_ok = state._fs.present && (!vi_pm || vi_pm_seg_ok(&state._fs));
    gs_ok = state._gs.present && (!vi_pm || vi_pm_seg_ok(&state._gs));
    vi_get_stack_base();
    if (ef & 0x100u)                    /* TF: leave single-stepping alone */
        return 0;

    while (n < VI_BUDGET) {
        USHORT ip0 = ip;
        DWORD  seg = 0xFFFFFFFF;        /* override */
        USHORT seglim = 0xFFFF;         /* its last valid offset */
        USHORT ea_off = 0, ea_lim = 0xFFFF;   /* MODRM_DECODE: offset, limit */
        int    rep = 0, sh = shadow;
        BYTE   op;
        DWORD  lin;

        shadow = 0;
        /* Stop for a pending interrupt only when the guest can take it: with
         * IF clear (inside an INT handler, e.g. spdos drawing from INT 10h)
         * stopping just costs one VM exit per instruction until the STI. */
        if (!sh && (ef & 0x200u) && (*pNtVDMState & VDM_INTERRUPT_PENDING)) {
#if HAXM_VRAM_INTERP_STATS
            vi_st_irq++;
#endif
            break;
        }
        /* prefixes */
        for (;;) {
            if (cs + ip >= 0xA0000u &&
                (!vi_pm || vi_mem_kind(cs + ip, 16) != 1)) goto stop_mem;
            if (vi_cs_limit != 0xFFFF && (ip > vi_cs_limit || vi_cs_limit - ip < 15u))
                goto stop_op;               /* too close to a short PM CS limit */
            op = M[cs + ip];
            if (op == 0x26) { seg = es; seglim = es_lim; ip++; continue; }
            if (op == 0x2E) { seg = cs; seglim = vi_cs_limit; ip++; continue; }
            if (op == 0x36) { seg = vi_get_ss_base(); if (seg == 0xFFFFFFFF) goto stop_op; seglim = vi_ss_hi; ip++; continue; }
            if (op == 0x3E) { seg = ds; seglim = ds_lim; ip++; continue; }
            if (op == 0x64) { if (!fs_ok) goto stop_op; seg = fs; seglim = fs_lim; ip++; continue; }  /* Borland Pascal 386 code */
            if (op == 0x65) { if (!gs_ok) goto stop_op; seg = gs; seglim = gs_lim; ip++; continue; }
            if (op == 0xF3) { rep = 1; ip++; continue; }
            if (op == 0xF2) { rep = 2; ip++; continue; }   /* REPNE: = REP for MOVS/STOS/LODS */
            break;
        }
        ip++;

#define FETCH8()   (M[cs + (USHORT)(ip++)])
#define FETCH16()  (ip += 2, (USHORT)(M[cs + (USHORT)(ip - 2)] | (M[cs + (USHORT)(ip - 1)] << 8)))
        /* stack: SS:SP must be plain RAM, no wrap */
#define STK_CHECK_PUSH()                                                       \
        do { DWORD sb_ = vi_get_stack_base(); USHORT sp_ = (USHORT)(VI_R16(4) - 2); \
             if (sb_ == 0xFFFFFFFF) goto stop_mem;                               \
             if (sp_ == 0xFFFF || sp_ < vi_ss_lo || sp_ + 1u > vi_ss_hi ||        \
                 vi_mem_kind(sb_ + sp_, 2) != 1) goto stop_mem; } while (0)
#define STK_CHECK_POP(k)                                                       \
        do { DWORD sb_ = vi_get_stack_base(); USHORT sp_ = (USHORT)(VI_R16(4) + 2 * (k)); \
             if (sb_ == 0xFFFFFFFF) goto stop_mem;                               \
             if (VI_R16(4) > (USHORT)(0xFFFE - 2 * (k)) || VI_R16(4) < vi_ss_lo || \
                 sp_ + 1u > vi_ss_hi ||                                           \
                 vi_mem_kind(sb_ + VI_R16(4), 2 * (k) + 2) != 1) goto stop_mem; } while (0)
#define PUSH16(v)  do { USHORT v_ = (USHORT)(v); VI_R16(4) = (USHORT)(VI_R16(4) - 2); \
                        *(USHORT *)((BYTE *)Start_of_M_area + vi_ss_base + VI_R16(4)) = v_; } while (0)
#define POP16()    (VI_R16(4) = (USHORT)(VI_R16(4) + 2), \
                    *(const USHORT *)((const BYTE *)Start_of_M_area + vi_ss_base + (USHORT)(VI_R16(4) - 2)))

        /* ---- decode a ModRM operand: sets mreg, isreg/rm or ea lin ---- */
#define MODRM_DECODE()                                                         \
        do {                                                                   \
            BYTE mm = FETCH8();                                                \
            mod = mm >> 6; mreg = (mm >> 3) & 7; rm = mm & 7;                  \
            if (mod == 3) { isreg = 1; }                                       \
            else {                                                             \
                USHORT off = 0, dlim = ds_lim; DWORD dseg = ds; int bpbase = 0; \
                isreg = 0;                                                     \
                switch (rm) {                                                  \
                case 0: off = VI_R16(3) + VI_R16(6); break;                    \
                case 1: off = VI_R16(3) + VI_R16(7); break;                    \
                case 2: off = VI_R16(5) + VI_R16(6); bpbase = 1; break;        \
                case 3: off = VI_R16(5) + VI_R16(7); bpbase = 1; break;        \
                case 4: off = VI_R16(6); break;                                \
                case 5: off = VI_R16(7); break;                                \
                case 6: if (mod == 0) off = 0; else { off = VI_R16(5); bpbase = 1; } break; \
                default: off = VI_R16(3); break;                               \
                }                                                              \
                if (mod == 0 && rm == 6) off = FETCH16();                      \
                else if (mod == 1) off = (USHORT)(off + (signed char)FETCH8()); \
                else if (mod == 2) off = (USHORT)(off + FETCH16());            \
                if (seg != 0xFFFFFFFF) { dseg = seg; dlim = seglim; }          \
                else if (bpbase) { dseg = vi_get_ss_base(); if (dseg == 0xFFFFFFFF) goto stop_op; dlim = vi_ss_hi; } \
                ea = dseg + off;                                               \
                ea_off = off; ea_lim = dlim;                                   \
                /* a word must fit below the limit; no segment wrap */         \
                if (off >= dlim) goto stop_mem;                                \
            }                                                                  \
        } while (0)

        /* Protected mode: far transfers need descriptor tables -- leave them
         * to the CPU; port I/O and CLI/STI only when CPL <= IOPL (otherwise
         * they fault or are I/O-bitmap checked). */
        if (vi_pm) {
            switch (op) {
            case 0x9A: case 0xEA: case 0xCA: case 0xCB:
            case 0x9C: case 0x9D: case 0xCF:    /* PUSHF/POPF/IRET: IOPL, frames */
                goto stop_op;
            case 0xE4: case 0xE5: case 0xE6: case 0xE7:
            case 0xEC: case 0xED: case 0xEE: case 0xEF:
            case 0x6E: case 0x6F:
            case 0xFA: case 0xFB:
                if (!vi_io_ok) goto stop_op;
                break;
            }
        }

        {
            int    mod, mreg, rm, isreg, sz, kind = 0;
            DWORD  ea = 0, a, b, r;

            switch (op) {

            /* ---- ALU r/m,reg / reg,r/m / acc,imm ---- */
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x38: case 0x39: case 0x3A: case 0x3B: {
                int alu = op >> 3, todir = op & 2;
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                b = (sz == 1) ? *vi_r8p(mreg) : VI_R16(mreg);
                if (todir) { DWORD t = a; a = b; b = t; }   /* reg is dest */
                r = alu_compute(alu, a, b, sz, &ef);
                if (alu != ALU_CMP) {
                    if (todir) { if (sz == 1) *vi_r8p(mreg) = (BYTE)r; else VI_R16(mreg) = (USHORT)r; }
                    else if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)r; else VI_R16(rm) = (USHORT)r; }
                    else vi_wr(ea, sz, r, kind);
                }
                break;
            }
            case 0x04: case 0x05: case 0x0C: case 0x0D: case 0x14: case 0x15: case 0x1C: case 0x1D:
            case 0x24: case 0x25: case 0x2C: case 0x2D: case 0x34: case 0x35: case 0x3C: case 0x3D: {
                int alu = op >> 3;
                sz = (op & 1) ? 2 : 1;
                b = (sz == 1) ? FETCH8() : FETCH16();
                a = (sz == 1) ? *vi_r8p(0) : VI_R16(0);
                r = alu_compute(alu, a, b, sz, &ef);
                if (alu != ALU_CMP) { if (sz == 1) *vi_r8p(0) = (BYTE)r; else VI_R16(0) = (USHORT)r; }
                break;
            }

            /* ---- INC/DEC r16 (CF preserved) ---- */
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                DWORD cf = ef & 1u;
                r = alu_compute((op < 0x48) ? ALU_ADD : ALU_SUB, VI_R16(op & 7), 1, 2, &ef);
                ef = (ef & ~1u) | cf;
                VI_R16(op & 7) = (USHORT)r;
                break;
            }

            /* ---- Jcc / JMP / LOOP / JCXZ ---- */
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
                signed char d = (signed char)FETCH8();
                if (vi_cond(op & 0xF, ef)) ip = (USHORT)(ip + d);
                break;
            }
            case 0xEB: { signed char d = (signed char)FETCH8(); ip = (USHORT)(ip + d); break; }
            case 0xE9: { USHORT d = FETCH16(); ip = (USHORT)(ip + d); break; }
            case 0xE0: case 0xE1: case 0xE2: {
                signed char d = (signed char)FETCH8();
                USHORT cx = (USHORT)(VI_R16(1) - 1);
                int zf = (ef & 0x40u) != 0, take;
                VI_R16(1) = cx;
                take = cx != 0 && (op == 0xE2 || (op == 0xE1 ? zf : !zf));
                if (take) ip = (USHORT)(ip + d);
                break;
            }
            case 0xE3: { signed char d = (signed char)FETCH8(); if (VI_R16(1) == 0) ip = (USHORT)(ip + d); break; }

            /* ---- group 1: r/m, imm ---- */
            case 0x80: case 0x81: case 0x82: case 0x83: {
                sz = (op == 0x81 || op == 0x83) ? 2 : 1;
                MODRM_DECODE();
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                b = (op == 0x81) ? FETCH16() : (op == 0x83) ? (DWORD)(USHORT)(short)(signed char)FETCH8() : FETCH8();
                a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                r = alu_compute(mreg, a, b, sz, &ef);
                if (mreg != ALU_CMP) {
                    if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)r; else VI_R16(rm) = (USHORT)r; }
                    else vi_wr(ea, sz, r, kind);
                }
                break;
            }

            /* ---- TEST / XCHG / MOV r/m,reg ---- */
            case 0x84: case 0x85: case 0x86: case 0x87:
            case 0x88: case 0x89: case 0x8A: case 0x8B: {
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                b = (sz == 1) ? *vi_r8p(mreg) : VI_R16(mreg);
                if (op <= 0x85) {
                    a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                    (void)alu_compute(ALU_TEST, a, b, sz, &ef);
                } else if (op <= 0x87) {
                    a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                    if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)b; else VI_R16(rm) = (USHORT)b; }
                    else vi_wr(ea, sz, b, kind);
                    if (sz == 1) *vi_r8p(mreg) = (BYTE)a; else VI_R16(mreg) = (USHORT)a;
                } else if (op <= 0x89) {        /* MOV r/m, reg */
                    if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)b; else VI_R16(rm) = (USHORT)b; }
                    else vi_wr(ea, sz, b, kind);
                } else {                        /* MOV reg, r/m */
                    a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                    if (sz == 1) *vi_r8p(mreg) = (BYTE)a; else VI_R16(mreg) = (USHORT)a;
                }
                break;
            }
            case 0x8D: {                        /* LEA r16, m */
                MODRM_DECODE();
                if (isreg) goto stop_op;
                {   /* recompute the offset: ea = base + off */
                    DWORD base = (seg != 0xFFFFFFFF) ? seg
                               : ((rm == 2 || rm == 3 || (rm == 6 && mod != 0)) ? vi_get_ss_base() : ds);
                    VI_R16(mreg) = (USHORT)(ea - base);
                }
                break;
            }

            case 0x90: break;
            case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
                USHORT t = VI_R16(0); VI_R16(0) = VI_R16(op & 7); VI_R16(op & 7) = t; break;
            }
            case 0x98: VI_R16(0) = (USHORT)(short)(signed char)*vi_r8p(0); break;
            case 0x99: VI_R16(2) = (VI_R16(0) & 0x8000u) ? 0xFFFF : 0; break;

            /* ---- MOV acc <-> moffs ---- */
            case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
                USHORT off = FETCH16();
                sz = (op & 1) ? 2 : 1;
                if ((int)off > (int)((seg != 0xFFFFFFFF) ? seglim : ds_lim) - (sz - 1)) goto stop_mem;
                ea = ((seg != 0xFFFFFFFF) ? seg : ds) + off;
                if (!(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                if (op <= 0xA1) { a = vi_rd(ea, sz, kind); if (sz == 1) *vi_r8p(0) = (BYTE)a; else VI_R16(0) = (USHORT)a; }
                else vi_wr(ea, sz, (sz == 1) ? *vi_r8p(0) : VI_R16(0), kind);
                break;
            }

            /* ---- string ops (MOVS/STOS/LODS, REP for MOVS/STOS) ---- */
            /* ---- LES / LDS r16, m16:16 ---- */
            case 0xC4: case 0xC5: {
                USHORT off, sel;
                MODRM_DECODE();
                if (isreg || (!vi_pm && ea > 0xFFFFFu - 3) || (int)ea_off > (int)ea_lim - 3 ||
                    !(kind = vi_mem_kind(ea, 4))) goto stop_mem;
                off = (USHORT)vi_rd(ea, 2, kind);
                sel = (USHORT)vi_rd(ea + 2, 2, kind);
                if (vi_pm && !vi_pm_seg_load(sel, (op == 0xC4) ? &pm_es : &pm_ds)) goto stop_op;
                VI_R16(mreg) = off;
                if (op == 0xC4) { es_sel = sel; es = vi_pm ? (DWORD)pm_es.base : (DWORD)sel << 4; seg_dirty |= 2;
                                  es_lim = vi_pm ? vi_seg_lim16(&pm_es) : 0xFFFF; }
                else            { ds_sel = sel; ds = vi_pm ? (DWORD)pm_ds.base : (DWORD)sel << 4; seg_dirty |= 1;
                                  ds_lim = vi_pm ? vi_seg_lim16(&pm_ds) : 0xFFFF; }
                break;
            }

            case 0xA4: case 0xA5: case 0xAA: case 0xAB: case 0xAC: case 0xAD: {
                int    step;
                USHORT cnt;
                DWORD  sbase = (seg != 0xFFFFFFFF) ? seg : ds;
                int    slim  = (seg != 0xFFFFFFFF) ? seglim : ds_lim;
                sz   = (op & 1) ? 2 : 1;
                step = (ef & 0x400u) ? -sz : sz;
                if (rep && (op == 0xAC || op == 0xAD)) goto stop_op;
                cnt = rep ? VI_R16(1) : 1;
                while (cnt) {
                    USHORT si = VI_R16(6), di = VI_R16(7);
                    int ks = 0, kd = 0;
                    if (op <= 0xA5 || op >= 0xAC) {
                        if ((int)si > slim - (sz - 1) || !(ks = vi_mem_kind(sbase + si, sz))) goto stop_str;
                    }
                    if (op <= 0xAB) {
                        if ((int)di > (int)es_lim - (sz - 1) || !(kd = vi_mem_kind(es + di, sz))) goto stop_str;
                    }
                    if (op <= 0xA5) {
                        vi_wr(es + di, sz, vi_rd(sbase + si, sz, ks), kd);
                        VI_R16(6) = (USHORT)(si + step); VI_R16(7) = (USHORT)(di + step);
                    } else if (op <= 0xAB) {
                        vi_wr(es + di, sz, (sz == 1) ? *vi_r8p(0) : VI_R16(0), kd);
                        VI_R16(7) = (USHORT)(di + step);
                    } else {
                        a = vi_rd(sbase + si, sz, ks);
                        if (sz == 1) *vi_r8p(0) = (BYTE)a; else VI_R16(0) = (USHORT)a;
                        VI_R16(6) = (USHORT)(si + step);
                    }
                    cnt--;
                    if (rep) VI_R16(1) = cnt;
                    n++;
                    if (rep && cnt && (n >= VI_BUDGET || (*pNtVDMState & VDM_INTERRUPT_PENDING))) {
                        ip = ip0;               /* resume the REP natively */
                        goto out;
                    }
                }
                break;
            stop_str:
                /* first element not executable: if nothing done yet treat
                 * as a normal stop, else resume the REP at this element */
                ip = ip0;
                goto stop_mem_noip;
            }

            /* ---- OUTSB / OUTSW, also REP (palette uploads) ---- */
            case 0x6E: case 0x6F: {
                int    step;
                USHORT cnt, port = VI_R16(2);
                DWORD  sbase = (seg != 0xFFFFFFFF) ? seg : ds;
                int    slim  = (seg != 0xFFFFFFFF) ? seglim : ds_lim;
                sz   = (op & 1) ? 2 : 1;
                step = (ef & 0x400u) ? -sz : sz;
                cnt  = rep ? VI_R16(1) : 1;
                while (cnt) {
                    USHORT si = VI_R16(6);
                    int ks;
                    if ((int)si > slim - (sz - 1) || !(ks = vi_mem_kind(sbase + si, sz)))
                        goto stop_outs;
                    vi_port_out(port, sz, vi_rd(sbase + si, sz, ks));
                    vi_io_ops++;
                    VI_R16(6) = (USHORT)(si + step);
                    cnt--;
                    if (rep) VI_R16(1) = cnt;
                    n++;
                    if (port >= 0x3C0 && port <= 0x3CF && !(port >= 0x3C6 && port <= 0x3C9)) {
                        haxm_vram_reeval_trap();    /* as for OUT */
                        if (!haxm_vram_is_trapped()) {
                            if (rep && cnt) ip = ip0;
                            goto out;
                        }
                    }
                    if (rep && cnt && (n >= VI_BUDGET || (*pNtVDMState & VDM_INTERRUPT_PENDING))) {
                        ip = ip0;               /* resume the REP natively */
                        goto out;
                    }
                }
                break;
            stop_outs:
                ip = ip0;
                goto stop_mem_noip;
            }

            case 0xA8: case 0xA9: {
                sz = (op & 1) ? 2 : 1;
                b = (sz == 1) ? FETCH8() : FETCH16();
                (void)alu_compute(ALU_TEST, (sz == 1) ? *vi_r8p(0) : VI_R16(0), b, sz, &ef);
                break;
            }
            case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
                *vi_r8p(op & 7) = FETCH8(); break;
            case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                VI_R16(op & 7) = FETCH16(); break;

            case 0xC6: case 0xC7: {
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                if (mreg != 0) goto stop_op;
                b = (sz == 1) ? FETCH8() : FETCH16();
                if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)b; else VI_R16(rm) = (USHORT)b; }
                else { if (!(kind = vi_mem_kind(ea, sz))) goto stop_mem; vi_wr(ea, sz, b, kind); }
                break;
            }

            /* ---- shifts / rotates ---- */
            case 0xC0: case 0xC1:
            case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
                DWORD v; unsigned cnt;
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                cnt = (op <= 0xC1) ? FETCH8()                 /* 186+: imm8 count */
                    : (op <= 0xD1) ? 1 : *vi_r8p(1);
                cnt &= 0x1F;                              /* 286+: count mod 32 */
                if (!(cnt & 0x1F)) break;          /* count 0: no access, no flags */
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                v = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                (void)vi_shift(mreg, &v, cnt, sz, &ef);
                if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)v; else VI_R16(rm) = (USHORT)v; }
                else vi_wr(ea, sz, v, kind);
                break;
            }

            /* ---- port I/O ---- */
            case 0xE4: case 0xE5: case 0xEC: case 0xED: {
                USHORT port = (op <= 0xE5) ? FETCH8() : VI_R16(2);
                sz = (op & 1) ? 2 : 1;
                a = vi_port_in(port, sz);
                if (sz == 1) *vi_r8p(0) = (BYTE)a; else VI_R16(0) = (USHORT)a;
                vi_io_ops++;
                break;
            }
            case 0xE6: case 0xE7: case 0xEE: case 0xEF: {
                USHORT port = (op <= 0xE7) ? FETCH8() : VI_R16(2);
                sz = (op & 1) ? 2 : 1;
                vi_port_out(port, sz, (sz == 1) ? *vi_r8p(0) : VI_R16(0));
                vi_io_ops++;
                if (port >= 0x3C0 && port <= 0x3CF) {
                    haxm_vram_reeval_trap();
                    if (!haxm_vram_is_trapped()) {
                        n++;
#if HAXM_VRAM_INTERP_STATS
                        vi_st_trap++;
#endif
                        goto out;       /* aperture went flat: resume natively */
                    }
                }
                break;
            }

            /* ---- group 3 / 4 / 5 subsets ---- */
            case 0xF6: case 0xF7: {
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                if (mreg >= 4) {
                    /* MUL/IMUL/DIV/IDIV: CF/OF per spec for MUL/IMUL, other
                     * flags left as they were (architecturally undefined).
                     * A divide that would fault (#DE) is left to the guest. */
                    if (sz == 1) {
                        USHORT ax = VI_R16(0);
                        if (mreg == 4) {
                            ax = (USHORT)(*vi_r8p(0) * (BYTE)a);
                            ef = (ax & 0xFF00u) ? (ef | 0x801u) : (ef & ~0x801u);
                        } else if (mreg == 5) {
                            short pr = (short)((signed char)*vi_r8p(0) * (signed char)(BYTE)a);
                            ax = (USHORT)pr;
                            ef = (pr != (signed char)pr) ? (ef | 0x801u) : (ef & ~0x801u);
                        } else if (mreg == 6) {
                            USHORT q;
                            if (!(BYTE)a || (q = (USHORT)(ax / (BYTE)a)) > 0xFF) goto stop_op;
                            ax = (USHORT)(((ax % (BYTE)a) << 8) | q);
                        } else {
                            LONG dv = (short)ax, ds_ = (signed char)(BYTE)a, q;
                            if (!ds_) goto stop_op;
                            q = dv / ds_;
                            if (q < -128 || q > 127) goto stop_op;
                            ax = (USHORT)((((BYTE)(dv % ds_)) << 8) | (BYTE)q);
                        }
                        VI_R16(0) = ax;
                    } else {
                        DWORD dxax = ((DWORD)VI_R16(2) << 16) | VI_R16(0), res;
                        if (mreg == 4) {
                            res = (DWORD)VI_R16(0) * (USHORT)a;
                            ef = (res & 0xFFFF0000u) ? (ef | 0x801u) : (ef & ~0x801u);
                        } else if (mreg == 5) {
                            LONG pr = (LONG)(short)VI_R16(0) * (LONG)(short)(USHORT)a;
                            res = (DWORD)pr;
                            ef = (pr != (short)pr) ? (ef | 0x801u) : (ef & ~0x801u);
                        } else if (mreg == 6) {
                            DWORD q;
                            if (!(USHORT)a || (q = dxax / (USHORT)a) > 0xFFFFu) goto stop_op;
                            res = ((dxax % (USHORT)a) << 16) | q;
                        } else {
                            LONG dv = (LONG)dxax, ds_ = (short)(USHORT)a, q;
                            if (!ds_ || (dv == (LONG)0x80000000 && ds_ == -1)) goto stop_op;
                            q = dv / ds_;
                            if (q < -32768 || q > 32767) goto stop_op;
                            res = ((DWORD)(USHORT)(dv % ds_) << 16) | (USHORT)q;
                        }
                        VI_R16(0) = (USHORT)res;
                        VI_R16(2) = (USHORT)(res >> 16);
                    }
                    break;
                }
                if (mreg <= 1) {                /* TEST (/1 is an alias) */
                    b = (sz == 1) ? FETCH8() : FETCH16();
                    (void)alu_compute(ALU_TEST, a, b, sz, &ef);
                    break;
                }
                r = (mreg == 2) ? ~a : alu_compute(ALU_SUB, 0, a, sz, &ef);   /* NOT / NEG */
                if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)r; else VI_R16(rm) = (USHORT)r; }
                else vi_wr(ea, sz, r, kind);
                break;
            }
            case 0xFE: case 0xFF: {
                DWORD cf = ef & 1u;
                sz = (op & 1) ? 2 : 1;
                MODRM_DECODE();
                if (op == 0xFF && (mreg == 2 || mreg == 4 || mreg == 6)) {
                    USHORT t;
                    if (!isreg && !(kind = vi_mem_kind(ea, 2))) goto stop_mem;
                    if (mreg != 4) STK_CHECK_PUSH();
                    t = isreg ? VI_R16(rm) : (USHORT)vi_rd(ea, 2, kind);
                    if (mreg == 2)      { PUSH16(ip); ip = t; }
                    else if (mreg == 4) ip = t;
                    else                PUSH16(t);
                    break;
                }
                if (mreg > 1) goto stop_op;
                if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                r = alu_compute(mreg ? ALU_SUB : ALU_ADD, a, 1, sz, &ef);
                ef = (ef & ~1u) | cf;
                if (isreg) { if (sz == 1) *vi_r8p(rm) = (BYTE)r; else VI_R16(rm) = (USHORT)r; }
                else vi_wr(ea, sz, r, kind);
                break;
            }

            /* ---- interrupt flag ---- */
            case 0xFA: ef &= ~0x200u; break;
            case 0xFB:
                sti_if = ef & 0x200u; sti_ip = ip0;
                shadow = !sti_if;       /* shadow only when IF was clear */
                ef |= 0x200u;
                break;

            /* ---- stack ---- */
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
                STK_CHECK_PUSH(); { USHORT v = VI_R16(op & 7); PUSH16(v); } break;
            case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                STK_CHECK_POP(0); { USHORT v = POP16(); VI_R16(op & 7) = v; } break;
            case 0x68: case 0x6A: {                         /* PUSH imm16 / imm8 (186+) */
                USHORT v = (op == 0x68) ? FETCH16() : (USHORT)(short)(signed char)FETCH8();
                STK_CHECK_PUSH(); PUSH16(v); break;
            }
            case 0x60: {                                    /* PUSHA: AX CX DX BX SP BP SI DI */
                USHORT sp0 = VI_R16(4); DWORD sb_ = vi_get_stack_base(); int k;
                if (sb_ == 0xFFFFFFFF) goto stop_mem;
                if (sp0 < 16u || (USHORT)(sp0 - 16) < vi_ss_lo || sp0 - 1u > vi_ss_hi ||
                    vi_mem_kind(sb_ + (USHORT)(sp0 - 16), 16) != 1) goto stop_mem;
                for (k = 0; k < 8; k++) PUSH16((k == 4) ? sp0 : VI_R16(k));
                break;
            }
            case 0x61: {                                    /* POPA: DI SI BP (SP) BX DX CX AX */
                int k;
                STK_CHECK_POP(7);
                for (k = 7; k >= 0; k--) { USHORT v = POP16(); if (k != 4) VI_R16(k) = v; }
                break;
            }
            case 0x8F: {                                    /* POP r/m16 */
                USHORT v;
                STK_CHECK_POP(0);
                v = *(const USHORT *)((const BYTE *)Start_of_M_area + vi_ss_base + VI_R16(4));
                sz = 2;
                MODRM_DECODE();
                if (mreg != 0) goto stop_op;
                if (!isreg && !(kind = vi_mem_kind(ea, 2))) goto stop_mem;
                (void)POP16();
                if (isreg) VI_R16(rm) = v; else vi_wr(ea, 2, v, kind);
                break;
            }
            case 0x06: STK_CHECK_PUSH(); PUSH16(es_sel); break;
            case 0x0E: STK_CHECK_PUSH(); PUSH16(cs_sel); break;
            case 0x16: STK_CHECK_PUSH(); PUSH16(vi_ss_sel); break;
            case 0x1E: STK_CHECK_PUSH(); PUSH16(ds_sel); break;
            case 0x07: case 0x1F: {
                USHORT sv;
                STK_CHECK_POP(0);
                sv = *(const USHORT *)((const BYTE *)Start_of_M_area + vi_ss_base + VI_R16(4));
                if (vi_pm && !vi_pm_seg_load(sv, (op == 0x07) ? &pm_es : &pm_ds)) goto stop_op;
                (void)POP16();
                if (op == 0x07) { es_sel = sv; es = vi_pm ? (DWORD)pm_es.base : (DWORD)sv << 4; seg_dirty |= 2;
                                  es_lim = vi_pm ? vi_seg_lim16(&pm_es) : 0xFFFF; }
                else            { ds_sel = sv; ds = vi_pm ? (DWORD)pm_ds.base : (DWORD)sv << 4; seg_dirty |= 1;
                                  ds_lim = vi_pm ? vi_seg_lim16(&pm_ds) : 0xFFFF; }
                break;
            }

            /* ---- segment register moves (ES/DS loads only) ---- */
            case 0x8C: {
                USHORT sv;
                MODRM_DECODE();
                switch (mreg) {
                case 0: sv = es_sel; break;
                case 1: sv = cs_sel; break;
                case 2: if (vi_get_ss_base() == 0xFFFFFFFF) goto stop_op; sv = vi_ss_sel; break;
                case 3: sv = ds_sel; break;
                case 4: sv = fs_sel; break;
                case 5: sv = gs_sel; break;
                default: goto stop_op;
                }
                if (isreg) VI_R16(rm) = sv;
                else { if (!(kind = vi_mem_kind(ea, 2))) goto stop_mem; vi_wr(ea, 2, sv, kind); }
                break;
            }
            case 0x8E: {
                USHORT sv;
                MODRM_DECODE();
                if (mreg != 0 && mreg != 3 && mreg != 4 && mreg != 5) VI_SEGSTOP(mreg, 0xFF);
                if (isreg) sv = VI_R16(rm);
                else { if (!(kind = vi_mem_kind(ea, 2))) goto stop_mem; sv = (USHORT)vi_rd(ea, 2, kind); }
                if (mreg >= 4) {
                    if (vi_seg_load_fsgs(mreg == 4, sv, &pm_fs, &pm_gs, &fs_sel, &gs_sel, &fs, &gs,
                                         &fs_lim, &gs_lim, &fs_ok, &gs_ok, &seg_dirty)) break;
                    VI_SEGSTOP(mreg, sv);
                }
                if (vi_pm && !vi_pm_seg_load(sv, (mreg == 0) ? &pm_es : &pm_ds)) VI_SEGSTOP(mreg, sv);
                if (mreg == 0) { es_sel = sv; es = vi_pm ? (DWORD)pm_es.base : (DWORD)sv << 4; seg_dirty |= 2;
                                 es_lim = vi_pm ? vi_seg_lim16(&pm_es) : 0xFFFF; }
                else           { ds_sel = sv; ds = vi_pm ? (DWORD)pm_ds.base : (DWORD)sv << 4; seg_dirty |= 1;
                                 ds_lim = vi_pm ? vi_seg_lim16(&pm_ds) : 0xFFFF; }
                break;
            }

            /* ---- near CALL / RET ---- */
            case 0xE8: {
                USHORT d = FETCH16();
                STK_CHECK_PUSH(); PUSH16(ip); ip = (USHORT)(ip + d);
                break;
            }
            case 0xC3: STK_CHECK_POP(0); ip = POP16(); break;

            /* ---- far CALL / JMP / RETF (real mode: base = sel << 4) ---- */
            case 0x9A: {
                USHORT nip = FETCH16(), ncs = FETCH16();
                DWORD  sb_ = vi_get_ss_base();
                if (sb_ == 0xFFFFFFFF || VI_R16(4) < 4 ||
                    vi_mem_kind(sb_ + (USHORT)(VI_R16(4) - 4), 4) != 1) goto stop_mem;
                PUSH16(cs_sel); PUSH16(ip);
                cs_sel = ncs; cs = (DWORD)ncs << 4; ip = nip; seg_dirty |= 4;
                break;
            }
            case 0xEA: {
                USHORT nip = FETCH16(), ncs = FETCH16();
                cs_sel = ncs; cs = (DWORD)ncs << 4; ip = nip; seg_dirty |= 4;
                break;
            }
            case 0xCB: case 0xCA: {
                USHORT k = (op == 0xCA) ? FETCH16() : 0, nip, ncs;
                STK_CHECK_POP(1);
                nip = POP16(); ncs = POP16();
                VI_R16(4) = (USHORT)(VI_R16(4) + k);
                cs_sel = ncs; cs = (DWORD)ncs << 4; ip = nip; seg_dirty |= 4;
                break;
            }
            case 0xC2: {
                USHORT k = FETCH16();
                STK_CHECK_POP(0); ip = POP16(); VI_R16(4) = (USHORT)(VI_R16(4) + k);
                break;
            }

            /* ---- PUSHF / POPF / IRET (real mode only, see above) ---- */
            case 0x9C:
                STK_CHECK_PUSH(); PUSH16(ef);
                break;
            case 0x9D: {
                USHORT f_;
                STK_CHECK_POP(0); f_ = POP16();
                ef = (ef & 0xFFFF0000u) | (f_ & 0x7FD5u) | 2u;
                if (ef & 0x100u) { n++; goto out; }     /* TF: single-step natively */
                break;
            }
            case 0xCF: {
                /* ends the run: haxm_rm_irq_chain may deliver the next
                 * interrupt by hand right here */
                USHORT nip, ncs, f_;
                STK_CHECK_POP(2);
                nip = POP16(); ncs = POP16(); f_ = POP16();
                cs_sel = ncs; cs = (DWORD)ncs << 4; ip = nip; seg_dirty |= 4;
                ef = (ef & 0xFFFF0000u) | (f_ & 0x7FD5u) | 2u;
                vi_iret_done = TRUE;
                n++;
                goto out;
            }

            case 0x0F: {                        /* 386 two-byte opcodes, 16-bit operands */
                BYTE op2 = FETCH8();
                if (op2 >= 0x80 && op2 <= 0x8F) {           /* Jcc rel16 */
                    USHORT d = FETCH16();
                    if (vi_cond(op2 & 0xF, ef)) ip = (USHORT)(ip + d);
                    break;
                }
                if (op2 == 0xA0 || op2 == 0xA8) {           /* PUSH FS/GS */
                    STK_CHECK_PUSH();
                    PUSH16((op2 == 0xA0) ? fs_sel : gs_sel);
                    break;
                }
                if (op2 == 0xA1 || op2 == 0xA9) {           /* POP FS/GS */
                    USHORT sv;
                    STK_CHECK_POP(0);
                    sv = *(const USHORT *)((const BYTE *)Start_of_M_area + vi_ss_base + VI_R16(4));
                    if (!vi_seg_load_fsgs(op2 == 0xA1, sv, &pm_fs, &pm_gs, &fs_sel, &gs_sel, &fs, &gs,
                                          &fs_lim, &gs_lim, &fs_ok, &gs_ok, &seg_dirty)) goto stop_op;
                    (void)POP16();
                    break;
                }
                if (op2 == 0xB4 || op2 == 0xB5) {           /* LFS/LGS r16, m16:16 */
                    USHORT off, sel;
                    MODRM_DECODE();
                    if (isreg || (!vi_pm && ea > 0xFFFFFu - 3) || (int)ea_off > (int)ea_lim - 3 ||
                        !(kind = vi_mem_kind(ea, 4))) goto stop_mem;
                    off = (USHORT)vi_rd(ea, 2, kind);
                    sel = (USHORT)vi_rd(ea + 2, 2, kind);
                    if (!vi_seg_load_fsgs(op2 == 0xB4, sel, &pm_fs, &pm_gs, &fs_sel, &gs_sel, &fs, &gs,
                                          &fs_lim, &gs_lim, &fs_ok, &gs_ok, &seg_dirty)) goto stop_op;
                    VI_R16(mreg) = off;
                    break;
                }
                if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) {   /* MOVZX/MOVSX r16 */
                    sz = (op2 & 1) ? 2 : 1;
                    MODRM_DECODE();
                    if (!isreg && !(kind = vi_mem_kind(ea, sz))) goto stop_mem;
                    a = isreg ? ((sz == 1) ? *vi_r8p(rm) : VI_R16(rm)) : vi_rd(ea, sz, kind);
                    if (op2 == 0xBE) a = (USHORT)(short)(signed char)(BYTE)a;
                    VI_R16(mreg) = (USHORT)a;
                    break;
                }
                VI_0FSTOP(op2);
            }
            case 0xC8: {                        /* ENTER imm16, 0 */
                USHORT size = FETCH16(), sp_;
                if (FETCH8() != 0) goto stop_op;
                STK_CHECK_PUSH();
                PUSH16(VI_R16(5));
                sp_ = VI_R16(4);
                if (size > (USHORT)(sp_ - vi_ss_lo)) goto stop_mem;
                VI_R16(5) = sp_;
                VI_R16(4) = (USHORT)(sp_ - size);
                break;
            }
            case 0xC9: {                        /* LEAVE: SP = BP, POP BP */
                DWORD  sb_ = vi_get_stack_base();
                USHORT bp_ = VI_R16(5);
                if (sb_ == 0xFFFFFFFF || bp_ > 0xFFFE || bp_ < vi_ss_lo ||
                    bp_ + 1u > vi_ss_hi || vi_mem_kind(sb_ + bp_, 2) != 1) goto stop_mem;
                VI_R16(5) = *(const USHORT *)((const BYTE *)Start_of_M_area + sb_ + bp_);
                VI_R16(4) = (USHORT)(bp_ + 2);
                break;
            }
            case 0xF5: ef ^= 1u; break;
            case 0xF8: ef &= ~1u; break;
            case 0xF9: ef |= 1u; break;
            case 0xFC: ef &= ~0x400u; break;
            case 0xFD: ef |= 0x400u; break;

            default:
                goto stop_op;
            }
        }
        n++;
        continue;

    stop_op:
#if HAXM_VRAM_INTERP_STATS
        vi_st_stop[op]++;
#endif
        ip = ip0;
        goto stop_common;
    stop_mem:
        ip = ip0;
    stop_mem_noip:
#if HAXM_VRAM_INTERP_STATS
        vi_st_mem++;
#endif
    stop_common:
        /* Stopping right after an STI would let the VCPU inject before the
         * instruction it protects (e.g. STI; HLT): hand the STI back to the
         * guest instead.  It changed nothing but IF. */
        if (sh && ip == ip0) {
            ip = sti_ip;
            ef = (ef & ~0x200u) | sti_if;
            n--;
        }
        goto out;
    }
#if HAXM_VRAM_INTERP_STATS
    if (n >= VI_BUDGET) vi_st_budget++;
#endif

out:
#undef FETCH8
#undef FETCH16
#undef MODRM_DECODE
#undef STK_CHECK_PUSH
#undef STK_CHECK_POP
#undef PUSH16
#undef POP16
    if (n) {
        state._eip    = (state._eip & 0xFFFF0000u) | ip;
        state._eflags = ef;
        if (vi_pm) {                    /* SET_REGS pushes the full descriptors */
            if (seg_dirty & 1) state._ds = pm_ds;
            if (seg_dirty & 2) state._es = pm_es;
            if (seg_dirty & 8) state._fs = pm_fs;
            if (seg_dirty & 16) state._gs = pm_gs;
        } else {
            if (seg_dirty & 1) vi_set_seg(&state._ds, ds_sel);
            if (seg_dirty & 2) vi_set_seg(&state._es, es_sel);
            if (seg_dirty & 4) vi_set_seg(&state._cs, cs_sel);
            if (seg_dirty & 8) vi_set_seg(&state._fs, fs_sel);
            if (seg_dirty & 16) vi_set_seg(&state._gs, gs_sel);
        }
    }
#if HAXM_VRAM_INTERP_STATS
    vi_st_runs++;
    vi_st_insns += n;
    vi_stats_report();
#endif
    return n;
}

/* Fast real mode timer (g_TimerKeepBacklog: PIT > 2 kHz, IO-done driver):
 * run the interrupted handler in the interpreter, and when it IRETs with the
 * next interrupt already pending -- the kept tick backlog -- deliver that one
 * by hand (int.c RmDispatchHwIntByHand) and run its handler too, instead of
 * a VM entry, an interrupt-window exit, an injection and an I/O exit per
 * tick.  At 12 kHz that round trip cost more than the guest's own work and
 * left the main program a few percent of the CPU (Blues Brothers' intro: the
 * music played, the picture crawled).  Bounded, so the screen sync, the
 * delayed-IRQ poll and the heartbeat still get their turn.  Returns TRUE
 * when state was changed (dirty: changed before the call). */
#define VI_CHAIN_MAX 32
extern BOOL RmDispatchHwIntByHand(VOID);   /* int.c */

static BOOL haxm_rm_irq_chain(BOOL dirty)
{
    int k;

    for (k = 0; ; k++) {
        vi_iret_done = FALSE;
        if (vram_interp_run())
            dirty = TRUE;
        if (!vi_iret_done || k >= VI_CHAIN_MAX || !g_TimerKeepBacklog ||
            (state._cr0 & 1u) || !(state._eflags & 0x200u) ||
            !(*pNtVDMState & VDM_INT_HARDWARE))
            break;
        /* the IRET ended any STI / MOV SS shadow the last GET_REGS saw */
        state._interruptibility_state.sti_blocking = 0;
        state._interruptibility_state.movss_blocking = 0;
        if (!RmDispatchHwIntByHand())
            break;
        dirty = TRUE;
    }
    return dirty;
}
#endif /* HAXM_VRAM_INTERP */

/*
 * HLT with interrupts enabled: keep the guest halted until the 8259 really
 * hands out an interrupt (ica_intack), as a real CPU does, instead of
 * resuming after the HLT at once or ending the VDM.  Titus the Fox's
 * protection (E.Zmiro) does STI;HLT twice and relies on the second IRQ0
 * arriving through the timer vector it has just swapped in; resuming early
 * falls into its decoy decrypt loop.  Bail out if a hardware IRQ stays
 * pending for ~100 ms without being acked (stale interrupt shadow), and
 * when the VDM is told to stop.
 */
static void haxm_halt_until_interrupt(void)
{
    extern BOOL g_HltIrqAcked;      /* int.c */
    extern volatile int g_TimerForceIrq0;   /* timer.c */
    extern BOOL g_RmHwIntDispatched;
    DWORD bytes;                    /* HAXM_SET_REGS */
    int stuck = 0;

    g_HltIrqAcked = FALSE;
    g_TimerForceIrq0 = 1;           /* real IRQ0 even if INT 8 unhooked */
    for (;;) {
#if HAXM_DELAYED_IRQ_POLL
        host_DelayHwInterruptPoll();
#endif
        if (*pNtVDMState & VDM_INTERRUPT_PENDING) {
            DispatchInterrupts();
            if (g_RmHwIntDispatched) {
                g_RmHwIntDispatched = FALSE;
                HAXM_SET_REGS();
            }
        }
        if (g_HltIrqAcked || !ContinueExecution)
            break;
        if (*pNtVDMState & VDM_INT_HARDWARE) {
            if (++stuck >= 100)
                break;
        } else
            stuck = 0;
        Sleep(1);
    }
    g_TimerForceIrq0 = 0;
}

EXPORT
VOID
cpu_simulate(
    )

/*++

Routine Description:

    This routine causes the simulation of intel instructions to start.

Arguments:

Return Value:

    None.

--*/

{
    NTSTATUS Status;
    VDMEVENTINFO OldEventInfo;
    CONTEXT OldMonitorContext;
    DWORD bytes;
    PBYTE tmp;

#if DBG
    OutputDebugString("cpu_simulate()");
#endif

    if (tunnel->_exit_status == HAX_EXIT_STATECHANGE)
    {
        haxmvm_panic("hypervisor is panicked!!!");
    }

    OldEventInfo = VdmTib.EventInfo;
    OldMonitorContext = VdmTib.MonitorContext;

    /* Publish the VCPU thread id so cpu_interrupt() (called on worker threads)
     * knows not to kick from this thread itself. */
    g_cpu_simulate_tid = GetCurrentThreadId();
#if HAXM_DELAYED_IRQ_POLL
    if (g_irqpoll_thread == NULL) {
        DWORD tid;
        g_irqpoll_thread = CreateThread(NULL, 0, haxm_irqpoll_thread, NULL, 0, &tid);
    }
#endif

    ContinueExecution = TRUE;

    // Load Context into HAXM CPU
    if (!HAXM_SET_REGS())
        haxmvm_panic("HAXM cannot setup CPU state");


    while (ContinueExecution) {

        ASSERT(InterlockedIncrement(&NumTasks) == 0);

        /* Mark "running" BEFORE sampling the pending bit, so an IRQ raised by a
         * worker thread from here on is guaranteed to either (a) be seen by the
         * sample below and arm the interrupt window, or (b) trigger a KICKOFF in
         * cpu_interrupt() that bails us out on this (or the next) run.  Closing
         * the window the other way -- sample first, then mark running -- would
         * let an IRQ slip in between and stall an exit-less guest. */
        InterlockedExchange(&g_in_haxrun, 1);

        tunnel->request_interrupt_window = (*pNtVDMState & VDM_INTERRUPT_PENDING)?1:0;

        if (!DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_RUN, NULL, 0, NULL, 0, &bytes, NULL))
            haxmvm_panic("HAXM cannot run CPU");

        InterlockedExchange(&g_in_haxrun, 0);
        InterlockedExchange(&g_kick_pending, 0);    /* allow the next kick */
#if HAXM_DELAYED_IRQ_POLL
        host_DelayHwInterruptPoll();    /* release delayed IRQ lines that are due */
#endif

        ASSERT(InterlockedDecrement(&NumTasks) < 0);

#if HAXM_FASTMMIO_FASTPATH && (VIDEO_STRATEGY == 1)
        /* FAST_MMIO hot path: with the REP bulk fast path disabled,
         * hax_handle_fastmmio() needs only the io_buf (hft) -- not the guest
         * register file -- so skip the per-access GET_REGS, the DBG decode and
         * the per-exit video sync, and loop straight back.  This is the dominant
         * cost of the per-byte EGA VRAM trap (paddle erase, scrolling, fills).
         * A long pure-VRAM burst produces other exits rarely (timer IRQ etc.),
         * so still run the (internally rate-limited) sync every 256 accesses so
         * the screen keeps updating mid-burst.
         * (Disabled by default -- see HAXM_FASTMMIO_FASTPATH.  When off, these
         * exits fall through to the per-exit GET_REGS + sync + switch below,
         * which has cases for both FAST_MMIO and STRING_MMIO.) */
        if (tunnel->_exit_status == HAX_EXIT_FAST_MMIO)
        {
            hax_handle_fastmmio((struct hax_fastmmio *)iobuf);
#if HAXM_VRAM_INTERP
            /* Ask the driver to stop once it has finished this instruction,
             * so the code after it can run in vram_interp_run().  The mode
             * test (real mode, or 16-bit protected mode without paging) uses
             * the last fetched state (refreshed on every slow exit and every
             * MMIO_DONE); vram_interp_run re-checks it. */
            if (g_haxm_mmio_done_exit && haxm_vram_is_trapped() &&
                (!(state._cr0 & 1u) ||
                 (!(state._eflags & 0x20000u) && !state._cs.operand_size &&
                  !(state._cr0 & 0x80000000u)))) {
                tunnel->mmio_done_exit = 1;
                g_io_done_port = 0xFFFF;
            }
#endif
            if ((++g_fastmmio_burst & 0xFF) == 0)
                haxm_sync_vram();
            continue;
        }
#if HAXM_VRAM_INTERP
        /* The trapped instruction is finished, the guest not yet resumed:
         * continue it here while it keeps to simple real-mode code. */
        if (tunnel->_exit_status == HAX_EXIT_MMIO_DONE)
        {
            USHORT iop = g_io_done_port;    /* 0xFFFF: armed by a FAST_MMIO */

            g_io_done_port = 0xFFFF;
            vi_io_mode = iop != 0xFFFF;
            vi_io_ops = 0;
            if (DeviceIoControl(hVCPU, HAX_VCPU_GET_REGS, NULL, 0, &state, sizeof(state), &bytes, NULL) &&
                (vi_io_mode ? haxm_rm_irq_chain(FALSE) : vram_interp_run()) &&
                !HAXM_SET_REGS())
                haxmvm_panic("HAXM cannot set CPU state (VRAM interpreter)");
            if (vi_io_mode)
                io_done_result(iop, vi_io_ops);
            vi_io_mode = FALSE;
            continue;
        }
#endif
        /* Batched REP MOVS/STOS into VRAM: kernel already retired the insn, we
         * just move the data.  Like FAST_MMIO it needs only the io_buf. */
        if (tunnel->_exit_status == HAX_EXIT_STRING_MMIO)
        {
            hax_handle_string_mmio((struct hax_string_mmio *)iobuf);
            if ((++g_fastmmio_burst & 0xFF) == 0)
                haxm_sync_vram();
            continue;
        }
#endif

#if HAXM_IO_FASTPATH
        /* I/O hot path (independent of VIDEO_STRATEGY): handle the port from
         * tunnel->io + iobuf and loop straight back -- skip GET_REGS, the DBG
         * decode, SET_REGS and the per-exit sync (rate-limited instead).  Safe
         * because EventVdmIo()/EventVdmStringIo() never read or write `state`.
         * The 8259 heal is NOT needed here: it runs on the (frequent) interrupt
         * exits that still take the slow path below. */
        if (tunnel->_exit_status == HAX_EXIT_IO)
        {
            VdmTib.EventInfo.IoInfo.PortNumber = tunnel->io._port;
            VdmTib.EventInfo.IoInfo.Size       = tunnel->io._size;
            VdmTib.EventInfo.IoInfo.Read       = tunnel->io._direction == HAX_EXIT_IO_IN;
            if (tunnel->io._flags & 1)
                EventVdmStringIo();
            else
                EventVdmIo();
#if HAXM_IO_PROBE
            g_io_port_hits[tunnel->io._port & 0x3FF]++;
#endif
            /* UNCONDITIONAL sync (NOT rate-limited): DOOM's unchained Mode X
             * reconstructs planes from the flat aperture on each Sequencer
             * Map-Mask write (the hot port 0x3C5), so the sync must run on every
             * I/O exit -- exactly as the slow path does.  We still win by
             * skipping the GET_REGS + SET_REGS the slow path wraps it in. */
            haxm_sync_vram();
            continue;
        }
#endif

#if HAXM_IO_FASTPATH_NV
        /* Unified I/O fast-path: handle EVERY HAX_EXIT_IO from tunnel->io + iobuf
         * and loop straight back -- skip GET_REGS, the DBG decode and SET_REGS
         * (the 22% "REGS" wall-time was pure marshalling on these exits, per the
         * time profile).  Safe: EventVdmIo()/EventVdmStringIo() work purely from
         * io_buf, never `state` (the kernel write-backs the guest reg on resume).
         *
         * Correctness obligation the slow path used to provide:
         *   VIDEO ports (Map Mask 3C5 etc.): haxm_sync_vram() MUST run BEFORE
         *   EventVdmIo() applies the write -- the just-written plane has to be
         *   captured under the STILL-CURRENT Map Mask.  Applying the new
         *   selection first (the old global fast-path's order) mis-attributed
         *   the old plane's pixels to the new mask -> the historical garble.
         *   Non-video ports touch no aperture, so they need no sync.
         *
         * NOTE: the 8259 lost-EOI heal is deliberately NOT called here -- it must
         * see a FRESH guest CS (its wedge test is "CS pinned"), but the fast path
         * skips GET_REGS so `state` (getCS()) is stale.  The slow path covers all
         * wedges anyway: a wedge means an IRQ is pending, which makes the async
         * kick force a TIMER exit down the slow path where CS is fresh. */
        if (tunnel->_exit_status == HAX_EXIT_IO)
        {
            if ((tunnel->io._port == 0x3DA || tunnel->io._port == 0x3BA) &&
                tunnel->io._direction == HAX_EXIT_IO_IN)
                haxm_sync_vram_1ms();       /* status read: see haxm_sync_vram_1ms */
            else if (port_needs_vram_sync(tunnel->io._port))
                haxm_sync_vram();
            VdmTib.EventInfo.IoInfo.PortNumber = tunnel->io._port;
            VdmTib.EventInfo.IoInfo.Size       = tunnel->io._size;
            VdmTib.EventInfo.IoInfo.Read       = tunnel->io._direction == HAX_EXIT_IO_IN;
            if (tunnel->io._flags & 1)
                EventVdmStringIo();
            else
                EventVdmIo();
            HAXM_VGA_IO_DONE(tunnel->io._port, tunnel->io._direction);
#if HAXM_ADLIB_DELAY_COLLAPSE
            if (!(tunnel->io._flags & 1) && tunnel->io._size == 1 &&
                tunnel->io._direction == HAX_EXIT_IO_IN &&
                (tunnel->io._port == 0x388 || tunnel->io._port == 0x38A ||
                 SbIsFmStatusPort((WORD)tunnel->io._port)))
                haxm_adlib_delay_collapse();
#endif
#if HAXM_VRAM_INTERP
            /* continue the guest code after this instruction in user mode
             * (see io_done_want); the mode test uses the last fetched state,
             * vram_interp_run re-checks it */
            if (g_haxm_io_done_exit && !(tunnel->io._flags & 1) &&
                (!(state._cr0 & 1u) ||
                 (!(state._eflags & 0x20000u) && !state._cs.operand_size &&
                  !(state._cr0 & 0x80000000u))) &&
                io_done_want(tunnel->io._port)) {
                tunnel->mmio_done_exit = 1;
                g_io_done_port = tunnel->io._port;
            }
            /* String OUT: the driver completed the instruction at the exit
             * (RIP/RSI/RCX advanced, the next run has nothing left to do for
             * it -- HAXM handle_string_io/handle_io_post, KVM's emulator
             * likewise), so continue the guest code right here, with any
             * driver.  Tubular Worlds' palette upload is 768 single OUTSB
             * (outsb/outsb/outsb/dec cl/jnz), one exit each, every frame of
             * a fade.  Same credit as io_done_want. */
            if ((tunnel->io._flags & 1) &&
                tunnel->io._direction == HAX_EXIT_IO_OUT &&
                io_done_want(tunnel->io._port) &&
                DeviceIoControl(hVCPU, HAX_VCPU_GET_REGS, NULL, 0, &state, sizeof(state), &bytes, NULL)) {
                USHORT iop = tunnel->io._port;

                vi_io_mode = TRUE;
                vi_io_ops = 0;
                if ((!(state._cr0 & 1u) ||
                     (!(state._eflags & 0x20000u) && !state._cs.operand_size &&
                      !(state._cr0 & 0x80000000u))) &&
                    vram_interp_run() &&
                    !HAXM_SET_REGS())
                    haxmvm_panic("HAXM cannot set CPU state (string OUT)");
                io_done_result(iop, vi_io_ops);
                vi_io_mode = FALSE;
            }
#endif
            continue;
        }
#endif

        DeviceIoControl(hVCPU, HAX_VCPU_GET_REGS, NULL, 0, &state, sizeof(state), &bytes, NULL);
#if HAXM_DELAYED_IRQ_POLL
        /* see HAXM_DELAYED_IRQ_POLL: PM guests at PIT <= ~400 Hz only */
        {
            unsigned long pit0 = GetTimer0InitialCount();
            g_DelayIrqPollMode =
                (haxm_guest_in_pm() && pit0 >= HAXM_DELAYED_IRQ_MIN_COUNT) ||
                (pit0 >= HAXM_RM_PACED_MIN_COUNT && pit0 < 65536 && pit0 != 0) ||
                g_Timer0Precise;   /* timer.c: IRQ0 timed from the PIT reload */
        }
#endif
        {
            unsigned long p0 = GetTimer0InitialCount();
            g_TimerKeepBacklog = g_haxm_io_done_exit &&
                                 !haxm_guest_in_pm() && p0 != 0 &&
                                 p0 < HAXM_RM_FASTPIT_COUNT;
        }

#if DBG
        {
            char szdbg[256];
            DWORD addr;
            LIN_ADDR descr_addr;

            if (ISPESET && selector_outside_table(state._cs.selector, &descr_addr))
                addr=Sim32GetVDMPointer((state._cs.selector << 16) | state._eip, 1, 0);
            else
                addr=Sim32GetVDMPointer((state._cs.selector << 16) | state._eip, 1, ISPESET);
            sprintf (szdbg, "exit %d @ %04X:%04X (@%X)", tunnel->_exit_status, getCS(), getIP(), addr);
            OutputDebugString(szdbg);
        }
#endif

        /* Auto-detect a Chinese-font TSR (spdos); if found, flip this session to
         * full-CVIDC (g_video_strategy 1->3) so its planar font reaches CVIDC.
         * haxm_sync_vram keeps running -- in the flipped (all-trapped) state it
         * takes the trapped SP_BLIT path.  */
        { extern void video_strategy_autodetect(void); video_strategy_autodetect(); }
#if VIDEO_STRATEGY != 3
        /* interrupt-window and kick exits: see haxm_sync_vram_1ms */
        if (tunnel->_exit_status == HAX_EXIT_INTERRUPT ||
            tunnel->_exit_status == HAX_EXIT_TIMER)
            haxm_sync_vram_1ms();
        else
            haxm_sync_vram();
#endif

        /* 8259 lost-EOI recovery, every slow-path iteration -- far more often
         * than DispatchInterrupts (~18/s), so a wedged line clears within ~one
         * threshold period instead of being gated by the interrupt rate (that
         * gating was the residual DOOM choppiness).  Needs the ICA lock
         * (ica_unwedge_stuck -> ica_eoi).  cheap: usually just scans 16 ISR
         * bits and returns.  Skipped on the FAST_MMIO fast path above, which is
         * correct -- wedges form on interrupts (slow path), not VRAM bursts.
         * Pass the FRESH guest CS (GET_REGS ran above): the heal only force-EOIs
         * a line whose in-service bit stays set while CS is PINNED (a genuine
         * single-CS spin wedge), NOT while CS moves (a running ISR / PM<->RM
         * interrupt reflection, as at DOOM exit) -- force-EOIing the latter
         * defeats 8259 nesting and overflows DOS/4GW's transfer stack. */
        {
            extern int ica_unwedge_stuck(unsigned cur_cs);   /* ica.c */
            host_ica_lock();
            ica_unwedge_stuck((unsigned)getCS());
            host_ica_unlock();
        }

        switch (tunnel->_exit_status)
        {
        case HAX_EXIT_REALMODE:
            haxmvm_panic("BUGBUG: HAX_EXIT_REALMODE on unrestricted guest CPU shouldn't happen");
            break;

        case HAX_EXIT_INTERRUPT:
            // printf("hypervisor exit interrupt\n");
            if (*pNtVDMState & VDM_INTERRUPT_PENDING) {
                extern BOOL g_RmHwIntDispatched;   /* int.c: real mode IRQ dispatched by hand */
#if HAXM_VRAM_INTERP
                /* fast real mode timer: see haxm_rm_irq_chain */
                if (g_TimerKeepBacklog && !(state._cr0 & 1u) &&
                    !state._interruptibility_state.sti_blocking &&
                    !state._interruptibility_state.movss_blocking &&
                    RmDispatchHwIntByHand()) {
                    vi_io_mode = TRUE;
                    vi_io_ops = 0;
                    haxm_rm_irq_chain(TRUE);
                    vi_io_mode = FALSE;
                    if (!HAXM_SET_REGS())
                        haxmvm_panic("HAXM cannot set CPU state (IRQ chain)");
                    break;
                }
#endif
                DispatchInterrupts();
                if (g_RmHwIntDispatched) {
                    g_RmHwIntDispatched = FALSE;
                    HAXM_SET_REGS();
                }
            }
            break;

        case HAX_EXIT_TIMER:
            /* Benign: an async KICKOFF forced us out so a worker's pending IRQ
             * could be noticed.  Nothing to do here -- the loop top re-samples
             * VDM_INTERRUPT_PENDING into request_interrupt_window, and the next
             * run takes the interrupt window (HAX_EXIT_INTERRUPT) when the
             * guest's IF allows it.  Do NOT dispatch here: the kick can land
             * with IF=0, and only the kernel's interrupt-window logic respects
             * that. */
            break;

        case HAX_EXIT_HLT:
            /* the driver already stepped past the HLT */
            if (state._eflags & 0x200)
                haxm_halt_until_interrupt();
            break;

        case HAX_EXIT_STATECHANGE:
            {
                FILE *fp;

                if (fp = fopen("C:\\temp\\ntvdm.dmp", "wb"))
                {
                    fwrite(Start_of_M_area, 0x110000, 1, fp);
                    fclose(fp);
                }
                if (fp = fopen("C:\\temp\\ntvdm.rgs", "wb"))
                {
                    fwrite(&state, sizeof(state), 1, fp);
                    fclose(fp);
                }

            }
#ifdef YODA
            printf("hypervisor is panicked!!!  Reason: %s\n", name_vmx_exit(tunnel->_exit_reason));
            force_yoda();
#else
            haxmvm_panic("hypervisor is panicked!!!  Reason: %s   CS:IP %04X:%04X SP:%04X BP:%08X CR0:%04X",
                name_vmx_exit(tunnel->_exit_reason), getCS(), getIP(), getSP(), getBP(), getCR0());
#endif
            HAXM_SET_REGS();
            break;

        case HAX_EXIT_IO:
            VdmTib.EventInfo.IoInfo.PortNumber = tunnel->io._port;
            VdmTib.EventInfo.IoInfo.Size = tunnel->io._size;
            VdmTib.EventInfo.IoInfo.Read = tunnel->io._direction == HAX_EXIT_IO_IN;
            /* The kernel batches a whole REP INS/OUTS into one HAX_EXIT_IO
             * (io._flags bit0).  EventVdmIo() only does ONE element, so without
             * this a REP OUTS (e.g. the 768-byte palette stream to the VGA DAC
             * at 3C9) wrote just the first byte -> scrambled palette. */
            if (tunnel->io._flags & 1)
                EventVdmStringIo();
            else
                EventVdmIo();
            HAXM_VGA_IO_DONE(tunnel->io._port, tunnel->io._direction);
            HAXM_SET_REGS();
            break;

        case HAX_EXIT_FAST_MMIO:
            hax_handle_fastmmio((struct hax_fastmmio *)iobuf);
            break;

        case HAX_EXIT_STRING_MMIO:
            hax_handle_string_mmio((struct hax_string_mmio *)iobuf);
            break;

        case HAX_EXIT_COALESCED_MMIO:
            hax_handle_fastmmio_coalesced(*(struct hax_coalesced_mmio **)iobuf);
            break;

        case HAX_EXIT_PAGEFAULT:
            EventVdmMemAccess();
            HAXM_SET_REGS();
            break;

        case HAX_EXIT_DEBUG:
        {
            LIN_ADDR descr_addr;

            // After mode switch to PM, CS:IP is not valid
            if (ISPESET && selector_outside_table(state._cs.selector, &descr_addr)) break;

            check_I();
            // TODO: Implement check_D() for memory BPX

            if ((bytes = sas_dw_at(effective_addr(getCS(), getEIP()))) && (WORD)bytes == 0xC4C4)
            {
                state._rip += 3;
                tmp = iobuf;
                iobuf = (PBYTE)&bytes;
                EventVdmBop();
                iobuf = tmp;
                check_I();
            }
            HAXM_SET_REGS();
            break;
        }
        case HAX_EXIT_NMI:
        {
			int ret;

            if (tunnel->nmi.exit_intr_info.vector == VECTOR_UD && (iobuf[0] == 0xC4 && iobuf[1] == 0xC4))
            {
                state._rip += 3;
                EventVdmBop();
                HAXM_SET_REGS();
                break;
            }
#ifdef HOOK_INTS
            else if (tunnel->nmi.exit_intr_info.vector == VECTOR_NP && getPE() && iobuf[0] >= 0xCC && iobuf[0] <= 0xCE)
            {
                state._rip += (iobuf[0] == 0xCC||iobuf[0] == 0xCE)?1:2;
                if (host_swint_hook(iobuf[0] == 0xCC?3:(iobuf[0] == 0xCE?4:iobuf[1])))
                {
                    /* Interrupt processed by user defined handler */
                    HAXM_SET_REGS();
                    break;
                }
            }
#endif

#if DBG
            {
                char szdbg[256];
                sprintf(szdbg, "NMI #%d type:%d", tunnel->nmi.exit_intr_info.vector, tunnel->nmi.exit_intr_info.type);
                OutputDebugString(szdbg);
            }
#endif
			ret = 0;
            if (getPE())
            {
                switch(tunnel->nmi.exit_intr_info.type)
                {
					case INTERRUPT:
						ret = host_hwint_hook(tunnel->nmi.exit_intr_info.vector);
						break;
					case SWINT:
						ret = host_swint_hook(tunnel->nmi.exit_intr_info.vector);
						break;
                    case EXCEPTION:
//force_yoda();
						ret = host_exint_hook(tunnel->nmi.exit_intr_info.vector, tunnel->nmi.exit_exception_error_code);
						break;
                }
            }
			if (ret)
			{
				HAXM_SET_REGS();
			}
			else 
			{
				uint32_t vector = tunnel->nmi.exit_intr_info.vector;
				DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_INTERRUPT, &vector, sizeof(vector), NULL, 0, &bytes, NULL);
			}
            break;
        }
        }

    }

    // set this back to true incase we are nested
    ContinueExecution = TRUE;

    //
    // Restore the old Vdm tib info.  This is necessary for the for the
    // case where the application thread is suspended, and a host simulate is
    // performed from another thread
    //

    VdmTib.EventInfo = OldEventInfo;
    VdmTib.MonitorContext = OldMonitorContext;
}


VOID
host_unsimulate(
    )

/*++

Routine Description:

    This routine causes execution of instructions in a VDM to stop.

Arguments:


Return Value:

    None.

--*/

{

    ContinueExecution = FALSE;

}


VOID
EventVdmIo(
    VOID
    )
/*++

Routine Description:

    This function calls the appropriate io simulation routine.

Arguments:


Return Value:

    None.

--*/
{
    if (tunnel->io._size == 1) {
        if (tunnel->io._direction == HAX_EXIT_IO_IN) {
            inb(tunnel->io._port,(half_word *)iobuf);
        } else {
            outb(tunnel->io._port,*((half_word *)iobuf));
        }
    } else if (tunnel->io._size == 2) {
        if (tunnel->io._direction == HAX_EXIT_IO_IN) {
            inw(tunnel->io._port,(word *)iobuf);
        } else {
            outw(tunnel->io._port,*((word *)iobuf));
        }
    }
#if DBG
    else {
    DbgPrint(
        "NtVdm: Unimplemented IO size %d\n",
        tunnel->io._size 
        );
    DbgBreakPoint();
    }
#endif
}


/* REP INS/OUTS string I/O.  The HAXM kernel (handle_string_io) batches the whole
 * REP into ONE HAX_EXIT_IO: for OUT it has already copied the guest source block
 * into io_buf; for IN we fill io_buf and the kernel copies it back to guest
 * memory on resume; and it has already advanced RSI/RDI/RCX and capped _count to
 * the io_buf size (re-exiting for the remainder).  We just replay _count
 * elements over the port in the guest's SI/DI traversal order -- forward, or
 * reversed when _df (DF) is set.  EventVdmIo() did only ONE element, which is
 * what broke REP OUTS to the VGA DAC (palette) and any other string port I/O. */
static void EventVdmStringIo(void)
{
    DWORD i, n = tunnel->io._count;
    DWORD sz   = tunnel->io._size;
    int   bwd  = tunnel->io._df;     /* 1 => guest walked SI/DI downward */
    BOOL  read = (tunnel->io._direction == HAX_EXIT_IO_IN);

    for (i = 0; i < n; i++) {
        DWORD idx  = bwd ? (n - 1 - i) : i;          /* match guest port order */
        PBYTE elem = ((PBYTE)iobuf) + idx * sz;

        if (sz == 1) {
            if (read) inb(tunnel->io._port, (half_word *)elem);
            else      outb(tunnel->io._port, *(half_word *)elem);
        } else if (sz == 2) {
            if (read) inw(tunnel->io._port, (word *)elem);
            else      outw(tunnel->io._port, *(word *)elem);
        }
#if DBG
        else {
            DbgPrint("NtVdm: string IO element size %d unhandled\n", sz);
            break;
        }
#endif
    }
}


VOID
EventVdmBop(
    VOID
    )
/*++

Routine Description:

    This routine dispatches to the appropriate bop handler

Arguments:


Return Value:

    None.

--*/
{
    if (iobuf[2] > MAX_BOP) {
#if DBG
        DbgPrint(
            "NtVdm: Invalid BOP %lx\n", iobuf[2]);
#endif
         ContinueExecution = FALSE;
    } else {
#if DBG
       if (fShowBop) {
       DbgPrint("Ntvdm cpu_simulate : bop dispatch %x,%x\n",
           iobuf[2],
           (ULONG)(*((UCHAR *)Sim32GetVDMPointer(
               (state._cs.selector << 16) | state._eip,
               1,
               ISPESET)))
           );
       }
       {
            char szdbg[256];
            sprintf (szdbg, "BOP %02X,%02X @%X", iobuf[2],
             (ULONG)(*((UCHAR *)Sim32GetVDMPointer(
                           (state._cs.selector << 16) | state._eip,
                           1,
                           ISPESET))),
            Sim32GetVDMPointer(
               (state._cs.selector << 16) | state._eip,
               1,
               ISPESET));
            OutputDebugString(szdbg);
       }

#endif
#ifdef YODA
       if (iobuf[2] == BOP_DBGBREAKPOINT) force_yoda();
#endif
       (*BIOS[iobuf[2]])();
   }
}

VOID
EventVdmError(
    VOID
    )
/*++

Routine Description:

    This routine exits the vdm

Arguments:


Return Value:

    None.

--*/
{
    TerminateVDM();
    ContinueExecution = FALSE;
}

VOID
EventVdmIrq13(
    VOID
    )
/*++

Routine Description:

    This routine simulates an IRQ 13 to the vdm
    Is this really needed? Our CPUs always have a coprocessor?
    Or am I mistaken by the use of this IRQ?

Arguments:


Return Value:

    None.

--*/
{
    if (!IRQ13BeingHandled) {
        IRQ13BeingHandled = TRUE;
        ica_hw_interrupt(
            ICA_SLAVE,
            5,
            1
            );
    }
}


VOID
EventVdmMemAccess(
    VOID
    )
/*++

Routine Description:

    This routine will call the page fault handler routine which
    is common to both x86 and mips.

Arguments:


Return Value:

    None.

--*/
{

    // RWMode is 0 if read fault or 1 if write fault.

    DispatchPageFault(
        (ULONG)tunnel->pagefault.gpa,
        (tunnel->pagefault.flags & HAX_PAGEFAULT_ACC_W?1:0)
        );
}

/* See the long comment below: the user-mode REP bulk fast path conflicts with
 * the in-kernel emulator's mid-instruction resume and corrupts REP EGA latch
 * copies/fills.  Disabled until reimplemented correctly. */
#ifndef HAXM_REP_FASTPATH
#define HAXM_REP_FASTPATH 0
#endif

void hax_handle_fastmmio(struct hax_fastmmio *hft)
{
#if HAXM_REP_FASTPATH
    UCHAR *pCmd = ((UCHAR *)Sim32GetVDMPointer(
                   (state._cs.selector << 16) | state._eip,
                   1, ISPESET));
#endif

#if DBG
    char szdbg[128];

    sprintf (szdbg, "hax_handle_fastmmio(dir=%d, size=%d, gpa=%08X\n", hft->direction, hft->size, (DWORD)hft->gpa);
    OutputDebugString(szdbg);
#endif


    /* emv86.asm emulates REP prefices, we should check for them too to avoid 
     * unneccesary overhead with thousands of calls and call sas_PRWS instead
     *
     * hft->direction = 2 unfortunately isn't implemented in HAXM yet :(
     *
     * DISABLED (HAXM_REP_FASTPATH 0): this bulk-handles the whole REP in user
     * mode (sas_PRWS/sas_fills + SET_REGS ECX=0), but the in-kernel emulator is
     * still MID-INSTRUCTION (em_ctxt not finished) -- on resume it continues its
     * half-done string op with cached operands, and for the read-direction batch
     * we never fill hft->value, so it writes a stale byte at the old position.
     * That corrupts REP-based EGA latch copies / fills (paddle erase leaves
     * traces, progress bar shows horizontal stripes) while non-REP ops are fine.
     * Falling through routes every REP byte through the normal per-access
     * read_b/write_b (correct latch semantics, matches the WHP backend).  Re-add
     * a batch optimisation later in a way that finishes the kernel instruction. */
#if HAXM_REP_FASTPATH
    if (*pCmd == 0xF3)
    {
        BOOL bHandled = FALSE;
        DWORD bytes;

        switch (hft->direction)
        {
        case 0: /* Read */
            switch (pCmd[1])
            {
            case 0xA4:  /* Move (E)CX bytes from DS:[(E)SI] to ES:[(E)DI].*/
                if (getDF()) break; // Not implemented yet
                sas_PRWS((DWORD)hft->gpa, (PHY_ADDR)RMSEGOFFTOLIN(getES(), getEDI()), getECX());
                setEDI(getEDI() + getECX());
                setESI(getESI() + getECX());
                setECX(0);
                bHandled = TRUE;
                break;

            case 0xA5:  /* Move (E)CX words from DS:[(E)SI] to ES:[(E)DI].*/
                if (getDF()) break; // Not implemented yet
                sas_PRWS((DWORD)hft->gpa, (PHY_ADDR)RMSEGOFFTOLIN(getES(), getEDI()), getECX() * hft->size);
                setEDI(getEDI() + getECX() * hft->size);
                setESI(getESI() + getECX() * hft->size);
                setECX(0);
                bHandled = TRUE;
                break;
            }
            break;
        case 1: /* Write */
            switch (pCmd[1])
            {
            case 0xA4:  /* Move (E)CX bytes from DS:[(E)SI] to ES:[(E)DI].*/
            case 0xA5:  /* Move (E)CX words from DS:[(E)SI] to ES:[(E)DI].*/
                if (getDF()) break; // Not implemented yet
                sas_PRWS((DWORD)RMSEGOFFTOLIN(getDS(), getESI()), (DWORD)hft->gpa, getECX() * hft->size);
                setEDI(getEDI() + getECX() * hft->size);
                setESI(getESI() + getECX() * hft->size);
                setECX(0);
                bHandled = TRUE;
                break;
            case 0xAA:  /* Fill (E)CX bytes at ES:[(E)DI] with AL. */
                sas_fills((DWORD)hft->gpa, getAL(), getECX());
                setECX(0);
                bHandled = TRUE;
                break;
            case 0xAB:  /* Fill (E)CX words at ES:[(E)DI] with AX. */
                switch (hft->size)
                {
                case 2: 
                    sas_fillsw((DWORD)hft->gpa, getAX(), getECX());
                    setECX(0);
                    bHandled = TRUE;
                    break;
                case 4: 
                    sas_fillsdw((DWORD)hft->gpa, getEAX(), getECX());
                    setECX(0);
                    bHandled = TRUE;
                    break;
                }
                break;
            }
            break;
        }
        if (bHandled)
        {
            if (!HAXM_SET_REGS());
            return;
        }
    }
#endif /* HAXM_REP_FASTPATH */

#if VIDEO_STRATEGY == 2 || VIDEO_STRATEGY == 4
    if (hft->gpa>=gvi_pc_low_regen && hft->gpa<=gvi_pc_high_regen) haxm_vram_mmio(hft);
#endif

    hax_handle_fastmmio_op(hft);
}

/* Replay a whole REP MOVS/STOS the kernel batched into one HAX_EXIT_STRING_MMIO.
 * The kernel already retired the instruction (RIP/RDI/RSI advanced, RCX=0), so
 * we only move the data, element by element, through the SAME per-element
 * primitives the per-access path uses (sas_PR/PW -> read_b/write_b), preserving
 * EGA latch / set-reset / map-mask semantics exactly -- just without N VM exits. */
void hax_handle_string_mmio(struct hax_string_mmio *sm)
{
    DWORD i, n = sm->count;
    int   step = sm->df ? -(int)sm->size : (int)sm->size;
    DWORD dst  = (DWORD)sm->dst_gpa;

    if (sm->op == HAX_STRING_STOS)
    {
        switch (sm->size)
        {
        case 1: { BYTE  v = (BYTE) sm->value; for (i=0;i<n;i++){ sas_PW8 (dst,v); dst+=step; } break; }
        case 2: { WORD  v = (WORD) sm->value; for (i=0;i<n;i++){ sas_PW16(dst,v); dst+=step; } break; }
        case 4: { DWORD v = (DWORD)sm->value; for (i=0;i<n;i++){ sas_PW32(dst,v); dst+=step; } break; }
        }
    }
    else /* HAX_STRING_MOVS */
    {
        DWORD src = (DWORD)sm->src_gpa;
        switch (sm->size)
        {
        case 1: for (i=0;i<n;i++){ sas_PW8 (dst, sas_PR8 (src)); dst+=step; src+=step; } break;
        case 2: for (i=0;i<n;i++){ sas_PW16(dst, sas_PR16(src)); dst+=step; src+=step; } break;
        case 4: for (i=0;i<n;i++){ sas_PW32(dst, sas_PR32(src)); dst+=step; src+=step; } break;
        }
    }
}

void hax_handle_fastmmio_coalesced(struct hax_coalesced_mmio *coal)
{
    uint32_t i;

#if DBG
    char szdbg[128];

    sprintf (szdbg, "hax_handle_fastmmio_coalesced(size=%d\n", coal->size);
    OutputDebugString(szdbg);
#endif

    for (i=0; i<coal->size; i++)
        hax_handle_fastmmio_op(&coal->mmio[i]);
    coal->size = 0;
}

void hax_handle_fastmmio_op(struct hax_fastmmio *hft)
{
    switch (hft->direction)
    {
    case 0: /* Read */
        switch (hft->size)
        {
        case 1: *((PBYTE)&hft->value) = sas_PR8((DWORD)hft->gpa); break;
        case 2: *((PWORD)&hft->value) = sas_PR16((DWORD)hft->gpa); break;
        case 4: *((PDWORD)&hft->value) = sas_PR32((DWORD)hft->gpa); break;
        default: haxmvm_panic("Seems hax_handle_fastmmio also gets size %d", hft->size);
        }
        break;
    case 1: /* Write */
        switch (hft->size)
        {
        case 1: sas_PW8((DWORD)hft->gpa, (BYTE)hft->value); break;
        case 2: sas_PW16((DWORD)hft->gpa, (WORD)hft->value); break;
        case 4: sas_PW32((DWORD)hft->gpa, (DWORD)hft->value); break;
        default: haxmvm_panic("Seems hax_handle_fastmmio also writes size %d", hft->size);
        }
        break;
    case 2: /* gpa -> gpa2 memcpy */
        {
            /*
            struct hax_fastmmio tmp;
            IU8 size, offset;

            for (size = hft->size, offset = 0; size; size -= tmp.size, offset += tmp.size)
            {
                if (size>=4) tmp.size = 4; else
                if (size>=2) tmp.size = 2; else tmp.size = 1;
                tmp.direction = 0;
                tmp.gpa = hft->gpa + offset;
                hax_handle_fastmmio(&tmp);
                tmp.direction = 1;
                tmp.gpa = hft->gpa2 + offset;
                hax_handle_fastmmio(&tmp);
            }
            */

            // Should be faster via SAS
            sas_PRWS((DWORD)hft->gpa, (DWORD)hft->gpa2, hft->size);
            break;
        }
    }
}

void parse_lc_options (int * pargc, char *** pargv)
{
    return;
}

#define NANO_ENABLED    0x20

VOID Nano_slow_yoda(VOID)
{
    if ((GLOBAL_nanoDebugControl & NANO_ENABLED) == 0)
    {
        DWORD bytes;

        GLOBAL_nanoDebugControl |= NANO_ENABLED;
        haxdbg.control = HAX_DEBUG_ENABLE | HAX_DEBUG_MONSTEP | HAX_DEBUG_USE_HW_BP;
        DeviceIoControl(hVCPU, HAX_IOCTL_VCPU_DEBUG, &haxdbg, sizeof(haxdbg), NULL, 0, &bytes, NULL);
        printf ("Nano yoda enabled\n");
    }
}

void load_seg(segment_desc_t *segment, WORD sel)
{
    LIN_ADDR descr_addr;
    DESCR entry;

    segment->selector = sel;
    if (!getPE() || getVM() || selector_outside_table(sel, &descr_addr) == 1)
    {
        segment->base = sel << 4;
        segment->limit = 0xFFFF;
    }
    else
    {
        read_descriptor(descr_addr, &entry);
        segment->base = entry.base;
        segment->limit = entry.limit;
        segment->ar = sas_dw_at(descr_addr+4);
        segment->ar >>= 8;
        segment->ar &= 0xF0FF;
		segment->ar |= 1;  // Intel Vol3C Part 3: 26.3.1.2 Checks on Guest Segment Registers
    }
}


// Get and Set routines for intel registers.

ULONG  getEAX (VOID) { return  (state._eax); }
USHORT getAX  (VOID) { return  ((USHORT)(state._eax)); }
UCHAR  getAL  (VOID) { return  ((BYTE)(state._eax)); }
UCHAR  getAH  (VOID) { return  ((BYTE)(state._eax >> 8)); }
ULONG  getEBX (VOID) { return  (state._ebx); }
USHORT getBX  (VOID) { return  ((USHORT)(state._ebx)); }
UCHAR  getBL  (VOID) { return  ((BYTE)(state._ebx)); }
UCHAR  getBH  (VOID) { return  ((BYTE)(state._ebx >> 8)); }
ULONG  getECX (VOID) { return  (state._ecx); }
USHORT getCX  (VOID) { return  ((USHORT)(state._ecx)); }
UCHAR  getCL  (VOID) { return  ((BYTE)(state._ecx)); }
UCHAR  getCH  (VOID) { return  ((BYTE)(state._ecx >> 8)); }
ULONG  getEDX (VOID) { return  (state._edx); }
USHORT getDX  (VOID) { return  ((USHORT)(state._edx)); }
UCHAR  getDL  (VOID) { return  ((BYTE)(state._edx)); }
UCHAR  getDH  (VOID) { return  ((BYTE)(state._edx >> 8)); }
ULONG  getESP (VOID) { return  (state._esp); }
USHORT getSP  (VOID) { return  ((USHORT)state._esp); }
ULONG  getEBP (VOID) { return  (state._ebp); }
USHORT getBP  (VOID) { return  ((USHORT)state._ebp); }
ULONG  getESI (VOID) { return  (state._esi); }
USHORT getSI  (VOID) { return  ((USHORT)state._esi); }
ULONG  getEDI (VOID) { return  (state._edi); }
USHORT getDI  (VOID) { return  ((USHORT)state._edi); }
ULONG  getEIP (VOID) { return  (state._eip); }
USHORT getIP (VOID)  { return  ((USHORT)state._eip); }

USHORT getCS (VOID)  { return  ((USHORT)state._cs.selector); }
USHORT getSS (VOID)  { return  ((USHORT)state._ss.selector); }
USHORT getDS (VOID)  { return  ((USHORT)state._ds.selector); }
USHORT getES (VOID)  { return  ((USHORT)state._es.selector); }
USHORT getFS (VOID)  { return  ((USHORT)state._fs.selector); }
USHORT getGS (VOID)  { return  ((USHORT)state._gs.selector); }

ULONG  getCF (VOID)  { return  ((state._eflags & FLG_CARRY) ? 1 : 0); }
ULONG  getPF (VOID)  { return  ((state._eflags & FLG_PARITY) ? 1 : 0); }
ULONG  getAF (VOID)  { return  ((state._eflags & FLG_AUXILIARY) ? 1 : 0); }
ULONG  getZF (VOID)  { return  ((state._eflags & FLG_ZERO) ? 1 : 0); }
ULONG  getSF (VOID)  { return  ((state._eflags & FLG_SIGN) ? 1 : 0); }
ULONG  getTF (VOID)  { return  ((state._eflags & FLG_TRAP) ? 1 : 0); }
ULONG  getIF (VOID)  { return  ((state._eflags & FLG_INTERRUPT) ? 1 : 0); }
ULONG  getDF (VOID)  { return  ((state._eflags & FLG_DIRECTION) ? 1 : 0); }
ULONG  getOF (VOID)  { return  ((state._eflags & FLG_OVERFLOW) ? 1 : 0); }
ULONG  getVM (VOID)  { return  ((state._eflags & 0x20000) ? 1 : 0); }
ULONG  getIOPL(VOID)        { return (state._eflags >> 12) & 3; }
ULONG  getNT(VOID)          { return ((state._eflags & 0x4000) ? 1 : 0); }
USHORT getSTATUS(VOID)      { return (USHORT)state._eflags; }
ULONG  getEFLAGS(VOID)      { return (state._eflags); }
USHORT getFLAGS(VOID)       { return (USHORT)state._eflags; }

/* Not sure, only relevant in PM? */
ULONG  getCPL(VOID)         { return ((state._cr0 & MSW_PE) ? state._cs.dpl : 0); }
ULONG  getGDT_BASE(VOID)    { return ((ULONG)state._gdt.base); }
ULONG  getGDT_LIMIT(VOID)   { return (state._gdt.limit); }
ULONG  getIDT_BASE(VOID)    { return ((ULONG)state._idt.base); }
ULONG  getIDT_LIMIT(VOID)   { return (state._idt.limit); }
ULONG  getLDT_BASE(VOID)    { return ((ULONG)state._ldt.base); }
ULONG  getLDT_LIMIT(VOID)   { return (state._ldt.limit); }
ULONG  getLDT_SELECTOR(VOID){ return (state._ldt.selector); }
ULONG  getTR_BASE(VOID)     { return ((ULONG)state._tr.base); }
ULONG  getTR_LIMIT(VOID)    { return (state._tr.limit); }
ULONG  getTR_SELECTOR(VOID) { return (state._tr.selector); }

ULONG  getCS_BASE(VOID)     { return ((ULONG)state._cs.base); }
ULONG  getCS_LIMIT(VOID)    { return (state._cs.limit); }
ULONG  getCS_AR(VOID)       { return (state._cs.ar); }
ULONG  getDS_BASE(VOID)     { return ((ULONG)state._ds.base); }
ULONG  getDS_LIMIT(VOID)    { return (state._ds.limit); }
ULONG  getDS_AR(VOID)       { return (state._ds.ar); }
ULONG  getES_BASE(VOID)     { return ((ULONG)state._es.base); }
ULONG  getES_LIMIT(VOID)    { return (state._es.limit); }
ULONG  getES_AR(VOID)       { return (state._es.ar); }
ULONG  getFS_BASE(VOID)     { return ((ULONG)state._fs.base); }
ULONG  getFS_LIMIT(VOID)    { return (state._fs.limit); }
ULONG  getFS_AR(VOID)       { return (state._fs.ar); }
ULONG  getGS_BASE(VOID)     { return ((ULONG)state._gs.base); }
ULONG  getGS_LIMIT(VOID)    { return (state._gs.limit); }
ULONG  getGS_AR(VOID)       { return (state._gs.ar); }
ULONG  getSS_BASE(VOID)     { return ((ULONG)state._ss.base); }
ULONG  getSS_LIMIT(VOID)    { return (state._ss.limit); }
ULONG  getSS_AR(VOID)       { return (state._ss.ar); }

USHORT getMSW (VOID)        { return ((USHORT)state._cr0); }
ULONG  getCR0 (VOID)        { return ((LONG)state._cr0); }
ULONG  getPE(VOID)          { return ((state._cr0 & MSW_PE) ? 1 : 0); }
ULONG  getMP(VOID)          { return ((state._cr0 & 2) ? 1 : 0); }
ULONG  getEM(VOID)          { return ((state._cr0 & 4) ? 1 : 0); }
ULONG  getTS(VOID)          { return ((state._cr0 & 8) ? 1 : 0); }
ULONG  getET(VOID)          { return ((state._cr0 & 0x10) ? 1 : 0); }
ULONG  getNE(VOID)          { return ((state._cr0 & 0x20) ? 1 : 0); }
ULONG  getWP(VOID)          { return ((state._cr0 & 0x10000) ? 1 : 0); }
ULONG  getAM(VOID)          { return ((state._cr0 & 0x40000) ? 1 : 0); }
ULONG  getNW(VOID)          { return ((state._cr0 & 0x20000000) ? 1 : 0); }
ULONG  getCD(VOID)          { return ((state._cr0 & 0x40000000) ? 1 : 0); }
ULONG  getPG(VOID)          { return ((state._cr0 & 0x80000000) ? 1 : 0); }

ULONG  getCR2 (VOID)        { return ((ULONG)state._cr2); }
ULONG  getCR3 (VOID)        { return ((ULONG)state._cr3); }
ULONG  getCR4 (VOID)        { return ((ULONG)state._cr4); }

ULONG  getDREG0(VOID)       { return ((ULONG)state._dr0); }
ULONG  getDREG1(VOID)       { return ((ULONG)state._dr1); }
ULONG  getDREG2(VOID)       { return ((ULONG)state._dr2); }
ULONG  getDREG3(VOID)       { return ((ULONG)state._dr3); }
ULONG  getDREG6(VOID)       { return ((ULONG)state._dr6); }
ULONG  getDREG7(VOID)       { return ((ULONG)state._dr7); }

VOID setPE(ULONG val) {
    state._cr0 = state._cr0 & (~MSW_PE) | (val & MSW_PE);
}

VOID setEAX (ULONG val) {
    state._eax = val;
}

VOID setAX  (USHORT val) {
    state._eax = (state._eax & 0xFFFF0000) |
                            ((ULONG)val & 0x0000FFFF);
}

VOID setAH  (UCHAR val) {
    state._eax = (state._eax & 0xFFFF00FF) |
                            ((ULONG)(val << 8) & 0x0000FF00);
}

VOID setAL  (UCHAR val) {
    state._eax = (state._eax & 0xFFFFFF00) |
                            ((ULONG)val & 0x000000FF);
}

VOID setEBX (ULONG val) {
    state._ebx = val ;
}

VOID setBX  (USHORT val) {
    state._ebx = (state._ebx & 0xFFFF0000) |
                            ((ULONG)val & 0x0000FFFF);
}

VOID setBH  (UCHAR val) {
    state._ebx = (state._ebx & 0xFFFF00FF) |
                            ((ULONG)(val << 8) & 0x0000FF00);
}

VOID setBL  (UCHAR  val) {
    state._ebx = (state._ebx & 0xFFFFFF00) |
                            ((ULONG)val & 0x000000FF);
}

VOID setECX (ULONG val) {
    state._ecx = val ;
}

VOID setCX  (USHORT val) {
    state._ecx = (state._ecx & 0xFFFF0000) |
                            ((ULONG)val & 0x0000FFFF);
}

VOID setCH  (UCHAR val) {
    state._ecx = (state._ecx & 0xFFFF00FF) |
                            ((ULONG)(val << 8) & 0x0000FF00);
}

VOID setCL  (UCHAR val) {
    state._ecx = (state._ecx & 0xFFFFFF00) |
                            ((ULONG)val & 0x000000FF);
}

VOID setEDX (ULONG val) {
    state._edx = val ;
}

VOID setDX  (USHORT val) {
    state._edx = (state._edx & 0xFFFF0000) |
                            ((ULONG)val & 0x0000FFFF);
}

VOID setDH  (UCHAR val) {
    state._edx = (state._edx & 0xFFFF00FF) |
                            ((ULONG)(val << 8) & 0x0000FF00);
}

VOID setDL  (UCHAR val) {
    state._edx = (state._edx & 0xFFFFFF00) |
                                ((ULONG)val & 0x000000FF);
}

VOID setESP (ULONG val) {
    state._esp = val ;
}

VOID setSP  (USHORT val) {
    state._esp = (state._esp & 0xFFFF0000) |
                                ((ULONG)val & 0x0000FFFF);
}

VOID setEBP (ULONG val) {
    state._ebp = val;
}

VOID setBP  (USHORT val) {
    state._ebp = (state._ebp & 0xFFFF0000) |
                                ((ULONG)val & 0x0000FFFF);
}

VOID setESI (ULONG val) {
    state._esi = val ;
}

VOID setSI  (USHORT val) {
    state._esi = (state._esi & 0xFFFF0000) |
                                ((ULONG)val & 0x0000FFFF);
}
VOID setEDI (ULONG val) {
    state._edi = val ;
}

VOID setDI  (USHORT val) {
    state._edi = (state._edi & 0xFFFF0000) |
                                ((ULONG)val & 0x0000FFFF);
}

VOID setEIP (ULONG val) {
    state._eip = val ;
}

VOID setIP  (USHORT val) {
    state._eip = (state._eip & 0xFFFF0000) |
                                ((ULONG)val & 0x0000FFFF);
}

VOID setCS  (USHORT val) {
    load_seg(&state._cs, val);
    if (!getPE() || getVM())
    {
        state._cs.type = 11;
        state._cs.dpl = getVM()?3:0;
        if (state._cs.limit > 0xffff) state._cs.limit = 0xffff;
    }
}

VOID setSS  (USHORT val) {
    load_seg(&state._ss, val);
    if (!getPE() || getVM())
    {
        state._ss.dpl = getVM()?3:0;
    }
}

VOID setDS  (USHORT val) {
    load_seg(&state._ds, val);
}

VOID setES  (USHORT val) {
    load_seg(&state._es, val);
}

VOID setFS  (USHORT val) {
    load_seg(&state._fs, val);
}

VOID setGS  (USHORT val) {
    load_seg(&state._gs, val);
}

VOID setCF  (ULONG val)  {
    state._eflags = (state._eflags & ~FLG_CARRY) |
                                (((ULONG)val << FLG_CARRY_BIT) & FLG_CARRY);
}

VOID setPF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_PARITY) |
                                (((ULONG)val << FLG_PARITY_BIT) & FLG_PARITY);
}

VOID setAF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_AUXILIARY) |
                                (((ULONG)val << FLG_AUXILIARY_BIT) & FLG_AUXILIARY);
}

VOID setZF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_ZERO) |
                                (((ULONG)val << FLG_ZERO_BIT) & FLG_ZERO);
}

VOID setSF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_SIGN) |
                                (((ULONG)val << FLG_SIGN_BIT) & FLG_SIGN);
}

VOID setIF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_INTERRUPT) |
                                (((ULONG)val << FLG_INTERRUPT_BIT) & FLG_INTERRUPT);
}

VOID setDF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_DIRECTION) |
                                (((ULONG)val << FLG_DIRECTION_BIT) & FLG_DIRECTION);
}

VOID setOF  (ULONG val) {
    state._eflags = (state._eflags & ~FLG_OVERFLOW) |
                                (((ULONG)val << FLG_OVERFLOW_BIT) & FLG_OVERFLOW);
}

VOID setNT  (ULONG val) {
    state._eflags = (state._eflags & ~0x4000) |
                                (((ULONG)val << 14) & 0x4000);
}

VOID setMSW (USHORT val) {
    (USHORT)state._cr0 = val ;
}

VOID setCR0 (ULONG val) {
    state._cr0 = val ;
}

VOID setPG (ULONG val) {
    state._cr0 = (state._cr0 & ~0x80000000 | ((val) & 1) << 31);
}

VOID setSTATUS(USHORT val) {
    state._eflags = (state._eflags & 0xFFFF0000) | val;
}



VOID setEFLAGS (ULONG val) {
    state._eflags = val;
}

VOID setCS_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._cs.base = base;
    state._cs.limit = limit;
    state._cs.ar = ar;
}

VOID setDS_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._ds.base = base;
    state._ds.limit = limit;
    state._ds.ar = ar;
}

VOID setES_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._es.base = base;
    state._es.limit = limit;
    state._es.ar = ar;
}

VOID setFS_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._fs.base = base;
    state._fs.limit = limit;
    state._fs.ar = ar;
}

VOID setGS_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._gs.base = base;
    state._gs.limit = limit;
    state._gs.ar = ar;
}

VOID setSS_BASE_LIMIT_AR(ULONG base, ULONG limit, USHORT ar) {
    state._ss.base = base;
    state._ss.limit = limit;
    state._ss.ar = ar;
}

VOID setIDT_BASE_LIMIT(ULONG base, USHORT limit)
{
    state._idt.base = base;
    state._idt.limit = limit;
}


VOID setCPL(ULONG val) { }


#define DR7_VALID_BITS 0xffff03ff
#define DR6_VALID_BITS 0x0000e00f

VOID moveToDebugRegister(ULONG debugRegister, ULONG src)
{
    if (GLOBAL_nanoDebugControl & NANO_ENABLED)
    {
        DWORD bytes;

        haxdbg.dr[debugRegister] = src;
        DeviceIoControl(hVCPU, HAX_IOCTL_VCPU_DEBUG, &haxdbg, sizeof(haxdbg), NULL, 0, &bytes, NULL);
    }
    else
    {
        // Not sure if we want that.. 
        switch (debugRegister)
        {
            case 0: state._dr0 = src; break;
            case 1: state._dr1 = src; break;
            case 2: state._dr2 = src; break;
            case 3: state._dr3 = src; break;    // setup BPX
            case 4:   /* Reserved */
            case 5: break;
            case 6: state._dr6 = src & DR6_VALID_BITS; break;
            case 7: state._dr7 = src & DR7_VALID_BITS; break;   // setup BPX
        }
    }
}

//
// FPU status words are only demanded by debugger, so we can be wasteful
// and request FPU status just on demand
//
IU32 a_getNpxStatusReg ()
{
    struct fx_layout fl;
    DWORD bytes;

    DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_GET_FPU, NULL, 0, &fl, sizeof(fl), &bytes, NULL);
    return fl.fsw;
}

IU32 a_getNpxControlReg ()
{
    struct fx_layout fl;
    DWORD bytes;

    DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_GET_FPU, NULL, 0, &fl, sizeof(fl), &bytes, NULL);
    return fl.fcw;
}

IU32 a_getNpxTagwordReg ()
{
    struct fx_layout fl;
    DWORD bytes;

    DeviceIoControl(hVCPU, HAX_VCPU_IOCTL_GET_FPU, NULL, 0, &fl, sizeof(fl), &bytes, NULL);
    return fl.ftw;
}

CHAR *a_getNpxStackReg (IU32 reg_num, CHAR * dumpStore)
{
    strcpy(dumpStore, "not_impl");
    return dumpStore;
}


VOID setSnaffleDataDebugExcpn(IBOOL dosnaffle)
{
    setNT(dosnaffle & 0xFF);
}

PX86CONTEXT
getIntelRegistersPointer(
    VOID
    )
/*++

Routine Description:

    Return Address on Intel Registers for WOW Fast Access

Arguments:

    None

Return Value:

    Pointer to Intel Registers x86 Context Record


--*/
{
    VdmTib.VdmContext.SegGs = state._gs.selector;
    VdmTib.VdmContext.SegFs = state._fs.selector;
    VdmTib.VdmContext.SegEs = state._es.selector;
    VdmTib.VdmContext.SegDs = state._ds.selector;
    VdmTib.VdmContext.SegCs = state._cs.selector;
    VdmTib.VdmContext.SegSs = state._ss.selector;

    VdmTib.VdmContext.Edi = state._edi;
    VdmTib.VdmContext.Esi = state._esi;
    VdmTib.VdmContext.Ebx = state._ebx;
    VdmTib.VdmContext.Edx = state._edx;
    VdmTib.VdmContext.Ecx = state._ecx;
    VdmTib.VdmContext.Eax = state._eax;

    VdmTib.VdmContext.Ebp = state._ebp;
    VdmTib.VdmContext.Eip = state._eip;
    VdmTib.VdmContext.EFlags = state._eflags & ~2;
    VdmTib.VdmContext.Esp = state._esp;

    return &(VdmTib.VdmContext);
}



