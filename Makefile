
ARTIFACT = SmartClassroom
.DEFAULT_GOAL := all

.PHONY: all sensor-test concurrency-demo lifecycle-test telemetry \
        broker client event-client check-build clean rebuild

PLATFORM ?= x86_64
BUILD_PROFILE ?= debug

CONFIG_NAME ?= $(PLATFORM)-$(BUILD_PROFILE)
OUTPUT_DIR = build/$(CONFIG_NAME)

TARGET = $(OUTPUT_DIR)/$(ARTIFACT)
BROKER_TARGET = $(OUTPUT_DIR)/ipc_security_broker
CLIENT_TARGET = $(OUTPUT_DIR)/ipc_client_test
EVENT_CLIENT_TARGET = $(OUTPUT_DIR)/ipc_event_client_test
TELEMETRY_TARGET = $(OUTPUT_DIR)/telemetry_genai_client

CC = qcc -Vgcc_nto$(PLATFORM)
CXX = q++ -Vgcc_nto$(PLATFORM)_cxx
LD = $(CC)

INCLUDES += -Isrc/sensor
INCLUDES += -Isrc/actuator
INCLUDES += -Isrc/ipc
INCLUDES += -Isrc/telemetry

LIBS += -lsocket

CCFLAGS_release += -O2
CCFLAGS_debug += -g -O0 -fno-builtin
CCFLAGS_coverage += -g -O0 -ftest-coverage -fprofile-arcs
LDFLAGS_coverage += -ftest-coverage -fprofile-arcs
CCFLAGS_profile += -g -O0 -finstrument-functions
LIBS_profile += -lprofilingS

CCFLAGS_all += -Wall -fmessage-length=0
CCFLAGS_all += $(CCFLAGS_$(BUILD_PROFILE))
LDFLAGS_all += $(LDFLAGS_$(BUILD_PROFILE))
LIBS_all += $(LIBS_$(BUILD_PROFILE))

DEPS = -Wp,-MMD,$(@:%.o=%.d),-MT,$@

rwildcard = $(wildcard $(addprefix $1/*.,$2)) \
            $(foreach d,$(wildcard $1/*),$(call rwildcard,$d,$2))

# Main application: exclude tests and standalone IPC programs.
SRCS = $(filter-out src/test/% src/ipc/% src/telemetry/%,$(call rwildcard,src,c))
OBJS = $(addprefix $(OUTPUT_DIR)/,$(addsuffix .o,$(basename $(SRCS))))

# Member 1 sensor test
TEST_TARGET = $(OUTPUT_DIR)/sensor_test
TEST_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o \
            $(OUTPUT_DIR)/src/test/sensor_test.o

# Concurrency demo
DEMO_TARGET = $(OUTPUT_DIR)/concurrency_demo
DEMO_OBJS = $(OUTPUT_DIR)/src/test/concurrency_demo.o

# Lifecycle test
LIFECYCLE_TARGET = $(OUTPUT_DIR)/lifecycle_test
LIFECYCLE_OBJS = $(OUTPUT_DIR)/src/sensor/sensor_node.o \
                 $(OUTPUT_DIR)/src/test/lifecycle_test.o

# IPC security broker
BROKER_OBJS = $(OUTPUT_DIR)/src/ipc/ipc_security_broker.o \
              $(OUTPUT_DIR)/src/ipc/ipc_security.o

# IPC client
CLIENT_OBJS = $(OUTPUT_DIR)/src/ipc/ipc_client_test.o

# IPC event client
EVENT_CLIENT_OBJS = $(OUTPUT_DIR)/src/ipc/ipc_event_client_test.o

# Member 4 telemetry / host bridge process
TELEMETRY_OBJS = $(OUTPUT_DIR)/src/telemetry/telemetry_client.o \
                 $(OUTPUT_DIR)/src/telemetry/host_bridge.o \
                 $(OUTPUT_DIR)/src/telemetry/stress_fault.o \
                 $(OUTPUT_DIR)/src/ipc/ipc_security.o

# Compilation rule
$(OUTPUT_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) -c $(DEPS) -o $@ $(INCLUDES) $(CCFLAGS_all) $(CCFLAGS) $<

# Main application
$(TARGET): $(OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(OBJS) $(LIBS_all) $(LIBS)

all: $(TARGET) $(BROKER_TARGET) $(TELEMETRY_TARGET)

# Sensor test
sensor-test: $(TEST_TARGET)

$(TEST_TARGET): $(TEST_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(TEST_OBJS) $(LIBS_all) $(LIBS)

# Concurrency demo
concurrency-demo: $(DEMO_TARGET)

$(DEMO_TARGET): $(DEMO_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(DEMO_OBJS) $(LIBS_all) $(LIBS)

# Lifecycle test
lifecycle-test: $(LIFECYCLE_TARGET)

$(LIFECYCLE_TARGET): $(LIFECYCLE_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(LIFECYCLE_OBJS) $(LIBS_all) $(LIBS)

# IPC broker
broker: $(BROKER_TARGET)

$(BROKER_TARGET): $(BROKER_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(BROKER_OBJS) $(LIBS_all) $(LIBS)

# IPC client
client: $(CLIENT_TARGET)

$(CLIENT_TARGET): $(CLIENT_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(CLIENT_OBJS) $(LIBS_all) $(LIBS)
	
# IPC event client
event-client: $(EVENT_CLIENT_TARGET)

$(EVENT_CLIENT_TARGET): $(EVENT_CLIENT_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(EVENT_CLIENT_OBJS) $(LIBS_all) $(LIBS)

# Telemetry / analytics client
telemetry: $(TELEMETRY_TARGET)

$(TELEMETRY_TARGET): $(TELEMETRY_OBJS)
	$(LD) -o $@ $(LDFLAGS_all) $(LDFLAGS) $(TELEMETRY_OBJS) $(LIBS_all) $(LIBS)

# Build all programs without running them
check-build: all sensor-test concurrency-demo lifecycle-test broker client event-client telemetry

clean:
	rm -rf $(OUTPUT_DIR)

rebuild: clean all

# Dependency files
-include $(OBJS:%.o=%.d)
-include $(TEST_OBJS:%.o=%.d)
-include $(DEMO_OBJS:%.o=%.d)
-include $(LIFECYCLE_OBJS:%.o=%.d)
-include $(BROKER_OBJS:%.o=%.d)
-include $(CLIENT_OBJS:%.o=%.d)
-include $(EVENT_CLIENT_OBJS:%.o=%.d)
-include $(TELEMETRY_OBJS:%.o=%.d)
