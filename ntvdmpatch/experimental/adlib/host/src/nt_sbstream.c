/***************************************************************************
*
*    nt_sbstream.c
*
*    SoundBlaster DSP DMA playback engine, DOSBox style.
*
*    The original NT DSP emulation (nt_sbdsp.c) copied a whole DMA block
*    out of guest memory when the block started, queued it to waveOut in
*    512 byte bursts and raised the block-end IRQ from a millisecond
*    WaitForMultipleObjects timeout. Only about one block was ever queued
*    ahead, so any jitter in IRQ delivery (HAXM/WHP injection, VM exits)
*    or in waveOut drained the queue and playback became choppy.
*
*    This engine works the way real hardware (and DOSBox) does:
*
*    - One continuous waveOut stream (44.1 kHz, 16 bit, stereo) runs as
*      long as the DSP is in use. Silence is played while idle.
*    - A high priority thread ticks every millisecond. It keeps the stream
*      filled to (device play position + lead) and, while doing so,
*      advances the DSP at its programmed sample rate. Every DSP sample
*      reads one byte from guest memory through the emulated 8237 DMA
*      channel, whose current address/count registers are updated live
*      (terminal count, auto-init reload, mask after TC).
*    - The block-end IRQ is raised the moment the DSP block counter runs
*      out, i.e. at the correct sample-clock time. Like on a real SB it
*      stays pending until the guest acknowledges it by reading 2xEh.
*    - Single-cycle restarts: when a single-cycle block ends, output is
*      briefly held back so the guest can program the next block from its
*      IRQ handler without an audible gap.
*
*    The guest therefore sees DMA progress and IRQs locked to the real
*    output clock, independent of how fast the CPU emulation runs.
*
*    SB16 (DSP 4.05) is emulated when BLASTER contains T6 (nt_sb.c sets
*    SbCardType, and SbHdmaChannel from Hx): DSP commands Bxh/Cxh (8/16
*    bit, mono/stereo, signed/unsigned, single-cycle/auto-init), 41h/42h
*    sample rate, D5h/D6h/D9h, 45h/47h, F3h, E3h; 16-bit DMA on channels
*    5-7; the 16-bit IRQ is acknowledged through 2xFh. The CT1745 mixer
*    lives in nt_sbmxr.c. The output stream is stereo; SB Pro stereo
*    (mixer 0Eh bit 1) applies to the 8-bit commands in SB16 mode.
*    Recording (SB16 Bxh/Cxh with bit 3, classic 24h/2Ch/98h/99h, SB Pro
*    stereo input A8h) captures from the default waveIn device at 44.1 kHz
*    stereo and writes the resampled data through the DMA channel; without
*    a recording device silence is written. The device is opened on the
*    first input transfer and closed after SBS_IN_IDLE_MS without one.
*
*    Environment:
*      NTVDM_SB_LEGACY=1     use the original NT engine instead
*      NTVDM_SB_LEAD_MS=n    output lead in ms (default 40, 15..150)
*      NTVDM_SB_IRQQUEUE=0   drop block-end IRQs that occur while the
*                            previous one is unacknowledged (real SB)
*      NTVDM_SB_EOIGAP_MS=n  hold a block-end IRQ until n ms after the
*                            previous one's EOI (default: one block on
*                            CCPU, 0 = off on HAXM/WHP)
*
***************************************************************************/

#include <nt.h>
#include <ntrtl.h>
#include <nturtl.h>
#include <windows.h>
#include <stdlib.h>
#include "insignia.h"
#include "host_def.h"
#include "ios.h"
#include "ica.h"
#include "xt.h"
#include "dma.h"
#include "nt_eoi.h"
#include "sim32.h"
#include "nt_vdd.h"
#include "sndblst.h"
#include "nt_sb.h"

/*****************************************************************************
*
*    Configuration
*
*****************************************************************************/

#define SBS_OUT_RATE        44100       // output stream rate
#define SBS_HDR_SAMPLES     220         // 5 ms per waveOut header
#define SBS_NUM_HDRS        48          // 240 ms of headers
#define SBS_DEF_LEAD_MS     40          // default output lead
#define SBS_GAP_MS          12          // max hold-back for single-cycle restart
#define SBS_IRQ_STUCK_MS    500         // re-raise an unacknowledged IRQ after this
#define SBS_IRQ_BACKLOG     8           // max block-end IRQs queued behind a pending one
#define SBS_IDLE_SLOW_MS    2000        // idle this long -> tick every 10 ms

/*****************************************************************************
*
*    Externals from nt_sbdsp.c
*
*****************************************************************************/

extern DWORD    TimeConstant;
extern DWORD    SBBlockSize;
extern UINT     WaveOutDevice;

//
// Card type from BLASTER Tx (set by nt_sb.c): 6 = SB16, anything else is
// the classic SB 2.0. SbHdmaChannel is BLASTER Hx (0xFFFF = none: 16-bit
// transfers then use the 8-bit channel, like a ViBRA without high DMA).
// BLASTER is read when the first command starts, i.e. after the CONFIG.NT
// drivers (Creative's CTSB16.SYS checks for an SB16 at load time); until
// then the card is an SB16 with H5, the default of AUTOEXEC.NT.
//

ULONG           SbCardType = 6;
USHORT          SbHdmaChannel = 5;

#define SBS_IRQ8            1           // 8-bit DMA / F2h IRQ, ack via 2xEh
#define SBS_IRQ16           2           // 16-bit DMA / F3h IRQ, ack via 2xFh

/*****************************************************************************
*
*    State
*
*****************************************************************************/

typedef enum {
    SBS_IDLE,                   // no transfer, output silence
    SBS_RUN,                    // DMA transfer in progress
    SBS_WAIT                    // single-cycle block ended, await restart
} SBS_STATE;

typedef struct {
    DMA_CNTRL  *dcp;
    WORD        ch;
    WORD        addr;
    WORD        count;
    BYTE       *base;
    BOOL        masked;
    BOOL        autoinit;
    BOOL        tc;
    BOOL        nowMasked;
    BOOL        dirty;
    BOOL        wide;           // 16-bit channel (5-7): word units
} SBS_DMA;

typedef MMRESULT (WINAPI *TIMEPERIODPROC)(UINT);

static BOOL             SbsInitDone = FALSE;
static BOOL             SbsCsInit = FALSE;      // critical sections created
static BOOL             SbsStuck = FALSE;       // engine thread did not stop
static BOOL             SbsOn = FALSE;          // engine in use
static CRITICAL_SECTION SbsLock;
static HANDLE           SbsThread = NULL;
static HANDLE           SbsWake = NULL;
static volatile BOOL    SbsExit = FALSE;

static HWAVEOUT         SbsWave = NULL;
static WAVEHDR          SbsHdr[SBS_NUM_HDRS];
static SHORT           *SbsPcm = NULL;
static ULONG            SbsHdrIdx = 0;
static ULONG            SbsHdrFill = 0;

static ULONGLONG        SbsGenerated = 0;       // output samples generated
static ULONGLONG        SbsSubmitted = 0;       // output samples queued to waveOut
static ULONG            SbsLeadSamples;

static LARGE_INTEGER    SbsQpf;
static LONGLONG         SbsStartQpc;
static DWORD            SbsLastPos = 0;
static ULONGLONG        SbsDevPos64 = 0;
static LONGLONG         SbsPosQpc = 0;

static SBS_STATE        SbsState = SBS_IDLE;
static BOOL             SbsAuto = FALSE;
static BOOL             SbsHS = FALSE;
static BOOL             SbsPaused = FALSE;
static BOOL             SbsExitAuto = FALSE;
static BOOL             SbsSilence = FALSE;     // DSP 0x80 silence block
static BOOL             SbsSpeaker = TRUE;
static LONG             SbsGainL = 256;         // mixer gain, 8.8 fixed point
static LONG             SbsGainR = 256;
static ULONG            SbsBlockLen = 0x800;
static ULONG            SbsBlockLeft = 0;
static ULONG            SbsRate = 11111;
static ULONG            SbsFrac = 0;
static LONG             SbsPrev = 0;
static LONG             SbsCur = 0;
static LONG             SbsPrevR = 0;
static LONG             SbsCurR = 0;

//
// Format of the running transfer (SbsLock). The classic commands are 8-bit
// unsigned mono on the 8-bit channel at the time-constant rate (stereo with
// half the frame rate when SB Pro stereo is on); SB16 Bxh/Cxh set them.
//

static BOOL             SbsFmt16 = FALSE;       // 16-bit samples
static BOOL             SbsFmtSigned = FALSE;
static BOOL             SbsFmtStereo = FALSE;
static BOOL             SbsXferIn = FALSE;      // input: consume DMA only
static BOOL             SbsRateDsp4 = FALSE;    // rate from 41h/42h, not the TC
static USHORT           SbsXferDma = 1;
static BYTE             SbsXferKind = SBS_IRQ8;
static ULONG            SbsRate41 = 22050;      // DSP 41h/42h sample rate
static BOOL             SbsProStereo = FALSE;   // mixer 0Eh bit 1
static BOOL             SbsInStereo = FALSE;    // DSP A8h (A0h: mono)

