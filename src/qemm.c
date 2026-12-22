#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <dos.h>
#include <fcntl.h>
#include <assert.h>
#ifdef DJGPP
#include <sys/ioctl.h>
#endif
#include "qemm.h"
#include <dpmi/dpmi.h>
#include <dpmi/dbgutil.h>
#include <untrapio.h>

#define HANDLE_IN_388H_DIRECTLY 1

int QEMM_TrapFlags;

static QEMM_IODT_LINK QEMM_IODT_header;
static QEMM_IODT_LINK* QEMM_IODT_Link = &QEMM_IODT_header;
static uint16_t QEMM_EntryIP;
static uint16_t QEMM_EntryCS;

static BOOL QEMM_InCallback;
static uint16_t QEMM_OldCallbackIP;
static uint16_t QEMM_OldCallbackCS;
static uint32_t QEMM_DOSMEM;
static DPMI_RMCB_HANDLE QEMM_Callback;
static BOOL QEMM_WrapperInstalled;

static BOOL QEMM_DetachWrapper(void)
{
    if(!QEMM_WrapperInstalled)
        return TRUE;
    DPMI_REG r = {0};
    r.w.cs = QEMM_EntryCS;
    r.w.ip = QEMM_EntryIP;
    r.w.ax = 0x1A07;
    r.w.es = QEMM_OldCallbackCS;
    r.w.di = QEMM_OldCallbackIP;
    if(DPMI_CallRealModeRETF(&r) != 0 || (r.w.flags&CPU_CFLAG))
        return FALSE;
    QEMM_WrapperInstalled = FALSE;
    return TRUE;
}

void QEMM_ReleaseIOPortTrap(void)
{
    if(QEMM_IODT_header.next || !QEMM_DOSMEM || !QEMM_DetachWrapper())
        return;
    if(QEMM_Callback.address)
    {
        DPMI_FreeRMCB(&QEMM_Callback);
        QEMM_Callback.address = 0;
    }
    DPMI_HighFree(QEMM_DOSMEM);
    QEMM_DOSMEM = 0;
}

// The 16-bit fast path keeps its own index and timer control bytes.
void QEMM_ResetOPL(void)
{
    if(QEMM_DOSMEM)
        DPMI_StoreW(DPMI_SEGOFF2L(QEMM_DOSMEM, 4), 0);
}

static void __NAKED QEMM_RM_Wrapper()
{//al=data,cl=out,dx=port
    _ASM_BEGIN16
        //_ASM(pushf)
        //_ASM(cli)
#if HANDLE_IN_388H_DIRECTLY
        _ASM(cmp dx, 0x388)
        _ASM(je next)
        _ASM(cmp dx, 0x389)
        _ASM(jne normal)
        _ASM(test cl, cl)
        _ASM(jnz OUT389H)
        _ASM(jmp normal) //in 389h
    _ASM(next:)
        _ASM(test cl, cl)
        _ASM(jnz OUT388H)
        _ASM(mov al, cs:[5]) //in 388h
        _ASM(and al, 0x03)
        _ASM(test al, 0x01)
        _ASM(jz nexttimer)
        _ASM(mov al, 0xC0)
        _ASM(jmp ret)
    _ASMLBL(nexttimer:)
        _ASM(test al, 0x02)
        _ASM(jz ret0)
        _ASM(mov al, 0xA0)
        _ASM(jmp ret)
    _ASMLBL(ret0:)
        _ASM(xor al,al)
        _ASM(jmp ret)
    _ASMLBL(OUT389H:)
        _ASM(cmp byte ptr cs:[4], 4) //timer reg?
        _ASM(jne normal)
        _ASM(mov cs:[5], al)
        _ASM(jmp normal)        
    _ASMLBL(OUT388H:)
        _ASM(mov cs:[4], al)
    _ASMLBL(normal:)
#endif
        _ASM(call dword ptr cs:[0])
    _ASMLBL(ret:)
        //_ASM(popf)
        _ASM(retf)
    _ASM_END16
}
static void __NAKED QEMM_RM_WrapperEnd() {}

