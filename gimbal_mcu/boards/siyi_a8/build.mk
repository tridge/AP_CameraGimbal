# Offline build of the SIYI A8 Mini application. Run through tools/dev.mk.
# The default image has its motors locked. SRC lets the tests build mutated copies.
ARM_PREFIX ?= /opt/gcc-arm-none-eabi-10-2020-q4-major/bin/arm-none-eabi-
SRC ?= gimbal_mcu
OUT ?= build/siyi_a8
# Directory that holds core/ and hal/. Missing files build the drivers alone.
CORE ?= $(SRC)
DEFINES ?=
HAVE_CORE = $(wildcard $(CORE)/core/controller.h)

FLAGS = -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -Os -g \
	-ffunction-sections -fdata-sections -fno-common -ffp-contract=off -fno-math-errno \
	-Wall -Wextra -Werror -Wdouble-promotion -I$(CORE) -Iinclude $(if $(HAVE_CORE),-DGIMBAL_ALGORITHM_PID_VOLTAGE) $(DEFINES)
CXXFLAGS = $(FLAGS) -std=gnu++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	-fno-tree-loop-distribute-patterns
LINK = -nostartfiles -Wl,--gc-sections -Wl,--fatal-warnings -Wl,--build-id=sha1 -T $(SRC)/boards/siyi_a8/siyi_a8.ld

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

$(OBJECTS): $(STAMP)

$(OUT)/app.elf: $(OBJECTS) $(SRC)/boards/siyi_a8/siyi_a8.ld
	$(ARM_PREFIX)g++ $(CXXFLAGS) $(LINK) -Wl,-Map,$(OUT)/app.map $(OBJECTS) -lm -o $@.link
	python3 -B gimbal_mcu/tools/a8_package.py stamp $@.link $@

# Control must fit one tick, so its code is built for speed.
FAST = $(addprefix $(OUT)/,$(addsuffix .o,$(notdir $(wildcard $(CORE)/core/*.cpp)) control.cpp commutation.cpp axis_pid.c))
$(FAST): FLAGS += -O2

# The guard runs before the FPU is on.
$(OUT)/boot_guard.cpp.o: CXXFLAGS += -mgeneral-regs-only

# Unicorn skips instructions after a hooked register access inside an IT block. Without
# conditional register stores the tests run exactly the code that ships.
$(OUT)/usb.cpp.o: CXXFLAGS += -fno-if-conversion -fno-if-conversion2

$(OUT)/%.cpp.o: %.cpp
	@mkdir -p $(OUT)
	$(ARM_PREFIX)g++ $(CXXFLAGS) -MMD -c $< -o $@

$(OUT)/%.c.o: %.c
	@mkdir -p $(OUT)
	$(ARM_PREFIX)gcc $(FLAGS) -std=gnu11 -MMD -c $< -o $@

-include $(wildcard $(OUT)/*.d)
