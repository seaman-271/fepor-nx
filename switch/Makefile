# SPDX-License-Identifier: GPL-2.0-or-later
# FEPoR-Switch
#
#   make -j8        fepor-nx.nro: runtime + generated units + deko3d renderer
#   make clean
#
# Run tools/prepare_game.sh and tools/build_nxthp.sh first (see README).
#
# Settings:
#   DEVKITPRO       devkitPro root (default /opt/devkitpro)
#   CLANG_BIN       Clang for the game code (default clang-18 if installed, else clang)
#   LLVMGOLD        LLVMgold.so of the same LLVM version
#   LTO, PGO        1 or 0 (below)
#   ICON            256x256 JPEG for the HOME Menu (default icon.jpg)

DEVKITPRO ?= /opt/devkitpro
DEVKITA64 := $(DEVKITPRO)/devkitA64
TOOLS     := $(DEVKITPRO)/tools/bin

BUILD     := build

ARCH    := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -ftls-model=local-exec
CXX      := $(DEVKITA64)/bin/aarch64-none-elf-g++
LDFLAGS  := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH)
LIBS     := -ldeko3d -lnx
# newlib keeps its position-independent libraries here. devkitA64's GCC looked there
# by itself up to 16.1; without them the link fails with "dynamic relocations".
PIC_LIBDIR := $(DEVKITPRO)/devkitA64/aarch64-none-elf/lib/pic
LIBDIRS  := -L$(DEVKITPRO)/libnx/lib -L$(PIC_LIBDIR)

SWITCH_CLANG ?= ../tools/switch-clang
CLANG_BIN    ?= $(if $(shell command -v clang-18),clang-18,clang)
GEN_DIR      := ../out/generated
PYTHON       ?= python3
export CLANG_BIN
export DEVKITPRO

# ---- LTO and PGO (profile-guided build, see README) ----
# LTO=1 (default): every Clang object is ThinLTO bitcode; the GNU ld link loads
# the LLVM gold plugin (package llvm-18-linker-tools, or llvm; set LLVMGOLD if it is
# not at a default path). LTO=0 builds plain objects without the plugin.
# PGO_PROFILE: which functions and branches run how often, recorded on a PC. Clang
# objects compile with it (-fprofile-use; it matches the AArch64 objects too).
# fepor.profdata comes with the source; one of your own from tools/pgo_train.sh
# (out/pgo/fepor.profdata) goes first. PGO=0 builds without.
LTO         ?= 1
PGO_PROFILE ?= $(firstword $(wildcard ../out/pgo/fepor.profdata) fepor.profdata)
PGO         ?= $(if $(wildcard $(PGO_PROFILE)),1,0)
LLVMGOLD    ?= $(firstword $(wildcard /usr/lib/llvm-18/lib/LLVMgold.so /usr/lib/LLVMgold.so))
ifeq ($(LTO),1)
LTO_FLAGS := -flto=thin
LTO_LINK  := -Wl,-plugin,$(LLVMGOLD) -Wl,-plugin-opt=thinlto -Wl,-plugin-opt=O3 -Wl,-plugin-opt=mcpu=cortex-a57
endif
ifeq ($(PGO),1)
ifeq ($(wildcard $(PGO_PROFILE)),)
$(error PGO=1 but profile $(PGO_PROFILE) is missing; run tools/pgo_train.sh or set PGO=0)
endif
# A few functions of the port itself look different to each Clang version. They are compiled
# without the profile then, and -Wno-backend-plugin leaves out the warning about it.
PGO_FLAGS := -fprofile-use=$(PGO_PROFILE) -Wprofile-instr-out-of-date -Wno-profile-instr-missing -Wno-profile-instr-unprofiled \
             -Wno-backend-plugin \
             -mllvm -static-func-full-module-prefix=false
endif
# Profile file as a build dependency: the flag stamps below record its mtime and
# size, so a new profile rebuilds the objects that were compiled with the old one.
PGO_DEP := $(if $(filter 1,$(PGO)),$(PGO_PROFILE))

