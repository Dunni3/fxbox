# Convenience targets. Works on the Mac and on the Pi.
#   make test      build and run unit tests
#   make profile   generate test signals and profile every preset
#   make webapp    run the web app on PORT, default 8080 (ENGINE=jack for a running fxengine)
#   make webapp-test  web app tests (needs fxrender, so builds first)
#   make pi-services  from the Mac: copy pi/ to the Pi and install the boot services
#                     (PI=user@host, PI_DIR=checkout on the Pi, ARGS=--restart etc.)

BUILD ?= build
PORT ?= 8080
ENGINE ?= fake
PI ?= ian@fxbox.local
PI_DIR ?= vibe-guitar
ARGS ?=

.PHONY: build test check signals profile webapp webapp-test pi-services clean

build:
	cmake -S . -B $(BUILD)
	cmake --build $(BUILD) -j

test: build
	ctest --test-dir $(BUILD) --output-on-failure

check: build
	./$(BUILD)/fxrender --check presets/*.json

signals:
	uv run fx-signals

profile: build signals
	uv run fx-profile

webapp: build
	uv run --extra webapp fx-web --port $(PORT) --fxrender $(BUILD)/fxrender --engine $(ENGINE)

webapp-test: build
	FX_FXRENDER=$(BUILD)/fxrender uv run --extra webapp pytest webapp/tests -q

# COPYFILE_DISABLE and --no-xattrs keep macOS's ._ files and xattr headers off the Pi.
# Never stops a running service unless ARGS=--restart; see pi/install-services.sh.
pi-services:
	COPYFILE_DISABLE=1 tar --no-xattrs -cf - pi | ssh $(PI) 'tar -xf - -C $(PI_DIR)'
	ssh $(PI) 'sudo bash $(PI_DIR)/pi/install-services.sh $(ARGS)'

clean:
	rm -rf $(BUILD)
