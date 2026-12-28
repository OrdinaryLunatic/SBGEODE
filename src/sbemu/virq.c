#include "virq.h"
#include "pic.h"
#include "dpmi/dpmi.h"
#include "untrapio.h"
#include "dpmi/dbgutil.h"
#include <dos.h>
#include <string.h>

static uint8_t VIRQ_Mask[2];
static int VIRQ_Irq = -1;
static uint8_t VIRQ_ISR[2];
static uint8_t VIRQ_ReadISR[2], VIRQ_HostReadISR[2];

#define VIRQ_IS_VIRTUALIZING() (VIRQ_Irq != -1)

void VIRQ_Init()
{
    VIRQ_Mask[0] = inp(0x4D0);
    VIRQ_Mask[0] &= ~0x07;
    VIRQ_Mask[0] |= 0x04; //TODO: need a way to mask slave without writing OCW of slave (messing up client's IO)
    VIRQ_Mask[1] = inp(0x4D1); 

    VIRQ_Mask[0] = ~VIRQ_Mask[0];
    VIRQ_Mask[1] = ~VIRQ_Mask[1];
}

void VIRQ_Write(uint16_t port, uint8_t value)
{
    if((port & 1) == 0) // PIC command port
    {
        int index = port == 0x20 ? 0 : 1;
        // Only OCW3 with RR set selects a register. OCW2 leaves it selected.
        if((value & 0x9A) == 0x0A)
        {
            VIRQ_ReadISR[index] = value & 1;
            // A virtual selection never reaches the physical controller.
            if(!VIRQ_IS_VIRTUALIZING())
                VIRQ_HostReadISR[index] = value & 1;
        }
        else if(VIRQ_IS_VIRTUALIZING())
        {
            if(value == 0x20) // at most one in-service line per virtual PIC
                VIRQ_ISR[index] = 0;
            else if((value & 0xF8) == 0x60)
                VIRQ_ISR[index] &= ~(1u << (value & 7));
        }
    }
    if(!VIRQ_IS_VIRTUALIZING())
        UntrappedIO_OUT(port, value);
}

uint8_t VIRQ_Read(uint16_t port)
{
    if(VIRQ_IS_VIRTUALIZING())
    {
        //_LOG("VIRQR:%x\n",port);
        if((port&0x0F) == 0x00)
        {
            int index = ((port==0x20) ? 0 : 1);
            if(VIRQ_ReadISR[index])
            {
                _LOG("VIRQR: %x %x\n",port, VIRQ_ISR[index]);
                return VIRQ_ISR[index];
            }
        }
        _LOG("VIRQR: %x 0\n", port);
        return 0;
    }
    else
    {
        uint8_t value = UntrappedIO_IN(port);
        if((port&0x0F) == 0x00)
        {
            int index = ((port==0x20) ? 0 : 1);
            if(VIRQ_HostReadISR[index])
                value &= VIRQ_Mask[index];
        }
        return value;
    } 
}

static int VIRQ_RealModeVector = 1;
void VIRQ_SetRealModeVector(int enable) { VIRQ_RealModeVector = enable; }

void VIRQ_Invoke(uint8_t irq, DPMI_REG* reg, BOOL VM)
{
    if(!VIRQ_IsSupported(irq)) return;
    _LOG("CALLINT %d\n", irq);
    
    int mask = PIC_GetIRQMask();
    {   /* Geode: mask the PICs with interrupts disabled and give the 8259 time to
           withdraw INTR before they are enabled again. Writing the mask with IF=1
           while a request is pending (IRQ0 of a game's fast timer) lets the CPU
           acknowledge an interrupt that is no longer there: a spurious IRQ7. Allow pending requests to settle before enabling interrupts. */
        int ifl = CLI();
        PIC_SetIRQMask(0xFFFF);
        (void)PIC_GetIRQMask();
        (void)PIC_GetIRQMask();
        if(ifl) STI();
    }
    VIRQ_ISR[0] = VIRQ_ISR[1] = 0;
    if(irq < 8) //master
        VIRQ_ISR[0] = 1 << irq;
    else //slave
    {
        VIRQ_ISR[0] = 0x04; //cascade
        VIRQ_ISR[1] = 1 << (irq-8);
    }
    
    VIRQ_Irq = irq;
    if(VM) //pm/rm int method not working good yet (Miles Sound) - works after modify HDPMI.
    {
        DPMI_REG r = *reg;
        r.w.ss = r.w.sp = 0;
        r.w.flags = 0;
        DPMI_CallRealModeINT(PIC_IRQ2VEC(irq), &r); //now this works with new HDPMI
    }
    else if(VIRQ_RealModeVector)
    {   /* Deliver the IRQ to the real-mode vector. A resident sound driver can
           refill its DMA buffer even when its client runs under a DOS extender. */
        DPMI_REG r;
        memset(&r, 0, sizeof(r));
        DPMI_CallRealModeINT(PIC_IRQ2VEC(irq), &r);
    }
    else
    {
        // The inline INT instruction requires an immediate vector.
        switch(irq)
        {
            case 5: DPMI_CallProtectedModeINT(0x0D, *reg); break;
            case 7: DPMI_CallProtectedModeINT(0x0F, *reg); break;
            case 9: DPMI_CallProtectedModeINT(0x71, *reg); break;
        }
    }
    VIRQ_Irq = -1;

    //_LOG("CPU FLAGS: %x\n", CPU_FLAGS());
    PIC_SetIRQMask(mask);

    _LOG("CALLINTEND\n");
}
