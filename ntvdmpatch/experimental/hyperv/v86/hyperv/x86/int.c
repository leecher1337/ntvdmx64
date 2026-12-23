/*++

Copyright (c) 1992  Microsoft Corporation

Module Name:

    int.c

Abstract:

    This file contains interrupt support routines for the monitor

Author:

    Dave Hastings (daveh) 18-Apr-1992

Notes:

    The code in this file split out from monitor.c (18-Apr-1992)

Revision History:

--*/

#include <monitorp.h>

/* Seems like CPU_HW_INT is 2 or 3, depending of CPU-style. We use CPU_40_STYLE
 * and this includes CCPU's cpuint_c.h, which in turn defines it as 2,
 * but the stuff we include here defines it as 3...
 */
#define MY_CPU_HW_INT 2

typedef struct _KIDTENTRY {
   USHORT Offset;
   USHORT Selector;
   USHORT Access;
   USHORT ExtendedOffset;
} KIDTENTRY;

BOOL
DpmiHwIntHandler(
    ULONG IntNumber
    );

VOID
IRQ13_Eoi(
    int IrqLine,
    int CallCount
    );

extern HANDLE hVCPU;
extern host_addr Start_of_M_area;
#undef pNtVDMState
#define pNtVDMState   ((ULONG *)(Start_of_M_area + FIXED_NTVDMSTATE_LINEAR))

/*
 * Real mode hardware interrupt that the DPMI client hooked in protected mode:
 * dispatch it to DOSX's real mode reflector instead of through the IVT (see
 * DpmiRmHwIntRedirect in dpmi32).  The hypervisor would vector through the
 * IVT, where a client like DOS/4GW may have put a pass-up stub that loses the
 * interrupted code's flags, so this one is dispatched by hand: push the real
 * mode interrupt frame, clear IF/TF, enter the reflector.
 */
extern struct vcpu_state_t state;
BOOL DpmiRmHwIntRedirect(ULONG IntNumber, PUSHORT pCs, PUSHORT pIp);

/* Set whenever ica_intack hands out an interrupt to the guest; monitor.c
 * keeps a guest that executed HLT (IF=1) halted until this happens. */
BOOL g_HltIrqAcked;

static BOOL
RmInterruptShadow(
    VOID
    )
{
    return !(getMSW() & MSW_PE) &&
           (state._interruptibility_state.sti_blocking ||
            state._interruptibility_state.movss_blocking);
}

static BOOL
RmHwIntRedirect(
    int InterruptNumber
    )
{
    USHORT NewCs, NewIp, Sp;
    PUCHAR Stack;
    ULONG Flags;

    if ((getMSW() & MSW_PE) ||
        !DpmiRmHwIntRedirect((ULONG)InterruptNumber, &NewCs, &NewIp)) {
        return FALSE;
    }

    /* The loop-top dispatch can run after a fast-path exit that only
     * refreshed RFLAGS: push pending changes, then pull everything. */
    hyperv_flush();
    hyperv_fetch(REG_GROUP_ALL);
    if (getMSW() & MSW_PE) {
        return FALSE;
    }

    Stack = (PUCHAR)Start_of_M_area + ((ULONG)getSS() << 4);
    Sp = getSP();
    Flags = getEFLAGS();
    Sp -= 2; *(PUSHORT)(Stack + Sp) = (USHORT)Flags;
    Sp -= 2; *(PUSHORT)(Stack + Sp) = getCS();
    Sp -= 2; *(PUSHORT)(Stack + Sp) = getIP();
    setSP(Sp);
    setEFLAGS(Flags & ~(0x200 | 0x100));        /* IF, TF */
    setCS(NewCs);
    setIP(NewIp);
    return TRUE;
}

#ifdef MINNT
#define DPMIFLAGS VdmTib.DpmiInfo.Flags
#else
#define DPMIFLAGS VdmTib.PmStackInfo.Flags
#endif

BOOLEAN IRQ13BeingHandled;  // true until IRQ13 eoi'ed


