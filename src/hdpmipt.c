#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#ifndef __GNUC__ //make vscode happy
#define __attribute__(x)
#endif
#include <dpmi/dbgutil.h>
#include <untrapio.h>

#include "hdpmipt.h"

#define HDPMIPT_SWITCH_STACK 1 //TODO: debug
#define HDPMIPT_STACKSIZE 16384

typedef struct
{
    uint32_t edi;
    uint16_t es;
}HDPMIPT_ENTRY;

extern uint32_t __djgpp_stack_top;

static const char* VENDOR_HDPMI = "HDPMI";    //vendor string
static HDPMIPT_ENTRY HDPMIPT_Entry;
#if HDPMIPT_SWITCH_STACK
static uint32_t HDPMIPT_OldESP[2];
static uint32_t HDPMIPT_NewStack[2];
#endif

static QEMM_IODT_LINK HDPMIPT_IODT_header;
static QEMM_IODT_LINK* HDPMIPT_IODT_Link = &HDPMIPT_IODT_header;

// Games poll OPL status for timing. Avoid walking the DMA/PIC lists on
// every access, even when OPL was installed last or enabled at runtime.
enum { HDPMIPT_OPL_BASE = 0x388 };
static QEMM_IOTRAP_HANDLER HDPMIPT_OPL[4];

static QEMM_IOTRAP_HANDLER HDPMIPT_FindHandler(uint32_t port)
{
    for(QEMM_IODT_LINK* link = HDPMIPT_IODT_header.next; link; link = link->next)
        for(int i = 0; i < link->count; ++i)
            if(link->iodt[i].port == port)
                return link->iodt[i].handler;
    return NULL;
}

// Called after linking or unlinking, while the changed table is still
// valid. Use the same first-match rule as the ordinary dispatch path.
static void HDPMIPT_RefreshOPL(const QEMM_IODT_LINK* changed)
{
    for(int i = 0; i < changed->count; ++i)
    {
        uint32_t port = changed->iodt[i].port;
        uint32_t index = port - HDPMIPT_OPL_BASE;
        if(index < countof(HDPMIPT_OPL))
            HDPMIPT_OPL[index] = HDPMIPT_FindHandler(port);
    }
}

static uint16_t HDPMIPT_GetDS()
{
    uint16_t ds;
    asm("mov %%ds, %0":"=r"(ds));
    return ds;
}

static uint32_t __attribute__((noinline)) HDPMIPT_TrapHandler()
{
    uint32_t port = 0, out = 0, value = 0;
    asm(
    "mov %%edx, %0 \n\t"
    "mov %%ecx, %1 \n\t"
    "mov %%eax, %2 \n\t"
    :"=m"(port),"=m"(out),"=m"(value)
    :
    :"memory"
    );

    QEMM_TrapFlags |= QEMM_TF_PM;
    uint32_t index = port - HDPMIPT_OPL_BASE;
    QEMM_IOTRAP_HANDLER handler = index < countof(HDPMIPT_OPL)
        ? HDPMIPT_OPL[index] : HDPMIPT_FindHandler(port);
    return handler ? handler(port, value, out) : value;
}

