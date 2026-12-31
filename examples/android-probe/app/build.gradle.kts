plugins {
    id("com.android.application")
}
android {
    namespace = "io.awsft.probe"
    compileSdk = 35
    ndkVersion = "29.0.14033849"
    defaultConfig {
        applicationId = "io.awsft.probe"
        minSdk = 28
        targetSdk = 35
        versionCode = 1
        versionName = "0.1.0-dev"
        ndk { abiFilters += listOf("arm64-v8a", "armeabi-v7a") }
    }
    // 复用本项目首次命令行验证生成的调试签名。新环境由 IDE 自动生成常规 debug 签名。
    val key = rootProject.file("../../.work/android/debug/fixture.p12")
    val pass = rootProject.file("../../.work/android/debug/fixture.pass")
    if (key.isFile && pass.isFile) {
        signingConfigs.named("debug") {
            storeFile = key
            storeType = "PKCS12"
            storePassword = pass.readText().trim()
            keyAlias = "probe"
            keyPassword = storePassword
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }
}
// 诊断 APK 只用于本地开发，不构建发布变体。
androidComponents {
    beforeVariants(selector().withBuildType("release")) { it.enable = false }
}
dependencies {
    implementation(project(":transfer"))
    testImplementation("junit:junit:4.13.2")
}