//
// Recording (engine thread only, except SbsInFailed, cleared on reset).
//

#define SBS_IN_HDRS         8
#define SBS_IN_HDR_FRAMES   882                 // 20 ms
#define SBS_IN_RING         32768               // frames, power of 2
#define SBS_IN_IDLE_MS      2000

typedef MMRESULT (WINAPI *WIOPENPROC)(HWAVEIN *, UINT, WAVEFORMATEX *, DWORD, DWORD, DWORD);
typedef MMRESULT (WINAPI *WIHDRPROC)(HWAVEIN, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *WIDEVPROC)(HWAVEIN);

static WIOPENPROC       WiOpen;
static WIHDRPROC        WiPrepare, WiUnprepare, WiAdd;
static WIDEVPROC        WiStart, WiReset, WiClose;
static HWAVEIN          SbsIn = NULL;
static WAVEHDR          SbsInHdr[SBS_IN_HDRS];
static SHORT           *SbsInPcm = NULL;
static ULONG            SbsInNext = 0;          // next header to complete
static SHORT            SbsInRing[SBS_IN_RING * 2];
static ULONG            SbsInW = 0;             // frames written (wraps)
static ULONG            SbsInR = 0;             // frames read
static ULONG            SbsInAcc = 0;
static LONG             SbsInL = 0, SbsInRr = 0;  // last frame read
static volatile BOOL    SbsInFailed = FALSE;    // no device: write silence
static LONGLONG         SbsInUsedQpc = 0;
static ULONG            StInFrames, StInUnder;

//
// SB16 DSP command parameters and the DSP read queue (E1h/E3h replies),
// CPU thread only.
//

static BYTE             SbsCmd;
static BYTE             SbsArg[4];
static ULONG            SbsArgN = 0;
static ULONG            SbsArgNeed = 0;
static BYTE             SbsOutQ[64];
static ULONG            SbsOutHead = 0;
static ULONG            SbsOutTail = 0;
static LONGLONG         SbsWaitQpc = 0;
static LONGLONG         SbsActiveQpc = 0;

//
// IRQ state, protected by SbsIrqLock. A real SB drops a block-end IRQ that
// occurs while the previous one is still unacknowledged. Games that mix one
// block per IRQ (BLOOD) then never refill that block, and under emulation
// their handlers can be slow enough for this to happen constantly. So we
// queue such IRQs and deliver the next one once the previous one is
// finished: acknowledged via 2xEh AND its EOI seen (or, for a guest that
// never sends a specific EOI for the line, SBS_REPLAY_NOEOI_MS after the
// acknowledge). Replaying at the 2xEh read itself raised the next IRQ while
// the guest was still inside its handler; DOOM under CCPU, whose handler
// re-enables interrupts and is slow enough to keep the queue full, was
// re-entered until DOS/4GW gave up mid-game. The replay is made by the
// engine thread: the EOI hook runs with the ICA lock held, so it only sets
// SbsEoiSeen (taking SbsIrqLock there would invert the lock order).
//

#define SBS_REPLAY_NOEOI_MS 20

static CRITICAL_SECTION SbsIrqLock;
static BOOL             SbsIrqPending = FALSE;
static BYTE             SbsIrqKind = SBS_IRQ8;  // kind of the pending IRQ
static ULONG            SbsIrqBacklog = 0;
static BYTE             SbsBacklogKind = SBS_IRQ8;
static LONGLONG         SbsIrqQpc = 0;
static LONGLONG         SbsAckQpc = 0;          // when the last IRQ was acknowledged
static LONG volatile    SbsEoiSeen = 0;         // EOI on the SB line since the last raise
static BOOL             SbsIrqQueue = TRUE;     // NTVDM_SB_IRQQUEUE=0: drop like a real SB
static int              SbsHookLine = -1;       // line the EOI hook is registered on

//
// Guest-paced delivery (NTVDM_SB_EOIGAP_MS). The block-end clock does not
// care how fast the guest runs. Under CCPU, DOOM's DMX handler sends its EOI
// and then still runs for milliseconds with interrupts enabled; a block end
// falling into that window nests the handler, and with the handler slower
// than a block this repeats until DOS/4GW dies with a stack fault (exception
// 0Ch, EXT) mid-game. The legacy engine never did this because it raised
// the next block-end IRQ only after the EOI of the previous one. With a gap
// set, a block end is held back until the previous IRQ was acknowledged,
// its EOI seen and the gap has passed since that EOI; it is deferred, not
// dropped. Default: one block period on CCPU, off (0) on the hypervisor
// back ends, whose handlers finish in microseconds.
//
#define SBS_EOIGAP_BLOCK    0xFFFFFFFF          // gap = one block period
static ULONG            SbsEoiGapMs = 0;
static BOOL             SbsEoiNoted = TRUE;     // SbsEoiQpc valid for the last IRQ
static LONGLONG         SbsEoiQpc = 0;

//
// Statistics (NTVDM_SB_STATS=1), printed with OutputDebugStringA every 2 s.
//

typedef struct {
    WORD    addr;
    ULONG   hash;
} SBS_BLKHASH;

static BOOL             SbsStats = FALSE;
static LONGLONG         SbsStatQpc = 0;
static LONGLONG         SbsLastTickQpc = 0;
static ULONG            StBlocks, StIrq, StIrqSupp, StIrqStuck, StAcks;
static ULONG            StAckMaxUs, StTickMaxUs, StUnderruns, StStall;
static ULONG            StStale, StHashed, StUnknown, StStarts, StReplay;
static ULONGLONG        StAckSumUs;
static LONGLONG         SbsInjQpc = 0;          // when the pending SB IRQ was injected
static ULONG            StDlvMaxUs, StHndMaxUs, StDlvN, StNoInj, StI0Pre, StI0In;
static ULONGLONG        StDlvSumUs, StHndSumUs;
static BOOL             SbsUnderrun = FALSE;
static WORD             SbsBlkAddr;
static ULONG            SbsHash;
static BYTE             SbsHashMin, SbsHashMax;
static SBS_BLKHASH      SbsBlkHash[16];
static ULONG            SbsBlkHashNext;

static TIMEPERIODPROC   SbsTimeBeginPeriod = NULL;
static TIMEPERIODPROC   SbsTimeEndPeriod = NULL;

/*****************************************************************************
*
*    Helpers
*
*****************************************************************************/

static LONGLONG
SbsNow(
    VOID
    )
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static LONGLONG
SbsMsToQpc(
    ULONG ms
    )
{
    return (SbsQpf.QuadPart * ms) / 1000;
}

static ULONG
SbsRateFromTC(
    VOID
    )
{
    DWORD tc = TimeConstant;

    if (tc > 0xEA) {
        tc = 0xEA;
    }
    return 1000000 / (256 - tc);
}

//
// Frame rate of the running transfer, SbsLock held. The time constant
// counts samples of all channels (SB Pro stereo: TC = 256 - 1000000 /
// (2 * rate)); 41h/42h give the frame rate directly.
//

static ULONG
SbsXferRate(
    VOID
    )
{
    if (SbsRateDsp4) {
        return SbsRate41;
    }
    return SbsFmtStereo ? SbsRateFromTC() / 2 : SbsRateFromTC();
}

static ULONG
SbsEnvUlong(
    LPCSTR name,
    ULONG def
    )
{
    char buf[16];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));

    if (n == 0 || n >= sizeof(buf)) {
        return def;
    }
    return (ULONG)strtoul(buf, NULL, 0);
}

//
// The SB's IRQ as a line of the two 8259s: BLASTER I2 is IRQ 9 on an AT
// (the cascade input), I8-I15 are on the slave.
//

static int
SbsIrqLine(
    VOID
    )
{
    return SbInterrupt == 2 ? 9 : (int)(SbInterrupt & 15);
}

static VOID
SbsHwInt(
    VOID
    )
{
    int line = SbsIrqLine();

    if (line >= 8) {
        ica_hw_interrupt(ICA_SLAVE, line - 8, 1);
    } else {
        ica_hw_interrupt(ICA_MASTER, line, 1);
    }
}

//
// Raise the SB IRQ unless one is still pending (unacknowledged).
// Must not be called with SbsLock held.
//

static BOOL SbsGuestReady(LONGLONG now);

