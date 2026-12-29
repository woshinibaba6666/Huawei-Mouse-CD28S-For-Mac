#!/bin/zsh
# Build and package "Huawei Mouse CD28S.app" (Rust + Longbridge gpui-kit, built-in HID I/O)
set -euo pipefail

ROOT="${0:A:h}"
# gpui 0.3 requires a recent stable toolchain (installed via rustup)
if [[ -x "$HOME/.rustup/toolchains/stable-aarch64-apple-darwin/bin/cargo" ]]; then
  export PATH="$HOME/.rustup/toolchains/stable-aarch64-apple-darwin/bin:$PATH"
fi
APP_NAME="Huawei Mouse CD28S"
APP="$ROOT/dist/$APP_NAME.app"

echo "==> cargo build --release"
cd "$ROOT"
cargo build --release

echo "==> Assembling $APP"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$ROOT/target/release/huawei-mouse-app" "$APP/Contents/MacOS/huawei-mouse-app"
cp "$ROOT/Info.plist" "$APP/Contents/Info.plist"
cp "$ROOT/assets/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
for loc in en zh-Hans zh-Hant ja ko; do
  cp -R "$ROOT/locales/$loc.lproj" "$APP/Contents/Resources/"
done
chmod +x "$APP/Contents/MacOS/huawei-mouse-app"

echo "==> Ad-hoc signing"
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || codesign --force --sign - "$APP"
codesign --verify --deep --strict --verbose=2 "$APP" 2>&1 | tail -n 3

echo "✅ Built $APP"
echo "   Run: open \"$APP\""
