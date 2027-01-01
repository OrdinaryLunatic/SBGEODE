#include "vdma.h"
#include "untrapio.h"
#include "dpmi/dbgutil.h"

//registers
static uint16_t VDMA_Regs[32];
static uint8_t VDMA_PageRegs[8];
static uint8_t VDMA_Modes[8];

//internal datas
static uint8_t VDMA_VMask[8];
static uint32_t VDMA_Addr[8];   //initial addr
static int32_t VDMA_Index[8]; //current addr offset
static int32_t VDMA_Counter[8]; //initial counter
static int32_t VDMA_CurCounter[8]; //current counter

// The byte pointer is shared within each controller. A read latches only
// the high byte. A write stages only the low byte until a matching OUT.
static struct {
    uint8_t reg, byte;
} VDMA_Pair[2];
#define VDMA_PAIR_WRITE 8  // normalized address/count registers are 0..7

static uint8_t VDMA_Complete[8];
// Reading status clears TC, but cannot rearm a spent single transfer.
static uint8_t VDMA_Exhausted[8];
static uint8_t VDMA_Masked[2];
static const int8_t VDMA_PortChannelMap[16] = //0x8x map
{
    -1, 2, 3, 1, -1, -1, -1, 0,
    -1, 6, 7, 5, -1, -1, -1, 4,
};

#define VMDA_IS_CHANNEL_VIRTUALIZED(channel) (channel != -1 && VDMA_VMask[channel])

void VDMA_Write(uint16_t port, uint8_t byte)
{
    // Upper DMA ports are remapped to register indices only for emulation.
    const uint16_t physical_port = port;
    _LOG("VDMA write: %x, %x\n", port, byte);
    if((port >= VDMA_REG_STATUS_CMD && port <= VDMA_REG_MULTIMASK) || (port >= VDMA_REG_STATUS_CMD16 && port <= VDMA_REG_MULTIMASK16))
    {
        int base = 0;
        int channelbase = 0;
        if((port >= VDMA_REG_STATUS_CMD16 && port <= VDMA_REG_MULTIMASK16))
        {
            port = (port - VDMA_REG_STATUS_CMD16)/2 + 8; //map to 0x8~0xF
            base = 16;
            channelbase = 4;
        }

        uint8_t *mask = &VDMA_Masked[channelbase >> 2];
        if(port == VDMA_REG_SINGLEMASK)
        {
            uint8_t bit = 1 << (byte & 3);
            if(byte & 4) *mask |= bit;
            else *mask &= ~bit;
        }
        else if(port == VDMA_REG_MULTIMASK) *mask = byte & 15;
        else if(port == VDMA_REG_MASK_RESET) *mask = 0;
        else if(port == VDMA_REG_IMM_RESET)
        {
            *mask = 15;
            for(int i = channelbase; i < channelbase + 4; ++i)
                VDMA_Complete[i] = 0;
            VDMA_Regs[base+VDMA_REG_FLIPFLOP] = 0;
        }
        else if(port == VDMA_REG_FLIPFLOP)
            VDMA_Regs[base+port] = 0;
        else if(port == VDMA_REG_MODE)
        {
            int channel = byte&0x3; //0~3
            VDMA_Modes[channelbase+channel] = byte&~0x3;
        }
        else
            VDMA_Regs[base+port] = byte;
    }
    else if((port >= VDMA_REG_CH0_ADDR && port <= VDMA_REG_CH3_COUNTER) || (port >= VDMA_REG_CH4_ADDR && port <= VDMA_REG_CH7_COUNTER))
    {
        int channel = (port>>1);
        int base = 0;

        if((port >= VDMA_REG_CH4_ADDR && port <= VDMA_REG_CH7_COUNTER))
        {
            port = (port - VDMA_REG_CH4_ADDR)/2; //map to 0x0~0x7
            base = 16;
            channel = (port>>1) + 4;
        }
        //_LOG("base:%d port:%d\n", base, port);

        //some programs doesn't write flipflop before access 16 bit data
        //prevent unlrelated channel writes (e.g. floppy DMA accessed by BIOS) to change flipflop during program and cause crash (reading incorrect addresses)
        if(VMDA_IS_CHANNEL_VIRTUALIZED(channel))
        {
            int ctl = channel >> 2;
            if(!(VDMA_Regs[base+VDMA_REG_FLIPFLOP]++ & 1))
            {
                VDMA_Pair[ctl].reg = port | VDMA_PAIR_WRITE;
                VDMA_Pair[ctl].byte = byte;
            }
            else if(VDMA_Pair[ctl].reg == (port | VDMA_PAIR_WRITE))
            {
                uint16_t word = VDMA_Pair[ctl].byte | (byte << 8);
                VDMA_Regs[base+port] = word;
                if(!(port & 1))
                {
                    VDMA_Index[channel] = 0;
                    VDMA_Addr[channel] = (VDMA_Addr[channel]&~0xFFFF) | word;
                }
                else
                {
                    VDMA_CurCounter[channel] = VDMA_Counter[channel] = word + 1;
                    VDMA_Exhausted[channel] = FALSE;
                }
            }
        }
    }
    else if(port >= 0x80 && port <= 0x8F)//page registers 0x87~0x8F
    {
        int channel = VDMA_PortChannelMap[port-0x80];
        if(channel != -1)
        {
            VDMA_PageRegs[channel] = byte;
            VDMA_Index[channel] = 0;
            VDMA_Addr[channel] &= 0xFFFF;
            VDMA_Addr[channel] |= byte<<16;
        }
    }

    UntrappedIO_OUT(physical_port, byte);
}

