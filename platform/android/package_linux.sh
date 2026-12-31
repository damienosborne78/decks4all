#!/bin/sh
# Linux x86_64 direct build -> debug-signed APK. All tools/signing inside build/.
set -eu
W="$PWD/build/android"
export TMPDIR="$W/tmp" JAVA_HOME="/usr/lib/jvm/java-21-openjdk-amd64"
export PATH="$W/android-15:$JAVA_HOME/bin:$PATH"
a="$W/android-35/android.jar"
V=$(sed -n 's/^#define OD2_VERSION "\(.*\)"/\1/p' src/od2.h)
out="$PWD/dist/decks4all-$V-Android-debug.apk"
mkdir -p dist "$W/classes" "$W/res/drawable" "$W/apk" "$TMPDIR"
for abi in ${ABIS:-arm64-v8a x86_64}; do sh platform/android/native_linux.sh "$abi"; done
cp platform/icons/decks4all.png "$W/res/drawable/icon.png"
"$W/android-15/aapt2" compile --dir "$W/res" -o "$W/res.zip"
"$W/android-15/aapt2" link -I "$a" --manifest platform/android/AndroidManifest.xml -o "$W/base.apk" "$W/res.zip"
mkdir -p "$W/java"
cp "$W/SDL2-2.32.10/android-project/app/src/main/java/org/libsdl/app/"*.java "$W/java/"
sed -i.bak 's/mContext.registerReceiver(mUsbBroadcast, filter);/if (android.os.Build.VERSION.SDK_INT >= 33) mContext.registerReceiver(mUsbBroadcast, filter, android.content.Context.RECEIVER_NOT_EXPORTED); else mContext.registerReceiver(mUsbBroadcast, filter);/' "$W/java/HIDDeviceManager.java"
javac -encoding UTF-8 --release 8 -classpath "$a" -d "$W/classes" \
  "$W/java/"*.java platform/android/Player.java
jar cf "$W/app.jar" -C "$W/classes" .
"$W/android-15/d8" --min-api 26 --lib "$a" --output "$W/apk" "$W/app.jar"
mkdir -p "$W/apk/assets"
cp THIRD_PARTY.md LICENSE assets/OFL.txt assets/decks4all-splash.png cross/LICENSE-SDL2.txt "$W/apk/assets/"
# Appending entries to base.apk without the `zip` binary: use Python.
python3 - "$W" <<'PY'
import sys, zipfile, os
W = sys.argv[1]
src = os.path.join(W, "apk")
dst = os.path.join(W, "base.apk")
with zipfile.ZipFile(dst, "a", zipfile.ZIP_STORED) as z:
    for folder in ("classes.dex", "lib", "assets"):
        p = os.path.join(src, folder)
        if os.path.isfile(p):
            z.write(p, folder)
        else:
            for root, _, files in os.walk(p):
                for f in files:
                    fp = os.path.join(root, f)
                    rel = os.path.relpath(fp, src)
                    if '/._' in rel or '._' in os.path.basename(rel):
                        continue
                    with open(fp, "rb") as fi:
                        z.writestr(rel, fi.read())
print("appended classes.dex/lib/assets")
PY
"$W/android-15/zipalign" -P 16 -f 4 "$W/base.apk" "$W/aligned.apk"
if [ ! -f "$W/debug.jks" ]; then
 keytool -genkeypair -keystore "$W/debug.jks" -alias androiddebugkey -keyalg RSA -keysize 2048 \
  -validity 3650 -storepass android -keypass android -dname 'CN=Android Debug,O=Android,C=US'
fi
"$W/android-15/apksigner" sign --ks "$W/debug.jks" --ks-pass pass:android --out "$out" "$W/aligned.apk"
"$W/android-15/apksigner" verify --verbose "$out"
echo "APK: $out"