static VOID
SbsRaiseIrq(
    BYTE kind
    )
{
    LONGLONG now = SbsNow();

    EnterCriticalSection(&SbsIrqLock);
    if (SbsIrqPending) {
        if (now - SbsIrqQpc < SbsMsToQpc(SBS_IRQ_STUCK_MS)) {
            StIrqSupp++;
            if (SbsIrqQueue && SbsIrqBacklog < SBS_IRQ_BACKLOG) {
                SbsIrqBacklog++;
                SbsBacklogKind = kind;
            }
            LeaveCriticalSection(&SbsIrqLock);
            return;
        }
        StIrqStuck++;
        SbsIrqBacklog = 0;
        dprintf1(("SBS: IRQ not acknowledged for %d ms, re-raising", SBS_IRQ_STUCK_MS));
    } else if (!SbsGuestReady(now)) {
        // previous handler not finished: defer (SbsReplayIrq delivers it)
        StIrqSupp++;
        if (SbsIrqBacklog == 0 ||
            (SbsIrqQueue && SbsIrqBacklog < SBS_IRQ_BACKLOG)) {
            SbsIrqBacklog++;
            SbsBacklogKind = kind;
        }
        LeaveCriticalSection(&SbsIrqLock);
        return;
    }
    SbsIrqPending = TRUE;
    SbsIrqKind = kind;
    StIrq++;
    SbsIrqQpc = now;
    SbsInjQpc = 0;
    InterlockedExchange((LONG *)&SbsEoiSeen, 0);
    SbsEoiNoted = FALSE;
    SbsHwInt();
    LeaveCriticalSection(&SbsIrqLock);
}

//
// Pacing gate, SbsIrqLock held: TRUE if a new block-end IRQ may be raised.
//

static BOOL
SbsGuestReady(
    LONGLONG now
    )
{
    LONGLONG gap;

    if (SbsEoiGapMs == 0) {
        return TRUE;
    }
    if (SbsEoiSeen && !SbsEoiNoted) {
        SbsEoiQpc = now;            // EOI hook wakes us, so this is <= 1 ms late
        SbsEoiNoted = TRUE;
    }
    if (!SbsEoiNoted) {
        // no EOI yet: fall back to the acknowledge for guests without one
        return now - SbsAckQpc >= SbsMsToQpc(SBS_REPLAY_NOEOI_MS);
    }
    if (SbsEoiGapMs == SBS_EOIGAP_BLOCK) {
        gap = (LONGLONG)SbsBlockLen * SbsQpf.QuadPart /
              ((SbsRate ? SbsRate : 11025) * (SbsFmtStereo ? 2 : 1));
    } else {
        gap = SbsMsToQpc(SbsEoiGapMs);
    }
    return now - SbsEoiQpc >= gap;
}

//
// Deliver the next queued block-end IRQ once the previous one is finished.
// Engine thread only. Must not be called with SbsLock held.
//

static VOID
SbsReplayIrq(
    LONGLONG now
    )
{
    EnterCriticalSection(&SbsIrqLock);
    if (!SbsIrqPending && SbsIrqBacklog != 0 &&
        (SbsEoiGapMs != 0 ? SbsGuestReady(now) :
         (SbsEoiSeen || now - SbsAckQpc >= SbsMsToQpc(SBS_REPLAY_NOEOI_MS)))) {
        SbsIrqBacklog--;
        SbsIrqPending = TRUE;
        SbsIrqKind = SbsBacklogKind;
        SbsIrqQpc = now;
        SbsInjQpc = 0;
        StReplay++;
        InterlockedExchange((LONG *)&SbsEoiSeen, 0);
        SbsEoiNoted = FALSE;
        SbsHwInt();
    }
    LeaveCriticalSection(&SbsIrqLock);
}

//
// EOI hook on the SB line. Runs on the CPU thread with the ICA lock held:
// only record the EOI and wake the engine thread.
//

static VOID
SbsEoiHook(
    int IrqLine,
    int CallCount
    )
{
    UNREFERENCED_PARAMETER(IrqLine);
    UNREFERENCED_PARAMETER(CallCount);

    InterlockedExchange((LONG *)&SbsEoiSeen, 1);
    if (SbsWake != NULL) {
        SetEvent(SbsWake);
    }
}

/*****************************************************************************
*
*    Emulated 8237 channel access
*
*****************************************************************************/

static VOID
SbsDmaLoad(
    SBS_DMA *d,
    USHORT channel
    )
{
    DMA_ADAPT *adp = dmaGetAdaptor();
    WORD page;
    PUCHAR p;

    d->dcp = &adp->controller[dma_physical_controller(channel)];
    d->ch = (WORD)dma_physical_channel(channel);
    d->wide = channel >= 4;
    d->addr = ((WORD)d->dcp->current_address[d->ch][1] << 8) |
              (WORD)d->dcp->current_address[d->ch][0];
    d->count = ((WORD)d->dcp->current_count[d->ch][1] << 8) |
               (WORD)d->dcp->current_count[d->ch][0];
    d->masked = (d->dcp->mask & (1 << d->ch)) != 0;
    d->autoinit = d->dcp->mode[d->ch].bits.auto_init != 0;
    d->tc = FALSE;
    d->nowMasked = FALSE;
    d->dirty = FALSE;

    //
    // Only conventional memory is reachable this way (same limit as the
    // original engine); ISA DMA buffers of DOS games live there.
    //

    //
    // 16-bit channels count words and ignore page bit 0
    // (dma_system_address).
    //

    page = (WORD)adp->pages.page[channel];
    if (d->wide) {
        page &= 0xFE;
    }
    d->base = NULL;
    if (page < 0x10) {
        p = Sim32pGetVDMPointer(((ULONG)page) << (12 + 16), 0);
        if (p != NULL && p != (PUCHAR)-1L) {
            d->base = p;
        }
    }
}

static BOOL
SbsDmaGet(
    SBS_DMA *d,
    WORD *pw
    )
{
    if (d->masked || d->base == NULL) {
        return FALSE;
    }
    if (d->wide) {
        *pw = (WORD)d->base[(ULONG)d->addr * 2] |
              ((WORD)d->base[(ULONG)d->addr * 2 + 1] << 8);
    } else {
        *pw = d->base[d->addr];
    }
    d->addr++;
    d->count--;
    d->dirty = TRUE;
    if (d->count == 0xFFFF) {
        d->tc = TRUE;
        if (d->autoinit) {
            d->addr = ((WORD)d->dcp->base_address[d->ch][1] << 8) |
                      (WORD)d->dcp->base_address[d->ch][0];
            d->count = ((WORD)d->dcp->base_count[d->ch][1] << 8) |
                       (WORD)d->dcp->base_count[d->ch][0];
        } else {
            d->masked = TRUE;
            d->nowMasked = TRUE;
        }
    }
    return TRUE;
}

//
// Write one DMA unit (input transfers): byte, or word on a 16-bit channel.
//

static BOOL
SbsDmaPut(
    SBS_DMA *d,
    WORD w
    )
{
    if (d->masked || d->base == NULL) {
        return FALSE;
    }
    if (d->wide) {
        d->base[(ULONG)d->addr * 2] = LOBYTE(w);
        d->base[(ULONG)d->addr * 2 + 1] = HIBYTE(w);
    } else {
        d->base[d->addr] = LOBYTE(w);
    }
    d->addr++;
    d->count--;
    d->dirty = TRUE;
    if (d->count == 0xFFFF) {
        d->tc = TRUE;
        if (d->autoinit) {
            d->addr = ((WORD)d->dcp->base_address[d->ch][1] << 8) |
                      (WORD)d->dcp->base_address[d->ch][0];
            d->count = ((WORD)d->dcp->base_count[d->ch][1] << 8) |
                       (WORD)d->dcp->base_count[d->ch][0];
        } else {
            d->masked = TRUE;
            d->nowMasked = TRUE;
        }
    }
    return TRUE;
}

static VOID
SbsDmaStore(
    SBS_DMA *d
    )
{
    if (!d->dirty) {
        return;
    }
    d->dcp->current_address[d->ch][1] = (half_word)HIBYTE(d->addr);
    d->dcp->current_address[d->ch][0] = (half_word)LOBYTE(d->addr);
    d->dcp->current_count[d->ch][1] = (half_word)HIBYTE(d->count);
    d->dcp->current_count[d->ch][0] = (half_word)LOBYTE(d->count);
    if (d->tc) {
        d->dcp->status.all |= (half_word)(1 << d->ch);
    }
    if (d->nowMasked) {
        d->dcp->mask |= (half_word)(1 << d->ch);
    }
}

/*****************************************************************************
*
*    Output stream
*
*****************************************************************************/

