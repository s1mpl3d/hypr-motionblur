# everything goes under share/vulkan: XylarBlox's sandbox hides the rest of $HOME
DATADIR ?= $(HOME)/.local/share
CXXFLAGS ?= -O2 -Wall -Wextra -Wno-missing-field-initializers
SHADERS = luma4 luma16 flow16 flow4 blur

all: out/libVkLayer_motionblur.so out/VkLayer_motionblur.json

out/shaders.h: $(SHADERS:%=shaders/%.comp) shaders/common.glsl
	mkdir -p out
	: > $@
	for s in $(SHADERS); do glslangValidator -V --vn $${s}_spv -o out/$$s.h shaders/$$s.comp && cat out/$$s.h >> $@ || exit 1; done

out/libVkLayer_motionblur.so: src/layer.cpp out/shaders.h
	$(CXX) $(CXXFLAGS) -std=c++20 -shared -fPIC -fvisibility=hidden -Iout $< -o $@

out/VkLayer_motionblur.json: VkLayer_motionblur.json.in
	mkdir -p out
	sed 's|@LIB@|./libVkLayer_motionblur.so|' $< > $@

install: all
	install -Dm755 out/libVkLayer_motionblur.so $(DATADIR)/vulkan/motionblur/libVkLayer_motionblur.so
	mkdir -p $(DATADIR)/vulkan/implicit_layer.d
	sed 's|@LIB@|$(DATADIR)/vulkan/motionblur/libVkLayer_motionblur.so|' VkLayer_motionblur.json.in > $(DATADIR)/vulkan/implicit_layer.d/VkLayer_motionblur.json

uninstall:
	rm -rf $(DATADIR)/vulkan/motionblur
	rm -f $(DATADIR)/vulkan/implicit_layer.d/VkLayer_motionblur.json

out/test: test/test.cpp
	mkdir -p out
	$(CXX) $(CXXFLAGS) -std=c++20 $< -o $@ -lvulkan

# needs a driver with VK_EXT_headless_surface (e.g. lavapipe)
test: all out/test
	$(MAKE) install DATADIR=$(CURDIR)/out/share
	XDG_DATA_HOME=$(CURDIR)/out/share MOTIONBLUR=1 MOTIONBLUR_STRENGTH=4 out/test bgra
	XDG_DATA_HOME=$(CURDIR)/out/share MOTIONBLUR=1 MOTIONBLUR_STRENGTH=4 out/test rgba

clean:
	rm -rf out

.PHONY: all install uninstall test clean
