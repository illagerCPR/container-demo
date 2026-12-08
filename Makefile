# Compiler and flags. -Wall -Wextra keep the demo honest about warnings.
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
LDFLAGS ?=

# Everything lands in build/ so the repository stays clean.
BUILD   := build
ROOTFS  := rootfs

# A real distribution image, downloaded by `make alpine`.
ALPINE  := alpine
ALPINE_VERSION ?= 3.25.0

RUNTIME := $(BUILD)/minictr
INIT    := $(BUILD)/init

# Object files for the runtime, derived from the source list.
RUNTIME_SRC := src/main.c src/container.c src/netns.c src/cgroup.c
RUNTIME_OBJ := $(RUNTIME_SRC:src/%.c=$(BUILD)/%.o)

.PHONY: all clean rootfs demo check alpine alpine-demo alpine-check release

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

# Download a genuine Alpine Linux filesystem and run a real distro inside the
# container. `sudo` is used for the run because a full image is far more useful
# with real capabilities (setuid binaries, device nodes, correct file owners).
alpine: all
	./scripts/fetch-alpine.sh $(ALPINE_VERSION)

alpine-demo: alpine
	./$(RUNTIME) run --rootfs ./$(ALPINE) --hostname alpine -- /bin/sh -c \
		'cat /etc/alpine-release; echo "PID $$PPID"; id'

alpine-check: alpine
	@sh scripts/check-alpine.sh ./$(RUNTIME) ./$(ALPINE)

# Build a distributable tarball with the runtime and its own tiny init image.
release: all rootfs
	@sh scripts/make-release.sh

clean:
	rm -rf $(BUILD)
