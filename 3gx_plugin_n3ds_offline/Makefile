.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR 		?= 	$(CURDIR)
include $(DEVKITARM)/3ds_rules

CTRPFLIB := $(TOPDIR)/libctrpf

TARGET		?= 	default
PLGINFO 	:= 	CTRPluginFramework.plgInfo

HOST_BUILD_ID ?= 0x00000001
PAYLOAD_STAMP ?= dev

BUILD		:= 	Build
INCLUDES	:= 	Includes Includes/quirc
SOURCES 	:= 	Sources Sources/quirc

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------
ARCH		:=	-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS		:=	$(ARCH) -Os -mword-relocations \
				-fomit-frame-pointer -ffunction-sections -fno-strict-aliasing

CFLAGS		+=	$(INCLUDE) -D__3DS__ -DOCR_PLUGIN_VARIANT=\"n3ds_offline\"

CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++11

ASFLAGS		:=	$(ARCH)
LDFLAGS		:= -T $(TOPDIR)/3gx.ld $(ARCH) -Os -Wl,--strip-discarded,--strip-debug

LIBS		:= -Wl,--whole-archive -lctrpf -lmbedtls -lmbedx509 -lmbedcrypto -lz -Wl,--no-whole-archive -lctru
LIBDIRS		:= 	$(CTRPFLIB) $(CTRULIB) $(PORTLIBS)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
					$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES			:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES			:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))

export LD 		:= 	$(CXX)
export OFILES	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export HOST_OBJS	:=	main.o host_keep.o
export PAYLOAD_OBJS	:=	$(filter-out $(HOST_OBJS),$(OFILES))
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I $(CURDIR)/$(dir) ) \
					$(foreach dir,$(LIBDIRS),-I $(dir)/include) \
					-I $(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L $(dir)/lib)

.PHONY: $(BUILD) clean all

#---------------------------------------------------------------------------------
all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

#---------------------------------------------------------------------------------
clean:
	@echo clean ... 
	@rm -fr $(BUILD) $(OUTPUT).3gx $(OUTPUT).elf $(CURDIR)/ocr_payload.elf $(CURDIR)/ocr_payload.bin

re: clean all

#---------------------------------------------------------------------------------

else

DEPENDS	:=	$(OFILES:.o=.d)

$(HOST_OBJS): CXXFLAGS += -DHOST_BUILD_ID=$(HOST_BUILD_ID)
$(PAYLOAD_OBJS): CXXFLAGS += -DOCR_PAYLOAD_BUILD -DHOST_BUILD_ID=$(HOST_BUILD_ID) -DOCR_PAYLOAD_STAMP=\"$(PAYLOAD_STAMP)\"

#---------------------------------------------------------------------------------
# main targets
#---------------------------------------------------------------------------------
all_targets: $(OUTPUT).3gx $(TOPDIR)/ocr_payload.bin

$(OUTPUT).3gx : $(OUTPUT).elf

$(OUTPUT).elf : $(HOST_OBJS)
	@echo linking $(notdir $@)
	@$(LD) $(LDFLAGS) $(HOST_OBJS) $(LIBPATHS) $(LIBS) -o $@

$(TOPDIR)/ocr_payload.elf: $(OUTPUT).elf $(PAYLOAD_OBJS) $(TOPDIR)/payload.ld
	@echo linking $(notdir $@)
	@PBASE=0x$$(arm-none-eabi-nm $(OUTPUT).elf | awk '$$3 == "__payload_arena_start" {print $$1}'); \
	PEND=0x$$(arm-none-eabi-nm $(OUTPUT).elf | awk '$$3 == "__payload_arena_end" {print $$1}'); \
	if [ "$$PBASE" = "0x" ] || [ "$$PEND" = "0x" ]; then echo "ERROR: __payload_arena symbols not found"; exit 1; fi; \
	ASIZE=$$(( $$PEND - $$PBASE )); \
	echo "Payload arena base: $$PBASE (size: $$ASIZE bytes)"; \
	if [ $$ASIZE -ne 1572864 ]; then echo "ERROR: Arena size $$ASIZE != 1572864!"; exit 1; fi; \
	$(LD) -T $(TOPDIR)/payload.ld -Wl,--defsym=PAYLOAD_BASE=$$PBASE $(ARCH) -Os -nostartfiles \
		-Wl,--gc-sections,--strip-discarded,--strip-debug \
		-Wl,--just-symbols=$(OUTPUT).elf $(PAYLOAD_OBJS) $(LIBPATHS) -lstdc++ -lm -lc -lgcc -o $@

$(TOPDIR)/ocr_payload.bin: $(TOPDIR)/ocr_payload.elf
	@echo creating $(notdir $@)
	@arm-none-eabi-objcopy -O binary $< $@
	@PSTART=0x$$(arm-none-eabi-nm $< | awk '$$3 == "__payload_load_addr" {print $$1}'); \
	PBSS=0x$$(arm-none-eabi-nm $< | awk '$$3 == "__payload_bss_end" {print $$1}'); \
	TOTAL=$$(( $$PBSS - $$PSTART )); \
	echo "Payload total footprint (image + bss): $$TOTAL bytes (limit 1572864)"; \
	if [ $$TOTAL -gt 1572864 ]; then echo "ERROR: Payload exceeds 1.5 MiB arena!"; exit 1; fi; \
	DUPES=$$(arm-none-eabi-nm --defined-only $< | awk '$$2 != "A" && $$2 != "a" {print $$3}' | grep -E '^(malloc|free|_impure_ptr|SOCU_handle)$$' || true); \
	if [ -n "$$DUPES" ]; then echo "ERROR: Duplicate runtime symbols in payload: $$DUPES"; exit 1; fi

#---------------------------------------------------------------------------------
%.bin.o	:	%.bin
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

#---------------------------------------------------------------------------------
.PRECIOUS: %.elf
%.3gx: %.elf
#---------------------------------------------------------------------------------
	@echo creating $(notdir $@)
	@3gxtool -s $(word 1, $^) $(TOPDIR)/$(PLGINFO) $@

%.o: %.cpp
	@echo $(notdir $<)
	@$(CXX) $(CXXFLAGS) -c $< -o $@

offline_ocr.o: offline_ocr.cpp
	@echo $(notdir $<) "(O3)"
	@$(CXX) $(CXXFLAGS) -O3 -funroll-loops -c $< -o $@

-include $(DEPENDS)

#---------------------------------------------------------------------------------
endif
