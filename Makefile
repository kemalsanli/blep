# blep: install PKG files on a jailbroken PS5 from a link.
#
#   make                       build blep.elf (needs PS5_PAYLOAD_SDK)
#   make release               release/blep_v<version>.elf, payloads.json and icons.json
#   make send PS5_HOST=<ip>    send it to the console's ELF loader (port 9021)
#   make host                  desktop build that simulates a console
#   make test                  unit and protocol tests against the desktop build
#   make sanitize              the tests under ASan+UBSan and TSan
#   make fuzz                  fuzz the string helpers and the HTTP parsers
#                              (LLVM clang)
#   make soak                  mixed load on the desktop build, looking for leaks
#   make check-vendored        compare third_party/ with its manifests
#
# See README.md for the toolchain. Nothing here downloads: mbedTLS and the
# root certificates are in third_party/, pinned by their manifests.

VERSION  := 0.12.1
BUILD    := build
ELF      := blep.elf
HOST_BIN := blep-host
PS5_HOST ?= ps5
PS5_PORT ?= 9021

# The change to the console's browser, vendored (tools/vendor_stackfix.py).
STACKFIX   := third_party/stackfix

COMMON_SRC := src/main.c src/server.c src/jobs.c src/util.c src/debrid.c \
              src/http.c src/http_parse.c src/tls.c src/fast.c \
              src/fast_parse.c src/window.c src/clock.c src/clock_sync.c \
              src/browser.c src/captcha.c src/captcha_scan.c src/tile.c \
              src/title.c src/title_parse.c src/json.c \
              src/journal.c src/library.c src/listing.c \
              $(STACKFIX)/stackfix.c
PS5_SRC    := src/platform_ps5.c $(STACKFIX)/stackfix_ps5.c
GENERATED  := $(BUILD)/ui_html.h $(BUILD)/openapi_json.h $(BUILD)/blep_js.h \
              $(BUILD)/blep_svg.h $(BUILD)/tile_png.h $(BUILD)/tile_library_png.h \
              $(BUILD)/library_html.h $(BUILD)/roots_der.h
