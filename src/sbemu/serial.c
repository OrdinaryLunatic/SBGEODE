// SBEMU sbemu/serial.c
// based on: https://github.com/MindlapseDemos/wip-dosdemo/blob/master/src/dos/logger.c
//           GPLv3 by John Tsiombikas

#include "serial.h"

#include <stdio.h>
#include <go32.h>
#include <sys/farptr.h>

#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <pc.h>

#define UART_DATA	0
#define UART_DIVLO	0
#define UART_DIVHI	1
#define UART_FIFO	2
#define UART_LCTL	3
#define UART_MCTL	4
#define UART_LSTAT	5

#define DIV_9600			(115200 / 9600)
#define DIV_38400			(115200 / 38400)
#define DIV_115200			(115200 / 115200)
#define DIV_BAUD_MIDI                   DIV_38400
#define DIV_BAUD_DBG                    DIV_9600
#define DIV_BAUD_FASTDBG                DIV_115200
#define LCTL_8N1			0x03
#define LCTL_DLAB			0x80
//#define MCTL_DTR_RTS_OUT2	0x0b // Enable Interrupts
#define MCTL_DTR_RTS_OUT2	0x03 // Disable Interrupts
#define LST_TRIG_EMPTY		0x20

static unsigned int dbg_iobase = 0;
static unsigned int midi_iobase = 0;

#define BDA_COMPORTS 0x0400 // BIOS Data Area (BDA) address
static unsigned short
get_com_port_address(int portno)
{
    unsigned short p = _farpeekw(_dos_ds, BDA_COMPORTS + (portno-1)*2);
    return p;
}

void
ser_print_com_ports(void)
{
    for (int n = 1; n <= 4; n++) {
        printf("COM%d: %4.4x\n", n, get_com_port_address(n));
    }
}

static bool valid_uart_base(unsigned int base)
{
    // UART register offsets are ORed into the low three bits of the base.
    return base >= 0x100 && base <= 0xfff8 && !(base & 7);
}

bool ser_valid_device(int stype, unsigned int sdev)
{
    return sdev <= 4 || (stype == SBEMU_SERIAL_TYPE_MIDI && sdev == 9) ||
           valid_uart_base(sdev);
}

int ser_resolve(int stype, unsigned int sdev)
{
    if (sdev == 0 || (stype == SBEMU_SERIAL_TYPE_MIDI && sdev == 9))
        return 0;
    if (sdev <= 4)
        sdev = get_com_port_address(sdev);
    return valid_uart_base(sdev) ? (int)sdev : -1;
}

unsigned int ser_current_base(int stype)
{
    return stype == SBEMU_SERIAL_TYPE_MIDI ? midi_iobase : dbg_iobase;
}

int ser_setup(int stype, unsigned int sdev)
{
    int base = ser_resolve(stype, sdev);
    if (base < 0) {
        printf("Invalid COM port %d\n", sdev);
        return 1;
    }
    ser_configure(stype, base);
    return 0;
}

static void new_line(bool midi);
void ser_configure(int stype, unsigned int iobase)
{
    new_line(stype == SBEMU_SERIAL_TYPE_MIDI);
    if (stype == SBEMU_SERIAL_TYPE_MIDI)
        midi_iobase = iobase;
    else
        dbg_iobase = iobase;
    if (!iobase) return;

    unsigned int baud = (stype == SBEMU_SERIAL_TYPE_FASTDBG) ? DIV_BAUD_FASTDBG : ((stype == SBEMU_SERIAL_TYPE_MIDI) ? DIV_BAUD_MIDI : DIV_BAUD_DBG);
    /* set clock divisor */
    outp(iobase | UART_LCTL, LCTL_DLAB);
    outp(iobase | UART_DIVLO, baud & 0xff);
    outp(iobase | UART_DIVHI, baud >> 8);

    /* set format 8n1 */
    outp(iobase | UART_LCTL, LCTL_8N1);

    /* assert RTS and DTR */
    outp(iobase | UART_MCTL, MCTL_DTR_RTS_OUT2);

    // How to read output:
    // stty -F /dev/ttyS0 9600 cs8 -cstopb -parenb && cat /dev/ttyS0
    // or: stty -F /dev/ttyS0 115200 cs8 -cstopb -parenb && cat /dev/ttyS0

}

