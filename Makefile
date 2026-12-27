CC ?= cc
PKG_CONFIG ?= pkg-config
PYTHON ?= python3
FRAMA_C ?= frama-c
WP_PROVERS ?= alt-ergo,z3
PREFIX ?= /usr/local
DESTDIR ?=
CFLAGS ?= -O2 -g
BUILD_DIR ?= build
HTTP_BACKEND ?= http_mhd

WARN = -std=c99 -Wall -Wextra -Wpedantic
CPPFLAGS_LOCAL = -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc -Ivendor/cjson
CPPFLAGS_LOCAL += -DCJSON_NESTING_LIMIT=32 -DZH_WEB_DIR='"$(PREFIX)/share/zigharbor/web"'
HTTP_PACKAGE = $(if $(filter http_mhd,$(HTTP_BACKEND)),libmicrohttpd)
LIB_CPPFLAGS = $(shell $(PKG_CONFIG) --cflags libmosquitto $(HTTP_PACKAGE))
LIB_LDLIBS = $(shell $(PKG_CONFIG) --libs libmosquitto $(HTTP_PACKAGE))
CORE = mt json config nodes coordinator serial znp_sim radio
DAEMON = $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(CORE) backup mqtt http $(HTTP_BACKEND) app main)) $(BUILD_DIR)/cJSON.o

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:
.PHONY: all test test-core test-integration test-browser test-sanitizers test-asan test-ubsan test-eva test-wp clean install
all: $(BUILD_DIR)/zigharbord $(BUILD_DIR)/zigharborctl

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CPPFLAGS_LOCAL) $(WARN) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/mqtt.o $(BUILD_DIR)/$(HTTP_BACKEND).o: CPPFLAGS_LOCAL += $(LIB_CPPFLAGS)
$(BUILD_DIR)/mqtt.o: CFLAGS += -pthread

$(BUILD_DIR)/cJSON.o: vendor/cjson/cJSON.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CPPFLAGS_LOCAL) $(CFLAGS) -fvisibility=hidden -MMD -MP -c $< -o $@

$(BUILD_DIR)/zigharbord: $(DAEMON)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LIB_LDLIBS) -pthread -lm $(LDLIBS)

$(BUILD_DIR)/zigharborctl: $(BUILD_DIR)/cli.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD_DIR)/test_core.o: tests/test_core.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CPPFLAGS_LOCAL) $(WARN) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/test_core: $(BUILD_DIR)/test_core.o $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(CORE))) $(BUILD_DIR)/cJSON.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ -lm $(LDLIBS)

test-core: $(BUILD_DIR)/test_core
	"$(BUILD_DIR)/test_core"

$(BUILD_DIR)/fixture_ports: tests/fixture_ports.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CPPFLAGS_LOCAL) $(WARN) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

test-integration: all $(BUILD_DIR)/fixture_ports
	ZH_BIN_DIR="$(BUILD_DIR)" sh tests/integration.sh

test: test-core test-integration

test-browser: all
	ZH_BIN_DIR="$(BUILD_DIR)" $(PYTHON) tests/browser.py

test-sanitizers: test-asan test-ubsan

test-asan:
	ASAN_OPTIONS="$${ASAN_OPTIONS:-halt_on_error=1}" $(MAKE) \
	    BUILD_DIR="$(BUILD_DIR)/asan" \
	    CFLAGS="$(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=address -fno-sanitize-recover=all" test

test-ubsan:
	UBSAN_OPTIONS="$${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}" $(MAKE) \
	    BUILD_DIR="$(BUILD_DIR)/ubsan" \
	    CFLAGS="$(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all" test

test-eva:
	$(FRAMA_C) -cpp-extra-args="-Isrc -DZH_EVA" -eva -eva-slevel 300 \
	    -eva-warn-key alarm=abort -eva-no-print src/mt.c tests/eva_mt.c

WP_FUNCTIONS = checksum,copy_payload,mt_encode,consume,mt_link_connect,mt_get16,mt_put16
WP_FUNCTIONS := $(WP_FUNCTIONS),hex_digit,nibble,zh_ieee_format,zh_ieee_encode
WP_FUNCTIONS := $(WP_FUNCTIONS),zh_topic_path,zh_node_address

test-wp: | $(BUILD_DIR)
	$(FRAMA_C) -cpp-extra-args="$(CPPFLAGS) $(CPPFLAGS_LOCAL)" \
	    -kernel-warn-key annot:missing-spec=inactive \
	    -wp -wp-rte -wp-fct $(WP_FUNCTIONS) -wp-prover "$(WP_PROVERS)" \
	    -wp-par 4 -wp-timeout 10 -wp-split \
	    src/mt.c src/coordinator.c src/json.c src/nodes.c \
	    > "$(BUILD_DIR)/wp.log" 2>&1 || { cat "$(BUILD_DIR)/wp.log"; exit 1; }
	cat "$(BUILD_DIR)/wp.log"
	awk '/^\[wp\] Proved goals:/ { passed = $$4 == $$6 && $$6 > 0 } \
	    END { exit !passed }' "$(BUILD_DIR)/wp.log"

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/sbin"
	install -d "$(DESTDIR)$(PREFIX)/etc" "$(DESTDIR)$(PREFIX)/share/zigharbor/web"
	install -m 755 $(BUILD_DIR)/zigharbord "$(DESTDIR)$(PREFIX)/sbin/"
	install -m 755 $(BUILD_DIR)/zigharborctl "$(DESTDIR)$(PREFIX)/bin/"
	install -m 644 web/index.html web/app.js web/style.css "$(DESTDIR)$(PREFIX)/share/zigharbor/web/"
	install -m 644 examples/simulated.json "$(DESTDIR)$(PREFIX)/etc/zigharbord.json.sample"
	install -m 644 vendor/cjson/LICENSE "$(DESTDIR)$(PREFIX)/share/zigharbor/cJSON-LICENSE"

clean:
	rm -rf "$(BUILD_DIR)"

-include $(wildcard $(BUILD_DIR)/*.d)
