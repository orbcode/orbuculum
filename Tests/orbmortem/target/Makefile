# Build the orbmortem flow test image. Needs arm-none-eabi-gcc.
#
# The image is linked to run from RAM. Defaults suit any STM32 (RAM at 0x20000000);
# override RAM_ORIGIN / RAM_LENGTH / FAR_ORIGIN / CPU for other Cortex-M targets with an ETM.
# BAD_ADDRESS is somewhere that gives a bus fault when read or run from, if 0x30000000 does not (on some
# parts that is another way to reach the RAM). O is where to put what is built, for more than one target.

CROSS      ?= arm-none-eabi-
CPU        ?= cortex-m7
RAM_ORIGIN ?= 0x20000000
RAM_LENGTH ?= 0x10000
FAR_ORIGIN ?= 0x20020000
BAD_ADDRESS ?=
O          ?= .

CFLAGS  = -mcpu=$(CPU) -mthumb -mfloat-abi=soft -O1 -g3 -Wall -Wextra -Wno-override-init \
          -ffreestanding -fno-inline -fno-optimize-sibling-calls -fno-builtin \
          -finstrument-functions -fdebug-prefix-map=$(CURDIR)=. \
          $(if $(BAD_ADDRESS),-DBAD_ADDRESS=$(BAD_ADDRESS)UL)
ASFLAGS = -mcpu=$(CPU) -mthumb -g3 -fdebug-prefix-map=$(CURDIR)=.
LDFLAGS = -nostdlib -Wl,--gc-sections -Wl,--defsym=RAM_ORIGIN=$(RAM_ORIGIN) \
          -Wl,--defsym=RAM_LENGTH=$(RAM_LENGTH) -Wl,--defsym=FAR_ORIGIN=$(FAR_ORIGIN) -Wl,--build-id=none -T flowtest.ld

OBJS = $(addprefix $(O)/,startup.o flowtest.o asmflow.o asmforms.o)

all: $(O)/flowtest.elf $(O)/flowtest.sym

$(O)/flowtest.elf: $(OBJS) flowtest.ld
	$(CROSS)gcc $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS)

$(O)/flowtest.sym: $(O)/flowtest.elf
	$(CROSS)nm -n -S $< > $@

$(O)/%.o: %.c flowtest.h | $(O)
	$(CROSS)gcc $(CFLAGS) -c -o $@ $<

$(O)/%.o: %.S | $(O)
	$(CROSS)gcc $(ASFLAGS) -c -o $@ $<

$(O):
	mkdir -p $(O)

clean:
	rm -f $(OBJS) $(O)/flowtest.elf $(O)/flowtest.sym

.PHONY: all clean
