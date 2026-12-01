// Compile the vendored NDK android_native_app_glue only for Android targets;
// on desktop the translation unit is empty (the glue needs <android/*.h>).
// TYCHO_GAMEACTIVITY (set by cc-wrap when TYCHO_ANDROID_GAMEACTIVITY=1) selects
// the androidx.games GameActivity glue instead of the NativeActivity glue.
#if defined(__ANDROID__)
#ifdef TYCHO_GAMEACTIVITY
#include "game-activity/native_app_glue/android_native_app_glue.c"
#else
#include "android/android_native_app_glue.c"
#endif
#endif