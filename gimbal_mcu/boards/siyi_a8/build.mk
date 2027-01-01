# Offline build of the SIYI A8 Mini application. Run through tools/dev.mk.
# The default image has its motors locked. SRC lets the tests build mutated copies.
ARM_PREFIX ?= /opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-
SRC ?= gimbal_mcu
OUT ?= build/siyi_a8
# Directory that holds core/ and hal/. Missing files build the drivers alone.
CORE ?= $(SRC)
DEFINES ?=
HAVE_CORE = $(wildcard $(CORE)/core/controller.h)

# Where the image must end, from its one definition.
IMAGE_END := $(shell sed -n 's/^IMAGE_END = \(0x[0-9A-F]*\)$$/\1/p' gimbal_mcu/tools/a8_loader_protocol.py)
LINK_IMAGE_END ?= $(IMAGE_END)
$(if $(IMAGE_END),,$(error no IMAGE_END in a8_loader_protocol.py))

FLAGS = -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -Os -g \
	-ffunction-sections -fdata-sections -fno-common -ffp-contract=off -fno-math-errno \
	-Wall -Wextra -Werror -Wdouble-promotion -I$(CORE) -Iinclude $(if $(HAVE_CORE),-DGIMBAL_ALGORITHM_PID_VOLTAGE) \
	-ffile-prefix-map=$(CURDIR)=. -DSIYI_A8_IMAGE_END=$(IMAGE_END) $(DEFINES)
CXXFLAGS = $(FLAGS) -std=gnu++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	-fno-tree-loop-distribute-patterns
LINK = -nostartfiles -Wl,--gc-sections -Wl,--fatal-warnings -Wl,--build-id=sha1 -Wl,--defsym=IMAGE_END=$(LINK_IMAGE_END) -T $(SRC)/boards/siyi_a8/siyi_a8.ld

SOURCES = $(wildcard $(SRC)/boards/siyi_a8/*.cpp $(SRC)/drivers/*.cpp)
SOURCES += $(filter-out %/servo_min.cpp,$(wildcard $(CORE)/core/*.cpp $(CORE)/protocols/*.cpp))
C_SOURCES = $(if $(HAVE_CORE),$(CORE)/axis_pid.c)
OBJECTS = $(addprefix $(OUT)/,$(addsuffix .o,$(notdir $(SOURCES) $(C_SOURCES))))
VPATH = $(sort $(dir $(SOURCES) $(C_SOURCES)))

# Rebuild everything when a flag, the compiler or a source directory changes.
STAMP := $(OUT)/flags
SIGNATURE := $(ARM_PREFIX) $(SRC) $(CXXFLAGS) $(LINK) $(SOURCES)
ifneq ($(file <$(STAMP)),$(SIGNATURE))
$(shell mkdir -p $(OUT))
$(file >$(STAMP),$(SIGNATURE))
endif

$(OUT)/app.bin: $(OUT)/app.elf
	$(ARM_PREFIX)objcopy -O binary $< $@
	$(ARM_PREFIX)size $<

$(OBJECTS): $(STAMP) $(firstword $(MAKEFILE_LIST)) gimbal_mcu/tools/a8_loader_protocol.py

$(OUT)/app.elf: $(OBJECTS) $(SRC)/boards/siyi_a8/siyi_a8.ld
	$(ARM_PREFIX)g++ $(CXXFLAGS) $(LINK) -Wl,-Map,$(OUT)/app.map $(OBJECTS) -lm -o $@.link
	python3 -B gimbal_mcu/tools/a8_package.py stamp $@.link $@

# Everything that runs in every tick must fit in it, so that code is built for speed.
FAST = $(addprefix $(OUT)/,$(addsuffix .o,$(notdir $(wildcard $(CORE)/core/*.cpp)) control.cpp commutation.cpp main.cpp sensors.cpp motor.cpp clock.cpp axis_pid.c))
$(FAST): FLAGS += -O3 -mslow-flash-data

# The guard runs before the FPU is on.
$(OUT)/boot_guard.cpp.o: CXXFLAGS += -mgeneral-regs-only

# Unicorn skips instructions after a hooked register access inside an IT block. Without
# conditional register stores the tests run exactly the code that ships.
$(addprefix $(OUT)/,usb.cpp.o main.cpp.o sensors.cpp.o motor.cpp.o clock.cpp.o): CXXFLAGS += -fno-if-conversion -fno-if-conversion2

$(OUT)/%.cpp.o: %.cpp
	@mkdir -p $(OUT)
	$(ARM_PREFIX)g++ $(CXXFLAGS) -MMD -c $< -o $@

$(OUT)/%.c.o: %.c
	@mkdir -p $(OUT)
	$(ARM_PREFIX)gcc $(FLAGS) -std=gnu11 -MMD -c $< -o $@

-include $(wildcard $(OUT)/*.d)
