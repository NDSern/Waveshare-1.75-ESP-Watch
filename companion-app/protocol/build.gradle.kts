// Pure Kotlin/JVM: no Android dependencies, so it unit-tests on a plain JDK
// and the Android app module can depend on it later.
plugins {
    kotlin("jvm")
}

// Compile with whatever JDK runs Gradle (Android Studio's JBR) but emit
// Java 17 bytecode, the level the Android app module will use.
kotlin {
    compilerOptions {
        jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
    }
}

java {
    targetCompatibility = JavaVersion.VERSION_17
}

dependencies {
    testImplementation(kotlin("test"))
}

tasks.test {
    useJUnitPlatform()
}