#ifndef SBGEODE_VERIFIED_COM1
#define SBGEODE_VERIFIED_COM1 0
#endif
/* Single-CPU DOS serial output. Only THRE permits retiring a byte. */
#ifndef MIDI_CAP
#define MIDI_CAP 4096u
#endif
#define LOG_CAP 256u
_Static_assert((MIDI_CAP & (MIDI_CAP-1))==0 && MIDI_CAP>=2, "ring size");
struct txq {
    unsigned head,tail,peak,sent,lost,polls,live;
};
static struct txq mt,dt;
static unsigned char midi_buf[MIDI_CAP],dbg_buf[LOG_CAP];
static unsigned timed_out,stopped,orphan,assist_cap,assist_max;
#ifndef HOST_TX
static inline unsigned tx_enter(void)
{
    unsigned f;
    __asm__ __volatile__("pushfl; popl %0; cli":"=r"(f)::"memory","cc");
    return f;
}
static inline void tx_leave(unsigned f)
{
    if(f&512) __asm__ __volatile__("sti":::"memory");
    else __asm__ __volatile__("":::"memory");
}
static inline unsigned tx_clock(void)
{
    unsigned t;
    __asm__ __volatile__("rdtsc":"=a"(t)::"edx","memory");
    return t;
}
#endif
static inline unsigned depth(const struct txq *q) { return q->head-q->tail; }
/* Requires exclusive ownership and separate physical qualification of
 * this COM1. IIR alone cannot establish TX depth. Never program FCR/IER. */
static bool qualified_tx(unsigned base,unsigned lcr)
{
#if SBGEODE_VERIFIED_COM1
    return base==0x3f8 && lcr==3 && inp(base|1)==0 &&
           inp(base|2)==0xc1;
#else
    (void)base;
    (void)lcr;
    return false;
#endif
}
static void pump(struct txq *q,unsigned base,unsigned char *buf,unsigned mask,bool allow_packet)
{
    for(unsigned n=0;n<2 && depth(q);++n) {
        unsigned s=inp(base|UART_LSTAT);
        ++q->polls;
        if(s==255 || !(s&LST_TRIG_EMPTY)) break;
        /* THRE was observed under CLI. At most one packet, even when
         * the model reports another THRE immediately after the last OUT. */
        unsigned count=depth(q);
        /* OUT to offset 0 addresses the divisor, not THR, under DLAB.
         * Never retire bytes in that state, even for a single byte. */
        unsigned lcr=inp(base|UART_LCTL);
        if(lcr & LCTL_DLAB) break;
        bool packet=allow_packet && n==0 && count>=2 && qualified_tx(base,lcr);
        if(!packet) count=1;
        else if(count>16) count=16;
        do {
            outp(base,buf[q->tail & mask]);
            ++q->tail;
            ++q->sent;
        } while(--count);
        q->live=1;
        if(packet) break;
    }
}
static void midi_drain(void) { pump(&mt,midi_iobase,midi_buf,MIDI_CAP-1,true); }
static void push(struct txq *q,unsigned char *buf,unsigned mask,unsigned char v)
{
    buf[q->head & mask]=v;
    ++q->head;
    if(depth(q)>q->peak) q->peak=depth(q);
}
void ser_putbyte(int c)
{
    if(!midi_iobase) return;
    unsigned f=tx_enter();
    c &= 255;
    if(depth(&mt)==MIDI_CAP) midi_drain();
    /* After overflow, do not continue with a possibly stale running status.
     * Preserve real-time and EOX if there is space, resume data on status. */
    if(depth(&mt)==MIDI_CAP || (orphan && c<128)) {
        ++mt.lost;
        /* Losing a clock, transport pulse or active sensing alone cannot
         * invalidate a partially transmitted message or running status.
         * Never undo an earlier loss. Keep guarding reset and reserved codes. */
        if(c!=0xf8 && c!=0xfa && c!=0xfb && c!=0xfc && c!=0xfe)
            orphan=1;
    } else {
        if(c>=128 && c<0xf7) orphan=0;
        push(&mt,midi_buf,MIDI_CAP-1,c);
    }
    midi_drain();
    tx_leave(f);
}
/* One bounded opportunity on the last write. Stop retrying a stuck line
 * until a real OUT advances the queue. Never enable IF in the polling loop. */
