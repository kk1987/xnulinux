#!/bin/sh
# SPDX-License-Identifier: MIT
# Build XnuCamera.app (the installer app with the camera extension inside) into dist/, on macOS.
#
# A camera extension is a system extension, which macOS loads only when it is signed by a developer team and its
# provisioning profiles allow it (README.md, "Signing"). Set:
#   TEAM         the team ID, e.g. ABCDE12345
#   BUNDLE_ID    the app's bundle ID, registered in that team; the extension is BUNDLE_ID.extension
#   SIGN_ID      the codesign identity (an "Apple Development" certificate of the team, or its SHA-1)
#   APP_PROFILE  the app's macOS development profile (with the System Extension capability)
#   EXT_PROFILE  the extension's macOS development profile
#   KEYCHAIN     optional: the keychain that holds SIGN_ID
# Without TEAM it builds an ad hoc signed bundle, which only checks that the sources compile.
set -eu
cd "$(dirname "$0")"
BUNDLE_ID=${BUNDLE_ID:-org.xnulinux.camera}
TEAM=${TEAM:-}
EXT_ID=$BUNDLE_ID.extension
VERSION=${VERSION:-1.0}
BUILD=${BUILD:-$(date +%Y%m%d%H%M)}
GROUP=${TEAM:+$TEAM.}$BUNDLE_ID
OUT=dist
APP=$OUT/XnuCamera.app
EXT=$APP/Contents/Library/SystemExtensions/$EXT_ID.systemextension
TMP=$OUT/tmp

rm -rf "$APP" "$TMP"
mkdir -p "$APP/Contents/MacOS" "$EXT/Contents/MacOS" "$TMP"
SWIFTC="xcrun swiftc -O -target arm64-apple-macos13.0"
$SWIFTC -o "$EXT/Contents/MacOS/$EXT_ID" extension/main.swift
$SWIFTC -o "$APP/Contents/MacOS/XnuCamera" app/main.swift

cat > "$EXT/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key><string>$EXT_ID</string>
	<key>CFBundleExecutable</key><string>$EXT_ID</string>
	<key>CFBundleName</key><string>xnulinux Camera</string>
	<key>CFBundlePackageType</key><string>SYSX</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleShortVersionString</key><string>$VERSION</string>
	<key>CFBundleVersion</key><string>$BUILD</string>
	<key>LSMinimumSystemVersion</key><string>13.0</string>
	<key>CMIOExtension</key>
	<dict>
		<key>CMIOExtensionMachServiceName</key><string>$GROUP.extension</string>
	</dict>
	<key>NSSystemExtensionUsageDescription</key><string>Shows the Linux host's camera in macOS.</string>
</dict>
</plist>
EOF

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key><string>$BUNDLE_ID</string>
	<key>CFBundleExecutable</key><string>XnuCamera</string>
	<key>CFBundleName</key><string>XnuCamera</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleShortVersionString</key><string>$VERSION</string>
	<key>CFBundleVersion</key><string>$BUILD</string>
	<key>LSMinimumSystemVersion</key><string>13.0</string>
	<key>LSUIElement</key><true/>
</dict>
</plist>
EOF

if [ -z "$TEAM" ]; then
    codesign -f -s - "$EXT" "$APP"
    echo "built $APP (ad hoc signed: compiles, but macOS won't load the extension)"
    exit 0
fi

ids="<key>com.apple.application-identifier</key><string>$TEAM.%s</string>
	<key>com.apple.developer.team-identifier</key><string>$TEAM</string>"
cat > "$TMP/ext.entitlements" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	$(printf "$ids" "$EXT_ID")
	<key>com.apple.security.app-sandbox</key><true/>
	<key>com.apple.security.application-groups</key><array><string>$GROUP</string></array>
	<key>com.apple.security.network.client</key><true/>
</dict>
</plist>
EOF
cat > "$TMP/app.entitlements" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	$(printf "$ids" "$BUNDLE_ID")
	<key>com.apple.developer.system-extension.install</key><true/>
	<key>com.apple.security.application-groups</key><array><string>$GROUP</string></array>
</dict>
</plist>
EOF
cp "$EXT_PROFILE" "$EXT/Contents/embedded.provisionprofile"
cp "$APP_PROFILE" "$APP/Contents/embedded.provisionprofile"
kc=${KEYCHAIN:+--keychain $KEYCHAIN}
codesign -f -s "$SIGN_ID" $kc -o runtime --timestamp=none --entitlements "$TMP/ext.entitlements" "$EXT"
codesign -f -s "$SIGN_ID" $kc -o runtime --timestamp=none --entitlements "$TMP/app.entitlements" "$APP"
codesign --verify --deep --strict "$APP"
rm -rf "$TMP"
echo "built $APP, signed for $TEAM"
