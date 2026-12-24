# Application.mk for Moonlight

# Our minimum version is Android 8.0 (API 26, since 2026-12-24); keep in step with minSdk in build.gradle
APP_PLATFORM := android-26

# We support 16KB pages
APP_SUPPORT_FLEXIBLE_PAGE_SIZES := true
APP_STL := c++_static
APP_CPPFLAGS := -std=c++17 -fexceptions
