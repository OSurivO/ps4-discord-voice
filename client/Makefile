# Discord PS4 reduced client — step 2 (login/gateway + native voice).
# Voice build goes to ../discord-ps4-client-voice.elf; the step-1
# ../discord-ps4-client.elf is never overwritten by this Makefile.
# Reuses PS5 client sources; adapted copies (data dir /data/discord-ps4)
# are generated under build/adapted, originals are never modified.
PS4_PAYLOAD_SDK ?= $(abspath ../toolchain/ps4-payload-sdk)
LLVM_CONFIG ?= /usr/bin/llvm-config-23
export PS4_PAYLOAD_SDK LLVM_CONFIG
export TMPDIR := $(abspath build/tmp)

PS5 := $(abspath ../../ps5-discord-watch/ps5-discord-ng)
PREFIX := $(abspath deps-prefix)
ORBIS_CC := $(PS4_PAYLOAD_SDK)/bin/orbis-clang
ORBIS_CXX := $(PS4_PAYLOAD_SDK)/bin/orbis-clang++

INCLUDES := -Icompat -Isrc -Ibuild/adapted -I$(PS5)/src -I$(PS5)/stream -I$(PREFIX)/include
CFLAGS := -std=c11 -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(INCLUDES)
CXXFLAGS := -std=c++17 -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(INCLUDES)

ADAPTED := build/adapted/stream_gw.cpp build/adapted/vault.c \
           build/adapted/language.c build/adapted/vault.h \
           build/adapted/language.h

CORE_C := $(PS5)/stream/stream_ws.c $(PS5)/stream/stream_dave.c \
          $(PS5)/stream/stream_rtp.c $(PS5)/stream/discord_ident.c \
          $(PS5)/src/remote_auth.c $(PS5)/src/qr_svg.c
LOCAL_C := src/main.c src/ps4_log.c src/ps4_stubs.c src/boringssl_shim.c src/ps4_audio.c
ADAPTED_C := build/adapted/vault.c build/adapted/language.c

OBJS := $(patsubst %.c,build/obj/%.o,$(notdir $(CORE_C) $(LOCAL_C) $(ADAPTED_C))) \
        build/obj/stream_gw.o build/obj/ps4_voice.o

STATIC_LIBS := $(PREFIX)/lib/libdave.a $(PREFIX)/lib/libmlspp.a \
               $(PREFIX)/lib/libhpke.a $(PREFIX)/lib/libbytes.a \
               $(PREFIX)/lib/libtls_syntax.a $(PREFIX)/lib/libopus.a \
               $(PREFIX)/lib/libssl.a $(PREFIX)/lib/libcrypto.a
LDLIBS := -Lbuild/stubs -lSceAudioOut -lSceAudioIn -lSceSysmodule -lSceNet -lSceNetCtl -lSceUserService -lkernel -lpthread

all: build/discord-ps4-client-voice.elf

build/tmp:
	mkdir -p $@

build/adapted/stream_gw.cpp: $(PS5)/stream/stream_gw.cpp tools/patch_gw_voice.py | build/tmp
	mkdir -p build/adapted
	sed -e 's|/data/discord-ng|/data/discord-ps4|g' \
	    -e 's|accedi prima con ps5-discord-ng|accedi prima con il login QR|' \
	    -e 's|https://ps5-discord-ng-icons.mcdoogledude.workers.dev||' $< > $@
	python3 tools/patch_gw_voice.py $@

build/adapted/%: $(PS5)/stream/% | build/tmp
	mkdir -p build/adapted
	sed -e 's|/data/discord-ng|/data/discord-ps4|g' \
	    -e 's|accedi prima con ps5-discord-ng|accedi prima con il login QR|' \
	    -e 's|https://ps5-discord-ng-icons.mcdoogledude.workers.dev||' $< > $@

build/adapted/%.c: $(PS5)/src/%.c | build/tmp
	mkdir -p build/adapted
	sed 's|/data/discord-ng|/data/discord-ps4|g' $< > $@

