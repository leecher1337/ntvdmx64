/*Project: ldntvdm
* Module : apppatch
* Author : leecher@dose.0wnz.at
* Descr. : This module contains shims for some well-known applications
*          that show wrong behaviour on 64bit Windows and filter the execution
*          of 16bit Applications, even though they would run with NTVDMx64
* Changes: 06.01.2021  - Created
*/
#include "ldntvdm.h"
#include <shellapi.h>
#include "apppatch.h"
#include "iathook.h"

struct stProcDisp {
	TCHAR *pszProcess;
	void(*fpDisp)(void);
};

#ifdef _WIN64

/*--------------------------------------------------------------------------*
 * Ghisler Total Commander 64bit edition                                    *
 *--------------------------------------------------------------------------*/
typedef DWORD_PTR (*fpSHGetFileInfoW)(_In_ LPCWSTR pszPath, DWORD dwFileAttributes, _Inout_updates_bytes_opt_(cbFileInfo) SHFILEINFOW *psfi,
	UINT cbFileInfo, UINT uFlags);

 DWORD_PTR SHGetFileInfoWHook(
	LPCWSTR     pszPath,
	DWORD       dwFileAttributes,
	SHFILEINFOW *psfi,
	UINT        cbFileInfo,
	UINT        uFlags
	)
{
	/* TOTALCMD64 checks return value of SHGetFileInfoW. If it is NE, it refuses to run the application,
	 * even though it would be able to run. Therefore fake return value to MZ
	 */
	static fpSHGetFileInfoW pSHGetFileInfoW = NULL;
	DWORD_PTR ret;

	// Avoid dependency to shell32.dll
	if (!pSHGetFileInfoW && !(pSHGetFileInfoW = (fpSHGetFileInfoW)GetProcAddress(GetModuleHandleA("shell32.dll"), "SHGetFileInfoW")))
		return 'ZM'; // We are doomed!
	ret = pSHGetFileInfoW(pszPath, dwFileAttributes, psfi, cbFileInfo, uFlags);
	if (LOWORD(ret) == 'EN') return 'ZM'; else return ret;
}

FARPROC WINAPI myGetProcAddress(_In_ HMODULE hModule, _In_ LPCSTR lpProcName)
{
	/* TOTALCMD64 loads SHGetFileInfoW dynamically */
	if (HIWORD(lpProcName) && !_strcmp((char*)lpProcName, "SHGetFileInfoW")) return SHGetFileInfoWHook;
	return GetProcAddress(hModule, lpProcName);
}

void TotalCmd64_Hook(void)
{
	Hook_IAT_x64_IAT((LPBYTE)GetModuleHandle(NULL), "KERNEL32.DLL", "GetProcAddress", myGetProcAddress, NULL);
}
#endif


