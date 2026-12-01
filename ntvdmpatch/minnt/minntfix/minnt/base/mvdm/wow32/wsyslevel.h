/*++
 *
 *  WOW v1.0
 *
 *  Copyright (c) 1991, Microsoft Corporation
 *
 *  WSYSLEVEL.C
 *  WOW32 Syslevel Routines
 *
 *  History:
 *  Created 08-Dec-2020 by leecher1337
--*/


#ifdef W10
VOID WINAPI GetpWin16Lock(SYSLEVEL **lock);
VOID WINAPI _CreateSysLevel(SYSLEVEL *lock, INT level);
VOID WINAPI _EnterSysLevel(SYSLEVEL *lock);
VOID WINAPI _LeaveSysLevel(SYSLEVEL *lock);
DWORD WINAPI _ConfirmSysLevel(SYSLEVEL *lock);
VOID WINAPI _CheckNotSysLevel(SYSLEVEL *lock);
VOID WINAPI _EnterWin16Lock(void);
VOID WINAPI _LeaveWin16Lock(void);
VOID WINAPI ReleaseThunkLock(DWORD *mutex_count);
VOID WINAPI RestoreThunkLock(DWORD mutex_count);
// W32ReleaseThunkLock return values - see wow32.h's RELEASE_THUNKLOCK comment
#define WOW_THUNKLOCK_NONE      0   // lock not held, an outer release is in effect
#define WOW_THUNKLOCK_RELEASED  1   // we gave up one level, restore puts it back
#define WOW_THUNKLOCK_ACQUIRE   2   // lock never held by this thread, restore acquires it
DWORD WINAPI W32ReleaseThunkLock(void);
VOID  WINAPI W32RestoreThunkLock(DWORD dwThunkLock);
#endif 
