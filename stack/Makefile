# PVDX ground stack: CFDP (../cfdp, C) + SPP (../spp) + USLP (../USLP) + PUSP, wired together.
#
#   make            build bin/pvdx_ground, bin/offline_runthrough, bin/test_flight_vectors, bin/sat_sim
#   make test       run the flight-vector test and the offline runthrough (no RF hardware)
#   make run        same as test
#   make radio-test GNU Radio loopback of ../USLP/GNURadioFiles/pvdx_trx.py (no hardware)
#   make cli-test   pvdx_ground's modes against bin/sat_sim, a simulated satellite on the UDP ports
#   make SAN=1      build with AddressSanitizer and UBSan
#   make clean
#
# The real link: start ../USLP/GNURadioFiles/pvdx_trx.py, then run bin/pvdx_ground.

CXX ?= g++
CC ?= gcc

GR := ..
CFDP_DIR := $(GR)/cfdp
SPP_DIR := $(GR)/spp
USLP_DIR := $(GR)/USLP
# The PVDX flight OS, the source of truth, used only by test_flight_vectors. The default fits
# the bse/ checkout layout (gsw/gr-ccsds next to fsw/PVDXosV2). pvdx-comms-test passes its own.
FLIGHT ?= ../../../fsw/PVDXosV2/src

# PVDX limits for the CFDP library (see cfdp/include/cfdp_class2.h). Every CFDP object in a
# program must use the same values, because CFDP_MAX_NAK_GAPS sizes cfdp_nak_pdu_t.
#   16 gaps: flight CFDP_MAX_SEGMENT_REQUESTS, and it keeps a NAK inside one uplink frame
#   20 s: longer than the 10 s satellite turn (UHF_TX_WINDOW_MS) plus the handovers
CFDP_DEFS := -DCFDP_MAX_NAK_GAPS=16 -DCFDP_ACK_TIMEOUT_S=20 -DCFDP_CHECK_TIMEOUT_S=20

SANFLAGS :=
ifeq ($(SAN),1)
SANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer
endif

INCLUDES := -I. -I$(SPP_DIR)/src -I$(CFDP_DIR)/include -I$(USLP_DIR)/src/common/include
CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -pthread $(INCLUDES) $(CFDP_DEFS) $(SANFLAGS) -MMD -MP
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -I$(CFDP_DIR)/include $(CFDP_DEFS) $(SANFLAGS) -MMD -MP
LDFLAGS := -pthread $(SANFLAGS)

CFDP_SRCS := $(wildcard $(CFDP_DIR)/src/*.c)
CFDP_OBJS := $(patsubst $(CFDP_DIR)/src/%.c,build/cfdp/%.o,$(CFDP_SRCS))

STACK_SRCS := spp_link.cpp cfdp_transport.cpp pusp.cpp uplink_file.cpp endpoint.cpp phy.cpp radio_udp.cpp link.cpp
STACK_OBJS := $(patsubst %.cpp,build/%.o,$(STACK_SRCS))

SPP_LIB := $(SPP_DIR)/build/libspp.a
USLP_LIB := $(USLP_DIR)/build/libuslp.a
LIBS := $(USLP_LIB) $(SPP_LIB)

# Flight sources compiled on the host for test_flight_vectors, with stub headers for FreeRTOS
FLIGHT_STUBS := test/flight_stubs
# -MMD -MP: flight objects rebuild when a flight header changes (a stale one parses with the old struct layouts)
FLIGHT_CFLAGS := -std=gnu11 -O0 -g -w -MMD -MP -I$(FLIGHT_STUBS) -I$(FLIGHT)/ccsds -I$(FLIGHT)/tasks/cfdp -I$(FLIGHT) $(SANFLAGS)
FLIGHT_OBJS := build/flight/spp.o build/flight/uslp.o build/flight/uplink_parse.o build/flight/cfdp_pdu_parse.o build/flight/flight_shim.o

BINS := bin/pvdx_ground bin/offline_runthrough bin/test_flight_vectors bin/sat_sim

.PHONY: all test run radio-test cli-test clean libs FORCE

all: $(BINS)

# The library builds decide for themselves whether anything changed
$(USLP_LIB): FORCE
	$(MAKE) -C $(USLP_DIR) lib
$(SPP_LIB): FORCE
	$(MAKE) -C $(SPP_DIR) lib
FORCE:

build/cfdp/%.o: $(CFDP_DIR)/src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

bin/pvdx_ground: build/ground_main.o $(STACK_OBJS) $(CFDP_OBJS) $(LIBS)
	@mkdir -p $(@D)
	$(CXX) $^ $(LDFLAGS) -o $@

bin/sat_sim: build/test/sat_sim.o $(STACK_OBJS) $(CFDP_OBJS) $(LIBS)
	@mkdir -p $(@D)
	$(CXX) $^ $(LDFLAGS) -o $@

bin/offline_runthrough: build/test/offline_runthrough.o $(STACK_OBJS) $(CFDP_OBJS) $(LIBS)
	@mkdir -p $(@D)
	$(CXX) $^ $(LDFLAGS) -o $@

bin/test_flight_vectors: build/test/test_flight_vectors.o $(STACK_OBJS) $(CFDP_OBJS) $(FLIGHT_OBJS) $(LIBS)
	@mkdir -p $(@D)
	$(CXX) $^ $(LDFLAGS) -o $@

build/flight/spp.o: $(FLIGHT)/ccsds/spp.c
	@mkdir -p $(@D)
	$(CC) $(FLIGHT_CFLAGS) -c $< -o $@

build/flight/uslp.o: $(FLIGHT)/ccsds/uslp.c
	@mkdir -p $(@D)
	$(CC) $(FLIGHT_CFLAGS) -c $< -o $@

build/flight/uplink_parse.o: $(FLIGHT)/tasks/cfdp/uplink_parse.c
	@mkdir -p $(@D)
	$(CC) $(FLIGHT_CFLAGS) -c $< -o $@

# The parse functions of the flight cfdp_pdu.c only need cfdp_pdu.h. The rest of that file
# needs the whole CFDP task, so only the parse section is compiled: everything from the
# first function up to cfdp_prepare_pdu_header, copied from the flight file at build time.
build/flight/cfdp_pdu_parse.c: $(FLIGHT)/tasks/cfdp/cfdp_pdu.c
	@mkdir -p $(@D)
	{ printf '#include "cfdp_pdu.h"\n#include <string.h>\n'; \
	  sed -n '/^void cfdp_data_view_clear_data/,/^int cfdp_prepare_pdu_header/p' $< | sed '$$d'; } > $@

build/flight/cfdp_pdu_parse.o: build/flight/cfdp_pdu_parse.c
	$(CC) $(FLIGHT_CFLAGS) -c $< -o $@

# test/flight_shim.c only calls flight code, so it builds with the flight include paths
build/flight/flight_shim.o: test/flight_shim.c
	@mkdir -p $(@D)
	$(CC) $(FLIGHT_CFLAGS) -c $< -o $@

build/test/test_flight_vectors.o: CXXFLAGS += -I$(FLIGHT)/ccsds -I$(FLIGHT)/tasks/cfdp -I$(FLIGHT_STUBS)

test: bin/test_flight_vectors bin/offline_runthrough
	./bin/test_flight_vectors
	./bin/offline_runthrough

run: test

radio-test:
	python3 $(USLP_DIR)/GNURadioFiles/test_pvdx_trx.py

cli-test: bin/pvdx_ground bin/sat_sim
	./test/test_ground_cli.sh

clean:
	rm -rf build bin

-include $(shell find build -name '*.d' 2>/dev/null)
