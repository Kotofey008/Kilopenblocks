# Default local ABIs. CI overrides APP_ABI per architecture on the ndk-build
# command line (see .github/workflows/android.yml).
# NDK r25c supports: armeabi-v7a arm64-v8a x86 x86_64 (not legacy armeabi).
APP_PLATFORM := android-19
APP_ABI      := armeabi-v7a arm64-v8a x86 x86_64
APP_STL      := c++_static
APP_CPPFLAGS := -std=c++11
APP_OPTIM    := release