#ifndef _WIN64	// TameView.exe is a pure 32bit application
/*--------------------------------------------------------------------------*
 * TameView.exe                                                             *
 *--------------------------------------------------------------------------*
 * TameView reads a target NTVDM's guest memory by calling
 * ReadProcessMemory(hNTVDM, guestLinearAddr, ...) directly -- assuming
 * guest linear == host VA, the exact same mistake TameVdd.dll makes
 * in-process (see nt_vddcap.h's own header comment: "instead of calling
 * the documented GetVDMAddr / SimGetVDMPointer translation APIs"). Unlike
 * TameVdd.dll, which runs IN ntvdm.exe's own process so nt_vddcap.c's VEH
 * can trap and emulate its raw touches, TameView is an external, separate
 * process -- ReadProcessMemory is a kernel-mediated operation between the
 * caller and the OS, it never executes code inside the target, so NTVDM's
 * own in-process VEH workaround structurally cannot help here at all.
 * Confirmed dead end tried first: natively mapping the guest's low memory
 * so raw addresses become valid host VAs too (see
 * [[project_tameview_win11_video_mirror]]) -- works for the mapped range,
 * but breaks belle.com's own on-screen rendering (TameVdd.dll also writes
 * raw into that range during normal play, bypassing CVIDC once natively
 * mapped) and doesn't even fix TameView, since it can only ever cover
 * however much of the tiny 32-bit low address space isn't already claimed
 * for something else -- not viable in general.
 *
 * Fix instead: hook ReadProcessMemory inside TameView's OWN process (same
 * technique as TotalCmd64_Hook above, just a different target function)
 * and redirect any read against a known-NTVDM handle to NTVDM's own
 * Start_of_M_area shadow buffer -- the same buffer every backend's own
 * sas_PR8/sas_PW8 already reads/writes for ALL guest memory, video
 * included (CVIDC's write-push notification, discussed at length in
 * nt_vddcap.h, is an ADDITIONAL side effect on top of that same
 * underlying write, not a replacement for it -- the buffer itself is
 * always accurate regardless of CVIDC). Two ordinary ReadProcessMemory
 * calls, no code injection, no CreateRemoteThread, nothing that reads as
 * malware behaviour to AV/EDR software the way manually invoking the
 * "proper" in-process Sim32GetVDMPointer API from outside would (that API
 * is exported but takes 3 args, doesn't match CreateRemoteThread's
 * single-parameter expectation, and would need a hand-written
 * architecture-specific trampoline injected into NTVDM to call correctly
 * -- considered and deliberately not taken).
 *
 * IMPORTANT bounds check: only redirect reads whose target address is
 * below TAMEVIEW_GUEST_MEM_CAP -- TameView may legitimately want to read
 * OTHER parts of NTVDM's actual process memory (its own code/heap/stack,
 * unrelated to guest DOS memory) at their real, un-redirected addresses,
 * and those must pass through unmodified. A precise bound would use
 * NTVDM's own Length_of_M_area (its real guest memory size) the same way
 * Start_of_M_area is resolved below, but that's not currently an exported
 * symbol (only Start_of_M_area is, DATA export #31 at last check) and
 * ntvdm.def exists as several identical, ambiguous copies under
 * obj.vdm/*, with no clearly-identified single source to add it to.
 * Since this hook only ever targets one specific, known application
 * (TameView.exe) rather than being a generic mechanism, a fixed cap
 * (config.h: guest memory "cannot go above 240MB") is an acceptable,
 * deliberately simpler tradeoff here -- revisit with an exact
 * Length_of_M_area-based bound if this is ever generalized beyond
 * TameView specifically. */
#define TAMEVIEW_GUEST_MEM_CAP 0x10000000   /* 256MB, safely above the 240MB config.h ceiling */

/* Start_of_M_area's flat guest-address-space view of video memory turned
 * out to read as all zeroes even though NTVDM itself has correct content
 * on screen -- verified directly in NTVDM's own memory, not a redirect
 * bug. sas_PW8's CVIDC dispatch for SAS_VIDEO apparently doesn't also keep
 * the flat M-area copy of that range in sync the way it does for plain
 * RAM (the earlier assumption in this file's header comment above was
 * wrong on that point).
 *
 * video_copy (nt_graph.c/nt_fulsc.c) does hold the correct, current screen
 * content -- confirmed live. PCDisplay.screen_ptr also does, but its
 * value can change depending on the emulated graphics adapter, making
 * video_copy the more stable choice to depend on.
 *
 * video_copy[0] maps to guest address 0xB8000, NOT MDA_REGEN_START/0xB0000
 * as first assumed from nt_fulsc.c's sync-loop reasoning -- confirmed
 * empirically (TameView's B8000-relative reads only came out correct once
 * the base below was corrected to match). CCPU's build (the #else branch
 * in nt_graph.c, neither HAXM nor MONITOR) allocates it via
 * host_malloc(0x20000) -- 128K -- but that allocation's start doesn't
 * correspond to guest 0xB0000 the way MDA_REGEN_START's name suggests;
 * treat TAMEVIEW_VIDEO_COPY_BASE below as the empirically-confirmed
 * mapping, not a derived one.
 *
 * video_copy is now an exported DATA symbol (ntvdm.def is generated from
 * ntvdm.src at build time -- edit obj.vdm/ntvdm.src, not the generated
 * per-locale ntvdm.def copies) -- but resolving it is treated as
 * non-fatal here, unlike Start_of_M_area: an older/different ntvdm.exe
 * build without this export must not crash or break TameView, it should
 * just fall back to the Start_of_M_area redirect for the video range too
 * (blank screen, same as before this fix, not a regression). */
