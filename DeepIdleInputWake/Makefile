# Makefile — builds DeepIdleInputWake.kext (a Lilu plugin) with plain clang.
# Locally on macOS, from the repository root:
#   git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
#   git clone --depth 1 https://github.com/acidanthera/Lilu
#   make -C DeepIdleInputWake          # Release
#   make -C DeepIdleInputWake DEBUG=1  # Debug
#   make -C DeepIdleInputWake dist     # zip in DeepIdleInputWake/build/
# SPDX-License-Identifier: BSD-3-Clause

KEXT      := DeepIdleInputWake
BUNDLE_ID := com.agostino64.DeepIdleInputWake
VERSION   := 1.0.0
SDK       ?= ../MacKernelSDK
LILU      ?= ../Lilu
BUILD     := build
CONFIG    := $(if $(filter 1,$(DEBUG)),Debug,Release)
OUT       := $(BUILD)/$(CONFIG)/$(KEXT).kext
OBJ       := $(BUILD)/$(CONFIG)/obj

CXX       := xcrun clang++
LD        := xcrun ld
STRIP     := xcrun strip

# The flags WhateverXe's tools/build.py uses for its Lilu plugin: deployment
# target 10.6 keeps the classic kernel C++ ABI (no DriverKit dispatch imports).
CXXFLAGS  := -arch x86_64 -std=c++17 $(if $(filter Debug,$(CONFIG)),-O0 -g -DDEBUG=1,-O2) \
             -fapple-kext -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin \
             -fno-asynchronous-unwind-tables -mno-red-zone -nostdinc -fno-common \
             -mmacosx-version-min=10.6 -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
             -DAPPLE_KEXT_ASSERTIONS=1 -D__APPLE__ -D__MACH__ \
             -DPRODUCT_NAME=$(KEXT) -DMODULE_VERSION=$(VERSION) -DKEXT_BUNDLE_ID=$(BUNDLE_ID) \
             -I$(SDK)/Headers -I$(LILU)/Lilu \
             -Wall -Wno-unused-parameter -Wno-deprecated-declarations -Wno-format

OBJS      := $(OBJ)/$(KEXT).o $(OBJ)/plugin_start.o

.PHONY: all clean dist
all: $(OUT)

$(OBJ)/$(KEXT).o: $(KEXT).cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(OBJ)/plugin_start.o: $(LILU)/Lilu/Library/plugin_start.cpp | $(OBJ)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(OBJ):
	mkdir -p $@

$(OUT): $(OBJS) Info.plist LICENSE-WhateverXe.txt ../LICENSE
	rm -rf $@ && mkdir -p $@/Contents/MacOS $@/Contents/Resources
	$(LD) -arch x86_64 -kext -undefined dynamic_lookup -no_fixup_chains -macos_version_min 10.6 \
	    -o $@/Contents/MacOS/$(KEXT) $(OBJS) $(SDK)/Library/x86_64/libkmod.a
	$(if $(filter Release,$(CONFIG)),$(STRIP) -S $@/Contents/MacOS/$(KEXT))
	sed -e 's/__VERSION__/$(VERSION)/g' -e 's/__BUNDLE_ID__/$(BUNDLE_ID)/g' Info.plist > $@/Contents/Info.plist
	cp LICENSE-WhateverXe.txt $@/Contents/Resources/LICENSE-WhateverXe.txt
	cp ../LICENSE $@/Contents/Resources/LICENSE-S0ixStandby.txt
	@echo "Built $@ ($(VERSION), $(CONFIG))"

dist: all
	cd $(BUILD)/$(CONFIG) && zip -qry ../$(KEXT)-$(VERSION)-$(CONFIG).zip $(KEXT).kext
	@echo "Packed $(BUILD)/$(KEXT)-$(VERSION)-$(CONFIG).zip"

clean:
	rm -rf $(BUILD)
