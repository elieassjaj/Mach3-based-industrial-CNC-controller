# CNC5AX-ETH motion and network subsystem build.
#
#   make test    host unit tests for the portable motion, safety and net cores
#   make bench   host benchmark of the ring refill cost
#   make arm     cross-compile both subsystems + their STM32F407 ports
#
# The ARM target is a compile check against the real CMSIS, HAL and lwIP
# headers. The flashable image is built by STM32CubeIDE from the project in
# this directory; see README.md for integration.

MOTION_INC := -ICore/Inc -IMotion/Inc
MOTION_SRC := Motion/Src/stepgen_core.c \
              Motion/Src/stepgen.c \
              Motion/Src/motion_segment_queue.c

NET_INC    := -INet/Inc
NET_SRC    := Net/Src/net_link.c \
              Net/Src/cnc_protocol.c \
              Net/Src/cnc_session.c

SAFETY_INC := -ISafety/Inc
SAFETY_SRC := Safety/Src/safety_input.c

IO_INC     := -IIO/Inc
IO_SRC     := IO/Src/io_outputs.c \
              IO/Src/io_spindle.c

WARN := -Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion \
        -Wpointer-arith -Wstrict-prototypes -Wmissing-prototypes \
        -Wundef -Wdouble-promotion

BUILD := build

HOST_CC    := gcc
HOST_INC   := $(MOTION_INC) -IPlatform/Host/Src -ITests
HOST_SRC   := $(MOTION_SRC) \
              Platform/Host/Src/stepgen_port_sim.c \
              Platform/Host/Src/sim_trace.c
# HOST_EXTRA lets a caller override compile-time configuration without
# editing a header (see test-2mhz below).
HOST_EXTRA ?=
HOST_FLAGS := -std=c11 -O2 -g $(WARN) $(HOST_INC) $(HOST_EXTRA)

# The safety core reaches the motion engine through stepgen.h, so anything
# that links it also links the real engine on its simulation port. That is
# the point: a test asserting PE2 must be able to check that the ENGINE
# ended up in EMERGENCY_STOP, not that a mock recorded a call.
SAFETY_HOST_SRC := $(SAFETY_SRC) Platform/Host/Src/safety_port_sim.c

# The output subsystem reaches BOTH the motion engine (for the state its
# interlock keys off) and the safety subsystem (to register the E-STOP
# kill), so anything linking it links those too. That is the point: a test
# asserting PE2 can then check that the relay really dropped.
IO_HOST_SRC := $(IO_SRC) Platform/Host/Src/io_port_sim.c

