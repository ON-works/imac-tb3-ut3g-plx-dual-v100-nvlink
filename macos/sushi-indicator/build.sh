#!/bin/zsh
# Build "Sushi Indicator.app" from main.swift, ad-hoc sign, and install to ~/Applications.
set -euo pipefail
SRC_DIR="${0:A:h}"
APP="$HOME/Applications/Sushi Indicator.app"

mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

swiftc -O -swift-version 5 "$SRC_DIR/main.swift" -o "$APP/Contents/MacOS/SushiIndicator"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key>
	<string>Sushi Indicator</string>
	<key>CFBundleDisplayName</key>
	<string>Sushi Indicator</string>
	<key>CFBundleIdentifier</key>
	<string>local.sushi.indicator</string>
	<key>CFBundleExecutable</key>
	<string>SushiIndicator</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleVersion</key>
	<string>1</string>
	<key>LSMinimumSystemVersion</key>
	<string>13.0</string>
	<key>LSUIElement</key>
	<true/>
	<key>NSHighResolutionCapable</key>
	<true/>
</dict>
</plist>
PLIST

printf 'APPL????' > "$APP/Contents/PkgInfo"
codesign --force --sign - "$APP" >/dev/null 2>&1 || true
echo "Built $APP"
