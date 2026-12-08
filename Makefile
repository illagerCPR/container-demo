# Compiler and flags. -Wall -Wextra keep the demo honest about warnings.
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
LDFLAGS ?=

# Everything lands in build/ so the repository stays clean.
BUILD   := build
ROOTFS  := rootfs

RUNTIME := $(BUILD)/minictr
INIT    := $(BUILD)/init

# Object files for the runtime, derived from the source list.
RUNTIME_SRC := src/main.c src/container.c src/netns.c src/cgroup.c
RUNTIME_OBJ := $(RUNTIME_SRC:src/%.c=$(BUILD)/%.o)

.PHONY: all clean rootfs demo check

all: $(RUNTIME) $(INIT)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c src/minictr.h | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(RUNTIME): $(RUNTIME_OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# The container init is linked statically: it is PID 1 of a root filesystem
# that contains no shared libraries.
$(INIT): src/init.c | $(BUILD)
	$(CC) $(CFLAGS) -static -o $@ $<

# Copy the freshly built init into the root filesystem image.
rootfs: $(INIT)
	install -m 0755 $(INIT) $(ROOTFS)/init

demo: all rootfs
	./$(RUNTIME) run --rootfs ./$(ROOTFS) --hostname demo -- /init 0

check: all rootfs
	@sh scripts/check.sh ./$(RUNTIME) ./$(ROOTFS)

clean:
	rm -rf $(BUILD)
