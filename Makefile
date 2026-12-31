.PHONY: all init update update-jemalloc update-libco update-cpp_util clean status help configure build format lint test test-fast test-linux test-redis build-asan test-asan build-ubsan test-ubsan build-asan-ubsan test-asan-ubsan build-tsan test-tsan build-integer test-integer build-debug-stl test-debug-stl build-trap test-trap test-sanitizers build-cov coverage spec-proof spec-chaos spec-chaos-asan spec-chaos-asan-ubsan spec-chaos-tsan build-fuzz spec-fuzz spec-genmc spec-diff-redis install-hooks

ASAN_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=0
ASAN_PURE_OPTIONS ?= halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=1
UBSAN_OPTIONS ?= print_stacktrace=1:halt_on_error=1
TSAN_OPTIONS ?= halt_on_error=1:abort_on_error=0

BUILD_JOBS ?= $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)
CTEST_JOBS ?= $(BUILD_JOBS)
CMAKE_GEN := $(shell command -v ninja >/dev/null 2>&1 && echo -G Ninja)

define ensure_cmake
	@if [ ! -f "$(1)/CMakeCache.txt" ]; then \
		cmake $(CMAKE_GEN) -S . -B "$(1)" $(2); \
	fi
endef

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
	cmake $(if $(wildcard build/CMakeCache.txt),,$(CMAKE_GEN)) -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

build:
	$(call ensure_cmake,build,-DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)
	cmake --build build -j $(BUILD_JOBS)

format:
	bash scripts/lint.sh format

lint: build
	bash scripts/lint.sh all build

test-fast: build
	cd build && ctest --output-on-failure -j $(CTEST_JOBS)
	bash scripts/lint.sh all build

test-linux:
	bash scripts/test_linux_docker.sh

test:
	python3 -B scripts/run_test_gate.py --mode=host

test-redis: build
	bash tests/redis/run_local_unit_tests.sh

build-asan:
	$(call ensure_cmake,build-asan,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=asan)
	cmake --build build-asan -j $(BUILD_JOBS) --target all repl_expire_chaos_test

test-asan: build-asan
	cd build-asan && ASAN_OPTIONS="$(ASAN_OPTIONS)" ctest --output-on-failure -j $(CTEST_JOBS)

build-ubsan:
	$(call ensure_cmake,build-ubsan,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=ubsan)
	cmake --build build-ubsan -j $(BUILD_JOBS)

test-ubsan: build-ubsan
	cd build-ubsan && UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure -j $(CTEST_JOBS)

build-asan-ubsan:
	$(call ensure_cmake,build-asan-ubsan,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=asan_ubsan)
	cmake --build build-asan-ubsan -j $(BUILD_JOBS) --target all repl_expire_chaos_test

test-asan-ubsan: build-asan-ubsan
	cd build-asan-ubsan && ASAN_OPTIONS="$(ASAN_OPTIONS)" UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure -j $(CTEST_JOBS)

build-tsan:
	$(call ensure_cmake,build-tsan,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=tsan)
	cmake --build build-tsan -j $(BUILD_JOBS) --target all repl_expire_chaos_test

test-tsan: build-tsan
	cd build-tsan && TSAN_OPTIONS="$(TSAN_OPTIONS)" ctest --output-on-failure -j $(CTEST_JOBS)

build-integer:
	$(call ensure_cmake,build-integer,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_SANITIZER=integer)
	cmake --build build-integer -j $(BUILD_JOBS)

test-integer: build-integer
	cd build-integer && UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ctest --output-on-failure -j $(CTEST_JOBS)

build-debug-stl:
	$(call ensure_cmake,build-debug-stl,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_DEBUG_STL=ON)
	cmake --build build-debug-stl -j $(BUILD_JOBS) --target cache_tests

test-debug-stl: build-debug-stl
	./build-debug-stl/cache_tests

build-trap:
	$(call ensure_cmake,build-trap,-DCMAKE_BUILD_TYPE=Release -DCACHE_SERVER_HARDEN=ON -DCACHE_SERVER_TRAP_UB=ON)
	cmake --build build-trap -j $(BUILD_JOBS)

test-trap: build-trap
	cd build-trap && ctest --output-on-failure -j $(CTEST_JOBS)

build-cov:
	$(call ensure_cmake,build-cov,-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCACHE_SERVER_HARDEN=OFF -DCACHE_SERVER_COVERAGE=ON)
	cmake --build build-cov -j $(BUILD_JOBS)

