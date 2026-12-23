# Star Ocean: First Departure, recompiled.
#   make pc     -> build/pc/so1       (development build, so1.exe on Windows; needs GCC or Clang)
#   make vita   -> build/vita/so1.vpk (needs VitaSDK)
# For Windows (MSYS2 MINGW64 shell), Linux and macOS (keep to what its make 3.81 knows).
# The generated sources come from: python recomp/recomp.py <BOOT.BIN> gen

# everything that differs between the systems; on Windows uname says MINGW64_NT-..., MSYS_NT-...
WINDOWS := $(findstring _NT,$(shell uname -s))
ifneq ($(WINDOWS),)
EXE := .exe
PC_LIBS := -static -lpthread -lm -lwinmm
PYTHON ?= python
else
PC_LIBS := -lpthread -lm
PYTHON ?= python3
endif

# The version is in the file VERSION, as MAJOR.MINOR.PATCH. The Vita knows only XX.YY, so 1.2.3 becomes 01.23
# there: each part must be a single digit.
VERSION := $(shell tr -d '\r' < VERSION)
APP_VER := $(shell tr -d '\r' < VERSION | sed -n 's/^\([0-9]\)\.\([0-9]\)\.\([0-9]\)$$/0\1.\2\3/p')
ifeq ($(APP_VER),)
$(error VERSION must be MAJOR.MINOR.PATCH with one digit each, not "$(VERSION)")
endif
# the commit, for the log: v1.0.0, or v1.0.0-3-gabc1234-dirty between releases; empty without git
COMMIT := $(shell git describe --tags --always --dirty 2>/dev/null)

GEN := $(sort $(wildcard gen/code_*.c)) gen/table.c
RT  := runtime/main.c runtime/mem.c runtime/cpu_rt.c runtime/vfpu.c runtime/kernel.c \
       runtime/hle.c runtime/io.c runtime/ge.c runtime/gpu.c runtime/media.c runtime/audio.c runtime/savedata.c runtime/hooks.c runtime/portraits.c runtime/ui.c

