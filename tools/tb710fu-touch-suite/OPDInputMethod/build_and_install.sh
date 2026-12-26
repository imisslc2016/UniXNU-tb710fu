#!/bin/bash
# Build & package self-contained OPDInputMethod.app (InputMethodKit + librime + rime-ice).
# Bundles librime and all transitive Homebrew dylibs into Contents/Frameworks/ with rewritten
# @executable_path/../Frameworks/ install names so TB710FU requires zero Homebrew packages.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
WORKSPACE_ROOT="$(cd "$REPO_ROOT/.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDInputMethod}"
APP="$OUT_DIR/OPDInputMethod.app"

RIME_PREFIX="${RIME_PREFIX:-$(brew --prefix librime 2>/dev/null || echo /opt/homebrew/opt/librime)}"
RIME_ICE_DIR="${RIME_ICE_DIR:-$WORKSPACE_ROOT/inputs/rime/rime-ice}"
if [ ! -d "$RIME_ICE_DIR" ]; then
  RIME_ICE_DIR="$REPO_ROOT/inputs/rime/rime-ice"
fi

if [ ! -f "$RIME_PREFIX/include/rime_api.h" ]; then
  echo "ERROR: librime not found at $RIME_PREFIX (run: brew install librime)" >&2
  exit 1
fi
if [ ! -s "$RIME_ICE_DIR/rime_ice.schema.yaml" ]; then
  echo "ERROR: rime-ice not found at $RIME_ICE_DIR (clone https://github.com/iDvel/rime-ice.git)" >&2
  exit 1
fi

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
ARCH="arm64"
RIME_MIN="$(python3 "$SCRIPT_DIR/stage-resources.py" --minimum "$RIME_PREFIX/lib/librime.dylib")"
TARGET="arm64-apple-macos$RIME_MIN"

rm -rf "$APP" "$OUT_DIR/OPDRimeBridge.o"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Frameworks" "$APP/Contents/SharedSupport"

echo "==> [1/5] Compiling OPDRimeBridge.mm against librime ($RIME_PREFIX)..."
clang++ -arch "$ARCH" -mmacosx-version-min="$RIME_MIN" -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$RIME_PREFIX/include" \
  -c "$SCRIPT_DIR/OPDRimeBridge.mm" \
  -o "$OUT_DIR/OPDRimeBridge.o"

echo "==> [2/5] Compiling OPDInputMethod Swift + InputMethodKit binary..."
swiftc -target "$TARGET" -sdk "$SDK" -O \
  -import-objc-header "$SCRIPT_DIR/OPDRimeBridge.h" \
  "$SCRIPT_DIR/../OPDTouchControl/Keyboard/OPDKeyboardIPC.swift" \
  "$SCRIPT_DIR/OPDInputMethodController.swift" \
  "$SCRIPT_DIR/main.swift" \
  "$OUT_DIR/OPDRimeBridge.o" \
  -L"$RIME_PREFIX/lib" -lrime \
  -framework Cocoa -framework InputMethodKit -framework Carbon \
  -Xlinker -rpath -Xlinker @executable_path/../Frameworks \
  -Xlinker -lc++ \
  -o "$APP/Contents/MacOS/OPDInputMethod"

echo "==> [3/5] Bundling transitive Homebrew dylibs & rime-plugins into Contents/Frameworks/..."
if [ -d "$RIME_PREFIX/lib/rime-plugins" ]; then
  mkdir -p "$APP/Contents/Frameworks/rime-plugins"
  cp -L "$RIME_PREFIX/lib/rime-plugins/"*.dylib "$APP/Contents/Frameworks/rime-plugins/" 2>/dev/null || true
  chmod 755 "$APP/Contents/Frameworks/rime-plugins/"*.dylib 2>/dev/null || true
fi
bundle_one_binary() {
  local cur="$1" origin="$2"
  local dep base dst real source
  while IFS= read -r dep; do
    case "$dep" in
      /opt/homebrew/*|/usr/local/*|"$RIME_PREFIX"/*) source="$dep" ;;
      @rpath/*.dylib)
        # capnp refers to libkj relative to its own keg. Preserve the
        # original loader directory while walking the relocated dylibs.
        source="$origin/${dep#@rpath/}"
        if [ ! -f "$source" ]; then source="$RIME_PREFIX/lib/${dep#@rpath/}"; fi
        if [ ! -f "$source" ]; then
          echo "Unresolved Rime dependency: $dep in $cur" >&2
          exit 1
        fi ;;
      *) continue ;;
    esac
    base="$(basename "$dep")"
    dst="$APP/Contents/Frameworks/$base"
    if [ ! -f "$dst" ]; then
      real="$(readlink -f "$source" 2>/dev/null || echo "$source")"
      cp -L "$real" "$dst"
      chmod 755 "$dst"
      install_name_tool -id "@executable_path/../Frameworks/$base" "$dst"
      QUEUE+=("$dst")
      ORIGINS+=("$(dirname "$real")")
    fi
    install_name_tool -change "$dep" "@executable_path/../Frameworks/$base" "$cur"
  done < <(otool -L "$cur" | tail -n +2 | sed -E 's/^[[:space:]]+//; s/ \(compatibility version .*//')
}

