# SmartClassroom QNX Neutrino build
# Build all independent processes and standalone regression/demo executables.

ARTIFACT = SmartClassroom
.DEFAULT_GOAL := all

.PHONY: all sensor-test concurrency-demo lifecycle-test broker client event-client \
        telemetry check-build clean clean-all rebuild

PLATFORM ?= x86_64
BUILD_PROFILE ?= debug
CONFIG_NAME ?= $(PLATFORM)-$(BUILD_PROFILE)
OUTPUT_DIR = build/$(CONFIG_NAME)

TARGET = $(OUTPUT_DIR)/$(ARTIFACT)
BROKER_TARGET = $(OUTPUT_DIR)/ipc_security_broker
CLIENT_TARGET = $(OUTPUT_DIR)/ipc_client_test
EVENT_CLIENT_TARGET = $(OUTPUT_DIR)/ipc_event_client_test
TELEMETRY_TARGET = $(OUTPUT_DIR)/telemetry_genai_client
TEST_TARGET = $(OUTPUT_DIR)/sensor_test
DEMO_TARGET = $(OUTPUT_DIR)/concurrency_demo
LIFECYCLE_TARGET = $(OUTPUT_DIR)/lifecycle_test

CC = qcc -Vgcc_nto$(PLATFORM)
LD = $(CC)

INCLUDES += -Isrc/sensor -Isrc/actuator -Isrc/security -Isrc/telemetry
LIBS += -lsocket

CCFLAGS_release += -O2
CCFLAGS_debug += -g -O0 -fno-builtin
CCFLAGS_coverage += -g -O0 -ftest-coverage -fprofile-arcs
LDFLAGS_coverage += -ftest-coverage -fprofile-arcs
CCFLAGS_profile += -g -O0 -finstrument-functions
LIBS_profile += -lprofilingS
CCFLAGS_all += -Wall -Wextra -std=gnu11 -fmessage-length=0
CCFLAGS_all += $(CCFLAGS_$(BUILD_PROFILE))
LDFLAGS_all += $(LDFLAGS_$(BUILD_PROFILE))
LIBS_all += $(LIBS_$(BUILD_PROFILE))
DEPS = -Wp,-MMD,$(@:%.o=%.d),-MT,$@

rwildcard = $(wildcard $(addprefix $1/*.,$2)) \
            $(foreach d,$(wildcard $1/*),$(call rwildcard,$d,$2))

# Integrated application: sensor + actuator + main integration only.
SRCS := $(filter-out \
    src/test/% \
    src/security/% \
    src/ipc/% \
    src/telemetry/%, \
    $(call rwildcard,src,c))

OBJS := $(addprefix $(OUTPUT_DIR)/,$(addsuffix .o,$(basename $(SRCS))))
TEST_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o \
            $(OUTPUT_DIR)/src/test/sensor_test.o
DEMO_OBJS = $(OUTPUT_DIR)/src/test/concurrency_demo.o
LIFECYCLE_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o \
                 $(OUTPUT_DIR)/src/test/lifecycle_test.o
BROKER_OBJS = $(OUTPUT_DIR)/src/security/ipc_security_broker.o \
              $(OUTPUT_DIR)/src/security/ipc_security.o
CLIENT_OBJS = $(OUTPUT_DIR)/src/security/ipc_client_test.o
EVENT_CLIENT_OBJS = $(OUTPUT_DIR)/src/security/ipc_event_client_test.o
TELEMETRY_OBJS = $(OUTPUT_DIR)/src/telemetry/telemetry_client.o \
                 $(OUTPUT_DIR)/src/telemetry/host_bridge.o \
                 $(OUTPUT_DIR)/src/telemetry/stress_fault.o \
                 $(OUTPUT_DIR)/src/security/ipc_security.o

$(OUTPUT_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) -c $(DEPS) -o $@ $(INCLUDES) $(CCFLAGS_all) $(CCFLAGS) $<

$(TARGET): $(OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(OBJS) $(LIBS_all) $(LIBS)

$(BROKER_TARGET): $(BROKER_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(BROKER_OBJS) $(LIBS_all) $(LIBS)

$(CLIENT_TARGET): $(CLIENT_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(CLIENT_OBJS) $(LIBS_all) $(LIBS)

$(EVENT_CLIENT_TARGET): $(EVENT_CLIENT_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(EVENT_CLIENT_OBJS) $(LIBS_all) $(LIBS)

$(TELEMETRY_TARGET): $(TELEMETRY_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(TELEMETRY_OBJS) $(LIBS_all) $(LIBS)

$(TEST_TARGET): $(TEST_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(TEST_OBJS) $(LIBS_all) $(LIBS)

$(DEMO_TARGET): $(DEMO_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(DEMO_OBJS) $(LIBS_all) $(LIBS)

$(LIFECYCLE_TARGET): $(LIFECYCLE_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(LIFECYCLE_OBJS) $(LIBS_all) $(LIBS)

# `all` produces the complete submission build, including independent processes
# and standalone regression/demo programs.
all: $(TARGET) $(BROKER_TARGET) $(TELEMETRY_TARGET) $(TEST_TARGET) \
     $(DEMO_TARGET) $(LIFECYCLE_TARGET) $(CLIENT_TARGET) $(EVENT_CLIENT_TARGET)

sensor-test: $(TEST_TARGET)
concurrency-demo: $(DEMO_TARGET)
lifecycle-test: $(LIFECYCLE_TARGET)
broker: $(BROKER_TARGET)
client: $(CLIENT_TARGET)
event-client: $(EVENT_CLIENT_TARGET)
telemetry: $(TELEMETRY_TARGET)
check-build: all

clean:
	rm -rf $(OUTPUT_DIR)

clean-all:
	rm -rf build

rebuild: clean all

-include $(OBJS:%.o=%.d)
-include $(TEST_OBJS:%.o=%.d)
-include $(DEMO_OBJS:%.o=%.d)
-include $(LIFECYCLE_OBJS:%.o=%.d)
-include $(BROKER_OBJS:%.o=%.d)
-include $(CLIENT_OBJS:%.o=%.d)
-include $(EVENT_CLIENT_OBJS:%.o=%.d)
-include $(TELEMETRY_OBJS:%.o=%.d)