static void __attribute__((naked)) HDPMIPT_TrapHandlerWrapper()
{
    // No push, call or stack change before the far return. Only the two
    // standard software handlers support the idle primary status read.
    // Keep the full port, direction and currently registered slot checks.
    extern uint32_t MAIN_OPL3_388(uint32_t, uint32_t, uint32_t);
    extern uint32_t MAIN_OPL3_389(uint32_t, uint32_t, uint32_t);
    extern const uint8_t *OPL3EMU_PMIdleStatus;
    asm volatile(
    "testl %%ecx, %%ecx \n\t"
    "jnz 9f \n\t"
    "cmpl $0x388, %%edx \n\t"
    "jne 7f \n\t"
    "cmpl $%c3, %1 \n\t"
    "jne 9f \n\t"
    "jmp 8f \n\t"
    "7: cmpl $0x389, %%edx \n\t"
    "jne 9f \n\t"
    "cmpl $%c4, %2 \n\t"
    "jne 9f \n\t"
    "8: movl %5, %%ecx \n\t"
    "testl %%ecx, %%ecx \n\t"
    "jz 9f \n\t"
    "orl $%c6, %0 \n\t"
    "movb (%%ecx), %%al \n\t"
    "xorl %%ecx, %%ecx \n\t"
    "lret \n\t"
    "9:"
    : "+m"(QEMM_TrapFlags)
    : "m"(HDPMIPT_OPL[0]), "m"(HDPMIPT_OPL[1]),
      "i"(MAIN_OPL3_388), "i"(MAIN_OPL3_389), "m"(OPL3EMU_PMIdleStatus),
      "i"(QEMM_TF_PM)
    : "eax", "ecx", "cc", "memory");

    //switch to local stack from trapped client's stack
    #if HDPMIPT_SWITCH_STACK
    asm(
    "movl %%esp, %0 \n\t"
    "mov %%ss, %%sp \n\t"
    "mov %%sp, %1 \n\t"
    "lss %2, %%esp \n\t"
    :"=m"(HDPMIPT_OldESP[0]),"=m"(HDPMIPT_OldESP[1])
    :"m"(HDPMIPT_NewStack[0])
    :"memory"
    );
    #endif

    // HDPMI already supplies the three cdecl arguments in registers.
    // On the private stack, call the current OPL slot directly. Keep the
    // same stack alignment and preserve EAX if no handler owns the port.
    asm volatile(
    "cmpl $%c2, %%edx \n\t"
    "jb 1f \n\t"
    "cmpl $%c3, %%edx \n\t"
    "ja 1f \n\t"
    "orl $%c4, %0 \n\t"
    "subl $4, %%esp \n\t"
    "pushl %%ecx \n\t"
    "movl %1-%c5(,%%edx,4), %%ecx \n\t"
    "pushl %%eax \n\t"
    "pushl %%edx \n\t"
    "testl %%ecx, %%ecx \n\t"
    "jz 3f \n\t"
    "call *%%ecx \n\t"
    "3: addl $16, %%esp \n\t"
    "jmp 2f \n\t"
    "1: call %c6 \n\t"
    "2:"
    : "+m"(QEMM_TrapFlags)
    : "m"(HDPMIPT_OPL), "i"(HDPMIPT_OPL_BASE),
      "i"(HDPMIPT_OPL_BASE + countof(HDPMIPT_OPL) - 1), "i"(QEMM_TF_PM),
      "i"(HDPMIPT_OPL_BASE * sizeof(HDPMIPT_OPL[0])), "i"(HDPMIPT_TrapHandler)
    : "eax", "edx", "ecx", "cc", "memory");

    #if HDPMIPT_SWITCH_STACK
    asm("lss %0, %%esp" : :"m"(HDPMIPT_OldESP[0]) ); //restore stack
    #endif

    asm("lret"); //retf
}

static int HDPMIPT_GetVendorEntry(HDPMIPT_ENTRY* entry)
{
    int result = 0;
    asm(
    "pushl %%es \n\t"
    "pushl %%esi \n\t"
    "pushl %%edi \n\t"
    "xor %%eax, %%eax \n\t"
    "xor %%edi, %%edi \n\t"
    "mov %%di, %%es \n\t"
    "movw $0x168A, %%ax \n\t"
    "movl %3, %%esi \n\t"
    "int $0x2F \n\t"
    "mov %%es, %%cx \n\t" //entry->es & entry->edi may use register esi & edi
    "mov %%edi, %%edx \n\t" //save edi to edx and pop first
    "popl %%edi \n\t"
    "popl %%esi \n\t"
    "popl %%es \n\t"
    "movl %%eax, %0 \n\t"
    "movw %%cx, %1 \n\t"
    "movl %%edx, %2 \n\t"
    : "=r"(result),"=m"(entry->es), "=m"(entry->edi)
    : "m"(VENDOR_HDPMI)
    : "eax", "ecx", "edx","memory"
    );
    return (result&0xFF) == 0; //al=0 to succeed
}