static DPMI_REG QEMM_TrapHandlerREG;
static void QEMM_TrapHandler()
{
    uint16_t port = QEMM_TrapHandlerREG.w.dx;
    uint8_t val = QEMM_TrapHandlerREG.h.al;
    uint8_t out = QEMM_TrapHandlerREG.h.cl;
    QEMM_IODT_LINK* link = QEMM_IODT_header.next;

    //_LOG("Port trap: %s %x\n", out ? "out" : "in", port);
    QEMM_TrapFlags &= ~QEMM_TF_PM;
    QEMM_InCallback = TRUE;
    while(link)
    {
        for(int i = 0; i < link->count; ++i)
        {
            if((link->iodt[i].port&0xFFFF) == port)
            {
                QEMM_TrapHandlerREG.w.flags &= ~CPU_CFLAG;
                //uint8_t val2 = link->iodt[i].handler(port, val, out);
                //QEMM_TrapHandlerREG.h.al = out ? QEMM_TrapHandlerREG.h.al : val2;
                QEMM_TrapHandlerREG.h.al = link->iodt[i].handler(port, val, out);
                return;
            }
        }
        link = link->next;
    }
    QEMM_InCallback = FALSE;
    
    //QEMM_TrapHandlerREG.w.flags |= CPU_CFLAG;
    DPMI_REG r = QEMM_TrapHandlerREG;
    r.w.cs = QEMM_OldCallbackCS;
    r.w.ip = QEMM_OldCallbackIP;
    r.w.ss = 0; r.w.sp = 0;
    DPMI_CallRealModeRETF(&r);
    QEMM_TrapHandlerREG.w.flags |= r.w.flags&CPU_CFLAG;
    QEMM_TrapHandlerREG.h.al = r.h.al;
}

//https://www.cs.cmu.edu/~ralf/papers/qpi.txt
//https://fd.lod.bz/rbil/interrup/memory/673f_cx5145.html
//http://mirror.cs.msu.ru/oldlinux.org/Linux.old/docs/interrupts/int-html/rb-7414.htm
uint16_t QEMM_GetVersion(void)
{
    //http://mirror.cs.msu.ru/oldlinux.org/Linux.old/docs/interrupts/int-html/rb-2830.htm
    int fd = 0;
    unsigned int result = _dos_open("QEMM386$", O_RDONLY, &fd);
    uint32_t entryfar = 0;
    //ioctl - read from character device control channel
    DPMI_REG r = {0};
    if (result == 0) //QEMM detected
    {
        int count = ioctl(fd, DOS_RCVDATA, 4, &entryfar);
        _dos_close(fd);
        if(count != 4)
            return 0;
        r.w.cs = entryfar>>16;
        r.w.ip = entryfar&0xFFFF;
    }
    else //check QPIEMU for JEMM
    {
        /* getting the entry point of QPIEMU is non-trivial in protected-mode, since
         * the int 2Fh must be executed as interrupt ( not just "simulated" ). Here
         * a small ( 3 bytes ) helper proc is constructed on the fly, at 0040:00D0,
         * which is the INT 2Fh, followed by an RETF.
         */
        asm volatile(
            "push ds \n\t"
            "push ebx \n\t"
            "push $0x40 \n\t"
            "pop ds \n\t"
            "mov $0xd0, bx \n\t"
            "movl $0xcb2fcd, (bx) \n\t"
            "pop ebx \n\t"
            "pop ds \n\t"
           );
        r.w.ax = 0x1684;
        r.w.bx = 0x4354;
        r.w.sp = 0; r.w.ss = 0;
        r.w.cs = 0x40;
        r.w.ip = 0xd0;
        if( DPMI_CallRealModeRETF(&r) != 0 || (r.w.ax & 0xff))
            return 0;
        r.w.ip = r.w.di;
        r.w.cs = r.w.es;
    }
    r.h.ah = 0x03;
    QEMM_EntryIP = r.w.ip;
    QEMM_EntryCS = r.w.cs;
    if( DPMI_CallRealModeRETF(&r) == 0)
        return r.w.ax;
    return 0;
}