#define TAMEVIEW_VIDEO_COPY_BASE 0x000B8000
#define TAMEVIEW_VIDEO_COPY_SIZE 0x00018000

#define TAMEVIEW_MAX_NTVDM_HANDLES 8

typedef struct {
	HANDLE hProcess;
	PVOID  StartOfMArea;    /* current value, not its address -- resolved once */
	PVOID  VideoCopy;       /* ditto; NULL if not exported by this ntvdm.exe build */
} TAMEVIEW_NTVDM_ENTRY;

static TAMEVIEW_NTVDM_ENTRY g_TameViewNtvdm[TAMEVIEW_MAX_NTVDM_HANDLES];
static int                  g_nTameViewNtvdm = 0;

typedef HANDLE(WINAPI *fpOpenProcess)(DWORD, BOOL, DWORD);
typedef BOOL(WINAPI *fpReadProcessMemory)(HANDLE, LPCVOID, LPVOID, SIZE_T, SIZE_T *);
typedef BOOL(WINAPI *fpCloseHandle)(HANDLE);

static fpOpenProcess        pRealOpenProcess = NULL;
static fpReadProcessMemory  pRealReadProcessMemory = NULL;
static fpCloseHandle        pRealCloseHandle = NULL;

/* Look this handle up in the small cache -- linear scan is fine, TameView
 * won't realistically have more than a couple of process handles open at
 * once. Returns NULL if hProcess isn't a known NTVDM handle. */
static TAMEVIEW_NTVDM_ENTRY *TameView_FindNtvdmEntry(HANDLE hProcess)
{
	int i;
	for (i = 0; i < g_nTameViewNtvdm; i++)
		if (g_TameViewNtvdm[i].hProcess == hProcess)
			return &g_TameViewNtvdm[i];
	return NULL;
}

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

/* Fixed PEB / RTL_USER_PROCESS_PARAMETERS field offsets, per bitness --
 * same-bitness only (see TameView_QueryProcessImage). Mirrors the codebase's
 * established "read a PEB field at a hardcoded offset" idiom (createproc.c's
 * SUBSYS_OFFSET). PEB.ImageBaseAddress / PEB.ProcessParameters and
 * RTL_USER_PROCESS_PARAMETERS.ImagePathName have been at these offsets since
 * Windows XP and are stable across every version this loader targets. */
#ifdef _WIN64
#define TAMEVIEW_PEB_IMAGEBASE_OFFSET   0x10
#define TAMEVIEW_PEB_PROCPARAMS_OFFSET  0x20
#define TAMEVIEW_UPP_IMAGEPATH_OFFSET   0x60
#else
#define TAMEVIEW_PEB_IMAGEBASE_OFFSET   0x08
#define TAMEVIEW_PEB_PROCPARAMS_OFFSET  0x10
#define TAMEVIEW_UPP_IMAGEPATH_OFFSET   0x38
#endif

/* Native-API replacement for the GetModuleFileNameExA + EnumProcessModules
 * pair this code used to use. Both of those are PSAPI, and modern SDK
 * headers redirect them to K32-prefixed kernel32 forwarders
 * (K32GetModuleFileNameExA / K32EnumProcessModules) that do NOT exist on
 * Windows XP / Server 2003 x64 -- so the XP build fails to link against
 * them. This loader already speaks the Native API everywhere (xpwrap.c,
 * createproc.c, wow64ext.c ...), so do the same here: a single
 * NtQueryInformationProcess(ProcessBasicInformation) yields the PEB
 * address, and reading the PEB gives BOTH values the PSAPI calls provided:
 *   - the main EXE's load base -- PEB.ImageBaseAddress, i.e. exactly what
 *     EnumProcessModules[0] returned; and
 *   - the Win32 image path -- PEB.ProcessParameters->ImagePathName, i.e.
 *     what GetModuleFileNameEx(hProcess, NULL, ...) returned, usable
 *     directly by LoadLibraryExA.
 * Every type used here (PROCESS_BASIC_INFORMATION, UNICODE_STRING,
 * NtQueryInformationProcess, ProcessBasicInformation) comes from Winternl.h,
 * already pulled in by ldntvdm.h, and ntdll is already linked -- no new
 * header, no new import, nothing PSAPI.
 *
 * Same-bitness only: ldntvdm runs inside TameView, and both it and the
 * target NTVDM are the same architecture, so the target's PEB layout
 * matches ours and the fixed offsets above apply. The access requirements
 * (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ) are the same ones the old
 * PSAPI path already needed, and are covered by the handle TameView opens
 * to read guest memory in the first place.
 *
 * Returns the ANSI image-path length (chars, excluding NUL) on success, 0
 * on any failure. pImageBase may be NULL when only the path is wanted. */
