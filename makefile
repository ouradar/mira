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

# Objects go in $(BUILD).
BUILD = build

# macOS
ifeq ($(KERNEL),Darwin)
BREW_PREFIX := $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
BUILD = build/darwin
LDFLAGS = -luhd -L$(BREW_PREFIX)/lib -lboost_program_options -lpthread
CPPFLAGS += -I$(BREW_PREFIX)/include
endif

# UHD to build against: UHD 4.11, matching the N310's MPM. On macOS, Homebrew's uhd is not
# linked into $(BREW_PREFIX)/include, so point at its keg; on Linux, the system UHD (empty
# prefix). Another UHD: make -B UHD_PREFIX=/path (-B: make does not track which UHD was used).
ifeq ($(KERNEL),Darwin)
UHD_PREFIX ?= $(BREW_PREFIX)/opt/uhd
else
UHD_PREFIX ?=
endif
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

.PHONY: all examples clean showinfo FORCE

# all must stay the first target: a plain "make" builds the first target in the file.
all: showinfo $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)

examples: $(EXAMPLES)

# build/.platform holds the name of the OS that last linked the programs. Every program
# depends on it, and it is rewritten only when that name changes, so the first make after
# switching between macOS and the dev container relinks the programs (a program from the
# other OS can be newer than this OS's objects, and make would keep it otherwise).
PLATFORM = build/.platform

$(PLATFORM): FORCE
	@mkdir -p build
	@if [ "$$(cat $@ 2>/dev/null)" != "$(KERNEL)" ]; then echo "$(KERNEL)" > $@; fi

clean:
	@echo "\033[38;5;203mCleaning...\033[0m"
	@echo "\033[38;5;203mRemoving $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)\033[0m"
	@rm -f $(C_PROGS) $(CPP_PROGS) $(EXAMPLES)
	@rm -f $(BUILD)/*.o $(BUILD)/*.d

showinfo:
	@echo $(EFLAG) "\033[0m\
	KERNEL_VER = \033[38;5;43m$(KERNEL_VER)\033[0m\n\
	KERNEL = \033[38;5;15m$(KERNEL)\033[0m\n\
	VERSION = \033[38;5;46m$(VERSION)\033[0m\n\
	MACHINE = \033[38;5;226m$(MACHINE)\033[0m\n\
	BRANCH = \033[38;5;208m$(BRANCH)\033[0m\n\
	CPUS = \033[38;5;203m$(CPUS)\033[0m\n\
	BUILD = \033[38;5;141m$(BUILD)\033[0m\n\
	CFLAGS = \033[38;5;141m$(CFLAGS)\033[0m\n\
	CPPFLAGS = \033[38;5;141m$(CPPFLAGS)\033[0m\n\
	UHD_PREFIX = \033[38;5;141m$(or $(UHD_PREFIX),system)\033[0m\n\
	C_PROGS = \033[38;5;45m$(C_PROGS)\033[0m\n\
	CPP_PROGS = \033[38;5;45m$(CPP_PROGS)\033[0m\n\
	EXAMPLES = \033[38;5;45m$(EXAMPLES)\033[0m\n\
	"

count:
	@echo "\033[38;5;45mCounting lines of code...\033[0m"
	@count.sh -v --exclude-dir hardware,examples,vscode-mira,util

$(C_PROGS): %: src/%.c $(PLATFORM)
	@echo "\033[38;5;45m$@\033[0m"
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# trxd is built from several sources. Each compiles to build/<name>.o; -MMD -MP also
# writes build/<name>.d, which lists the headers the object depends on, so editing a
# header in include/ recompiles the sources that use it.
TRXD_OBJS = $(addprefix $(BUILD)/,trxd.o config.o transceiver.o trigger.o transmitter.o receiver.o monitor.o messenger.o)

trxd: $(TRXD_OBJS) $(PLATFORM)
	@echo "\033[38;5;45m$@\033[0m"
	$(CPP) -o $@ $(TRXD_OBJS) $(LDFLAGS)

$(BUILD)/%.o: src/%.cpp
	@mkdir -p $(BUILD)
	$(CPP) $(CPPFLAGS) -MMD -MP -c -o $@ $<

-include $(TRXD_OBJS:.o=.d)

$(EXAMPLE_C_PROGS): examples/%: examples/%.c $(PLATFORM)
	@echo "\033[38;5;45m$@\033[0m"
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(EXAMPLE_CPP_PROGS): examples/%: examples/%.cpp $(PLATFORM)
	@echo "\033[38;5;45m$@\033[0m"
	$(CPP) $(CPPFLAGS) -o $@ $< $(LDFLAGS)
