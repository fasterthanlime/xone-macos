# make firmware             download & verify official Microsoft firmware and generate FirmwareData.h
# make check                compile everything without signing
# make TEAM=ABCDE12345      build XoneMac.app with your Apple developer team
# make install              verify, copy it to /Applications, and open it

TEAM ?=
BUNDLE_ID ?= com.bearcove.xone-macos
BUILD = xcodebuild -project XoneMac.xcodeproj -scheme XoneMac -configuration Release \
        -destination 'platform=macOS' -derivedDataPath build -quiet BUNDLE_ID="$(BUNDLE_ID)"
APP = build/Build/Products/Release/XoneMac.app

app: Driver/FirmwareData.h
	@test -n "$(TEAM)" || { echo "Usage: make TEAM=<your Apple developer team ID>"; exit 1; }
	$(BUILD) -allowProvisioningUpdates DEVELOPMENT_TEAM="$(TEAM)"

firmware:
	@bash Scripts/fetch-firmware.sh

check: Driver/FirmwareData.h
	xcodebuild -project XoneMac.xcodeproj -scheme XoneMac -configuration Release \
	    -destination 'platform=macOS' -derivedDataPath build/check -quiet \
	    BUNDLE_ID="$(BUNDLE_ID)" CODE_SIGNING_ALLOWED=NO

Driver/FirmwareData.h:
	@bash Scripts/fetch-firmware.sh

install:
	@test -d "$(APP)" || { echo "Error: $(APP) not found. Run 'make TEAM=...' first."; exit 1; }
	@codesign --verify --deep --strict "$(APP)"
	@osascript -e 'tell application "XoneMac" to quit' 2>/dev/null || true
	@sleep 0.5
	@rm -rf /Applications/.XoneMac.app.new
	@ditto "$(APP)" /Applications/.XoneMac.app.new
	@rm -rf /Applications/XoneMac.app
	@mv /Applications/.XoneMac.app.new /Applications/XoneMac.app
	open /Applications/XoneMac.app

clean:
	rm -rf build

.PHONY: firmware app check install clean
