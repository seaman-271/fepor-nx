# SPDX-License-Identifier: GPL-2.0-or-later
# FEPoR-Switch bring-up build.
#
# Targets:
#   make            fepor-nx.nro           Switch shell (SD layout, logs, deko3d test pattern)
#   make aot        fepor-nx-aotprobe.nro   shell plus the Clang AOT probe (generated-code ABI check)
#   make test-host  build and run the AOT probe on this PC with host Clang
#   make gen-check  compile the generated game units (out/generated) for AArch64 (no link)
#   make game       fepor-nx-game.nro    the game: runtime + generated units + deko3d renderer
#   make clean
#
# Environment:
#   DEVKITPRO       devkitPro root (default /opt/devkitpro)
#   CLANG_BIN       Clang executable for AOT objects (default clang-18)
#   SWITCH_CLANG    wrapper script (default ../tools/switch-clang)
#   HOST_CLANG      host C++ compiler for test-host (default clang++)

DEVKITPRO ?= /opt/devkitpro
DEVKITA64 := $(DEVKITPRO)/devkitA64
TOOLS     := $(DEVKITPRO)/tools/bin

TARGET    := fepor-nx
BUILD     := build

ARCH    := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -ftls-model=local-exec
COMMON  := -g -O2 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -fdata-sections -MMD -MP \
           -D__SWITCH__ -isystem $(DEVKITPRO)/libnx/include -Iinclude
CXX      := $(DEVKITA64)/bin/aarch64-none-elf-g++
CXXFLAGS := $(COMMON) $(ARCH) -std=c++20 -fexceptions
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH)
LIBS     := -ldeko3d -lnx
LIBDIRS  := -L$(DEVKITPRO)/libnx/lib

SWITCH_CLANG ?= ../tools/switch-clang
CLANG_BIN    ?= clang-18
GEN_DIR      ?= ../out/generated
export CLANG_BIN
export DEVKITPRO

# ---- LTO and PGO (see docs/PORT_METHOD.md) ----
# LTO=1 (default): every Clang object is ThinLTO bitcode; the GNU ld link loads
# the LLVM 18 gold plugin (package llvm-18-linker-tools; set LLVMGOLD if it is
# not at the default path). LTO=0 builds plain objects without the plugin.
# PGO_PROFILE: merged Clang profile (out/pgo/fepor.profdata from
# tools/pgo_train.sh). If the file exists, Clang objects compile with
# -fprofile-use (profiles come from a host run and match the AArch64 objects);
# PGO=0 forces it off.
LTO         ?= 1
PGO_PROFILE ?= ../out/pgo/fepor.profdata
PGO         ?= $(if $(wildcard $(PGO_PROFILE)),1,0)
LLVMGOLD    ?= /usr/lib/llvm-18/lib/LLVMgold.so
ifeq ($(LTO),1)
LTO_FLAGS := -flto=thin
LTO_LINK  := -Wl,-plugin,$(LLVMGOLD) -Wl,-plugin-opt=thinlto -Wl,-plugin-opt=O3 -Wl,-plugin-opt=mcpu=cortex-a57
endif
ifeq ($(PGO),1)
ifeq ($(wildcard $(PGO_PROFILE)),)
$(error PGO=1 but profile $(PGO_PROFILE) is missing; run tools/pgo_train.sh or set PGO=0)
endif
PGO_FLAGS := -fprofile-use=$(PGO_PROFILE) -Wprofile-instr-out-of-date -Wno-profile-instr-missing -Wno-profile-instr-unprofiled
endif
# Profile file as a build dependency: the flag stamps below record its mtime and
# size, so a new profile rebuilds the objects that were compiled with the old one.
PGO_DEP := $(if $(filter 1,$(PGO)),$(PGO_PROFILE))

SHELL_SRC  := source/main.cpp
SHELL_OBJS := $(BUILD)/main.o $(BUILD)/log.o

# Generated game code needs these flags too: -fwrapv and -fno-strict-aliasing
# are the ones the MKDD-NX notes use for recompiled code.
AOT_FLAGS := -O3 -funroll-loops -fomit-frame-pointer -ffp-contract=off -fno-math-errno -fexceptions -ffunction-sections -fdata-sections -MMD -MP \
             -fwrapv -fno-strict-aliasing -Iinclude -Ithird_party/fepor
AOT_SRC   := aot/probe.cpp aot/probe_stubs.cpp third_party/fepor/fp.cpp third_party/fepor/guest_shim.cpp
AOT_OBJS  := $(addprefix $(BUILD)/aot/,$(notdir $(AOT_SRC:.cpp=.o)))
# Generated game units: the probe objects stay plain AOT_FLAGS; the game units
# add LTO/PGO so the profile can inline and lay out the recompiled code.
GEN_FLAGS := $(AOT_FLAGS) $(LTO_FLAGS) $(PGO_FLAGS)

.PHONY: all aot test-host gen-check clean

