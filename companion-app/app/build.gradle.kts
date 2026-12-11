plugins {
    id("com.android.application")
}

android {
    namespace = "com.capp"
    compileSdk = 37

    defaultConfig {
        applicationId = "com.capp"
        minSdk = 26
        targetSdk = 37
        versionCode = 6
        versionName = "1.5"
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

dependencies {
    implementation(project(":protocol"))
    // MapsNoticeParser lives here: pure JVM, so the cue parsing is unit-tested
    // off-device instead of being buried in the listener.
    implementation(project(":guidance"))
}