static BOOL
SbsOpenWave(
    VOID
    )
{
    WAVEFORMATEX wfx;
    ULONG i;
    MMRESULT rc;

    SbsHdrIdx = SbsHdrFill = 0;
    SbsGenerated = SbsSubmitted = 0;
    SbsLastPos = 0;
    SbsDevPos64 = 0;
    SbsPosQpc = 0;

    SbsPcm = (SHORT *)VirtualAlloc(NULL,
                                   SBS_NUM_HDRS * SBS_HDR_SAMPLES * 2 * sizeof(SHORT),
                                   MEM_RESERVE | MEM_COMMIT,
                                   PAGE_READWRITE);
    if (SbsPcm == NULL) {
        return FALSE;
    }

    RtlZeroMemory(&wfx, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = SBS_OUT_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = SBS_OUT_RATE * 4;

    rc = OpenProc(&SbsWave, WaveOutDevice, &wfx, 0, 0, CALLBACK_NULL);
    if (rc != MMSYSERR_NOERROR) {
        rc = OpenProc(&SbsWave, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    }
    if (rc != MMSYSERR_NOERROR) {
        dprintf1(("SBS: waveOutOpen failed %d", rc));
        SbsWave = NULL;
        return FALSE;
    }

    for (i = 0; i < SBS_NUM_HDRS; i++) {
        RtlZeroMemory(&SbsHdr[i], sizeof(WAVEHDR));
        SbsHdr[i].lpData = (LPSTR)(SbsPcm + i * SBS_HDR_SAMPLES * 2);
        SbsHdr[i].dwBufferLength = SBS_HDR_SAMPLES * 2 * sizeof(SHORT);
        PrepareHeaderProc(SbsWave, &SbsHdr[i], sizeof(WAVEHDR));
    }
    return TRUE;
}

static VOID
SbsCloseWave(
    VOID
    )
{
    ULONG i;

    if (SbsWave != NULL) {
        ResetProc(SbsWave);
        for (i = 0; i < SBS_NUM_HDRS; i++) {
            UnprepareHeaderProc(SbsWave, &SbsHdr[i], sizeof(WAVEHDR));
        }
        CloseProc(SbsWave);
        SbsWave = NULL;
    }
    if (SbsPcm != NULL) {
        VirtualFree(SbsPcm, 0, MEM_RELEASE);
        SbsPcm = NULL;
    }
}

//
// Estimated device play position in output samples. waveOutGetPosition
// can be coarse, so extrapolate with QPC between updates, but never past
// what has actually been queued.
//

static ULONGLONG
SbsDevPos(
    VOID
    )
{
    MMTIME mt;
    LONGLONG now = SbsNow();
    ULONGLONG est, ext;
    DWORD pos;

    if (SbsWave == NULL) {
        //
        // No output device: run on the QPC clock alone so the guest still
        // sees a working card.
        //
        return (ULONGLONG)((now - SbsStartQpc) * SBS_OUT_RATE / SbsQpf.QuadPart);
    }

    mt.wType = TIME_SAMPLES;
    if (GetPositionProc(SbsWave, &mt, sizeof(MMTIME)) != MMSYSERR_NOERROR) {
        return SbsDevPos64;
    }
    if (mt.wType == TIME_SAMPLES) {
        pos = mt.u.sample;
    } else if (mt.wType == TIME_BYTES) {
        pos = mt.u.cb / 4;
    } else {
        return SbsDevPos64;
    }

    if (pos != SbsLastPos) {
        SbsDevPos64 += (DWORD)(pos - SbsLastPos);
        SbsLastPos = pos;
        SbsPosQpc = now;
        return SbsDevPos64;
    }

    ext = (ULONGLONG)((now - SbsPosQpc) * SBS_OUT_RATE / SbsQpf.QuadPart);
    if (ext > SBS_OUT_RATE / 64) {          // ~15 ms
        ext = SBS_OUT_RATE / 64;
    }
    est = SbsDevPos64 + ext;
    if (est > SbsSubmitted) {
        est = SbsSubmitted;
    }
    return est;
}

//
// Returns FALSE if the next header is still owned by the device.
//

static BOOL
SbsCanPut(
    VOID
    )
{
    if (SbsWave == NULL || SbsHdrFill != 0) {
        return TRUE;
    }
    return (SbsHdr[SbsHdrIdx].dwFlags & WHDR_INQUEUE) == 0;
}

static SHORT
SbsClip(
    LONG s
    )
{
    if (s > 32767) {
        return 32767;
    } else if (s < -32768) {
        return -32768;
    }
    return (SHORT)s;
}

static VOID
SbsPut(
    LONG l,
    LONG r
    )
{
    SHORT *p;

    SbsGenerated++;
    if (SbsWave == NULL) {
        return;
    }
    p = &SbsPcm[(SbsHdrIdx * SBS_HDR_SAMPLES + SbsHdrFill) * 2];
    p[0] = SbsClip(l);
    p[1] = SbsClip(r);
    if (++SbsHdrFill == SBS_HDR_SAMPLES) {
        WriteProc(SbsWave, &SbsHdr[SbsHdrIdx], sizeof(WAVEHDR));
        SbsSubmitted += SBS_HDR_SAMPLES;
        SbsHdrFill = 0;
        SbsHdrIdx = (SbsHdrIdx + 1) % SBS_NUM_HDRS;
    }
}

/*****************************************************************************
*
*    Recording device (engine thread)
*
*****************************************************************************/

static VOID
SbsInClose(
    VOID
    )
{
    ULONG i;

    if (SbsIn != NULL) {
        WiReset(SbsIn);
        for (i = 0; i < SBS_IN_HDRS; i++) {
            WiUnprepare(SbsIn, &SbsInHdr[i], sizeof(WAVEHDR));
        }
        WiClose(SbsIn);
        SbsIn = NULL;
    }
    if (SbsInPcm != NULL) {
        VirtualFree(SbsInPcm, 0, MEM_RELEASE);
        SbsInPcm = NULL;
    }
}

static BOOL
SbsInOpen(
    VOID
    )
{
    WAVEFORMATEX wfx;
    ULONG i;

    if (WiOpen == NULL) {
        return FALSE;
    }
    SbsInPcm = (SHORT *)VirtualAlloc(NULL,
                                     SBS_IN_HDRS * SBS_IN_HDR_FRAMES * 2 * sizeof(SHORT),
                                     MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (SbsInPcm == NULL) {
        return FALSE;
    }
    RtlZeroMemory(&wfx, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = SBS_OUT_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = SBS_OUT_RATE * 4;
    if (WiOpen(&SbsIn, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        SbsIn = NULL;
        SbsInClose();
        return FALSE;
    }
    for (i = 0; i < SBS_IN_HDRS; i++) {
        RtlZeroMemory(&SbsInHdr[i], sizeof(WAVEHDR));
        SbsInHdr[i].lpData = (LPSTR)(SbsInPcm + i * SBS_IN_HDR_FRAMES * 2);
        SbsInHdr[i].dwBufferLength = SBS_IN_HDR_FRAMES * 4;
        WiPrepare(SbsIn, &SbsInHdr[i], sizeof(WAVEHDR));
        WiAdd(SbsIn, &SbsInHdr[i], sizeof(WAVEHDR));
    }
    SbsInNext = 0;
    SbsInW = SbsInR = 0;
    if (WiStart(SbsIn) != MMSYSERR_NOERROR) {
        SbsInClose();
        return FALSE;
    }
    return TRUE;
}

//
// Open the device while input transfers run, close it when idle, and move
// completed capture buffers into the ring.
//

static VOID
SbsInService(
    LONGLONG now
    )
{
    WAVEHDR *h;
    SHORT *src;
    ULONG n, i;

    if (SbsState == SBS_RUN && SbsXferIn) {
        SbsInUsedQpc = now;
        if (SbsIn == NULL && !SbsInFailed && !SbsInOpen()) {
            SbsInFailed = TRUE;
            dprintf1(("SBS: no recording device, recording silence"));
        }
    } else if (SbsIn != NULL && now - SbsInUsedQpc > SbsMsToQpc(SBS_IN_IDLE_MS)) {
        SbsInClose();
    }
    if (SbsIn == NULL) {
        return;
    }
    for (;;) {
        h = &SbsInHdr[SbsInNext];
        if (!(h->dwFlags & WHDR_DONE)) {
            break;
        }
        n = h->dwBytesRecorded / 4;
        src = (SHORT *)h->lpData;
        for (i = 0; i < n; i++) {
            SbsInRing[(SbsInW & (SBS_IN_RING - 1)) * 2] = src[i * 2];
            SbsInRing[(SbsInW & (SBS_IN_RING - 1)) * 2 + 1] = src[i * 2 + 1];
            SbsInW++;
        }
        h->dwFlags &= ~WHDR_DONE;
        h->dwBytesRecorded = 0;
        WiAdd(SbsIn, h, sizeof(WAVEHDR));
        SbsInNext = (SbsInNext + 1) % SBS_IN_HDRS;
    }
}

//
// Next captured frame at the transfer's frame rate (box-filtered from
// 44.1 kHz), SbsLock held. Holds the last value on underrun.
//

static VOID
SbsInGet(
    LONG *pl,
    LONG *pr
    )
{
    ULONG n, c = 0, avail;
    LONG sl = 0, sr = 0;
    SHORT *f;

    SbsInAcc += SBS_OUT_RATE;
    n = SbsInAcc / (SbsRate ? SbsRate : 22050);
    SbsInAcc -= n * (SbsRate ? SbsRate : 22050);
    avail = SbsInW - SbsInR;
    if (avail > SBS_OUT_RATE / 5 + n) {
        SbsInR = SbsInW - SBS_OUT_RATE / 20;     // fell behind: keep ~50 ms
    }
    while (n-- != 0) {
        if (SbsInR == SbsInW) {
            StInUnder++;
            break;
        }
        f = &SbsInRing[(SbsInR & (SBS_IN_RING - 1)) * 2];
        sl += f[0];
        sr += f[1];
        c++;
        SbsInR++;
    }
    if (c != 0) {
        SbsInL = sl / (LONG)c;
        SbsInRr = sr / (LONG)c;
        StInFrames++;
    }
    *pl = SbsInL;
    *pr = SbsInRr;
}

//
// Write one recorded sample (signed 16 bit) in the transfer's format.
//

static BOOL
SbsStoreIn(
    SBS_DMA *d,
    LONG v
    )
{
    WORD w;

    if (SbsFmt16) {
        w = (WORD)(SbsFmtSigned ? v : v + 32768);
        if (d->wide) {
            return SbsDmaPut(d, w);
        }
        return SbsDmaPut(d, LOBYTE(w)) && SbsDmaPut(d, HIBYTE(w));
    }
    w = (WORD)(BYTE)(SbsFmtSigned ? (v >> 8) : (v >> 8) + 128);
    return SbsDmaPut(d, w);
}

/*****************************************************************************
*
*    Engine tick
*
*****************************************************************************/

static VOID
SbsStatBlockEnd(
    VOID
    )
{
    ULONG i;

    StBlocks++;
    if (SbsHashMin == SbsHashMax) {
        return;                         // constant block (silence)
    }
    StHashed++;
    for (i = 0; i < 16; i++) {
        if (SbsBlkHash[i].addr == SbsBlkAddr) {
            if (SbsBlkHash[i].hash == SbsHash) {
                StStale++;              // guest did not refill this block
            }
            SbsBlkHash[i].hash = SbsHash;
            return;
        }
    }
    SbsBlkHash[SbsBlkHashNext].addr = SbsBlkAddr;
    SbsBlkHash[SbsBlkHashNext].hash = SbsHash;
    SbsBlkHashNext = (SbsBlkHashNext + 1) % 16;
}

static VOID
SbsStatPrint(
    LONGLONG now
    )
{
    char buf[700];
    DMA_ADAPT *adp;
    DMA_CNTRL *dcp;
    WORD ch, bcount;

    if (now - SbsStatQpc < SbsMsToQpc(2000)) {
        return;
    }
    SbsStatQpc = now;
    if (StBlocks == 0 && StStarts == 0 && StUnderruns == 0 && StUnknown == 0) {
        return;
    }
    adp = dmaGetAdaptor();
    dcp = &adp->controller[dma_physical_controller(SbDmaChannel)];
    ch = (WORD)dma_physical_channel(SbDmaChannel);
    bcount = ((WORD)dcp->base_count[ch][1] << 8) | (WORD)dcp->base_count[ch][0];
    wsprintfA(buf,
        "SBS: st=%d auto=%d hs=%d rate=%lu blk=%lu dmabuf=%u starts=%lu "
        "blocks=%lu stale=%lu/%lu irq=%lu supp=%lu replay=%lu stuck=%lu acks=%lu "
        "ackavg=%luus ackmax=%luus dlv=%lu/%luus hnd=%lu/%luus noinj=%lu i0pre=%lu i0in=%lu "
        "tickmax=%luus underrun=%lu stall=%lu unkcmd=%lu in=%d/%lu/%lu irqline=%d\n",
        SbsState, SbsAuto, SbsHS, SbsRate, SbsBlockLen, (UINT)bcount + 1, StStarts,
        StBlocks, StStale, StHashed, StIrq, StIrqSupp, StReplay, StIrqStuck, StAcks,
        StAcks ? (ULONG)(StAckSumUs / StAcks) : 0, StAckMaxUs,
        StDlvN ? (ULONG)(StDlvSumUs / StDlvN) : 0, StDlvMaxUs,
        StDlvN ? (ULONG)(StHndSumUs / StDlvN) : 0, StHndMaxUs,
        StNoInj, StI0Pre, StI0In, StTickMaxUs,
        StUnderruns, StStall, StUnknown, SbsIn != NULL, StInFrames, StInUnder,
        SbsIrqLine());
    OutputDebugStringA(buf);
    StBlocks = StStale = StHashed = StIrq = StIrqSupp = StIrqStuck = StAcks = 0;
    StAckMaxUs = StTickMaxUs = StUnderruns = StStall = StUnknown = StStarts = StReplay = 0;
    StAckSumUs = 0;
    StDlvMaxUs = StHndMaxUs = StDlvN = StNoInj = StI0Pre = StI0In = 0;
    StDlvSumUs = StHndSumUs = 0;
    StInFrames = StInUnder = 0;
}

//
// Read one sample of the running transfer as signed 16 bit, SbsLock held.
// FALSE: the DMA channel is masked or exhausted (the DSP stalls).
//

static BOOL
SbsFetch(
    SBS_DMA *d,
    LONG *ps
    )
{
    WORD w, w2;
    BYTE b;

    if (SbsSilence) {
        *ps = 0;
        return TRUE;
    }
    if (!SbsDmaGet(d, &w)) {
        return FALSE;
    }
    if (SbsFmt16 && !d->wide) {
        //
        // 16-bit samples through an 8-bit channel (no Hx): two transfers.
        //
        if (!SbsDmaGet(d, &w2)) {
            return FALSE;
        }
        w = (WORD)((w & 0xFF) | (w2 << 8));
    }
    if (SbsFmt16) {
        *ps = SbsFmtSigned ? (LONG)(SHORT)w : (LONG)w - 32768;
        b = (BYTE)(w >> 8);
    } else {
        b = (BYTE)w;
        *ps = SbsFmtSigned ? ((LONG)(signed char)b) << 8 : ((LONG)b - 128) << 8;
    }
    SbsHash = SbsHash * 31 + w;
    if (b < SbsHashMin) {
        SbsHashMin = b;
    }
    if (b > SbsHashMax) {
        SbsHashMax = b;
    }
    return TRUE;
}

static VOID
SbsTick(
    VOID
    )
{
    ULONGLONG target;
    SBS_DMA dma;
    BOOL dmaLoaded = FALSE;
    BOOL raise = FALSE;
    BYTE kind;
    BOOL blockEnded;
    BOOL ended;
    LONGLONG now;
    LONG out, outR, l, r;

    now = SbsNow();
    SbsReplayIrq(now);
    SbsInService(now);

    EnterCriticalSection(&SbsLock);

    target = SbsDevPos();
    if (SbsStats) {
        ULONG us;
        if (SbsLastTickQpc != 0) {
            us = (ULONG)((now - SbsLastTickQpc) * 1000000 / SbsQpf.QuadPart);
            if (us > StTickMaxUs) {
                StTickMaxUs = us;
            }
        }
        SbsLastTickQpc = now;
        if (SbsWave != NULL && SbsSubmitted != 0 && target >= SbsSubmitted) {
            if (!SbsUnderrun) {
                StUnderruns++;
            }
            SbsUnderrun = TRUE;
        } else {
            SbsUnderrun = FALSE;
        }
    }
    target += SbsLeadSamples;

    while (SbsGenerated < target && SbsCanPut()) {

        if (SbsState == SBS_WAIT) {
            //
            // Hold the output back a little so the guest can start the
            // next single-cycle block from its IRQ handler seamlessly.
            //
            if (now - SbsWaitQpc < SbsMsToQpc(SBS_GAP_MS)) {
                break;
            }
            SbsState = SBS_IDLE;
        }

        blockEnded = FALSE;
        if (SbsState == SBS_RUN && !SbsPaused) {
            if (!dmaLoaded && !SbsSilence) {
                SbsDmaLoad(&dma, SbsXferDma);
                dmaLoaded = TRUE;
            }
            SbsFrac += SbsRate;
            while (SbsFrac >= SBS_OUT_RATE) {
                SbsFrac -= SBS_OUT_RATE;
                if (!SbsSilence && SbsBlockLeft == SbsBlockLen) {
                    SbsBlkAddr = dma.addr;
                    SbsHash = 0;
                    SbsHashMin = 0xFF;
                    SbsHashMax = 0;
                }
                if (SbsXferIn && !SbsSilence) {
                    //
                    // Recording: write the captured frame, play nothing.
                    //
                    SbsInGet(&l, &r);
                    if (!SbsFmtStereo) {
                        l = (l + r) / 2;
                    }
                    if (!SbsStoreIn(&dma, l)) {
                        SbsFrac = 0;
                        StStall++;
                        break;
                    }
                    ended = --SbsBlockLeft == 0;
                    if (SbsFmtStereo && !ended && SbsStoreIn(&dma, r)) {
                        ended = --SbsBlockLeft == 0;
                    }
                    l = r = 0;
                } else {
                    if (!SbsFetch(&dma, &l)) {
                        //
                        // DMA channel masked or exhausted: the DSP stalls,
                        // just like the real thing.
                        //
                        SbsFrac = 0;
                        StStall++;
                        break;
                    }
                    r = l;
                    ended = --SbsBlockLeft == 0;
                    if (SbsFmtStereo && !ended) {
                        //
                        // Block lengths count the samples of both channels.
                        //
                        if (SbsFetch(&dma, &r)) {
                            ended = --SbsBlockLeft == 0;
                        } else {
                            r = l;
                        }
                    }
                }
                SbsPrev = SbsCur;
                SbsCur = l;
                SbsPrevR = SbsCurR;
                SbsCurR = r;
                if (ended) {
                    if (!SbsSilence && !SbsXferIn) {
                        SbsStatBlockEnd();
                    }
                    raise = TRUE;
                    blockEnded = TRUE;
                    if (SbsAuto && !SbsExitAuto && !SbsSilence) {
                        SbsBlockLeft = SbsBlockLen;
                        SbsRate = SbsXferRate();
                    } else {
                        SbsState = SBS_WAIT;
                        SbsWaitQpc = now;
                        SbsSilence = FALSE;
                        SbsExitAuto = FALSE;
                        if (SbsHS && !SbsAuto) {
                            bHighSpeedMode = FALSE;
                        }
                        break;
                    }
                }
            }
            SbsActiveQpc = now;
            out = SbsPrev + (((SbsCur - SbsPrev) * (LONG)(SbsFrac >> 4)) /
                             (LONG)(SBS_OUT_RATE >> 4));
            outR = SbsPrevR + (((SbsCurR - SbsPrevR) * (LONG)(SbsFrac >> 4)) /
                               (LONG)(SBS_OUT_RATE >> 4));
        } else {
            //
            // Idle or paused: let the last level decay to avoid clicks.
            //
            SbsPrev = SbsCur = SbsCur - SbsCur / 64;
            SbsPrevR = SbsCurR = SbsCurR - SbsCurR / 64;
            out = SbsCur;
            outR = SbsCurR;
        }

        if (SbsSpeaker) {
            SbsPut((out * SbsGainL) >> 8, (outR * SbsGainR) >> 8);
        } else {
            SbsPut(0, 0);
        }

        if (blockEnded && SbsAuto) {
            //
            // Do not run through several auto-init blocks in one tick
            // (happens after the thread was delayed): give the guest a
            // chance to service each block IRQ. The lead absorbs this.
            //
            break;
        }
    }

    if (dmaLoaded) {
        SbsDmaStore(&dma);
    }
    kind = SbsXferKind;

    LeaveCriticalSection(&SbsLock);

    if (raise) {
        SbsRaiseIrq(kind);
    }
    if (SbsStats) {
        SbsStatPrint(now);
    }
}

static DWORD WINAPI
SbsThreadProc(
    LPVOID context
    )
{
    DWORD wait;

    UNREFERENCED_PARAMETER(context);

    if (SbsTimeBeginPeriod) {
        SbsTimeBeginPeriod(1);
    }
    while (!SbsExit) {
        wait = 1;
        if (SbsState == SBS_IDLE &&
            SbsNow() - SbsActiveQpc > SbsMsToQpc(SBS_IDLE_SLOW_MS)) {
            wait = 10;
        }
        WaitForSingleObject(SbsWake, wait);
        if (SbsExit) {
            break;
        }
        SbsTick();
    }
    if (SbsTimeEndPeriod) {
        SbsTimeEndPeriod(1);
    }
    return 0;
}

/*****************************************************************************
*
*    Interface for nt_sbdsp.c
*
*****************************************************************************/

//
// Returns TRUE if the new engine handles DSP DMA. Initializes lazily on
// first use (the first DSP reset of a program).
//

BOOL
SbStreamEnabled(
    VOID
    )
{
    HMODULE hWinmm;
    DWORD id;
    ULONG lead;

    if (SbsInitDone) {
        return SbsOn;
    }
    SbsInitDone = TRUE;

    if (SbsEnvUlong("NTVDM_SB_LEGACY", 0) != 0) {
        dprintf1(("SBS: legacy DSP engine selected"));
        return FALSE;
    }

    SbsStats = SbsEnvUlong("NTVDM_SB_STATS", 0) != 0;
    SbsIrqQueue = SbsEnvUlong("NTVDM_SB_IRQQUEUE", 1) != 0;
#ifdef CCPU
    SbsEoiGapMs = SbsEnvUlong("NTVDM_SB_EOIGAP_MS", SBS_EOIGAP_BLOCK);
#else
    SbsEoiGapMs = SbsEnvUlong("NTVDM_SB_EOIGAP_MS", 0);
#endif
    lead = SbsEnvUlong("NTVDM_SB_LEAD_MS", SBS_DEF_LEAD_MS);
    if (lead < 15) {
        lead = 15;
    } else if (lead > 150) {
        lead = 150;
    }
    SbsLeadSamples = SBS_OUT_RATE * lead / 1000;

    QueryPerformanceFrequency(&SbsQpf);
    SbsStartQpc = SbsActiveQpc = SbsNow();
    if (!SbsCsInit) {
        InitializeCriticalSection(&SbsLock);
        InitializeCriticalSection(&SbsIrqLock);
        SbsCsInit = TRUE;
    }

    //
    // Fresh state: the engine is restarted for every DOS program (see
    // SbStreamRearm).
    //

    SbsState = SBS_IDLE;
    SbsPaused = SbsSilence = SbsExitAuto = FALSE;
    SbsPrev = SbsCur = SbsPrevR = SbsCurR = 0;
    SbsIrqPending = FALSE;
    SbsIrqBacklog = 0;
    SbsEoiNoted = TRUE;
    SbsEoiQpc = 0;
    SbsArgN = SbsArgNeed = 0;
    SbsOutHead = SbsOutTail = 0;

    hWinmm = GetModuleHandleA("winmm.dll");
    if (hWinmm != NULL) {
        SbsTimeBeginPeriod = (TIMEPERIODPROC)GetProcAddress(hWinmm, "timeBeginPeriod");
        SbsTimeEndPeriod = (TIMEPERIODPROC)GetProcAddress(hWinmm, "timeEndPeriod");
        WiOpen = (WIOPENPROC)GetProcAddress(hWinmm, "waveInOpen");
        WiPrepare = (WIHDRPROC)GetProcAddress(hWinmm, "waveInPrepareHeader");
        WiUnprepare = (WIHDRPROC)GetProcAddress(hWinmm, "waveInUnprepareHeader");
        WiAdd = (WIHDRPROC)GetProcAddress(hWinmm, "waveInAddBuffer");
        WiStart = (WIDEVPROC)GetProcAddress(hWinmm, "waveInStart");
        WiReset = (WIDEVPROC)GetProcAddress(hWinmm, "waveInReset");
        WiClose = (WIDEVPROC)GetProcAddress(hWinmm, "waveInClose");
        if (!WiPrepare || !WiUnprepare || !WiAdd || !WiStart || !WiReset || !WiClose) {
            WiOpen = NULL;
        }
    }

    if (!SbsOpenWave()) {
        SbsCloseWave();
        dprintf1(("SBS: no wave output, running silent"));
    }

    SbsWake = CreateEvent(NULL, FALSE, FALSE, NULL);
    SbsExit = FALSE;
    SbsThread = CreateThread(NULL, 0, SbsThreadProc, NULL, CREATE_SUSPENDED, &id);
    if (SbsThread == NULL || SbsWake == NULL) {
        dprintf1(("SBS: cannot create engine thread, using legacy engine"));
        if (SbsWake) {
            CloseHandle(SbsWake);
            SbsWake = NULL;
        }
        SbsCloseWave();
        return FALSE;
    }
    SetThreadPriority(SbsThread, THREAD_PRIORITY_TIME_CRITICAL);
    ResumeThread(SbsThread);

    // The legacy engine's AutoInitEoiHook is never registered in this mode.
    SbsHookLine = SbsIrqLine();
    RegisterEOIHook(SbsHookLine, SbsEoiHook);

    SbsOn = TRUE;
    return TRUE;
}

BOOL
SbStreamActive(
    VOID
    )
{
    return SbsOn;
}

//
// Start a DMA transfer, CPU thread. SbsLock is taken here.
//

static VOID
SbsBegin(
    BOOL fmt16,
    BOOL sgn,
    BOOL stereo,
    BOOL input,
    BOOL dsp4,
    USHORT dma,
    BYTE kind,
    BOOL autoInit,
    BOOL highSpeed,
    ULONG len
    )
{
    int line = SbsIrqLine();

    //
    // BLASTER Ix may have changed since the EOI hook was registered.
    //

    if (line != SbsHookLine) {
        if (SbsHookLine >= 0) {
            RemoveEOIHook(SbsHookLine, SbsEoiHook);
        }
        SbsHookLine = RegisterEOIHook(line, SbsEoiHook) ? line : -1;
    }

    EnterCriticalSection(&SbsLock);
    if (SbsState != SBS_RUN) {
        SbsFrac = 0;
        SbsInAcc = 0;
    }
    SbsAuto = autoInit;
    SbsHS = highSpeed;
    SbsSilence = FALSE;
    SbsExitAuto = FALSE;
    SbsPaused = FALSE;
    SbsFmt16 = fmt16;
    SbsFmtSigned = sgn;
    SbsFmtStereo = stereo;
    SbsXferIn = input;
    SbsRateDsp4 = dsp4;
    SbsXferDma = dma;
    SbsXferKind = kind;
    SbsBlockLen = len + 1;
    SbsBlockLeft = SbsBlockLen;
    SbsRate = SbsXferRate();
    SbsState = SBS_RUN;
    SbsActiveQpc = SbsNow();
    StStarts++;
    LeaveCriticalSection(&SbsLock);
    SetEvent(SbsWake);
}

VOID
SbStreamStart(
    BOOL autoInit,
    BOOL highSpeed
    )
{
    if (!SbsOn) {
        return;
    }
    SbsBegin(FALSE, FALSE, SbsProStereo && SbCardType >= 6, FALSE, FALSE,
             SbDmaChannel, SBS_IRQ8, autoInit, highSpeed, SBBlockSize);
}

VOID
SbStreamSilence(
    ULONG length
    )
{
    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsLock);
    if (SbsState != SBS_RUN) {
        SbsFrac = 0;
    }
    SbsAuto = FALSE;
    SbsHS = FALSE;
    SbsSilence = TRUE;
    SbsExitAuto = FALSE;
    SbsPaused = FALSE;
    SbsFmt16 = FALSE;
    SbsFmtStereo = FALSE;
    SbsXferIn = FALSE;
    SbsRateDsp4 = FALSE;
    SbsXferKind = SBS_IRQ8;
    SbsBlockLen = length + 1;
    SbsBlockLeft = SbsBlockLen;
    SbsRate = SbsXferRate();
    SbsState = SBS_RUN;
    SbsActiveQpc = SbsNow();
    LeaveCriticalSection(&SbsLock);
    SetEvent(SbsWake);
}

VOID
SbStreamPause(
    BOOL pause
    )
{
    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsLock);
    SbsPaused = pause;
    LeaveCriticalSection(&SbsLock);
}

VOID
SbStreamExitAuto(
    VOID
    )
{
    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsLock);
    if (SbsState == SBS_RUN && SbsAuto) {
        SbsExitAuto = TRUE;
    }
    LeaveCriticalSection(&SbsLock);
}

VOID
SbStreamReset(
    VOID
    )
{
    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsLock);
    SbsState = SBS_IDLE;
    SbsAuto = FALSE;
    SbsHS = FALSE;
    SbsSilence = FALSE;
    SbsExitAuto = FALSE;
    SbsPaused = FALSE;
    SbsRate41 = 22050;
    SbsInStereo = FALSE;
    LeaveCriticalSection(&SbsLock);
    SbsInFailed = FALSE;            // retry the recording device
    SbsArgN = SbsArgNeed = 0;
    SbsOutHead = SbsOutTail = 0;
    EnterCriticalSection(&SbsIrqLock);
    SbsIrqPending = FALSE;
    SbsIrqBacklog = 0;
    SbsEoiNoted = TRUE;         // nothing outstanding: the next IRQ may go
    SbsEoiQpc = 0;
    LeaveCriticalSection(&SbsIrqLock);
}

VOID
SbStreamSpeaker(
    BOOL on
    )
{
    SbsSpeaker = on;
}

//
// CT1335 mixer (nt_sbmxr.c): master register 02h (level in bits 1-3) and
// voice register 0Ah (bits 1-2) applied as a software gain on the DSP
// stream. The mixer reset levels (master 4, voice 2) are unity gain -- a
// plain SB 2.0 has no mixer, so games that never touch it must keep full
// output; lower levels attenuate linearly (level 0 = mute), higher levels
// stay at unity (no amplification, avoids clipping). Does not start the
// engine (ResetMixer runs at VDM init).
//
VOID
SbStreamSetMixer(
    BYTE master,
    BYTE voice
    )
{
    LONG m = (master >> 1) & 7;
    LONG v = (voice >> 1) & 3;
    LONG gm = m >= 4 ? 256 : m * 64;
    LONG gv = v >= 2 ? 256 : v * 128;

    SbsGainL = SbsGainR = (gm * gv) >> 8;
}

//
// CT1745 mixer (SB16 mode, nt_sbmxr.c): per channel voice gain, 8.8.
//
VOID
SbStreamSetGain(
    LONG left,
    LONG right
    )
{
    SbsGainL = left;
    SbsGainR = right;
}

//
// SB Pro output stereo switch (mixer 0Eh bit 1); used by the classic 8-bit
// commands started after it was set, as on the real card.
//
VOID
SbStreamSetProStereo(
    BOOL stereo
    )
{
    SbsProStereo = stereo;
}

static VOID
SbsAckIrq(
    BYTE kind
    )
{
    LONGLONG now;
    ULONG us;

    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsIrqLock);
    if (SbsIrqPending && SbsIrqKind == kind) {
        SbsIrqPending = FALSE;
        now = SbsNow();
        if (SbsStats) {
            us = (ULONG)((now - SbsIrqQpc) * 1000000 / SbsQpf.QuadPart);
            StAcks++;
            StAckSumUs += us;
            if (us > StAckMaxUs) {
                StAckMaxUs = us;
            }
            if (SbsInjQpc != 0) {
                ULONG dlv = (ULONG)((SbsInjQpc - SbsIrqQpc) * 1000000 / SbsQpf.QuadPart);
                ULONG hnd = (ULONG)((now - SbsInjQpc) * 1000000 / SbsQpf.QuadPart);
                StDlvN++;
                StDlvSumUs += dlv;
                StHndSumUs += hnd;
                if (dlv > StDlvMaxUs) {
                    StDlvMaxUs = dlv;
                }
                if (hnd > StHndMaxUs) {
                    StHndMaxUs = hnd;
                }
            } else {
                StNoInj++;
            }
        }
        SbsAckQpc = now;
        if (SbsIrqBacklog != 0) {
            //
            // The next queued block-end IRQ follows once the guest has
            // also sent the EOI for this one (SbsReplayIrq).
            //
            SetEvent(SbsWake);
        }
    }
    LeaveCriticalSection(&SbsIrqLock);
}

