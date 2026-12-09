#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

arch=$1
version=$(meson introspect build --projectinfo | python3 -c 'import json, sys; print(json.load(sys.stdin)["version"])')
app="$PWD/dist/Morse Skimmer.app"
contents="$app/Contents"
executable="$contents/MacOS/MorseSkimmer"
# Re-runs failed before here: dylibbundler refuses to overwrite a framework
# already copied into the app on a previous run, so start from a clean app
# and archive every time instead of reusing the old ones.
rm -rf "$app"
rm -f "dist/MorseSkimmer-macOS-$arch.zip"
mkdir -p "$contents/MacOS" "$contents/Resources/locale/zh_CN/LC_MESSAGES"
install -m 755 build/MorseSkimmer "$executable"
install -m 644 build/morseskimmer.mo "$contents/Resources/locale/zh_CN/LC_MESSAGES/"
cp LICENSE THIRD-PARTY.md "$contents/Resources/"

cat > "$contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDisplayName</key><string>Morse Skimmer</string>
    <key>CFBundleExecutable</key><string>MorseSkimmer</string>
    <key>CFBundleIdentifier</key><string>cn.rad1o.MorseSkimmer</string>
    <key>CFBundleName</key><string>Morse Skimmer</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$version</string>
    <key>CFBundleVersion</key><string>$version</string>
    <key>LSMinimumSystemVersion</key><string>${MACOSX_DEPLOYMENT_TARGET:-15.0}</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSMicrophoneUsageDescription</key><string>Morse Skimmer uses audio input to decode CW signals.</string>
</dict>
</plist>
EOF

dylibbundler -b -x "$executable" -d "$contents/Frameworks/" \
    -p '@executable_path/../Frameworks/' -cd -ns

for binary in "$executable" "$contents/Frameworks/"*.dylib; do
    lipo "$binary" -verify_arch "$arch"
    while IFS= read -r rpath; do
        install_name_tool -delete_rpath "$rpath" "$binary"
    done < <(otool -l "$binary" | awk '/cmd LC_RPATH/{getline; getline; print $2}')
    while IFS= read -r dependency; do
        case "$dependency" in
            /usr/lib/*|/System/Library/*) ;;
            @executable_path/../Frameworks/*)
                test -f "$contents/Frameworks/${dependency##*/}"
                ;;
            @rpath/*|@loader_path/*)
                test -f "$contents/Frameworks/${dependency##*/}"
                install_name_tool -change "$dependency" "@executable_path/../Frameworks/${dependency##*/}" "$binary"
                ;;
            *) printf 'Unbundled dependency in %s: %s\n' "$binary" "$dependency" >&2; exit 1 ;;
        esac
    done < <(otool -L "$binary" | sed -n '2,$s/^[[:space:]]*\(.*\) (compatibility version.*$/\1/p')
done

for library in "$contents/Frameworks/"*.dylib; do
    codesign --force --sign - "$library"
done
codesign --force --sign - "$app"
plutil -lint "$contents/Info.plist"
codesign --verify --deep --strict "$app"

archive="dist/MorseSkimmer-macOS-$arch.zip"
ditto -c -k --keepParent "$app" "$archive"
unzip -tq "$archive"
smoke_dir=$(mktemp -d)
ditto -x -k "$archive" "$smoke_dir"
smoke_app="$smoke_dir/Morse Skimmer.app"
codesign --verify --deep --strict "$smoke_app"

"$smoke_app/Contents/MacOS/MorseSkimmer" > dist/macos-startup.log 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
sleep 8
if ! kill -0 "$pid" 2>/dev/null; then
    cat dist/macos-startup.log
    echo "Morse Skimmer exited during startup" >&2
    exit 1
fi
kill "$pid"
wait "$pid" || true
trap - EXIT
