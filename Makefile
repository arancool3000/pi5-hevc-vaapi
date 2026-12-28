# make            builds rpihevc_drv_video.so        make install PREFIX=/usr   (LIBDIR below)
CC ?= gcc
CFLAGS ?= -O2 -mcpu=cortex-a76 -Wall
LIBDIR ?= $(shell pkg-config --variable=driverdir libva 2>/dev/null || echo /usr/lib/aarch64-linux-gnu/dri)
GLSLANG ?= glslangValidator
rpihevc_drv_video.so: src/rpihevc_drv_video.c src/shrink.c src/shrink.h src/shrink.vert.h src/shrink.frag.h src/wide.frag.h
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden src/rpihevc_drv_video.c src/shrink.c -o $@ -lpthread -ldl
# the compiled shaders are in the repository; this is only for people who change them
shaders:
	$(GLSLANG) -V --vn shrink_vert src/shrink.vert -o src/shrink.vert.h
	$(GLSLANG) -V --vn shrink_frag src/shrink.frag -o src/shrink.frag.h
	$(GLSLANG) -V --vn wide_frag src/wide.frag -o src/wide.frag.h
install: rpihevc_drv_video.so
	install -Dm755 $< $(DESTDIR)$(LIBDIR)/rpihevc_drv_video.so
clean:
	rm -f rpihevc_drv_video.so
.PHONY: shaders install clean test
test: tests/shrink_test
	./tests/shrink_test
tests/shrink_test: tests/shrink_test.c src/shrink.c src/shrink.h
	$(CC) $(CFLAGS) tests/shrink_test.c src/shrink.c -o $@ -lEGL -lGLESv2 -lgbm -lm -ldl -lpthread