//
// 2xEh read: acknowledges the 8-bit DMA interrupt (all IRQs of the SB 2.0).
//
VOID
SbStreamAckIrq(
    VOID
    )
{
    SbsAckIrq(SBS_IRQ8);
}

//
// 2xFh read (SB16): acknowledges the 16-bit DMA interrupt.
//
VOID
SbStreamAckIrq16(
    VOID
    )
{
    SbsAckIrq(SBS_IRQ16);
}

//
// Mixer register 82h (SB16): bit 0 = 8-bit IRQ pending, bit 1 = 16-bit.
//
BYTE
SbStreamIrqStatus(
    VOID
    )
{
    BYTE st = 0;

    if (!SbsOn) {
        return 0;
    }
    EnterCriticalSection(&SbsIrqLock);
    if (SbsIrqPending) {
        st = SbsIrqKind;
    }
    LeaveCriticalSection(&SbsIrqLock);
    return st;
}

//
// Called by the hypervisor monitors for every injected interrupt vector
// (statistics only): splits the SB ack latency into delivery and handler time.
//

VOID
SbStreamNoteInject(
    ULONG vector
    )
{
    ULONG base;
    int line;

    if (!SbsOn || !SbsStats || !SbsIrqPending) {
        return;
    }
    line = SbsIrqLine();
    base = VirtualIca[line >= 8 ? ICA_SLAVE : ICA_MASTER].ica_base & 0xF8;
    if (vector == base + (line & 7)) {
        if (SbsInjQpc == 0) {
            SbsInjQpc = SbsNow();
        }
    } else if (vector == (VirtualIca[ICA_MASTER].ica_base & 0xF8U)) {
        if (SbsInjQpc == 0) {
            StI0Pre++;              // IRQ0 taken while SB IRQ waits
        } else {
            StI0In++;               // IRQ0 taken inside the SB handler
        }
    }
}

