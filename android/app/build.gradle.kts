plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "dev.opal.tester"
    compileSdk {
        version = release(37) { minorApiLevel = 2 }
    }

    defaultConfig {
        applicationId = "dev.opal.tester"
        minSdk = 26
        targetSdk = 36
        versionCode = 2
        versionName = "0.2.0"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            // Test app: sign release builds with the debug key so they install without a keystore.
            signingConfig = signingConfigs.getByName("debug")
        }
    }
    buildFeatures { compose = true }
}

dependencies {
    implementation(platform("androidx.compose:compose-bom:2026.11.01"))
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.activity:activity-compose:1.12.0")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.10.0")
    implementation("androidx.core:core-ktx:1.17.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.10.2")
}

// The firmware images the app can install (Node tab, "Update"): the last builds of firmware/opal_node.
// Build them first: idf.py --preset s3 build && idf.py --preset c6 build
val copyFirmware by tasks.registering(Copy::class) {
    val fw = rootProject.file("../firmware/opal_node/build")
    from(fw.resolve("s3/opal_node.bin")) { rename { "esp32s3.bin" } }
    from(fw.resolve("c6/opal_node.bin")) { rename { "esp32c6.bin" } }
    into(file("src/main/assets/firmware"))
}
tasks.named("preBuild") { dependsOn(copyFirmware) }
