# FM-1CeptionBridge — build via FM1ShrubOS tools + JieLi Docker (shrub-jl:1).
# Outputs build/FM-1CeptionBridge_DEV.fwsc (identity FM-1_902).

SHRUB_ROOT   ?= $(abspath ../../FM1ShrubOS)
JL_TOOLCHAIN ?= $(HOME)/.jieli/toolchain
IMAGE        := shrub-jl:1
IDENTITY     ?= FM-1_902
PKG          ?= build/FM-1CeptionBridge_DEV.fwsc
PYTHON       ?= python3
# Official M-VAVE package for --boot-from / --loader-from (never commit; FM-1Ception Cloud library).
FM1C_CLOUD   ?= $(HOME)/Library/Application Support/Xfer Records/FM-1Ception/Firmware/Cloud/FM-1.fwsc
STOCK        ?=
STOCK_PATH   := $(if $(STOCK),$(STOCK),$(FM1C_CLOUD))

DOCKER := docker run --rm --platform linux/amd64 \
	-v $(JL_TOOLCHAIN):/opt/jieli:ro \
	-v $(SHRUB_ROOT):/shrub:ro \
	-v $(CURDIR):/bridge \
	-w /bridge/firmware $(IMAGE)

.PHONY: all image firmware package mupgrade-package clean probe-shrub

# Also build the retail-safe M-UPGRADE package when FM-1Ception's Cloud stock image is present.
all: package
	@if [ -f "$(FM1C_CLOUD)" ]; then $(MAKE) mupgrade-package; fi

image:
	docker build --platform linux/amd64 -t $(IMAGE) $(SHRUB_ROOT)/tools/docker

probe-shrub:
	@test -d "$(SHRUB_ROOT)/firmware/platform" || (echo "Set SHRUB_ROOT to FM1ShrubOS (have: $(SHRUB_ROOT))"; exit 2)

firmware: probe-shrub
	$(DOCKER) make -j8 OUT=/bridge/build/fw SHRUB=/shrub

package: firmware
	@mkdir -p build
	$(PYTHON) $(SHRUB_ROOT)/tools/elf2bin.py build/fw/app.elf build/fw/app.bin
	$(PYTHON) $(SHRUB_ROOT)/tools/elf2bin.py build/fw/loader.elf build/fw/loader.bin --base 0x01C0A800
	$(PYTHON) $(SHRUB_ROOT)/tools/fwpack.py build \
		--app build/fw/app.bin --identity $(IDENTITY) -o $(PKG) --loader build/fw/loader.bin
	@mkdir -p dist && cp "$(PKG)" dist/
	@echo "Package: $(CURDIR)/$(PKG)"

# Stock boot + official loader in the package (for guest/SHRUB step 1). STOCK is private — do not publish.
mupgrade-package: package
	@test -f "$(STOCK_PATH)" || (echo "Set STOCK=path/to/official FM-1.fwsc (default: $(FM1C_CLOUD))"; exit 2)
	$(PYTHON) $(SHRUB_ROOT)/tools/fwpack.py build \
		--app build/fw/app.bin --identity $(IDENTITY) -o build/FM-1CeptionBridge_MUPGRADE.fwsc \
		--loader-from "$(STOCK_PATH)" --boot-from "$(STOCK_PATH)"
	@cp build/FM-1CeptionBridge_MUPGRADE.fwsc dist/
	@echo "M-UPGRADE package (stock $(STOCK_PATH)): $(CURDIR)/build/FM-1CeptionBridge_MUPGRADE.fwsc"

clean:
	rm -rf build