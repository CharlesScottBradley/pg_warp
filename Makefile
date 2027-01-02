# pg_warp Makefile (PG_CONFIG-driven, macOS PG 16-18 & Linux PG 16-18)
# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.

UNAME_S := $(shell uname -s)

ifndef PG_CONFIG
  PG_CONFIG_IN_PATH := $(shell command -v pg_config 2>/dev/null)
  ifneq ($(PG_CONFIG_IN_PATH),)
    PG_PATH_BINDIR := $(shell $(PG_CONFIG_IN_PATH) --bindir 2>/dev/null)
    ifneq ($(wildcard $(PG_PATH_BINDIR)/postgres),)
      PG_CONFIG := $(PG_CONFIG_IN_PATH)
    endif
  endif
  ifndef PG_CONFIG
    ifeq ($(UNAME_S),Darwin)
      ifneq ($(wildcard /opt/homebrew/opt/postgresql@18/bin/pg_config),)
        PG_CONFIG := /opt/homebrew/opt/postgresql@18/bin/pg_config
      else ifneq ($(wildcard /opt/homebrew/opt/postgresql@17/bin/pg_config),)
        PG_CONFIG := /opt/homebrew/opt/postgresql@17/bin/pg_config
      else ifneq ($(wildcard /opt/homebrew/opt/postgresql@16/bin/pg_config),)
        PG_CONFIG := /opt/homebrew/opt/postgresql@16/bin/pg_config
      else
        PG_CONFIG := pg_config
      endif
    else
      PG_CONFIG := pg_config
    endif
  endif
endif

PG_BINDIR     := $(shell $(PG_CONFIG) --bindir)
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

CC ?= $(shell $(PG_CONFIG) --cc)
ifeq ($(origin CC), default)
  CC := $(shell $(PG_CONFIG) --cc)
endif

ifeq ($(UNAME_S),Darwin)
  DLSUFFIX := .dylib
  ifneq ($(wildcard $(PG_BINDIR)/postgres),)
    # Use PGXS two-level namespace binding against postgres so backend symbols
    # (e.g. hash_create / hash_search) never collide with libsystem_c.dylib.
    SHLIB_FLAGS := -bundle -bundle_loader $(PG_BINDIR)/postgres
  else
    SHLIB_FLAGS := -bundle -undefined dynamic_lookup
  endif
  DL_LIB         :=
  HARDEN_CFLAGS  := -fstack-protector-strong
  HARDEN_LDFLAGS :=
else
  DLSUFFIX       := .so
  SHLIB_FLAGS    := -shared
  DL_LIB         := -ldl
  HARDEN_CFLAGS  := -fstack-protector-strong
  HARDEN_LDFLAGS := -Wl,-z,relro,-z,now
endif

ifeq ($(SANITIZE),1)
  OPT_FLAGS      := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined
  SAN_LDFLAGS    := -fsanitize=address,undefined
  FORTIFY_FLAGS  :=
else
  OPT_FLAGS      := -O3
  SAN_LDFLAGS    :=
  ifeq ($(UNAME_S),Linux)
    ifeq (,$(findstring _FORTIFY_SOURCE,$(PG_CPPFLAGS) $(CPPFLAGS) $(CFLAGS)))
      FORTIFY_FLAGS := -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
    else
      FORTIFY_FLAGS :=
    endif
  else
    FORTIFY_FLAGS :=
  endif
endif

CFLAGS_COMMON := -std=gnu11 $(OPT_FLAGS) -fPIC -fno-strict-aliasing -fwrapv \
                 -Wall -Wextra -Werror $(HARDEN_CFLAGS) $(FORTIFY_FLAGS) \
                 -MMD -MP \
                 -Iinclude -Isrc/warpjit -Isrc/pg_warp \
                 -isystem $(PG_INC_SERVER) -isystem $(PG_INC_CLIENT) \
                 $(PG_CPPFLAGS) $(CPPFLAGS) $(CFLAGS)

LDFLAGS_COMMON := $(SHLIB_FLAGS) $(HARDEN_LDFLAGS) $(SAN_LDFLAGS) $(LDFLAGS)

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
ALL_DEPS     := $(WARPJIT_OBJS:.o=.d) $(PGWARP_OBJS:.o=.d)

WARPJIT_TARGET := $(BUILD_DIR)/warpjit$(DLSUFFIX)
PGWARP_TARGET  := $(BUILD_DIR)/pg_warp$(DLSUFFIX)

