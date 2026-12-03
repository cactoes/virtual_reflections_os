#==========================================
## @file       Makefile
## @brief      build script for sbin/init
#==========================================

# makefile config
.RECIPEPREFIX = >

# directories & files
PROJECT_PATH        := .
SRC_DIR             := $(PROJECT_PATH)/src
INC_DIR             := $(PROJECT_PATH)/include
ASM_DIR             := $(PROJECT_PATH)/asm
LINKER_SCRIPT       := $(PROJECT_PATH)/linker.ld

ROOT_PATH           := ../..
BUILD_PATH          := $(ROOT_PATH)/build

OBJ_DIR             := $(BUILD_PATH)/objects/user/init
SRC_OBJ_DIR         := $(OBJ_DIR)/src
SHARED_OBJ_DIR      := $(OBJ_DIR)/shared
ASM_OBJ_DIR         := $(OBJ_DIR)/asm

SHARED_DIR          := $(ROOT_PATH)/src/shared

TARGET_NAME         := init
TARGET_PATH         := sbin
TARGET_BIN          := $(BUILD_PATH)/$(TARGET_NAME)
ISO_TARGET          := $(ROOT_PATH)/iso/$(TARGET_PATH)/$(TARGET_NAME)

# toolchain
CC                  := x86_64-elf-gcc
AS                  := nasm
LD                  := x86_64-elf-ld

# build time values
GIT_COMMIT_HASH     ?= $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
CPU_ARCHITECTURE    := 1    # 1 == amd64

# flags
CPPFLAGS            := -I$(INC_DIR) \
                       -I$(SHARED_DIR)/include \
                       -DGIT_COMMIT_HASH=\"$(GIT_COMMIT_HASH)\" \
                       -DCPU_ARCHITECTURE=$(CPU_ARCHITECTURE) \
                       -MMD -MP

CFLAGS              := -std=gnu11 -g -m64 \
                       -ffreestanding -nostdlib \
                       -mgeneral-regs-only -mno-red-zone \
                       -Wunused-result -Werror

ASFLAGS             := -f elf64
LDFLAGS             := -z max-page-size=0x1000 -n -T $(LINKER_SCRIPT)

# sources & objects
src_files           := $(shell find $(SRC_DIR) -name '*.c')
shared_files        := $(shell find $(SHARED_DIR)/src -name '*.c' -not -path '*/vrosapi/*')
asm_files           := $(shell find $(ASM_DIR) -name '*.asm')

src_objs            := $(patsubst $(SRC_DIR)/%.c,        $(SRC_OBJ_DIR)/%.o, $(src_files))
shared_objs         := $(patsubst $(SHARED_DIR)/src/%.c, $(SHARED_OBJ_DIR)/%.o, $(shared_files))
asm_objs            := $(patsubst $(ASM_DIR)/%.asm,      $(ASM_OBJ_DIR)/%.o, $(asm_files))

all_objs            := $(src_objs) $(shared_objs) $(asm_objs)

# verbosity
ifeq ($(V),1)
Q :=
else
Q := @
endif

.PHONY: build clean rebuild

build: $(ISO_TARGET)

$(ISO_TARGET): $(TARGET_BIN)
> @echo "copying $(TARGET_NAME) to $(ISO_TARGET)"
> @mkdir -p $(dir $@)
> $(Q)cp $< $@

$(TARGET_BIN): $(all_objs) $(LINKER_SCRIPT)
> @echo "linking $(TARGET_NAME)"
> @mkdir -p $(dir $@)
> $(Q)$(LD) $(LDFLAGS) -o $@ $(all_objs)

$(SRC_OBJ_DIR)/%.o: $(SRC_DIR)/%.c
> @echo "compiling: $<"
> @mkdir -p $(dir $@)
> $(Q)$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(SHARED_OBJ_DIR)/%.o: $(SHARED_DIR)/src/%.c
> @echo "compiling: $<"
> @mkdir -p $(dir $@)
> $(Q)$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(ASM_OBJ_DIR)/%.o: $(ASM_DIR)/%.asm
> @echo "assembling: $<"
> @mkdir -p $(dir $@)
> $(Q)$(AS) $(ASFLAGS) $< -o $@

clean:
> @echo "cleaning $(TARGET_NAME) build output"
> @rm -rf $(OBJ_DIR)
> @rm -f $(TARGET_BIN) $(ISO_TARGET)

rebuild:
> $(MAKE) clean
> $(MAKE) build

# auto-generated header dependencies (from -MMD -MP)
-include $(src_objs:.o=.d) $(shared_objs:.o=.d)