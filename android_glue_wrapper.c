// Compile the vendored NDK android_native_app_glue only for Android targets;
// on desktop the translation unit is empty (the glue needs <android/*.h>).
#if defined(__ANDROID__)
#include "android/android_native_app_glue.c"
#endif