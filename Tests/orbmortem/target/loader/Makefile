# Build the images that the loader tests (../../test_loader.py) work from. Needs arm-none-eabi-gcc and g++,
# and a g++ for an x86-64 host. None of this is needed to run the tests; what is built here is kept in
# ../../data/loader, along with what the toolchain says is in each image.
#
#   mixed.elf   : C++ with debug information, linked with C and assembly that have none
#   nodebug.elf : The same with all of the debug information taken out
#   zero.elf    : Code from address zero up, and a function that the linker threw away
#   split4.elf  : A function that is in two places, described the DWARF4 way (.debug_ranges)
#   split5.elf  : ...and the DWARF5 way (.debug_rnglists)
#
# The last two are x86-64, because gcc will not split a function for Arm. Nothing is ever run, and the
# reading of functions and lines does not care what the instructions are. (Not every gcc splits this one
# either. If nm does not show a 'split(int, int*) [clone .cold]' in the result, the test will say so.)

CROSS  ?= arm-none-eabi-
HOSTCXX ?= g++
O      ?= ../../data/loader

ARCH     = -mcpu=cortex-m7 -mthumb -mfloat-abi=soft
COMMON   = -O1 -Wall -Wextra -ffreestanding -fno-inline -fno-builtin -fdebug-prefix-map=$(CURDIR)=.
CXXFLAGS = $(ARCH) $(COMMON) -g3 -fno-exceptions -fno-rtti
LDFLAGS  = -nostdlib -Wl,--build-id=none
HOSTFLAGS = -O2 -Wall -ffreestanding -fno-pie -no-pie -static -nostdlib -fdebug-prefix-map=$(CURDIR)=. \
            -Wl,--build-id=none -Wl,-Ttext=0x10000 -Wl,--unresolved-symbols=ignore-all

IMAGES = $(addprefix $(O)/,mixed.elf nodebug.elf zero.elf split4.elf split5.elf)

all: $(IMAGES) $(IMAGES:.elf=.ref)

$(O)/mixed.elf: shapes.cpp more.cpp plain.c bare.S shapes.h mixed.ld | $(O)
	$(CROSS)g++ $(CXXFLAGS) -c -o $(O)/shapes.o shapes.cpp
	$(CROSS)g++ $(CXXFLAGS) -c -o $(O)/more.o more.cpp
	$(CROSS)gcc $(ARCH) $(COMMON) -c -o $(O)/plain.o plain.c
	$(CROSS)gcc $(ARCH) -c -o $(O)/bare.o bare.S
	$(CROSS)gcc $(ARCH) $(LDFLAGS) -T mixed.ld -o $@ $(O)/shapes.o $(O)/more.o $(O)/plain.o $(O)/bare.o
	rm -f $(O)/shapes.o $(O)/more.o $(O)/plain.o $(O)/bare.o

$(O)/nodebug.elf: $(O)/mixed.elf
	$(CROSS)objcopy --strip-debug $< $@

$(O)/zero.elf: zero.c zero.ld | $(O)
	$(CROSS)gcc $(ARCH) $(COMMON) -g3 -ffunction-sections $(LDFLAGS) -Wl,--gc-sections -T zero.ld -o $@ zero.c

$(O)/split4.elf: split.cpp | $(O)
	$(HOSTCXX) $(HOSTFLAGS) -gdwarf-4 -o $@ split.cpp

$(O)/split5.elf: split.cpp | $(O)
	$(HOSTCXX) $(HOSTFLAGS) -gdwarf-5 -o $@ split.cpp

# What the toolchain makes of each image, for the tests to compare with
$(O)/split%.ref: $(O)/split%.elf
	../../test_loader.py --make --elf $< --ref $@ --readelf readelf --addr2line addr2line --cxxfilt c++filt

$(O)/%.ref: $(O)/%.elf
	../../test_loader.py --make --elf $< --ref $@ --readelf $(CROSS)readelf --addr2line $(CROSS)addr2line --cxxfilt $(CROSS)c++filt

$(O):
	mkdir -p $(O)

clean:
	rm -f $(IMAGES) $(IMAGES:.elf=.ref)

.PHONY: all clean
