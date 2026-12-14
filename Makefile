# CAN CC / FD / XL stack for QNX 8.0
#
#   make            build all QNX binaries (needs: source ~/qnx800/qnxsdp-env.sh)
#   make image      build the headless QEMU image (image/build.sh)
#   make run        boot the image in QEMU (headless, console in image/vm/output/qemu.out)
#   make stop       stop QEMU
#   make hosttest   build + run the portable unit tests natively on the host
#   make docker     build the host-tools container (TUI, tshark/termshark, dlt-viewer)
#   make tui        start the TUI in the container (host/canxl-tools tui)

ARCH     ?= x86_64
QCC      ?= qcc -Vgcc_nto$(ARCH)
OUT      := build/$(ARCH)
CFLAGS   := -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Iinclude -D_QNX_SOURCE
LDLIBS   := -lsocket

LIB_SRC  := lib/canxl.c lib/dlt.c
LIB_HDR  := include/canxl/canxl.h include/canxl/dlt.h

# program -> sources
SRC_dev-canxl    := $(wildcard qnx/dev-canxl/*.c)
SRC_can-consumer := $(wildcard qnx/can-consumer/*.c)
SRC_can-send     := $(wildcard qnx/can-send/*.c)
SRC_dlt-lite     := $(wildcard qnx/dlt-lite/*.c)
SRC_cxl-load     := $(wildcard qnx/cxl-load/*.c)

PROGS := dev-canxl can-consumer can-send dlt-lite cxl-load
BINS  := $(addprefix $(OUT)/,$(PROGS))

.PHONY: all clean image run stop hosttest check-env docker tui

all: check-env $(BINS)

check-env:
	@command -v qcc >/dev/null || { echo "qcc not found: run 'source ~/qnx800/qnxsdp-env.sh'"; exit 1; }

$(OUT):
	mkdir -p $@

.SECONDEXPANSION:
$(OUT)/%: $$(SRC_%) $(LIB_SRC) $(LIB_HDR) $$(wildcard qnx/%/*.h) | $(OUT)
	$(QCC) $(CFLAGS) -o $@ $(SRC_$*) $(LIB_SRC) $(LDLIBS)

image: all
	image/build.sh

run:
	image/run.sh

stop:
	image/run.sh --stop

hosttest:
	mkdir -p build/host
	cc -O1 -g -std=gnu11 -Wall -Wextra -Iinclude -o build/host/unit_tests \
	    tests/unit_tests.c lib/canxl.c lib/dlt.c -lpthread
	build/host/unit_tests

docker:
	docker/build.sh

tui:
	host/canxl-tools tui

clean:
	rm -rf build
