# Acadia Instrumentation — top-level developer entry point (REQ §14).
#
# Builds in Docker by default (BUILD_IN_DOCKER=0 for host-native): a C++17 toolchain + CMake + protoc/grpc on the host is
# everything this repo needs to build and test. Binaries land in
# build-<PRESET>/ (build-host-debug/ by default) via the `host-debug` CMake
# preset.

PRESET       ?= host-debug
BUILD_DIR    := build-$(PRESET)

# Default build path is Docker (image from docker/Dockerfile = CI's package
# set), so a stock host needs only make + Docker and no sudo.
# BUILD_IN_DOCKER=0 runs the same commands with the host toolchain.
BUILD_IN_DOCKER ?= 1
DOCKER_IMAGE ?= acadia-instrumentation-build
DOCKER_TTY   := $(shell [ -t 0 ] && echo -t)
ifeq ($(BUILD_IN_DOCKER),1)
RUN       := docker run --rm -i $(DOCKER_TTY) -u $(shell id -u):$(shell id -g) -e HOME=/tmp \
             -v $(CURDIR):$(CURDIR) -w $(CURDIR) $(DOCKER_IMAGE)
IMAGE_DEP := docker-image
else
RUN       :=
IMAGE_DEP :=
endif

.DEFAULT_GOAL := help
.PHONY: setup docker-image docker-install help build test check-format format tidy clean version

help:
	@echo 'Acadia Instrumentation — make targets (host-native, PRESET=$(PRESET)):'
	@echo '  make setup         check Docker access (no sudo)'
	@echo '  make build         build (Docker by default) -> $(BUILD_DIR)/'
	@echo '  make test          build + run the test suite (ctest)'
	@echo '  make check-format  clang-format gate'
	@echo '  make format        apply .clang-format'
	@echo '  make tidy          clang-tidy (run-clang-tidy target)'
	@echo '  make version       print the project version (CONV-004)'
	@echo '  make clean         remove $(BUILD_DIR)/'
	@echo
	@echo 'Variables: PRESET (default host-debug; see CMakePresets.json for others)'

build: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) -j"$$(nproc)"

test: build
	$(RUN) ctest --preset $(PRESET) --output-on-failure

check-format: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target check-format

format: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target format

tidy: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target run-clang-tidy

version: ## Print the project version (CONV-004)
	@echo "$$(cat VERSION)"

clean:
	rm -rf $(BUILD_DIR)

docker-image: docker-install ## Build the build container (once; rebuilt when docker/Dockerfile or deps change)
	@docker image inspect $(DOCKER_IMAGE) >/dev/null 2>&1 || \
		docker build -t $(DOCKER_IMAGE) -f docker/Dockerfile .

# Host prerequisites. Never uses sudo: Docker must already be installed and
# the current user must be in the docker group. Everything else (buildx,
# emulation, toolchains) is fetched through Docker into $$HOME.
.PHONY: setup docker-install
setup: docker-install ## Prepare host: Docker access, buildx, emulation (no sudo)
	@docker buildx version >/dev/null 2>&1 || { \
		echo "Installing docker buildx plugin into $$HOME/.docker/cli-plugins..."; \
		mkdir -p "$$HOME/.docker/cli-plugins" && \
		c=$$(docker create docker/buildx-bin /buildx) && \
		docker cp "$$c:/buildx" "$$HOME/.docker/cli-plugins/docker-buildx" && \
		docker rm "$$c" >/dev/null; }
	@echo "Host is ready."

docker-install: ## Verify Docker is installed and usable without sudo
	@command -v docker >/dev/null 2>&1 || { echo "ERROR: Docker is not installed. Ask an admin to install it and add $$(id -un) to the docker group."; exit 1; }
	@docker info >/dev/null 2>&1 || { echo "ERROR: cannot reach the Docker daemon as $$(id -un). Add this user to the docker group."; exit 1; }

# Standard fleet targets: every repository exposes setup/build/test/lint.
.PHONY: lint
lint:
	@echo "Acadia-Instrumentation: not applicable: this repository has no lint step."

# Standard fleet target: run the same stages as .basecamp.yml locally.
.PHONY: ci
ci: ## Run the Basecamp pipeline stages locally (setup, build, test, lint)
	@./bootstrap.sh