static int TameView_QueryProcessImage(HANDLE hProcess, char *pszPathA, DWORD cchPathA, PVOID *pImageBase)
{
	PROCESS_BASIC_INFORMATION pbi;
	ULONG_PTR pPeb, pProcParams;
	UNICODE_STRING usImagePath;
	WCHAR wzPath[MAX_PATH];
	SIZE_T cb;
	ULONG cbName;
	int n;

	if (!NT_SUCCESS(NtQueryInformationProcess(hProcess, ProcessBasicInformation, &pbi, sizeof(pbi), NULL)) ||
	    !(pPeb = (ULONG_PTR)pbi.PebBaseAddress))
		return 0;

	if (pImageBase &&
	    (!pRealReadProcessMemory(hProcess, (PVOID)(pPeb + TAMEVIEW_PEB_IMAGEBASE_OFFSET),
	                             pImageBase, sizeof(*pImageBase), &cb) || cb < sizeof(*pImageBase)))
		return 0;

	/* PEB.ProcessParameters -> RTL_USER_PROCESS_PARAMETERS.ImagePathName */
	if (!pRealReadProcessMemory(hProcess, (PVOID)(pPeb + TAMEVIEW_PEB_PROCPARAMS_OFFSET),
	                            &pProcParams, sizeof(pProcParams), &cb) ||
	    cb < sizeof(pProcParams) || !pProcParams)
		return 0;

	if (!pRealReadProcessMemory(hProcess, (PVOID)(pProcParams + TAMEVIEW_UPP_IMAGEPATH_OFFSET),
	                            &usImagePath, sizeof(usImagePath), &cb) || cb < sizeof(usImagePath))
		return 0;

	cbName = usImagePath.Length;    /* bytes, not counting a NUL (there may be none) */
	if (cbName == 0 || !usImagePath.Buffer || cbName + sizeof(WCHAR) > sizeof(wzPath))
		return 0;
	if (!pRealReadProcessMemory(hProcess, usImagePath.Buffer, wzPath, cbName, &cb) || cb < cbName)
		return 0;
	wzPath[cbName / sizeof(WCHAR)] = L'\0';

	/* For a NUL-terminated (-1) source, the count returned includes the NUL. */
	n = WideCharToMultiByte(CP_ACP, 0, wzPath, -1, pszPathA, cchPathA, NULL, NULL);
	return n > 0 ? n - 1 : 0;
}

/* Resolves one exported DATA symbol's current value in the target
 * process: adds its RVA (computed by loading the SAME ntvdm.exe binary
 * locally, DONT_RESOLVE_DLL_REFERENCES -- mapped with correct PE section
 * layout so GetProcAddress works normally, but never executed) to the
 * target's actual, currently-loaded module base (hRemoteModBase ==
 * PEB.ImageBaseAddress, resolved via TameView_QueryProcessImage), then does
 * one small, ordinary ReadProcessMemory call (this address is in NTVDM's
 * normal data segment, not the problematic low-memory range -- no
 * redirection needed for it) to fetch its current value. Returns FALSE
 * (leaving *pValue untouched) if the symbol isn't exported or the read
 * fails -- callers decide whether that's fatal for their purposes. */
