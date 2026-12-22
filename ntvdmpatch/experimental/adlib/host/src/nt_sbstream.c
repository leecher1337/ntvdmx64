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
*    - One continuous waveOut stream (44.1 kHz, 16 bit, mono) runs as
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
} SBS_DMA;

typedef MMRESULT (WINAPI *TIMEPERIODPROC)(UINT);

static BOOL             SbsInitDone = FALSE;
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
static LONG             SbsGain = 256;          // mixer gain, 8.8 fixed point
static ULONG            SbsBlockLen = 0x800;
static ULONG            SbsBlockLeft = 0;
static ULONG            SbsRate = 11111;
static ULONG            SbsFrac = 0;
static LONG             SbsPrev = 0;
static LONG             SbsCur = 0;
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
static ULONG            SbsIrqBacklog = 0;
static LONGLONG         SbsIrqQpc = 0;
static LONGLONG         SbsAckQpc = 0;          // when the last IRQ was acknowledged
static LONG volatile    SbsEoiSeen = 0;         // EOI on the SB line since the last raise
static BOOL             SbsIrqQueue = TRUE;     // NTVDM_SB_IRQQUEUE=0: drop like a real SB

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
// Raise the SB IRQ unless one is still pending (unacknowledged).
// Must not be called with SbsLock held.
//

static BOOL SbsGuestReady(LONGLONG now);

