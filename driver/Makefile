CC = clang
CFLAGS = -Wall -Wextra -O2 -arch arm64

BUNDLE = build/TASCAM_US122mkII.driver
BUNDLE_BIN = $(BUNDLE)/Contents/MacOS/TASCAM_US122mkII
DAEMON = build/us122mkii_daemon

all: $(BUNDLE_BIN) $(DAEMON)

$(BUNDLE_BIN): TASCAM_US122mkII_HAL.c us122_shm.h Info.plist
	mkdir -p $(BUNDLE)/Contents/MacOS
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	$(CC) $(CFLAGS) -bundle -o $(BUNDLE_BIN) TASCAM_US122mkII_HAL.c \
		-framework CoreAudio -framework CoreFoundation -lm
	codesign --force --deep --sign - $(BUNDLE)

$(DAEMON): us122mkii_daemon.c us122_shm.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $(DAEMON) us122mkii_daemon.c \
		-framework IOKit -framework CoreFoundation -lpthread
	codesign --force --sign - $(DAEMON)

clean:
	rm -rf build