static BOOL TameView_ResolveExportedPointer(HANDLE hProcess, HMODULE hLocal, HMODULE hRemoteModBase,
                                             const char *pszSymbol, PVOID *pValue)
{
	PVOID pLocal = (PVOID)GetProcAddress(hLocal, pszSymbol);
	if (pLocal) {
		ULONG_PTR rva = (ULONG_PTR)pLocal - (ULONG_PTR)hLocal;
		PVOID remoteAddr = (PVOID)((ULONG_PTR)hRemoteModBase + rva);
		SIZE_T bytesRead;

		/* Explicitly the real function, not the plain ReadProcessMemory
		 * name -- by the time this runs, ReadProcessMemory is already
		 * IAT-hooked to myReadProcessMemory (all three hooks install
		 * together in TameView_Hook()). It would still behave correctly
		 * either way here (this handle's cache entry hasn't been added
		 * yet, so the hook would fall through to the real call anyway),
		 * but that's an ordering coincidence, not something to rely on. */
		if (pRealReadProcessMemory(hProcess, remoteAddr, pValue, sizeof(*pValue), &bytesRead) &&
		    bytesRead == sizeof(*pValue))
			return TRUE;
	}
	TRACE("TameView: %s not resolvable in this ntvdm.exe build\n", pszSymbol);
	return FALSE;
}

/* One-time (per handle) resolution, called from the OpenProcess hook once
 * a handle is confirmed to target ntvdm.exe. Start_of_M_area is required
 * -- no point tracking this handle at all without it. video_copy is not:
 * an older/different ntvdm.exe build without that export must not fail
 * this whole resolution, just leave VideoCopy NULL so the video range
 * falls back to the (imperfect, but non-crashing) Start_of_M_area
 * redirect instead -- same as before this fix, not a regression. */
static BOOL TameView_ResolveNtvdm(HANDLE hProcess, PVOID *pStartOfMArea, PVOID *pVideoCopy)
{
	char szNtvdmPath[MAX_PATH];
	PVOID pRemoteBase = NULL;
	HMODULE hLocal;
	BOOL fOk;

	*pVideoCopy = NULL;

	/* One Native-API query gives us both the Win32 image path (to load the
	 * matching binary locally for RVA lookup) and the remote main-EXE base
	 * (PEB.ImageBaseAddress) that the RVA is added to. */
	if (!TameView_QueryProcessImage(hProcess, szNtvdmPath, sizeof(szNtvdmPath), &pRemoteBase) || !pRemoteBase)
		return FALSE;

	/* Load the identical binary locally purely to compute export RVAs --
	 * never runs any of its code (no DllMain, no imports resolved). */
	hLocal = LoadLibraryExA(szNtvdmPath, NULL, DONT_RESOLVE_DLL_REFERENCES);
	if (!hLocal) {
		TRACE("TameView: LoadLibraryEx(%s) for RVA lookup failed: %08X\n", szNtvdmPath, GetLastError());
		return FALSE;
	}

	fOk = TameView_ResolveExportedPointer(hProcess, hLocal, (HMODULE)pRemoteBase, "Start_of_M_area", pStartOfMArea);
	if (fOk)
		TameView_ResolveExportedPointer(hProcess, hLocal, (HMODULE)pRemoteBase, "video_copy", pVideoCopy);

	FreeLibrary(hLocal);
	return fOk;
}

static HANDLE WINAPI myOpenProcess(DWORD dwDesiredAccess, BOOL bInheritHandle, DWORD dwProcessId)
{
	HANDLE hProcess = pRealOpenProcess(dwDesiredAccess, bInheritHandle, dwProcessId);
	char szProcess[MAX_PATH];
	int iLen;

	if (hProcess && g_nTameViewNtvdm < TAMEVIEW_MAX_NTVDM_HANDLES &&
	    (iLen = TameView_QueryProcessImage(hProcess, szProcess, sizeof(szProcess), NULL)) > 9 &&
	    __stricmp(szProcess + iLen - 9, "ntvdm.exe") == 0)
	{
		PVOID startOfMArea, videoCopy;

		if (TameView_ResolveNtvdm(hProcess, &startOfMArea, &videoCopy)) {
			TAMEVIEW_NTVDM_ENTRY *e = &g_TameViewNtvdm[g_nTameViewNtvdm++];
			e->hProcess = hProcess;
			e->StartOfMArea = startOfMArea;
			e->VideoCopy = videoCopy;
			TRACE("TameView: tracking NTVDM handle %p, Start_of_M_area=%p video_copy=%p\n",
			      hProcess, startOfMArea, videoCopy);
		}
	}
	return hProcess;
}