VOID
SbStreamUnknownCmd(
    BYTE cmd
    )
{
    char buf[64];

    if (SbsOn && SbsStats) {
        StUnknown++;
        wsprintfA(buf, "SBS: unhandled DSP command %02X\n", cmd);
        OutputDebugStringA(buf);
    }
}

VOID
SbStreamRaiseIrq(
    VOID
    )
{
    if (SbsOn) {
        SbsRaiseIrq(SBS_IRQ8);
    }
}

/*****************************************************************************
*
*    SB16 DSP commands (DSP 4.05)
*
*****************************************************************************/

static const char SbsCopyright[] = "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";

//
// TRUE if the card is an SB16 (BLASTER T6) and the engine runs; the legacy
// engine (NTVDM_SB_LEGACY=1) always stays an SB 2.0.
//
BOOL
SbStreamSb16(
    VOID
    )
{
    return SbCardType >= 6 && SbStreamEnabled();
}

static VOID
SbsQueueOut(
    BYTE b
    )
{
    ULONG next = (SbsOutTail + 1) % sizeof(SbsOutQ);

    if (next != SbsOutHead) {
        SbsOutQ[SbsOutTail] = b;
        SbsOutTail = next;
    }
}

//
// Bxh (16-bit) / Cxh (8-bit): bit 3 = input, bit 2 = auto-init; mode bit 4
// = signed, bit 5 = stereo; length = samples of all channels - 1.
//
static VOID
SbsStart4(
    BYTE cmd,
    BYTE mode,
    ULONG len
    )
{
    BOOL fmt16 = (cmd & 0xF0) == 0xB0;

    SbsBegin(fmt16, (mode & 0x10) != 0, (mode & 0x20) != 0, (cmd & 0x08) != 0, TRUE,
             fmt16 ? (SbHdmaChannel < 8 ? SbHdmaChannel : SbDmaChannel) : SbDmaChannel,
             fmt16 ? SBS_IRQ16 : SBS_IRQ8, (cmd & 0x04) != 0, FALSE, len);
}