VOID
InterruptInit(
    VOID
)
/*++

Routine Description:

    This routine initializes the interrupt code for the monitor.

Arguments:


Return Value:

    None.

--*/
{
    BOOL Bool;



    Bool = RegisterEOIHook( 13, IRQ13_Eoi);
    if (!Bool) {
#if DBG
        DbgPrint("NtVdm : Could not register IRQ 13 Eoi handler\n");
        DbgBreakPoint();
#endif
        TerminateVDM();
    }
}

VOID
InterruptTerminate(
    VOID
    )
/*++

Routine Description:

    This routine frees the resoures allocated by InterruptInit

Arguments:


Return Value:

    None.

--*/
{
}


VOID
cpu_interrupt(
    IN int Type,
    IN int Number	/* Always 0 :( */
    )
/*++

Routine Description:

    This routine causes an interrupt of the specified type to be raised
    at the appropriate time.

Arguments:

    Type -- indicates the type of the interrupt.  One of HARDWARE, TIMER, YODA,
            or RESET

            YODA and RESET are ignored

Return Value:

    None.

Notes:

--*/
{
    /* CRITICAL: If we're called from a worker thread (timer / event /
     * mouse / com / etc.) while the main thread is inside
     * WHvRunVirtualProcessor, the main thread won't notice the
     * pNtVDMState change we're about to make until WHvRunVirtualProcessor
     * returns on its own.  If the VCPU is in HLT (IF=0) or in a tight
     * CPU-bound loop with no I/O / BOPs / exceptions, that return never
     * happens.  HAXM solved this in the kernel driver by injecting
     * synchronously from any thread; WHP user-mode does not give us
     * that, so we force the main thread to exit WHvRunVirtualProcessor
     * with WHvRunVpExitReasonCanceled.  The next cpu_simulate iteration
     * then sees VDM_INT_TIMER / VDM_INT_HARDWARE and drains it.
     *
     * Cheap to invoke (one WHvCancelRunVirtualProcessor hypercall per
     * IRQ queue, i.e. ~18 times/sec for the timer plus per-keypress).
     * Skip when called from the main thread itself -- it isn't inside
     * WHvRunVirtualProcessor when running C code like host_timer_event
     * or its callees, so no cancel needed. */
    {
        extern void hyperv_cancel_run_if_running(void); /* monitor.c */
        extern DWORD g_cpu_simulate_tid;                /* monitor.c, 0 until set */
        if (GetCurrentThreadId() != g_cpu_simulate_tid)
            hyperv_cancel_run_if_running();
    }

	host_ica_lock();

    if (Type == CPU_TIMER_TICK) {

        //
        // Set the VDM State for timer tick int pending
        //
		*pNtVDMState |= VDM_INT_TIMER;
    } else if (Type == MY_CPU_HW_INT) {

        if (*pNtVDMState & VDM_INT_HARDWARE) {
            goto EarlyExit;
            }

        //
        // Set the VDM State for Hardware Int pending
        //
		*pNtVDMState |= VDM_INT_HARDWARE;
    } else {
#if DBG
        DbgPrint("Monitor: Invalid Interrupt Type=%ld\n",Type);
#endif
        goto EarlyExit;
    }


EarlyExit:

    host_ica_unlock();
}




VOID
DispatchInterrupts(
    )