AT3 := $(sort $(wildcard third_party/at3_standalone/*.cpp)) runtime/at3_bridge.cpp
# the standard is named because Apple's Clang starts from C++98
AT3FLAGS := -std=gnu++17 -O2 -Ithird_party/at3_shim -Ithird_party/at3_standalone

CFLAGS_COMMON := -Iruntime -Igen -Ibuild -std=gnu11 -fwrapv -fno-strict-aliasing -Wno-unused-label -Wno-unused-variable

PC_CC ?= gcc
PC_OBJ := $(patsubst %.c,build/pc/%.o,$(GEN) $(RT) runtime/rb_soft.c runtime/host_pc.c) $(patsubst %.cpp,build/pc/%.o,$(AT3) runtime/host_pc_dir.cpp)
PC_CXX ?= g++
build/pc/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(PC_CXX) $(AT3FLAGS) -c $< -o $@
build/pc/%.o: %.c runtime/cpu.h runtime/runtime.h runtime/gpu.h
	@mkdir -p $(dir $@)
	$(PC_CC) $(CFLAGS_COMMON) -DSO1_TRACE -DSO1_WATCH -O1 -g -c $< -o $@
build/pc/so1$(EXE): $(PC_OBJ)
	$(PC_CXX) $^ -o $@ $(PC_LIBS)
build/pc/runtime/main.o: build/version.h
pc: build/pc/so1$(EXE)

# written only when it changes, so that main.c is compiled again only then
build/version.h: FORCE
	@mkdir -p build
	@line='#define SO1_VERSION "$(VERSION) ($(or $(COMMIT),commit unknown))"'; \
	  [ "$$line" = "$$(cat $@ 2>/dev/null)" ] || echo "$$line" > $@
FORCE:

# the usual places; set VITASDK for another
VITASDK ?= $(firstword $(wildcard /opt/vitasdk /usr/local/vitasdk) /usr/local/vitasdk)
VCC := $(VITASDK)/bin/arm-vita-eabi-gcc
# GPU renderer on Vita; VITA_SOFT=1 builds the software renderer instead
VITA_RB := $(if $(VITA_SOFT),runtime/rb_soft.c,runtime/rb_gxm.c)
BV ?= vita
VITA_OBJ := $(patsubst %.c,build/$(BV)/%.o,$(GEN) $(RT) $(VITA_RB) runtime/host_vita.c) $(patsubst %.cpp,build/$(BV)/%.o,$(AT3))
VCXX := $(VITASDK)/bin/arm-vita-eabi-g++
VCPU := -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
VCFLAGS := $(CFLAGS_COMMON) -O2 $(VCPU)
VCXXFLAGS := $(AT3FLAGS) -include third_party/at3_shim/vita_once.h $(VCPU)
build/$(BV)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(VCXX) $(VCXXFLAGS) $(VFLAGS) -c $< -o $@
build/$(BV)/%.o: %.c runtime/cpu.h runtime/runtime.h runtime/gpu.h
	@mkdir -p $(dir $@)
	$(VCC) $(VCFLAGS) $(VFLAGS) -c $< -o $@
build/$(BV)/runtime/main.o: build/version.h
VITA_LIBS := -lpthread -lm -lSceAudio_stub -lSceCtrl_stub -lScePower_stub -lSceIofilemgr_stub -lSceDisplay_stub \
             -lSceSysmem_stub -lSceGxm_stub -lSceAppUtil_stub -lSceCommonDialog_stub -lSceVideodec_stub -lSceSysmodule_stub
# vita-elf-create crashes when the code segment ends right below the data segment:
# tools/vita_gap.py measures the gap, and a too-narrow one gets a padding object
build/$(BV)/so1.elf: $(VITA_OBJ)
	@$(PYTHON) -c ""
	$(VCXX) -Wl,-q $^ -o $@ $(VITA_LIBS)
	@pad=$$($(PYTHON) tools/vita_gap.py $@); if [ "$$pad" != 0 ]; then \
	  echo "padding code segment by $$pad bytes"; \
	  echo "__attribute__((used)) const char so1_segment_pad[$$pad] = { 1 };" > build/$(BV)/pad.c; \
	  $(VCC) -c build/$(BV)/pad.c -o build/$(BV)/pad.o && \
	  $(VCXX) -Wl,-q $^ build/$(BV)/pad.o -o $@ $(VITA_LIBS); fi
build/$(BV)/so1.velf: build/$(BV)/so1.elf
	$(VITASDK)/bin/vita-elf-create $< $@
FSELF := -c -at 0x0E
build/$(BV)/eboot.bin: build/$(BV)/so1.velf
	$(VITASDK)/bin/vita-make-fself $(FSELF) $< $@
SFO := -s TITLE_ID=SOFD00001 -s APP_VER=$(APP_VER) -d ATTRIBUTE2=12
TITLE := Star Ocean First Departure
build/$(BV)/param.sfo: VERSION
	$(VITASDK)/bin/vita-mksfoex $(SFO) "$(TITLE)" $@
# icon, LiveArea, splash, picture for saves: made from the PSP artwork by tools/make_art.py (version_box.png is in the repository)
ARTF = assets/saveicon.png $(addprefix assets/sce_sys/,icon0.png pic0.png $(addprefix livearea/contents/,bg.png startup.png version_box.png))
ART = $(foreach f,$(ARTF),-a $(f)=$(patsubst assets/%,%,$(f))) -a build/$(BV)/template.xml=$(LAYOUT)
# the LiveArea layout, with the version filled in
LAYOUT := sce_sys/livearea/contents/template.xml
build/$(BV)/template.xml: assets/$(LAYOUT) VERSION
	@mkdir -p $(dir $@)
	sed 's/@VERSION@/$(VERSION)/' $< > $@
# larger portraits: dialogue, Status screen poses, name entry
# which sets go in, with a comma between them: dialogue_2x_sharp (or dialogue_2x, the softer first set)
# menu_2x_sharp, title_2x_sharp and items_2x_sharp; delete data/portraits.bin after changing this
PORTRAITS ?= dialogue_2x_sharp,menu_2x_sharp,title_2x_sharp,items_2x_sharp,title_text_2x
comma := ,
# The pictures are not in the repository. A pack goes into the vpk only when its pictures are
# here (for portraits.bin: those of every set in PORTRAITS); without it the game shows its own.
SETS := $(subst $(comma), ,$(PORTRAITS))
NOSETS := $(strip $(foreach s,$(SETS),$(if $(wildcard portraits/$(s)/*.png portraits/$(s)/*/*.png),,$(s))))
PACKS := $(if $(SETS),$(if $(NOSETS),,data/portraits.bin)) $(if $(wildcard portraits/ui_2x/*_2x.png),data/uiart.bin)
PACKARGS = $(foreach p,$(PACKS),-a $(p)=$(notdir $(p)))
build/$(BV)/so1.vpk: build/$(BV)/eboot.bin build/$(BV)/param.sfo build/$(BV)/template.xml $(ARTF) $(PACKS)
	$(if $(NOSETS),@echo "no portraits.bin in the vpk: no pictures for $(NOSETS)")
	$(if $(filter data/uiart.bin,$(PACKS)),,@echo "no uiart.bin in the vpk: no pictures in portraits/ui_2x")
	$(VITASDK)/bin/vita-pack-vpk -s build/$(BV)/param.sfo -b build/$(BV)/eboot.bin $(ART) $(PACKARGS) $@
data/portraits.bin: tools/make_portraits.py $(patsubst %,portraits/%_sources.csv,$(SETS))
	$(PYTHON) tools/make_portraits.py $@ $(PORTRAITS)
# interface art (Camp icons, frames, buttons) at twice the size
data/uiart.bin: tools/make_ui_art.py $(wildcard portraits/ui_2x/*.png portraits/ui_2x/pictures/*.png)
	$(PYTHON) tools/make_ui_art.py $@
vita: build/vita/so1.vpk

# profiling build for a real Vita: same game, plus a sampler that logs the hottest guest
# functions to ux0:data/so1/save/log.txt every 10 s -> build/vitaprof/so1.vpk
vitaprof:
	$(MAKE) build/vitaprof/so1.vpk BV=vitaprof VFLAGS=-DSO1_PROF

# what builder/package.py needs to know to make the builder app do the same as `make vita`
buildinfo: build/version.h build/vita/template.xml
	@echo 'version=$(VERSION)'
	@echo 'commit=$(COMMIT)'
	@echo 'cflags=$(VCFLAGS)'
	@echo 'cxxflags=$(VCXXFLAGS)'
	@echo 'sources=$(RT) runtime/rb_gxm.c runtime/host_vita.c $(AT3)'
	@echo 'libs=$(VITA_LIBS)'
	@echo 'fself=$(FSELF)'
	@echo 'sfo=$(SFO)'
	@echo 'title=$(TITLE)'
	@echo 'art=$(ARTF)'
	@echo 'layout=$(LAYOUT)'
	@echo 'sets=$(SETS)'

.PHONY: pc vita vitaprof buildinfo FORCE
