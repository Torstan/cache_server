.PHONY: all init update update-jemalloc update-libco update-cpp_util clean status help configure build format lint test test-fast test-linux test-redis build-asan test-asan build-ubsan test-ubsan build-tsan test-tsan build-integer test-integer build-debug-stl test-debug-stl build-trap test-trap test-sanitizers spec-proof spec-chaos spec-chaos-asan spec-chaos-tsan spec-fuzz spec-genmc spec-diff-redis install-hooks

ASAN_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=0
ASAN_PURE_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=1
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

test-fast: build
	cd build && ctest --output-on-failure
	bash scripts/lint.sh all build

test-linux:
	bash scripts/test_linux_docker.sh

test:
	$(MAKE) test-fast
	$(MAKE) test-debug-stl
	$(MAKE) test-trap
	$(MAKE) spec-proof
	$(MAKE) spec-genmc
	$(MAKE) spec-chaos
	$(MAKE) test-sanitizers
	$(MAKE) spec-chaos-asan
	$(MAKE) spec-chaos-tsan
	$(MAKE) spec-fuzz
	@if [ "$$(uname -s)" != "Linux" ]; then \
		$(MAKE) test-linux; \
	fi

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

build-integer:
	cmake -S . -B build-integer -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=integer
	cmake --build build-integer -j

test-integer: build-integer
	cd build-integer && UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure

build-debug-stl:
	cmake -S . -B build-debug-stl -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_DEBUG_STL=ON
	cmake --build build-debug-stl -j --target cache_tests

test-debug-stl: build-debug-stl
	./build-debug-stl/cache_tests

build-trap:
	cmake -S . -B build-trap -DCMAKE_BUILD_TYPE=Release -DCACHE_SERVER_HARDEN=ON -DCACHE_SERVER_TRAP_UB=ON
	cmake --build build-trap -j

test-trap: build-trap
	cd build-trap && ctest --output-on-failure

test-sanitizers:
	$(MAKE) test-asan
	$(MAKE) test-ubsan
	$(MAKE) test-tsan
	@if $(CXX) --version 2>&1 | grep -qi clang; then \
		$(MAKE) test-integer; \
	else \
		echo "Skipping test-integer: compiler is not Clang."; \
	fi

FUZZ_CXX ?= $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang++ ]; then echo /opt/homebrew/opt/llvm/bin/clang++; else echo clang++; fi)
FUZZ_LDFLAGS ?= $(shell if [ "$(FUZZ_CXX)" = "/opt/homebrew/opt/llvm/bin/clang++" ] && [ -d /opt/homebrew/opt/llvm/lib/c++ ]; then echo "-L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++"; fi)
FUZZ_TIME ?= 20
FUZZ_SRCS := $(filter-out src/repl/replication_link.cpp,$(sort $(wildcard src/cache/*.cpp src/command/*.cpp src/common/*.cpp src/protocol/*.cpp src/repl/*.cpp)))

spec-proof:
	cd spec/lean && lean ReplSpec.lean

spec-chaos: configure
	cmake --build build -j --target repl_expire_chaos_test
	./build/repl_expire_chaos_test

spec-chaos-asan:
	cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=asan
	cmake --build build-asan -j --target repl_expire_chaos_test
	ASAN_OPTIONS="$(ASAN_PURE_OPTIONS)" ./build-asan/repl_expire_chaos_test

spec-chaos-tsan:
	cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=tsan
	cmake --build build-tsan -j --target repl_expire_chaos_test
	TSAN_OPTIONS="$(TSAN_OPTIONS)" ./build-tsan/repl_expire_chaos_test

spec-fuzz:
	$(FUZZ_CXX) -std=c++20 -O1 -g -fno-omit-frame-pointer \
		-fsanitize=fuzzer,address,undefined,integer -fno-sanitize-recover=all \
		-fsanitize-ignorelist=scripts/sanitizer_integer_ignorelist.txt \
		-Isrc -Itests -isystem thirdparty/cpp_util/redis/include \
		-isystem thirdparty/cpp_util/immutable_container/include \
		-isystem thirdparty/cpp_util/conn_util/include \
		tests/formal/fuzz_public_contracts.cpp $(FUZZ_SRCS) \
		$(FUZZ_LDFLAGS) -pthread -o /tmp/cache_server_fuzz
	ASAN_OPTIONS="$(ASAN_PURE_OPTIONS)" UBSAN_OPTIONS="$(UBSAN_OPTIONS)" \
		/tmp/cache_server_fuzz -max_total_time=$(FUZZ_TIME) -print_final_stats=1
	rm -f /tmp/cache_server_fuzz

REDIS_DIFF_IMAGE ?= redis:7.0-alpine
REDIS_DIFF_STEPS ?= 3000

spec-genmc:
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --rc11 --disable-estimation /repo/tests/formal/genmc_ebr_slot_test.c
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --arm8 --disable-estimation /repo/tests/formal/genmc_ebr_slot_test.c
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --rc11 --disable-estimation /repo/tests/formal/genmc_ebr_ring_test.c
	docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo" genmc/genmc \
		genmc --arm8 --disable-estimation /repo/tests/formal/genmc_ebr_ring_test.c

spec-diff-redis: build
	python3 -B tests/formal/diff_redis.py --server ./build/cache_server \
		--redis-image $(REDIS_DIFF_IMAGE) --steps $(REDIS_DIFF_STEPS)

install-hooks:
	chmod +x scripts/hooks/pre-commit
	git config core.hooksPath scripts/hooks
	@echo "Installed Git pre-commit hook via core.hooksPath=scripts/hooks (runs 'make test' before every commit)."

clean:
	@echo "Removing build directories..."
	rm -rf build build-asan build-ubsan build-asan-ubsan build-tsan build-integer build-debug-stl build-trap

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
	@echo "  make test            (mandatory full pre-commit gate)"
	@echo "  make test-fast       (Release Hardened CTest + lint)"
	@echo "  make test-linux      (Ubuntu 24.04 Docker full Linux gate)"
	@echo "  make test-asan"
	@echo "  make test-ubsan"
	@echo "  make test-tsan"
	@echo "  make test-integer"
	@echo "  make test-debug-stl"
	@echo "  make test-trap"
	@echo "  make test-sanitizers"
	@echo "  make test-redis"
	@echo "  make spec-proof"
	@echo "  make spec-chaos"
	@echo "  make spec-chaos-asan"
	@echo "  make spec-chaos-tsan"
	@echo "  make spec-fuzz"
	@echo "  make spec-genmc"
	@echo "  make spec-diff-redis"
	@echo "  make install-hooks"
	@echo "  make clean"
