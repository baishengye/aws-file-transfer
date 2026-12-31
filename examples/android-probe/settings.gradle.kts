pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
    resolutionStrategy {
        eachPlugin {
            if (requested.id.id.startsWith("com.android.")) {
                useModule("com.android.tools.build:gradle:8.13.1")
            }
        }
    }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
    }
}
rootProject.name = "aws-s3-file-transfer-probe"
include(":app", ":transfer")
// 示例直接消费同一份 Library 源码，两个工程都可单独导入 Android Studio。
project(":transfer").projectDir = file("../../platforms/android/transfer")