static uint32_t HDPMI_Internal_InstallTrap(const HDPMIPT_ENTRY* entry, int start, int end, void(*handler)(void))
{
    uint32_t handle;
    int count = end - start + 1;
    // Give the host the range in ESI/EDI and the callback in CX:EDX.
    // CF signals failure. Define EAX on that path too.
    asm volatile(
    "xor %%ecx, %%ecx \n\t"
    "mov %%cs, %%cx \n\t"
    "xor %%ebx, %%ebx \n\t"
    "mov %%ds, %%bx \n\t"
    "movl $6, %%eax \n\t"
    "lcall *%4 \n\t"
    "jnc 1f \n\t"
    "xorl %%eax, %%eax \n\t 1:"
    :"=a"(handle), "+S"(start), "+D"(count), "+d"(handler)
    :"m"(*entry)
    :"ebx","ecx","cc","memory"
    );
    return handle;
}

static BOOL HDPMI_Internal_UninstallTrap(const HDPMIPT_ENTRY* entry, uint32_t handle)
{
    uint8_t ok;
    asm volatile(
    "movl $7, %%eax \n\t"
    "lcall *%2 \n\t"
    "setnc %0"
    :"=qm"(ok), "+d"(handle)
    :"m"(*entry)
    :"eax","ecx","cc","memory"
    );
    return ok;
}

BOOL HDPMIPT_Detect()
{
    HDPMIPT_ENTRY entry;
    BOOL result = HDPMIPT_GetVendorEntry(&entry);
    return result && (entry.edi || entry.es);
}

BOOL HDPMIPT_Install_IOPortTrap(uint16_t start, uint16_t end, QEMM_IODT* inputp iodt, uint16_t count, QEMM_IOPT* outputp iopt)
{
    assert(iopt);
    if(iopt->memory) return FALSE;
    if(HDPMIPT_IODT_header.next == NULL)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
        {
            HDPMIPT_Entry.es = 0;
            HDPMIPT_Entry.edi = 0;
            puts("Failed to get HDPMI Vendor entry point.\n");
            return FALSE;
        }
        //_LOG("HDPMI vendor entry: %04x:%08x\n", HDPMIPT_Entry.es, HDPMIPT_Entry.edi);
    }

    // Have storage for both the callback and the list before taking the trap.
    QEMM_IODT* Iodt = (QEMM_IODT*)malloc(sizeof(QEMM_IODT)*count);
    QEMM_IODT_LINK* newlink = (QEMM_IODT_LINK*)malloc(sizeof(QEMM_IODT_LINK));
    #if HDPMIPT_SWITCH_STACK
    void* stack = NULL;
    if(!HDPMIPT_IODT_header.next)
    {
        stack = malloc(HDPMIPT_STACKSIZE);
        if(!stack) goto fail;
        HDPMIPT_NewStack[0] = (uintptr_t)stack + HDPMIPT_STACKSIZE - 8;
        HDPMIPT_NewStack[1] = HDPMIPT_GetDS();
    }
    #endif
    if(!Iodt || !newlink) goto fail;
    memcpy(Iodt, iodt, sizeof(QEMM_IODT)*count);
    uint32_t handle = HDPMI_Internal_InstallTrap(&HDPMIPT_Entry, start, end, &HDPMIPT_TrapHandlerWrapper);
    if(!handle) goto fail;

    newlink->iodt = Iodt;
    newlink->count = count;
    CLIS();
    newlink->prev = HDPMIPT_IODT_Link;
    newlink->next = NULL;
    HDPMIPT_IODT_Link->next = newlink;
    HDPMIPT_IODT_Link = newlink;
    iopt->memory = (uintptr_t)newlink;
    iopt->handle = handle;
    HDPMIPT_RefreshOPL(newlink);
    STIL();
    return TRUE;