# Generated game code needs these flags too: -fwrapv and -fno-strict-aliasing
# are the ones the MKDD-NX notes use for recompiled code.
AOT_FLAGS := -O3 -funroll-loops -fomit-frame-pointer -ffp-contract=off -fno-math-errno -fexceptions -ffunction-sections -fdata-sections -MMD -MP \
             -fwrapv -fno-strict-aliasing -Iinclude -Ithird_party/fepor
# Generated game units: third_party/ stays plain AOT_FLAGS; the game units
# add LTO/PGO so the profile can inline and lay out the recompiled code.
GEN_FLAGS := $(AOT_FLAGS) $(LTO_FLAGS) $(PGO_FLAGS)

.PHONY: all clean

all: game

$(BUILD) $(BUILD)/aot:
	mkdir -p $@

# Clang AOT objects: the same language subset as generated game code.
$(BUILD)/aot/%.o: third_party/fepor/%.cpp | $(BUILD)/aot
	$(SWITCH_CLANG) $(AOT_FLAGS) -c $< -o $@

GEN_UNITS := $(wildcard $(GEN_DIR)/unit_*.cpp)
GEN_SRC   := $(GEN_UNITS) $(GEN_DIR)/dispatch.cpp
GEN_OBJ   := $(patsubst $(GEN_DIR)/%.cpp,$(BUILD)/gen/%.o,$(GEN_SRC))
# Records which folder the objects in $(BUILD)/gen came from, so switching
# GEN_DIR rebuilds them instead of reusing stale objects.
GEN_STAMP := $(BUILD)/gen/.gen_dir

ifeq ($(strip $(GEN_UNITS)),)
ifneq ($(MAKECMDGOALS),clean)
$(error no generated units in $(GEN_DIR); run tools/prepare_game.sh first)
endif
endif

.PHONY: FORCE
FORCE:

$(GEN_STAMP): FORCE | $(BUILD)/gen
	@printf '%s\n%s\n' '$(abspath $(GEN_DIR))' '$(GEN_FLAGS)' > $@.tmp
	@if [ -n '$(PGO_DEP)' ]; then stat -c 'profile %Y %s' '$(PGO_DEP)' >> $@.tmp; fi
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

# The recompiler saves and reloads every register around every call. trim_calls.py
# leaves out the copies nobody reads and writes the result to $(TRIM_DIR); it only
# touches files whose text changed.
TRIM_DIR   := $(BUILD)/trim
TRIM_STAMP := $(TRIM_DIR)/.done
TRIM_UNITS := $(patsubst $(GEN_DIR)/%,$(TRIM_DIR)/%,$(GEN_UNITS))
$(TRIM_STAMP): $(GEN_UNITS) ../tools/trim_calls.py $(GEN_STAMP) | $(BUILD)
	$(PYTHON) ../tools/trim_calls.py $(GEN_DIR) $(TRIM_DIR)
	@touch $@
$(TRIM_UNITS): $(TRIM_STAMP) ;

$(BUILD)/gen/dispatch.o: $(GEN_DIR)/dispatch.cpp $(GEN_STAMP) | $(BUILD)/gen
	$(SWITCH_CLANG) $(GEN_FLAGS) -w -I$(GEN_DIR) -c $< -o $@

$(BUILD)/gen/unit_%.o: $(TRIM_DIR)/unit_%.cpp include/fepor/ppc.h $(GEN_STAMP) | $(BUILD)/gen
	$(SWITCH_CLANG) $(GEN_FLAGS) -w -I$(GEN_DIR) -c $< -o $@

$(BUILD)/gen: | $(BUILD)
	mkdir -p $@

