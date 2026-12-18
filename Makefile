CXX ?= g++
CXXFLAGS ?= -shared -fPIC -O2 -std=c++23 $(shell pkg-config --cflags hyprland)
TARGET = hypr-niri-scroll.so
INSTALL_DIR ?= $(HOME)/.local/share/hypr-niri-scroll

all: $(TARGET)

$(TARGET): main.cpp
	$(CXX) $(CXXFLAGS) $< -o $@

install: $(TARGET)
	@dir="$(INSTALL_DIR)/$$(date +%Y%m%d-%H%M%S)"; \
	mkdir -p "$$dir" "$(HOME)/.local/bin"; \
	cp $(TARGET) "$$dir/$(TARGET)"; \
	ln -sfn "$$dir/$(TARGET)" "$(INSTALL_DIR)/current.so"; \
	install -m 755 scripts/niri-scroll-load "$(HOME)/.local/bin/niri-scroll-load"; \
	install -m 755 scripts/niri-scroll-rebuild "$(HOME)/.local/bin/niri-scroll-rebuild"

reload: install
	@old=$$(hyprctl plugin list -j | python -c 'import json,sys; ps=[p["name"] for p in json.load(sys.stdin) if p["name"]=="hypr-niri-scroll"]; print(ps[0] if ps else "")'); \
	hyprctl plugin load "$$(readlink -f "$(INSTALL_DIR)/current.so")"

clean:
	rm -f $(TARGET)

.PHONY: all install reload clean
