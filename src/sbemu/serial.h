#pragma once

#include <stdbool.h>

#define SBEMU_SERIAL_TYPE_DBG      0
#define SBEMU_SERIAL_TYPE_MIDI     1
#define SBEMU_SERIAL_TYPE_FASTDBG  2

int
ser_setup(int stype, unsigned int sdev);

// Check the numeric selector without consulting the BIOS or programming a UART.
bool ser_valid_device(int stype, unsigned int sdev);

// Resolve a COM number or an explicit address without touching the UART.
// Zero disables serial output. A negative result leaves the current route intact.
int ser_resolve(int stype, unsigned int sdev);
unsigned int ser_current_base(int stype);
void ser_configure(int stype, unsigned int iobase);

bool
ser_puts(const char *s);

void
ser_putbyte(int b);

void
ser_print_com_ports(void);
void ser_assist(unsigned mhz);
void ser_service(void);
bool ser_busy(void);
bool ser_can_change(unsigned midi,bool route,bool debug);
unsigned ser_metric(unsigned i);