QUEUE=("$APP/Contents/MacOS/OPDInputMethod")
ORIGINS=("$RIME_PREFIX/lib")
if [ -d "$APP/Contents/Frameworks/rime-plugins" ]; then
  for p in "$APP/Contents/Frameworks/rime-plugins/"*.dylib; do
    [ -f "$p" ] || continue
    base="$(basename "$p")"
    install_name_tool -id "@executable_path/../Frameworks/rime-plugins/$base" "$p"
    QUEUE+=("$p")
    ORIGINS+=("$RIME_PREFIX/lib/rime-plugins")
  done
fi
idx=0
while [ "$idx" -lt "${#QUEUE[@]}" ]; do
  bundle_one_binary "${QUEUE[$idx]}" "${ORIGINS[$idx]}"
  idx=$((idx + 1))
done
echo "    Bundled self-contained dylibs into Contents/Frameworks/ (processed ${#QUEUE[@]} binaries)"

echo "==> [4/5] Copying rime-ice (雾凇拼音) schema & dicts into Contents/SharedSupport/..."
cp "$RIME_ICE_DIR/"*.yaml "$APP/Contents/SharedSupport/"
for d in cn_dicts en_dicts opencc lua others; do
  if [ -d "$RIME_ICE_DIR/$d" ]; then
    cp -R "$RIME_ICE_DIR/$d" "$APP/Contents/SharedSupport/$d"
  fi
done
cp "$SCRIPT_DIR/default.custom.yaml" "$APP/Contents/SharedSupport/default.custom.yaml"
if [ -x "$RIME_PREFIX/bin/rime_deployer" ]; then
  echo "    Pre-compiling rime-ice dictionaries for instant cold start on tablet..."
  mkdir -p "$OUT_DIR/rime-build-tmp"
  cp "$SCRIPT_DIR/default.custom.yaml" "$OUT_DIR/rime-build-tmp/default.custom.yaml"
  if ! "$RIME_PREFIX/bin/rime_deployer" --build "$OUT_DIR/rime-build-tmp" "$APP/Contents/SharedSupport" "$APP/Contents/SharedSupport/build" >"$OUT_DIR/rime-deploy.log" 2>&1; then
    echo "WARNING: Dictionary prebuild failed, check $OUT_DIR/rime-deploy.log" >&2
  fi
  rm -rf "$OUT_DIR/rime-build-tmp"
fi

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDInputMethod</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPD 拼音</string>
    <key>CFBundleDisplayName</key>
    <string>OPD 拼音（雾凇）</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSUIElement</key>
    <string>1</string>
    <key>NSPrincipalClass</key>
    <string>NSApplication</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>InputMethodConnectionName</key>
    <string>OPDRime_Connection</string>
    <key>InputMethodServerControllerClass</key>
    <string>OPDInputMethodController</string>
    <key>TISIntendedLanguage</key>
    <string>zh-Hans</string>
    <key>tisInputSourceID</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>TISInputSourceID</key>
    <string>org.unixnu.inputmethod.OPDRime</string>
    <key>ComponentInputModeDict</key>
    <dict>
        <key>tsInputModeListKey</key>
        <dict>
            <key>org.unixnu.inputmethod.OPDRime.Pinyin</key>
            <dict>
                <key>TISInputSourceID</key>
                <string>org.unixnu.inputmethod.OPDRime.Pinyin</string>
                <key>TISIntendedLanguage</key>
                <string>zh-Hans</string>
                <key>TISIconLabels</key>
                <dict>
                    <key>Primary</key>
                    <string>拼</string>
                </dict>
                <key>tsInputModeDefaultStateKey</key>
                <true/>
                <key>tsInputModeIsVisibleKey</key>
                <true/>
                <key>tsInputModeMenuIconFileKey</key>
                <string>OPDPinyin.tiff</string>
                <key>tsInputModePaletteIconFileKey</key>
                <string>OPDPinyin.tiff</string>
                <key>tsInputModePrimaryInScriptKey</key>
                <true/>
                <key>tsInputModeScriptKey</key>
                <string>smSimpChinese</string>
            </dict>
        </dict>
        <key>tsVisibleInputModeOrderedArrayKey</key>
        <array>
            <string>org.unixnu.inputmethod.OPDRime.Pinyin</string>
        </array>
    </dict>
    <key>tsInputMethodCharacterRepertoireKey</key>
    <array>
        <string>Hans</string>
    </array>
    <key>tsInputMethodIconFileKey</key>
    <string>OPDPinyin.tiff</string>
    <key>TISIconLabels</key>
    <dict>
        <key>Primary</key>
        <string>拼</string>
    </dict>
