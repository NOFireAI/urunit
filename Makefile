# Copyright (c) 2023-2026, Nubificus LTD
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
# 
#     http://www.apache.org/licenses/LICENSE-2.0
# 
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License

# Path variables
#
# Use absolute paths just for sanity
#? BUILD_DIR Directory to place produced binaries (default: ${CWD}/dist)
BUILD_DIR ?= ${CURDIR}/dist
#? PREFIX Directory to install urunit (default: /usr/local/bin)
PREFIX    ?= /usr/local/bin

# Binary variables
URUNIT_BIN_DYNAMIC       := $(BUILD_DIR)/urunit_dynamic
URUNIT_BIN_DYNAMIC_DEBUG := $(BUILD_DIR)/urunit_dynamic_debug
URUNIT_BIN_STATIC        := $(BUILD_DIR)/urunit_static
URUNIT_BIN_STATIC_DEBUG  := $(BUILD_DIR)/urunit_static_debug

# Compiler variables
#? CC the compiler to use (default: gcc)
CC     ?= gcc
CFLAGS := -Werror -Wextra -Wall -pedantic-errors -Wformat
CFLAGS += -std=gnu99 -O2 -fstack-protector --param=ssp-buffer-size=4
CFLAGS += -ffunction-sections -fdata-sections

# Linking FLAGS
LDFLAGS        := -Wl,-Bsymbolic-functions -Wl,-z,relro -Wl,-s -Wl,--gc-sections
STATIC_LDFLAGS := -Wl,--no-export-dynamic -static

# Source files variables
SOURCE_DIR := src

# urunit.c holds main(), which picks the role from argv[0]; the supervisor is
# in main.c.
URUNIT_SRC := ${SOURCE_DIR}/urunit.c ${SOURCE_DIR}/main.c ${SOURCE_DIR}/mode.c \
              ${SOURCE_DIR}/common.c