//
// Classic 8-bit input: 24h single (length follows), 2Ch auto, 98h/99h
// high-speed auto/single (length from 48h). Stereo after A8h (SB Pro and
// later).
//

static VOID
SbsStartIn(
    BOOL autoInit,
    BOOL highSpeed,
    ULONG len
    )
{
    if (highSpeed) {
        bHighSpeedMode = TRUE;
    }
    SbsBegin(FALSE, FALSE, SbsInStereo && SbCardType >= 6, TRUE, FALSE,
             SbDmaChannel, SBS_IRQ8, autoInit, highSpeed, len);
}

static VOID
SbsExec4(
    VOID
    )
{
    ULONG rate;

    switch (SbsCmd) {
    case 0x41:                          // output rate, high byte first
    case 0x42:                          // input rate
        rate = ((ULONG)SbsArg[0] << 8) | SbsArg[1];
        if (rate < 4000) {
            rate = 4000;
        } else if (rate > 48000) {
            rate = 48000;
        }
        EnterCriticalSection(&SbsLock);
        SbsRate41 = rate;
        if (SbsState == SBS_RUN && SbsRateDsp4) {
            SbsRate = rate;
        }
        LeaveCriticalSection(&SbsLock);
        break;

    case 0x24:                          // 8-bit single-cycle input
        SbsStartIn(FALSE, FALSE, (ULONG)SbsArg[0] | ((ULONG)SbsArg[1] << 8));
        break;

    default:                            // Bxh / Cxh
        SbsStart4(SbsCmd, SbsArg[0], (ULONG)SbsArg[1] | ((ULONG)SbsArg[2] << 8));
        break;
    }
}