all: $(TARGET).nro
aot: $(TARGET)-aotprobe.nro

$(BUILD) $(BUILD)/aot:
	mkdir -p $@

$(BUILD)/main.o: $(SHELL_SRC) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/main_aot.o: $(SHELL_SRC) | $(BUILD)
	$(CXX) $(CXXFLAGS) -DFEPOR_AOT_PROBE -c $< -o $@

$(BUILD)/log.o: source/log.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Clang AOT objects: the same language subset as generated game code.
$(BUILD)/aot/%.o: aot/%.cpp | $(BUILD)/aot
	$(SWITCH_CLANG) $(AOT_FLAGS) -c $< -o $@

$(BUILD)/aot/%.o: third_party/fepor/%.cpp | $(BUILD)/aot
	$(SWITCH_CLANG) $(AOT_FLAGS) -c $< -o $@

$(TARGET).elf: $(SHELL_OBJS)
	$(CXX) $(LDFLAGS) -Wl,-Map,$(BUILD)/$(TARGET).map $^ $(LIBDIRS) $(LIBS) -o $@

$(TARGET)-aotprobe.elf: $(BUILD)/main_aot.o $(BUILD)/log.o $(AOT_OBJS)
	$(CXX) $(LDFLAGS) -Wl,-Map,$(BUILD)/$(TARGET)-aotprobe.map $^ $(LIBDIRS) $(LIBS) -o $@

$(TARGET).nacp: | $(BUILD)
	$(TOOLS)/nacptool --create "FEPoR-Switch" "fepor-switch" "0.0.1" $@

$(TARGET)-aotprobe.nacp: | $(BUILD)
	$(TOOLS)/nacptool --create "FEPoR-Switch AOT probe" "fepor-switch" "0.0.1" $@

$(TARGET).nro: $(TARGET).elf $(TARGET).nacp
	$(TOOLS)/elf2nro $< $@ --nacp=$(TARGET).nacp

$(TARGET)-aotprobe.nro: $(TARGET)-aotprobe.elf $(TARGET)-aotprobe.nacp
	$(TOOLS)/elf2nro $< $@ --nacp=$(TARGET)-aotprobe.nacp

# Host-side check of the same probe: proves the semantics without a console.
HOST_CLANG ?= clang++
HOST_SRC := aot/probe.cpp aot/probe_stubs.cpp third_party/fepor/fp.cpp third_party/fepor/guest_shim.cpp aot/host_main.cpp

test-host: | $(BUILD)
	mkdir -p $(BUILD)/host
	$(HOST_CLANG) -std=c++20 -O2 -fexceptions -Wall -Wextra -Wno-unused-parameter \
		-Iinclude -Ithird_party/fepor $(HOST_SRC) -o $(BUILD)/host/aot_probe
	$(BUILD)/host/aot_probe

# Compile every generated game unit for AArch64 with Clang. Linking waits for the
# portable C++ runtime (phase P2), so this target only proves the generated corpus
# is valid Clang C++ for the Switch CPU.
# Usage: make -C switch gen-check [GEN_DIR=../out/generated]
GEN_UNITS := $(wildcard $(GEN_DIR)/unit_*.cpp)
GEN_SRC   := $(GEN_UNITS) $(GEN_DIR)/dispatch.cpp
GEN_OBJ   := $(patsubst $(GEN_DIR)/%.cpp,$(BUILD)/gen/%.o,$(GEN_SRC))
# Records which folder the objects in $(BUILD)/gen came from, so switching
# GEN_DIR rebuilds them instead of reusing stale objects.
GEN_STAMP := $(BUILD)/gen/.gen_dir

ifeq ($(strip $(GEN_UNITS)),)
gen-check:
	@echo "gen-check: no generated units in $(GEN_DIR); run tools/gen_game.sh first" >&2; exit 1
else
gen-check: $(GEN_OBJ)
	@echo "gen-check: $(words $(GEN_SRC)) files compile for AArch64"
endif

.PHONY: FORCE
FORCE:

$(GEN_STAMP): FORCE | $(BUILD)/gen
	@printf '%s\n%s\n' '$(abspath $(GEN_DIR))' '$(GEN_FLAGS)' > $@.tmp
	@if [ -n '$(PGO_DEP)' ]; then stat -c 'profile %Y %s' '$(PGO_DEP)' >> $@.tmp; fi
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(BUILD)/gen/%.o: $(GEN_DIR)/%.cpp $(GEN_STAMP) | $(BUILD)/gen
	$(SWITCH_CLANG) $(GEN_FLAGS) -w -I$(GEN_DIR) -c $< -o $@

$(BUILD)/gen: | $(BUILD)
	mkdir -p $@