uint8_t VDMA_Read(uint16_t port)
{
    _LOG("VDMA read: %x\n", port);
    int channel = -1;
    if(port <= VDMA_REG_CH3_COUNTER) channel = (port>>1);
    else if(port >= VDMA_REG_CH4_ADDR && port <= VDMA_REG_CH7_COUNTER) channel = ((port-VDMA_REG_CH4_ADDR)/4)+4;
    else if(port>=0x80 && port <= 0x8F) channel = VDMA_PortChannelMap[port-0x80];

    if(VMDA_IS_CHANNEL_VIRTUALIZED(channel))
    {
        if((port >= VDMA_REG_CH0_ADDR && port <= VDMA_REG_CH3_COUNTER) || (port >= VDMA_REG_CH4_ADDR && port <= VDMA_REG_CH7_COUNTER) )
        {
            int base = 0;
            if((port >= VDMA_REG_CH4_ADDR && port <= VDMA_REG_CH7_COUNTER))
            {
                port = (port-VDMA_REG_CH4_ADDR)/2;
                base = 16;
            }
            //_LOG("base:%d port:%d\n", base, port);

            int value = VDMA_Regs[base+port];
            _LOG("VDMA %s: %d\n", ((port&0x1) == 1) ? "counter" : "addr", value);
            int ctl = channel >> 2;
            if(!(VDMA_Regs[base+VDMA_REG_FLIPFLOP]++ & 1))
            {
                VDMA_Pair[ctl].reg = port;
                VDMA_Pair[ctl].byte = value >> 8;
                return value & 0xFF;
            }
            return VDMA_Pair[ctl].reg == port ? VDMA_Pair[ctl].byte : value >> 8;
        }
        else
            return VDMA_PageRegs[channel];
    }

    uint8_t result = UntrappedIO_IN(port);

    if(port == VDMA_REG_STATUS_CMD || port == VDMA_REG_STATUS_CMD16)
    {   //Geode: each controller reports its own four channels in bits 0-3 (terminal count) and 4-7 (request);
        //before, port D0h (channels 4-7) was not emulated and channels 4-7 set bits 4-7 of port 08h
        const int first = port == VDMA_REG_STATUS_CMD ? 0 : 4;
        for(int i = first; i < first + 4; ++i)
        {
            if(VMDA_IS_CHANNEL_VIRTUALIZED(i))
            {
                const int b = i - first;
                result &= ~((1<<b) | (1<<(b+4)));
                result |= VDMA_Complete[i] ? (1<<b) : 0;
                //result |= !VDMA_Complete[i] && VDMA_Index[i] != -1 && VDMA_Index[i] < VDMA_GetCounter(i) ? (1<<(i+4)) : 0;
                VDMA_Complete[i] = 0; //clear on read
            }
        }
        _LOG("VDMA status: %02x\n", result);
    }
    return result;
}

