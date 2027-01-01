# Building Kilopenblocks (Android)

## Prerequisites
- Android NDK r16+ (r21–r25 recommended)
- Android SDK build-tools + platform android-19 (or higher)


## CI APK variants

GitHub Actions (`.github/workflows/android.yml`) builds native libs **per ABI**
(best-effort) and packages up to three **signed** APKs. Intermediates
(`unsigned-*.apk`, `aligned-*.apk`) are deleted after signing and are **not**
uploaded.

| Artifact name | File inside (after download unzip) | ABIs (when built) |
|---------------|--------------------------------------|-------------------|
| `Kilopenblocks-android-x32` | `Kilopenblocks-android-x32.apk` | `armeabi-v7a`, `armeabi` (if NDK supports), `x86` |
| `Kilopenblocks-android-x64` | `Kilopenblocks-android-x64.apk` | `arm64-v8a`, `x86_64` |
| `Kilopenblocks-android-universal` | `Kilopenblocks-android-universal.apk` | all of the above that succeeded |

With an ephemeral CI debug keystore the stem gains `-debug`
(e.g. `Kilopenblocks-android-x64-debug.apk`). `APP_ID` from workflow inputs
replaces the `Kilopenblocks` prefix.

GitHub Actions always wraps each artifact in a zip for download; each zip
contains **one** installable APK only (no loose `.so`, no packaging leftovers).
If one variant fails, the others are still uploaded; the job fails only when
**no** APK was produced.

Signing is unchanged (repo keystore secrets, or ephemeral debug keystore).

## App identity (package / lib name)

Default application id: **`ir.explorationbase.Kilopenblocks`**.

Override without hand-editing sources:

```bash
# From repo root (ExplorationLite_RE/)
APP_ID=MyFork APP_DISPLAY_NAME="My Fork" bash scripts/apply_app_identity.sh
# optional: NATIVE_LIB_NAME=MyFork  (defaults to APP_ID)

ndk-build -C jni NDK_PROJECT_PATH=.   APP_BUILD_SCRIPT=jni/Android.mk NDK_APPLICATION_MK=jni/Application.mk
```

What changes:

| Knob | Effect |
|------|--------|
| `APP_ID` | `package="ir.explorationbase.<APP_ID>"` in the manifest |
| `NATIVE_LIB_NAME` | `lib<name>.so` + `android.app.lib_name` |
| `APP_DISPLAY_NAME` | launcher label (`res/values/strings.xml`) |

**Fixed (change only by hand):** Java activity lives at
`java/ir/explorationbase/Kilopenblocks/ELNativeActivity.java`.
The manifest always references that fully-qualified class, even when `APP_ID`
differs from `Kilopenblocks`.

GitHub Actions: set job `env.APP_ID` / `NATIVE_LIB_NAME` / `APP_DISPLAY_NAME`,
or use **workflow_dispatch** inputs on the *Build Kilopenblocks APK* workflow.

- `ndk-build`, `aapt`, `zipalign`, `apksigner` (or `jarsigner`)

## Quick native library build
```bash
cd ExplorationLite_RE
ndk-build -C jni NDK_PROJECT_PATH=. APP_BUILD_SCRIPT=jni/Android.mk NDK_APPLICATION_MK=jni/Application.mk
# Output: libs/armeabi-v7a/libKilopenblocks.so  libs/x86/libKilopenblocks.so
```

## Package APK (example)
```bash
# 1. Build native libs (above)
# 2. Stage
mkdir -p build/apk/{lib/armeabi-v7a,lib/x86,assets,res}
cp -r assets/* build/apk/assets/
cp -r res/* build/apk/res/
cp libs/armeabi-v7a/libKilopenblocks.so build/apk/lib/armeabi-v7a/
cp libs/x86/libKilopenblocks.so build/apk/lib/x86/ 2>/dev/null || true

# 3. Resources + manifest
aapt package -f -M AndroidManifest.xml -S res -A assets -I $ANDROID_HOME/platforms/android-19/android.jar -F build/unsigned.apk
# add native libs into the apk
cd build/apk && zip -u ../unsigned.apk lib/armeabi-v7a/libKilopenblocks.so lib/x86/libKilopenblocks.so
cd ../..

# 4. Align + sign
zipalign -f 4 build/unsigned.apk build/aligned.apk
apksigner sign --ks your.keystore --out Kilopenblocks-android-universal.apk build/aligned.apk
```

## GitHub Actions

Workflow: `.github/workflows/android.yml`

Signing uses **repository secrets** (stable signature across builds).  
If secrets are missing (e.g. PR from a fork), an ephemeral debug keystore is generated instead.

### Required secrets

| Secret | Description |
|--------|-------------|
| `ANDROID_KEYSTORE_BASE64` | Base64 of the keystore file (JKS or PKCS12) |
| `ANDROID_KEYSTORE_PASSWORD` | Keystore password |
| `ANDROID_KEY_ALIAS` | Key alias inside the keystore |
| `ANDROID_KEY_PASSWORD` | Key password (often same as store password) |

### How to prepare secrets from an existing keystore

**If you already have a `.jks` / `.keystore` / `.p12`:**

```bash
# Linux / macOS (no newlines — important)
base64 -w0 my.keystore > keystore.b64
# or:  base64 my.keystore | tr -d '\n' > keystore.b64

# Windows (PowerShell)
[Convert]::ToBase64String([IO.File]::ReadAllBytes("my.keystore")) | Set-Content -NoNewline keystore.b64
```

Then in GitHub: **Repo → Settings → Secrets and variables → Actions → New repository secret**

- Name: `ANDROID_KEYSTORE_BASE64` → paste **entire contents** of `keystore.b64`
- Name: `ANDROID_KEYSTORE_PASSWORD` → store password
- Name: `ANDROID_KEY_ALIAS` → alias (check with `keytool -list -keystore my.keystore`)
- Name: `ANDROID_KEY_PASSWORD` → key password

**If you only have `.pk8` + `.x509.pem` (AOSP-style):**

```bash
# 1. Build PKCS12
openssl pkcs12 -export \
  -in certificate.x509.pem \
  -inkey key.pk8 \
  -name myalias \
  -out keystore.p12 \
  -password pass:YOUR_PASSWORD

# 2. (optional) Convert to JKS
keytool -importkeystore \
  -srckeystore keystore.p12 -srcstoretype PKCS12 \
  -destkeystore keystore.jks -deststoretype JKS \
  -srcstorepass YOUR_PASSWORD -deststorepass YOUR_PASSWORD

# 3. Base64 as above
base64 -w0 keystore.p12 > keystore.b64   # or keystore.jks
```

`apksigner` accepts both JKS and PKCS12.

### Check alias / passwords

```bash
keytool -list -v -keystore my.keystore
```

## Package ID
`ir.explorationbase.Kilopenblocks` by default (configurable via `APP_ID`).

## Entry point
`android_main` in `libKilopenblocks.so` via `ELNativeActivity` + `android.app.lib_name`.
