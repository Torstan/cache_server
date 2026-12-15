.PHONY: all init update update-jemalloc update-libco update-cpp_util clean status help configure build format lint test test-redis bench build-asan test-asan build-ubsan test-ubsan build-tsan test-tsan test-sanitizers spec-proof spec-chaos spec-fuzz spec-genmc spec-diff-redis

ASAN_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=0
UBSAN_OPTIONS ?= print_stacktrace=1:halt_on_error=1
TSAN_OPTIONS ?= halt_on_error=1:abort_on_error=0

all: build

init:
	@echo "Initializing and updating submodules..."
	git submodule update --init --recursive

update:
	@echo "Updating all submodules to latest..."
	git submodule update --remote --recursive

update-jemalloc:
	@echo "Updating jemalloc..."
	git submodule update --remote thirdparty/jemalloc

update-libco:
	@echo "Updating libco..."
	git submodule update --remote thirdparty/libco

update-cpp_util:
	@echo "Updating cpp_util..."
	git submodule update --remote thirdparty/cpp_util

configure:
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

build: configure
	cmake --build build -j

format:
	bash scripts/lint.sh format

lint: build
	bash scripts/lint.sh all build

test: build
	cd build && ctest --output-on-failure
	bash scripts/lint.sh all build

test-redis: build
	bash tests/redis/run_local_unit_tests.sh

build-asan:
	cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=asan
	cmake --build build-asan -j

test-asan: build-asan
	cd build-asan && ASAN_OPTIONS="$(ASAN_OPTIONS)" ctest --output-on-failure

build-ubsan:
	cmake -S . -B build-ubsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=ubsan
	cmake --build build-ubsan -j

test-ubsan: build-ubsan
	cd build-ubsan && UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure

build-tsan:
	cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=tsan
	cmake --build build-tsan -j

test-tsan: build-tsan
	cd build-tsan && TSAN_OPTIONS="$(TSAN_OPTIONS)" ctest --output-on-failure

test-sanitizers: test-asan test-ubsan test-tsan

bench: build
	./bench/run_single_worker_qps.sh

FUZZ_CXX ?= $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang++ ]; then echo /opt/homebrew/opt/llvm/bin/clang++; else echo clang++; fi)
FUZZ_TIME ?= 20

spec-proof:
	lean spec/lean/ReplSpec.lean

spec-chaos: configure
	cmake --build build -j --target repl_expire_chaos_test
	./build/repl_expire_chaos_test

spec-fuzz:
	$(FUZZ_CXX) -std=c++17 -O1 -g -fno-omit-frame-pointer \
		-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
		-Isrc -isystem thirdparty/cpp_util/redis/include \
		-isystem thirdparty/cpp_util/immutable_container/include \
		-isystem thirdparty/cpp_util/conn_util/include \
		tests/formal/fuzz_public_contracts.cpp \
		src/cache/binlog.cpp src/cache/ebr.cpp src/cache/hash_slot.cpp \
		src/command/command_dispatcher.cpp src/command/hash_cmd.cpp \
		src/command/key_cmd.cpp src/command/scan_cmd.cpp src/command/set_cmd.cpp \
		src/command/string_cmd.cpp src/command/zset_cmd.cpp \
		src/common/glob_match.cpp src/common/parse_utils.cpp \
		src/protocol/resp_codec.cpp src/repl/master_replicator.cpp \
		src/repl/repl_frame.cpp src/repl/slave_replicator.cpp \
		src/repl/snapshot_codec.cpp -pthread -o /tmp/cache_server_fuzz
	ASAN_OPTIONS="$(ASAN_OPTIONS)" UBSAN_OPTIONS="$(UBSAN_OPTIONS)" \
		/tmp/cache_server_fuzz -max_total_time=$(FUZZ_TIME) -print_final_stats=1
	rm -f /tmp/cache_server_fuzz

REDIS_DIFF_IMAGE ?= redis:7.0-alpine
REDIS_DIFF_STEPS ?= 3000

spec-genmc:
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --rc11 --disable-estimation /repo/tests/formal/genmc_ebr_slot_test.c
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --arm8 --disable-estimation /repo/tests/formal/genmc_ebr_slot_test.c

spec-diff-redis: build
	python3 -B tests/formal/diff_redis.py --server ./build/cache_server \
		--redis-image $(REDIS_DIFF_IMAGE) --steps $(REDIS_DIFF_STEPS)

clean:
	@echo "Removing build directories..."
	rm -rf build build-asan build-ubsan build-asan-ubsan build-tsan

status:
	@echo "Submodule status:"
	git submodule status

help:
	@echo "Available targets:"
	@echo "  make init"
	@echo "  make update"
	@echo "  make build"
	@echo "  make format"
	@echo "  make lint"
	@echo "  make test"
	@echo "  make test-asan"
	@echo "  make test-ubsan"
	@echo "  make test-tsan"
	@echo "  make test-sanitizers"
	@echo "  make test-redis"
	@echo "  make spec-proof"
	@echo "  make spec-chaos"
	@echo "  make spec-fuzz"
	@echo "  make spec-genmc"
	@echo "  make spec-diff-redis"
	@echo "  make bench"
	@echo "  make clean"
