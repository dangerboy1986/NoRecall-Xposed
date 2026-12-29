#!/usr/bin/env bash
# Build the rootless integrated APK: official GZB 9.1.13 + libnorecall.so
# No root, no LSPosed. Only adds a ContentProvider launcher and the native library.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/integrated/com/github/norecall"
SO="$ROOT/build/manual/apk/lib/arm64-v8a/libnorecall.so"
OUT="$ROOT/releases/GZB-9.1.13-NoRecall-Integrated-arm64.apk"

# Required inputs / tools (override via environment)
TARGET_APK="${TARGET_APK:?set TARGET_APK to 消防融合通信_9.1.13.apk}"
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:?}}"
BT="$SDK/build-tools/35.0.0"
AJAR="$SDK/platforms/android-35/android.jar"
APKTOOL_JAR="${APKTOOL_JAR:?set APKTOOL_JAR to apktool.jar}"
KEYSTORE="${KEYSTORE:?set KEYSTORE to signing keystore}"
KEY_ALIAS="${KEY_ALIAS:-androiddebugkey}"
KS_PASS="${KS_PASS:-android}"
KEY_PASS="${KEY_PASS:-android}"
WORK="${INTEGRATED_WORK:-$ROOT/build/integrated}"

rm -rf "$WORK"
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/decoded"
[ -f "$SO" ] || { echo "missing $SO; run ../build.sh first" >&2; exit 1; }

echo "[1/6] compile BootProvider + NativeBridge"
javac -encoding UTF-8 -source 17 -target 17 -cp "$AJAR" -d "$WORK/classes" \
  "$SRC/BootProvider.java" "$SRC/NativeBridge.java"
java -cp "$BT/lib/d8.jar" com.android.tools.r8.D8 \
  --min-api 24 --lib "$AJAR" --output "$WORK/dex" "$WORK/classes"/com/github/norecall/*.class

echo "[2/6] decode target manifest with apktool"
java -jar "$APKTOOL_JAR" d -f -s -o "$WORK/decoded" "$TARGET_APK" >/dev/null

echo "[3/6] inject BootProvider declaration"
python - "$WORK/decoded/AndroidManifest.xml" << 'PY'
import sys
p = sys.argv[1]
s = open(p, encoding='utf-8').read()
needle = '<application '
i = s.find(needle)
if i < 0: raise SystemExit('no <application> tag')
j = s.find('>', i)
if j < 0: raise SystemExit('unterminated <application> tag')
prov = ('\n        <provider android:authorities="com.xfrhtx.gzb.norecall.boot" '
        'android:exported="false" android:initOrder="1000" '
        'android:name="com.github.norecall.BootProvider"/>')
if 'com.github.norecall.BootProvider' not in s:
    s = s[:j + 1] + prov + s[j + 1:]
open(p, 'w', encoding='utf-8', newline='\n').write(s)
PY

echo "[4/6] rebuild manifest to binary AXML"
java -jar "$APKTOOL_JAR" b -f "$WORK/decoded" -o "$WORK/rebuilt.apk" >/dev/null

echo "[5/6] assemble faithful APK (original entries + new manifest + classes6.dex + libnorecall.so)"
python - "$TARGET_APK" "$WORK/rebuilt.apk" "$WORK/dex/classes.dex" "$SO" "$WORK/unsigned.apk" << 'PY'
import sys, zipfile
orig, rebuilt, boot_dex, native_so, out = sys.argv[1:6]
with zipfile.ZipFile(rebuilt, 'r') as zr:
    manifest = zr.read('AndroidManifest.xml')
with zipfile.ZipFile(orig, 'r') as zin, zipfile.ZipFile(out, 'w') as zout:
    for item in zin.infolist():
        n = item.filename
        if n.startswith('META-INF/') and n.upper().endswith(('.SF', '.RSA', '.DSA', 'MANIFEST.MF')):
            continue
        data = manifest if n == 'AndroidManifest.xml' else zin.read(n)
        zi = zipfile.ZipInfo(n, date_time=item.date_time)
        zi.compress_type = item.compress_type
        zi.external_attr = item.external_attr
        zi.create_system = item.create_system
        zout.writestr(zi, data)
    for name, path, ctype in [('classes6.dex', boot_dex, zipfile.ZIP_DEFLATED),
                              ('lib/arm64-v8a/libnorecall.so', native_so, zipfile.ZIP_STORED)]:
        zi = zipfile.ZipInfo(name, date_time=(2026, 12, 29, 12, 0, 0))
        zi.compress_type = ctype
        zi.external_attr = 0o644 << 16
        zout.writestr(zi, open(path, 'rb').read())
PY

echo "[6/6] zipalign -P 16 + apksigner"
"$BT/zipalign.exe" -P 16 -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"
SIGNER="$BT/apksigner"
[ -f "$SIGNER.bat" ] && SIGNER="$BT/apksigner.bat"
"$SIGNER" sign \
  --min-sdk-version 24 \
  --v1-signing-enabled true --v2-signing-enabled true --v3-signing-enabled true \
  --ks "$KEYSTORE" --ks-key-alias "$KEY_ALIAS" \
  --ks-pass "pass:$KS_PASS" --key-pass "pass:$KEY_PASS" \
  --out "$OUT" "$WORK/aligned.apk"
"$SIGNER" verify --print-certs "$OUT"
ls -lh "$OUT"
