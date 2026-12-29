#!/usr/bin/env bash
# Build NoRecall 1.0.1 (libxposed Modern API 102, arm64-v8a only)
#
# Required environment variables:
#   ANDROID_HOME / ANDROID_SDK_ROOT   Android SDK with platform 35 & build-tools 35.0.0
#   ANDROID_NDK_HOME                  Android NDK r27c (or NDK_DIR)
#   XPOSED_API_JAR                    libxposed-api-102.jar
#   KEYSTORE                          path to a signing keystore
# Optional:
#   KEY_ALIAS (default androiddebugkey), KS_PASS / KEY_PASS (default android)
#   JAVA_HOME (JDK 17+)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
PROJ="$ROOT/app/src/main"
OUT="$ROOT/build/manual"
FINAL="$ROOT/releases/NoRecall-1.0.1-arm64.apk"

SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
NDK="${ANDROID_NDK_HOME:-${NDK_DIR:-}}"
XPOSED="${XPOSED_API_JAR:-}"
KEYSTORE="${KEYSTORE:-}"
KEY_ALIAS="${KEY_ALIAS:-androiddebugkey}"
KS_PASS="${KS_PASS:-android}"
KEY_PASS="${KEY_PASS:-android}"

: "${SDK:?set ANDROID_HOME to your Android SDK directory}"
: "${NDK:?set ANDROID_NDK_HOME to your Android NDK directory}"
: "${XPOSED:?set XPOSED_API_JAR to libxposed-api-102.jar}"
: "${KEYSTORE:?set KEYSTORE to a signing keystore}"

BT="$SDK/build-tools/35.0.0"
AJAR="$SDK/platforms/android-35/android.jar"
CLANG="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang"
if [ ! -x "$CLANG" ]; then
  CLANG="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"
fi
for f in "$BT/aapt2" "$BT/zipalign" "$AJAR" "$CLANG" "$XPOSED" "$KEYSTORE"; do
  if [ ! -f "$f" ] && [ ! -f "$f.exe" ]; then
    echo "missing: $f" >&2
    exit 1
  fi
done

rm -rf "$OUT"
mkdir -p "$OUT/obj" "$OUT/gen" "$OUT/classes" "$OUT/dex" "$OUT/apk/lib/arm64-v8a" "$ROOT/releases"

echo "[1/6] compile native libnorecall.so"
"$CLANG" \
  --target=aarch64-linux-android21 -shared -fPIC -O2 -std=c++17 \
  -fno-exceptions -fno-rtti -Wall \
  "$PROJ/cpp/norecall.cpp" -llog -ldl \
  -o "$OUT/apk/lib/arm64-v8a/libnorecall.so"

echo "[2/6] aapt2 compile + link"
"$BT/aapt2" compile --dir "$PROJ/res" -o "$OUT/obj"
"$BT/aapt2" link \
  -o "$OUT/base.apk" \
  -I "$AJAR" \
  --manifest "$PROJ/AndroidManifest.xml" \
  --java "$OUT/gen" \
  -R "$OUT/obj"/*.flat \
  --auto-add-overlay \
  --min-sdk-version 28 --target-sdk-version 35 \
  --version-code 101 --version-name 1.0.1

echo "[3/6] javac"
CP="$AJAR;$XPOSED"
javac -encoding UTF-8 -source 17 -target 17 -cp "$CP" -d "$OUT/classes" \
  "$OUT/gen/com/github/norecall/R.java" \
  "$PROJ"/java/com/github/norecall/*.java

echo "[4/6] d8"
CLASSES=$(find "$OUT/classes" -name '*.class')
java -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 \
  --min-api 28 --lib "$AJAR" --output "$OUT/dex" $CLASSES

echo "[5/6] assemble unsigned apk"
python - "$OUT" "$PROJ" << 'PY'
import sys, zipfile, os
out, proj = sys.argv[1], sys.argv[2]
src = os.path.join(out, 'base.apk')
dst = os.path.join(out, 'unsigned.apk')
with zipfile.ZipFile(src, 'r') as zin, zipfile.ZipFile(dst, 'w') as zout:
    for item in zin.infolist():
        data = zin.read(item.filename)
        zi = zipfile.ZipInfo(item.filename, date_time=item.date_time)
        zi.compress_type = zipfile.ZIP_STORED if item.filename == 'resources.arsc' else zipfile.ZIP_DEFLATED
        zi.external_attr = item.external_attr
        zout.writestr(zi, data)
    res = os.path.join(proj, 'resources', 'META-INF', 'xposed')
    extras = [
        ('classes.dex', os.path.join(out, 'dex', 'classes.dex'), zipfile.ZIP_DEFLATED),
        ('META-INF/xposed/java_init.list', os.path.join(res, 'java_init.list'), zipfile.ZIP_DEFLATED),
        ('META-INF/xposed/module.prop', os.path.join(res, 'module.prop'), zipfile.ZIP_DEFLATED),
        ('META-INF/xposed/scope.list', os.path.join(res, 'scope.list'), zipfile.ZIP_DEFLATED),
        ('lib/arm64-v8a/libnorecall.so', os.path.join(out, 'apk', 'lib', 'arm64-v8a', 'libnorecall.so'), zipfile.ZIP_STORED),
    ]
    for name, path, ctype in extras:
        with open(path, 'rb') as f:
            zi = zipfile.ZipInfo(name, date_time=(2026, 12, 29, 12, 0, 0))
            zi.compress_type = ctype
            zi.external_attr = 0o644 << 16
            zout.writestr(zi, f.read())
print('unsigned apk:', dst, os.path.getsize(dst), 'bytes')
PY

echo "[6/6] zipalign + apksigner"
"$BT/zipalign" -P 16 -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
SIGNER="$BT/apksigner"
[ -f "$SIGNER.bat" ] && SIGNER="$BT/apksigner.bat"
"$SIGNER" sign \
  --min-sdk-version 26 \
  --v1-signing-enabled true --v2-signing-enabled true --v3-signing-enabled true \
  --ks "$KEYSTORE" \
  --ks-key-alias "$KEY_ALIAS" \
  --ks-pass "pass:$KS_PASS" --key-pass "pass:$KEY_PASS" \
  --out "$FINAL" "$OUT/aligned.apk"
"$SIGNER" verify --print-certs "$FINAL"
ls -lh "$FINAL"