# ---- Game build (phase P3): the portable runtime, the generated game units
# and the deko3d renderer in one NRO. The runtime headers use Clang vector
# types (third_party/fepor/ppc.h), so every game object is built with Clang;
# devkitA64 GCC only links. The renderer shaders are compiled by uam at build
# time and embedded as a byte header (uam does not run on the console).
GAME_TARGET := fepor-nx-game
PYTHON      ?= python3
uam         := $(TOOLS)/uam
SHADER_DIR  := render/shaders
SHADER_HEADER := $(BUILD)/shaders_embedded.h
SHADER_SRC  := $(wildcard $(SHADER_DIR)/*.frag) $(wildcard $(SHADER_DIR)/*.vert) \
               $(wildcard $(SHADER_DIR)/*.glsl) ../tools/embed_shaders.py

RUNTIME_MODULES := clock trace machine boot abi sched intr hle hw gx tex tev_glsl di exi card si dsp ax ai
GAME_RT_OBJ     := $(addprefix $(BUILD)/game/rt/,$(addsuffix .o,$(RUNTIME_MODULES)))
GAME_RENDER_OBJ := $(BUILD)/game/render/frame_queue.o $(BUILD)/game/render/render_dk.o \
                   $(BUILD)/game/render/audio_out.o $(BUILD)/game/render/input.o \
                   $(BUILD)/game/render/menu.o $(BUILD)/game/render/saltynx.o
GAME_MAIN_OBJ   := $(BUILD)/game/runtime_main.o
GAME_AOT_OBJ    := $(BUILD)/aot/fp.o $(BUILD)/aot/guest_shim.o
NXTHP_OBJ       := thirdparty/nxthp/out/nxthp.o
# The game build links only the original (4:3) generated code set. Calls go
# directly to the guest functions, with no per-call widescreen wrapper branch.
GAME_OBJS       := $(GAME_MAIN_OBJ) $(GAME_RENDER_OBJ) $(GAME_RT_OBJ) $(GEN_OBJ) $(GAME_AOT_OBJ) $(NXTHP_OBJ)
GAME_FLAGS      := -O3 -fomit-frame-pointer -ffp-contract=off -fno-math-errno -fexceptions -ffunction-sections -fdata-sections -MMD -MP -D__SWITCH__ \
                   -fwrapv -fno-strict-aliasing -isystem $(DEVKITPRO)/libnx/include \
                   -Iinclude -Iruntime/include -Irender -Ithirdparty/nxthp -I$(BUILD)
GAME_CLANG_FLAGS := $(GAME_FLAGS) $(LTO_FLAGS) $(PGO_FLAGS)

.PHONY: game

game: $(GAME_TARGET).nro

$(BUILD)/game $(BUILD)/game/rt $(BUILD)/game/render: | $(BUILD)
	mkdir -p $@

# Records the game object flags (LTO, PGO, profile mtime/size), so switching
# LTO/PGO or writing a new profile rebuilds runtime/render/main objects too.
GAME_FLAGS_STAMP := $(BUILD)/game/.flags
$(GAME_FLAGS_STAMP): FORCE | $(BUILD)/game
	@printf '%s\n' '$(GAME_CLANG_FLAGS)' > $@.tmp
	@if [ -n '$(PGO_DEP)' ]; then stat -c 'profile %Y %s' '$(PGO_DEP)' >> $@.tmp; fi
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(SHADER_HEADER): $(SHADER_SRC) | $(BUILD)
	$(PYTHON) ../tools/embed_shaders.py $(uam) $(SHADER_DIR) $@

$(BUILD)/game/rt/%.o: runtime/src/%.cpp $(GAME_FLAGS_STAMP) | $(BUILD)/game/rt
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(BUILD)/game/render/%.o: render/%.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game/render
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(GAME_MAIN_OBJ): source/runtime_main.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(GAME_TARGET).elf: $(GAME_OBJS)
	$(CXX) $(LDFLAGS) $(LTO_LINK) -Wl,--gc-sections -Wl,-Map,$(BUILD)/$(GAME_TARGET).map $^ $(LIBDIRS) $(LIBS) -o $@

$(GAME_TARGET).nacp: | $(BUILD)
	$(TOOLS)/nacptool --create "FEPoR-Switch game" "fepor-switch" "0.0.1" $@

$(GAME_TARGET).nro: $(GAME_TARGET).elf $(GAME_TARGET).nacp
	$(TOOLS)/elf2nro $< $@ --nacp=$(GAME_TARGET).nacp

clean:
	rm -rf $(BUILD) $(TARGET).nro $(TARGET).elf $(TARGET).nacp $(TARGET).map \
		$(TARGET)-aotprobe.nro $(TARGET)-aotprobe.elf $(TARGET)-aotprobe.nacp $(TARGET)-aotprobe.map \
		$(GAME_TARGET).nro $(GAME_TARGET).elf $(GAME_TARGET).nacp $(GAME_TARGET).map

-include $(wildcard $(BUILD)/*.d) $(wildcard $(BUILD)/aot/*.d) $(wildcard $(BUILD)/gen/*.d) \
	$(wildcard $(BUILD)/game/*.d) $(wildcard $(BUILD)/game/rt/*.d) $(wildcard $(BUILD)/game/render/*.d)