SQL_FILES := $(wildcard sql/pg_warp--*.sql)

.PHONY: all warpjit pg_warp install uninstall dist test clean info

all: warpjit pg_warp

warpjit: $(WARPJIT_TARGET)

pg_warp: $(PGWARP_TARGET)

$(BUILD_DIR)/warpjit/%.o: src/warpjit/%.c
	@mkdir -p $(BUILD_DIR)/warpjit
	$(CC) $(CFLAGS_COMMON) -c $< -o $@

$(BUILD_DIR)/pg_warp/%.o: src/pg_warp/%.c
	@mkdir -p $(BUILD_DIR)/pg_warp
	$(CC) $(CFLAGS_COMMON) -c $< -o $@

$(WARPJIT_TARGET): $(WARPJIT_OBJS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(LDFLAGS_COMMON) $^ -o $@ $(DL_LIB) -lpthread

$(PGWARP_TARGET): $(PGWARP_OBJS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(LDFLAGS_COMMON) $^ -o $@ $(DL_LIB) -lpthread

install: all
	install -d "$(DESTDIR)$(PG_PKGLIBDIR)"
	install -d "$(DESTDIR)$(PG_SHAREDIR)/extension"
	install -m 755 "$(WARPJIT_TARGET)" "$(DESTDIR)$(PG_PKGLIBDIR)/warpjit$(DLSUFFIX)"
	install -m 755 "$(PGWARP_TARGET)" "$(DESTDIR)$(PG_PKGLIBDIR)/pg_warp$(DLSUFFIX)"
	install -m 644 pg_warp.control "$(DESTDIR)$(PG_SHAREDIR)/extension/pg_warp.control"
	set -e; for f in $(SQL_FILES); do \
		install -m 644 "$$f" "$(DESTDIR)$(PG_SHAREDIR)/extension/$$(basename $$f)"; \
	done

uninstall:
	rm -f "$(DESTDIR)$(PG_PKGLIBDIR)/warpjit$(DLSUFFIX)" \
	      "$(DESTDIR)$(PG_PKGLIBDIR)/pg_warp$(DLSUFFIX)" \
	      "$(DESTDIR)$(PG_SHAREDIR)/extension/pg_warp.control"
	set -e; for f in $(SQL_FILES); do \
		rm -f "$(DESTDIR)$(PG_SHAREDIR)/extension/$$(basename $$f)"; \
	done

PG_MAJOR := $(shell $(PG_CONFIG) --version | sed -n 's/^PostgreSQL \([0-9][0-9]*\).*/\1/p')
ifeq ($(UNAME_S),Darwin)
  DIST_OS_ARCH := darwin-$(shell uname -m)
else
  DIST_OS_ARCH := linux-$(shell uname -m)
endif
DIST_VERSION ?= v0.12.0
DIST_DIR     ?= dist
DIST_NAME    := pg_warp-$(DIST_VERSION)-pg$(PG_MAJOR)-$(DIST_OS_ARCH)

dist: all
	@rm -rf "$(DIST_DIR)/$(DIST_NAME)"
	@mkdir -p "$(DIST_DIR)/$(DIST_NAME)/lib" \
	          "$(DIST_DIR)/$(DIST_NAME)/bin" \
	          "$(DIST_DIR)/$(DIST_NAME)/share/extension" \
	          "$(DIST_DIR)/$(DIST_NAME)/licenses"
	install -m 755 "$(WARPJIT_TARGET)" "$(DIST_DIR)/$(DIST_NAME)/lib/warpjit$(DLSUFFIX)"
	install -m 755 "$(PGWARP_TARGET)" "$(DIST_DIR)/$(DIST_NAME)/lib/pg_warp$(DLSUFFIX)"
	install -m 644 pg_warp.control "$(DIST_DIR)/$(DIST_NAME)/share/extension/pg_warp.control"
	set -e; for f in $(SQL_FILES); do \
		install -m 644 "$$f" "$(DIST_DIR)/$(DIST_NAME)/share/extension/$$(basename $$f)"; \
	done
	printf '%s\n' "$(PG_MAJOR)" > "$(DIST_DIR)/$(DIST_NAME)/PG_MAJOR"
	install -m 755 scripts/install.sh "$(DIST_DIR)/$(DIST_NAME)/install.sh"
	install -m 755 scripts/fetch_runtimes.sh "$(DIST_DIR)/$(DIST_NAME)/fetch_runtimes.sh"
	install -m 644 deps.env "$(DIST_DIR)/$(DIST_NAME)/deps.env"
	install -m 644 LICENSE "$(DIST_DIR)/$(DIST_NAME)/licenses/LICENSE-pg_warp-MITNC-1.0"
	install -m 644 README.md "$(DIST_DIR)/$(DIST_NAME)/README.md"
	@if [ -n "$(WARPCC_JIT_LIB)" ]; then \
		test -f "$(WARPCC_JIT_LIB)" || { echo "ERROR: WARPCC_JIT_LIB not found: $(WARPCC_JIT_LIB)" >&2; exit 1; }; \
		install -m 755 "$(WARPCC_JIT_LIB)" "$(DIST_DIR)/$(DIST_NAME)/lib/libwarpcc$(DLSUFFIX)"; \
	fi
	@if [ -n "$(WARPCC_BIN)" ]; then \
		test -x "$(WARPCC_BIN)" || { echo "ERROR: WARPCC_BIN not executable: $(WARPCC_BIN)" >&2; exit 1; }; \
		install -m 755 "$(WARPCC_BIN)" "$(DIST_DIR)/$(DIST_NAME)/bin/warpcc"; \
	fi
	@if [ -n "$(WARPCC_LICENSE)" ]; then \
		test -f "$(WARPCC_LICENSE)" || { echo "ERROR: WARPCC_LICENSE not found: $(WARPCC_LICENSE)" >&2; exit 1; }; \
		install -m 644 "$(WARPCC_LICENSE)" "$(DIST_DIR)/$(DIST_NAME)/licenses/LICENSE-warpcc-MIT"; \
	fi
	@if [ -n "$(WARPDB_LIB_PATH)" ]; then \
		test -f "$(WARPDB_LIB_PATH)" || { echo "ERROR: WARPDB_LIB_PATH not found: $(WARPDB_LIB_PATH)" >&2; exit 1; }; \
		install -m 755 "$(WARPDB_LIB_PATH)" "$(DIST_DIR)/$(DIST_NAME)/lib/libwarpdb$(DLSUFFIX)"; \
	fi
	@if [ -n "$(WARPDB_LICENSE)" ]; then \
		test -f "$(WARPDB_LICENSE)" || { echo "ERROR: WARPDB_LICENSE not found: $(WARPDB_LICENSE)" >&2; exit 1; }; \
		install -m 644 "$(WARPDB_LICENSE)" "$(DIST_DIR)/$(DIST_NAME)/licenses/LICENSE-warpdb-MITNC-1.0"; \
	fi
	tar -czf "$(DIST_DIR)/$(DIST_NAME).tar.gz" -C "$(DIST_DIR)" "$(DIST_NAME)"
	@rm -rf "$(DIST_DIR)/$(DIST_NAME)"
	@echo "Packaged $(DIST_DIR)/$(DIST_NAME).tar.gz"

test: all
	python3 tests/test_warpjit_correctness.py
	python3 tests/test_v0_7_perf_tracks.py
	python3 tests/test_pg_warp_bridge.py
	python3 tests/test_incremental_sync.py
	python3 tests/test_deparse_coverage.py
	python3 tests/test_v0_4_htap_partition_cancel.py
	python3 tests/test_v0_5_redteam_hardening.py
	python3 tests/test_v0_6_features.py
	python3 tests/test_v0_6_1_redteam.py
	python3 tests/test_v0_8_track_c_parity.py
	python3 tests/test_v0_8_1_redteam.py
	python3 tests/test_v0_9_gpu.py
	python3 tests/test_v0_10_sql_rls.py
	python3 tests/test_v0_11_pgvector_and_ptx_zygote.py
	python3 tests/test_v0_12_subtree_and_warpjit_w6.py

info:
	@echo "PG_CONFIG     = $(PG_CONFIG)"
	@echo "PG_VERSION    = $(shell $(PG_CONFIG) --version)"
	@echo "PG_BINDIR     = $(PG_BINDIR)"
	@echo "PG_PKGLIBDIR  = $(PG_PKGLIBDIR)"
	@echo "PG_SHAREDIR   = $(PG_SHAREDIR)"
	@echo "CC            = $(CC)"
	@echo "DLSUFFIX      = $(DLSUFFIX)"
	@echo "SHLIB_FLAGS   = $(SHLIB_FLAGS)"
	@echo "PG_INC_SERVER = $(PG_INC_SERVER)"

clean:
	rm -rf $(BUILD_DIR)

-include $(ALL_DEPS)