# Header files
URUNIT_HDR := $(wildcard ${SOURCE_DIR}/*.h)

#? EMBED a static program (for the target architecture) to build into urunit.
#  The early init starts it before the root is mounted, from memory, so the
#  initrd stays one file. See "Embedded program" in README.md.
EMBED ?=
#? EMBED_NAME the embedded program's argv[0] (default: embedded)
EMBED_NAME ?= embedded
#? EMBED_WHEN a path that must exist for the embedded program to start (default: always)
EMBED_WHEN ?=
#? EMBED_READY a flag that takes a readiness fd, e.g. --ready-fd (default: no wait)
EMBED_READY ?=
ifneq ($(EMBED),)
    EMBED_BLOB := $(BUILD_DIR)/embed_blob.o
    URUNIT_OBJ := $(EMBED_BLOB)
    CFLAGS     += -DURUNIT_EMBED_NAME='"$(EMBED_NAME)"' \
                  -DURUNIT_EMBED_WHEN='"$(EMBED_WHEN)"' \
                  -DURUNIT_EMBED_READY='"$(EMBED_READY)"'
else
    URUNIT_OBJ :=
endif

# Unit tests: every source except urunit.c, plus src/tests. Linux only.
TEST_SRC        := $(wildcard ${SOURCE_DIR}/tests/*.c)
TEST_HDR        := $(wildcard ${SOURCE_DIR}/tests/*.h)
URUNIT_BIN_TEST := $(BUILD_DIR)/urunit_tests

# Install dependencies variables
#
# If we have already built either static or dynamic version of urunit
# we do not have to rebuild it, but instead we can install whichever
# version is available. However, the dynamic version
# has always a preference.
INSTALL_DEPS   =  $(shell test -e $(URUNIT_BIN_STATIC) \
                          && echo $(URUNIT_BIN_STATIC) && exit \
                          || test -e $(URUNIT_BIN_DYNAMIC) \
                             && echo $(URUNIT_BIN_DYNAMIC) \
                             || echo $(URUNIT_BIN_STATIC))

# ---------------------------------------------------------------
#  Target OS detection
#
# Priority:
#   1. Explicit TARGET_OS variable    (make TARGET_OS=FreeBSD)
#   2. Compiler's target triple       (gcc -dumpmachine)
#   3. Host OS via uname              (native build fallback)
# ---------------------------------------------------------------
#? TARGET_OS Target OS for cross-compilation (default: auto-detected) 
CC_TARGET := $(shell $(CC) -dumpmachine 2>/dev/null)
ifndef TARGET_OS
    ifneq ($(findstring linux,$(CC_TARGET)),)
        TARGET_OS := Linux
    else
        TARGET_OS := $(shell uname -s)
    endif
endif

# The early init (init.c, sysops.c), the exec agent (agent.c, agentlog.c) and
# its protocol (proto.c) only run on Linux guests.
ifeq ($(TARGET_OS),Linux)
    URUNIT_SRC += ${SOURCE_DIR}/linux.c ${SOURCE_DIR}/init.c \
                  ${SOURCE_DIR}/sysops.c ${SOURCE_DIR}/proto.c \
                  ${SOURCE_DIR}/agent.c ${SOURCE_DIR}/agentlog.c
endif
ifeq ($(TARGET_OS),FreeBSD)
    URUNIT_SRC += ${SOURCE_DIR}/freebsd.c
endif

# Main Building rules
#
# By default we opt to build static binaries targeting the host archiotecture.

## default Build urunit statically for host arch.(default).
.PHONY: default
default: $(URUNIT_BIN_STATIC)

## all Build urunit statically and dynamically for host arch.
.PHONY: all
all: $(URUNIT_BIN_STATIC) $(URUNIT_BIN_DYNAMIC)

# Just an alias for $(BUILD_DIR) for easier invocation
## prepare alias for creating the build directory.
prepare: $(BUILD_DIR)

## static Build urunit statically-linked for host arch.
.PHONY: static
static: $(URUNIT_BIN_STATIC)

## static_debug Build urunit statically-linked for host arch enabling debug logs.
.PHONY: static_debug
static_debug: $(URUNIT_BIN_STATIC_DEBUG)

## dynamic Build urunit dynamically-linked for host arch.
.PHONY: dynamic
dynamic: $(URUNIT_BIN_DYNAMIC)

## dynamic_debug Build urunit dynamically-linked for host arch enabling debug logs.
.PHONY: dynamic_debug
dynamic_debug: $(URUNIT_BIN_DYNAMIC_DEBUG)

## check Build and run the unit tests (Linux only).
.PHONY: check
check: $(URUNIT_BIN_TEST)
	$(URUNIT_BIN_TEST)

#? URUNIT_BIN the urunit test_go drives (default: urunit_static). Build it with
#? musl: a static glibc build fails the user lookups.
URUNIT_BIN ?= $(URUNIT_BIN_STATIC)

## test_go Run the Go packages' tests, the protocol ones against URUNIT_BIN (Linux only).
.PHONY: test_go
test_go: $(URUNIT_BIN)
	cd go && URUNIT_BIN=$(URUNIT_BIN) go test -count=1 ./...

$(BUILD_DIR):
	mkdir -p $@

$(URUNIT_BIN_TEST): $(URUNIT_SRC) $(URUNIT_HDR) $(TEST_SRC) $(TEST_HDR) | prepare
ifneq ($(TARGET_OS),Linux)
	$(error the unit tests run on Linux only)
endif
	$(CC) $(CFLAGS) -I${SOURCE_DIR} $(filter-out ${SOURCE_DIR}/urunit.c,$(URUNIT_SRC)) $(TEST_SRC) -o $@

# The embedded program: the file's bytes in .rodata, between two symbols
# init.c declares weak, so a build without EMBED leaves them null and nothing
# starts. .incbin keeps the bytes as they are; --noexecstack says what the
# assembler cannot know about them.
ifneq ($(EMBED),)
$(EMBED_BLOB): $(EMBED) | prepare
	printf '\t.section .rodata\n\t.balign 16\n\t.globl urunit_embed_blob\nurunit_embed_blob:\n\t.incbin "%s"\n\t.globl urunit_embed_blob_end\nurunit_embed_blob_end:\n' \
		"$(EMBED)" > $(BUILD_DIR)/embed_blob.S
	$(CC) -c -Wa,--noexecstack $(BUILD_DIR)/embed_blob.S -o $@
endif

$(URUNIT_BIN_DYNAMIC): $(URUNIT_SRC) $(URUNIT_HDR) $(URUNIT_OBJ) | prepare
	$(CC) $(CFLAGS) $(URUNIT_SRC) $(URUNIT_OBJ) $(LDFLAGS) -o $@

$(URUNIT_BIN_DYNAMIC_DEBUG): $(URUNIT_SRC) $(URUNIT_HDR) $(URUNIT_OBJ) | prepare
	$(CC) $(CFLAGS) -DDEBUG $(URUNIT_SRC) $(URUNIT_OBJ) $(LDFLAGS) -o $@

$(URUNIT_BIN_STATIC): $(URUNIT_SRC) $(URUNIT_HDR) $(URUNIT_OBJ) | prepare
	$(CC) $(CFLAGS) $(URUNIT_SRC) $(URUNIT_OBJ) $(LDFLAGS) $(STATIC_LDFLAGS) -o $@

$(URUNIT_BIN_STATIC_DEBUG): $(URUNIT_SRC) $(URUNIT_HDR) $(URUNIT_OBJ) | prepare
	$(CC) $(CFLAGS) -DDEBUG $(URUNIT_SRC) $(URUNIT_OBJ) $(LDFLAGS) $(STATIC_LDFLAGS) -o $@

## install Install urunit in PREFIX
.PHONY: install
install: $(INSTALL_DEPS)
	install -m 0755 $^ $(PREFIX)/urunit

clean:
	rm -f $(BIN) $(BIN_STATIC)
	rm -rf $(BUILD_DIR)

## help Show this help message
help:
	@echo 'Usage: make <target> <flags>'
	@echo 'Targets:'
	@grep -w "^##" $(MAKEFILE_LIST) | sed -n 's/^## /\t/p' | sed -n 's/ /\@/p' | column -s '\@' -t
	@echo 'Flags:'
	@grep -w "^#?" $(MAKEFILE_LIST) | sed -n 's/^#? /\t/p' | sed -n 's/ /\@/p' | column -s '\@' -t
