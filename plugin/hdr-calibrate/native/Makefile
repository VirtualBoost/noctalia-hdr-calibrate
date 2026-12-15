# Builds umbriel-hdr-pattern into the plugin's bin/ directory, next to this
# native/ folder. service.luau runs `make -C native` when the service starts;
# make does nothing when the helper is already up to date.
BIN       := ../bin/umbriel-hdr-pattern
GEN       := ../bin/protocols
PROTOCOLS := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
SCANNER   := $(shell pkg-config --variable=wayland_scanner wayland-scanner)

CFLAGS  ?= -O2
CFLAGS  += -std=c17 -Wall -Wextra -I$(GEN)
CFLAGS  += $(shell pkg-config --cflags wayland-client libdisplay-info)
LDLIBS  += $(shell pkg-config --libs wayland-client libdisplay-info) -lm

XML := \
	$(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml \
	$(PROTOCOLS)/stable/viewporter/viewporter.xml \
	$(PROTOCOLS)/staging/fractional-scale/fractional-scale-v1.xml \
	$(PROTOCOLS)/staging/color-management/color-management-v1.xml \
	wlr-layer-shell-unstable-v1.xml

NAMES   := $(basename $(notdir $(XML)))
HEADERS := $(NAMES:%=$(GEN)/%-client-protocol.h)
CODE    := $(NAMES:%=$(GEN)/%-protocol.c)

all: $(BIN)

$(BIN): main.c font.c font.h $(HEADERS) $(CODE)
	$(CC) $(CFLAGS) -o $@ main.c font.c $(CODE) $(LDLIBS)

define protocol
$(GEN)/$(basename $(notdir $(1)))-client-protocol.h: $(1)
	@mkdir -p $(GEN)
	$(SCANNER) client-header $$< $$@
$(GEN)/$(basename $(notdir $(1)))-protocol.c: $(1)
	@mkdir -p $(GEN)
	$(SCANNER) private-code $$< $$@
endef
$(foreach xml,$(XML),$(eval $(call protocol,$(xml))))

clean:
	rm -rf ../bin

.PHONY: all clean