/*++

Routine Description:

    This routine dispatches interrupts to their appropriate handler routine
    in priority order. The order is YODA, RESET, TIMER, HARDWARE. however
    the YODA and RESET interrupts do nothing. Hardware interrupts are not
    simulated unless the virtual interrupt enable flag is set.  Flags
    indicating which interrupts are pending appear in the pNtVDMState.


Arguments:

    None.

Return Value:

    None.

Notes:

--*/
{
    host_ica_lock();

       // If any delayed interrupts have expired
       // call the ica to restart interrupts
    if (UndelayIrqLine) {
        ica_RestartInterrupts(UndelayIrqLine);
        }


    if (*pNtVDMState & VDM_INT_TIMER) {
        *pNtVDMState &= ~VDM_INT_TIMER;
        host_ica_unlock();      // maybe don't need to unlock ? Jonle
        host_timer_event();
        host_ica_lock();
    }

    if ( getIF() && *pNtVDMState & VDM_INT_HARDWARE) {
#ifdef HOOK_INTS
		if (getMSW() & MSW_PE)
			DispatchHwInterrupt();
		else
#endif
		{
			/* WHP has exactly one WHvRegisterPendingInterruption slot.
			 * Only consume an IRQ from the PIC (via ica_intack, which
			 * sets ISR / clears IRR) when we know WHP can accept the
			 * injection.  If a previous injection is still un-delivered
			 * (VCPU in CLI / interrupt shadow), we leave both the PIC
			 * state and VDM_INT_HARDWARE untouched and retry on the
			 * next cpu_simulate loop iteration.
			 *
			 * HAXM didn't need this because its kernel driver maintained
			 * an internal queue of pending interrupts; WHP does not. */
			if (hyperv_pending_interruption_slot_free()
			    && hyperv_yoda_inject_allowed()
			    && !RmInterruptShadow()) {
				ULONG IretHookAddress = 0L;
				int InterruptNumber = ica_intack(&IretHookAddress);
				if (InterruptNumber != -1)
					g_HltIrqAcked = TRUE;
				if (InterruptNumber != -1 && !RmHwIntRedirect(InterruptNumber))
					hyperv_inject_interrupt((uint32_t)InterruptNumber);
				*pNtVDMState &= ~VDM_INT_HARDWARE;
			}
			/* else: slot busy OR YODA tracing mid-IRQ -- leave
			 * VDM_INT_HARDWARE set, retry next loop.  Either way we
			 * MUST NOT call ica_intack here: that would advance the
			 * PIC's in-service state while no injection happens,
			 * silently losing the IRQ. */
		}
    }

    host_ica_unlock();
}

#define AB_DPL3         0x60    //ring 3 DPL
#define AB_PRESENT      0x80    //segment present bit
#define SEL_IDT			0x8F

VOID HaxmSetProtectedModeInterrupt(USHORT IntNumber, USHORT Flags)
{
	ULONG IDTbase;
	KIDTENTRY *pIDT;

	// HACKHACK: We are just assuming the address based on DPMI - code
	if (getMSW() & MSW_PE)
		pIDT = (KIDTENTRY*)Sim32GetVDMPointer(SEL_IDT<<16, 0, 1);
	else
		pIDT = (KIDTENTRY*)((PBYTE)Ldt - 0x800);

#ifdef HOOK_INTS
	// Mask off present-Bit to let it fault
	pIDT[IntNumber].Access &= ~(1<<15);
#else
	// Interrupt hooking is unbearably slow, thus we just set up the descriptor 
	// access bits to let the CPU do our job. 
	// The problem here is that NT (Nested Task) flag needs to get cleared on IRET or INT,
	// otherwise, we will end up at the wrong place after IRET and currently only the hooks
	// do that, not the real ISRs.. :(
	pIDT[IntNumber].Access = (pIDT[IntNumber].Access & 0xE0FF) | ((7 + ((Flags & VDM_INT_32)<<2) - (Flags & VDM_INT_INT_GATE))<<8);
#endif
}


VOID
DispatchHwInterrupt(
    )
