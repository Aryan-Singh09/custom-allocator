# Makefile for the custom memory allocator (C17, macOS arm64 / any POSIX).
#
#   make            build library, tests and benchmark
#   make test       build + run the unit test suite
#   make bench      build + run the throughput benchmark
#   make asan       build + run tests under AddressSanitizer + UBSan
#   make tsan       build + run tests under ThreadSanitizer
#   make clean      remove build artefacts
#
# Set NO_LIBTAP=1 to force the bundled tests/tap_lite.h instead of libtap.

# make predefines CC=cc, so `?=` would never apply; only override the default.
ifeq ($(origin CC),default)
CC       := clang
endif
STD      := -std=c17
WARN     := -Wall -Wextra -Wpedantic -Werror -Wshadow -Wstrict-prototypes
OPT      ?= -O2 -g
CPPFLAGS := -Iinclude
CFLAGS   := $(STD) $(WARN) $(OPT)
LDFLAGS  := -pthread

BUILD    := build
LIB_SRC  := src/allocator.c
TEST_SRC := tests/test_allocator.c
BENCH_SRC:= benchmarks/bench.c
HDRS     := include/allocator.h tests/tap_lite.h

# ---- libtap detection -------------------------------------------------------
ifndef NO_LIBTAP
TAP_PREFIX := $(firstword $(foreach p,/usr/local /opt/homebrew,\
                $(if $(wildcard $(p)/include/tap.h),$(p))))
endif
ifneq ($(TAP_PREFIX),)
TAP_CPPFLAGS := -DHAVE_LIBTAP -isystem $(TAP_PREFIX)/include
TAP_LIBS     := $(TAP_PREFIX)/lib/libtap.a
else
TAP_CPPFLAGS :=
TAP_LIBS     :=
endif

# ---- primary build ----------------------------------------------------------
.PHONY: all test bench asan tsan clean

all: $(BUILD)/liballocator.a $(BUILD)/test_allocator $(BUILD)/bench

$(BUILD):
	@mkdir -p $@

$(BUILD)/allocator.o: $(LIB_SRC) include/allocator.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/liballocator.a: $(BUILD)/allocator.o
	ar rcs $@ $^

$(BUILD)/test_allocator: $(TEST_SRC) $(BUILD)/liballocator.a $(HDRS)
	$(CC) $(CPPFLAGS) $(TAP_CPPFLAGS) $(CFLAGS) $< $(BUILD)/liballocator.a $(TAP_LIBS) $(LDFLAGS) -o $@

# Benchmarks are built with -DNDEBUG so internal asserts don't skew timings.
$(BUILD)/bench_allocator.o: $(LIB_SRC) include/allocator.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(STD) $(WARN) -O2 -DNDEBUG -c $< -o $@

$(BUILD)/bench: $(BENCH_SRC) $(BUILD)/bench_allocator.o
	$(CC) $(CPPFLAGS) $(STD) $(WARN) -O2 -DNDEBUG $^ $(LDFLAGS) -o $@

test: $(BUILD)/test_allocator
	./$(BUILD)/test_allocator

bench: $(BUILD)/bench
	./$(BUILD)/bench

# ---- sanitizer builds -------------------------------------------------------
SAN_OPT := -O1 -g -fno-omit-frame-pointer

$(BUILD)/asan/test_allocator: $(LIB_SRC) $(TEST_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(TAP_CPPFLAGS) $(STD) $(WARN) $(SAN_OPT) \
	    -fsanitize=address,undefined -fno-sanitize-recover=all \
	    $(LIB_SRC) $(TEST_SRC) $(TAP_LIBS) $(LDFLAGS) -o $@

$(BUILD)/tsan/test_allocator: $(LIB_SRC) $(TEST_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(TAP_CPPFLAGS) $(STD) $(WARN) $(SAN_OPT) \
	    -fsanitize=thread \
	    $(LIB_SRC) $(TEST_SRC) $(TAP_LIBS) $(LDFLAGS) -o $@

asan: $(BUILD)/asan/test_allocator
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	UBSAN_OPTIONS=print_stacktrace=1 ./$<

tsan: $(BUILD)/tsan/test_allocator
	TSAN_OPTIONS=halt_on_error=1 ./$<

clean:
	rm -rf $(BUILD)