static VOID
SbsRaiseIrq(
    VOID
    )
{
    LONGLONG now = SbsNow();

    EnterCriticalSection(&SbsIrqLock);
    if (SbsIrqPending) {
        if (now - SbsIrqQpc < SbsMsToQpc(SBS_IRQ_STUCK_MS)) {
            StIrqSupp++;
            if (SbsIrqQueue && SbsIrqBacklog < SBS_IRQ_BACKLOG) {
                SbsIrqBacklog++;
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
        }
        LeaveCriticalSection(&SbsIrqLock);
        return;
    }
    SbsIrqPending = TRUE;
    StIrq++;
    SbsIrqQpc = now;
    SbsInjQpc = 0;
    InterlockedExchange((LONG *)&SbsEoiSeen, 0);
    SbsEoiNoted = FALSE;
    ica_hw_interrupt(ICA_MASTER, SbInterrupt, 1);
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
        gap = (LONGLONG)SbsBlockLen * SbsQpf.QuadPart / (SbsRate ? SbsRate : 11025);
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
        SbsIrqQpc = now;
        SbsInjQpc = 0;
        StReplay++;
        InterlockedExchange((LONG *)&SbsEoiSeen, 0);
        SbsEoiNoted = FALSE;
        ica_hw_interrupt(ICA_MASTER, SbInterrupt, 1);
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
    SBS_DMA *d
    )
{
    DMA_ADAPT *adp = dmaGetAdaptor();
    WORD page;
    PUCHAR p;

    d->dcp = &adp->controller[dma_physical_controller(SbDmaChannel)];
    d->ch = (WORD)dma_physical_channel(SbDmaChannel);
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

    page = (WORD)adp->pages.page[SbDmaChannel];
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
    BYTE *pb
    )
{
    if (d->masked || d->base == NULL) {
        return FALSE;
    }
    *pb = d->base[d->addr];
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

    SbsPcm = (SHORT *)VirtualAlloc(NULL,
                                   SBS_NUM_HDRS * SBS_HDR_SAMPLES * sizeof(SHORT),
                                   MEM_RESERVE | MEM_COMMIT,
                                   PAGE_READWRITE);
    if (SbsPcm == NULL) {
        return FALSE;
    }

    RtlZeroMemory(&wfx, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = SBS_OUT_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 2;
    wfx.nAvgBytesPerSec = SBS_OUT_RATE * 2;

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
        SbsHdr[i].lpData = (LPSTR)(SbsPcm + i * SBS_HDR_SAMPLES);
        SbsHdr[i].dwBufferLength = SBS_HDR_SAMPLES * sizeof(SHORT);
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
        pos = mt.u.cb / 2;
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

static VOID
SbsPut(
    LONG s
    )
{
    if (s > 32767) {
        s = 32767;
    } else if (s < -32768) {
        s = -32768;
    }
    SbsGenerated++;
    if (SbsWave == NULL) {
        return;
    }
    SbsPcm[SbsHdrIdx * SBS_HDR_SAMPLES + SbsHdrFill] = (SHORT)s;
    if (++SbsHdrFill == SBS_HDR_SAMPLES) {
        WriteProc(SbsWave, &SbsHdr[SbsHdrIdx], sizeof(WAVEHDR));
        SbsSubmitted += SBS_HDR_SAMPLES;
        SbsHdrFill = 0;
        SbsHdrIdx = (SbsHdrIdx + 1) % SBS_NUM_HDRS;
    }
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
        "tickmax=%luus underrun=%lu stall=%lu unkcmd=%lu\n",
        SbsState, SbsAuto, SbsHS, SbsRate, SbsBlockLen, (UINT)bcount + 1, StStarts,
        StBlocks, StStale, StHashed, StIrq, StIrqSupp, StReplay, StIrqStuck, StAcks,
        StAcks ? (ULONG)(StAckSumUs / StAcks) : 0, StAckMaxUs,
        StDlvN ? (ULONG)(StDlvSumUs / StDlvN) : 0, StDlvMaxUs,
        StDlvN ? (ULONG)(StHndSumUs / StDlvN) : 0, StHndMaxUs,
        StNoInj, StI0Pre, StI0In, StTickMaxUs,
        StUnderruns, StStall, StUnknown);
    OutputDebugStringA(buf);
    StBlocks = StStale = StHashed = StIrq = StIrqSupp = StIrqStuck = StAcks = 0;
    StAckMaxUs = StTickMaxUs = StUnderruns = StStall = StUnknown = StStarts = StReplay = 0;
    StAckSumUs = 0;
    StDlvMaxUs = StHndMaxUs = StDlvN = StNoInj = StI0Pre = StI0In = 0;
    StDlvSumUs = StHndSumUs = 0;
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
    BOOL blockEnded;
    LONGLONG now;
    LONG out;
    BYTE b;

    now = SbsNow();
    SbsReplayIrq(now);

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
                SbsDmaLoad(&dma);
                dmaLoaded = TRUE;
            }
            SbsFrac += SbsRate;
            while (SbsFrac >= SBS_OUT_RATE) {
                SbsFrac -= SBS_OUT_RATE;
                if (SbsSilence) {
                    b = 0x80;
                } else if (SbsBlockLeft == SbsBlockLen) {
                    SbsBlkAddr = dma.addr;
                    SbsHash = 0;
                    SbsHashMin = 0xFF;
                    SbsHashMax = 0;
                }
                if (SbsSilence) {
                    ;
                } else if (!SbsDmaGet(&dma, &b)) {
                    //
                    // DMA channel masked or exhausted: the DSP stalls,
                    // just like the real thing.
                    //
                    SbsFrac = 0;
                    StStall++;
                    break;
                } else {
                    SbsHash = SbsHash * 31 + b;
                    if (b < SbsHashMin) {
                        SbsHashMin = b;
                    }
                    if (b > SbsHashMax) {
                        SbsHashMax = b;
                    }
                }
                SbsPrev = SbsCur;
                SbsCur = ((LONG)b - 128) << 8;
                if (--SbsBlockLeft == 0) {
                    if (!SbsSilence) {
                        SbsStatBlockEnd();
                    }
                    raise = TRUE;
                    blockEnded = TRUE;
                    if (SbsAuto && !SbsExitAuto && !SbsSilence) {
                        SbsBlockLeft = SbsBlockLen;
                        SbsRate = SbsRateFromTC();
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
        } else {
            //
            // Idle or paused: let the last level decay to avoid clicks.
            //
            SbsPrev = SbsCur = SbsCur - SbsCur / 64;
            out = SbsCur;
        }

        SbsPut(SbsSpeaker ? (out * SbsGain) >> 8 : 0);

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

    LeaveCriticalSection(&SbsLock);

    if (raise) {
        SbsRaiseIrq();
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
    InitializeCriticalSection(&SbsLock);
    InitializeCriticalSection(&SbsIrqLock);

    hWinmm = GetModuleHandleA("winmm.dll");
    if (hWinmm != NULL) {
        SbsTimeBeginPeriod = (TIMEPERIODPROC)GetProcAddress(hWinmm, "timeBeginPeriod");
        SbsTimeEndPeriod = (TIMEPERIODPROC)GetProcAddress(hWinmm, "timeEndPeriod");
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
    RegisterEOIHook(SbInterrupt, SbsEoiHook);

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

VOID
SbStreamStart(
    BOOL autoInit,
    BOOL highSpeed
    )
{
    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsLock);
    if (SbsState != SBS_RUN) {
        SbsFrac = 0;
    }
    SbsAuto = autoInit;
    SbsHS = highSpeed;
    SbsSilence = FALSE;
    SbsExitAuto = FALSE;
    SbsPaused = FALSE;
    SbsBlockLen = SBBlockSize + 1;
    SbsBlockLeft = SbsBlockLen;
    SbsRate = SbsRateFromTC();
    SbsState = SBS_RUN;
    SbsActiveQpc = SbsNow();
    StStarts++;
    LeaveCriticalSection(&SbsLock);
    SetEvent(SbsWake);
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
    SbsBlockLen = length + 1;
    SbsBlockLeft = SbsBlockLen;
    SbsRate = SbsRateFromTC();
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
    LeaveCriticalSection(&SbsLock);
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

    SbsGain = (gm * gv) >> 8;
}

VOID
SbStreamAckIrq(
    VOID
    )
{
    LONGLONG now;
    ULONG us;

    if (!SbsOn) {
        return;
    }
    EnterCriticalSection(&SbsIrqLock);
    if (SbsIrqPending) {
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
// Called by the hypervisor monitors for every injected interrupt vector
// (statistics only): splits the SB ack latency into delivery and handler time.
//

VOID
SbStreamNoteInject(
    ULONG vector
    )
{
    ULONG base;

    if (!SbsOn || !SbsStats || !SbsIrqPending) {
        return;
    }
    base = VirtualIca[ICA_MASTER].ica_base & 0xF8;
    if (vector == base + SbInterrupt) {
        if (SbsInjQpc == 0) {
            SbsInjQpc = SbsNow();
        }
    } else if (vector == base) {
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
        SbsRaiseIrq();
    }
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
    RemoveEOIHook(SbInterrupt, SbsEoiHook);
    SbsExit = TRUE;
    SetEvent(SbsWake);
    if (WaitForSingleObject(SbsThread, 500) == WAIT_OBJECT_0) {
        SbsCloseWave();
    }
    CloseHandle(SbsThread);
    CloseHandle(SbsWake);
    SbsThread = NULL;
    SbsWake = NULL;
}
