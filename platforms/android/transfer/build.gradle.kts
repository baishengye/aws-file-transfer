plugins {
    id("com.android.library")
}

// 独立 Gradle 工程和随 RN 分发的 Maven 制品使用同一版本。
group = "io.awsft"
version = "0.2.1"

// 只允许本仓的隔离示例在 debug 构建引入本机回环。SDK 工程自身的 debug 和 release 都只接受 HTTPS。
val isProbe = rootDir.canonicalFile == file("../../../examples/android-probe").canonicalFile
if (isProbe) {
    layout.buildDirectory.set(rootProject.layout.buildDirectory.dir("transfer"))
}
android {
    namespace = "io.awsft.transfer"
    compileSdk = 35
    ndkVersion = "29.0.14033849"
    defaultConfig {
        minSdk = 28
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        consumerProguardFiles("consumer-rules.pro")
        ndk { abiFilters += listOf("arm64-v8a", "armeabi-v7a") }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_STL=c++_static", "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON")
                targets += "awsft"
            }
        }
    }
    buildTypes {
        getByName("debug") {
            if (isProbe) {
                externalNativeBuild.cmake.arguments += "-DFT_ANDROID_PROBE=ON"
            }
        }
        getByName("release") {
            isMinifyEnabled = false
            externalNativeBuild.cmake.arguments += "-DFT_ANDROID_PROBE=OFF"
        }
    }
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
            if (isProbe) buildStagingDirectory = rootProject.file(".cxx/transfer")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }
}
dependencies {
    testImplementation("junit:junit:4.13.2")
    androidTestImplementation("androidx.test:runner:1.6.2")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
}
