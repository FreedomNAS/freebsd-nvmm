# A 32-bit multiboot kernel, built with the base system's clang or with gcc.
CC?=	cc
LD?=	ld
CFLAGS=	-m32 -march=i686 -O1 -ffreestanding -fno-pic -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-sse -Wall

all: taskswitch.elf

taskswitch.elf: taskswitch.c linker.ld
	$(CC) $(CFLAGS) -c -o taskswitch.o taskswitch.c
	$(LD) -m elf_i386 -static -T linker.ld -o taskswitch.elf taskswitch.o

clean:
	rm -f taskswitch.o taskswitch.elf
