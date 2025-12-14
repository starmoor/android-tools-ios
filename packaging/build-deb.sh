#!/usr/bin/env bash
set -euo pipefail

# Build Debian packages for rootless (iphoneos-arm64) or roothide (iphoneos-arm64e).
# Usage:
#   ./packaging/build-deb.sh rootless
#   ./packaging/build-deb.sh roothide

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
TARGET="${1:-rootless}"
VERSION="0.1.0"
PKG_ID="com.starmoor.android-tools"

# Procursus roothide ships arm64 Mach-O dylibs (including libusb-1.0.0.dylib)
# inside iphoneos-arm64e .deb packages; BUILD_ARCH stays arm64 for both targets.
BUILD_ARCH="arm64"

case "$TARGET" in
    rootless)
        DEB_ARCH="iphoneos-arm64"
        PREFIX="/var/jb"
        ;;
    roothide)
        DEB_ARCH="iphoneos-arm64e"
        PREFIX=""
        ;;
    *)
        echo "Usage: $0 <rootless|roothide>" >&2
        exit 2
        ;;
esac

echo "[*] Building adb & fastboot for ARCH=$BUILD_ARCH ($TARGET)..."
make -C "$ROOT_DIR" ARCH="$BUILD_ARCH" all

STAGE="$ROOT_DIR/dist/stage-$TARGET"
OUT_DEB="$ROOT_DIR/dist/${PKG_ID}_${VERSION}_${DEB_ARCH}.deb"
rm -rf "$STAGE"
mkdir -p \
    "$STAGE/DEBIAN" \
    "$STAGE${PREFIX}/usr/bin" \
    "$STAGE${PREFIX}/usr/share/android-tools-ios/entitlements"

for b in adb fastboot; do
    cp "$ROOT_DIR/build/$BUILD_ARCH/$b" "$STAGE${PREFIX}/usr/bin/$b"
    chmod 0755 "$STAGE${PREFIX}/usr/bin/$b"
done

cp "$ROOT_DIR/entitlements/android-tools.plist" \
   "$STAGE${PREFIX}/usr/share/android-tools-ios/entitlements/android-tools.plist"

sign_bin() {
    local ent="$1"
    local bin="$2"
    ldid -Cadhoc -S"$ent" "$bin" 2>/dev/null || ldid -S"$ent" "$bin"
}

if command -v ldid >/dev/null 2>&1; then
    echo "[*] Signing binaries with ldid..."
    sign_bin "$ROOT_DIR/entitlements/android-tools.plist" "$STAGE${PREFIX}/usr/bin/adb"
    sign_bin "$ROOT_DIR/entitlements/android-tools.plist" "$STAGE${PREFIX}/usr/bin/fastboot"
else
    echo "[!] Warning: ldid not found on build host; binaries must be signed on device." >&2
fi

cat > "$STAGE/DEBIAN/control" <<EOF
Package: ${PKG_ID}
Name: android-tools-ios
Version: ${VERSION}
Architecture: ${DEB_ARCH}
Maintainer: Starmoor
Section: Development
Depends: ldid, libusb-1.0-0
Description: Wired USB-C adb and fastboot for jailbroken iOS
 Lightweight native C implementation of Android Debug Bridge (adb) and
 Fastboot for jailbroken iOS. Uses Procursus libusb-1.0-0 for direct USB
 communication and automatically switches USB-C iPhones into Host (DFP)
 mode via iUSBHost when an Android device is connected.
EOF

cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
PREFIX="__PREFIX__"
ENT="${PREFIX}/usr/share/android-tools-ios/entitlements/android-tools.plist"
LDID_BIN="${PREFIX}/usr/bin/ldid"
[ -x "$LDID_BIN" ] || LDID_BIN="$(command -v ldid 2>/dev/null || true)"
if [ -n "$LDID_BIN" ] && [ -x "$LDID_BIN" ]; then
    "$LDID_BIN" -Cadhoc -S"$ENT" "${PREFIX}/usr/bin/adb"      || true
    "$LDID_BIN" -Cadhoc -S"$ENT" "${PREFIX}/usr/bin/fastboot" || true
fi
exit 0
EOF
sed -i '' "s|__PREFIX__|${PREFIX}|g" "$STAGE/DEBIAN/postinst"
chmod 0755 "$STAGE/DEBIAN/postinst"

cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
case "$1" in
    remove|purge)
        for d in \
            /var/mobile/.android \
            /var/root/.android \
            /tmp/.android \
            /rootfs/var/mobile/.android \
            /rootfs/var/root/.android \
            /rootfs/tmp/.android
        do
            rm -rf "$d" 2>/dev/null || true
        done
        ;;
esac
exit 0
EOF
chmod 0755 "$STAGE/DEBIAN/postrm"

mkdir -p "$ROOT_DIR/dist"
if command -v dpkg-deb >/dev/null 2>&1; then
    dpkg-deb --root-owner-group -b -Zxz "$STAGE" "$OUT_DEB"
    echo "[+] Built $OUT_DEB"
else
    echo "[!] dpkg-deb not found; staged package tree at $STAGE"
fi