BOOL QEMM_GetIOPrtTrap_Context(DPMI_REG* regs)
{
    if(!QEMM_InCallback)
        return FALSE;
    if(QEMM_TrapFlags&QEMM_TF_PM)
        return FALSE;
    *regs = QEMM_TrapHandlerREG;
    return TRUE;
}

static BOOL QEMM_PortCall(uint16_t function, uint16_t port, uint8_t* state)
{
    DPMI_REG r = {0};
    r.w.cs = QEMM_EntryCS;
    r.w.ip = QEMM_EntryIP;
    r.w.ax = function;
    r.w.dx = port;
    if(DPMI_CallRealModeRETF(&r) != 0 || (r.w.flags&CPU_CFLAG))
        return FALSE;
    if(state)
        *state = r.h.bl;
    return TRUE;
}

static void QEMM_ClearNewPorts(const QEMM_IODT* ports, int count)
{
    for(int i = 0; i < count; ++i)
        if(!(ports[i].port & 0xFFFF0000UL))
            QEMM_PortCall(0x1A0A, (uint16_t)ports[i].port, NULL);
}

BOOL QEMM_Install_IOPortTrap(QEMM_IODT* inputp iodt, uint16_t count, QEMM_IOPT* outputp iopt)
{
    if(iopt->memory) return FALSE;
    QEMM_IODT* mem = malloc(sizeof(*mem)*count);
    QEMM_IODT_LINK* newlink = malloc(sizeof(*newlink));
    if(!mem || !newlink)
        goto fail;

    if(!QEMM_WrapperInstalled)
    {
        DPMI_REG r = {0};
        r.w.cs = QEMM_EntryCS;
        r.w.ip = QEMM_EntryIP;
        r.w.ax = 0x1A06;
        if(DPMI_CallRealModeRETF(&r) != 0 || (r.w.flags&CPU_CFLAG))
            goto fail;
        QEMM_OldCallbackCS = r.w.es;
        QEMM_OldCallbackIP = r.w.di;
        //_LOG("QEMM old callback: %04x:%04x\n",r.w.es, r.w.di);

        if(QEMM_DOSMEM == 0)
        {
            uint32_t codesize = (uintptr_t)&QEMM_RM_WrapperEnd - (uintptr_t)&QEMM_RM_Wrapper;
            //_LOG("QEMM dos mem size: %d\n", codesize);
            QEMM_DOSMEM = DPMI_HighMalloc((codesize + 4 + 2 + 15)>>4, TRUE);
            if(!QEMM_DOSMEM)
                goto fail;
            void* buf = malloc(codesize);
            if(!buf)
                goto fail;
            if(!DPMI_AllocateRMCB_RETF(&QEMM_TrapHandler, &QEMM_TrapHandlerREG, &QEMM_Callback))
            {
                free(buf);
                goto fail;
            }
            QEMM_ResetOPL();
            DPMI_LMemcpy(DPMI_SEGOFF2L(QEMM_DOSMEM, 0), DPMI_PTR2L(&QEMM_Callback.address), 4);
            memcpy_c2d(buf, &QEMM_RM_Wrapper, codesize); //copy to ds seg in case cs&ds are not same
            DPMI_LMemcpy(DPMI_SEGOFF2L(QEMM_DOSMEM, 4+2), DPMI_PTR2L(buf), codesize);
            free(buf);
        }

        r.w.cs = QEMM_EntryCS;
        r.w.ip = QEMM_EntryIP;
        r.w.ax = 0x1A07;
        r.w.es = QEMM_DOSMEM&0xFFFF;
        r.w.di = 4+2;
        if(DPMI_CallRealModeRETF(&r) != 0 || (r.w.flags&CPU_CFLAG))
            goto fail;
        QEMM_WrapperInstalled = TRUE;
    }
    assert(QEMM_IODT_Link->next == NULL);
    memcpy(mem, iodt, sizeof(QEMM_IODT)*count);

    for(int i = 0; i < count; ++i)
    {
        uint16_t port = mem[i].port;
        uint8_t previous;
        if(!QEMM_PortCall(0x1A08, port, &previous) ||
           (!previous && !QEMM_PortCall(0x1A09, port, NULL)))
        {
            QEMM_ClearNewPorts(mem, i);
            goto fail;
        }
        mem[i].port |= (uint32_t)previous << 16;
    }

    newlink->iodt = mem;
    newlink->count = count;
    newlink->prev = QEMM_IODT_Link;
    newlink->next = NULL;
    CLIS();
    QEMM_IODT_Link->next = newlink;
    QEMM_IODT_Link = newlink;
    STIL();
    iopt->memory = (uintptr_t)newlink;
    return TRUE;

fail:
    QEMM_ReleaseIOPortTrap();
    free(newlink);
    free(mem);
    return FALSE;
}

