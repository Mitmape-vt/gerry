CC ?= cc
CFLAGS ?= -O2

SOURCES := calendar_driver.c schedule_gen.c sequential_scheduler.c \
           parallel_scheduler.c reservation_calendar.c federation_events.c \
           optimized_scheduler.c gerry_iterative.c gerry_platform.c task_generation.c \
           reference_runtime/iterativeRepair.c reference_runtime/manageSchedule.c \
           reference_runtime/manageCircularBuffer.c
OBJECTS := $(SOURCES:%.c=build/%.o)
DRIVER_OBJECTS := build/gerry_driver.o build/gerry_driver_sequential.o
COMPILE = $(CC) -D_POSIX_C_SOURCE=200809L $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -pthread -MMD -MP

.PHONY: all
all: build/gerry build/gerry_sequential

build/gerry: $(OBJECTS) build/gerry_driver.o
	$(CC) $(LDFLAGS) -pthread $^ $(LDLIBS) -lm -o $@

build/gerry_sequential: $(OBJECTS) build/gerry_driver_sequential.o
	$(CC) $(LDFLAGS) -pthread $^ $(LDLIBS) -lm -o $@

build/gerry_driver_sequential.o: gerry_driver.c
	@mkdir -p $(@D)
	$(COMPILE) -DGERRY_DEFAULT_SEQUENTIAL -c $< -o $@

build/%.o: %.c
	@mkdir -p $(@D)
	$(COMPILE) -c $< -o $@

-include $(OBJECTS:.o=.d) $(DRIVER_OBJECTS:.o=.d)
