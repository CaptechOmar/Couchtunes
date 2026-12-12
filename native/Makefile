# Desktop build (for development):   make
# webOS build (needs the NDK):       make WEBOS=1 NDK=/path/to/arm-webos-linux-gnueabi_sdk-buildroot
OUT ?= build
SRC = src/main.cpp

ifdef WEBOS
  NDK  ?= $(HOME)/webos-ndk/arm-webos-linux-gnueabi_sdk-buildroot
  CXX  = $(NDK)/bin/arm-webos-linux-gnueabi-g++
  SYSROOT = $(NDK)/arm-webos-linux-gnueabi/sysroot
  CXXFLAGS += -O2 -std=c++17 -Wall -I$(SYSROOT)/usr/include/SDL2 -I$(SYSROOT)/usr/include
  LDFLAGS  += -static-libstdc++ -static-libgcc -Wl,-rpath-link,$(SYSROOT)/usr/lib
  LIBS = -lSDL2 -lSDL2_ttf -lSDL2_image -lSDL2_mixer -lcurl -lcrypto -lpthread
else
  CXXFLAGS += -O2 -std=c++17 -Wall $(shell pkg-config --cflags sdl2 SDL2_ttf SDL2_image SDL2_mixer libcurl openssl)
  LIBS = $(shell pkg-config --libs sdl2 SDL2_ttf SDL2_image SDL2_mixer libcurl openssl) -lpthread
endif

$(OUT)/couchtunes-native: $(SRC) src/json.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(SRC) -o $@ $(LDFLAGS) $(LIBS)

clean:
	rm -rf $(OUT)
.PHONY: clean
