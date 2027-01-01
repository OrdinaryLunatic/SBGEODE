TARGET := output/sbemu.exe
CC := i586-pc-msdosdjgpp-gcc
CXX := i586-pc-msdosdjgpp-g++
NASM := nasm
DEBUG ?= 0

VERSION ?= 1.0.4

INCLUDES := -I./mpxplay -I./sbemu
DEFINES := -D__DOS__ -DSBEMU -DDEBUG=$(DEBUG) -DMAIN_SBEMU_VER=\"$(VERSION)\"
# Explicit opt-in for a physically verified 16-byte TX FIFO on COM1.
ifeq ($(COM1_FIFO16),1)
DEFINES += -DSBGEODE_VERIFIED_COM1=1
endif
CFLAGS := -fcommon -march=i386 -ffast-math -O2 -flto $(INCLUDES) $(DEFINES)
LDFLAGS := -lstdc++ -lm -Wno-attributes

ifeq ($(DEBUG),0)
LDFLAGS += -s
CFLAGS += -DNDEBUG
endif

ifeq ($(V),1)
SILENTCMD :=
SILENTMSG := @true
else
SILENTCMD := @
SILENTMSG := @printf
endif

VPATH += .
VPATH += sbemu
VPATH += sbemu/dpmi

all: $(TARGET)

CARDS_SRC := mpxplay/au_cards/ac97_def.c \
             mpxplay/au_cards/au_base.c \
             mpxplay/au_cards/au_cards.c \
             mpxplay/au_cards/dmairq.c \
             mpxplay/au_cards/pcibios.c \
             mpxplay/au_cards/ioport.c \
             mpxplay/au_cards/sc_geode.c

SBEMU_SRC := sbemu/dbopl.cpp \
	     sbemu/opl3emu.cpp \
	     sbemu/pic.c \
	     sbemu/sbemu.c \
	     sbemu/untrapio.c \
	     sbemu/vdma.c \
	     sbemu/virq.c \
	     sbemu/serial.c \
             sbemu/vpcspeaker.c \
	     sbemu/dpmi/xms.c \
	     sbemu/dpmi/dpmi.c \
	     sbemu/dpmi/dbgutil.c \
	     sbemu/dpmi/dpmi_dj2.c \
	     sbemu/dpmi/dpmi_tsr.c \
	     sbemu/dpmi/djgpp/gormcb.c \
		 sbemu/dpmi/djgpp/gopint.c \
	     main.c \
	     qemm.c \
	     utility.c \
	     hdpmipt.c \
		 irqguard.c \
		 vmpu.c \

SRC := $(CARDS_SRC) $(SBEMU_SRC)
OBJS := $(patsubst %.cpp,output/%.o,$(patsubst %.c,output/%.o,$(SRC)))
OBJS += output/xmslow_blob.o
DEPS := $(filter-out output/xmslow_blob.d,$(OBJS:.o=.d))

.PHONY: all clean distclean FORCE
.DELETE_ON_ERROR:

# Preserve stamp mtimes on no-op builds. Keep link flags separate so a
# second link for symbols can reuse the exact same LTO objects.
quote = '$(subst ','"'"',$(1))'
output/.compile: settings = $(call quote,$(CC)) $(call quote,$(CXX)) $(call quote,$(CFLAGS))
output/.link: settings = $(call quote,$(LDFLAGS))
output/.asm: settings = $(call quote,$(NASM))
output/.compile output/.link output/.asm: FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' $(settings) > $@.tmp && { cmp -s $@.tmp $@ && $(RM) $@.tmp || mv -f $@.tmp $@; }

$(TARGET): $(OBJS) makefile output/.link
	@mkdir -p $(dir $@)
	$(SILENTMSG) "LINK\t$@\n"
	$(SILENTCMD)$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

output/%.o: %.c
	@mkdir -p $(dir $@)
	$(SILENTMSG) "CC\t$@\n"
	$(SILENTCMD)$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

output/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(SILENTCMD)$(SILENTMSG) "CXX\t$@\n"
	$(SILENTCMD)$(CXX) $(CFLAGS) -MMD -MP -c $< -o $@

output/xmslow.bin: sbemu/xmslow.asm makefile output/.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin -o $@ $<

output/xmslow_blob.o: sbemu/xmslow_blob.S output/xmslow.bin
	$(SILENTCMD)$(CC) -c $< -o $@

$(OBJS): makefile output/.compile
-include $(DEPS)

clean:
	$(SILENTMSG) "CLEAN\n"
	$(SILENTCMD)$(RM) $(OBJS)
	$(SILENTCMD)$(RM) $(DEPS) output/xmslow.bin output/.compile output/.link output/.asm
# delete LTO -save-temps files
	$(SILENTCMD)$(RM) output/sbemu.ltrans*

distclean: clean
	$(SILENTMSG) "DISTCLEAN\n"
	$(SILENTCMD)$(RM) $(TARGET)
