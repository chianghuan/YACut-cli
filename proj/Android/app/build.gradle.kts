// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import java.security.MessageDigest

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

val sampleDraftFiles = listOf(
    "09-preview-reverse-edit-720p.json",
    "10-preview-video-embedded-audio-720p.json",
    "12-preview-image-overlay-720p.json",
    "13-preview-renderplan-overlap-720p.json",
    "14-preview-phase-b-transform-rotation-720p.json",
    "15-preview-phase-b-crop-opacity-720p.json",
    "16-preview-phase-b-audio-ducking-720p.json",
    "17-preview-yafx-burn-wipe-720p.json",
    "18-preview-yafx-lua-burn-wipe-720p.json",
    "19-preview-yafx-multipass-glow-720p.json",
    "20-preview-yafx-clip-effect-720p.json",
    "21-preview-blend-stretch-loudness-720p.json",
    "23-preview-text-rich-spans-720p.json",
    "24-preview-text-layered-pip-720p.json",
    "25-preview-subtitle-burnin-720p.json",
    "26-preview-text-yafx-and-subtitle-720p.json",
    "27-preview-rtl-arabic-bidi-720p.json",
    "28-preview-subtitle-spans-720p.json",
    "29-preview-skia-mask-plaintext-yafx-720p.json",
    "30-preview-generator-lua-vector-multi-outlet-720p.json",
    "31-preview-bundled-effects-showcase-720p.json",
)

val repoRootDir = rootProject.projectDir.resolve("../..").canonicalFile
val testDataDir = repoRootDir.resolve("tests/data")
val bundledEffectsDir = repoRootDir.resolve("assets/effects")
val bundledFontsDir = repoRootDir.resolve("assets/fonts")
val generatedSampleAssetsDir = layout.buildDirectory.dir("generated/sampleAssets")

val syncSampleData by tasks.registering {
    group = "yacut"
    description = "Copies 720p sample drafts, media-720p, packages, fonts, and subtitles into APK assets."

    val sourceSubdirs = listOf("media-720p", "fonts", "packages", "subtitles")
    for (subdir in sourceSubdirs) {
        val dir = testDataDir.resolve(subdir)
        if (dir.exists()) {
            inputs.dir(dir).withPathSensitivity(PathSensitivity.RELATIVE)
        }
    }
    if (bundledEffectsDir.exists()) {
        inputs.dir(bundledEffectsDir).withPathSensitivity(PathSensitivity.RELATIVE)
    }
    if (bundledFontsDir.exists()) {
        inputs.dir(bundledFontsDir).withPathSensitivity(PathSensitivity.RELATIVE)
    }
    for (draftName in sampleDraftFiles) {
        val draftFile = testDataDir.resolve("drafts/$draftName")
        if (draftFile.exists()) {
            inputs.file(draftFile).withPathSensitivity(PathSensitivity.NAME_ONLY)
        }
    }

    outputs.dir(generatedSampleAssetsDir)

    doLast {
        val destRoot = generatedSampleAssetsDir.get().asFile.resolve("sample_data")
        if (destRoot.exists()) {
            destRoot.deleteRecursively()
        }
        destRoot.mkdirs()

        val digest = MessageDigest.getInstance("SHA-256")

        for (subdir in sourceSubdirs) {
            val srcDir = testDataDir.resolve(subdir)
            if (!srcDir.isDirectory) continue
            val dstDir = destRoot.resolve(subdir)
            srcDir.copyRecursively(dstDir, overwrite = true)
            dstDir.walkTopDown()
                .filter { it.isFile }
                .sortedBy { it.relativeTo(destRoot).invariantSeparatorsPath }
                .forEach { file ->
                    val rel = file.relativeTo(destRoot).invariantSeparatorsPath
                    digest.update("$rel:${file.length()}\n".toByteArray(Charsets.UTF_8))
                }
        }

        if (bundledEffectsDir.isDirectory) {
            val dstEffects = destRoot.resolve("effects")
            bundledEffectsDir.copyRecursively(dstEffects, overwrite = true)
            dstEffects.walkTopDown()
                .filter { it.isFile }
                .sortedBy { it.relativeTo(destRoot).invariantSeparatorsPath }
                .forEach { file ->
                    val rel = file.relativeTo(destRoot).invariantSeparatorsPath
                    digest.update("$rel:${file.length()}\n".toByteArray(Charsets.UTF_8))
                }
        }
        if (bundledFontsDir.isDirectory) {
            val dstBundledFonts = destRoot.resolve("bundled_fonts")
            bundledFontsDir.copyRecursively(dstBundledFonts, overwrite = true)
            dstBundledFonts.walkTopDown()
                .filter { it.isFile }
                .sortedBy { it.relativeTo(destRoot).invariantSeparatorsPath }
                .forEach { file ->
                    val rel = file.relativeTo(destRoot).invariantSeparatorsPath
                    digest.update("$rel:${file.length()}\n".toByteArray(Charsets.UTF_8))
                }
        }

        val draftsDest = destRoot.resolve("drafts").apply { mkdirs() }
        for (draftName in sampleDraftFiles) {
            val srcFile = testDataDir.resolve("drafts/$draftName")
            if (srcFile.isFile) {
                val dstFile = draftsDest.resolve(draftName)
                val normalized = srcFile.readText(Charsets.UTF_8)
                    .replace("\"tests/data/media-720p/", "\"../media-720p/")
                    .replace("\"tests/data/packages/", "\"../packages/")
                    .replace("\"tests/data/fonts/", "\"../fonts/")
                    .replace("\"tests/data/subtitles/", "\"../subtitles/")
                    .replace("\"assets/effects/", "\"../effects/")
                    .replace("\"media-720p/", "\"../media-720p/")
                    .replace("\"packages/", "\"../packages/")
                    .replace("\"fonts/", "\"../fonts/")
                    .replace("\"subtitles/", "\"../subtitles/")
                dstFile.writeText(normalized, Charsets.UTF_8)
                digest.update("drafts/$draftName:${dstFile.length()}\n".toByteArray(Charsets.UTF_8))
            }
        }

        val stampHex = digest.digest().joinToString("") { "%02x".format(it) }
        destRoot.resolve("manifest.stamp").writeText(stampHex, Charsets.UTF_8)
    }
}

android {
    namespace = "com.yacut.preview"
    compileSdk = rootProject.extra["yacutCompileSdk"] as Int

    defaultConfig {
        applicationId = "com.yacut.preview"
        minSdk = rootProject.extra["yacutMinSdk"] as Int
        targetSdk = rootProject.extra["yacutTargetSdk"] as Int
        versionCode = 1
        versionName = "0.1.0"

        ndk {
            abiFilters += listOf("arm64-v8a")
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

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        compose = true
    }

    sourceSets {
        getByName("main") {
            kotlin.srcDirs("src/main/kotlin")
            assets.srcDir(syncSampleData)
        }
    }

    packaging {
        resources {
            excludes += "/META-INF/{AL2.0,LGPL2.1}"
        }
    }
}

tasks.named("preBuild").configure {
    dependsOn(syncSampleData)
}

dependencies {
    implementation(project(":yacut-sdk"))

    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.activity:activity-compose:1.9.3")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.8.7")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.8.7")
    implementation("androidx.lifecycle:lifecycle-process:2.8.7")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.9.0")

    val composeBom = platform("androidx.compose:compose-bom:2024.10.01")
    implementation(composeBom)
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")

    debugImplementation("androidx.compose.ui:ui-tooling")
}