# Every header the host tests can see. Listed as prerequisites so that editing
# cnc_motion_config.h (tick, ceiling, ring size ...) rebuilds the test
# binaries instead of silently re-running a stale one. The recipes compile
# $(filter-out %.h,$^), so the headers are dependencies only.
HOST_HDRS := $(wildcard Core/Inc/*.h Motion/Inc/*.h Net/Inc/*.h Safety/Inc/*.h \
                        IO/Inc/*.h Platform/Host/Src/*.h Tests/*.h)

.PHONY: all test test-arm test-2mhz test-preempt test-motion test-net test-proto test-safety test-io bench arm clean

all: test bench arm

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/test_stepgen: $(HOST_SRC) Tests/test_stepgen.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) $(filter-out %.h,$^) -o $@

# The E-STOP interrupt can land anywhere; -finstrument-functions gives the
# test a place to fire it at every function entry and exit.
$(BUILD)/test_estop_preempt: $(HOST_SRC) Tests/test_estop_preempt.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) -O0 -finstrument-functions $(filter-out %.h,$^) -o $@

# net_link.c alone - the link observer has no motion dependency, and
# keeping this target narrow means a break there cannot hide behind the
# motion engine failing to link.
$(BUILD)/test_net_link: Net/Src/net_link.c Tests/test_net_link.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) -std=c11 -O2 -g $(WARN) $(NET_INC) -ITests $(filter-out %.h,$^) -o $@

# The protocol suite drives the session against the REAL motion engine on
# its simulation port, so backpressure and abort are exercised against the
# real queue rather than a mock. It links the safety core too, since the
# status packet now carries the input word.
$(BUILD)/test_protocol: $(NET_SRC) $(HOST_SRC) $(SAFETY_HOST_SRC) \
                        $(IO_HOST_SRC) Tests/test_protocol.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) $(NET_INC) $(SAFETY_INC) $(IO_INC) $(filter-out %.h,$^) -o $@

$(BUILD)/test_safety: $(SAFETY_HOST_SRC) $(HOST_SRC) $(IO_HOST_SRC) \
                      Tests/test_safety.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) $(SAFETY_INC) $(IO_INC) $(filter-out %.h,$^) -o $@

$(BUILD)/test_io: $(IO_HOST_SRC) $(SAFETY_HOST_SRC) $(HOST_SRC) \
                  Tests/test_io.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) $(SAFETY_INC) $(IO_INC) $(filter-out %.h,$^) -o $@

test: test-motion test-safety test-io test-net test-proto test-preempt

# The same host suite rebuilt at the original 2 MHz per-axis ceiling (4 MHz
# tick), in its own build directory so it never clobbers or reuses the
# default-configuration binaries. Every rate/duration in the tests is
# expressed relative to the configured ceiling, so this must pass too: it is
# the guard against the 1 MHz ceiling tests passing only because of what the
# ceiling happens to be. (Not part of `make test`: the shipped configuration
# is the 1 MHz one.)
test-2mhz:
	$(MAKE) BUILD=build_2mhz HOST_EXTRA=-DMOTION_STEP_RATE_MAX_HZ=2000000u test

test-preempt: $(BUILD)/test_estop_preempt
	@./$(BUILD)/test_estop_preempt

test-motion: $(BUILD)/test_stepgen
	@./$(BUILD)/test_stepgen

test-safety: $(BUILD)/test_safety
	@./$(BUILD)/test_safety

test-io: $(BUILD)/test_io
	@./$(BUILD)/test_io

test-net: $(BUILD)/test_net_link
	@./$(BUILD)/test_net_link

test-proto: $(BUILD)/test_protocol
	@./$(BUILD)/test_protocol

$(BUILD)/bench_fill: $(HOST_SRC) Tests/bench_fill.c $(HOST_HDRS) | $(BUILD)
	$(HOST_CC) $(HOST_FLAGS) $(filter-out %.h,$^) -o $@

bench: $(BUILD)/bench_fill
	@./$(BUILD)/bench_fill

# ----------------------------------------------------------------- arm ----
ARM_CC    := arm-none-eabi-gcc
# The CubeIDE project's own CMSIS copy; tools/fetch_cmsis.sh provides a
# standalone one for CI or a bare checkout.
CMSIS_DIR ?= Drivers/CMSIS
ARM_INC   := $(MOTION_INC) $(NET_INC) $(SAFETY_INC) $(IO_INC) -IPlatform/STM32F407/Inc \
             -I$(CMSIS_DIR)/Device/ST/STM32F4xx/Include \
             -I$(CMSIS_DIR)/Include
# The network port also needs the HAL, the PHY driver and lwIP, since it
# bridges to the generated project rather than replacing it.
ARM_NET_INC := -IDrivers/STM32F4xx_HAL_Driver/Inc \
               -IDrivers/BSP/Components/lan8742 \
               -IMiddlewares/Third_Party/LwIP/src/include \
               -IMiddlewares/Third_Party/LwIP/system \
               -ILWIP/App -ILWIP/Target
ARM_SRC   := $(MOTION_SRC) \
             Platform/STM32F407/Src/stepgen_port_stm32f4.c \
             Platform/STM32F407/Src/stepgen_selftest_stm32f4.c \
             $(NET_SRC) \
             Platform/STM32F407/Src/net_port_stm32f4.c \
             Platform/STM32F407/Src/net_glue_stm32f4.c \
             Platform/STM32F407/Src/net_selftest_stm32f4.c \
             Platform/STM32F407/Src/net_udp_stm32f4.c \
             $(SAFETY_SRC) \
             Platform/STM32F407/Src/safety_port_stm32f4.c \
             Platform/STM32F407/Src/safety_selftest_stm32f4.c \
             $(IO_SRC) \
             Platform/STM32F407/Src/io_port_stm32f4.c \
             Platform/STM32F407/Src/io_selftest_stm32f4.c
ARM_FLAGS := -std=c11 -O2 -g -mcpu=cortex-m4 -mthumb \
             -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
             -ffunction-sections -fdata-sections \
             -DSTM32F407xx $(WARN) $(ARM_INC) \
             -DSTEPGEN_BUFFERS_SECTION='".stepgen_ram"'

arm: | $(BUILD)
	@test -d "$(CMSIS_DIR)/Include" || { \
	  echo "CMSIS headers not found at $(CMSIS_DIR)."; \
	  echo "Run tools/fetch_cmsis.sh, or pass CMSIS_DIR=<path>."; exit 1; }
	@mkdir -p $(BUILD)/arm
	@for f in $(ARM_SRC); do \
	  o=$(BUILD)/arm/$$(echo $$f | tr / _ | sed 's/\.c$$/.o/'); \
	  echo "  CC(arm) $$f"; \
	  $(ARM_CC) $(ARM_FLAGS) $(ARM_NET_INC) -c $$f -o $$o || exit 1; \
	done
	@arm-none-eabi-size -t $(BUILD)/arm/*.o | tail -1

# ------------------------------------------------------------ test-arm ----
# Bit-exact equivalence of emit_run()'s two loops (single-asm-block Cortex-M4
# path vs portable C reference) on a Cortex-M4 model. The REAL stepgen_core.c
# is built twice - as is, and with -DSTEPGEN_NO_ASM with its global symbols
# renamed by `objcopy --redefine-syms` - and Tests/test_emit_arm.c drives
# both through identical segment streams under qemu-arm -cpu cortex-m4
# (semihosting via rdimon for output/exit). Built at -Og (CubeIDE Debug) and
# -Os (CubeIDE Release); the asm loop is level-independent, but the
# surrounding code is not.
#
# Needs arm-none-eabi-gcc/objcopy/nm, the rdimon specs and qemu-arm; if any
# is missing the target says so and SKIPS (exit 0) rather than failing, so
# `make test-arm` is safe in environments without the ARM toolchain. A skip
# is NOT a pass: check for "PASS" in the output.
ARMEQ_DIR   := $(BUILD)/arm_eq
ARMEQ_FLAGS := -std=c11 -g -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 \
               -mfloat-abi=hard -ffunction-sections -fdata-sections \
               $(WARN) $(MOTION_INC) -ITests
ARMEQ_LEVELS := g s

test-arm: | $(BUILD)
	@missing=""; \
	for t in $(ARM_CC) arm-none-eabi-objcopy arm-none-eabi-nm qemu-arm; do \
	  command -v $$t >/dev/null 2>&1 || missing="$$missing $$t"; \
	done; \
	if [ -n "$$missing" ]; then \
	  echo "test-arm: SKIPPED (not a pass) - missing:$$missing"; exit 0; \
	fi; \
	mkdir -p $(ARMEQ_DIR); \
	for lvl in $(ARMEQ_LEVELS); do \
	  d=$(ARMEQ_DIR)/$$lvl; mkdir -p $$d; \
	  $(ARM_CC) $(ARMEQ_FLAGS) -O$$lvl -c Motion/Src/stepgen_core.c -o $$d/core_asm.o || exit 1; \
	  $(ARM_CC) $(ARMEQ_FLAGS) -O$$lvl -DSTEPGEN_NO_ASM -c Motion/Src/stepgen_core.c -o $$d/core_ref.o || exit 1; \
	  arm-none-eabi-nm --defined-only -g $$d/core_ref.o | awk '{print $$3" ref_"$$3}' > $$d/rename.txt; \
	  arm-none-eabi-objcopy --redefine-syms=$$d/rename.txt $$d/core_ref.o || exit 1; \
	  $(ARM_CC) $(ARMEQ_FLAGS) -O$$lvl -c Motion/Src/motion_segment_queue.c -o $$d/msq.o || exit 1; \
	  $(ARM_CC) $(ARMEQ_FLAGS) -O$$lvl -c Tests/test_emit_arm.c -o $$d/test.o || exit 1; \
	  $(ARM_CC) -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
	      --specs=rdimon.specs -Wl,--gc-sections $$d/test.o $$d/core_asm.o $$d/core_ref.o $$d/msq.o \
	      -o $$d/test_emit_arm.elf || { echo "test-arm: SKIPPED (not a pass) - rdimon link failed"; exit 0; }; \
	  arm-none-eabi-objdump -d $$d/core_asm.o | grep -q 'movw.*#63488' \
	    || { echo "test-arm: FAIL - the asm path is not active in core_asm.o"; exit 1; }; \
	  if arm-none-eabi-objdump -d $$d/core_ref.o | grep -q 'movw.*#63488'; then \
	    echo "test-arm: FAIL - the reference build contains the asm path"; exit 1; fi; \
	  echo "== -O$$lvl"; \
	  out=$$(qemu-arm -cpu cortex-m4 $$d/test_emit_arm.elf) || { echo "$$out"; echo "test-arm: FAIL"; exit 1; }; \
	  echo "$$out"; \
	  echo "$$out" | grep -q '^PASS$$' || { echo "test-arm: FAIL"; exit 1; }; \
	done

clean:
	rm -rf $(BUILD) build_2mhz

# ------------------------------------------------------------ firmware ----
# Whole-image verification build: compiles and links everything, including
# the CubeMX-generated files that only USER CODE blocks separate from ours,
# so a broken edit there fails a command instead of waiting for someone to
# open the IDE.
#
# This is NOT the flashable deliverable. STM32CubeIDE owns that, and its
# build configurations differ (optimisation level, C library, linker flags),
# so the section sizes below will not match the IDE's byte for byte. What
# this target establishes is that the code compiles, links, fits, and places
# its buffers in the regions ADR-012 requires.
FW_INC := -ICore/Inc -IMotion/Inc $(NET_INC) $(SAFETY_INC) $(IO_INC) -IPlatform/STM32F407/Inc \
          -IDrivers/STM32F4xx_HAL_Driver/Inc \
          -IDrivers/STM32F4xx_HAL_Driver/Inc/Legacy \
          -IDrivers/BSP/Components/lan8742 \
          -I$(CMSIS_DIR)/Device/ST/STM32F4xx/Include -I$(CMSIS_DIR)/Include \
          -ILWIP/App -ILWIP/Target \
          -IMiddlewares/Third_Party/LwIP/src/include \
          -IMiddlewares/Third_Party/LwIP/system

FW_DEF := -DSTM32F407xx -DUSE_HAL_DRIVER \
          -DSTEPGEN_BUFFERS_SECTION='".stepgen_ram"'

FW_ARCH := -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
FW_BASE := -std=gnu11 -O2 -g3 $(FW_ARCH) -ffunction-sections -fdata-sections \
           $(FW_DEF) $(FW_INC)

# Project-owned code carries the strict warning set; ST's HAL, CMSIS and
# lwIP do not compile clean under it and are not ours to change.
FW_OURS   := $(FW_BASE) $(WARN)
FW_VENDOR := $(FW_BASE) -Wall

FW_SRC_OURS   := $(MOTION_SRC) $(NET_SRC) \
                 Platform/STM32F407/Src/stepgen_port_stm32f4.c \
                 Platform/STM32F407/Src/stepgen_selftest_stm32f4.c \
                 Platform/STM32F407/Src/net_port_stm32f4.c \
                 Platform/STM32F407/Src/net_glue_stm32f4.c \
                 Platform/STM32F407/Src/net_selftest_stm32f4.c \
                 Platform/STM32F407/Src/net_udp_stm32f4.c \
                 $(SAFETY_SRC) \
                 Platform/STM32F407/Src/safety_port_stm32f4.c \
                 Platform/STM32F407/Src/safety_selftest_stm32f4.c \
                 $(IO_SRC) \
                 Platform/STM32F407/Src/io_port_stm32f4.c \
                 Platform/STM32F407/Src/io_selftest_stm32f4.c

FW_SRC_VENDOR := $(wildcard Core/Src/*.c) \
                 $(wildcard Drivers/STM32F4xx_HAL_Driver/Src/*.c) \
                 Drivers/BSP/Components/lan8742/lan8742.c \
                 LWIP/App/lwip.c LWIP/Target/ethernetif.c \
                 $(wildcard Middlewares/Third_Party/LwIP/src/core/*.c) \
                 $(wildcard Middlewares/Third_Party/LwIP/src/core/ipv4/*.c) \
                 Middlewares/Third_Party/LwIP/src/netif/ethernet.c

FW_LD := -TSTM32F407VETX_FLASH.ld --specs=nosys.specs --specs=nano.specs \
         -Wl,--gc-sections -Wl,-Map=$(BUILD)/fw/CNC5AX-ETH.map

.PHONY: firmware

firmware: | $(BUILD)
	@test -d "$(CMSIS_DIR)/Include" || { \
	  echo "CMSIS headers not found at $(CMSIS_DIR)."; \
	  echo "Run tools/fetch_cmsis.sh, or pass CMSIS_DIR=<path>."; exit 1; }
	@mkdir -p $(BUILD)/fw
	@for f in $(FW_SRC_OURS); do \
	  o=$(BUILD)/fw/$$(echo $$f | tr / _ | sed 's/\.c$$/.o/'); \
	  $(ARM_CC) $(FW_OURS) -c $$f -o $$o || exit 1; \
	done
	@for f in $(FW_SRC_VENDOR); do \
	  o=$(BUILD)/fw/$$(echo $$f | tr / _ | sed 's/\.c$$/.o/'); \
	  $(ARM_CC) $(FW_VENDOR) -c $$f -o $$o || exit 1; \
	done
	@$(ARM_CC) $(FW_BASE) -c Core/Startup/startup_stm32f407vetx.s \
	  -o $(BUILD)/fw/startup.o
	@$(ARM_CC) $(FW_ARCH) $(FW_LD) $(BUILD)/fw/*.o -o $(BUILD)/fw/CNC5AX-ETH.elf
	@arm-none-eabi-size $(BUILD)/fw/CNC5AX-ETH.elf
	@arm-none-eabi-size -A $(BUILD)/fw/CNC5AX-ETH.elf | awk \
	  '/^\.(isr_vector|text|rodata|ARM|init_array|fini_array|data) /{f+=$$2} \
	   END{printf "flash image %d bytes of 524288 (STM32F407VET6, 512 KB) = %.1f%%\n", f, f*100/524288}'
