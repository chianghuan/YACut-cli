import java.io.File

plugins {
    id("com.android.library")
    id("org.jetbrains.kotlin.android")
}

val yacutRepoRoot: File = rootProject.projectDir.resolve("../..").canonicalFile
val yacutAbis: List<String> = (project.findProperty("yacut.abis") as String?)
    ?.split(",")
    ?.map { it.trim() }
    ?.filter { it.isNotEmpty() }
    ?: listOf("arm64-v8a")

val yacutCmakeVersion: String = (project.findProperty("yacut.cmakeVersion") as String?)
    ?.takeIf { it.isNotBlank() }
    ?: "3.31.6"

// NDK 版本统一由根项目 build.gradle.kts 的 extra["yacutNdkVersion"] 提供
// （可用 -Pyacut.ndkVersion=<version> 覆盖），避免两处默认值各自漂移。
val yacutNdkVersion: String = rootProject.extra["yacutNdkVersion"] as String

android {
    namespace = "com.yacut.sdk"
    compileSdk = 35
    ndkVersion = yacutNdkVersion

    defaultConfig {
        minSdk = 26
        consumerProguardFiles("consumer-rules.pro")

        ndk {
            abiFilters.addAll(yacutAbis)
        }

        externalNativeBuild {
            cmake {
                cppFlags += "-std=c++20"
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DANDROID_PLATFORM=android-26",
                    "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
                    "-DYACUT_ALLOW_GPL_CODECS=OFF",
                    "-DYACUT_ENABLE_VULKAN=ON",
                    "-DYACUT_ENABLE_OCIO=OFF",
                    "-DYACUT_BUILD_TESTS=OFF",
                    "-DYACUT_BUILD_FUZZERS=OFF",
                    "-DYACUT_BUILD_CLI=OFF",
                    "-DYACUT_BUILD_DESKTOP_PREVIEW=OFF",
                    "-DYACUT_BUILD_IOS_PREVIEW=OFF",
                    "-DYACUT_BUILD_SHARED=OFF",
                    "-DYACUT_WARNINGS_AS_ERRORS=ON",
                )
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = yacutCmakeVersion
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    sourceSets {
        getByName("main") {
            manifest.srcFile("src/main/AndroidManifest.xml")
            kotlin.srcDirs("src/main/kotlin")
        }
    }
}

val ensureFfmpegAndroid by tasks.registering {
    group = "yacut"
    description = "Ensures pure-LGPL FFmpeg static libraries are built for Android target ABIs."

    doLast {
        val script = yacutRepoRoot.resolve("scripts/android/build-ffmpeg-android.sh")
        for (abi in yacutAbis) {
            val avcodec = yacutRepoRoot.resolve("third_party/ffmpeg-android/$abi/lib/libavcodec.a")
            if (avcodec.exists()) {
                logger.lifecycle("YACut: FFmpeg Android ($abi) already present at ${avcodec.parentFile.parentFile}")
                continue
            }
            if (!script.exists()) {
                throw GradleException(
                    "FFmpeg Android ($abi) not found at ${avcodec.absolutePath} " +
                        "and build script ${script.absolutePath} is missing."
                )
            }
            logger.lifecycle("YACut: Building LGPL FFmpeg for Android ABI '$abi' via ${script.name}...")
            val proc = ProcessBuilder("bash", script.absolutePath, "--abi", abi)
                .directory(yacutRepoRoot)
                .inheritIO()
                .start()
            val exitCode = proc.waitFor()
            if (exitCode != 0) {
                throw GradleException("build-ffmpeg-android.sh --abi $abi failed with exit code $exitCode")
            }
        }
    }
}

tasks.named("preBuild") {
    dependsOn(ensureFfmpegAndroid)
}

dependencies {
    implementation("androidx.annotation:annotation:1.8.2")
}
