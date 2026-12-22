// Top-level Gradle build file for YACut Android (:yacut-sdk + :app).
// Toolchain baseline: Gradle 8.10.2, AGP 8.7.3, Kotlin 2.0.21, JDK 17, compileSdk 35, minSdk 26, NDK 28.2.13676358.
plugins {
    id("com.android.application") version "8.7.3" apply false
    id("com.android.library") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
}

extra["yacutCompileSdk"] = 35
extra["yacutMinSdk"] = 26
extra["yacutTargetSdk"] = 35
extra["yacutNdkVersion"] = "28.2.13676358"