coverage: build-cov
	@bash -euo pipefail -c '\
		CXX_DIR="$$(dirname "$$(sed -n "s/^CMAKE_CXX_COMPILER:FILEPATH=//p" build-cov/CMakeCache.txt | head -n 1)" 2>/dev/null || true)"; \
		find_tool() { \
			local name="$$1" env_val="$$2"; \
			if [ -n "$$env_val" ] && [ -x "$$env_val" ]; then printf "%s\n" "$$env_val"; return 0; fi; \
			for cand in \
				"$${CXX_DIR:+$$CXX_DIR/$$name}" \
				"$$(xcrun -f "$$name" 2>/dev/null || true)" \
				"$$(command -v "$$name" 2>/dev/null || true)" \
				"/opt/homebrew/opt/llvm/bin/$$name" \
				"/usr/local/opt/llvm/bin/$$name"; do \
				if [ -n "$$cand" ] && [ -x "$$cand" ]; then \
					printf "%s\n" "$$cand"; return 0; \
				fi; \
			done; \
			echo "Error: $$name not found." >&2; return 1; \
		}; \
		PROFDATA=$$(find_tool llvm-profdata "$${LLVM_PROFDATA:-}"); \
		LLVM_COV=$$(find_tool llvm-cov "$${LLVM_COV:-}"); \
		rm -rf build-cov/prof build-cov/merged.profdata build-cov/coverage.txt; \
		mkdir -p build-cov/prof; \
		(cd build-cov && LLVM_PROFILE_FILE="$(CURDIR)/build-cov/prof/%c%p-%m.profraw" \
			ctest --output-on-failure -j $(CTEST_JOBS)); \
		"$$PROFDATA" merge -sparse build-cov/prof/*.profraw -o build-cov/merged.profdata; \
		BINS=(build-cov/cache_tests build-cov/cache_server build-cov/server_lifecycle_test); \
		OBJ_ARGS=(); \
		for b in "$${BINS[@]:1}"; do OBJ_ARGS+=(-object "$$b"); done; \
		"$$LLVM_COV" report "$${BINS[0]}" "$${OBJ_ARGS[@]}" \
			-instr-profile=build-cov/merged.profdata \
			-ignore-filename-regex="(thirdparty/|tests/)" \
			| tee build-cov/coverage.txt; \
		echo "Saved coverage report to build-cov/coverage.txt"'

test-sanitizers:
	$(MAKE) test-asan-ubsan
	$(MAKE) test-tsan
	@if $(CXX) --version 2>&1 | grep -qi clang; then \
		$(MAKE) test-integer; \
	else \
		echo "Skipping test-integer: compiler is not Clang."; \
	fi

