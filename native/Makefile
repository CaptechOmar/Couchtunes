# Desktop build (for development):   make
# webOS build (needs the NDK):       make WEBOS=1 NDK=/path/to/arm-webos-linux-gnueabi_sdk-buildroot
OUT ?= build
SRC = src/main.cpp

ifdef WEBOS
  NDK  ?= $(HOME)/webos-ndk/arm-webos-linux-gnueabi_sdk-buildroot
  CXX  = $(NDK)/bin/arm-webos-linux-gnueabi-g++
  SYSROOT = $(NDK)/arm-webos-linux-gnueabi/sysroot
  CXXFLAGS += -DCOUCHTUNES_WEBOS -O2 -std=c++17 -Wall -I$(SYSROOT)/usr/include/SDL2 -I$(SYSROOT)/usr/include/freetype2 -I$(SYSROOT)/usr/include -I$(HB)/src
  LDFLAGS  += -static-libstdc++ -static-libgcc -Wl,-rpath-link,$(SYSROOT)/usr/lib
  LIBS = -lSDL2 -lSDL2_image -lSDL2_mixer -lcurl -lfreetype -lpthread
  HBOBJ = $(OUT)/harfbuzz.o
else
  CXXFLAGS += -O2 -std=c++17 -Wall $(shell pkg-config --cflags sdl2 SDL2_image SDL2_mixer libcurl freetype2 harfbuzz)
  LIBS = $(shell pkg-config --libs sdl2 SDL2_image SDL2_mixer libcurl freetype2 harfbuzz) -lpthread
  ifeq ($(OS),Windows_NT)
    LIBS += -ladvapi32
    WINRES = $(OUT)/res.o      # the exe's own icon
  endif
endif

HB ?= third_party/harfbuzz
$(OUT)/couchtunes-native: $(SRC) src/json.h src/shape.h $(HBOBJ) $(WINRES)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(SRC) $(HBOBJ) $(WINRES) -o $@ $(LDFLAGS) $(LIBS)

$(OUT)/res.o: res.rc assets/icon.ico
	@mkdir -p $(OUT)
	windres res.rc -O coff -o $@

$(OUT)/harfbuzz.o: $(HB)/src/harfbuzz.cc
	@mkdir -p $(OUT)
	$(CXX) -O2 -std=c++17 -DHAVE_FREETYPE -DHB_NO_MT -fno-exceptions -fno-rtti -I$(SYSROOT)/usr/include/freetype2 -I$(SYSROOT)/usr/include -c $< -o $@

clean:
	rm -rf $(OUT)
.PHONY: clean
