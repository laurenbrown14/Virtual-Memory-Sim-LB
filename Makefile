CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -g
ASM = nasm
ASMFLAGS = -f elf64 -g
LD = ld

TARGETS = vmtrace short-loop

all: $(TARGETS)

vmtrace: main.cpp
	$(CXX) $(CXXFLAGS) -o vmtrace main.cpp

short-loop: short-loop.asm
	$(ASM) $(ASMFLAGS) -o short-loop.o short-loop.asm
	$(LD) -o short-loop short-loop.o

clean:
	rm -f $(TARGETS) *.o

.PHONY: all clean