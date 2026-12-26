SWIFTC ?= swiftc
BUILD_DIR := build
MAC_BRIDGE := $(BUILD_DIR)/macdisplay-wayland

.PHONY: all clean
all: $(MAC_BRIDGE)

$(MAC_BRIDGE): mac/Bridge.swift
	mkdir -p $(BUILD_DIR)
	$(SWIFTC) -O $< -o $@

clean:
	rm -f $(MAC_BRIDGE)
