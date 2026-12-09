# Compiler and flags. -Wall -Wextra keep the demo honest about warnings.
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
LDFLAGS ?=

# Everything lands in build/ so the repository stays clean.
BUILD   := build
ROOTFS  := rootfs

# A real distribution image, downloaded by `make alpine`.
ALPINE_VERSION ?= 3.25.0
UBUNTU_VERSION ?= 24.04.5

RUNTIME := $(BUILD)/minictr
INIT    := $(BUILD)/init

# Object files for the runtime, derived from the source list.
RUNTIME_SRC := src/main.c src/container.c src/netns.c src/cgroup.c src/image.c
RUNTIME_OBJ := $(RUNTIME_SRC:src/%.c=$(BUILD)/%.o)

.PHONY: all clean rootfs demo check alpine alpine-demo alpine-check \\
	ubuntu ubuntu-demo ubuntu-check image-check release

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
# `minictr pull` downloads and unpacks the image into the cache; `--image`
# then starts it without repeating the work.
ALPINE_REF := alpine:$(ALPINE_VERSION)
UBUNTU_REF := ubuntu:$(UBUNTU_VERSION)

alpine: all
	./$(RUNTIME) pull $(ALPINE_REF)

alpine-demo: all
	./$(RUNTIME) run --image $(ALPINE_REF) --hostname alpine -- /bin/sh -c \
		'cat /etc/alpine-release; id'

alpine-check: all
	@sh scripts/check-image.sh ./$(RUNTIME) $(ALPINE_REF) /etc/alpine-release

ubuntu: all
	./$(RUNTIME) pull $(UBUNTU_REF)

ubuntu-demo: all
	./$(RUNTIME) run --image $(UBUNTU_REF) --hostname ubuntu -- /bin/bash -c \
		'. /etc/os-release; echo $$PRETTY_NAME'

ubuntu-check: all
	@sh scripts/check-image.sh ./$(RUNTIME) $(UBUNTU_REF) /etc/os-release

# Both distributed images, end to end.
image-check: alpine-check ubuntu-check

# Build a distributable tarball with the runtime and its own tiny init image.
release: all rootfs
	@sh scripts/make-release.sh

clean:
	rm -rf $(BUILD)