HEADERS    := $(wildcard src/*.h $(STACKFIX)/*.h) $(GENERATED)
WARN       := -Wall -Wextra -Werror -Wno-unused-parameter

# tls.c checks certificate dates against the build's date when the
# console's clock is earlier than that (so certainly wrong).
BUILD_EPOCH := $(or $(SOURCE_DATE_EPOCH),$(shell date +%s))

# mbedTLS, vendored and trimmed by src/blep_mbedtls_config.h, as a static
# library per flavour. Only the files that hold code under that
# configuration are listed. Every function gets its own section, so the
# final link drops what blep never calls.
MBED_DIR   := third_party/mbedtls
MBED_NAMES := aes aesni asn1parse asn1write bignum bignum_core chacha20 \
              chachapoly cipher cipher_wrap constant_time ctr_drbg ecdh \
              ecdsa ecp ecp_curves entropy gcm hkdf md mps_reader oid pk \
              pk_ecc pk_wrap pkparse platform platform_util poly1305 \
              psa_crypto psa_crypto_aead psa_crypto_cipher psa_crypto_client \
              psa_crypto_driver_wrappers_no_static psa_crypto_ecp \
              psa_crypto_hash psa_crypto_mac psa_crypto_random \
              psa_crypto_rsa psa_crypto_slot_management psa_util rsa \
              rsa_alt_helpers sha1 sha256 sha512 ssl_ciphersuites ssl_client \
              ssl_msg ssl_tls ssl_tls12_client ssl_tls13_client \
              ssl_tls13_generic ssl_tls13_keys threading x509 x509_crt
MBED_INC   := -I$(MBED_DIR)/include -DMBEDTLS_CONFIG_FILE='"blep_mbedtls_config.h"'
MBED_FLAGS := -O2 -ffunction-sections -fdata-sections -Isrc $(MBED_INC)
MBED_DEPS  := src/blep_mbedtls_config.h $(MBED_DIR)/MANIFEST.json Makefile

DEFS       := -DBLEP_VERSION='"$(VERSION)"' -DBLEP_BUILD_EPOCH=$(BUILD_EPOCH) \
              -I$(BUILD) -Isrc -I$(STACKFIX) $(MBED_INC) -ffunction-sections -fdata-sections

# For the console checks of the fast relay's fallbacks only (see
# docs/console-checks.md): `make FAST_TEST_FAIL=window:300` builds an ELF
# whose window connections fail once its windows delivered 300 MiB;
# "window:300,plain:300" also fails plain connections once 300 MiB were
# served plain; ",handback" switches the hand-back off. Remove blep.elf
# first: make does not see that the switch changed. On the desktop the same comes from the environment
# (BLEP_TEST_FAST_FAIL). A normal build has no switches.
ifneq ($(FAST_TEST_FAIL),)
    DEFS += -DBLEP_FAST_TEST_FAIL='"$(FAST_TEST_FAIL)"'
endif

ifeq ($(shell uname -s),Darwin)
    HOST_GC := -Wl,-dead_strip
else
    HOST_GC := -Wl,--gc-sections
endif
HOST_LIBS  := $(BUILD)/host/libmbed.a -lpthread

# The compiler of the desktop build and the tests. GCC also warns where
# snprintf() may cut a text off; blep means it to, and checks the length
# where it matters.
HOST_CC   ?= cc
HOST_WARN := $(WARN)
ifeq ($(findstring clang,$(shell $(HOST_CC) --version)),)
    HOST_WARN += -Wno-format-truncation
endif

# The SDK finds clang through llvm-config; Homebrew keeps it off PATH.
ifeq ($(origin LLVM_CONFIG),undefined)
    LLVM_CONFIG := $(firstword $(wildcard /opt/homebrew/opt/llvm/bin/llvm-config \
                                          /usr/local/opt/llvm/bin/llvm-config))
endif
ifneq ($(LLVM_CONFIG),)
    export LLVM_CONFIG
endif

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

# Keep these libraries as they are: adding a kernel library such as
# -lkernel_sys makes the SDK drop its default libkernel_web, and the payload
# crashes before main. libSceIpmi must come before libSceAppInstUtil. The
# HTTP libraries for the relay are loaded at run time (platform_ps5.c), so
# a firmware without them still starts blep.
PS5_LIBS := -lSceIpmi -lSceAppInstUtil

# Drops the functions blep never calls (most of what mbedTLS could do).
# `make PS5_GC=` links everything, should a loader ever mind.
PS5_GC ?= -Wl,--gc-sections

all: $(ELF)

$(BUILD)/ui_html.h: web/index.html tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< ui_html > $@

$(BUILD)/blep_js.h: web/blep.js tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< blep_js > $@

$(BUILD)/blep_svg.h: web/blep.svg tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< blep_svg > $@

$(BUILD)/library_html.h: web/library.html tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< library_html > $@

# The tiles' icons: web/blep.svg on a full square, and web/tile-library.svg.
# The home screen rounds the corners itself (made with rsvg-convert, 512x512).
$(BUILD)/tile_library_png.h: web/tile-library.png tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< tile_library_png > $@

$(BUILD)/tile_png.h: web/tile.png tools/embed.py
	@mkdir -p $(BUILD)
	python3 tools/embed.py $< tile_png > $@

$(BUILD)/openapi_json.h: docs/openapi.json tools/embed.py
	@mkdir -p $(BUILD)
	python3 -c 'import json,sys; json.load(open(sys.argv[1]))' $<
	python3 tools/embed.py $< openapi_json > $@

$(BUILD)/roots_der.h: third_party/roots/cacert.pem third_party/roots/MANIFEST.json tools/roots.py
	@mkdir -p $(BUILD)
	python3 tools/roots.py third_party/roots > $@.tmp
	mv $@.tmp $@

$(BUILD)/host/mbed/%.o: $(MBED_DIR)/library/%.c $(MBED_DEPS)
	@mkdir -p $(@D)
	@echo "cc $<"
	@$(HOST_CC) $(MBED_FLAGS) -c -o $@ $<

$(BUILD)/host/libmbed.a: $(MBED_NAMES:%=$(BUILD)/host/mbed/%.o)
	@rm -f $@
	@echo "ar $@"
	@ar rcs $@ $^

$(BUILD)/ps5/mbed/%.o: $(MBED_DIR)/library/%.c $(MBED_DEPS)
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo "error: set PS5_PAYLOAD_SDK, see README.md"; exit 1; }
	@mkdir -p $(@D)
	@echo "prospero-clang $<"
	@$(CC) $(MBED_FLAGS) -c -o $@ $<

$(BUILD)/ps5/libmbed.a: $(MBED_NAMES:%=$(BUILD)/ps5/mbed/%.o)
	@rm -f $@
	@echo "ar $@"
	@$(AR) rcs $@ $^

$(ELF): $(COMMON_SRC) $(PS5_SRC) $(HEADERS) $(BUILD)/ps5/libmbed.a Makefile \
        $(and $(PS5_PAYLOAD_SDK),$(wildcard $(PS5_PAYLOAD_SDK)/target/lib/crt1.o))
	@test -n "$(PS5_PAYLOAD_SDK)" || { echo "error: set PS5_PAYLOAD_SDK, see README.md"; exit 1; }
	$(CC) $(WARN) -O2 $(DEFS) -Wl,--build-id=md5 $(PS5_GC) -o $@ \
	  $(COMMON_SRC) $(PS5_SRC) $(BUILD)/ps5/libmbed.a $(PS5_LIBS)
	$(STRIP) $@
	@echo "built $@ $(VERSION)"

# The file of a GitHub release, and the catalog that Payload Manager reads
# (tools/release.py). The date is the one in CHANGELOG.md; with it, the same
# SDK and the same LLVM the file comes out the same, byte for byte.
RELEASE_DATE ?= $(shell sed -n 's/^.. $(VERSION) (\([0-9-]*\))$$/\1/p' CHANGELOG.md)
RELEASE_ELF  := release/blep_v$(VERSION).elf
release:
	@mkdir -p release
	@rm -f $(RELEASE_ELF)
	$(MAKE) ELF=$(RELEASE_ELF) \
	  SOURCE_DATE_EPOCH=$$(python3 -c 'import calendar, sys, time; print(calendar.timegm(time.strptime(sys.argv[1], "%Y-%m-%d")))' $(RELEASE_DATE))
	python3 tools/release.py $(RELEASE_ELF) $(VERSION) $(RELEASE_DATE)

# For .github/workflows/release.yml: `make -s version`.
version:
	@echo $(VERSION)
release-date:
	@echo $(RELEASE_DATE)

host: $(HOST_BIN)

$(HOST_BIN): $(COMMON_SRC) src/platform_host.c $(HEADERS) $(BUILD)/host/libmbed.a Makefile
	$(HOST_CC) $(HOST_WARN) -O1 -g -DBLEP_HOST $(DEFS) $(HOST_GC) -o $@ $(COMMON_SRC) src/platform_host.c $(HOST_LIBS)

# A command-line client on http.c and tls.c, for tests/test_tls.py.
HTTPC     := $(BUILD)/host/httpc
HTTPC_SRC := tests/httpc.c src/http.c src/http_parse.c src/tls.c src/util.c src/json.c \
             src/journal.c src/platform_host.c
$(HTTPC): $(HTTPC_SRC) $(HEADERS) $(BUILD)/host/libmbed.a Makefile
	$(HOST_CC) $(HOST_WARN) -O1 -g -DBLEP_HOST $(DEFS) $(HOST_GC) -o $@ $(HTTPC_SRC) $(HOST_LIBS)

# Unit tests: the fast relay's window.c alone with a scripted clock, and
# fast.c's threads against a scripted server (THREAD_ROUNDS rounds); the
# SNTP protocol of clock.c alone, on made-up answers.
UNIT_WINDOW   := $(BUILD)/host/test_window
UNIT_THREADS  := $(BUILD)/host/test_fast_threads
UNIT_CLOCK    := $(BUILD)/host/test_clock
WINDOW_SRC    := tests/unit/test_window.c src/window.c
CLOCK_SRC     := tests/unit/test_clock.c src/clock.c
THREADS_SRC   := tests/unit/test_fast_threads.c src/fast.c src/fast_parse.c \
                 src/window.c src/http.c src/http_parse.c src/tls.c \
                 src/util.c src/json.c src/journal.c src/platform_host.c
THREAD_ROUNDS ?= 1000
$(UNIT_WINDOW): $(WINDOW_SRC) src/window.h Makefile
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_WARN) -O1 -g -Isrc -o $@ $(WINDOW_SRC)
$(UNIT_THREADS): $(THREADS_SRC) $(HEADERS) $(BUILD)/host/libmbed.a Makefile
	$(HOST_CC) $(HOST_WARN) -O1 -g -DBLEP_HOST $(DEFS) $(HOST_GC) -o $@ $(THREADS_SRC) $(HOST_LIBS)
$(UNIT_CLOCK): $(CLOCK_SRC) src/clock.h src/util.h Makefile
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_WARN) -O1 -g -Isrc -o $@ $(CLOCK_SRC)

test: check-vendored check-release $(HOST_BIN) $(HTTPC) $(UNIT_WINDOW) $(UNIT_THREADS) $(UNIT_CLOCK)
	$(UNIT_WINDOW)
	$(UNIT_THREADS) $(THREAD_ROUNDS)
	$(UNIT_CLOCK)
	python3 tests/test_host.py ./$(HOST_BIN)
	python3 tests/test_review.py ./$(HOST_BIN)
	python3 tests/test_tls.py ./$(HOST_BIN) $(HTTPC)
	python3 tests/test_fast.py ./$(HOST_BIN)
	python3 tests/test_browser.py ./$(HOST_BIN)
	python3 tests/test_captcha.py ./$(HOST_BIN)
	python3 tests/test_native.py ./$(HOST_BIN)
	if command -v node > /dev/null; then node tests/test_blepjs.js; else echo 'no node: test_blepjs.js is left out'; fi
	python3 tests/test_tile.py ./$(HOST_BIN)
	python3 tests/test_titles.py ./$(HOST_BIN)
	python3 tests/test_library.py ./$(HOST_BIN)
	python3 tests/test_journal.py ./$(HOST_BIN)
	python3 tests/test_standard.py ./$(HOST_BIN)
	python3 tests/test_release.py

check-release:
	python3 tools/release.py --check $(VERSION)

check-vendored:
	python3 tools/vendor_mbedtls.py --check
	python3 tools/vendor_stackfix.py --check
	python3 tools/roots.py third_party/roots > /dev/null

# The same tests under AddressSanitizer+UndefinedBehaviorSanitizer, then
# ThreadSanitizer. Any report fails the run.
SAN_DIR := $(BUILD)/san
SAN_SRC := $(COMMON_SRC) src/platform_host.c
SAN_CC   = $(HOST_CC) -g -O1 -fno-omit-frame-pointer -DBLEP_HOST $(DEFS)
SAN_TESTS = $(SAN_DIR)/test_window-$(1) && \
            $(SAN_DIR)/test_fast_threads-$(1) $(THREAD_ROUNDS) && \
            $(SAN_DIR)/test_clock-$(1) && \
            python3 tests/test_host.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_review.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_tls.py $(SAN_DIR)/blep-$(1) $(SAN_DIR)/httpc-$(1) && \
            python3 tests/test_fast.py $(SAN_DIR)/blep-$(1) --sanitizer && \
            python3 tests/test_browser.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_captcha.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_tile.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_titles.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_library.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_standard.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_native.py $(SAN_DIR)/blep-$(1) && \
            python3 tests/test_journal.py $(SAN_DIR)/blep-$(1)
# mbedTLS itself is linked as built for the desktop, without sanitizers;
# blep's own files, tls.c and http.c included, are instrumented.
sanitize: $(GENERATED) $(BUILD)/host/libmbed.a
	@mkdir -p $(SAN_DIR) && rm -f $(SAN_DIR)/*.log*
	$(SAN_CC) -fsanitize=address,undefined -o $(SAN_DIR)/blep-asan $(SAN_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=address,undefined -o $(SAN_DIR)/httpc-asan $(HTTPC_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=thread -o $(SAN_DIR)/blep-tsan $(SAN_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=thread -o $(SAN_DIR)/httpc-tsan $(HTTPC_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=address,undefined -o $(SAN_DIR)/test_window-asan $(WINDOW_SRC)
	$(SAN_CC) -fsanitize=thread -o $(SAN_DIR)/test_window-tsan $(WINDOW_SRC)
	$(SAN_CC) -fsanitize=address,undefined -o $(SAN_DIR)/test_fast_threads-asan $(THREADS_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=thread -o $(SAN_DIR)/test_fast_threads-tsan $(THREADS_SRC) $(HOST_LIBS)
	$(SAN_CC) -fsanitize=address,undefined -o $(SAN_DIR)/test_clock-asan $(CLOCK_SRC)
	$(SAN_CC) -fsanitize=thread -o $(SAN_DIR)/test_clock-tsan $(CLOCK_SRC)
	ASAN_OPTIONS=log_path=$(abspath $(SAN_DIR))/asan.log:detect_leaks=0 \
	UBSAN_OPTIONS=print_stacktrace=1:log_path=$(abspath $(SAN_DIR))/ubsan.log \
	  sh -c '$(call SAN_TESTS,asan)'
	TSAN_OPTIONS=log_path=$(abspath $(SAN_DIR))/tsan.log \
	  sh -c '$(call SAN_TESTS,tsan)'
	@if ls $(SAN_DIR)/*.log* >/dev/null 2>&1; then echo "sanitizer reports in $(SAN_DIR)"; exit 1; fi
	@echo "no sanitizer reports"

# Mixed load on the desktop build for SOAK_SECONDS; fails on a leak or a
# lost install.
SOAK_SECONDS ?= 120
soak: $(HOST_BIN)
	python3 -I tests/soak.py ./$(HOST_BIN) $(SOAK_SECONDS)

# Fuzzes the string helpers (fuzz_util), the parsers of what a server sends
# (fuzz_http), whole exchanges of http.c with a server that sends anything
# (fuzz_client) and the Range header of a relay request (fuzz_range), each
# for FUZZ_SECONDS (needs LLVM's clang with libFuzzer).
FUZZ_SECONDS ?= 180
FUZZ_TARGETS ?= fuzz_util fuzz_http fuzz_client fuzz_range fuzz_title \
                fuzz_listing
FUZZ_CC      := $(dir $(LLVM_CONFIG))clang -g -O1 -fsanitize=fuzzer,address,undefined -Isrc
fuzz:
	@mkdir -p $(foreach t,$(FUZZ_TARGETS),$(BUILD)/fuzz/corpus-$(t))
	$(FUZZ_CC) -o $(BUILD)/fuzz/fuzz_util tests/fuzz/fuzz_util.c src/util.c src/json.c
	$(FUZZ_CC) -o $(BUILD)/fuzz/fuzz_http tests/fuzz/fuzz_http.c src/http_parse.c
	$(FUZZ_CC) -DBLEP_VERSION='"fuzz"' -o $(BUILD)/fuzz/fuzz_client tests/fuzz/fuzz_client.c \
	  src/http.c src/http_parse.c src/util.c src/json.c
	$(FUZZ_CC) -o $(BUILD)/fuzz/fuzz_range tests/fuzz/fuzz_range.c src/fast_parse.c
	$(FUZZ_CC) -o $(BUILD)/fuzz/fuzz_title tests/fuzz/fuzz_title.c src/title_parse.c \
	  src/json.c src/util.c
	$(FUZZ_CC) -o $(BUILD)/fuzz/fuzz_listing tests/fuzz/fuzz_listing.c src/listing.c \
	  src/json.c src/http_parse.c src/util.c
	cd $(BUILD)/fuzz && for t in $(FUZZ_TARGETS); do \
	  seeds=$(abspath tests/fuzz/seeds)/$$t; test -d $$seeds || seeds=; \
	  ./$$t -max_total_time=$(FUZZ_SECONDS) -max_len=8192 corpus-$$t $$seeds || exit 1; done

# Sends the ELF built by the last `make`; it does not rebuild.
send:
	@test -f $(ELF) || { echo "error: run make first"; exit 1; }
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

clean:
	rm -rf $(BUILD) $(ELF) $(HOST_BIN) $(HOST_BIN).dSYM

.PHONY: all host release version release-date test sanitize fuzz send clean soak check-vendored check-release