BOOL QEMM_Uninstall_IOPortTrap(QEMM_IOPT* inputp iopt)
{
    if(!iopt->memory)
        return TRUE;
    QEMM_IODT_LINK* link = (QEMM_IODT_LINK*)iopt->memory;
    // Keep the old dispatch table if QPI refuses to release a port.
    for(int i = 0; i < link->count; ++i)
    {
        if(link->iodt[i].port & 0xFFFF0000UL)
            continue;
        if(!QEMM_PortCall(0x1A0A, (uint16_t)link->iodt[i].port, NULL))
        {
            for(int j = 0; j < i; ++j)
                if(!(link->iodt[j].port & 0xFFFF0000UL))
                    QEMM_PortCall(0x1A09, (uint16_t)link->iodt[j].port, NULL);
            return FALSE;
        }
    }
    CLIS();
    iopt->memory = 0;
    link->prev->next = link->next;
    if(link->next) link->next->prev = link->prev;
    if(QEMM_IODT_Link == link)
        QEMM_IODT_Link = link->prev;
    STIL();

    free(link->iodt);
    free(link);
    return QEMM_IODT_header.next || QEMM_DetachWrapper();
}

void QEMM_UntrappedIO_Write(uint16_t port, uint8_t value)
{
#if 0
    if(QEMM_InCallback && port == QEMM_TrapHandlerREG.w.dx && value == QEMM_TrapHandlerREG.h.al)
    {
        DPMI_REG r = QEMM_TrapHandlerREG;
        r.w.cs = QEMM_OldCallbackCS;
        r.w.ip = QEMM_OldCallbackIP;
        r.w.ss = 0; r.w.sp = 0;
        DPMI_CallRealModeRETF(&r);
    }
    else
#endif
    {
        DPMI_REG r = {0};
        r.w.cs = QEMM_EntryCS;
        r.w.ip = QEMM_EntryIP;
        r.w.ax = 0x1A01; //QPI_UntrappedIOWrite
        r.h.bl = value;
        r.w.dx = port;
        DPMI_CallRealModeRETF(&r);
    }
}

uint8_t QEMM_UntrappedIO_Read(uint16_t port)
{
#if 0
    if(QEMM_InCallback && port == QEMM_TrapHandlerREG.w.dx)
    {
        DPMI_REG r = QEMM_TrapHandlerREG;
        r.w.cs = QEMM_OldCallbackCS;
        r.w.ip = QEMM_OldCallbackIP;
        r.w.ss = 0; r.w.sp = 0;
        DPMI_CallRealModeRETF(&r);
        return r.h.al;
    }
    else
#endif
    {
        DPMI_REG r = {0};
        r.w.cs = QEMM_EntryCS;
        r.w.ip = QEMM_EntryIP;
        r.w.ax = 0x1A00; //QPI_UntrappedIORead
        r.w.dx = port;
        return DPMI_CallRealModeRETF(&r) == 0 && !(r.w.flags&CPU_CFLAG) ? r.h.bl : 0;
    }
}

