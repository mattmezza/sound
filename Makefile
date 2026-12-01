CC ?= cc
PKG_CONFIG ?= pkg-config
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
BUILD ?= build
VERSION ?= 0.1.0-dev
PACKAGES = x11 freetype2 harfbuzz

CPPFLAGS += -D_POSIX_C_SOURCE=200809L -DCUI_HAS_TEXT=1 -Ivendor/cui/include \
            -Ivendor/cui/third_party/clay $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
CFLAGS ?= -O2
CFLAGS += -std=c11 -ffunction-sections -fdata-sections
LDFLAGS += -Wl,--gc-sections
ifeq ($(STATIC),1)
CPPFLAGS += -I$(PULSE_PREFIX)/include
LDFLAGS += -static
LDLIBS += -Wl,--start-group $(shell $(PKG_CONFIG) --static --libs $(PACKAGES)) \
          -L$(PULSE_PREFIX)/lib -lpulse -lpulsecommon-17.0 -lm -pthread -lstdc++ -Wl,--end-group
else
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags libpulse)
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES) libpulse) -lm
endif

APP = $(wildcard src/*.c)
CUI = $(wildcard vendor/cui/src/base/*.c vendor/cui/src/components/*.c vendor/cui/src/theme/*.c \
                 vendor/cui/src/core/*.c vendor/cui/src/text/*.c vendor/cui/src/effects/*.c \
                 vendor/cui/backends/software/*.c)
CUI := $(filter-out vendor/cui/src/text/cui_bidi.c,$(CUI))
OBJECTS = $(patsubst %.c,$(BUILD)/%.o,$(APP) $(CUI)) $(BUILD)/assets/embedded.o
WARNINGS = -Wall -Wextra -Wpedantic

.PHONY: all clean install release check
ifneq ($(filter clean,$(MAKECMDGOALS)),)
.NOTPARALLEL:
endif

all: $(BUILD)/sound

$(BUILD)/sound: $(OBJECTS) Makefile
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

$(BUILD)/src/main.o: CPPFLAGS += -DSOUND_VERSION='"$(VERSION)"'
$(BUILD)/src/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -MMD -MP -c $< -o $@

$(BUILD)/vendor/%.o: vendor/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/assets/embedded.o: assets/embedded.S assets/Geist-Regular.ttf assets/Geist-Medium.ttf \
                            assets/GeistMono-Regular.ttf assets/icons.alpha config.ini
	@mkdir -p $(@D)
	$(CC) -c $< -o $@

-include $(OBJECTS:.o=.d)

check: all
	xvfb-run -a -s '-screen 0 1280x900x24 -noreset' python3 tests/mixer.py "$(BUILD)/sound"

install: all
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(DATADIR)/sound" \
		"$(DESTDIR)$(DATADIR)/applications" "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps" \
		"$(DESTDIR)$(DATADIR)/systemd/user"
	install -m 755 "$(BUILD)/sound" "$(DESTDIR)$(BINDIR)/sound"
	install -m 644 config.ini LICENSE assets/*-LICENSE "$(DESTDIR)$(DATADIR)/sound/"
	install -m 644 vendor/cui/LICENSE "$(DESTDIR)$(DATADIR)/sound/CUI-LICENSE"
	install -m 644 vendor/cui/third_party/clay/LICENSE "$(DESTDIR)$(DATADIR)/sound/CLAY-LICENSE"
	install -m 644 vendor/cui/third_party/nanosvg/LICENSE "$(DESTDIR)$(DATADIR)/sound/NANOSVG-LICENSE"
	install -m 644 vendor/cui/third_party/unicode/17.0.0/LICENSE.txt "$(DESTDIR)$(DATADIR)/sound/UNICODE-LICENSE"
	install -m 644 assets/sound.desktop "$(DESTDIR)$(DATADIR)/applications/sound.desktop"
	install -m 644 assets/sound.svg "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/sound.svg"
	install -m 644 assets/sound-eq.service "$(DESTDIR)$(DATADIR)/systemd/user/sound-eq.service"

clean:
	rm -rf "$(BUILD)"

release: export name := $(name)
release:
	sh tools/release.sh
