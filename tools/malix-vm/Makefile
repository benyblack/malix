TARGET       := ../../build/malix-vm
SRC          := main.swift ext2.swift
ENTITLEMENTS := entitlements.plist
SWIFTC       := xcrun swiftc
SWIFT_FLAGS  := -O -framework Virtualization -framework Foundation -framework AppKit

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC) $(ENTITLEMENTS)
	@mkdir -p $(dir $@)
	$(SWIFTC) $(SWIFT_FLAGS) $(SRC) -o $@
	codesign --force --sign - --entitlements $(ENTITLEMENTS) $@

clean:
	rm -f $(TARGET)
