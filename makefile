KERNEL := $(shell uname)
MACHINE := $(shell uname -m)
KERNEL_VER := $(shell uname -v)
CPUS := $(shell (nproc --all || sysctl -n hw.ncpu) 2>/dev/null || echo 1)
BRANCH := $(shell git rev-parse --abbrev-ref HEAD)
VERSION := $(shell sed -n 's/^\#define TRXD_VERSION "\(.*\)"/\1/p' include/version.hpp)

CC = gcc
CFLAGS = -O2
CFLAGS += -std=gnu2x

CPP = g++
CPPFLAGS = -O2
CPPFLAGS += -std=c++17 -Iinclude
CPPFLAGS += -Wall -Wextra

LDFLAGS = -L/lib/aarch64-linux-gnu -Wl,-whole-archive -luhd -Wl,-no-whole-archive -lboost_program_options -lpthread

# UHD to build against. Default: UHD 4.9 in /opt/uhd-4.9, matching the N310 (the 4.10/4.11
# N3xx FPGA cannot drive front-panel GPIO from the radio). Use the system UHD with
# "make UHD_PREFIX=". Add -B when switching, since make does not track the UHD in use.
# The prefix's headers and library take precedence over the system UHD, and the rpath
# makes the programs load that library at run time without setting LD_LIBRARY_PATH.
UHD_PREFIX ?= /opt/uhd-4.9
ifneq ($(UHD_PREFIX),)
CFLAGS := -I$(UHD_PREFIX)/include $(CFLAGS)
CPPFLAGS := -I$(UHD_PREFIX)/include $(CPPFLAGS)
LDFLAGS := -L$(UHD_PREFIX)/lib -Wl,-rpath,$(UHD_PREFIX)/lib $(LDFLAGS)
endif

C_PROGS =
CPP_PROGS = trxd

# UHD's examples, kept for reference. Sources and binaries are both in examples/.
EXAMPLE_C_PROGS = examples/rx_samples_c examples/tx_samples_c
EXAMPLE_CPP_PROGS = examples/benchmark_rate
EXAMPLES = $(EXAMPLE_C_PROGS) $(EXAMPLE_CPP_PROGS)

.PHONY: all examples clean showinfo

all: showinfo $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)

examples: $(EXAMPLES)

clean:
	@echo "\033[38;5;203mCleaning...\033[0m"
	@echo "\033[38;5;203mRemoving $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)\033[0m"
	@rm -f $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)
	@rm -rf build

showinfo:
	@echo $(EFLAG) "\033[0m\
	KERNEL_VER = \033[38;5;43m$(KERNEL_VER)\033[0m\n\
	KERNEL = \033[38;5;15m$(KERNEL)\033[0m\n\
	VERSION = \033[38;5;46m$(VERSION)\033[0m\n\
	MACHINE = \033[38;5;226m$(MACHINE)\033[0m\n\
	BRANCH = \033[38;5;208m$(BRANCH)\033[0m\n\
	CPUS = \033[38;5;203m$(CPUS)\033[0m\n\
	CFLAGS = \033[38;5;141m$(CFLAGS)\033[0m\n\
	CPPFLAGS = \033[38;5;141m$(CPPFLAGS)\033[0m\n\
	UHD_PREFIX = \033[38;5;141m$(or $(UHD_PREFIX),system)\033[0m\n\
	C_PROGS = \033[38;5;45m$(C_PROGS)\033[0m\n\
	CPP_PROGS = \033[38;5;45m$(CPP_PROGS)\033[0m\n\
	EXAMPLES = \033[38;5;45m$(EXAMPLES)\033[0m\n\
	"

$(C_PROGS): %: src/%.c
	@echo "\033[38;5;45m$@\033[0m"
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# trxd is built from several sources. Each compiles to build/<name>.o; -MMD -MP also
# writes build/<name>.d, which lists the headers the object depends on, so editing a
# header in include/ recompiles the sources that use it.
TRXD_OBJS = $(addprefix build/,trxd.o config.o transceiver.o messenger.o)

trxd: $(TRXD_OBJS)
	@echo "\033[38;5;45m$@\033[0m"
	$(CPP) -o $@ $^ $(LDFLAGS)

build/%.o: src/%.cpp
	@mkdir -p build
	$(CPP) $(CPPFLAGS) -MMD -MP -c -o $@ $<

-include $(TRXD_OBJS:.o=.d)

$(EXAMPLE_C_PROGS): examples/%: examples/%.c
	@echo "\033[38;5;45m$@\033[0m"
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(EXAMPLE_CPP_PROGS): examples/%: examples/%.cpp
	@echo "\033[38;5;45m$@\033[0m"
	$(CPP) $(CPPFLAGS) -o $@ $< $(LDFLAGS)
