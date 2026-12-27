GAME_DIR ?= $(HOME)/Library/Application Support/Steam/steamapps/common/TheLongDark
INSTALL_DIR = $(GAME_DIR)/AddonHost

CC = clang
CFLAGS = -arch arm64 -O2 -Wall -Wextra -Wno-unused-parameter -Ihost

ADDON_SRCS = $(wildcard addons/*/*.c)
ADDONS = $(patsubst addons/%,build/addons/%.dylib,$(patsubst %/,%,$(dir $(ADDON_SRCS))))

all: build/libtldhost.dylib $(ADDONS)

build/libtldhost.dylib: host/host.c host/tld_host.h
	@mkdir -p build
	$(CC) $(CFLAGS) -dynamiclib -o $@ host/host.c

# Addons leave host symbols unresolved; they only use the TldHost table.
.SECONDEXPANSION:
build/addons/%.dylib: $$(wildcard addons/$$*/*.c) host/tld_host.h
	@mkdir -p build/addons
	$(CC) $(CFLAGS) -dynamiclib -o $@ $(filter %.c,$^)

# Files are copied to a temporary name and renamed into place, so a running
# game keeps its already-loaded copy instead of crashing.
install: all
	@mkdir -p "$(INSTALL_DIR)/addons"
	@for f in build/libtldhost.dylib scripts/launch.sh scripts/import_saves.py; do \
		cp "$$f" "$(INSTALL_DIR)/.tmp-install" && mv -f "$(INSTALL_DIR)/.tmp-install" "$(INSTALL_DIR)/$$(basename $$f)"; \
	done
	@chmod +x "$(INSTALL_DIR)/launch.sh"
	@for f in addons/*/*-places.tsv; do \
		[ -f "$$f" ] || continue; \
		cp "$$f" "$(INSTALL_DIR)/.tmp-install" && mv -f "$(INSTALL_DIR)/.tmp-install" "$(INSTALL_DIR)/addons/$$(basename $$f)"; \
	done
	@for f in build/addons/*.dylib; do \
		[ -f "$$f" ] || continue; \
		cp "$$f" "$(INSTALL_DIR)/.tmp-install" && mv -f "$(INSTALL_DIR)/.tmp-install" "$(INSTALL_DIR)/addons/$$(basename $$f)"; \
	done
	@echo "Installed to $(INSTALL_DIR)"
	@echo "Steam Launch Options: \"$(INSTALL_DIR)/launch.sh\" %command%"

uninstall:
	rm -rf "$(INSTALL_DIR)"

run: install
	"$(INSTALL_DIR)/launch.sh"

clean:
	rm -rf build

.PHONY: all install uninstall run clean