FUZZ_CXX ?= $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang++ ]; then echo /opt/homebrew/opt/llvm/bin/clang++; else echo clang++; fi)
FUZZ_LDFLAGS ?= $(shell if [ "$(FUZZ_CXX)" = "/opt/homebrew/opt/llvm/bin/clang++" ] && [ -d /opt/homebrew/opt/llvm/lib/c++ ]; then echo "-L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++"; fi)
FUZZ_TIME ?= 20
FUZZ_SRCS := $(filter-out src/repl/replication_link.cpp src/repl/master_replication_worker.cpp,$(sort $(wildcard src/cache/*.cpp src/command/*.cpp src/common/*.cpp src/protocol/*.cpp src/repl/*.cpp)))
FUZZ_BUILD_DIR := build-fuzz
FUZZ_BIN := $(FUZZ_BUILD_DIR)/cache_server_fuzz
FUZZ_ALL_SRCS := tests/formal/fuzz_public_contracts.cpp $(FUZZ_SRCS)
FUZZ_OBJS := $(patsubst %.cpp,$(FUZZ_BUILD_DIR)/obj/%.o,$(FUZZ_ALL_SRCS))
FUZZ_DEPS := $(FUZZ_OBJS:.o=.d)
FUZZ_CXXFLAGS := -std=c++20 -O1 -g -fno-omit-frame-pointer \
	-fsanitize=fuzzer,address,undefined,integer -fno-sanitize-recover=all \
	-fsanitize-ignorelist=scripts/sanitizer_integer_ignorelist.txt \
	-Isrc -Itests -isystem thirdparty/cpp_util/redis/include \
	-isystem thirdparty/cpp_util/immutable_container/include \
	-isystem thirdparty/cpp_util/conn_util/include

$(FUZZ_BUILD_DIR)/obj/%.o: %.cpp scripts/sanitizer_integer_ignorelist.txt
	@mkdir -p $(dir $@)
	$(FUZZ_CXX) $(FUZZ_CXXFLAGS) -MMD -MP -MF $(@:.o=.d) -c $< -o $@

$(FUZZ_BIN): $(FUZZ_OBJS)
	@mkdir -p $(dir $@)
	$(FUZZ_CXX) $(FUZZ_CXXFLAGS) $(FUZZ_OBJS) $(FUZZ_LDFLAGS) -pthread -o $@

-include $(FUZZ_DEPS)

build-fuzz:
	$(MAKE) -j $(BUILD_JOBS) $(FUZZ_BIN)

spec-proof:
	cd spec/lean && lean ReplSpec.lean

spec-chaos:
	$(call ensure_cmake,build,-DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)
	cmake --build build -j $(BUILD_JOBS) --target repl_expire_chaos_test
	./build/repl_expire_chaos_test

spec-chaos-asan: build-asan
	ASAN_OPTIONS="$(ASAN_PURE_OPTIONS)" ./build-asan/repl_expire_chaos_test

spec-chaos-asan-ubsan: build-asan-ubsan
	ASAN_OPTIONS="$(ASAN_PURE_OPTIONS)" UBSAN_OPTIONS="$(UBSAN_OPTIONS)" ./build-asan-ubsan/repl_expire_chaos_test

spec-chaos-tsan: build-tsan
	TSAN_OPTIONS="$(TSAN_OPTIONS)" ./build-tsan/repl_expire_chaos_test

FUZZ_CORPUS_DIR := tests/formal/fuzz_corpus

spec-fuzz: build-fuzz
	@bash -euo pipefail -c '\
		work=$$(mktemp -d "$${TMPDIR:-/tmp}/cache_server_fuzz_work.XXXXXX"); \
		trap "rm -rf \"$$work\"" EXIT; \
		ASAN_OPTIONS="$(ASAN_PURE_OPTIONS)" UBSAN_OPTIONS="$(UBSAN_OPTIONS)" \
			$(FUZZ_BIN) -max_total_time=$(FUZZ_TIME) -print_final_stats=1 \
			"$$work" "$(FUZZ_CORPUS_DIR)"'

REDIS_DIFF_IMAGE ?= redis:7.0-alpine
REDIS_DIFF_STEPS ?= 3000

spec-genmc:
	@bash -euo pipefail -c '\
		pids=(); labels=(); logs=(); \
		tmp=$$(mktemp -d "$${TMPDIR:-/tmp}/cache_server_genmc.XXXXXX"); \
		trap "rm -rf \"$$tmp\"" EXIT; \
		run_one() { \
			local label="$$1" model="$$2" file="$$3"; \
			local log="$$tmp/$$label.log"; \
			docker run --rm --platform linux/amd64 -v "$(CURDIR):/repo:ro" genmc/genmc \
				genmc "$$model" --disable-estimation "/repo/$$file" >"$$log" 2>&1 & \
			pids+=($$!); labels+=("$$label"); logs+=("$$log"); \
		}; \
		run_one slot-rc11 --rc11 tests/formal/genmc_ebr_slot_test.c; \
		run_one slot-arm8 --arm8 tests/formal/genmc_ebr_slot_test.c; \
		run_one ring-rc11 --rc11 tests/formal/genmc_ebr_ring_test.c; \
		run_one ring-arm8 --arm8 tests/formal/genmc_ebr_ring_test.c; \
		rc=0; \
		for i in "$${!pids[@]}"; do \
			if ! wait "$${pids[$$i]}"; then \
				echo "=== FAIL [spec-genmc: $${labels[$$i]}] ===" >&2; \
				cat "$${logs[$$i]}" >&2; \
				rc=1; \
			fi; \
		done; \
		exit $$rc'

spec-diff-redis: build
	python3 -B tests/formal/diff_redis.py --server ./build/cache_server \
		--redis-image $(REDIS_DIFF_IMAGE) --steps $(REDIS_DIFF_STEPS)

install-hooks:
	chmod +x scripts/hooks/pre-commit
	git config core.hooksPath scripts/hooks
	@echo "Installed Git pre-commit hook via core.hooksPath=scripts/hooks (runs 'make test' before every commit)."

clean:
	@echo "Removing build directories..."
	rm -rf build build-asan build-ubsan build-asan-ubsan build-tsan build-integer build-debug-stl build-trap build-fuzz build-cov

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
	@echo "  make test              (mandatory full pre-commit gate, staged parallel)"
	@echo "  make test-fast         (Release Hardened CTest + lint)"
	@echo "  make test-linux        (Ubuntu 24.04 Docker full Linux gate)"
	@echo "  make test-asan-ubsan"
	@echo "  make test-asan"
	@echo "  make test-ubsan"
	@echo "  make test-tsan"
	@echo "  make test-integer"
	@echo "  make test-debug-stl"
	@echo "  make test-trap"
	@echo "  make test-sanitizers"
	@echo "  make coverage          (Clang llvm-cov coverage snapshot in build-cov/)"
	@echo "  make test-redis"
	@echo "  make spec-proof"
	@echo "  make spec-chaos"
	@echo "  make spec-chaos-asan-ubsan"
	@echo "  make spec-chaos-asan"
	@echo "  make spec-chaos-tsan"
	@echo "  make spec-fuzz"
	@echo "  make spec-genmc"
	@echo "  make spec-diff-redis"
	@echo "  make install-hooks"
	@echo "  make clean"
