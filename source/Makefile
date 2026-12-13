TOP_DIR := .
.DEFAULT_GOAL := all
sinclude $(TOP_DIR)/tools/W806/conf.mk

ifndef PDIR # {
GEN_IMAGES =
GEN_BINS = $(FIRMWARE_BASENAME).bin
SUBDIRS = \
    $(TOP_DIR)/src_zw \
    $(TOP_DIR)/app
endif # } PDIR

ifndef PDIR # {
ifeq ($(USE_LIB), 0)
SUBDIRS += \
    $(TOP_DIR)/platform/arch        \
    $(TOP_DIR)/platform/drivers
endif
endif

VOBJ          = $(OBJODIR)/src_zw
BSPOBJ        = $(OBJODIR)/platform/arch/xt804/bsp
BSP_OBJS      = $(BSPOBJ)/startup.o $(BSPOBJ)/system.o $(BSPOBJ)/vectors.o
ZEEWEEII_OBJS = $(VOBJ)/app_boot.o $(VOBJ)/zw_app.o \
                $(VOBJ)/zw_rodata.o $(VOBJ)/zw_symbols.o

APP_SRCS      = $(wildcard $(TOP_DIR)/app/src/*.c)
APP_OBJS      = $(patsubst $(TOP_DIR)/app/src/%.c,$(OBJODIR)/app/src/%.o,$(APP_SRCS))

LD_BIN      = $(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX)-ld
AS_BIN      = $(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX)-as
OBJDUMP_BIN = $(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX)-objdump
NM_BIN      = $(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX)-nm
OBJCOPY_BIN = $(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX)-objcopy

LD_BASE_ARGS = --defsym __text_base_arg=$(BLOB_TEXT_BASE) \
               --defsym __rodata_base_arg=$(BLOB_RODATA_BASE) \
               --defsym __sdk_text_base_arg=$(SDK_TEXT_BASE)

# The stock layout is linked first, the call graph is walked over it, and the
# vendor .text is rewritten without the unreachable functions.  The final link
# then slides the whole flash chain down by the bytes the vendor section lost.
COMPACT_DIR  := $(ODIR)/compact
STOCK_ELF    := $(IMAGEODIR)/$(FIRMWARE_BASENAME)_stock.elf
STOCK_MAP    := $(STOCK_ELF:.elf=.map)
STOCK_BIN    := $(IMAGEODIR)/$(FIRMWARE_BASENAME)_stock.bin
PRUNED_ASM   := $(COMPACT_DIR)/zw_app.pruned.s
PRUNE_META   := $(COMPACT_DIR)/prune.json
PRUNED_OBJ   := $(COMPACT_DIR)/zw_app.o
GC_LOG       := $(COMPACT_DIR)/gc.log

IMAGE_OBJS  = $(BSP_OBJS) $(ZEEWEEII_OBJS) $(APP_OBJS)
IMAGE_LIBS  = --start-group -L$(LIBODIR) -ldrivers -lwmlibc -lwmarch \
                  -L$(TOP_DIR)/lib/W806 -ldsp --end-group
IMAGE_LIB_FILES = $(LIBODIR)/libdrivers.a $(LIBODIR)/libwmlibc.a \
                  $(LIBODIR)/libwmarch.a $(TOP_DIR)/lib/W806/libdsp.a
COMPACT_OBJS = $(filter-out $(VOBJ)/zw_app.o,$(IMAGE_OBJS)) $(PRUNED_OBJ)

$(IMAGE_OBJS) $(IMAGE_LIB_FILES): | .subdirs

.PHONY: FORCE
FORCE:

# Pass 1: the stock layout, and the reference image the call-graph walk reads.
$(STOCK_ELF): $(TOP_DIR)/ld/W806/app_sdk.ld $(IMAGE_OBJS) $(IMAGE_LIB_FILES) | .subdirs
	@mkdir -p $(IMAGEODIR)
	@echo "LINK     $(notdir $@)"
	$(LD_BIN) -T $(TOP_DIR)/ld/W806/app_sdk.ld $(LD_BASE_ARGS) \
	    -Map $(STOCK_MAP) -o $@ \
	    $(IMAGE_OBJS) $(IMAGE_LIBS)

$(STOCK_BIN): $(STOCK_ELF)
	@echo "OBJCOPY  $(notdir $@)"
	$(OBJCOPY_BIN) -O binary $< $@

# Pass 2: drop the vendor functions the linked image cannot reach and repack
# the literal pools the survivors keep reading.
$(PRUNED_ASM) $(PRUNE_META): $(STOCK_ELF) $(TOP_DIR)/src_zw/zw_app.s \
		$(TOP_DIR)/gen/vendor_prune.py | .subdirs
	@mkdir -p $(COMPACT_DIR)
	$(PYTHON) $(TOP_DIR)/gen/vendor_prune.py --elf $(STOCK_ELF) \
	    --asm $(TOP_DIR)/src_zw/zw_app.s --out $(PRUNED_ASM) \
	    --meta $(PRUNE_META) --objdump "$(OBJDUMP_BIN)" \
	    --nm "$(NM_BIN)" --objcopy "$(OBJCOPY_BIN)"

$(PRUNED_OBJ): $(PRUNED_ASM)
	@mkdir -p $(COMPACT_DIR)
	@echo "AS       $(notdir $<)"
	$(AS_BIN) -mcpu=$(cputype) -o $@ $<

# Pass 3: relink against the pruned vendor object, let --gc-sections drop the
# SDK and application functions nothing reaches, and slide the rest of the
# flash chain down by what the vendor section lost.
$(FIRMWARE_ELF): FORCE $(TOP_DIR)/ld/W806/app_sdk.ld $(COMPACT_OBJS) $(IMAGE_LIB_FILES) | .subdirs
	@mkdir -p $(IMAGEODIR) $(COMPACT_DIR)
	@echo "LINK     $(notdir $@)"
	@set -e; \
	sz=`$(OBJDUMP_BIN) -h $(PRUNED_OBJ) | awk '/\.text/{print $$3; exit}'`; \
	delta=$$((0x1E260 - 0x$$sz)); \
	rodata=$$(printf '0x%08X' $$((0x0802E760 - delta))); \
	sdk=$$(printf '0x%08X' $$((0x0807E3D8 - delta))); \
	if ! $(LD_BIN) -T $(TOP_DIR)/ld/W806/app_sdk.ld \
	    --defsym __text_base_arg=$(BLOB_TEXT_BASE) \
	    --defsym __rodata_base_arg=$$rodata \
	    --defsym __sdk_text_base_arg=$$sdk \
	    --gc-sections --print-gc-sections \
	    -Map $(FIRMWARE_ELF_MAP) -o $@ \
	    $(COMPACT_OBJS) $(IMAGE_LIBS) 2> $(GC_LOG); then \
	    cat $(GC_LOG); exit 1; fi

INCLUDES := $(INCLUDES) -I$(PDIR)include
INCLUDES += -I ./

sinclude $(TOP_DIR)/tools/$(CONFIG_ARCH_TYPE)/rules.mk

$(OBINS): FORCE
$(OBINS): | .subdirs

PYTHON ?= python3
FIRMWARE ?=
GENERATED_DIR := $(ODIR)/generated
MODS_DIR := $(TOP_DIR)/mods
FLSTWEAK := $(TOP_DIR)/gen/flstweak.py
FLSTWEAK_OUT := $(FIRMWARE_FLS).tmp
FLSTWEAK_LOG := $(FLSTWEAK_OUT).log
VENDOR_SOURCE_ARGS = $(if $(strip $(FIRMWARE)),--firmware "$(FIRMWARE)",)
VENDOR_OBJDUMP = $(subst ",,$(TOOL_CHAIN_PATH)$(TOOL_CHAIN_PREFIX))-objdump

.PHONY: source
source:
	$(PYTHON) $(TOP_DIR)/gen/generate_vendor_source.py \
	    $(VENDOR_SOURCE_ARGS) \
	    --work-dir "$(GENERATED_DIR)" \
	    --out-dir "$(TOP_DIR)/src_zw" \
	    --objdump "$(VENDOR_OBJDUMP)"

.subdirs: source

STOCK_IMAGE := $(GENERATED_DIR)/image/image1.img

# The stock layout must still be the stock layout, byte for byte.
.PHONY: identity
identity: $(STOCK_BIN)
	@$(PYTHON) $(TOP_DIR)/tools/W806/verify_identity.py \
	    --stock "$(STOCK_IMAGE)" \
	    --built "$(STOCK_BIN)" \
	    --sdk-base "$(SDK_TEXT_BASE)"

# The repacked layout must run the same instructions, relocated.
.PHONY: verify
verify: identity $(OBINS)
	@$(PYTHON) $(TOP_DIR)/gen/verify_compact.py \
	    --stock-elf "$(STOCK_ELF)" \
	    --compact-elf "$(FIRMWARE_ELF)" \
	    --meta "$(PRUNE_META)" \
	    --gc-log "$(GC_LOG)" \
	    --stock-map "$(STOCK_MAP)" \
	    --objdump "$(OBJDUMP_BIN)" \
	    --nm "$(NM_BIN)" \
	    --objcopy "$(OBJCOPY_BIN)"

.PHONY: mods
mods: verify
	@if [ -d "$(MODS_DIR)" ] && find "$(MODS_DIR)" -maxdepth 1 -type f -name '*ref.bin' ! -name '._*' | grep -q .; then \
	    echo "MODS     $(notdir $(FIRMWARE_FLS))"; \
	    if ! $(PYTHON) $(FLSTWEAK) "$(FIRMWARE_FLS)" --replace "$(MODS_DIR)" --output "$(FLSTWEAK_OUT)" > "$(FLSTWEAK_LOG)" 2>&1; then \
	        cat "$(FLSTWEAK_LOG)"; \
	        rm -f "$(FLSTWEAK_LOG)" "$(FLSTWEAK_OUT)"; \
	        exit 1; \
	    fi; \
	    if grep -q '\[Error\]' "$(FLSTWEAK_LOG)"; then \
	        cat "$(FLSTWEAK_LOG)"; \
	        rm -f "$(FLSTWEAK_LOG)" "$(FLSTWEAK_OUT)"; \
	        exit 1; \
	    fi; \
	    rm -f "$(FLSTWEAK_LOG)"; \
	    test -s "$(FLSTWEAK_OUT)" || { rm -f "$(FLSTWEAK_OUT)"; exit 1; }; \
	    mv -f "$(FLSTWEAK_OUT)" "$(FIRMWARE_FLS)"; \
	fi

# Printed from the last step of the default goal, so it stays below every
# check the build runs rather than splitting them.
all: mods
	@echo
	@echo "Build complete: $(FIRMWARE_FLS) (sha256 $$(sha256sum "$(FIRMWARE_FLS)" | cut -d' ' -f1))"