/*++

Routine Description:

    This routine dispatches hardware interrupts to the vdm in Protect Mode.
    It calls the ICA to get the vector number and sets up the VDM stack
    appropriately. Real Mode interrupt dispatching has been moved to the
    kernel.

Arguments:

    None.

Return Value:

    None.

--*/
{
    int InterruptNumber;
    ULONG IretHookAddress = 0L;

    InterruptNumber = ica_intack(&IretHookAddress);
    if (InterruptNumber == -1) { // skip spurious ints
        return;
        }
    g_HltIrqAcked = TRUE;

	/* host_swint_hook() in CCPU -> Software INT hooks --> VdmInstallSoftwareIntHandler(DpmiSwIntHandler); in DPMI32
	 * Dieser handler ersetzt die normale Interrupbehandlung, wenn ausgefuehrt!
	 * Hierzu gibt es kein Aequivalent in MONITOR, in Monitor werden dafuer IRET hooks verwendet ueber
	 * den Instruction-emulator, u.A. fuer INT, POPF, STI, ... (-> V86DispatchTable)
	 * Hooks werden generell via SetProtectedModeInterrupt BOP (Handler DpmiSetProtectedmodeInterrupt) gesetzt.
	 * Dafuer wird durch  host_iret_bop_table_addr() in ica_intack ein hook zurueckgegeben.
	 * Diese Funktionen simulieren einen INT, statt einen echten auf der CPU auszufuehren. Eventuell sollten wir
	 * das einfach auch so machen. Problem: Im V86 Modus gibt es auch emulierte Instruktionen (PUSHF), welche
	 * unsere INT-Dispatcher aufrufen, das haben wir in HAXm so nicht.
	 *
	 * How should we hook INTs in HAXM?
	 * Idea #1: http://hypervsir.blogspot.com/2014/10/monitortrap-software-interrupt-int-08h.html
	 * Disable present bit of hooked INT in IDT, then we get a #NP fault on INT, we trigger this and call hooker:
	 * BOP SetDescriptorTableEntries (handler DpmiSetDescriptorEntry) --> calls DpmiSetX86Descriptor on Monitor -->
	 * Sets LDT on Monitor. We have to check for already active hooks there and remove bit on their entries
	 * Advantage:		Only hooked INTs will fault back to Hypervisor
	 * Disadvantage:	We have to modify IDT entries so that guest sees that there is no present-bit and may
	 *					screw us up by modifying it on its own.
	 *					Under the assumption that DPMI is used, there shouldn't be any LIDTs, but ARB_DATA0NP
	 *					actually gets used! INT 31h/0B returns descriptor which could confuse caller if it 
	 *					discovers that we killed the Present-bit!
	 *					Hooks don't work in real mode (no present-bit in IVT)
	 *
	 * Idea #2: Do it like WineVDM, setup our own LDT in memory area outside guest memory and let it point
	 * to a previously allocated mem block. As memory is not assigned to guest, we get HAX_EXIT_MMIO fault.
	 * If CS:IP is inside our memory block, calculate INT#, check for hooker, call either hooker or set CPU
	 * to real handler and continue execution.
	 * Advantage:		Hooking of all INTs without LDT entry modification; Gets trapped on every R/W to
	 *					it, so we can give guest the entries that it wants to see, even though in the real
	 *					world, the table just consists of entries that point to our Int-hook.
	 * Disadvantage:	Fires on every INT, whether hooked or not (slow!), IDT cannot be maintained by guest,
	 *					as it has to point to our mem area.
	 *					Hooks don't work in real mode (IVT isn't 1 4k page in size which is limit)
	 * How to implement:DpmiPassTableAddress gets to know Ldt pointer by DPMI. As soon as we get it, we can
	 *					exclude it from assigned memory so that it falls back into being MMIO memory space.
	 *					We pipe through every R/W on MMIO, but must check if MMIO was caused by INT, and if
	 *					so, call hooker, if any. Don't forget to readd old Ldt memory area if LDT changes.
	 *
	 * Fortunately, DPMI hooks just reflect V86 INTs anyway, so it's not a real problem that we don't support
	 * hooking IVT.
	 * Also, the whole IVT gets hooked via the Wow32IntrRefl table anyway, so the advantage of #1 isn't really
	 * that big. 
	 * 
	*/
    host_hwint_hook(InterruptNumber);

    if (IretHookAddress) {
		BOOL Frame32 = (BOOL) DPMIFLAGS;
        BOOL Stack32;
        USHORT SegSs, VdmCs;
        ULONG VdmSp, VdmEip;
        PUCHAR VdmStackPointer;
        ULONG StackOffset;

        SegSs = getSS();
        VdmStackPointer = Sim32GetVDMPointer(((ULONG)SegSs) << 16, 1, TRUE);
    
        //
        // Figure out how many bits of sp to use
        //
    
        if (Ldt[(SegSs & ~0x7)/sizeof(LDT_ENTRY)].HighWord.Bits.Default_Big) {
            VdmSp = getESP();
            StackOffset = 12;
        } else {
            VdmSp = getSP();
            StackOffset = 6;
        }

        (PCHAR)VdmStackPointer += VdmSp;

        //
        // BUGBUG need to add stack limit checking 15-Nov-1993 Jonle
        //
        setESP(VdmSp - StackOffset);

        //
        // Push info for Iret hook handler
        //
        VdmCs = (USHORT) ((IretHookAddress & 0xFFFF0000) >> 16);
        VdmEip = (IretHookAddress & 0xFFFF);

        if (Frame32) {
            *(PULONG)(VdmStackPointer - 4) = getEFLAGS();
            *(PULONG)(VdmStackPointer - 8) = (ULONG) VdmCs;
            *(PULONG)(VdmStackPointer - 12) = VdmEip;
        } else {
            *(PUSHORT)(VdmStackPointer - 2) = (USHORT) getEFLAGS();
            *(PUSHORT)(VdmStackPointer - 4) = VdmCs;
            *(PUSHORT)(VdmStackPointer - 6) = (USHORT) VdmEip;
        }
    }

}


