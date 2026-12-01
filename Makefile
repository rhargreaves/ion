PYTEST_ARGS=
#PYTEST_ARGS=--log-cli-level=DEBUG
PYTEST_ARGS=-v
CERT_PEM=cert.pem
KEY_PEM=key.pem
BUILD_SUFFIX?=make
BUILD_DIR=build/$(BUILD_SUFFIX)
export BUILD_DIR
BUILD_TYPE ?= RelWithDebInfo
SERVER_PORT=8443
LOG_LEVEL=info
TTY_ARG := $(shell [ -t 0 ] && echo "-t")
GIT_SHA ?= $(shell git rev-parse --short HEAD 2>/dev/null)
ION_WASM?=0
export ION_WASM
export GIT_SHA
export ION_PATH=$(BUILD_DIR)/app/ion-server
export ION_TLS_CERT_PATH=cert.pem
export ION_TLS_KEY_PATH=key.pem
export SSLKEYLOGFILE=/tmp/ion-tls-keys.log
export CC=clang
export CXX=clang++

ifeq ($(BUILD_TYPE),Debug)
  VCPKG_BUILD_TYPE = debug
else
  VCPKG_BUILD_TYPE = release
endif

export VCPKG_BUILD_TYPE

GIT_LS := git -c safe.directory='*' ls-files

SRC_FILES := $(shell $(GIT_LS) \
	'lib/**/*.cpp' 'lib/**/*.h' 'app/**/*.cpp' \
	'app/**/*.h' 'wasm/**/*.cpp' 'wasm/**/*.h' \
	'test/**/*.cpp' 'test/**/*.h')

# clang-tidy needs a compile command, which only exists for translation units.
# Headers are checked through the .cpp that include them.
TIDY_FILES := $(shell $(GIT_LS) \
	'lib/**/*.cpp' 'app/**/*.cpp' 'wasm/**/*.cpp' 'test/**/*.cpp')

format-check:
	clang-format --dry-run --Werror $(SRC_FILES)
.PHONY: format-check

format:
	clang-format -i $(SRC_FILES)
.PHONY: format

tidy:
	clang-tidy -p $(BUILD_DIR) $(TIDY_FILES)
.PHONY: tidy

tidy-fix:
	clang-tidy --fix-errors -p $(BUILD_DIR) $(TIDY_FILES)
.PHONY: tidy-fix

lint: format-check tidy
.PHONY: lint

build: check-vcpkg
	cmake -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) -S . -B $(BUILD_DIR) \
		-DION_WASM=$(ION_WASM) \
		-DVCPKG_BUILD_TYPE=$(VCPKG_BUILD_TYPE) \
		-DCMAKE_TOOLCHAIN_FILE=$(VCPKG_ROOT)/scripts/buildsystems/vcpkg.cmake
	cmake --build $(BUILD_DIR) --parallel
.PHONY: build

wasm:
	emcmake cmake -S . -B build/wasm -DION_WASM=$(ION_WASM) -DCMAKE_BUILD_TYPE=Release
	cmake --build build/wasm --target ion_wasm --parallel
.PHONY: wasm

worker-run:
	make -C worker run ION_WASM=$(ION_WASM)
.PHONY: worker-run

build-scratch-root-dir:
	./build-scratch-root.sh
.PHONY: build-scratch-root-dir

bootstrap-vcpkg:
	@if [ ! -f $(VCPKG_ROOT)/vcpkg ]; then \
		git clone https://github.com/microsoft/vcpkg.git $(VCPKG_ROOT); \
		$(VCPKG_ROOT)/bootstrap-vcpkg.sh -disableMetrics; \
	fi
.PHONY: bootstrap-vcpkg

test: test-unit test-integration test-system
.PHONY: test

test-unit:
	$(BUILD_DIR)/test/unit/unit-test
.PHONY: test-unit

test-integration: $(CERT_PEM) $(KEY_PEM)
	$(BUILD_DIR)/test/integration/int-test
.PHONY: test-integration

test-system: $(CERT_PEM) $(KEY_PEM)
	pip3 install -q -r test/system/requirements.txt
	PYTHONPATH=test/system python3 -m pytest test/system/ $(PYTEST_ARGS)
.PHONY: test-system

test-h2spec:
	./test/system/test_h2spec.sh
PHONY: test-h2spec

run: $(CERT_PEM) $(KEY_PEM)
	$(ION_PATH) -p $(SERVER_PORT) \
		-l $(LOG_LEVEL) \
		--under-test \
		$(ARGS)
.PHONY: run

benchmark:
	h2load https://localhost:$(SERVER_PORT)/_tests/ok -n 10000 -c 10 -t 8
.PHONY: benchmark

clean:
	-rm -rf $(BUILD_DIR) $(CERT_PEM) $(KEY_PEM)
.PHONY: clean

$(CERT_PEM) $(KEY_PEM):
	openssl req -x509 -newkey rsa:4096 \
		-keyout $(KEY_PEM) \
		-out $(CERT_PEM) \
		-days 365 \
		-nodes -subj "/CN=localhost"

build-docker-app:
	docker build -f app.Dockerfile \
		-t ion-app $(BUILD_DIR)/scratch-root
.PHONY: build-docker-app

run-docker-app:
	docker run \
		-p $(SERVER_PORT):$(SERVER_PORT) \
		-v $(PWD)/$(CERT_PEM):/certs/$(CERT_PEM):ro \
		-v $(PWD)/$(KEY_PEM):/certs/$(KEY_PEM):ro \
		-e ION_TLS_CERT_PATH=/certs/$(CERT_PEM) \
		-e ION_TLS_KEY_PATH=/certs/$(KEY_PEM) \
		-it ion-app \
		$(ARGS)
.PHONY: run-docker-app

build-ci:
	docker build -f build.Dockerfile -t ion .
	docker run \
		-e CC \
		-e CXX \
		-e BUILD_SUFFIX=docker \
		-e BUILD_TYPE=$(BUILD_TYPE) \
		-e GIT_SHA=$(GIT_SHA) \
		-e VCPKG_ROOT=/vcpkg \
		-e VCPKG_BINARY_SOURCES="clear;files,/vcpkg-binary-cache,readwrite" \
		-e ACTIONS_CACHE_URL \
		-e ACTIONS_RUNTIME_TOKEN \
		-e RUNVCPKG_VCPKG_ROOT=/vcpkg \
		-e RUNVCPKG_VCPKG_ROOT_OUT=/vcpkg \
		-w /workspace \
		-v $(PWD):/workspace \
		-v $(VCPKG_ROOT):/vcpkg \
		-v $(PWD)/vcpkg-binary-cache:/vcpkg-binary-cache \
		-i $(TTY_ARG) \
		ion \
		make build test lint build-scratch-root-dir
.PHONY: build-ci

build-and-test-in-docker:
	docker build -f build.Dockerfile -t ion .
	docker run \
		-e CC \
		-e CXX \
		-e BUILD_SUFFIX=docker \
		-e BUILD_TYPE=$(BUILD_TYPE) \
		-e GIT_SHA=$(GIT_SHA) \
		-e VCPKG_ROOT=/workspace/build/docker/vcpkg-root \
		-w /workspace \
		-v $(PWD):/workspace \
		-i $(TTY_ARG) \
		ion \
		make bootstrap-vcpkg build test lint build-scratch-root-dir
.PHONY: build-and-test-in-docker

check-vcpkg:
ifndef VCPKG_ROOT
	$(error VCPKG_ROOT is not set. Set it to a bootstrapped vcpkg repo directory.)
endif
.PHONY: check-vcpkg
