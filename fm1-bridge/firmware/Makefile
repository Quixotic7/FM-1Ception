# Bridge app + sources from FM1ShrubOS (read-only mount at /shrub in Docker).
SHRUB ?= /shrub
OUT   ?= ../build/fw
JL    := /opt/jieli

VPATH := .:$(SHRUB)/firmware

CC      := $(JL)/pi32v2/bin/clang
CXX     := $(JL)/pi32v2/bin/clang++
LD      := $(JL)/pi32v2/bin/ld
OBJDUMP := $(JL)/common/bin/objdump

ARCH    := -target pi32v2
COMMON  := $(ARCH) -ffunction-sections -fdata-sections -ffreestanding -fno-builtin -Wall -Wextra \
           -Wno-unused-parameter -MMD -MP -I. -Iapp -I../include -I$(SHRUB)/firmware -I$(SHRUB)/firmware/app
CFLAGS  := $(COMMON) -Oz -std=c99 -DCEPTION_BRIDGE=1 -mllvm -pi32v2-large-program=true
ASFLAGS := $(ARCH)
LDFLAGS := -T $(SHRUB)/firmware/link/app.ld --gc-sections -Map=$(OUT)/app.map

SRCS_S := platform/start.S
SRCS_C := platform/boot.c platform/core.c platform/p33.c platform/timer.c platform/fault.c platform/libc.c \
          drivers/lcd.c drivers/controls.c drivers/audio.c drivers/usb.c drivers/midi_in.c drivers/midi_out.c \
          drivers/flash.c update/upd.c app/font.c app/recovery.c app/main.c app/bridge_ui.c app/bridge_screen.c app/remote_fm1.c app/ception.c app/core1_stub.c app/bridge_stubs.c

OBJS := $(SRCS_S:%.S=$(OUT)/%.o) $(SRCS_C:%.c=$(OUT)/%.o)

LOADER_OUT  := $(OUT)/loader
LOADER_C    := loader/main.c loader/usbmidi.c platform/core.c platform/p33.c platform/timer.c platform/fault.c \
               platform/libc.c drivers/lcd.c drivers/controls.c drivers/usb.c drivers/midi_out.c drivers/flash.c \
               app/font.c update/upd.c
LOADER_OBJS := $(LOADER_OUT)/loader/start.o $(LOADER_C:%.c=$(LOADER_OUT)/%.o)
LOADER_CFLAGS := $(ARCH) -ffunction-sections -fdata-sections -ffreestanding -fno-builtin -Wall -Wextra \
                 -Wno-unused-parameter -MMD -MP -I. -Iapp -I../include -I$(SHRUB)/firmware -I$(SHRUB)/firmware/app \
                 -Os -std=c99 -DSHRUB_LOADER

all: $(OUT)/app.elf $(OUT)/loader.elf

$(OUT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT)/app.elf: $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) -o $@
	$(OBJDUMP) -d $@ > $(OUT)/app.lst

$(LOADER_OUT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_OUT)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT)/loader.elf: $(LOADER_OBJS)
	$(LD) -n -T $(SHRUB)/firmware/loader/loader.ld --gc-sections -Map=$(OUT)/loader.map $(LOADER_OBJS) -o $@
	$(OBJDUMP) -d $@ > $(OUT)/loader.lst

clean:
	rm -rf $(OUT)

-include $(OBJS:.o=.d) $(LOADER_OBJS:.o=.d)

.PHONY: all clean