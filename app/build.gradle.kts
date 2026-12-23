import org.gradle.api.tasks.Exec

plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
    alias(libs.plugins.kotlin.serialization)
}

// Core value types are immutable but live in a non-Compose module. Declaring
// them stable lets transcript rows skip recomposition as they did before.
composeCompiler {
    stabilityConfigurationFile = rootProject.layout.projectDirectory.file("compose_stability.conf")
}

android {
    namespace = "iatheiya.ayana"
    compileSdk = 37
    ndkVersion = "28.2.13676358"

    defaultConfig {
        applicationId = "iatheiya.ayana"
        minSdk = 31
        targetSdk = 37
        versionCode = 33
        versionName = "1.0.22"
        ndk {
            abiFilters += listOf("arm64-v8a")
        }
    }

    signingConfigs {
        getByName("debug") {
            storeFile = file("debug.keystore")
            storePassword = "android"
            keyAlias = "androiddebugkey"
            keyPassword = "android"
        }
        // The release key comes from the environment (CI secrets). Without it, releases are signed
        // with the debug key above: still the same key on every build, so updates install over.
        val releaseStore = System.getenv("SIGNING_STORE_FILE")
        if (releaseStore != null && file(releaseStore).exists()) {
            create("release") {
                storeFile = file(releaseStore)
                storePassword = System.getenv("SIGNING_STORE_PASSWORD")
                keyAlias = System.getenv("SIGNING_KEY_ALIAS")
                keyPassword = System.getenv("SIGNING_KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        debug {
            signingConfig = signingConfigs.getByName("debug")
        }
        release {
            // Optimized release: R8 and resource shrinking, not debuggable.
            isMinifyEnabled = true
            isShrinkResources = true
            isDebuggable = false
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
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
    buildFeatures {
        compose = true
        buildConfig = true
    }

    // AGP 9 no longer accepts android:extractNativeLibs in the manifest; the
    // former extractNativeLibs="true" is expressed here instead.
    packaging {
        jniLibs {
            useLegacyPackaging = true
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
}

dependencies {
    implementation(project(":core"))
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.lifecycle.runtime.ktx)
    implementation(libs.androidx.lifecycle.runtime.compose)
    implementation(libs.androidx.lifecycle.viewmodel.compose)
    implementation(libs.androidx.activity.compose)
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.ui)
    implementation(libs.androidx.ui.graphics)
    implementation(libs.androidx.ui.tooling.preview)
    implementation(libs.androidx.material3)
    implementation(libs.androidx.material.icons.extended)
    implementation(libs.kotlinx.serialization.json)

    testImplementation(libs.junit.junit)
    testImplementation(libs.kotlinx.coroutines.test)
    testImplementation(libs.androidx.arch.core.testing)
}

// Self-contained local APK build: compile the arm64 native container runtime
// binaries via runtime/build_android.sh before packaging jniLibs.
val ndkDirProvider = androidComponents.sdkComponents.ndkDirectory
val buildNativeRuntime = tasks.register<Exec>("buildNativeRuntime") {
    group = "build"
    description = "Build arm64 container runtime binaries (libayanart.so, libayanakeeper.so, libayanacensus.so)."
    workingDir = rootProject.projectDir
    commandLine("bash", "runtime/build_android.sh")
    inputs.dir(rootProject.file("runtime/core"))
    inputs.dir(rootProject.file("runtime/keeper"))
    inputs.dir(rootProject.file("runtime/census"))
    inputs.dir(rootProject.file("runtime/tools"))
    inputs.file(rootProject.file("runtime/build_android.sh"))
    outputs.files(
        file("src/main/jniLibs/arm64-v8a/libayanart.so"),
        file("src/main/jniLibs/arm64-v8a/libayanakeeper.so"),
        file("src/main/jniLibs/arm64-v8a/libayanacensus.so"),
    )
    doFirst {
        val ndkDir = ndkDirProvider.orNull?.asFile
        if (ndkDir != null && ndkDir.isDirectory) {
            environment("NDK_HOME", ndkDir.absolutePath)
        }
    }
}

tasks.matching {
    it.name == "mergeDebugJniLibFolders" || it.name == "mergeReleaseJniLibFolders"
}.configureEach {
    dependsOn(buildNativeRuntime)
}
