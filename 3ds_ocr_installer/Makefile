ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment.")
endif

include $(DEVKITARM)/3ds_rules

LIBCTRU     ?= $(DEVKITPRO)/libctru
PORTLIBS    ?= $(DEVKITPRO)/portlibs/3ds

TARGET      := 3ds-ocr-installer
BUILD       := build
SOURCES     := Sources
INCLUDES    := Includes
APP_TITLE   := 3DS OCR Installer
APP_DESCRIPTION := One-touch installer for 3DS Japanese OCR
APP_AUTHOR  := mchurcher92
ICON        := assets/icon.png

ARCH        := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS      := -g -Wall -O2 -mword-relocations -ffunction-sections $(ARCH)
CFLAGS      += -D__3DS__ -I$(CURDIR)/$(INCLUDES) -I$(LIBCTRU)/include -I$(PORTLIBS)/include -I/workspace/3gx_plugin_n3ds_offline/Sources
CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++17
LDFLAGS     := -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS        := -lmbedtls -lmbedx509 -lmbedcrypto -lz -lctru -lm

CFILES      := $(wildcard $(SOURCES)/*.c)
CPPFILES    := $(wildcard $(SOURCES)/*.cpp)
OFILES      := $(patsubst $(SOURCES)/%.c,$(BUILD)/%.o,$(CFILES)) \
               $(patsubst $(SOURCES)/%.cpp,$(BUILD)/%.o,$(CPPFILES))

.PHONY: all clean

all: $(TARGET).3dsx

$(TARGET).3dsx: $(TARGET).elf $(TARGET).smdh
	3dsxtool $< $@ --smdh=$(TARGET).smdh

$(TARGET).smdh: $(ICON)
	smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" $(ICON) $@

$(TARGET).elf: $(OFILES)
	$(CXX) $(LDFLAGS) -L$(LIBCTRU)/lib -L$(PORTLIBS)/lib $^ $(LIBS) -o $@

$(BUILD)/%.o: $(SOURCES)/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: $(SOURCES)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD) $(TARGET).elf $(TARGET).3dsx $(TARGET).smdh $(TARGET).map