fail:
    #if HDPMIPT_SWITCH_STACK
    free(stack);
    #endif
    free(newlink);
    free(Iodt);
    return FALSE;
}

BOOL HDPMIPT_Uninstall_IOPortTrap(QEMM_IOPT* inputp iopt)
{
    if(!iopt->memory)
        return TRUE;
    // Keep the callback and its stack alive if the host still owns the trap.
    if(!HDPMI_Internal_UninstallTrap(&HDPMIPT_Entry, iopt->handle))
        return FALSE;
    CLIS();
    QEMM_IODT_LINK* link = (QEMM_IODT_LINK*)iopt->memory;
    iopt->memory = 0;
    link->prev->next = link->next;
    if(link->next) link->next->prev = link->prev;
    if(HDPMIPT_IODT_Link == link)
        HDPMIPT_IODT_Link = link->prev;
    HDPMIPT_RefreshOPL(link);
    STIL();
    iopt->handle = 0;
    free(link->iodt);
    free(link);
    
    if(HDPMIPT_IODT_header.next == NULL)
    {
        #if HDPMIPT_SWITCH_STACK
        free((void*)(HDPMIPT_NewStack[0] - HDPMIPT_STACKSIZE + 8));
        #endif
    }
    return TRUE;
}

void HDPMIPT_UntrappedIO_Write(uint16_t port, uint8_t value)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return;
    }

    asm(
    "movl $0x08, %%eax \n\t" //function no.
    "movw %1, %%dx \n\t"     //dx=port
    "movb %2, %%cl \n\t"     //cl=value
    "movb $1, %%ch \n\t"     //ch=int/out
    "lcall *%0\n\t"
    :
    :"m"(HDPMIPT_Entry),"m"(port),"m"(value)
    :"eax","ecx","edx"
    );
}

uint8_t HDPMIPT_UntrappedIO_Read(uint16_t port)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return FALSE;
    }
    uint8_t result = 0;
    asm(
    "movl $0x08, %%eax \n\t" //function no.
    "movw %2, %%dx \n\t"     //dx=port
    "xor %%ch, %%ch \n\t"   //ch=in/out
    "lcall *%1\n\t"
    "movb %%al, %0 \n\t"
    :"=m"(result)
    :"m"(HDPMIPT_Entry),"m"(port)
    :"eax","ecx","edx"
    );
    return result;
}

BOOL HDPMIPT_InstallIRQRoutedHandler(uint8_t irq, uint16_t cs, uint32_t offset, uint16_t rmcs, uint16_t rmoffset)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return FALSE;
    }

    BOOL result = 0;
    asm(
    "pushl %%esi \n\t"
    "movl $0x0B, %%eax \n\t" //function no.
    "movzxb %2, %%esi \n\t" //esi=irq
    "movzxw %3, %%ecx \n\t"   //ecx=selector
    "movl %4, %%edx \n\t"    //edx=offset
    "movw %5, %%bx \n\t"    //ebx=rm far ptr
    "shl $16, %%ebx \n\t"
    "movw %6, %%bx \n\t"
    "lcall *%1 \n\t"
    "popl %%esi \n\t"
    "movb $1, %0 \n\t "
    "jnc 1f \n\t"
    "movb $0, %0 \n\t"
    "1: \n\t"
    :"=m"(result)
    :"m"(HDPMIPT_Entry),"m"(irq),"m"(cs),"m"(offset),"m"(rmcs),"m"(rmoffset)
    :"eax","ecx","edx","ebx"
    );
    return result;
}

