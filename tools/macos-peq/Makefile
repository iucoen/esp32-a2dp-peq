APP = build/PEQ Remote.app
SWIFTC = xcrun swiftc
FLAGS = -swift-version 5 -O -warnings-as-errors -target $(shell uname -m)-apple-macosx14.0 -module-cache-path /tmp/peq-swift-module-cache
SOURCES = EQModel.swift Editor.swift BluetoothEQ.swift PEQApp.swift

.PHONY: all test clean
all: build/peq-remote

build/peq-remote: $(SOURCES) Info.plist Makefile
	mkdir -p "$(APP)/Contents/MacOS"
	$(SWIFTC) $(FLAGS) $(SOURCES) -o "$@" -framework SwiftUI -framework AppKit -framework CoreBluetooth
	cp "$@" "$(APP)/Contents/MacOS/PEQ Remote"
	cp Info.plist "$(APP)/Contents/Info.plist"
	codesign --force --sign - "$(APP)"

test:
	mkdir -p build
	$(SWIFTC) $(FLAGS) EQModel.swift ModelTests.swift -o build/model-tests
	build/model-tests
	$(SWIFTC) $(FLAGS) EQModel.swift Editor.swift EditorTests.swift -o build/editor-tests
	build/editor-tests

clean:
	rm -rf build
