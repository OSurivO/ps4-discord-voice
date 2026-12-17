OO := $(HOME)/workspace/rdr2-ps5-pc-coop/toolchain/openorbis-0.5.4/OpenOrbis/PS4Toolchain
GH := $(HOME)/workspace/rdr2-ps5-pc-coop/toolchain/goldhen-sdk
all: ../discord-ps4-audio.prx
main.o: main_min.c
	clang --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -O2 -isysroot $(OO) -isystem $(OO)/include -c main_min.c -o main.o
crtprx.o: $(GH)/crt/crtprx.c
	clang -target x86_64-pc-linux-gnu -ffreestanding -nostdlib -fno-builtin -fPIC -isysroot $(OO) -isystem $(OO)/include -c $(GH)/crt/crtprx.c -o crtprx.o
plugin.elf: main.o crtprx.o
	ld.lld -m elf_x86_64 -pie --script $(OO)/link.x -e _init --eh-frame-hdr -L$(OO)/lib -o $@ crtprx.o main.o -lSceLibcInternal -lkernel
../discord-ps4-audio.prx: plugin.elf
	OO_PS4_TOOLCHAIN=$(OO) $(OO)/bin/linux/create-fself -in=plugin.elf -out=plugin.oelf --lib=$@ --paid 0x3800000000000011