void VDMA_Virtualize(int channel, int enable)
{
    if(channel >= 0 && channel <= 7)
    {
        _LOG("VDMA channel: %d %s\n", channel, enable ? "enabled" : "disabled");
        if(VDMA_VMask[channel] != !!enable)
            VDMA_Regs[(channel < 4 ? 0 : 16)+VDMA_REG_FLIPFLOP] = 0;
        VDMA_VMask[channel] = enable ? 1: 0;
    }
}

uint32_t VDMA_GetAddress(int channel)
{
    int size = channel <= 3 ? 1 : 2;
    // On the word controller A16 comes from address bit 15. Keep the
    // complete page latch for readback, but only use A17..23 here.
    uint32_t page = VDMA_Addr[channel] & (size == 1 ? 0xff0000u : 0xfe0000u);
    return (page | (VDMA_Addr[channel]&0xFFFF)*size); //addr reg for 16 bit is real addr/2.
}

uint32_t VDMA_GetCounter(int channel)
{
    int size = channel <= 3 ? 1 : 2;
    return VDMA_CurCounter[channel] * size; //counter for 16 bit is in words
}

uint32_t VDMA_GetAvailable(int channel)
{
    if(VDMA_Exhausted[channel] || (VDMA_Masked[channel >> 2] & (1 << (channel & 3))))
        return 0;
    return VDMA_GetCounter(channel);
}

int32_t VDMA_GetIndex(int channel)
{
    int size = channel <= 3 ? 1 : 2;
    return VDMA_Index[channel] * size;
}

int32_t VDMA_SetIndexCounter(int channel, int32_t index, int32_t counter)
{
    const int size = channel <= 3 ? 1 : 2;
    int base = channel <= 3 ? (channel<<1) : 16+((channel-4)<<1);

    if(counter <= 0)
    {
        counter = 0x10000*size;
        VDMA_ToggleComplete(channel);
        if(VDMA_GetAuto(channel))
        {
            index = 0;
            counter = VDMA_Counter[channel]*size;
        }
        else
            VDMA_Exhausted[channel] = TRUE;
    }
    //_LOG("counter: %d, index: %d, size: %d\n", counter, index, size);
    VDMA_CurCounter[channel] = counter / size;
    VDMA_Index[channel] = index / size;
    
    // Keep the live registers current even during a split read. Resetting
    // the byte pointer abandons the pair without freezing future reads.
    VDMA_Regs[base+1] = VDMA_CurCounter[channel]-1;
    VDMA_Regs[base] = VDMA_Addr[channel] + VDMA_Index[channel];
    // The page latch changes only on a page-port write.
    //_LOG("cur counter: %d\n", counter);
    return VDMA_Index[channel] * size;
}

int VDMA_GetAuto(int channel)
{
    return VDMA_Modes[channel]&(1<<4);
}

int VDMA_GetWriteMode(int channel)
{
    return (VDMA_Modes[channel]&0x0C) == 0x04;
}

void VDMA_ToggleComplete(int channel)
{
    VDMA_Complete[channel] = 1;
}

void VDMA_WriteData(int channel, uint8_t data)
{
    if(VDMA_GetWriteMode(channel) && VDMA_GetAvailable(channel))
    {
        uint32_t addr = VDMA_GetAddress(channel);
        int32_t index = VDMA_GetIndex(channel);

        uint32_t mask = channel < 4 ? 0xffffu : 0x1ffffu;
        uint32_t target = (addr & ~mask) | ((addr + index) & mask);
        uint32_t page = target & ~4095u;
        uint32_t linear = page;
        if(page >= 0x100000)
        {
            linear = DPMI_MapMemory(page, 4096);
            if(!linear) return; // Never write through a failed mapping.
        }
        DPMI_LMemcpy(linear + (target & 4095u), DPMI_PTR2L(&data), 1);
        if(page >= 0x100000)
            DPMI_UnmappMemory(linear);
        VDMA_SetIndexCounter(channel, index+1, VDMA_GetCounter(channel)-1);
    }
}
