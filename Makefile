# make            builds rpihevc_drv_video.so        make install PREFIX=/usr   (LIBDIR below)
CC ?= gcc
CFLAGS ?= -O2 -mcpu=cortex-a76 -Wall
LIBDIR ?= $(shell pkg-config --variable=driverdir libva 2>/dev/null || echo /usr/lib/aarch64-linux-gnu/dri)
GLSLANG ?= glslangValidator
rpihevc_drv_video.so: src/rpihevc_drv_video.c src/shrink.c src/shrink.h src/shrink.vert.h src/shrink.frag.h src/whole.frag.h src/wide.frag.h
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden src/rpihevc_drv_video.c src/shrink.c -o $@ -lpthread -ldl
# the compiled shaders are in the repository; this is only for people who change them
shaders:
	$(GLSLANG) -V --vn shrink_vert src/shrink.vert -o src/shrink.vert.h
	$(GLSLANG) -V --vn shrink_frag src/shrink.frag -o src/shrink.frag.h
	$(GLSLANG) -V -DWHOLE --vn whole_frag src/shrink.frag -o src/whole.frag.h
	$(GLSLANG) -V --vn wide_frag src/wide.frag -o src/wide.frag.h
install: rpihevc_drv_video.so
	install -Dm755 $< $(DESTDIR)$(LIBDIR)/rpihevc_drv_video.so
clean:
	rm -rf rpihevc_drv_video.so tests/shrink_test tests/fuzz tests/checked
# broken video, with the address checker in the driver: make fuzz CLIP=some.mkv ROUNDS=200 SEED=1   (needs libavformat-dev)
SAN = -g -fsanitize=address,undefined -fno-omit-frame-pointer
fuzz: tests/fuzz tests/checked/rpihevc_drv_video.so
	LIBVA_DRIVERS_PATH=$(CURDIR)/tests/checked LIBVA_DRIVER_NAME=rpihevc RPIHEVC_QUIET=1 LIBVA_MESSAGING_LEVEL=0 ./tests/fuzz $(CLIP) $(or $(ROUNDS),200) $(or $(SEED),1)
tests/fuzz: tests/fuzz.c
	$(CC) $(CFLAGS) $(SAN) $< -o $@ -lavformat -lavcodec -lavutil -lva
tests/checked/rpihevc_drv_video.so: src/rpihevc_drv_video.c src/shrink.c src/shrink.h
	mkdir -p tests/checked
	$(CC) $(CFLAGS) $(SAN) -fPIC -shared -fvisibility=hidden src/rpihevc_drv_video.c src/shrink.c -o $@ -lpthread -ldl
.PHONY: shaders install clean test fuzz
test: tests/shrink_test
	./tests/shrink_test
tests/shrink_test: tests/shrink_test.c src/shrink.c src/shrink.h
	$(CC) $(CFLAGS) tests/shrink_test.c src/shrink.c -o $@ -lEGL -lGLESv2 -lgbm -lm -ldl -lpthread