# ---- Game build: the portable runtime, the generated game units
# and the deko3d renderer in one NRO. The runtime headers use Clang vector
# types (third_party/fepor/ppc.h), so every game object is built with Clang;
# devkitA64 GCC only links. The renderer shaders are compiled by uam at build
# time and embedded as a byte header (uam does not run on the console).
GAME_TARGET := fepor-nx
ICON        ?= icon.jpg
uam         := $(TOOLS)/uam
SHADER_DIR  := render/shaders
SHADER_HEADER := $(BUILD)/shaders_embedded.h
SHADER_SRC  := $(wildcard $(SHADER_DIR)/*.frag) $(wildcard $(SHADER_DIR)/*.vert) \
               $(wildcard $(SHADER_DIR)/*.glsl) $(wildcard $(SHADER_DIR)/*.txt) ../tools/embed_shaders.py

RUNTIME_MODULES := native clock trace machine boot disc_copy rvz zstd forecast difficulty enemy_range state state_file interp jpeg abi sched intr hle hw gx tex tev_glsl di exi card si dsp ax ai
GAME_RT_OBJ     := $(addprefix $(BUILD)/game/rt/,$(addsuffix .o,$(RUNTIME_MODULES)))
GAME_RENDER_OBJ := $(addprefix $(BUILD)/game/render/,$(addsuffix .o, \
                   render_dk render_setup render_shaders render_textures texture_pack png_image button_pictures render_draw render_sprites render_present render_effects render_shots smaa_tables \
                   render_stats sprite_layout mesh_info image_pool frame_queue audio_out input menu save_cards state_slots disc_art forecast_panel side_border render_base in_between glow_run alpha_area saltynx))
GAME_MAIN_OBJ   := $(BUILD)/game/runtime_main.o
GAME_AOT_OBJ    := $(BUILD)/aot/fp.o
NXTHP_OBJ       := thirdparty/nxthp/out/nxthp.o
GAME_OBJS       := $(GAME_MAIN_OBJ) $(GAME_RENDER_OBJ) $(GAME_RT_OBJ) $(GEN_OBJ) $(GAME_AOT_OBJ) $(NXTHP_OBJ)

$(NXTHP_OBJ):
	DEVKITPRO=$(DEVKITPRO) ../tools/build_nxthp.sh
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

# Track package replacements even when an archive has an older package timestamp.
UAM_STAMP := $(BUILD)/.uam-version
DEKO_STAMP := $(BUILD)/.deko-version
$(UAM_STAMP): TOOL_PATH := $(uam)
$(DEKO_STAMP): TOOL_PATH := $(DEVKITPRO)/libnx/lib/libdeko3d.a
$(UAM_STAMP) $(DEKO_STAMP): FORCE | $(BUILD)
	@stat -L -c '%n %s %y %z' '$(TOOL_PATH)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(SHADER_HEADER): $(SHADER_SRC) $(UAM_STAMP) | $(BUILD)
	$(PYTHON) ../tools/embed_shaders.py $(uam) $(SHADER_DIR) $@

$(BUILD)/game/rt/%.o: runtime/src/%.cpp $(GAME_FLAGS_STAMP) | $(BUILD)/game/rt
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(BUILD)/game/render/%.o: render/%.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game/render
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(GAME_MAIN_OBJ): source/runtime_main.cpp $(SHADER_HEADER) $(GAME_FLAGS_STAMP) | $(BUILD)/game
	$(SWITCH_CLANG) $(GAME_CLANG_FLAGS) -c $< -o $@

$(GAME_TARGET).elf: $(GAME_OBJS) $(DEKO_STAMP)
	$(CXX) $(LDFLAGS) $(LTO_LINK) -Wl,--gc-sections -Wl,-Map,$(BUILD)/$(GAME_TARGET).map $(filter-out $(DEKO_STAMP),$^) $(LIBDIRS) $(LIBS) -o $@

$(GAME_TARGET).nacp: Makefile | $(BUILD)
	$(TOOLS)/nacptool --create "Fire Emblem: Path of Radiance" "FEPoR-Switch" "1.4.0" $@

$(GAME_TARGET).nro: $(GAME_TARGET).elf $(GAME_TARGET).nacp $(ICON) Makefile
	$(TOOLS)/elf2nro $< $@ --nacp=$(GAME_TARGET).nacp --icon=$(ICON)

clean:
	rm -rf $(BUILD) $(GAME_TARGET).nro $(GAME_TARGET).elf $(GAME_TARGET).nacp

-include $(wildcard $(BUILD)/aot/*.d) $(wildcard $(BUILD)/gen/*.d) \
	$(wildcard $(BUILD)/game/*.d) $(wildcard $(BUILD)/game/rt/*.d) $(wildcard $(BUILD)/game/render/*.d)
