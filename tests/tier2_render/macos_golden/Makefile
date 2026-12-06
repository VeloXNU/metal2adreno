METAL_STD ?= metal3.2
OUT_DIR ?= ./out
METALLIB_DIR ?= $(OUT_DIR)/metallibs

SHADERS := $(wildcard shaders/*.metal)
METALLIBS := $(patsubst shaders/%.metal,$(METALLIB_DIR)/%.metallib,$(SHADERS))

.PHONY: all clean run

all: $(OUT_DIR)/m2a_macos_golden $(METALLIBS)

$(METALLIB_DIR):
	mkdir -p $(METALLIB_DIR)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(METALLIB_DIR)/%.metallib: shaders/%.metal | $(METALLIB_DIR)
	xcrun -sdk iphoneos metal -std=$(METAL_STD) -c $< -o $(METALLIB_DIR)/$*.air
	xcrun -sdk iphoneos metallib $(METALLIB_DIR)/$*.air -o $@
	rm -f $(METALLIB_DIR)/$*.air

$(OUT_DIR)/m2a_macos_golden: m2a_macos_golden.m | $(OUT_DIR)
	xcrun -sdk macosx clang -fno-objc-arc -Wall -Wextra -Werror -O2 \
		-framework Metal -framework Foundation $< -o $@

run: all
	$(OUT_DIR)/m2a_macos_golden --metallib-dir $(METALLIB_DIR) --out-dir $(OUT_DIR)/goldens

clean:
	rm -rf $(OUT_DIR)