BOOL HDPMIPT_GetIRQRoutedHandler(uint8_t irq, uint16_t* cs, uint32_t* offset, uint16_t* rmcs, uint16_t* rmoffset)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return FALSE;
    }
    assert(cs && offset && rmcs && rmoffset);

    uint16_t _cs = 0, _rmcs = 0, _rmoffset = 0;
    uint32_t _offset = 0;

    BOOL result = 0;
    asm(
    "pushl %%esi \n\t"
    "movl $0x0D, %%eax \n\t" //function no.
    "movzxb %6, %%esi \n\t" //esi=irq
    "lcall *%5 \n\t"
    "jc 1f \n\t"

    "movw %%cx, %0 \n\t"   //ecx=selector
    "movl %%edx, %1 \n\t"    //edx=offset
    "movw %%bx, %3 \n\t"    //ebx=rm segment:offset
    "shr $16, %%ebx \n\t"
    "movw %%bx, %2 \n\t"
    
    "movb $1, %4 \n\t "
    "jmp 2f \n\t"
    "1: movb $0, %4 \n\t"
    "2: popl %%esi \n\t"
    :"=m"(_cs),"=m"(_offset),"=m"(_rmcs),"=m"(_rmoffset),"=m"(result)
    :"m"(HDPMIPT_Entry),"m"(irq)
    :"eax","ecx","edx","ebx"
    );
    *offset = _offset; *cs = _cs; *rmcs = _rmcs; *rmoffset = _rmoffset;
    return result;
}

static HDPMIPT_IRQRoutedHandle DPMIPT_IRQROutingCache[16];

BOOL HDPMIPT_DisableIRQRouting(uint8_t irq)
{
    if(irq > 15)
    {
        assert(FALSE);
        return FALSE;
    }

    if(!HDPMIPT_GetIRQRoutedHandlerH(irq, &DPMIPT_IRQROutingCache[irq]))
    {
        assert(FALSE);
        return FALSE;
    }

    if(DPMIPT_IRQROutingCache[irq].cs == 0 && DPMIPT_IRQROutingCache[irq].offset == 0
        && DPMIPT_IRQROutingCache[irq].rmcs == 0 && DPMIPT_IRQROutingCache[irq].rmoffset == 0)
    {
        return TRUE;
    }

    BOOL result = HDPMIPT_InstallIRQRoutedHandler(irq, 0, 0, 0, 0);
    assert(result);
    return result;
}

BOOL HDPMIPT_EnableIRQRouting(uint8_t irq)
{
    if(irq > 15 || !DPMIPT_IRQROutingCache[irq].valid)
    {
        assert(FALSE);
        return FALSE;
    }

    if( DPMIPT_IRQROutingCache[irq].cs == 0 && DPMIPT_IRQROutingCache[irq].offset == 0
        && DPMIPT_IRQROutingCache[irq].rmcs == 0 && DPMIPT_IRQROutingCache[irq].rmoffset == 0)
    {
        return TRUE;
    }

    if(!HDPMIPT_InstallIRQRoutedHandlerH(irq, &DPMIPT_IRQROutingCache[irq]))
    {
        assert(FALSE);
        return FALSE;
    }
    return TRUE;
}

BOOL HDPMIPT_LockIRQRouting(BOOL locked)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return FALSE;
    }

    uint8_t ok;
    asm volatile(
    "movl $0x0E, %%eax \n\t"
    "movzxb %2, %%ecx \n\t"
    "lcall *%1 \n\t"
    "setnc %0"
    :"=qm"(ok)
    :"m"(HDPMIPT_Entry),"m"(locked)
    :"eax","ecx","cc","memory"
    );
    return ok;
}

BOOL HDPMIPT_GetInterrupContext(INTCONTEXT* context)
{
    if(HDPMIPT_Entry.es == 0 || HDPMIPT_Entry.edi == 0)
    {
        if(!HDPMIPT_GetVendorEntry(&HDPMIPT_Entry))
            return FALSE;
    }
    asm(
    "pushl %%edi \n\t"
    "mov %%ds, %%dx \n\t"
    "movl %1, %%edi \n\t"
    "movl $0x0C, %%eax \n\t"
    "lcall *%0 \n\t"
    "popl %%edi \n\t"
    :
    :"m"(HDPMIPT_Entry), "m"(context)
    :"eax", "edx"
    );
    //DBG_DumpREG(&context->regs);
    return TRUE;
}
