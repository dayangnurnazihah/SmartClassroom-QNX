ARTIFACT = SmartClassroom
.DEFAULT_GOAL := all
.PHONY: all sensor-test concurrency-demo lifecycle-test check-build clean rebuild

#Build architecture/variant string, possible values: x86, armv7le, etc...
PLATFORM ?= x86_64

#Build profile, possible values: release, debug, profile, coverage
BUILD_PROFILE ?= debug

CONFIG_NAME ?= $(PLATFORM)-$(BUILD_PROFILE)
OUTPUT_DIR = build/$(CONFIG_NAME)
TARGET = $(OUTPUT_DIR)/$(ARTIFACT)

#Compiler definitions

CC = qcc -Vgcc_nto$(PLATFORM)
CXX = q++ -Vgcc_nto$(PLATFORM)_cxx
LD = $(CC)

#User defined include/preprocessor flags and libraries

# Point the compiler to your specific module folders
INCLUDES += -Isrc/sensor
INCLUDES += -Isrc/actuator

# QNX provides POSIX threads in libc (linked automatically by qcc).
LIBS += -lsocket

#Compiler flags for build profiles
CCFLAGS_release += -O2
CCFLAGS_debug += -g -O0 -fno-builtin
CCFLAGS_coverage += -g -O0 -ftest-coverage -fprofile-arcs
LDFLAGS_coverage += -ftest-coverage -fprofile-arcs
CCFLAGS_profile += -g -O0 -finstrument-functions
LIBS_profile += -lprofilingS

#Generic compiler flags (which include build type flags)
CCFLAGS_all += -Wall -fmessage-length=0
CCFLAGS_all += $(CCFLAGS_$(BUILD_PROFILE))
#Shared library has to be compiled with -fPIC
#CCFLAGS_all += -fPIC
LDFLAGS_all += $(LDFLAGS_$(BUILD_PROFILE))
LIBS_all += $(LIBS_$(BUILD_PROFILE))
DEPS = -Wp,-MMD,$(@:%.o=%.d),-MT,$@

#Macro to expand files recursively: parameters $1 -  directory, $2 - extension, i.e. cpp
rwildcard = $(wildcard $(addprefix $1/*.,$2)) $(foreach d,$(wildcard $1/*),$(call rwildcard,$d,$2))

#Source list
SRCS = $(filter-out src/test/%,$(call rwildcard, src, c))
TEST_TARGET = $(OUTPUT_DIR)/sensor_test
TEST_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o $(OUTPUT_DIR)/src/test/sensor_test.o
DEMO_TARGET = $(OUTPUT_DIR)/concurrency_demo
DEMO_OBJS = $(OUTPUT_DIR)/src/test/concurrency_demo.o
LIFECYCLE_TARGET = $(OUTPUT_DIR)/lifecycle_test
LIFECYCLE_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o $(OUTPUT_DIR)/src/test/lifecycle_test.o

#Object files list
OBJS = $(addprefix $(OUTPUT_DIR)/,$(addsuffix .o, $(basename $(SRCS))))

#Compiling rule
$(OUTPUT_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) -c $(DEPS) -o $@ $(INCLUDES) $(CCFLAGS_all) $(CCFLAGS) $<

#Linking rule
$(TARGET):$(OBJS)
	$(LD) -o $(TARGET) $(LDFLAGS_all) $(LDFLAGS) $(OBJS) $(LIBS_all) $(LIBS)

#Rules section for default compilation and linking
all: $(TARGET)

# Standalone Member 1 regression test: never link the integration main here.
sensor-test: $(TEST_TARGET)

$(TEST_TARGET): $(TEST_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(TEST_OBJS) $(LIBS_all) $(LIBS)

concurrency-demo: $(DEMO_TARGET)
$(DEMO_TARGET): $(DEMO_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(DEMO_OBJS) $(LIBS_all) $(LIBS)

lifecycle-test: $(LIFECYCLE_TARGET)
$(LIFECYCLE_TARGET): $(LIFECYCLE_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(LIFECYCLE_OBJS) $(LIBS_all) $(LIBS)

# Build-only verification; execution must happen on the QNX virtual target.
check-build: all sensor-test concurrency-demo lifecycle-test

clean:
	rm -fr $(OUTPUT_DIR)

rebuild: clean all

#Inclusion of dependencies (object files to source and includes)
-include $(OBJS:%.o=%.d)
-include $(TEST_OBJS:%.o=%.d)
-include $(DEMO_OBJS:%.o=%.d) $(LIFECYCLE_OBJS:%.o=%.d)
