# pg_warp Makefile (PG_CONFIG-driven, macOS PG 18.6 & Linux PG 16-18)
# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

UNAME_S := $(shell uname -s)

ifndef PG_CONFIG
  ifeq ($(UNAME_S),Darwin)
    ifneq ($(wildcard /opt/homebrew/opt/postgresql@18/bin/pg_config),)
      PG_CONFIG := /opt/homebrew/opt/postgresql@18/bin/pg_config
    else
      PG_CONFIG := pg_config
    endif
  else
    PG_CONFIG := pg_config
  endif
endif

PG_INC_SERVER := $(shell $(PG_CONFIG) --includedir-server)
PG_INC_CLIENT := $(shell $(PG_CONFIG) --includedir)
PG_CPPFLAGS   := $(shell $(PG_CONFIG) --cppflags)
PG_PKGLIBDIR  := $(shell $(PG_CONFIG) --pkglibdir)
PG_SHAREDIR   := $(shell $(PG_CONFIG) --sharedir)

# Handle keg-only Homebrew PostgreSQL where pg_config --includedir-server
# reports an unlinked /opt/homebrew/include/postgresql@18/server path.
ifeq ($(wildcard $(PG_INC_SERVER)/postgres.h),)
  PG_PREFIX := $(patsubst %/,%,$(dir $(patsubst %/,%,$(dir $(PG_CONFIG)))))
  ifneq ($(wildcard $(PG_PREFIX)/include/postgresql/server/postgres.h),)
    PG_INC_SERVER := $(PG_PREFIX)/include/postgresql/server
    PG_INC_CLIENT := $(PG_PREFIX)/include/postgresql
  else ifneq ($(wildcard $(PG_PREFIX)/include/server/postgres.h),)
    PG_INC_SERVER := $(PG_PREFIX)/include/server
    PG_INC_CLIENT := $(PG_PREFIX)/include
  endif
endif

CC := $(shell $(PG_CONFIG) --cc)
ifeq ($(UNAME_S),Darwin)
  DLSUFFIX    := .dylib
  SHLIB_FLAGS := -bundle -undefined dynamic_lookup
  DL_LIB      :=
else
  DLSUFFIX    := .so
  SHLIB_FLAGS := -shared
  DL_LIB      := -ldl
endif

CFLAGS_COMMON := -std=gnu11 -O3 -fPIC -fno-strict-aliasing -fwrapv \
                 -Wall -Wextra -Werror \
                 -Iinclude -Isrc/warpjit -Isrc/pg_warp \
                 -isystem $(PG_INC_SERVER) -isystem $(PG_INC_CLIENT) $(PG_CPPFLAGS)

BUILD_DIR := build

WARPJIT_SRCS := \
	src/warpjit/warpjit_provider.c \
	src/warpjit/warpjit_deform.c \
	src/warpjit/warpjit_ops.c \
	src/warpjit/warpjit_expr.c \
	src/warpjit/warpjit_host.c

PGWARP_SRCS := \
	src/pg_warp/pg_warp_init.c \
	src/pg_warp/pg_warp_shmem.c \
	src/pg_warp/pg_warp_zygote.c \
	src/pg_warp/pg_warp_arrow.c \
	src/pg_warp/pg_warp_catalog.c \
	src/pg_warp/pg_warp_decode.c \
	src/pg_warp/pg_warp_sync.c \
	src/pg_warp/pg_warp_srf.c \
	src/pg_warp/pg_warp_deparse.c \
	src/pg_warp/pg_warp_planner.c

WARPJIT_OBJS := $(patsubst src/warpjit/%.c,$(BUILD_DIR)/warpjit/%.o,$(WARPJIT_SRCS))
PGWARP_OBJS  := $(patsubst src/pg_warp/%.c,$(BUILD_DIR)/pg_warp/%.o,$(PGWARP_SRCS))

WARPJIT_TARGET := $(BUILD_DIR)/warpjit$(DLSUFFIX)
PGWARP_TARGET  := $(BUILD_DIR)/pg_warp$(DLSUFFIX)

.PHONY: all warpjit pg_warp clean info

all: warpjit pg_warp

warpjit: $(WARPJIT_TARGET)

pg_warp: $(PGWARP_TARGET)

$(BUILD_DIR)/warpjit/%.o: src/warpjit/%.c include/warpcc_jit.h include/zygote_ipc.h src/warpjit/warpjit_abi.h src/warpjit/warpjit_compat.h
	@mkdir -p $(BUILD_DIR)/warpjit
	$(CC) $(CFLAGS_COMMON) -c $< -o $@

$(BUILD_DIR)/pg_warp/%.o: src/pg_warp/%.c include/warpcc_jit.h include/warpdb_c.h include/zygote_ipc.h src/pg_warp/pg_warp_internal.h src/pg_warp/pg_warp_compat.h
	@mkdir -p $(BUILD_DIR)/pg_warp
	$(CC) $(CFLAGS_COMMON) -c $< -o $@

$(WARPJIT_TARGET): $(WARPJIT_OBJS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SHLIB_FLAGS) $^ -o $@ $(DL_LIB) -lpthread

$(PGWARP_TARGET): $(PGWARP_OBJS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SHLIB_FLAGS) $^ -o $@ $(DL_LIB) -lpthread

info:
	@echo "PG_CONFIG     = $(PG_CONFIG)"
	@echo "PG_VERSION    = $(shell $(PG_CONFIG) --version)"
	@echo "CC            = $(CC)"
	@echo "DLSUFFIX      = $(DLSUFFIX)"
	@echo "PG_INC_SERVER = $(PG_INC_SERVER)"

clean:
	rm -rf $(BUILD_DIR)