void ser_assist(unsigned mhz)
{
    if(!mhz || !depth(&mt) || (timed_out && stopped==mt.sent)) return;
    unsigned start=tx_clock(),n=0,old=mt.sent;
    timed_out=0;
    for(;;) {
        unsigned s=inp(midi_iobase|UART_LSTAT);
        ++n;
        if(s!=255 && (s&LST_TRIG_EMPTY)) {
            unsigned f=tx_enter();
            midi_drain();
            tx_leave(f);
            break;
        }
        if(s==255 || n==4096 || tx_clock()-start>=275u*mhz) {
            timed_out=1;
            stopped=old;
            ++assist_cap;
            break;
        }
    }
    if(n>assist_max) assist_max=n;
}
bool ser_busy(void)
{
    if(!midi_iobase) return false;
    unsigned f=tx_enter();
    midi_drain();
    bool busy=depth(&mt)>=2;
    tx_leave(f);
    return busy;
}
void ser_service(void)
{
    if(!depth(&mt) && !depth(&dt)) return;
    unsigned f=tx_enter();
    midi_drain();
    pump(&dt,dbg_iobase,dbg_buf,LOG_CAP-1,false);
    tx_leave(f);
}
static bool idle(unsigned base,const struct txq *q)
{
    if(!base || !q->live) return true;
    unsigned s=inp(base|UART_LSTAT);
    return s!=255 && (s&0x40);
}
bool ser_can_change(unsigned midi,bool route,bool debug)
{
    if((route || midi!=midi_iobase) && depth(&mt)) return false;
    return (midi==midi_iobase || idle(midi_iobase,&mt)) &&
           (!debug || idle(dbg_iobase,&dt));
}
static void new_line(bool midi)
{
    if(midi) mt.live=timed_out=orphan=0;
    else { dt.lost+=depth(&dt); dt.tail=dt.head; dt.live=0; }
}
bool ser_puts(const char *s)
{
    if(!dbg_iobase) return false;
    for(unsigned n=0;n<LOG_CAP && *s;++n,++s) {
        unsigned f=tx_enter(),cr=(*s=='\n');
        if(depth(&dt)+1+cr<=LOG_CAP) {
            if(cr) push(&dt,dbg_buf,LOG_CAP-1,'\r');
            push(&dt,dbg_buf,LOG_CAP-1,*s);
        } else dt.lost+=1+cr;
        tx_leave(f);
    }
    unsigned f=tx_enter();
    pump(&dt,dbg_iobase,dbg_buf,LOG_CAP-1,false);
    tx_leave(f);
    return true;
}
unsigned ser_metric(unsigned i)
{
    switch(i) {
    case 0:return mt.head;
    case 1:return mt.sent;
    case 2:return mt.peak;
    case 3:return mt.lost;
    case 4:return depth(&mt);
    case 5:return mt.polls;
    case 6:return assist_max;
    case 7:return assist_cap;
    case 8:return orphan;
    case 9:return timed_out;
    case 10:return dt.lost;
    case 11:return dt.sent;
    case 12:return depth(&dt);
    default:return 0;
    }
}
