plugins {
    id("com.google.android.filament.sample")
    id("com.google.android.filament-tools")
}

val generatedAssetsDir = layout.buildDirectory.dir("generated/assets/filament")
val generatedModelsDir = layout.buildDirectory.dir("generated/assets/models")
val generatedJniLibsDir = layout.buildDirectory.dir("generated/jniLibs")

filament {
    iblInputFile.set(
        project.layout.projectDirectory.file("../../../third_party/environments/parking_garage_2k.hdr")
    )
    iblOutputDir.set(generatedAssetsDir.map { it.dir("ibl") })
    cmgenArgs.set(
        generatedAssetsDir.map {
            "--quiet --format=ktx --size=256 --extract-blur=0.1 -x " +
                it.dir("ibl/parking_garage_2k").asFile.absolutePath
        }
    )
}

val stageHarnessModels = tasks.register<Sync>("stageHarnessModels") {
    from("../../../") {
        include("third_party/models/Fox/Fox.glb")
        include("third_party/models/BoomBox/BoomBox.glb")
        include("tools/taa/models/ArticulatedClockwork/ArticulatedClockwork.glb")
        include("tools/taa/models/SubpixelStar/SubpixelStar.glb")
        include("tools/taa/models/SSRReflection/SSRReflection.glb")
    }
    into(generatedModelsDir)
}

tasks.named("filamentGenerateAssets") {
    dependsOn(stageHarnessModels)
}

val distDirProp = providers.gradleProperty("com.google.android.filament.dist-dir").get()
val distFile = File(distDirProp).let {
    if (it.isAbsolute) it else File(rootDir, distDirProp)
}
val filamentPath = distFile.canonicalFile.absolutePath.replace(File.separator, "/")

val configuredAbis = providers.gradleProperty("com.google.android.filament.abis")
    .getOrElse("all")
    .split(",")
    .map { it.trim() }
    .filter { it.isNotEmpty() }
val abis = if (configuredAbis.isEmpty() || configuredAbis.contains("all")) {
    listOf("arm64-v8a", "armeabi-v7a", "x86_64", "x86")
} else {
    configuredAbis
}

val copyNativeLibs = tasks.register<Sync>("copyNativeLibs") {
    from("$filamentPath/lib") {
        for (abi in abis) {
            include("$abi/libtaa_harness.so")
        }
    }
    into(generatedJniLibsDir)
}

tasks.matching { it.name.startsWith("merge") && it.name.endsWith("JniLibFolders") }.configureEach {
    dependsOn(copyNativeLibs)
}

android {
    namespace = "com.google.android.filament.taaharness"
    ndkVersion = libs.versions.ndk.get()

    defaultConfig {
        applicationId = "com.google.android.filament.taaharness"
        versionCode = 1
        versionName = "1.0"
        testInstrumentationRunner = "com.google.android.filament.taaharness.TaaHarnessInstrumentation"

        ndk {
            abiFilters.addAll(abis)
        }
    }

    sourceSets {
        getByName("main") {
            assets.directories.add(generatedModelsDir.get().asFile.path)
            jniLibs.directories.add(generatedJniLibsDir.get().asFile.path)
        }
    }

    androidResources {
        noCompress += listOf("glb")
    }
}

dependencies {
    implementation(libs.kotlin.stdlib)
}
