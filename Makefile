# Lifeline - build for QNX 8.0 with qcc.
#
#   source ~/qnx800/qnxsdp-env.sh      (Windows: qnxsdp-env.bat)
#   make                                x86_64 target (QEMU)
#   make ARCH=aarch64                   Raspberry Pi 4/5
#   make linux-bench                    jitterbench for a Linux host (gcc)
#
ARCH    ?= x86_64
ifeq ($(ARCH),aarch64)
  VARIANT := gcc_ntoaarch64le
else
  VARIANT := gcc_ntox86_64
endif

QCC     ?= qcc
CC      := $(QCC) -V$(VARIANT)
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iinclude
OUT     := build/$(ARCH)

PROGS   := supervisor controld sensord lungsim advisor dashboard faultctl hog jitterbench
BINS    := $(addprefix $(OUT)/,$(PROGS))
COMMON  := $(OUT)/common.o

all: $(BINS)

$(OUT):
	mkdir -p $(OUT)

$(COMMON): src/common.c include/lifeline.h | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/supervisor: src/supervisor.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ -lslog2

$(OUT)/sensord: src/sensord.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ -lm

$(OUT)/lungsim $(OUT)/advisor: $(OUT)/%: src/%.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^ -lm

$(OUT)/controld $(OUT)/dashboard $(OUT)/faultctl $(OUT)/hog: $(OUT)/%: src/%.c $(COMMON)
	$(CC) $(CFLAGS) -o $@ $^

$(OUT)/jitterbench: bench/jitterbench.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

linux-bench:
	mkdir -p build/linux
	gcc -O2 -Wall -o build/linux/jitterbench bench/jitterbench.c

clean:
	rm -rf build

.PHONY: all clean linux-bench
