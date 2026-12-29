#!/bin/zsh
# Build a drag-to-install DMG: open it and drag Huawei Mouse CD28S.app into Applications.
set -euo pipefail

ROOT="${0:A:h}"
APP="$ROOT/dist/Huawei Mouse CD28S.app"
OUT="$ROOT/dist/Huawei Mouse CD28S.dmg"
VOL_NAME="Huawei Mouse CD28S"
MOUNT_POINT="/Volumes/$VOL_NAME"

if [[ ! -d "$APP" ]]; then
  echo "Cannot find $APP. Run ./build_app.sh first." >&2
  exit 1
fi

# Prebuilt background images are included; Pillow is needed only if they are missing
# or --regen-background is passed.
if [[ "${1:-}" == "--regen-background" || ! -f "$ROOT/assets/dmg-background.png" || ! -f "$ROOT/assets/dmg-background@2x.png" ]]; then
  echo "==> Generating DMG background"
  if [[ -n "${PYBIN:-}" ]]; then
    "$PYBIN" "$ROOT/scripts/make_dmg_background.py"
  elif command -v python3 >/dev/null 2>&1; then
    python3 "$ROOT/scripts/make_dmg_background.py"
  else
    echo "DMG background images are missing and python3 (with Pillow) was not found." >&2
    exit 1
  fi
fi

STAGE="$(mktemp -d /tmp/huawei-mouse-dmg.XXXXXX)"
TMP_DMG="$(mktemp -u /tmp/huawei-mouse-rw.XXXXXX.dmg)"
cleanup() {
  if [[ -d "$MOUNT_POINT" ]]; then
    hdiutil detach "$MOUNT_POINT" -force >/dev/null 2>&1 || true
  fi
  rm -rf "$STAGE"
  rm -f "$TMP_DMG"
}
trap cleanup EXIT

# Detach any existing volume at the mount point first.
if [[ -d "$MOUNT_POINT" ]]; then
  hdiutil detach "$MOUNT_POINT" >/dev/null 2>&1 || hdiutil detach "$MOUNT_POINT" -force >/dev/null 2>&1 || true
fi

echo "==> Preparing contents (app + Applications symlink + background + volume icon)"
cp -R "$APP" "$STAGE/Huawei Mouse CD28S.app"
ln -s /Applications "$STAGE/Applications"
mkdir -p "$STAGE/.background"
cp "$ROOT/assets/dmg-background.png" "$STAGE/.background/background.png"
cp "$ROOT/assets/dmg-background@2x.png" "$STAGE/.background/background@2x.png"

echo "==> Creating writable DMG and mounting it"
hdiutil create -volname "$VOL_NAME" -srcfolder "$STAGE" -ov -format UDRW -fs HFS+ "$TMP_DMG" >/dev/null
hdiutil attach "$TMP_DMG" -nobrowse -readwrite >/dev/null
for _ in {1..20}; do
  [[ -d "$MOUNT_POINT" ]] && break
  sleep 0.3
done
[[ -d "$MOUNT_POINT" ]] || { echo "Failed to mount DMG" >&2; exit 1; }

# Finder removes an existing .VolumeIcon.icns when setting the window layout,
# so write the volume icon after Finder finishes.
/usr/bin/SetFile -a C "$MOUNT_POINT" 2>/dev/null || true

echo "==> Setting window layout and icon positions with Finder"
/usr/bin/osascript <<APPLESCRIPT
with timeout of 30 seconds
  tell application "Finder"
    tell disk "$VOL_NAME"
      open
      set current view of container window to icon view
      set toolbar visible of container window to false
      set statusbar visible of container window to false
      set the bounds of container window to {180, 180, 740, 548}
      set viewOptions to the icon view options of container window
      set arrangement of viewOptions to not arranged
      set icon size of viewOptions to 96
      set background picture of viewOptions to (POSIX file "$MOUNT_POINT/.background/background.png" as alias)
      set position of item "Huawei Mouse CD28S.app" of container window to {150, 180}
      set position of item "Applications" of container window to {410, 180}
      update without registering applications
      delay 1
      close
    end tell
  end tell
end timeout
APPLESCRIPT

cp "$ROOT/assets/AppIcon.icns" "$MOUNT_POINT/.VolumeIcon.icns"
/usr/bin/SetFile -a C "$MOUNT_POINT" 2>/dev/null || true
sync
sleep 0.5

echo "==> Detaching and compressing to UDZO"
for _ in {1..10}; do
  if hdiutil detach "$MOUNT_POINT" >/dev/null 2>&1; then
    break
  fi
  sleep 1
done
[[ -d "$MOUNT_POINT" ]] && hdiutil detach "$MOUNT_POINT" -force >/dev/null

hdiutil convert "$TMP_DMG" -format UDZO -imagekey zlib-level=9 -o "$OUT" -ov >/dev/null
hdiutil verify "$OUT" >/dev/null

SIZE="$(du -h "$OUT" | awk '{print $1}')"
echo "✅ Created $OUT ($SIZE)"
