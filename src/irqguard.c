#include <string.h>
#include <assert.h>
#include "irqguard.h"
#include "sbemu/dpmi/dpmi.h"
#include "sbemu/pic.h"

static BOOL IRQGUARD_Installed;
static uint32_t IRQGUARD_DOSMEM;
static DPMI_ISR_HANDLE IRQGUARD_Handle;
static uint8_t IRQGUARD_IRQ = 0xFF;
#define IRQGUARD_BYTE_LOC 4

static void __NAKED IRQGUARD_Handler()
{
    _ASM_BEGIN16
        _ASM(cmp byte ptr cs:[4], 1) //IRQGUARD_BYTE_LOC: guard enabled?
        _ASM(je skip)
        _ASM(pushf) //calling iret
        _ASM(call dword ptr cs:[0]) //call handler
    _ASMLBL(skip:)
        _ASM(iret)
    _ASM_END16
}
static void __NAKED IRQGUARD_HandlerEnd() {}

BOOL IRQGUARD_Matches(uint8_t irq)
{
    return IRQGUARD_Installed && irq == IRQGUARD_IRQ;
}

BOOL IRQGUARD_Install(uint8_t irq)
{
    if(IRQGUARD_Matches(irq))
        return TRUE;

    const uint16_t datasize = IRQGUARD_BYTE_LOC+1; //far ptr + guard byte
    if(!IRQGUARD_DOSMEM)
    {
        uint32_t codesize = (uintptr_t)&IRQGUARD_HandlerEnd - (uintptr_t)&IRQGUARD_Handler;
        IRQGUARD_DOSMEM = DPMI_HighMalloc((codesize+datasize+15)>>4, TRUE);
        if(IRQGUARD_DOSMEM == 0)
            return FALSE;
        DPMI_LMemcpy(DPMI_SEGOFF2L(IRQGUARD_DOSMEM, datasize), DPMI_PTR2L(&IRQGUARD_Handler), codesize);
    }    

    if(IRQGUARD_Installed && DPMI_UninstallRealModeISR_Direct(&IRQGUARD_Handle) != 0)
        return FALSE;
    
    int vec = PIC_IRQ2VEC(irq);
    CLIS();
    //install handler
    //need install to DPMI because PM games may install RM handler (rm mode sound card drivers) to DPMI
    //if rawIVT is used, it will prevent DPMI and PM games to process it
    if(DPMI_InstallRealModeISR_Direct(vec, (uint16_t)IRQGUARD_DOSMEM, datasize, &IRQGUARD_Handle, FALSE) != 0)
    {
        // Keep the wrapper available for rollback, even if no UMB is free.
        IRQGUARD_Installed = FALSE;
        IRQGUARD_IRQ = 0xFF;
        STIL();
        return FALSE;
    }
    //far ptr
    DPMI_LMemcpy(DPMI_SEGOFF2L(IRQGUARD_DOSMEM, 0), DPMI_PTR2L(&IRQGUARD_Handle.old_rm_offset), 2);
    DPMI_LMemcpy(DPMI_SEGOFF2L(IRQGUARD_DOSMEM, 2), DPMI_PTR2L(&IRQGUARD_Handle.old_rm_cs), 2);
    //init guard byte
    IRQGUARD_Installed = TRUE;
    IRQGUARD_IRQ = irq;
    IRQGUARD_Disable();
    STIL();
    return TRUE;
}

BOOL IRQGUARD_Uninstall()
{
    if(IRQGUARD_Installed)
    {
        assert(IRQGUARD_Handle.old_rm_offset != 0);
        assert(IRQGUARD_Handle.old_rm_cs != 0);
        if(DPMI_UninstallRealModeISR_Direct(&IRQGUARD_Handle) != 0)
            return FALSE;
        memset(&IRQGUARD_Handle, 0, sizeof(IRQGUARD_Handle));
        IRQGUARD_Installed = 0;
        IRQGUARD_IRQ = 0xFF;
    }
    if(IRQGUARD_DOSMEM)
    {
        DPMI_HighFree(IRQGUARD_DOSMEM);
        IRQGUARD_DOSMEM = 0;
    }
    return TRUE;
}

void IRQGUARD_Enable()
{
    if(IRQGUARD_Installed)
        DPMI_StoreB(DPMI_SEGOFF2L(IRQGUARD_DOSMEM, IRQGUARD_BYTE_LOC), 1);
}

void IRQGUARD_Disable()
{
    if(IRQGUARD_Installed)
        DPMI_StoreB(DPMI_SEGOFF2L(IRQGUARD_DOSMEM, IRQGUARD_BYTE_LOC), 0);
}
