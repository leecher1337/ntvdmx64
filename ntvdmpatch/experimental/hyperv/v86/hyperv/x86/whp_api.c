/*++

Copyright (c) 2026  leecher@dose.0wnz.at

Module Name:

    whp_api.c

Abstract:

    Runtime resolver for WinHvPlatform.dll.  All call sites use the
    macros installed by whp_api.h, which rewrite WHv* names to
    g_whp.pWHv* function-pointer reads.  This file owns the storage for
    that table and the LoadLibrary / GetProcAddress logic.

    Whp_api_load() is idempotent: hypervvm_init() calls it once, and a
    second call (from a paranoid caller probing for WHP support) just
    re-returns TRUE.  Whp_api_unload() is provided for symmetry but
    NTVDM never tears the backend down -- the process exits instead.

Environment:

    User mode only

--*/

#include <string.h>
#include "whp_api.h"

WHP_API g_whp = { 0 };

/*
 * Resolve one export.  Sets *out to the address (cast to PFN_T) and
 * returns FALSE if the symbol is missing -- in which case whp_api_load()
 * tears the partial load down and reports failure.
 */
#define WHP_RESOLVE(name)                                                    \
    do {                                                                     \
        FARPROC _p = GetProcAddress(g_whp.hPlatform, #name);                 \
        if (!_p) { whp_api_unload(); return FALSE; }                         \
        g_whp.p##name = (PFN_##name)_p;                                      \
    } while (0)

/* otya128's wrapper exposes a non-standard diagnostic function that
 * returns a string describing which 64-bit exports it failed to resolve
 * via Heaven's Gate (or NULL when everything resolved).  We query it
 * right after loading the wrapper so we can panic with the specific
 * missing-export list instead of crashing later with a far-call to
 * RIP=0 in the 64-bit half. */
typedef const char* (__cdecl *PFN_whp32_load_status)(void);

const char* whp_api_wrapper_status(void)
{
    PFN_whp32_load_status f;
    if (!g_whp.hPlatform) return "wrapper DLL not loaded";
    f = (PFN_whp32_load_status)GetProcAddress(g_whp.hPlatform,
                                              "whp32_load_status");
    if (!f) return NULL;  /* older wrapper without diag -- assume OK */
    return f();
}

BOOL whp_api_load(void)
{
    if (g_whp.hPlatform)
        return TRUE;

    g_whp.hPlatform = LoadLibraryA("WinHvPlatform.dll");
    if (!g_whp.hPlatform)
        return FALSE;

    WHP_RESOLVE(WHvGetCapability);
    WHP_RESOLVE(WHvCreatePartition);
    WHP_RESOLVE(WHvSetupPartition);
    WHP_RESOLVE(WHvDeletePartition);
    WHP_RESOLVE(WHvSetPartitionProperty);
    WHP_RESOLVE(WHvCreateVirtualProcessor);
    WHP_RESOLVE(WHvDeleteVirtualProcessor);
    WHP_RESOLVE(WHvRunVirtualProcessor);
    WHP_RESOLVE(WHvCancelRunVirtualProcessor);
    WHP_RESOLVE(WHvGetVirtualProcessorRegisters);
    WHP_RESOLVE(WHvSetVirtualProcessorRegisters);
    WHP_RESOLVE(WHvMapGpaRange);
    WHP_RESOLVE(WHvUnmapGpaRange);
    WHP_RESOLVE(WHvTranslateGva);
    WHP_RESOLVE(WHvQueryGpaRangeDirtyBitmap);

    return TRUE;
}

void whp_api_unload(void)
{
    HMODULE h = g_whp.hPlatform;
    memset(&g_whp, 0, sizeof(g_whp));
    if (h) FreeLibrary(h);
}

#undef WHP_RESOLVE

/* -------------------------------------------------------------------------
 * Register cache.
 *
 * Measured through the 32-bit WHP wrapper: reading or writing GPRs, RIP,
 * RFLAGS, segment selectors, CR0/CR3/CR4, EFER, DR7 or the interrupt state
 * costs ~0.2-0.7 us per call, but any call that also names LDTR, TR, GDTR,
 * IDTR, CR2 or DR0-DR6 -- and any WRITE beyond the GPRs/segments -- costs
 * ~7 us each.  Syncing the full register set around every BOP, timer cancel
 * or emulated exit therefore cost ~55 us (Duke3D on WHP: ~1500 syncs/s,
 * 8-10% of the CPU).
 *
 * The cache remembers what was last read from / written to the virtual
 * processor since the last run.  A write of an unchanged value is dropped,
 * a read of a cached value is served locally.  The "slow" registers are not
 * read on every exit (monitor.c pull_all); until the caller fetched them
 * (g_whp_slow_valid) they are left out of every write, so a stale copy can
 * never overwrite what the guest loaded (DOSX LIDT).
 * NTVDM_WHP_REGCACHE=0 turns all of this off.
 * ------------------------------------------------------------------------- */

#define RC_SLOTS   0x29               /* 0x00..0x26 = WHV names, EFER, INTST */
#define RC_EFER    0x27
#define RC_INTST   0x28

int g_whp_slow_valid = 1;             /* state is authoritative before the first run */
static int                g_rc_on = -1;
static WHV_REGISTER_VALUE g_rc_val[RC_SLOTS];
static BOOLEAN            g_rc_valid[RC_SLOTS];

int whp_regcache_enabled(void)
{
    if (g_rc_on < 0) {
        char e[8];
        g_rc_on = !(GetEnvironmentVariableA("NTVDM_WHP_REGCACHE", e, sizeof(e)) && e[0] == '0');
    }
    return g_rc_on;
}

static int rc_slot(WHV_REGISTER_NAME n)
{
    if ((UINT32)n <= 0x26) return (int)n;
    if (n == WHvX64RegisterEfer) return RC_EFER;
    if (n == WHvRegisterInterruptState) return RC_INTST;
    return -1;
}

static int rc_slow(int s)
{
    return s == 0x18 || s == 0x19 || s == 0x1A || s == 0x1B ||   /* LDTR TR IDTR GDTR */
           s == 0x1D || (s >= 0x21 && s <= 0x25);                /* CR2 DR0-DR3 DR6 */
}

/* Context registers whose write resets the STI/MOV-SS interrupt shadow. */
static int rc_ctx(int s)
{
    return s == 0x10 || s == 0x11 || s == 0x13 || s == 0x14;   /* RIP RFLAGS CS SS */
}

static int rc_same(int s, const WHV_REGISTER_VALUE *a, const WHV_REGISTER_VALUE *b)
{
    if (s >= 0x12 && s <= 0x19)                       /* segments */
        return a->Segment.Base == b->Segment.Base && a->Segment.Limit == b->Segment.Limit &&
               a->Segment.Selector == b->Segment.Selector &&
               a->Segment.Attributes == b->Segment.Attributes;
    if (s == 0x1A || s == 0x1B)                       /* tables */
        return a->Table.Base == b->Table.Base && a->Table.Limit == b->Table.Limit;
    return a->Reg64 == b->Reg64;
}

void whp_regcache_invalidate(void)
{
    if (!whp_regcache_enabled())
        return;
    memset(g_rc_valid, 0, sizeof(g_rc_valid));
    g_whp_slow_valid = 0;
}

HRESULT WINAPI whp_get_regs(WHV_PARTITION_HANDLE Partition, UINT32 VpIndex,
                            const WHV_REGISTER_NAME *RegisterNames,
                            UINT32 RegisterCount, WHV_REGISTER_VALUE *RegisterValues)
{
    WHV_REGISTER_NAME  nn[64];
    WHV_REGISTER_VALUE vv[64];
    UINT32             idx[64], m = 0, i;
    HRESULT            hr;

    if (!whp_regcache_enabled() || RegisterCount > 64)
        return g_whp.pWHvGetVirtualProcessorRegisters(Partition, VpIndex, RegisterNames,
                                                      RegisterCount, RegisterValues);
    for (i = 0; i < RegisterCount; i++) {
        int s = rc_slot(RegisterNames[i]);
        if (s >= 0 && g_rc_valid[s]) {
            RegisterValues[i] = g_rc_val[s];
        } else {
            nn[m] = RegisterNames[i]; idx[m] = i; m++;
        }
    }
    if (!m)
        return S_OK;
    hr = g_whp.pWHvGetVirtualProcessorRegisters(Partition, VpIndex, nn, m, vv);
    if (FAILED(hr))
        return hr;
    for (i = 0; i < m; i++) {
        int s = rc_slot(nn[i]);
        RegisterValues[idx[i]] = vv[i];
        if (s >= 0) { g_rc_val[s] = vv[i]; g_rc_valid[s] = TRUE; }
    }
    return S_OK;
}

HRESULT WINAPI whp_set_regs(WHV_PARTITION_HANDLE Partition, UINT32 VpIndex,
                            const WHV_REGISTER_NAME *RegisterNames,
                            UINT32 RegisterCount, const WHV_REGISTER_VALUE *RegisterValues)
{
    WHV_REGISTER_NAME  nn[64];
    WHV_REGISTER_VALUE vv[64];
    UINT32             m = 0, i;
    int                ctx = 0, is_req = -1, is_kept = 0;
    HRESULT            hr;

    if (!whp_regcache_enabled() || RegisterCount > 64) {
        hr = g_whp.pWHvSetVirtualProcessorRegisters(Partition, VpIndex, RegisterNames,
                                                     RegisterCount, RegisterValues);
        if (whp_regcache_enabled())
            memset(g_rc_valid, 0, sizeof(g_rc_valid));
        return hr;
    }
    for (i = 0; i < RegisterCount; i++) {
        int s = rc_slot(RegisterNames[i]);
        if (s >= 0) {
            if (rc_slow(s) && !g_whp_slow_valid)
                continue;                       /* stale copy: VP value wins */
            if (s == RC_INTST)
                is_req = (int)i;
            if (g_rc_valid[s] && rc_same(s, &g_rc_val[s], &RegisterValues[i]))
                continue;                       /* unchanged */
            if (rc_ctx(s))
                ctx = 1;
            if (s == RC_INTST)
                is_kept = 1;
        }
        nn[m] = RegisterNames[i]; vv[m] = RegisterValues[i]; m++;
    }
    /* Writing RIP/RFLAGS/CS/SS clears the VP's interrupt shadow: if the
     * caller wants the shadow kept, write the interrupt state as well. */
    if (ctx && is_req >= 0 && !is_kept &&
        RegisterValues[is_req].InterruptState.InterruptShadow) {
        nn[m] = RegisterNames[is_req]; vv[m] = RegisterValues[is_req]; m++;
        is_kept = 1;
    }
    if (!m)
        return S_OK;
    hr = g_whp.pWHvSetVirtualProcessorRegisters(Partition, VpIndex, nn, m, vv);
    if (FAILED(hr)) {
        memset(g_rc_valid, 0, sizeof(g_rc_valid));
        return hr;
    }
    for (i = 0; i < m; i++) {
        int s = rc_slot(nn[i]);
        if (s >= 0) { g_rc_val[s] = vv[i]; g_rc_valid[s] = TRUE; }
    }
    if (ctx && !is_kept)
        g_rc_valid[RC_INTST] = FALSE;
    return S_OK;
}
