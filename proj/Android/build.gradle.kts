// Top-level Gradle build file for YACut Android (:yacut-sdk + :app).
// Toolchain baseline: Gradle 8.10.2, AGP 8.7.3, Kotlin 2.0.21, JDK 17, compileSdk 35, minSdk 26, NDK 30.0.14904198.
plugins {
    id("com.android.application") version "8.7.3" apply false
    id("com.android.library") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
}

extra["yacutCompileSdk"] = 35
extra["yacutMinSdk"] = 26
extra["yacutTargetSdk"] = 35
// NDK 版本必须与 third_party/skia/prebuilt/android-*/ 产物的 libc++ ABI 匹配：
// 该预编译库引用了 __hash_memory，此符号在 NDK 28.2 的 libc++ 中不存在，
// 仅 NDK 30.x 导出，用 28.2 会在链接期报 undefined symbol。
// 需要固定其它版本时用 -Pyacut.ndkVersion=<version> 覆盖。
extra["yacutNdkVersion"] = (findProperty("yacut.ndkVersion") as String?)
    ?.takeIf { it.isNotBlank() }
    ?: "30.0.14904198"
