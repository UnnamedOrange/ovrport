import com.github.jengelman.gradle.plugins.shadow.tasks.ShadowJar

plugins {
    kotlin("jvm")
    kotlin("plugin.serialization") version "2.2.21"
    application
    id("com.gradleup.shadow") version "9.2.2"
}

group = "moe.crx"
version = "1.2.3"

dependencies {
    implementation(libs.android.tools.build)
    implementation(libs.bouncycastle.pkix)
    implementation(libs.kotlinx.coroutines.core)
    implementation(libs.kotlinx.serialization.json)
    implementation(fileTree("libs"))
}

tasks.test {
    useJUnitPlatform()
}

application {
    mainClass = "moe.crx.overport.cli.CliMainKt"
}

tasks.named<ShadowJar>("shadowJar") {
    mergeServiceFiles()
}

val buildOpenxrDispatcher by tasks.registering(Exec::class) {
    val sourceDir = rootProject.file("openxr-dispatcher")
    val outputDir = layout.buildDirectory.dir("openxr-dispatcher")
    workingDir(sourceDir)
    commandLine("sh", "build.sh", outputDir.get().asFile.absolutePath)

    inputs.files(sourceDir.resolve("CMakeLists.txt"), sourceDir.resolve("build.sh"),
        sourceDir.resolve("tests/check_exports.sh"), sourceDir.resolve("data/exports_overport.txt"))
    inputs.dir(sourceDir.resolve("src"))
    inputs.dir(sourceDir.resolve("vendor"))
    for (key in listOf("NDK", "ANDROID_NDK_HOME", "ANDROID_HOME", "ANDROID_SDK_ROOT", "PATH")) {
        inputs.property(key, providers.environmentVariable(key).orElse(""))
    }
    outputs.dir(outputDir.map { it.dir("prebuilt") })
}

// Using the task as the source also wires its build dependency into processResources.
tasks.processResources {
    from(buildOpenxrDispatcher) {
        include("arm64-v8a/libopenxr_loader.so", "armeabi-v7a/libopenxr_loader.so")
        into("openxr-dispatcher/lib")
    }
}