static BOOL WINAPI myReadProcessMemory(HANDLE hProcess, LPCVOID lpBaseAddress, LPVOID lpBuffer,
                                        SIZE_T nSize, SIZE_T *lpNumberOfBytesRead)
{
	TAMEVIEW_NTVDM_ENTRY *e = TameView_FindNtvdmEntry(hProcess);

	if (e && e->VideoCopy &&
	    (ULONG_PTR)lpBaseAddress >= TAMEVIEW_VIDEO_COPY_BASE &&
	    (ULONG_PTR)lpBaseAddress <  TAMEVIEW_VIDEO_COPY_BASE + TAMEVIEW_VIDEO_COPY_SIZE)
	{
		LPCVOID redirected = (LPCVOID)((ULONG_PTR)e->VideoCopy +
		                                ((ULONG_PTR)lpBaseAddress - TAMEVIEW_VIDEO_COPY_BASE));
		return pRealReadProcessMemory(hProcess, redirected, lpBuffer, nSize, lpNumberOfBytesRead);
	}
	if (e && (ULONG_PTR)lpBaseAddress < TAMEVIEW_GUEST_MEM_CAP) {
		LPCVOID redirected = (LPCVOID)((ULONG_PTR)e->StartOfMArea + (ULONG_PTR)lpBaseAddress);
		return pRealReadProcessMemory(hProcess, redirected, lpBuffer, nSize, lpNumberOfBytesRead);
	}
	return pRealReadProcessMemory(hProcess, lpBaseAddress, lpBuffer, nSize, lpNumberOfBytesRead);
}

static BOOL WINAPI myCloseHandle(HANDLE hObject)
{
	/* Evict before closing -- must not leave a stale cache entry that
	 * could later match a reused handle value pointing at some
	 * completely unrelated process. */
	TAMEVIEW_NTVDM_ENTRY *e = TameView_FindNtvdmEntry(hObject);
	if (e) {
		int idx = (int)(e - g_TameViewNtvdm);
		g_TameViewNtvdm[idx] = g_TameViewNtvdm[--g_nTameViewNtvdm];
	}
	return pRealCloseHandle(hObject);
}

static void TameView_Hook(void)
{
	Hook_IAT_x64_IAT((LPBYTE)GetModuleHandle(NULL), "KERNEL32.DLL", "OpenProcess", myOpenProcess, (PULONG_PTR)&pRealOpenProcess);
	Hook_IAT_x64_IAT((LPBYTE)GetModuleHandle(NULL), "KERNEL32.DLL", "ReadProcessMemory", myReadProcessMemory, (PULONG_PTR)&pRealReadProcessMemory);
	Hook_IAT_x64_IAT((LPBYTE)GetModuleHandle(NULL), "KERNEL32.DLL", "CloseHandle", myCloseHandle, (PULONG_PTR)&pRealCloseHandle);
}
#endif	// !_WIN64


/*--------------------------------------------------------------------------*
 * Dispacher                                                                *
 *--------------------------------------------------------------------------*
 * One appcompat table per loader bitness -- the hooks in it are for targets
 * of that bitness only (ldntvdm is injected as the matching bitness of the
 * process it patches), so a 64bit target like totalcmd64.exe and a 32bit
 * target like tameview.exe never share a build. Add new applications by
 * dropping a {name, hook} row into the appropriate branch.
 */
void AppPatch_Check(WCHAR *pszProcess)
{
	struct stProcDisp aDispTbl[] = {
#ifdef _WIN64	// 64bit applications
		{_T("totalcmd64.exe"), TotalCmd64_Hook},
#else			// 32bit applications
		{_T("tameview.exe"),   TameView_Hook},
#endif
	};
	int i;

	for (i = 0; i < sizeof(aDispTbl) / sizeof(aDispTbl[0]); i++)
		if (__wcsicmp(pszProcess, aDispTbl[i].pszProcess) == 0)
		{
			TRACE("Installing LDNTVDM hook for application %S\n", aDispTbl[i].pszProcess);
			aDispTbl[i].fpDisp();
			break;
		}
}