</dict>
</plist>
PLIST

echo "    Generating monochrome template menu bar icon (OPDPinyin.tiff + OPDPinyin@2x.pdf)..."
swift - "$APP/Contents/Resources/OPDPinyin.tiff" "$APP/Contents/Resources/OPDPinyin@2x.pdf" <<'SWIFT'
import AppKit
import CoreGraphics
import Foundation

let tiffPath = CommandLine.arguments[1]
let pdfPath = CommandLine.arguments[2]

func drawBadge(in rect: CGRect) {
    let inset = rect.insetBy(dx: rect.width * 0.06, dy: rect.height * 0.06)
    let radius = inset.width * 0.22
    let path = NSBezierPath(roundedRect: inset, xRadius: radius, yRadius: radius)
    path.lineWidth = max(1.0, rect.width * 0.085)
    NSColor.black.setStroke()
    path.stroke()

    let font = NSFont(name: "PingFangSC-Medium", size: rect.width * 0.62)
        ?? NSFont.systemFont(ofSize: rect.width * 0.62, weight: .medium)
    let attrs: [NSAttributedString.Key: Any] = [
        .font: font,
        .foregroundColor: NSColor.black,
    ]
    let str = NSAttributedString(string: "拼", attributes: attrs)
    let sz = str.size()
    let pt = NSPoint(
        x: rect.midX - sz.width * 0.5,
        y: rect.midY - sz.height * 0.5 + rect.height * 0.03
    )
    str.draw(at: pt)
}

func makeRep(px: Int) -> NSBitmapImageRep {
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .calibratedRGB, bytesPerRow: 0, bitsPerPixel: 0
    )!
    rep.size = NSSize(width: 16, height: 16)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    drawBadge(in: CGRect(x: 0, y: 0, width: 16, height: 16))
    NSGraphicsContext.restoreGraphicsState()
    return rep
}

let img = NSImage(size: NSSize(width: 16, height: 16))
img.addRepresentation(makeRep(px: 16))
img.addRepresentation(makeRep(px: 32))
img.addRepresentation(makeRep(px: 48))
img.isTemplate = true
if let data = img.tiffRepresentation(using: .lzw, factor: 0) {
    try data.write(to: URL(fileURLWithPath: tiffPath))
}

var mediaBox = CGRect(x: 0, y: 0, width: 16, height: 16)
if let consumer = CGDataConsumer(url: URL(fileURLWithPath: pdfPath) as CFURL),
   let ctx = CGContext(consumer: consumer, mediaBox: &mediaBox, nil) {
    ctx.beginPDFPage(nil)
    let gctx = NSGraphicsContext(cgContext: ctx, flipped: false)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = gctx
    drawBadge(in: mediaBox)
    NSGraphicsContext.restoreGraphicsState()
    ctx.endPDFPage()
    ctx.closePDF()
}
SWIFT

mkdir -p "$APP/Contents/Resources/zh-Hans.lproj" "$APP/Contents/Resources/Base.lproj"
printf '"org.unixnu.inputmethod.OPDRime.Pinyin" = "OPD 拼音（雾凇）";\n"CFBundleName" = "OPD 拼音";\n' > "$APP/Contents/Resources/zh-Hans.lproj/InfoPlist.strings"
printf '"org.unixnu.inputmethod.OPDRime.Pinyin" = "OPD Pinyin";\n"CFBundleName" = "OPD Pinyin";\n' > "$APP/Contents/Resources/Base.lproj/InfoPlist.strings"

OPENCC_DATA_DIR="${OPENCC_DATA_DIR:-$(brew --prefix opencc 2>/dev/null || echo /opt/homebrew/opt/opencc)/share/opencc}"
python3 "$SCRIPT_DIR/stage-resources.py" --contents "$APP/Contents" --opencc "$OPENCC_DATA_DIR"
if [ -f "$RIME_ICE_DIR/LICENSE" ]; then
  cp "$RIME_ICE_DIR/LICENSE" "$APP/Contents/Resources/LICENSE.rime-ice"
fi

echo "==> [5/5] Signing Frameworks & OPDInputMethod.app..."
cp "$SCRIPT_DIR/../LICENSE.OPPO" "$APP/Contents/Resources/"
SIGN_ID="${OPD_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="-"
fi
for dylib in "$APP/Contents/Frameworks/"*.dylib "$APP/Contents/Frameworks/rime-plugins/"*.dylib; do
  [ -f "$dylib" ] && codesign --force --sign "$SIGN_ID" "$dylib"
done
codesign --force --sign "$SIGN_ID" "$APP"

echo "PASS: Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