VOID
IRQ13_Eoi(
    int IrqLine,
    int CallCount
    )
{
    UNREFERENCED_PARAMETER(IrqLine);
    UNREFERENCED_PARAMETER(CallCount);

       //
       //  if CallCount is less than Zero, then the interrupt request
       //  is being canceled.
       //
    if (CallCount < 0) {
        return;
        }

    IRQ13BeingHandled = FALSE;
}





#ifdef MONITOR

// spckbd.asm: iret_bop_table:  IRET_HOOK
// void MS_bop_F(void): AddrIretBopTable = ( ((ULONG)getDS() << 16) | (ULONG)getDI() );
// used i.e. by host_iret_bop_table_addr, which gets used to determine hooks in ica_intack()

VOID
MonitorEndIretHook(
    VOID
    )
/*++

Routine Description:


Arguments:

    None.

Return Value:

    None.

--*/
{

    PVOID VdmStackPointer;

    if (getMSW() & MSW_PE) {
        BOOL Frame32 = (BOOL) DPMIFLAGS;
        ULONG FrameSize;

        if (Frame32) {
            FrameSize = 12;
        } else { 
            FrameSize = 6;
        }

        VdmStackPointer = Sim32GetVDMPointer(((ULONG)getSS() << 16),2,TRUE);

        if (Ldt[(getSS() & ~0x7)/sizeof(LDT_ENTRY)].HighWord.Bits.Default_Big) {
            (PCHAR)VdmStackPointer += getESP();
            setESP(getESP() + FrameSize);
        } else {
            (PCHAR)VdmStackPointer += getSP();
            setSP((USHORT) (getSP() + FrameSize));
        }

        if (Frame32) {

            VdmTib.VdmContext.EFlags = *(PULONG)((PCHAR)VdmStackPointer + 8);
            setCS(*(PUSHORT)((PCHAR)VdmStackPointer + 4));
            VdmTib.VdmContext.Eip = *((PULONG)VdmStackPointer);

        } else {

            VdmTib.VdmContext.EFlags = (VdmTib.VdmContext.EFlags & 0xFFFF0000) |
                                        ((ULONG) *(PUSHORT)((PCHAR)VdmStackPointer + 4));
            setCS(*(PUSHORT)((PCHAR)VdmStackPointer + 2));
            VdmTib.VdmContext.Eip = (VdmTib.VdmContext.Eip & 0xFFFF0000) | 
                                        ((ULONG) *(PUSHORT)((PCHAR)VdmStackPointer));

        }

    } else {

        VdmStackPointer = Sim32GetVDMPointer(((ULONG)getSS() << 16) | getSP(),2,FALSE);

        setSP((USHORT) (getSP() + 6));

        (USHORT)(VdmTib.VdmContext.EFlags) = *((PUSHORT)((PCHAR)VdmStackPointer + 4));
        setCS(*((PUSHORT)((PCHAR)VdmStackPointer + 2)));
        setIP(*((PUSHORT)VdmStackPointer));

    }


}

#endif

VOID
host_clear_hw_int()
/*++

Routine Description:

    This routine "forgets" a previously requested hardware interrupt.

Arguments:

    None.

Return Value:

    None.

--*/
{
   /*
    *  We do nothing here to save a kernel call, because the
    *  interrupt if it hasn't been intacked yet or dispatched,
    *  will produce a harmless spurious int, which is dropped
    *  in the i386 interrupt dispatching code anyhow.
    */
}
