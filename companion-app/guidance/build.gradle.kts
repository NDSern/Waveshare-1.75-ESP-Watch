// Pure Kotlin/JVM: route matching and guidance logic, no Android dependencies,
// so it unit-tests on a plain JDK like :protocol.
plugins {
    kotlin("jvm")
}

kotlin {
    compilerOptions {
        jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
    }
}

java {
    targetCompatibility = JavaVersion.VERSION_17
}

dependencies {
    // LatLon and the turn enum live in the protocol module so both sides agree
    // on one definition.
    implementation(project(":protocol"))
    testImplementation(kotlin("test"))
}

tasks.test {
    useJUnitPlatform()
}
