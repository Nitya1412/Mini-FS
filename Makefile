# ──────────────────────────────────────────────
#  Makefile for Mini-UnionFS
#  Requires: gcc, pkg-config, libfuse3-dev
#  Ubuntu:   sudo apt-get install libfuse3-dev pkg-config fuse3
# ──────────────────────────────────────────────

CC       := gcc
TARGET   := mini_unionfs
SRC      := mini_unionfs.c

# pkg-config gives us the right -I and -L flags for whatever FUSE version is installed
FUSE_CFLAGS  := $(shell pkg-config --cflags fuse3 2>/dev/null || pkg-config --cflags fuse)
FUSE_LIBS    := $(shell pkg-config --libs   fuse3 2>/dev/null || pkg-config --libs   fuse)

CFLAGS   := -Wall -Wextra -O2 -g $(FUSE_CFLAGS)
LDFLAGS  := $(FUSE_LIBS)

.PHONY: all clean mount umount test

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# ── Convenience targets ───────────────────────

# Quick test mounts:  make mount LOWER=./lower UPPER=./upper MNT=./mnt
LOWER ?= ./lower
UPPER ?= ./upper
MNT   ?= ./mnt

mount: $(TARGET)
	@mkdir -p $(LOWER) $(UPPER) $(MNT)
	./$(TARGET) $(LOWER) $(UPPER) $(MNT)

umount:
	fusermount3 -u $(MNT) 2>/dev/null || fusermount -u $(MNT) 2>/dev/null || umount $(MNT)

test: $(TARGET)
	bash test_unionfs.sh

clean:
	rm -f $(TARGET)