//
// DSP write port hook (nt_sbdsp.c DspWrite). command: the classic state
// machine expects a command byte. TRUE if the byte was taken here.
//
BOOL
SbStreamDspWrite(
    BOOL command,
    BYTE data
    )
{
    ULONG i;

    if (!SbsOn) {
        return FALSE;
    }
    if (SbsArgNeed != 0) {
        SbsArg[SbsArgN++] = data;
        if (SbsArgN == SbsArgNeed) {
            SbsArgN = SbsArgNeed = 0;
            SbsExec4();
        }
        return TRUE;
    }
    if (!command) {
        return FALSE;                   // parameter of a classic command
    }

    //
    // Recording, all card types
    //

    switch (data) {
    case 0x24:
        SbsCmd = data;
        SbsArgNeed = 2;
        return TRUE;

    case 0x2C:
        SbsStartIn(TRUE, FALSE, SBBlockSize);
        return TRUE;

    case 0x98:
        SbsStartIn(TRUE, TRUE, SBBlockSize);
        return TRUE;

    case 0x99:
        SbsStartIn(FALSE, TRUE, SBBlockSize);
        return TRUE;
    }

    if (SbCardType < 6) {
        return FALSE;
    }
    if ((data & 0xF0) == 0xB0 || (data & 0xF0) == 0xC0) {
        SbsCmd = data;
        SbsArgNeed = 3;
        return TRUE;
    }
    switch (data) {
    case 0x41:
    case 0x42:
        SbsCmd = data;
        SbsArgNeed = 2;
        return TRUE;

    case 0xD5:                          // pause 16-bit DMA
        SbStreamPause(TRUE);
        return TRUE;

    case 0xD6:                          // continue 16-bit DMA
        SbStreamPause(FALSE);
        return TRUE;

    case 0xD9:                          // exit 16-bit auto-init
        SbStreamExitAuto();
        return TRUE;

    case 0x45:                          // continue 8-bit auto-init
    case 0x47:                          // continue 16-bit auto-init
        EnterCriticalSection(&SbsLock);
        SbsExitAuto = FALSE;
        LeaveCriticalSection(&SbsLock);
        return TRUE;

    case 0xE1:                          // DSP version 4.05
        SbsQueueOut(4);
        SbsQueueOut(5);
        return TRUE;

    case 0xE3:                          // copyright string
        for (i = 0; i < sizeof(SbsCopyright); i++) {
            SbsQueueOut((BYTE)SbsCopyright[i]);
        }
        return TRUE;

    case 0xF3:                          // force 16-bit IRQ
        SbsRaiseIrq(SBS_IRQ16);
        return TRUE;

    case 0xF8:                          // undocumented, returns 0
        SbsQueueOut(0);
        return TRUE;

    case 0xA0:                          // SB Pro mono input
    case 0xA8:                          // SB Pro stereo input
        SbsInStereo = data == 0xA8;
        return TRUE;
    }
    return FALSE;
}

//
// DSP read data port hook (2xAh): TRUE if a queued SB16 reply was returned.
//
BOOL
SbStreamDspRead(
    BYTE *data
    )
{
    if (SbsOutHead == SbsOutTail) {
        return FALSE;
    }
    *data = SbsOutQ[SbsOutHead];
    SbsOutHead = (SbsOutHead + 1) % sizeof(SbsOutQ);
    return TRUE;
}

//
// DSP read status (2xEh bit 7): SB16 reply bytes waiting.
//
BOOL
SbStreamDspPending(
    VOID
    )
{
    return SbsOutHead != SbsOutTail;
}

VOID
SbStreamTerminate(
    VOID
    )
{
    SbsInitDone = TRUE;         // no lazy init during/after cleanup
    if (!SbsOn) {
        return;
    }
    SbsOn = FALSE;
    if (SbsHookLine >= 0) {
        RemoveEOIHook(SbsHookLine, SbsEoiHook);
        SbsHookLine = -1;
    }
    SbsExit = TRUE;
    SetEvent(SbsWake);
    if (WaitForSingleObject(SbsThread, 500) == WAIT_OBJECT_0) {
        SbsCloseWave();
        SbsInClose();
    } else {
        SbsStuck = TRUE;        // never restart on top of a live thread
    }
    CloseHandle(SbsThread);
    CloseHandle(SbsWake);
    SbsThread = NULL;
    SbsWake = NULL;
}

//
// The multimedia devices are closed whenever a DOS program ends and the
// VDM blocks (SbCloseDevices -> CleanUpWave -> SbStreamTerminate) and
// reopened by the next port access (InitDevices, nt_sb.c), which calls
// this: the next DSP reset starts the engine again. Without it every
// program after the first one in a VDM fell back to the legacy engine
// (DSP 2.01, no SB16, no recording).
//
VOID
SbStreamRearm(
    VOID
    )
{
    if (!SbsOn && !SbsStuck) {
        SbsInitDone = FALSE;
    }
}