build/adapted/%.h: $(PS5)/src/%.h | build/tmp
	mkdir -p build/adapted
	sed 's|/data/discord-ng|/data/discord-ps4|g' $< > $@

build/obj/%.o: src/%.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

build/obj/vault.o: build/adapted/vault.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

build/obj/language.o: build/adapted/language.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

# stream_gw.cpp includes "vault.h"-style headers via src dir; adapted dir
# is first in INCLUDES so /data/discord-ps4 paths win.
build/obj/%.o: $(PS5)/stream/%.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

build/obj/%.o: $(PS5)/src/%.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

build/obj/%.o: build/adapted/%.c $(ADAPTED)
	mkdir -p build/obj
	$(ORBIS_CC) $(CFLAGS) -c $< -o $@

build/obj/stream_gw.o: build/adapted/stream_gw.cpp $(ADAPTED) src/ps4_voice.h
	mkdir -p build/obj
	$(ORBIS_CXX) $(CXXFLAGS) -c $< -o $@

build/obj/ps4_voice.o: src/ps4_voice.cpp src/ps4_voice.h src/ps4_audio.h
	mkdir -p build/obj
	$(ORBIS_CXX) $(CXXFLAGS) -c $< -o $@

build/stubs/libSceAudioOut.so: stubs/libSceAudioOut.c
	mkdir -p build/stubs
	$(ORBIS_CC) -shared -Wl,-soname,libSceAudioOut.sprx -o $@ $<

build/stubs/libSceAudioIn.so: stubs/libSceAudioIn.c
	mkdir -p build/stubs
	$(ORBIS_CC) -shared -Wl,-soname,libSceAudioIn.sprx -o $@ $<

build/stubs/libSceSysmodule.so: stubs/libSceSysmodule.c
	mkdir -p build/stubs
	$(ORBIS_CC) -shared -Wl,-soname,libSceSysmodule.sprx -o $@ $<

build/discord-ps4-client-voice.elf: $(OBJS) $(STATIC_LIBS) build/stubs/libSceAudioOut.so build/stubs/libSceAudioIn.so build/stubs/libSceSysmodule.so
	$(ORBIS_CXX) -Wl,--gc-sections -o $@ $(OBJS) -Wl,--start-group $(STATIC_LIBS) \
	    -Wl,--end-group $(LDLIBS)
	$(PS4_PAYLOAD_SDK)/bin/orbis-strip -o ../discord-ps4-client-voice.elf $@

host: build/client-host

build/client-host: src/main.c src/ps4_log.c tests/host_stubs.c
	mkdir -p build
	gcc -DPS4_HOST -std=c11 -Wall -Wextra -O2 -Isrc -I$(PS5)/src -I$(PS5)/stream \
	    -o $@ $^ -pthread

build/audio-test: tests/audio_test.c src/ps4_audio.c src/ps4_audio.h
	mkdir -p build
	gcc -std=c11 -Wall -Wextra -Werror -O2 -Isrc -o $@ tests/audio_test.c src/ps4_audio.c -lm

test-host: host build/audio-test
	./build/audio-test
	python3 tests/host_test.py

verify: build/discord-ps4-client-voice.elf
	file build/discord-ps4-client-voice.elf ../discord-ps4-client-voice.elf
	ls -l build/discord-ps4-client-voice.elf ../discord-ps4-client-voice.elf
	sha256sum build/discord-ps4-client-voice.elf ../discord-ps4-client-voice.elf
	readelf -d ../discord-ps4-client-voice.elf | grep NEEDED || true
	nm build/discord-ps4-client-voice.elf | grep -E ' T (main|stream_gw_start|remote_auth_start|ps4_voice_join|ps4_voice_leave|ps4_gw_send_voice_state)$$'

clean:
	rm -rf build/obj build/adapted build/stubs build/discord-ps4-client-voice.elf build/client-host build/audio-test

.PHONY: all host test-host verify clean
